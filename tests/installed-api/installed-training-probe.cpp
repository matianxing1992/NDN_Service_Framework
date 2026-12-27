// Spec 294 installed training probe.
//
// The probe never spawns a Provider. The digits and Qwen tasks also run a
// separate evaluate phase to reload the committed adapter after verify exits.
//
//   di-training-probe prepare --work-root DIR [--shard-id ID] [--shard-version V]
//                             [--requester-identity NAME] [--provider-identity NAME]...
//                             [--steps N] [--mode sync-dp|fedavg] [--rounds N]
//                             [--dataset qwen --data-dir DIR [--compact-shards]]
//   di-training-probe verify  --work-root DIR --requester-config DEPLOYMENT.json
//                             [--steps N] [--replicas N]
//                             [--mode sync-dp|fedavg] [--rounds N]
//
// `prepare` writes every piece of material under the explicit work root: the
// training and prediction ONNX graphs, their FULL ONNX_SOURCE catalogs, the
// Provider-local shard, the encoded program material, the Provider-local
// training configuration and an independent FP64 reference.  It then prints
// the digests and every Provider startup argument the orchestration must pass
// to the installed `di-native-provider`.
//
// One `--provider-identity` per logical role turns the same work root into a
// multi-Provider work root: one immutable shard file per role, one training
// configuration and grant per Provider (authorizing exactly that Provider's
// shard and the update receivers its sealed edges need) and one printed
// argument line per Provider identity.  A single identity keeps the
// single-replica material, manifest and printed lines exactly as before.
//
// `verify` opens a Runtime on a deployment-provided requester configuration
// whose `catalog` it replaces with the generated one, so requester identity,
// certificates and trust come from the deployment.  It runs one synchronous DP
// training request over the prepared training model through the public API,
// saves the encoded result with an independently kept digest, reloads it with
// TrainingResult::load, predicts through the ordinary inference path and
// compares every value against the independent reference with the Spec 294
// tolerances.  With `--replicas N` it runs the sealed multi-replica plan and
// additionally checks the DP properties: the sealed plan digest, the sealed
// role/edge table, per-role shard isolation, and two discriminating FP64
// alternatives (mean of the per-role means, and every role delivering role 0's
// shard rows) that the delivered result must NOT match.
//
// `--mode fedavg` selects the federated plan of the same fixture: `rounds`
// instead of steps, accumulation 1, one distinct shard per role, a grant whose
// update receivers are exactly what the sealed DELTA edges need (a member's
// DELTA goes to the coordinator only), and an independent FP64 simulation of
// per-batch local SGD with the tail batch kept, aggregated by sample count
// including the coordinator's own contribution.  The single-replica path and
// the DP path are unchanged.
//
// The FP64 reference below never calls the product aggregator, optimizer or
// any ONNX gradient output: it recomputes forward, backward, the LoRA chain
// rule, the DP division and the SGD or AdamW update in plain double loops.
// With --adamw-resume, run verify once to save step two and finish all four
// updates, then run verify --restore DIGEST under the same identity in a fresh process.
// Only the protected reference and comparison digests cross that boundary.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/api.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-decision-log.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program-material.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"

#include <onnx/onnx_pb.h>

// Real handwritten-digit task fixture. It includes standard and OpenSSL headers
// and therefore stays outside the probe's anonymous namespace; the digits branch
// header included inside that namespace reuses these helpers.
#include "tests/fixtures/spec294/digits-task.hpp"
#include "tests/fixtures/spec294/training-layouts.hpp"
#include "tests/fixtures/spec294/training-models.hpp"
#include "tests/fixtures/spec294/training-oracle.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace ndnsf::di;

using Shape = std::vector<std::int64_t>;

// ---------------------------------------------------------------------------
// Fixed program geometry and constants (Spec 294 two-layer fixture).
// ---------------------------------------------------------------------------

constexpr std::int64_t kSampleCapacity = 4;
constexpr std::int64_t kFeatureWidth = 4;
constexpr std::int64_t kLabelWidth = 3;
constexpr std::int64_t kHiddenWidth = 6;
constexpr double kLoraAlpha = 2.0;
constexpr double kLoraRank = 1.0;
constexpr double kAlphaOverRank = kLoraAlpha / kLoraRank;
constexpr double kLearningRate = 0.05;

// Each of the four global steps spans four adjacent ranges of 1, 2, 3 and 4 rows.
constexpr std::uint64_t SHARD_ROWS = 40;
constexpr std::uint64_t BATCH_ROWS = 2;
constexpr std::uint64_t CHECKPOINT_STEP = 2;

const std::vector<std::uint64_t> kSupportedSteps{1, 2, 4};

/** FedAvg round counts this fixture lays out and references. */
const std::vector<std::uint64_t> kSupportedRounds{1, 2, 3};

/** Highest replica count this fixture lays out; the maintained star topology
 * carries at most four Provider nodes. */
constexpr std::uint64_t kMaxReplicas = 4;

// Spec 294 numerical bounds: FP32 against the reference for one step uses
// (1e-5, 1e-4); accumulated steps and predictions use (5e-5, 5e-4).
constexpr double kSingleStepAtol = 1e-5;
constexpr double kSingleStepRtol = 1e-4;
constexpr double kAccumulatedAtol = 5e-5;
constexpr double kAccumulatedRtol = 5e-4;

constexpr char kManifestSchema[] = "ndnsf-di-training-probe-manifest-v1";
constexpr char kReferenceSchema[] = "ndnsf-di-training-probe-reference-v1";
constexpr char kTrainingModelKey[] = "train";
constexpr char kPredictionModelKey[] = "predict";

std::vector<float>
frozenW1()
{
  return {
    0.1f, -0.2f, 0.3f, 0.0f, 0.15f, -0.25f,
    -0.1f, 0.2f, -0.3f, 0.1f, -0.15f, 0.25f,
    0.05f, 0.1f, -0.05f, -0.2f, 0.2f, 0.1f,
    -0.05f, -0.1f, 0.05f, 0.2f, -0.2f, -0.1f};
}

std::vector<float>
frozenW2()
{
  return {
    0.1f, -0.2f, 0.15f,
    0.2f, 0.1f, -0.1f,
    -0.1f, 0.15f, 0.2f,
    0.05f, -0.05f, 0.1f,
    -0.2f, 0.05f, -0.15f,
    0.15f, 0.2f, -0.05f};
}

std::vector<float>
frozenB1()
{
  return {0.1f, -0.1f, 0.05f, 0.0f, -0.05f, 0.15f};
}

std::vector<float>
frozenB2()
{
  return {0.05f, -0.05f, 0.1f};
}

/** Non-zero A factors; B factors start at zero so the first step moves only B. */
std::vector<float>
initialA1()
{
  return {0.25f, -0.15f, 0.1f, 0.2f};
}

std::vector<float>
initialA2()
{
  return {-0.2f, 0.1f, 0.3f, 0.0f, 0.15f, -0.25f};
}

// ---------------------------------------------------------------------------
// Small file helpers. Every path this program writes stays under the work root.
// ---------------------------------------------------------------------------

std::string
readFile(const std::filesystem::path& path)
{
  std::ifstream stream(path, std::ios::binary);
  if (!stream)
    throw std::runtime_error("cannot read " + path.string());
  const auto size = std::filesystem::file_size(path);
  if (size == 0)
    throw std::runtime_error("file is empty: " + path.string());
  if (size > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max()))
    throw std::runtime_error("file too large to read: " + path.string());
  // The sequence recipe can hold hundreds of MiB. Read it into one allocation.
  std::string wire(size, '\0');
  if (!stream.read(wire.data(), static_cast<std::streamsize>(size)) ||
      stream.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("file size changed during read: " + path.string());
  return wire;
}

void
writeFile(const std::filesystem::path& path, std::string_view wire)
{
  std::filesystem::create_directories(path.parent_path());
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream)
    throw std::runtime_error("cannot write " + path.string());
  stream.write(wire.data(), static_cast<std::streamsize>(wire.size()));
  stream.flush();
  if (!stream)
    throw std::runtime_error("short write to " + path.string());
}

std::vector<std::uint8_t>
toBytes(const std::string& wire)
{
  return std::vector<std::uint8_t>(wire.begin(), wire.end());
}

std::vector<double>
toDouble(const std::vector<float>& values)
{
  return std::vector<double>(values.begin(), values.end());
}

// ---------------------------------------------------------------------------
// Inline ONNX graph construction (ordinary operators only).
// ---------------------------------------------------------------------------

onnx::ModelProto
emptyModel(const std::string& name)
{
  onnx::ModelProto model;
  model.set_ir_version(7);
  model.add_opset_import()->set_version(13);
  model.mutable_graph()->set_name(name);
  return model;
}

void
addValueInfo(onnx::GraphProto* graph, const std::string& name,
             std::initializer_list<std::int64_t> dimensions, bool output = false)
{
  auto* value = output ? graph->add_output() : graph->add_input();
  value->set_name(name);
  auto* tensor = value->mutable_type()->mutable_tensor_type();
  tensor->set_elem_type(onnx::TensorProto::FLOAT);
  for (const auto dimension : dimensions)
    tensor->mutable_shape()->add_dim()->set_dim_value(dimension);
}

onnx::NodeProto*
addNode(onnx::GraphProto* graph, const std::string& op, const std::string& name,
        std::initializer_list<std::string> inputs, std::initializer_list<std::string> outputs)
{
  auto* node = graph->add_node();
  node->set_name(name);
  node->set_op_type(op);
  for (const auto& input : inputs)
    node->add_input(input);
  for (const auto& output : outputs)
    node->add_output(output);
  return node;
}

void
addTranspose(onnx::GraphProto* graph, const std::string& name, const std::string& input,
             const std::string& output, std::initializer_list<std::int64_t> perm)
{
  auto* node = addNode(graph, "Transpose", name, {input}, {output});
  auto* attribute = node->add_attribute();
  attribute->set_name("perm");
  attribute->set_type(onnx::AttributeProto::INTS);
  for (const auto value : perm)
    attribute->add_ints(value);
}

void
addFloatInitializer(onnx::GraphProto* graph, const std::string& name,
                    std::initializer_list<std::int64_t> dimensions,
                    const std::vector<float>& values)
{
  auto* initializer = graph->add_initializer();
  initializer->set_name(name);
  initializer->set_data_type(onnx::TensorProto::FLOAT);
  for (const auto dimension : dimensions)
    initializer->add_dims(dimension);
  for (const auto value : values)
    initializer->add_float_data(value);
}

void
addInt64Initializer(onnx::GraphProto* graph, const std::string& name,
                    std::initializer_list<std::int64_t> dimensions,
                    std::initializer_list<std::int64_t> values)
{
  auto* initializer = graph->add_initializer();
  initializer->set_name(name);
  initializer->set_data_type(onnx::TensorProto::INT64);
  for (const auto dimension : dimensions)
    initializer->add_dims(dimension);
  for (const auto value : values)
    initializer->add_int64_data(value);
}

void
addReduceSum(onnx::GraphProto* graph, const std::string& name, const std::string& input,
             const std::string& axes, const std::string& output)
{
  auto* node = addNode(graph, "ReduceSum", name, {input, axes}, {output});
  auto* keep = node->add_attribute();
  keep->set_name("keepdims");
  keep->set_type(onnx::AttributeProto::INT);
  keep->set_i(0);
}

/** Shared frozen base, LoRA factors and forward pass of both graphs. */
void
addLoraForward(onnx::GraphProto* graph)
{
  addFloatInitializer(graph, "W0_1", {kFeatureWidth, kHiddenWidth}, frozenW1());
  addFloatInitializer(graph, "W0_2", {kHiddenWidth, kLabelWidth}, frozenW2());
  addFloatInitializer(graph, "b1", {kHiddenWidth}, frozenB1());
  addFloatInitializer(graph, "b2", {kLabelWidth}, frozenB2());
  addFloatInitializer(graph, "alpha_r", {1}, {static_cast<float>(kAlphaOverRank)});
  addNode(graph, "MatMul", "lora/delta1", {"B1", "A1"}, {"delta1"});
  addTranspose(graph, "lora/delta1t", "delta1", "delta1t", {1, 0});
  addNode(graph, "Mul", "lora/scaled1", {"delta1t", "alpha_r"}, {"scaled1"});
  addNode(graph, "Add", "lora/w1", {"W0_1", "scaled1"}, {"W1_eff"});
  addNode(graph, "MatMul", "lora/delta2", {"B2", "A2"}, {"delta2"});
  addTranspose(graph, "lora/delta2t", "delta2", "delta2t", {1, 0});
  addNode(graph, "Mul", "lora/scaled2", {"delta2t", "alpha_r"}, {"scaled2"});
  addNode(graph, "Add", "lora/w2", {"W0_2", "scaled2"}, {"W2_eff"});
  addNode(graph, "MatMul", "fc1", {"X", "W1_eff"}, {"Z1"});
  addNode(graph, "Add", "fc1/bias", {"Z1", "b1"}, {"Z1b"});
  addNode(graph, "Tanh", "activation", {"Z1b"}, {"H"});
  addNode(graph, "MatMul", "fc2", {"H", "W2_eff"}, {"Z2"});
  addNode(graph, "Add", "fc2/bias", {"Z2", "b2"}, {"logits"});
}

onnx::ModelProto
trainingModel()
{
  auto model = emptyModel("spec294-probe-lora-training");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {kSampleCapacity, kFeatureWidth});
  addValueInfo(graph, "Y", {kSampleCapacity, kLabelWidth});
  addValueInfo(graph, "mask", {kSampleCapacity, 1});
  addValueInfo(graph, "A1", {1, kFeatureWidth});
  addValueInfo(graph, "B1", {kHiddenWidth, 1});
  addValueInfo(graph, "A2", {1, kHiddenWidth});
  addValueInfo(graph, "B2", {kLabelWidth, 1});
  addValueInfo(graph, "lossSum", {1}, true);
  addValueInfo(graph, "grad_A1", {1, kFeatureWidth}, true);
  addValueInfo(graph, "grad_B1", {kHiddenWidth, 1}, true);
  addValueInfo(graph, "grad_A2", {1, kHiddenWidth}, true);
  addValueInfo(graph, "grad_B2", {kLabelWidth, 1}, true);
  addFloatInitializer(graph, "half", {1}, {0.5f});
  addFloatInitializer(graph, "one", {1}, {1.0f});
  addInt64Initializer(graph, "perm_10", {2}, {1, 0});
  addInt64Initializer(graph, "axis0", {1}, {0});
  addInt64Initializer(graph, "axes01", {2}, {0, 1});
  addInt64Initializer(graph, "scalar_shape", {1}, {1});
  addLoraForward(graph);

  addNode(graph, "Sub", "diff", {"logits", "Y"}, {"diff"});
  addNode(graph, "Mul", "E", {"diff", "mask"}, {"E"});
  addNode(graph, "Mul", "loss/sq", {"E", "diff"}, {"loss_sq"});
  addNode(graph, "Mul", "loss/half", {"loss_sq", "half"}, {"loss_half"});
  addReduceSum(graph, "loss/reduce", "loss_half", "axes01", "loss_reduced");
  addNode(graph, "Reshape", "loss/shape", {"loss_reduced", "scalar_shape"}, {"lossSum"});

  addTranspose(graph, "back/Ht", "H", "Ht", {1, 0});
  addTranspose(graph, "back/W2t", "W2_eff", "W2t", {1, 0});
  addNode(graph, "MatMul", "back/dW2", {"Ht", "E"}, {"dW2"});
  addReduceSum(graph, "back/db2/reduce", "E", "axis0", "db2");
  addNode(graph, "MatMul", "back/dH", {"E", "W2t"}, {"dH"});
  addNode(graph, "Mul", "back/H2", {"H", "H"}, {"H2"});
  addNode(graph, "Sub", "back/one-minus", {"one", "H2"}, {"one_minus_H2"});
  addNode(graph, "Mul", "back/dZ1", {"dH", "one_minus_H2"}, {"dZ1"});
  addTranspose(graph, "back/Xt", "X", "Xt", {1, 0});
  addNode(graph, "MatMul", "back/dW1", {"Xt", "dZ1"}, {"dW1"});

  // d(delta) = (alpha/r) * dW^T; dB = d(delta) A^T; dA = B^T d(delta).
  addNode(graph, "Mul", "back/scaled-dW1", {"dW1", "alpha_r"}, {"scaled_dW1"});
  addTranspose(graph, "back/ddelta1", "scaled_dW1", "ddelta1", {1, 0});
  addTranspose(graph, "back/A1t", "A1", "A1t", {1, 0});
  addNode(graph, "MatMul", "back/dB1", {"ddelta1", "A1t"}, {"dB1"});
  addTranspose(graph, "back/B1t", "B1", "B1t", {1, 0});
  addNode(graph, "MatMul", "back/dA1", {"B1t", "ddelta1"}, {"dA1"});
  addNode(graph, "Mul", "back/scaled-dW2", {"dW2", "alpha_r"}, {"scaled_dW2"});
  addTranspose(graph, "back/ddelta2", "scaled_dW2", "ddelta2", {1, 0});
  addTranspose(graph, "back/A2t", "A2", "A2t", {1, 0});
  addNode(graph, "MatMul", "back/dB2", {"ddelta2", "A2t"}, {"dB2"});
  addTranspose(graph, "back/B2t", "B2", "B2t", {1, 0});
  addNode(graph, "MatMul", "back/dA2", {"B2t", "ddelta2"}, {"dA2"});
  addNode(graph, "Identity", "out/dA1", {"dA1"}, {"grad_A1"});
  addNode(graph, "Identity", "out/dB1", {"dB1"}, {"grad_B1"});
  addNode(graph, "Identity", "out/dA2", {"dA2"}, {"grad_A2"});
  addNode(graph, "Identity", "out/dB2", {"dB2"}, {"grad_B2"});
  return model;
}

onnx::ModelProto
predictionModel()
{
  auto model = emptyModel("spec294-probe-lora-prediction");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {kSampleCapacity, kFeatureWidth});
  addValueInfo(graph, "A1", {1, kFeatureWidth});
  addValueInfo(graph, "B1", {kHiddenWidth, 1});
  addValueInfo(graph, "A2", {1, kHiddenWidth});
  addValueInfo(graph, "B2", {kLabelWidth, 1});
  addValueInfo(graph, "logits", {kSampleCapacity, kLabelWidth}, true);
  addLoraForward(graph);
  return model;
}

TrainingLayout
probeLayout()
{
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {kSampleCapacity, kFeatureWidth}},
                   {"Y", "float32", {kSampleCapacity, kLabelWidth}},
                   {"mask", "float32", {kSampleCapacity, 1}}};
  layout.lossOutput = "lossSum";
  layout.parameters = {
    {"A1", "grad_A1", "float32", {1, kFeatureWidth}, 0, "W0_1", "layer1", "A", 1, kLoraAlpha},
    {"B1", "grad_B1", "float32", {kHiddenWidth, 1}, 4, "W0_1", "layer1", "B", 1, kLoraAlpha},
    {"A2", "grad_A2", "float32", {1, kHiddenWidth}, 10, "W0_2", "layer2", "A", 1, kLoraAlpha},
    {"B2", "grad_B2", "float32", {kLabelWidth, 1}, 16, "W0_2", "layer2", "B", 1, kLoraAlpha}};
  layout.outputNames = {"lossSum", "grad_A1", "grad_B1", "grad_A2", "grad_B2"};
  layout.predictionInputs = {{"X", "float32", {kSampleCapacity, kFeatureWidth}}};
  layout.predictionOutputNames = {"logits"};
  layout.frozenInitializers = {"W0_1", "W0_2", "b1", "b2", "alpha_r"};
  layout.sampleCapacity = static_cast<std::uint64_t>(kSampleCapacity);
  return layout;
}

std::vector<std::vector<float>>
probeInitialValues()
{
  return {initialA1(), std::vector<float>(static_cast<std::size_t>(kHiddenWidth), 0.0f),
          initialA2(), std::vector<float>(static_cast<std::size_t>(kLabelWidth), 0.0f)};
}

// ---------------------------------------------------------------------------
// Deterministic shard and evaluation samples. Features stay inside [-1, 1].
// ---------------------------------------------------------------------------

std::vector<float>
shardFeaturesFor(std::uint64_t rows)
{
  std::vector<float> values(rows * static_cast<std::uint64_t>(kFeatureWidth));
  for (std::uint64_t row = 0; row < rows; ++row)
    for (std::int64_t column = 0; column < kFeatureWidth; ++column)
      values[row * static_cast<std::uint64_t>(kFeatureWidth) + column] = static_cast<float>(
        (static_cast<double>((row * 7 + static_cast<std::uint64_t>(column) * 3) % 13) / 12.0) *
        0.5 - 0.25);
  return values;
}

std::vector<float>
shardFeatures()
{
  return shardFeaturesFor(SHARD_ROWS);
}

std::vector<float>
shardLabelsFor(std::uint64_t rows)
{
  std::vector<float> values(rows * static_cast<std::uint64_t>(kLabelWidth));
  for (std::uint64_t row = 0; row < rows; ++row)
    for (std::int64_t column = 0; column < kLabelWidth; ++column)
      values[row * static_cast<std::uint64_t>(kLabelWidth) + column] = static_cast<float>(
        (static_cast<double>((row * 5 + static_cast<std::uint64_t>(column) * 11) % 17) / 16.0) -
        0.5);
  return values;
}

std::vector<float>
shardLabels()
{
  return shardLabelsFor(SHARD_ROWS);
}

/** Held-out evaluation rows; they are not part of any training shard. */
std::vector<float>
predictionFeatures()
{
  std::vector<float> values(kSampleCapacity * kFeatureWidth);
  for (std::int64_t row = 0; row < kSampleCapacity; ++row)
    for (std::int64_t column = 0; column < kFeatureWidth; ++column)
      values[row * kFeatureWidth + column] = static_cast<float>(
        (static_cast<double>((row * 3 + column * 5) % 11) / 10.0) * 0.4 - 0.2);
  return values;
}

// ---------------------------------------------------------------------------
// Independent FP64 reference. It never calls the product optimizer, the
// product aggregator or any ONNX gradient output.
// ---------------------------------------------------------------------------

struct EffectiveWeights
{
  std::vector<double> w1; // [in, hidden]
  std::vector<double> b1; // [hidden]
  std::vector<double> w2; // [hidden, out]
  std::vector<double> b2; // [out]
};

struct FactorState
{
  std::vector<double> a1; // [in]
  std::vector<double> b1; // [hidden]
  std::vector<double> a2; // [hidden]
  std::vector<double> b2; // [out]
};

struct EffectiveGradient
{
  std::vector<double> w1;
  std::vector<double> b1;
  std::vector<double> w2;
  std::vector<double> b2;
};

EffectiveWeights
effectiveWeights(const FactorState& factors)
{
  EffectiveWeights weights;
  weights.w1 = toDouble(frozenW1());
  weights.b1 = toDouble(frozenB1());
  weights.w2 = toDouble(frozenW2());
  weights.b2 = toDouble(frozenB2());
  for (std::int64_t j = 0; j < kHiddenWidth; ++j)
    for (std::int64_t k = 0; k < kFeatureWidth; ++k)
      weights.w1[k * kHiddenWidth + j] += kAlphaOverRank * factors.b1[j] * factors.a1[k];
  for (std::int64_t j = 0; j < kLabelWidth; ++j)
    for (std::int64_t a = 0; a < kHiddenWidth; ++a)
      weights.w2[a * kLabelWidth + j] += kAlphaOverRank * factors.b2[j] * factors.a2[a];
  return weights;
}

std::vector<double>
forwardHidden(const EffectiveWeights& weights, const std::vector<double>& features,
              std::size_t rows)
{
  std::vector<double> hidden(rows * static_cast<std::size_t>(kHiddenWidth), 0.0);
  for (std::size_t r = 0; r < rows; ++r)
    for (std::int64_t j = 0; j < kHiddenWidth; ++j) {
      double z = weights.b1[j];
      for (std::int64_t k = 0; k < kFeatureWidth; ++k)
        z += features[r * static_cast<std::size_t>(kFeatureWidth) + static_cast<std::size_t>(k)] *
             weights.w1[k * kHiddenWidth + j];
      hidden[r * static_cast<std::size_t>(kHiddenWidth) + static_cast<std::size_t>(j)] =
        std::tanh(z);
    }
  return hidden;
}

std::vector<double>
forwardLogits(const EffectiveWeights& weights, const std::vector<double>& hidden,
              std::size_t rows)
{
  std::vector<double> logits(rows * static_cast<std::size_t>(kLabelWidth), 0.0);
  for (std::size_t r = 0; r < rows; ++r)
    for (std::int64_t j = 0; j < kLabelWidth; ++j) {
      double z = weights.b2[j];
      for (std::int64_t a = 0; a < kHiddenWidth; ++a)
        z += hidden[r * static_cast<std::size_t>(kHiddenWidth) + static_cast<std::size_t>(a)] *
             weights.w2[a * kLabelWidth + j];
      logits[r * static_cast<std::size_t>(kLabelWidth) + static_cast<std::size_t>(j)] = z;
    }
  return logits;
}

/** Summed gradient of 1/2 * sum_j mask * (logit - label)^2 over `rows` rows. */
EffectiveGradient
effectiveGradient(const EffectiveWeights& weights, const std::vector<double>& features,
                  const std::vector<double>& labels, std::size_t rows)
{
  const auto hidden = forwardHidden(weights, features, rows);
  const auto logits = forwardLogits(weights, hidden, rows);
  EffectiveGradient gradient;
  gradient.w1.assign(static_cast<std::size_t>(kFeatureWidth * kHiddenWidth), 0.0);
  gradient.b1.assign(static_cast<std::size_t>(kHiddenWidth), 0.0);
  gradient.w2.assign(static_cast<std::size_t>(kHiddenWidth * kLabelWidth), 0.0);
  gradient.b2.assign(static_cast<std::size_t>(kLabelWidth), 0.0);
  std::vector<double> error(rows * static_cast<std::size_t>(kLabelWidth), 0.0);
  for (std::size_t r = 0; r < rows; ++r)
    for (std::int64_t j = 0; j < kLabelWidth; ++j) {
      const auto index = r * static_cast<std::size_t>(kLabelWidth) + static_cast<std::size_t>(j);
      const double e = logits[index] - labels[index];
      error[index] = e;
      for (std::int64_t a = 0; a < kHiddenWidth; ++a)
        gradient.w2[a * kLabelWidth + j] +=
          hidden[r * static_cast<std::size_t>(kHiddenWidth) + static_cast<std::size_t>(a)] * e;
      gradient.b2[j] += e;
    }
  for (std::size_t r = 0; r < rows; ++r)
    for (std::int64_t a = 0; a < kHiddenWidth; ++a) {
      double dz = 0.0;
      for (std::int64_t j = 0; j < kLabelWidth; ++j)
        dz += error[r * static_cast<std::size_t>(kLabelWidth) + static_cast<std::size_t>(j)] *
              weights.w2[a * kLabelWidth + j];
      const double h =
        hidden[r * static_cast<std::size_t>(kHiddenWidth) + static_cast<std::size_t>(a)];
      dz *= (1.0 - h * h);
      for (std::int64_t k = 0; k < kFeatureWidth; ++k)
        gradient.w1[k * kHiddenWidth + a] +=
          features[r * static_cast<std::size_t>(kFeatureWidth) + static_cast<std::size_t>(k)] * dz;
      gradient.b1[a] += dz;
    }
  return gradient;
}

/** Chain the effective-weight gradient back to the four rank-1 factors. */
FactorState
factorGradient(const EffectiveGradient& gradient, const FactorState& factors)
{
  FactorState result;
  result.a1.assign(static_cast<std::size_t>(kFeatureWidth), 0.0);
  result.b1.assign(static_cast<std::size_t>(kHiddenWidth), 0.0);
  result.a2.assign(static_cast<std::size_t>(kHiddenWidth), 0.0);
  result.b2.assign(static_cast<std::size_t>(kLabelWidth), 0.0);
  for (std::int64_t j = 0; j < kHiddenWidth; ++j) {
    double db = 0.0;
    for (std::int64_t k = 0; k < kFeatureWidth; ++k) {
      const double ddelta = kAlphaOverRank * gradient.w1[k * kHiddenWidth + j];
      db += ddelta * factors.a1[k];
      result.a1[k] += factors.b1[j] * ddelta;
    }
    result.b1[j] += db;
  }
  for (std::int64_t j = 0; j < kLabelWidth; ++j) {
    double db = 0.0;
    for (std::int64_t a = 0; a < kHiddenWidth; ++a) {
      const double ddelta = kAlphaOverRank * gradient.w2[a * kLabelWidth + j];
      db += ddelta * factors.a2[a];
      result.a2[a] += factors.b2[j] * ddelta;
    }
    result.b2[j] += db;
  }
  return result;
}

FactorState
initialFactorState()
{
  FactorState state;
  state.a1 = toDouble(initialA1());
  state.b1.assign(static_cast<std::size_t>(kHiddenWidth), 0.0);
  state.a2 = toDouble(initialA2());
  state.b2.assign(static_cast<std::size_t>(kLabelWidth), 0.0);
  return state;
}

/** One single-replica synchronous DP step: accumulate over the step's own
 * rows, divide once by the step's valid sample count, then plain SGD. */
FactorState
referenceStep(const FactorState& state, const std::vector<double>& features,
              const std::vector<double>& labels, std::size_t rows)
{
  const auto weights = effectiveWeights(state);
  const auto gradient = factorGradient(effectiveGradient(weights, features, labels, rows), state);
  FactorState next = state;
  const double scale = kLearningRate / static_cast<double>(rows);
  for (std::size_t i = 0; i < next.a1.size(); ++i) next.a1[i] -= scale * gradient.a1[i];
  for (std::size_t i = 0; i < next.b1.size(); ++i) next.b1[i] -= scale * gradient.b1[i];
  for (std::size_t i = 0; i < next.a2.size(); ++i) next.a2[i] -= scale * gradient.a2[i];
  for (std::size_t i = 0; i < next.b2.size(); ++i) next.b2[i] -= scale * gradient.b2[i];
  return next;
}

// ---------------------------------------------------------------------------
// Catalog and registration material.
// ---------------------------------------------------------------------------

NativeAdapterDescriptor
probeAdapter()
{
  NativeAdapterDescriptor adapter;
  adapter.name = "onnx";
  adapter.version = "1";
  adapter.stateDigest = nativePlanningDigest("spec294-probe-adapter-state");
  adapter.abi = "onnxruntime-abi-v1";
  adapter.modelFormats = {"onnx"};
  adapter.tasks = {"task"};
  adapter.backends = {"onnxruntime-cpu"};
  adapter.precisions = {"float32"};
  adapter.inputSchemaDigest = nativePlanningDigest("spec294-probe-input-schema");
  adapter.optionsSchemaDigest = nativePlanningDigest("spec294-probe-options-schema");
  adapter.resultSchemaDigest = nativePlanningDigest("spec294-probe-result-schema");
  adapter.graphSchemaDigest = nativePlanningDigest("spec294-probe-graph-schema");
  adapter.splitSchemaDigest = nativePlanningDigest("spec294-probe-split-schema");
  adapter.stateSchemaDigest = nativePlanningDigest("spec294-probe-state-schema");
  adapter.graphInspectable = true;
  adapter.splittable = true;
  return adapter;
}

struct SourceIdentity
{
  std::string sourceDigest;
  std::string graphDigest;
  NativeJson catalog;
};

struct CatalogLimits
{
  std::size_t sourceBytes = 8U << 20;
  std::size_t assembledBytes = 8U << 20;
  std::size_t nodes = 256;
  std::size_t payloadBytes = 65536;
};

/** Preserve the original graph bytes and publish a FULL ONNX_SOURCE catalog. */
SourceIdentity
writeSourceCatalog(const std::filesystem::path& directory, const std::string& stem,
                   const std::string& dataPrefix, const std::string& wire,
                   const std::string& quantization, const CatalogLimits& limits)
{
  const auto file = directory / (stem + ".onnx");
  writeFile(file, wire);

  NativeCanonicalSource source;
  source.modelBytes = toBytes(wire);
  const NativeAssemblyControl control{std::chrono::steady_clock::now() + std::chrono::seconds(60),
    [] {}, limits.sourceBytes, limits.assembledBytes};

  NativeModelDescriptor descriptor;
  descriptor.modelName = stem;
  descriptor.contentDigest = nativePlanningDigest(stem + "-content");
  descriptor.semanticsDigest = nativePlanningDigest(stem + "-semantics");
  descriptor.graphDigest = "sha256:" + std::string(64, '0');
  descriptor.modelFormat = "onnx";
  descriptor.precision = "float32";
  descriptor.quantizationSubtype = quantization;
  descriptor.adapterId = "onnx";
  descriptor.adapterVersion = "1";
  descriptor.adapter = probeAdapter();

  const auto planning = inspectNativeOnnxSourceGraph(source, descriptor, control);
  descriptor.graphDigest = planning.graph.graphDigest;
  const auto identity = canonicalOnnxSourceIdentity(source, control);

  NativeJson catalog{
    {"schema", "ndnsf-di-native-request-catalog-v1"},
    {"model", nativeParseJson(descriptor.canonicalJson())},
    {"source", {{"file", file.string()},
                {"data_name", dataPrefix + "/source"},
                {"digest", nativePlanningDigest(source.modelBytes.data(),
                                                source.modelBytes.size())},
                {"model_manifest_digest", nativePlanningDigest(stem + "-manifest")},
                {"canonical_graph_digest", identity.graphDigest}}},
    {"recipe", {{"artifact_profile_digest", nativePlanningDigest(stem + "-profile")},
                {"assembler_descriptor_digest", nativePlanningDigest(stem + "-assembler")},
                {"backend_abi", "onnxruntime-cpu-v1"}, {"precision", "float32"},
                {"quantization", quantization}, {"layout", "native"}, {"padding", "none"},
                {"protection_epoch", "epoch-1"},
                {"max_source_bytes", limits.sourceBytes},
                {"max_assembled_bytes", limits.assembledBytes}, {"max_nodes", limits.nodes}}},
    {"publication", {{"artifact_root", dataPrefix + "/artifacts"}}},
    {"input_format", "OPAQUE"},
    {"max_payload_bytes", limits.payloadBytes},
    {"splitter", {{"kind", "ONNX_SOURCE"}, {"selection_mode", "full"},
                  {"roles", {"FullModel"}}, {"input_ingress_role", "FullModel"},
                  {"result_egress_role", "FullModel"},
                  {"postprocessing", NativeJson::object()}}}};

  SourceIdentity result;
  result.sourceDigest = nativePlanningDigest(source.modelBytes.data(), source.modelBytes.size());
  result.graphDigest = identity.graphDigest;
  result.catalog = catalog;
  return result;
}

SourceIdentity
writeSourceCatalog(const std::filesystem::path& directory, const std::string& stem,
                   const std::string& dataPrefix, const onnx::ModelProto& model)
{
  std::string wire;
  if (!model.SerializeToString(&wire))
    throw std::runtime_error("failed to serialize the probe ONNX model");
  return writeSourceCatalog(directory, stem, dataPrefix, wire, "none", {});
}

// ---------------------------------------------------------------------------
// Compact machine-readable report.
// ---------------------------------------------------------------------------

class Report
{
public:
  void
  check(const std::string& name, bool passed, const std::string& boundary)
  {
    if (passed) {
      std::cout << "CHECK " << name << " PASS\n";
    }
    else {
      std::cout << "CHECK " << name << " FAIL boundary=" << boundary << "\n";
      if (m_firstFailure.empty())
        m_firstFailure = name + ": " + boundary;
    }
    ++m_total;
    if (passed) ++m_passed;
  }

  void
  note(const std::string& line)
  {
    std::cout << "NOTE " << line << "\n";
  }

  int
  finish() const
  {
    std::cout << "REPORT total=" << m_total << " passed=" << m_passed
              << " failed=" << (m_total - m_passed)
              << " first_failure=" << (m_firstFailure.empty() ? "none" : m_firstFailure) << "\n";
    return m_total == m_passed ? 0 : 1;
  }

private:
  std::size_t m_total = 0;
  std::size_t m_passed = 0;
  std::string m_firstFailure;
};

/** Compare actual FP32 values against the reference and describe the first
 * element that leaves its bound. */
std::optional<std::string>
firstViolation(const std::vector<float>& actual, const std::vector<double>& reference,
               double atol, double rtol, const std::string& label)
{
  if (actual.size() != reference.size())
    return label + " size " + std::to_string(actual.size()) + " differs from reference " +
           std::to_string(reference.size());
  for (std::size_t i = 0; i < actual.size(); ++i) {
    const double value = static_cast<double>(actual[i]);
    if (!std::isfinite(value))
      return label + "[" + std::to_string(i) + "] is not finite";
    const double allowed = atol + rtol * std::abs(reference[i]);
    if (std::abs(value - reference[i]) > allowed) {
      std::ostringstream boundary;
      boundary << label << "[" << i << "] actual=" << value << " reference=" << reference[i]
               << " allowed=" << allowed;
      return boundary.str();
    }
  }
  return std::nullopt;
}

std::string
describe(const std::exception& error)
{
  if (const auto* di = dynamic_cast<const DiError*>(&error))
    return di->code() + "/" + di->boundary() + ": " + di->what();
  return error.what();
}

// ---------------------------------------------------------------------------
// prepare
// ---------------------------------------------------------------------------

struct PrepareArguments
{
  std::filesystem::path workRoot;
  std::string shardId = "probe-shard";
  std::string shardVersion = "v1";
  bool compactShards = false;
  std::string requesterIdentity = "/ndnsf-di-training/requester";
  /** One Provider identity per logical role, in role order. Empty means the
   *  single-replica default identity. */
  std::vector<std::string> providerIdentities;
  /** Step count of a multi-replica layout. Ignored for one role. */
  std::uint64_t steps = 4;
  /** "sync-dp" (default) or "fedavg". */
  std::string mode = "sync-dp";
  bool hierarchical = false;
  /** FedAvg round count. Ignored for a DP work root. */
  std::uint64_t rounds = 3;
  bool adamwResume = false;
  /** Select the synthetic fixture, UCI digits or the frozen Qwen tail. */
  std::string dataset = "synthetic";
  /** Raw input directory, consumed by prepare only. */
  std::filesystem::path dataDirectory;
};

std::filesystem::path
absolutePath(const std::filesystem::path& path)
{
  return std::filesystem::absolute(path).lexically_normal();
}

// ---------------------------------------------------------------------------
// Multi-replica layout of the same global sample set.
// ---------------------------------------------------------------------------

/** Global rows of every role and step, and the role-local ranges inside each
 * role's own immutable shard. The global per-step sample set is identical for
 * every replica degree, so one centralized reference serves them all. */
struct ReplicaLayout
{
  std::uint64_t replicas = 1;
  std::uint64_t steps = 0;
  std::uint64_t rowsPerStep = 0;
  /** Per role, per step, the global rows that role owns. */
  std::vector<std::vector<std::vector<std::size_t>>> roleStepRows;
  /** Per role, per step, the role-local {begin, count} inside its own shard. */
  std::vector<std::vector<std::pair<std::uint64_t, std::uint64_t>>> roleStepRanges;
  /** Per role, the row count of its own shard. */
  std::vector<std::uint64_t> roleRows;
};

/** Merge adjacent logical ranges without changing the global batch order. */
std::vector<std::uint64_t>
splitStepRows(std::uint64_t rows, std::uint64_t replicas)
{
  if (replicas == 0 || replicas > kMaxReplicas)
    throw std::runtime_error("replica count is out of this probe's range");
  if (rows % 10 != 0)
    throw std::runtime_error("the global step cannot cover all four logical ranges");
  std::vector<std::uint64_t> counts(replicas, 0);
  for (std::uint64_t range = 0; range < 4; ++range)
    counts[range * replicas / 4] += (range + 1) * (rows / 10);
  return counts;
}

ReplicaLayout
buildReplicaLayout(std::uint64_t replicas, std::uint64_t steps)
{
  if (steps == 0 || SHARD_ROWS % steps != 0)
    throw std::runtime_error("the global row count is not divisible by the step count");
  ReplicaLayout layout;
  layout.replicas = replicas;
  layout.steps = steps;
  layout.rowsPerStep = SHARD_ROWS / steps;
  layout.roleStepRows.assign(replicas, {});
  layout.roleStepRanges.assign(replicas, {});
  layout.roleRows.assign(replicas, 0);
  const auto counts = splitStepRows(layout.rowsPerStep, replicas);
  for (std::uint64_t role = 0; role < replicas; ++role) {
    std::uint64_t offset = 0;
    for (std::uint64_t before = 0; before < role; ++before)
      offset += counts[before];
    std::uint64_t cursor = 0;
    for (std::uint64_t step = 0; step < steps; ++step) {
      std::vector<std::size_t> rows;
      for (std::uint64_t index = 0; index < counts[role]; ++index)
        rows.push_back(static_cast<std::size_t>(step * layout.rowsPerStep + offset + index));
      layout.roleStepRows[role].push_back(std::move(rows));
      layout.roleStepRanges[role].push_back({cursor, counts[role]});
      cursor += counts[role];
    }
    layout.roleRows[role] = cursor;
  }
  return layout;
}

/** Shard identifier of one role. A single role keeps the caller's identifier
 *  so the single-replica material stays byte-identical. */
std::string
roleShardId(const PrepareArguments& options, std::uint64_t replicas, std::uint64_t role)
{
  if (replicas == 1)
    return options.shardId;
  return options.shardId + "-role" + std::to_string(role);
}

FactorState
zeroFactorState()
{
  FactorState state;
  state.a1.assign(static_cast<std::size_t>(kFeatureWidth), 0.0);
  state.b1.assign(static_cast<std::size_t>(kHiddenWidth), 0.0);
  state.a2.assign(static_cast<std::size_t>(kHiddenWidth), 0.0);
  state.b2.assign(static_cast<std::size_t>(kLabelWidth), 0.0);
  return state;
}

void
addScaled(FactorState& accumulator, const FactorState& gradient, double scale)
{
  for (std::size_t i = 0; i < accumulator.a1.size(); ++i)
    accumulator.a1[i] += scale * gradient.a1[i];
  for (std::size_t i = 0; i < accumulator.b1.size(); ++i)
    accumulator.b1[i] += scale * gradient.b1[i];
  for (std::size_t i = 0; i < accumulator.a2.size(); ++i)
    accumulator.a2[i] += scale * gradient.a2[i];
  for (std::size_t i = 0; i < accumulator.b2.size(); ++i)
    accumulator.b2[i] += scale * gradient.b2[i];
}

void
applySgd(FactorState& state, const FactorState& gradient, double scale)
{
  for (std::size_t i = 0; i < state.a1.size(); ++i) state.a1[i] -= scale * gradient.a1[i];
  for (std::size_t i = 0; i < state.b1.size(); ++i) state.b1[i] -= scale * gradient.b1[i];
  for (std::size_t i = 0; i < state.a2.size(); ++i) state.a2[i] -= scale * gradient.a2[i];
  for (std::size_t i = 0; i < state.b2.size(); ++i) state.b2[i] -= scale * gradient.b2[i];
}

void
gatherRows(const std::vector<double>& features, const std::vector<double>& labels,
           const std::vector<std::size_t>& rows, std::vector<double>& rowFeatures,
           std::vector<double>& rowLabels)
{
  rowFeatures.clear();
  rowLabels.clear();
  for (const auto row : rows) {
    rowFeatures.insert(rowFeatures.end(),
      features.begin() + static_cast<std::ptrdiff_t>(row * static_cast<std::size_t>(kFeatureWidth)),
      features.begin() +
        static_cast<std::ptrdiff_t>((row + 1) * static_cast<std::size_t>(kFeatureWidth)));
    rowLabels.insert(rowLabels.end(),
      labels.begin() + static_cast<std::ptrdiff_t>(row * static_cast<std::size_t>(kLabelWidth)),
      labels.begin() +
        static_cast<std::ptrdiff_t>((row + 1) * static_cast<std::size_t>(kLabelWidth)));
  }
}

/** Summed factor gradient of `rows` contiguous rows at one fixed state, with
 * no division and no update. */
FactorState
referenceGradient(const FactorState& state, const std::vector<double>& features,
                  const std::vector<double>& labels, std::size_t rows)
{
  const auto weights = effectiveWeights(state);
  return factorGradient(effectiveGradient(weights, features, labels, rows), state);
}

/** Wrong aggregation A: the mean of the per-role means instead of one
 * division by the total valid sample count. */
FactorState
referencePerRoleMean(const ReplicaLayout& layout, const std::vector<double>& features,
                     const std::vector<double>& labels)
{
  FactorState state = initialFactorState();
  std::vector<double> rowFeatures;
  std::vector<double> rowLabels;
  for (std::uint64_t step = 0; step < layout.steps; ++step) {
    FactorState accumulated = zeroFactorState();
    for (std::uint64_t role = 0; role < layout.replicas; ++role) {
      const auto& rows = layout.roleStepRows[role][step];
      gatherRows(features, labels, rows, rowFeatures, rowLabels);
      addScaled(accumulated, referenceGradient(state, rowFeatures, rowLabels, rows.size()),
                1.0 / static_cast<double>(rows.size()));
    }
    applySgd(state, accumulated, kLearningRate / static_cast<double>(layout.replicas));
  }
  return state;
}

/** Wrong delivery B: every role delivers role 0's shard rows for the same
 * step, so the step's sample set is role 0's rows counted once per role. */
FactorState
referenceForeignShard(const ReplicaLayout& layout, const std::vector<double>& features,
                      const std::vector<double>& labels)
{
  FactorState state = initialFactorState();
  std::vector<double> rowFeatures;
  std::vector<double> rowLabels;
  for (std::uint64_t step = 0; step < layout.steps; ++step) {
    const auto& rows = layout.roleStepRows[0][step];
    gatherRows(features, labels, rows, rowFeatures, rowLabels);
    const auto gradient = referenceGradient(state, rowFeatures, rowLabels, rows.size());
    FactorState accumulated = zeroFactorState();
    for (std::uint64_t role = 0; role < layout.replicas; ++role)
      addScaled(accumulated, gradient, 1.0);
    applySgd(state, accumulated,
             kLearningRate / (static_cast<double>(layout.replicas) *
                              static_cast<double>(rows.size())));
  }
  return state;
}

// ---------------------------------------------------------------------------
// FedAvg layout and its independent FP64 reference.
// ---------------------------------------------------------------------------

/** Sample counts of one FedAvg role. Every role owns at least three local
 *  batches and a tail batch that is not a full batch, and no two roles own the
 *  same count, so weighting by sample count stays distinguishable from the mean
 *  of the per-role deltas and a dropped tail changes the result. */
std::vector<std::uint64_t>
fedAvgRoleCounts(std::uint64_t replicas)
{
  if (replicas < 2 || replicas > kMaxReplicas)
    throw std::runtime_error("a FedAvg layout needs between two and " +
                             std::to_string(kMaxReplicas) + " Provider roles");
  std::vector<std::uint64_t> counts;
  for (std::uint64_t role = 0; role < replicas; ++role)
    counts.push_back(5 + 2 * role);
  return counts;
}

struct FedAvgLayout
{
  std::uint64_t replicas = 0;
  std::uint64_t rounds = 0;
  /** Per role, the global rows of its own immutable shard, in shard order. */
  std::vector<std::vector<std::size_t>> roleRows;
  std::uint64_t totalRows = 0;
};

FedAvgLayout
buildFedAvgLayout(std::uint64_t replicas, std::uint64_t rounds)
{
  FedAvgLayout layout;
  layout.replicas = replicas;
  layout.rounds = rounds;
  std::size_t cursor = 0;
  for (const auto count : fedAvgRoleCounts(replicas)) {
    std::vector<std::size_t> rows;
    for (std::uint64_t index = 0; index < count; ++index)
      rows.push_back(cursor++);
    layout.roleRows.push_back(std::move(rows));
  }
  layout.totalRows = cursor;
  return layout;
}

/** The four trainable factor groups in layout order. */
std::vector<double>*
factorGroup(FactorState& state, std::size_t index)
{
  switch (index) {
    case 0: return &state.a1;
    case 1: return &state.b1;
    case 2: return &state.a2;
    default: return &state.b2;
  }
}

const std::vector<double>*
factorGroup(const FactorState& state, std::size_t index)
{
  switch (index) {
    case 0: return &state.a1;
    case 1: return &state.b1;
    case 2: return &state.a2;
    default: return &state.b2;
  }
}

/** One member's local epoch from `start`: per-batch mean gradient applied
 *  immediately by plain SGD without momentum, in shard order, with the tail
 *  batch kept unless `keepTail` is false. */
FactorState
fedAvgLocalEpoch(const FactorState& start, const std::vector<double>& features,
                 const std::vector<double>& labels, const std::vector<std::size_t>& rows,
                 bool keepTail, std::uint64_t* usedRows)
{
  FactorState local = start;
  std::vector<double> rowFeatures;
  std::vector<double> rowLabels;
  std::uint64_t used = 0;
  std::size_t offset = 0;
  while (offset < rows.size()) {
    const auto count = std::min<std::size_t>(static_cast<std::size_t>(BATCH_ROWS),
                                             rows.size() - offset);
    if (!keepTail && count < static_cast<std::size_t>(BATCH_ROWS))
      break;
    const std::vector<std::size_t> batch(rows.begin() + static_cast<std::ptrdiff_t>(offset),
                                         rows.begin() + static_cast<std::ptrdiff_t>(offset + count));
    gatherRows(features, labels, batch, rowFeatures, rowLabels);
    addScaled(local, referenceGradient(local, rowFeatures, rowLabels, count),
              -kLearningRate / static_cast<double>(count));
    used += count;
    offset += count;
  }
  if (usedRows != nullptr)
    *usedRows = used;
  return local;
}

/** The delivered FedAvg result and the wrong aggregations it must differ from. */
enum class FedAvgVariant
{
  /** theta' = theta_t + sum(n_i * delta_i) / sum(n_i), coordinator included. */
  SampleCount,
  /** Wrong: every delta weighted equally, sample counts ignored. */
  EqualWeight,
  /** Wrong: the coordinator's own contribution left out of the average. */
  CoordinatorExcluded,
  /** Wrong: every member drops its tail batch and reports the rows it used. */
  DroppedTail,
  /** Wrong: the composed weight delta is averaged instead of the A and B
   *  deltas, and re-projected onto B alone. */
  ProductSpace,
};

FactorState
referenceFedAvg(const FedAvgLayout& layout, const std::vector<double>& features,
                const std::vector<double>& labels, FedAvgVariant variant)
{
  FactorState state = initialFactorState();
  for (std::uint64_t round = 0; round < layout.rounds; ++round) {
    // Every member starts this round from the same committed theta_t.
    const FactorState theta = state;
    std::vector<FactorState> locals;
    std::vector<std::uint64_t> counts;
    for (std::uint64_t role = 0; role < layout.replicas; ++role) {
      std::uint64_t used = 0;
      locals.push_back(fedAvgLocalEpoch(theta, features, labels, layout.roleRows[role],
                                        variant != FedAvgVariant::DroppedTail, &used));
      counts.push_back(used);
    }

    double total = 0.0;
    for (std::uint64_t role = 0; role < layout.replicas; ++role) {
      if (variant == FedAvgVariant::CoordinatorExcluded && role == 0)
        continue;
      total += variant == FedAvgVariant::EqualWeight ? 1.0 : static_cast<double>(counts[role]);
    }

    FactorState next = theta;
    if (variant == FedAvgVariant::ProductSpace) {
      const auto base = effectiveWeights(theta);
      std::vector<double> dw1(base.w1.size(), 0.0);
      std::vector<double> dw2(base.w2.size(), 0.0);
      for (std::uint64_t role = 0; role < layout.replicas; ++role) {
        const auto local = effectiveWeights(locals[role]);
        const double weight = static_cast<double>(counts[role]);
        for (std::size_t i = 0; i < dw1.size(); ++i)
          dw1[i] += weight * (local.w1[i] - base.w1[i]);
        for (std::size_t i = 0; i < dw2.size(); ++i)
          dw2[i] += weight * (local.w2[i] - base.w2[i]);
      }
      double normA1 = 0.0;
      double normA2 = 0.0;
      for (const auto value : theta.a1) normA1 += value * value;
      for (const auto value : theta.a2) normA2 += value * value;
      for (std::int64_t j = 0; j < kHiddenWidth; ++j) {
        double projection = 0.0;
        for (std::int64_t k = 0; k < kFeatureWidth; ++k)
          projection += (dw1[static_cast<std::size_t>(k * kHiddenWidth + j)] / total) *
                        theta.a1[static_cast<std::size_t>(k)];
        next.b1[static_cast<std::size_t>(j)] += projection / (kAlphaOverRank * normA1);
      }
      for (std::int64_t j = 0; j < kLabelWidth; ++j) {
        double projection = 0.0;
        for (std::int64_t a = 0; a < kHiddenWidth; ++a)
          projection += (dw2[static_cast<std::size_t>(a * kLabelWidth + j)] / total) *
                        theta.a2[static_cast<std::size_t>(a)];
        next.b2[static_cast<std::size_t>(j)] += projection / (kAlphaOverRank * normA2);
      }
      state = next;
      continue;
    }

    // Sum the weighted deltas in sealed role order and divide exactly once.
    FactorState accumulated = zeroFactorState();
    for (std::uint64_t role = 0; role < layout.replicas; ++role) {
      if (variant == FedAvgVariant::CoordinatorExcluded && role == 0)
        continue;
      const double weight = variant == FedAvgVariant::EqualWeight
        ? 1.0 : static_cast<double>(counts[role]);
      for (std::size_t group = 0; group < 4; ++group) {
        const auto& from = *factorGroup(locals[role], group);
        const auto& base = *factorGroup(theta, group);
        auto& into = *factorGroup(accumulated, group);
        for (std::size_t i = 0; i < into.size(); ++i)
          into[i] += weight * (from[i] - base[i]);
      }
    }
    for (std::size_t group = 0; group < 4; ++group) {
      const auto& base = *factorGroup(theta, group);
      const auto& sum = *factorGroup(accumulated, group);
      auto& into = *factorGroup(next, group);
      for (std::size_t i = 0; i < into.size(); ++i)
        into[i] = base[i] + sum[i] / total;
    }
    state = next;
  }
  return state;
}

NativeJson
parameterTableJson(const FactorState& state)
{
  NativeJson parameters = NativeJson::array();
  const std::vector<std::pair<std::string, const std::vector<double>*>> ordered{
    {"A1", &state.a1}, {"B1", &state.b1}, {"A2", &state.a2}, {"B2", &state.b2}};
  for (const auto& [name, values] : ordered) {
    NativeJson row = NativeJson::array();
    for (const auto value : *values)
      row.push_back(value);
    parameters.push_back(NativeJson{{"name", name}, {"values", row}});
  }
  return parameters;
}

enum class AdamWVariant
{
  CENTRALIZED,
  PER_ROLE_MEAN,
  FOREIGN_SHARD,
  RESET_MOMENTS
};

/** Independent FP64 run over the original global sequence. Weighting the rows in
 * the loss mask also gives discriminators for two incorrect DP reductions. */
NativeJson
referenceAdamW(const std::vector<double>& features, const std::vector<double>& labels,
               const std::vector<double>& evaluation, AdamWVariant variant)
{
  const auto initial = training_fixture::mlpInitialValues(false);
  training_fixture::MlpReference state{toDouble(initial[0]), toDouble(initial[1]),
                                       toDouble(initial[2]), toDouble(initial[3])};
  std::array<training_fixture::AdamWReferenceState, 4> moments;
  for (std::size_t step = 0; step < 4; ++step) {
    if (variant == AdamWVariant::RESET_MOMENTS && step == CHECKPOINT_STEP)
      moments = {};
    const auto x = features.begin() + step * 10 * kFeatureWidth;
    const auto y = labels.begin() + step * 10 * kLabelWidth;
    std::vector<double> mask(10, 1.0 / 10);
    if (variant == AdamWVariant::PER_ROLE_MEAN || variant == AdamWVariant::FOREIGN_SHARD) {
      const bool equal = variant == AdamWVariant::PER_ROLE_MEAN;
      std::fill_n(mask.begin(), 3, equal ? 0.5 / 3 : 1.0 / 3);
      std::fill(mask.begin() + 3, mask.end(), equal ? 0.5 / 7 : 0.0);
    }
    const auto gradient = training_fixture::mlpGradient(
      state, {x, x + 10 * kFeatureWidth}, {y, y + 10 * kLabelWidth}, mask, 10);
    const auto update = [&moments] (std::size_t index, std::vector<double>& values,
                                   const std::vector<double>& gradients) {
      values = training_fixture::adamwUpdate(values, gradients, 0.001, 0.9, 0.999,
                                             1e-8, 0.01, moments[index]);
    };
    update(0, state.w1, gradient.w1);
    update(1, state.b1, gradient.b1);
    update(2, state.w2, gradient.w2);
    update(3, state.b2, gradient.b2);
  }
  const auto prediction = training_fixture::mlpForward(
    state, evaluation, std::vector<double>(kSampleCapacity * kLabelWidth),
    std::vector<double>(kSampleCapacity, 1.0), kSampleCapacity);
  return NativeJson{
    {"steps", 4},
    {"parameters", NativeJson::array({
      NativeJson{{"name", "W1"}, {"values", state.w1}},
      NativeJson{{"name", "b1"}, {"values", state.b1}},
      NativeJson{{"name", "W2"}, {"values", state.w2}},
      NativeJson{{"name", "b2"}, {"values", state.b2}}})},
    {"logits", prediction.logits}};
}

// Retain a bounded decision history on every role, including runs with no snapshots.
void
configureDecisionLog(NativeJson& config, const std::filesystem::path& root, std::size_t role)
{
  const auto decisions = root / ("provider-decisions-" + std::to_string(role));
  nativeTrainingRequireRestrictedDirectory(decisions);
  config["decision_log_dir"] = decisions.string();
  config["decision_request_validity_ms"] = 1800000;
  config["decision_replay_window_ms"] = 60000;
  config["decision_max_records"] = 256;
}

std::filesystem::path
writeDerivedRequesterConfig(const std::filesystem::path& deployment, const NativeJson& catalog,
                            const std::filesystem::path& destination);

#include "tests/fixtures/spec294/qwen-probe-branch.hpp"

int
runPrepare(const PrepareArguments& options)
{
  const auto root = absolutePath(options.workRoot);
  const std::vector<std::string> providerIdentities = options.providerIdentities.empty()
    ? std::vector<std::string>{"/ndnsf-di-training/provider"}
    : options.providerIdentities;
  const auto replicas = static_cast<std::uint64_t>(providerIdentities.size());
  if (replicas > kMaxReplicas)
    throw std::runtime_error("this probe lays out at most " + std::to_string(kMaxReplicas) +
                             " Provider roles");
  if (std::set<std::string>(providerIdentities.begin(), providerIdentities.end()).size() !=
      providerIdentities.size())
    throw std::runtime_error("every Provider identity of one work root must be distinct");
  const bool isQwen = options.dataset == "qwen";
  const bool fedAvg = options.mode == "fedavg";
  if (isQwen && (options.dataDirectory.empty() || !qwen_probe::supportsReplicas(replicas) ||
                 options.adamwResume ||
                 (fedAvg && (replicas != 4 || !qwen_probe::dividesLocalSteps(options.rounds)))))
    throw std::invalid_argument("Qwen requires --data-dir and DP-1/2/4 or FedAvg-4");
  if (options.hierarchical && replicas != 4)
    throw std::invalid_argument("--hierarchical requires four Providers");
  if (!isQwen && replicas > 1 &&
      std::find(kSupportedSteps.begin(), kSupportedSteps.end(), options.steps) == kSupportedSteps.end())
    throw std::runtime_error("a multi-Provider layout needs --steps 1, 2 or 4");
  if (options.mode != "sync-dp" && !fedAvg)
    throw std::runtime_error("--mode must be sync-dp or fedavg");
  if (options.adamwResume && (fedAvg || replicas != 2 || options.steps != 4))
    throw std::runtime_error("--adamw-resume needs two sync-dp Providers and four steps");
  if (fedAvg && !isQwen) {
    if (replicas < 2)
      throw std::runtime_error("a FedAvg work root needs one --provider-identity per role");
    if (std::find(kSupportedRounds.begin(), kSupportedRounds.end(), options.rounds) ==
        kSupportedRounds.end())
      throw std::runtime_error("a FedAvg layout needs --rounds 1, 2 or 3");
  }

  const auto modelsDirectory = root / "models";
  const auto catalogDirectory = root / "catalog";
  const auto shardRoot = root / "shards";
  const auto materialDirectory = root / "program-material";
  for (const auto& directory : {modelsDirectory, catalogDirectory, shardRoot, materialDirectory})
    std::filesystem::create_directories(directory);

  // Graphs and catalogs.
  std::optional<qwen_probe::Recipe> recipe;
  if (isQwen) {
    recipe = qwen_probe::readRecipe(options.dataDirectory, replicas);
    if (options.hierarchical && recipe->reference.count("lookahead_roles"))
      throw std::invalid_argument("Qwen lookahead requires flat FedAvg");
    if (options.hierarchical && recipe->reference.value("optimizer", std::string{}) == "local-adamw")
      throw std::invalid_argument("Qwen local AdamW requires flat FedAvg");
    if ((recipe->hasInterval && recipe->reference.at("mode") != options.mode) ||
        (fedAvg && (!recipe->hasInterval || recipe->reference.at("rounds") != options.rounds)))
      throw std::invalid_argument("Qwen recipe and --mode or --rounds disagree");
  }
  const bool twoBlocks = recipe && recipe->schema == qwen_probe::TWO_BLOCK_SCHEMA;
  if (options.compactShards && !twoBlocks)
    throw std::invalid_argument("--compact-shards requires qwen-two-block-lora-v1");
  const std::string stem = isQwen
    ? (twoBlocks ? "qwen-two-block-" : recipe->schema == qwen_probe::UP_DOWN_SCHEMA
       ? "qwen-up-down-" : "qwen-down-") + recipe->digest.substr(7)
    : options.adamwResume ? "probe-adamw" : "probe";
  const auto dataPrefix = options.requesterIdentity + "/training/" + stem;
  const auto limits = isQwen ? qwen_probe::catalogLimits(recipe->schema) : CatalogLimits{};
  const auto training = isQwen ? writeSourceCatalog(
    modelsDirectory, stem + "-train", dataPrefix + "/train",
    recipe->train, "weight_only_int4", limits) : writeSourceCatalog(
    modelsDirectory, stem + "-train", dataPrefix + "/train",
    options.adamwResume ? training_fixture::mlpTrainingModel(false) : trainingModel());
  const auto prediction = isQwen ? writeSourceCatalog(
    modelsDirectory, stem + "-predict", dataPrefix + "/predict",
    recipe->predict, "weight_only_int4", limits) : writeSourceCatalog(
    modelsDirectory, stem + "-predict", dataPrefix + "/predict",
    options.adamwResume ? training_fixture::mlpPredictionModel(false) : predictionModel());
  const auto trainingCatalogPath = catalogDirectory / "train-catalog.json";
  const auto predictionCatalogPath = catalogDirectory / "predict-catalog.json";
  writeFile(trainingCatalogPath, nativeCanonicalJson(training.catalog));
  writeFile(predictionCatalogPath, nativeCanonicalJson(prediction.catalog));

  // Program, sealed frozen-base digest and encoded program material.
  TrainingProgram program(
    kTrainingModelKey, kPredictionModelKey,
    isQwen ? std::move(recipe->programLayout) :
    options.adamwResume ? training_fixture::mlpLayout(false) : probeLayout(),
    isQwen ? std::move(recipe->initial) :
    options.adamwResume ? training_fixture::mlpInitialValues(false) : probeInitialValues(),
    isQwen ? qwen_probe::frozenDigest(recipe->schema) : "");
  const auto trainingFile = modelsDirectory / (stem + "-train.onnx");
  const auto predictionFile = modelsDirectory / (stem + "-predict.onnx");
  const auto trainingBytes = toBytes(readFile(trainingFile));
  const auto predictionBytes = toBytes(readFile(predictionFile));
  const auto frozenBaseDigest = program.validateSource(trainingBytes, &predictionBytes);
  const auto material = encodeTrainingProgramMaterial(program);
  if (material.size() > (1U << 20))
    throw std::runtime_error("program material exceeds the Provider budget");
  const auto materialPath = materialDirectory / (program.digest() + ".json");
  writeFile(materialPath, material);

  // One immutable Provider-local shard document per role. A single role keeps
  // the caller's shard identity and the whole global sample set in file order,
  // so its material stays exactly what the single-replica path wrote.
  const auto layout = isQwen ? std::move(recipe->layout)
                             : buildReplicaLayout(replicas, replicas == 1 ? 4 : options.steps);
  const auto fedAvgLayout = fedAvg && !isQwen ? buildFedAvgLayout(replicas, options.rounds)
                                             : FedAvgLayout{};
  const auto features = isQwen ? std::move(recipe->features) :
                        fedAvg ? shardFeaturesFor(fedAvgLayout.totalRows) : shardFeatures();
  const auto labels = isQwen ? std::move(recipe->labels) :
                      fedAvg ? shardLabelsFor(fedAvgLayout.totalRows) : shardLabels();
  const auto geometry = nativeTrainingGeometryFromLayout(program.layout());
  // Global rows of each role's own shard, in shard order. A FedAvg role owns
  // its whole shard; a DP role owns its per-step ranges in step order.
  std::vector<std::vector<std::size_t>> roleShardRows(replicas);
  for (std::uint64_t role = 0; role < replicas; ++role) {
    if (fedAvg && !isQwen) {
      roleShardRows[role] = fedAvgLayout.roleRows[role];
      continue;
    }
    for (const auto& stepRows : layout.roleStepRows[role])
      roleShardRows[role].insert(roleShardRows[role].end(), stepRows.begin(), stepRows.end());
  }
  struct RoleShard
  {
    std::string id;
    std::string digest;
    std::filesystem::path path;
    std::uint64_t rows = 0;
    std::uint64_t maxBytes = 0;
  };
  std::vector<RoleShard> roleShards;
  for (std::uint64_t role = 0; role < replicas; ++role) {
    const auto id = roleShardId(options, replicas, role);
    const auto& rows = roleShardRows[role];
    // Divide the same 384 MiB sequence budget in proportion to each role's rows.
    std::uint64_t maxShardBytes = twoBlocks
      ? (384ULL << 20) * rows.size() / (layout.rowsPerStep * layout.steps)
      : isQwen ? 32U << 20 : 1U << 20;
    if (options.compactShards) {
      // Both matrix headers fit in 1 KiB with the longest permitted id and version.
      const auto cells = rows.size() * (geometry.featureWidth + geometry.labelWidth);
      maxShardBytes = std::min<std::uint64_t>(maxShardBytes, cells * sizeof(float) + 1024);
    }
    const auto writeShard = [&] (const auto& wire) {
      if (wire.size() > maxShardBytes)
        throw std::runtime_error("training shard exceeds the Provider budget");
      const auto digest = nativePlanningDigest(
        reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size());
      const auto path = shardRoot / id / (options.shardVersion + ".shard");
      writeFile(path, {reinterpret_cast<const char*>(wire.data()), wire.size()});
      roleShards.push_back({id, digest, path, static_cast<std::uint64_t>(rows.size()),
                            maxShardBytes});
    };
    if (options.compactShards) {
      // readRecipe stores each role's consecutive steps in one contiguous slice.
      if (rows.empty() || rows.size() != layout.roleRows.at(role) ||
          std::adjacent_find(rows.begin(), rows.end(),
            [] (auto a, auto b) { return b != a + 1; }) != rows.end())
        throw std::runtime_error("Qwen compact shard requires contiguous role rows");
      const auto matrix = [&rows] (const std::vector<float>& values, std::size_t width) {
        if (rows.back() >= values.size() / width)
          throw std::runtime_error("Qwen compact shard exceeds the source matrix");
        return ndn::span<const float>(values.data() + rows.front() * width, rows.size() * width);
      };
      writeShard(encodeTrainingShardV2(id, options.shardVersion, geometry,
                                       matrix(features, geometry.featureWidth),
                                       matrix(labels, geometry.labelWidth)));
      continue;
    }
    NativeJson shardDocument{
      {"schema", TRAINING_PROVIDER_SHARD_SCHEMA_V1},
      {"id", id},
      {"version", options.shardVersion},
      {"feature_width", geometry.featureWidth},
      {"label_width", geometry.labelWidth},
      {"samples", NativeJson::array()}};
    {
      for (const auto row : rows) {
        NativeJson featureRow = NativeJson::array();
        featureRow.get_ref<NativeJson::array_t&>().reserve(geometry.featureWidth);
        NativeJson labelRow = NativeJson::array();
        for (std::size_t column = 0; column < geometry.featureWidth; ++column)
          featureRow.push_back(static_cast<double>(features.at(row * geometry.featureWidth + column)));
        for (std::size_t column = 0; column < geometry.labelWidth; ++column)
          labelRow.push_back(static_cast<double>(labels.at(row * geometry.labelWidth + column)));
        NativeJson sample;
        sample["features"] = std::move(featureRow);
        sample["labels"] = std::move(labelRow);
        shardDocument["samples"].push_back(std::move(sample));
      }
    }
    writeShard(nativeCanonicalJson(shardDocument));
  }

  // One Provider-local training configuration per role, authorizing its own shard and the update
  // receivers its sealed edges need. A single-replica plan publishes no
  // update object, so it authorizes no update receiver.
  std::vector<std::filesystem::path> trainingConfigPaths;
  std::vector<std::filesystem::path> saveDirectories;
  std::vector<std::filesystem::path> cacheDirectories;
  std::vector<std::vector<std::string>> roleReceivers;
  for (std::uint64_t role = 0; role < replicas; ++role) {
    const auto saveDirectory = replicas == 1
      ? root / "provider-save"
      : root / ("provider-save-" + std::to_string(role));
    const auto providerCache = replicas == 1
      ? root / "provider-artifact-cache"
      : root / ("provider-artifact-cache-" + std::to_string(role));
    if (options.adamwResume)
      nativeTrainingRequireRestrictedDirectory(saveDirectory);
    else
      std::filesystem::create_directories(saveDirectory);
    std::filesystem::create_directories(providerCache);

    std::vector<std::string> receivers;
    const auto mode = fedAvg ? TrainingReplicaMode::FedAvg : TrainingReplicaMode::SyncDp;
    for (auto other : nativeTrainingReaderRoleIndexes(mode, replicas, options.hierarchical, role))
      receivers.push_back(providerIdentities.at(other));
    std::sort(receivers.begin(), receivers.end());

    NativeTrainingOfferGrantV1 grant;
    grant.requesterIdentity = options.requesterIdentity;
    grant.programDigest = program.digest();
    grant.trainingSourceDigest = training.sourceDigest;
    grant.trainingGraphDigest = training.graphDigest;
    grant.shards = {{roleShards[role].id, options.shardVersion, roleShards[role].digest}};
    grant.updateReceivers = receivers;
    NativeJson permissions = NativeJson::array();
    permissions.push_back(nativeParseJson(grant.canonicalJson()));
    NativeJson trainingConfig = NativeJson::object();
    trainingConfig["schema"] = "ndnsf-di-local-training-config-v1";
    trainingConfig["shard_root"] = shardRoot.string();
    trainingConfig["save_dir"] = saveDirectory.string();
    trainingConfig["max_shard_samples"] = roleShards[role].rows;
    trainingConfig["max_shard_bytes"] = roleShards[role].maxBytes;
    trainingConfig["max_program_material_bytes"] = static_cast<std::uint64_t>(1U << 20);
    trainingConfig["shard_permissions"] = permissions;
    trainingConfig["program_material_dir"] = materialDirectory.string();
    configureDecisionLog(trainingConfig, root, role);
    if (options.adamwResume && role == 0) {
      trainingConfig["save_quota_bytes"] = 4U << 20;
      trainingConfig["save_validity_ms"] = 1800000;
      trainingConfig["saver_identity"] = providerIdentities[role];
      trainingConfig["producer_prefix"] = providerIdentities[role] + "/training";
    }
    const auto trainingConfigPath = replicas == 1
      ? root / "provider-training.json"
      : root / ("provider-training-" + std::to_string(role) + ".json");
    writeFile(trainingConfigPath, nativeCanonicalJson(trainingConfig));

    trainingConfigPaths.push_back(trainingConfigPath);
    saveDirectories.push_back(saveDirectory);
    cacheDirectories.push_back(providerCache);
    roleReceivers.push_back(std::move(receivers));
  }

  // Independent FP64 reference for every supported step count. The global
  // per-step sample set does not depend on the replica degree, so one
  // centralized reference serves every degree.
  const auto referenceFeatures = isQwen ? std::vector<double>{} : toDouble(features);
  const auto referenceLabels = isQwen ? std::vector<double>{} : toDouble(labels);
  const auto evaluation = toDouble(predictionFeatures());
  NativeJson scenarios = NativeJson::array();
  NativeJson alternatives = NativeJson::object();
  if (options.adamwResume) {
    const auto run = [&] (AdamWVariant variant) {
      return referenceAdamW(referenceFeatures, referenceLabels, evaluation, variant);
    };
    scenarios.push_back(run(AdamWVariant::CENTRALIZED));
    alternatives = NativeJson{
      {"steps", 4},
      {"per_role_mean", run(AdamWVariant::PER_ROLE_MEAN).at("parameters")},
      {"foreign_shard", run(AdamWVariant::FOREIGN_SHARD).at("parameters")},
      {"reset_moments", run(AdamWVariant::RESET_MOMENTS).at("parameters")}};
  }
  else if (!fedAvg && !isQwen) {
    for (const auto steps : kSupportedSteps) {
      const auto rowsPerStep = static_cast<std::size_t>(SHARD_ROWS / steps);
      FactorState state = initialFactorState();
      for (std::uint64_t step = 0; step < steps; ++step) {
        const auto begin = static_cast<std::size_t>(step * rowsPerStep);
        const std::vector<double> stepFeatures(
          referenceFeatures.begin() + static_cast<std::ptrdiff_t>(begin * kFeatureWidth),
          referenceFeatures.begin() + static_cast<std::ptrdiff_t>((begin + rowsPerStep) * kFeatureWidth));
        const std::vector<double> stepLabels(
          referenceLabels.begin() + static_cast<std::ptrdiff_t>(begin * kLabelWidth),
          referenceLabels.begin() + static_cast<std::ptrdiff_t>((begin + rowsPerStep) * kLabelWidth));
        state = referenceStep(state, stepFeatures, stepLabels, rowsPerStep);
      }
      const auto logits = forwardLogits(effectiveWeights(state),
                                        forwardHidden(effectiveWeights(state), evaluation,
                                                      static_cast<std::size_t>(kSampleCapacity)),
                                        static_cast<std::size_t>(kSampleCapacity));
      NativeJson expectedLogits = NativeJson::array();
      for (const auto value : logits)
        expectedLogits.push_back(value);
      scenarios.push_back(NativeJson{{"steps", steps},
                                     {"parameters", parameterTableJson(state)},
                                     {"logits", expectedLogits}});
    }
  }
  // Discriminating alternatives of a multi-replica layout. They are computed
  // by the same independent FP64 loops and must never match a delivered
  // result: the mean of the per-role means, and every role delivering role 0's
  // shard rows.
  if (replicas > 1 && !fedAvg && !options.adamwResume && !isQwen) {
    alternatives = NativeJson{
      {"steps", layout.steps},
      {"per_role_mean", parameterTableJson(referencePerRoleMean(layout, referenceFeatures,
                                                                referenceLabels))},
      {"foreign_shard", parameterTableJson(referenceForeignShard(layout, referenceFeatures,
                                                                  referenceLabels))}};
  }

  // Independent FP64 FedAvg expectation and its discriminating alternatives.
  // Every round starts from the same committed theta_t on every member, each
  // member runs per-batch mean SGD over its own shard with the tail batch kept,
  // and the coordinator aggregates the deltas by sample count, including its
  // own contribution, with one division.
  NativeJson fedAvgReference = NativeJson::object();
  if (fedAvg && !isQwen) {
    const auto logitsOf = [&evaluation] (const FactorState& state) {
      NativeJson row = NativeJson::array();
      for (const auto value : forwardLogits(effectiveWeights(state),
                                            forwardHidden(effectiveWeights(state), evaluation,
                                                          static_cast<std::size_t>(kSampleCapacity)),
                                            static_cast<std::size_t>(kSampleCapacity)))
        row.push_back(value);
      return row;
    };
    NativeJson fedAvgScenarios = NativeJson::array();
    for (const auto rounds : kSupportedRounds) {
      FedAvgLayout scenarioLayout = fedAvgLayout;
      scenarioLayout.rounds = rounds;
      const auto state = referenceFedAvg(scenarioLayout, referenceFeatures, referenceLabels,
                                         FedAvgVariant::SampleCount);
      fedAvgScenarios.push_back(NativeJson{{"rounds", rounds},
                                           {"parameters", parameterTableJson(state)},
                                           {"logits", logitsOf(state)}});
    }
    fedAvgReference = NativeJson{
      {"rounds", fedAvgLayout.rounds},
      {"scenarios", fedAvgScenarios},
      {"alternatives", NativeJson{
         {"equal_weight_deltas",
          parameterTableJson(referenceFedAvg(fedAvgLayout, referenceFeatures, referenceLabels,
                                             FedAvgVariant::EqualWeight))},
         {"coordinator_excluded",
          parameterTableJson(referenceFedAvg(fedAvgLayout, referenceFeatures, referenceLabels,
                                             FedAvgVariant::CoordinatorExcluded))},
         {"dropped_tail",
          parameterTableJson(referenceFedAvg(fedAvgLayout, referenceFeatures, referenceLabels,
                                             FedAvgVariant::DroppedTail))},
         {"product_space",
          parameterTableJson(referenceFedAvg(fedAvgLayout, referenceFeatures, referenceLabels,
                                             FedAvgVariant::ProductSpace))}}}};
  }
  const NativeJson reference = isQwen ? std::move(recipe->reference) : NativeJson{
    {"schema", kReferenceSchema},
    {"prediction_features", [&] {
       NativeJson row = NativeJson::array();
       for (const auto value : predictionFeatures())
         row.push_back(static_cast<double>(value));
       return row;
     }()},
    {"scenarios", scenarios},
    {"alternatives", alternatives},
    {"fedavg", fedAvgReference}};
  const auto referencePath = root / "reference.json";
  const auto referenceWire = nativeCanonicalJson(reference);
  writeFile(referencePath, referenceWire);

  NativeJson roleRows = NativeJson::array();
  for (std::uint64_t role = 0; role < replicas; ++role) {
    NativeJson stepRanges = NativeJson::array();
    if (isQwen || (replicas > 1 && !fedAvg))
      for (const auto& range : layout.roleStepRanges[role])
        stepRanges.push_back(NativeJson{{"begin", range.first}, {"count", range.second}});
    NativeJson receivers = NativeJson::array();
    for (const auto& receiver : roleReceivers[role])
      receivers.push_back(receiver);
    roleRows.push_back(NativeJson{
      {"role_index", role},
      {"provider_identity", providerIdentities[role]},
      {"shard", {{"id", roleShards[role].id}, {"version", options.shardVersion},
                 {"digest", roleShards[role].digest}, {"rows", roleShards[role].rows},
                 {"path", roleShards[role].path.string()}}},
      {"training_config", trainingConfigPaths[role].string()},
      {"save_dir", saveDirectories[role].string()},
      {"artifact_cache_dir", cacheDirectories[role].string()},
      {"update_receivers", receivers},
      {"step_ranges", stepRanges}});
  }

  auto supportedSteps = kSupportedSteps;
  auto supportedRounds = kSupportedRounds;
  if (isQwen) {
    supportedSteps.clear();
    supportedRounds.clear();
    if (fedAvg)
      supportedRounds.push_back(options.rounds);
    else
      supportedSteps.push_back(layout.steps);
  }
  const auto batchRows = !isQwen ? BATCH_ROWS :
                         recipe->hasInterval ? qwen_probe::LOCAL_BATCH_ROWS : qwen_probe::BATCH;
  NativeJson manifest{
    {"schema", kManifestSchema},
    {"training_model_key", kTrainingModelKey},
    {"prediction_model_key", kPredictionModelKey},
    {"program_canonical_json", program.canonicalJson()},
    {"program_digest", program.digest()},
    {"layout_digest", program.layoutDigest()},
    {"initializer_digest", program.initializerDigest()},
    {"frozen_base_digest", frozenBaseDigest},
    {"training_source_digest", training.sourceDigest},
    {"training_graph_digest", training.graphDigest},
    {"prediction_source_digest", prediction.sourceDigest},
    {"prediction_graph_digest", prediction.graphDigest},
    {"training_catalog", trainingCatalogPath.string()},
    {"prediction_catalog", predictionCatalogPath.string()},
    {"training_model_file", trainingFile.string()},
    {"prediction_model_file", predictionFile.string()},
    {"program_material", materialPath.string()},
    {"reference", referencePath.string()},
    {"provider_training_config", trainingConfigPaths.front().string()},
    {"shard", {{"id", roleShards.front().id}, {"version", options.shardVersion},
               {"digest", roleShards.front().digest}, {"rows", roleShards.front().rows},
               {"path", roleShards.front().path.string()}}},
    {"geometry", {{"feature_width", geometry.featureWidth},
                  {"label_width", geometry.labelWidth},
                  {"sample_capacity", geometry.sampleCapacity},
                  {"batch_rows", batchRows}}},
    {"adamw_resume", options.adamwResume},
    {"requester_identity", options.requesterIdentity},
    {"provider_identity", providerIdentities.front()},
    {"replicas", replicas},
    {"mode", fedAvg ? "fedavg" : "sync-dp"},
    {"layout_steps", fedAvg ? std::uint64_t{0} : layout.steps},
    {"layout_rounds", fedAvg ? options.rounds : std::uint64_t{0}},
    {"roles", roleRows},
    {"supported_steps", supportedSteps}, {"supported_rounds", supportedRounds}};
  if (options.hierarchical)
    manifest["hierarchical"] = true;
  if (options.compactShards)
    manifest["compact_shards"] = true;
  if (isQwen) {
    const auto heldout = nativeCanonicalJson(recipe->holdout);
    const auto heldoutPath = root / "heldout.json";
    writeFile(heldoutPath, heldout);
    manifest["dataset"] = "qwen";
    manifest["recipe_schema"] = recipe->schema;
    manifest["recipe_digest"] = recipe->digest;
    if (reference.count("global_batch"))
      manifest["global_batch"] = layout.rowsPerStep;
    manifest["base_sha256"] = qwen_probe::BASE_SHA256;
    manifest["learning_rate"] = recipe->learningRate;
    if (recipe->hasInterval) {
      manifest["optimizer"] = reference.at("optimizer");
      if (reference.count("adam_epsilon"))
        manifest["adam_epsilon"] = reference.at("adam_epsilon");
      manifest["local_steps"] = reference.at("local_steps");
      if (reference.count("lookahead_roles"))
        manifest["lookahead_roles"] = reference.at("lookahead_roles");
      if (reference.count("partition")) {
        manifest["partition"] = reference.at("partition");
        manifest["role_batch_rows"] = reference.at("role_batch_rows");
      }
    }
    else if (twoBlocks)
      manifest["adam_epsilon"] = qwen_probe::BLOCK_ADAM_EPSILON;
    manifest["reference_digest"] = nativePlanningDigest(referenceWire);
    manifest["heldout"] = heldoutPath.string();
    manifest["heldout_digest"] = nativePlanningDigest(heldout);
  }
  const auto manifestPath = root / "probe-manifest.json";
  writeFile(manifestPath, nativeCanonicalJson(manifest));

  std::cout << "PHASE prepare\n";
  if (isQwen) {
    std::cout << "DATASET qwen\nRECIPE_DIGEST " << recipe->digest
              << "\nBASE_SHA256 " << qwen_probe::BASE_SHA256 << "\n";
  }
  std::cout << "WORK_ROOT " << root.string() << "\n";
  std::cout << "PROGRAM_DIGEST " << program.digest() << "\n";
  std::cout << "LAYOUT_DIGEST " << program.layoutDigest() << "\n";
  std::cout << "INITIALIZER_DIGEST " << program.initializerDigest() << "\n";
  std::cout << "FROZEN_BASE_DIGEST " << frozenBaseDigest << "\n";
  std::cout << "TRAINING_SOURCE_DIGEST " << training.sourceDigest << "\n";
  std::cout << "TRAINING_GRAPH_DIGEST " << training.graphDigest << "\n";
  std::cout << "PREDICTION_SOURCE_DIGEST " << prediction.sourceDigest << "\n";
  std::cout << "PREDICTION_GRAPH_DIGEST " << prediction.graphDigest << "\n";
  std::cout << "SHARD id=" << roleShards.front().id << " version=" << options.shardVersion
            << " rows=" << roleShards.front().rows << " digest=" << roleShards.front().digest
            << "\n";
  std::cout << "REQUESTER_IDENTITY " << options.requesterIdentity << "\n";
  std::cout << "PROVIDER_IDENTITY " << providerIdentities.front() << "\n";
  std::cout << "REPLICAS " << replicas << "\n";
  std::cout << "LAYOUT_STEPS " << (fedAvg ? std::uint64_t{0} : layout.steps) << "\n";
  std::cout << "MODE " << (fedAvg ? "fedavg" : "sync-dp") << "\n";
  std::cout << "LAYOUT_ROUNDS " << (fedAvg ? options.rounds : std::uint64_t{0}) << "\n";
  std::cout << "MANIFEST " << manifestPath.string() << "\n";
  std::cout << "REFERENCE " << referencePath.string() << "\n";
  std::cout << "SUPPORTED_STEPS";
  for (const auto steps : supportedSteps)
    std::cout << " " << steps;
  std::cout << "\n";
  std::cout << "SUPPORTED_ROUNDS";
  for (const auto rounds : supportedRounds)
    std::cout << " " << rounds;
  std::cout << "\n";

  // Every Provider startup argument this probe knows the training path needs.
  // `--config` and `--selection-offer-key-file` are deployment-owned: this
  // probe never invents Provider credentials.
  std::cout << "PROVIDER_ARG --config <orchestration-supplied local-provider.json>\n";
  std::cout << "PROVIDER_ARG --serve\n";
  std::cout << "PROVIDER_ARG --selection-provisioned\n";
  std::cout << "PROVIDER_ARG --selection-offer-key-file <orchestration-supplied ed25519.pem>\n";
  if (replicas == 1) {
    std::cout << "PROVIDER_ARG --training-config " << trainingConfigPaths.front().string()
              << "\n";
    std::cout << "PROVIDER_ARG --artifact-cache-dir " << cacheDirectories.front().string()
              << "\n";
  }
  std::cout << "PROVIDER_ARG --offer-backend onnxruntime-cpu\n";
  std::cout << "PROVIDER_ARG --tensor-auth ecdsa-manifest\n";
  if (replicas > 1) {
    // One line per Provider identity: the per-Provider training configuration
    // and artifact cache this role must start with.
    for (std::uint64_t role = 0; role < replicas; ++role) {
      std::string receivers;
      for (const auto& receiver : roleReceivers[role]) {
        if (!receivers.empty()) receivers += ",";
        receivers += receiver;
      }
      if (receivers.empty()) receivers = "none";
      std::cout << "PROVIDER_ROLE role=" << role
                << " identity=" << providerIdentities[role]
                << " shard_id=" << roleShards[role].id
                << " shard_version=" << options.shardVersion
                << " shard_digest=" << roleShards[role].digest
                << " rows=" << roleShards[role].rows
                << " update_receivers=" << receivers
                << " training_config=" << trainingConfigPaths[role].string()
                << " save_dir=" << saveDirectories[role].string()
                << " artifact_cache_dir=" << cacheDirectories[role].string() << "\n";
      std::cout << "PROVIDER_ARG_ROLE " << role << " " << providerIdentities[role]
                << " --training-config " << trainingConfigPaths[role].string()
                << " --artifact-cache-dir " << cacheDirectories[role].string() << "\n";
      std::cout << "SHARD_ROLE role=" << role << " id=" << roleShards[role].id
                << " version=" << options.shardVersion << " rows=" << roleShards[role].rows
                << " digest=" << roleShards[role].digest << "\n";
    }
  }
  std::cout << "PROVIDER_NOTE --selection-provisioned implies --serve, provisioning and the "
               "execution lease; --training-config requires it\n";
  std::cout << "PROVIDER_NOTE in that mode the Provider starts with no startup model roles: it "
               "answers the capability hint with hasModel=true and canProvision=false only "
               "after its readiness gate passes, and role assembly is deferred until the "
               "authenticated Selection\n";
  std::cout << "PROVIDER_NOTE that readiness gate requires Controller provider permission for "
               "the served service and for " << EXECUTION_LEASE_SERVICE_NAME
            << ", plus NAC request-decryption readiness; it reads no pre-populated artifact "
               "cache and consumes no sealed asset manifest\n";
  std::cout << "PROVIDER_NOTE the deployment must supply --config and "
               "--selection-offer-key-file; this probe creates no Provider credentials\n";
  if (replicas > 1) {
    std::cout << "PROVIDER_NOTE every Provider identity needs its own --config, credential home, "
                 "offer key and recipient key; the probe prints only the training arguments\n";
  }
  std::cout << "CONTROLLER_GRANT_SERVICE " << EXECUTION_LEASE_SERVICE_NAME << "\n";
  std::cout << "CONTROLLER_NOTE the Controller policy must grant this service to the Provider "
               "identity and to the requester identity, in addition to the served service\n";

  std::cout << "VERIFY_COMMAND di-training-probe verify --work-root " << root.string()
            << " --requester-config <deployment requester.json>";
  if (fedAvg)
    std::cout << " --mode fedavg --rounds " << options.rounds;
  else
    std::cout << " --steps " << layout.steps;
  if (replicas > 1)
    std::cout << " --replicas " << replicas;
  if (options.hierarchical)
    std::cout << " --hierarchical";
  if (options.adamwResume)
    std::cout << " --adamw-resume";
  if (isQwen)
    std::cout << " --dataset qwen --check-progress";
  std::cout << "\n";
  std::cout << "PHASE prepare DONE\n";
  return 0;
}

// ---------------------------------------------------------------------------
// verify
// ---------------------------------------------------------------------------

struct VerifyArguments
{
  std::filesystem::path workRoot;
  std::filesystem::path requesterConfig;
  std::uint64_t steps = 1;
  std::uint64_t replicas = 1;
  /** "sync-dp" (default) or "fedavg". */
  std::string mode = "sync-dp";
  bool hierarchical = false;
  bool binaryOptimizerDigest = false;
  /** FedAvg round count. Ignored for a DP plan. */
  std::uint64_t rounds = 3;
  bool adamwResume = false;
  std::optional<std::string> restoreDigest;
  bool checkCli = false;
  /** "dynamic" (default) lets the planner assign Providers; "fixed" pins each
   *  role to its own Provider identity through NativeFixedProviderPlacement. */
  std::string placement = "dynamic";
  /** Select the synthetic, digits or Qwen verification contract. */
  std::string dataset = "synthetic";
  /** Directory holding optdigits.tra and optdigits.tes for --dataset digits. */
  std::filesystem::path dataDirectory;
  /** "normal" (default) runs the full acceptance checks. The other scenarios
   *  inject one failure or cancellation and then check that an ordinary
   *  inference request still succeeds. */
  std::string scenario = "normal";
  /** Delay between submitting the training request and cancelling it. */
  std::uint64_t cancelAfterMs = 1000;
  /** Print the encoded result digest so repeated runs can be compared. */
  bool printResultDigest = false;
  /** Sample and check the public training progress view. Off by default so the
   *  normal acceptance check counts stay exactly as previously recorded. */
  bool checkProgress = false;
};

/** One logical role of the plan this verify run submits. */
struct VerifyRole
{
  std::string providerIdentity;
  std::string shardId;
  std::string shardVersion;
  std::string shardDigest;
  std::uint64_t rows = 0;
  /** Per-step {begin, count} inside the role's own shard. */
  std::vector<std::pair<std::uint64_t, std::uint64_t>> stepRanges;
};

/** Only the synthetic single-role fixture can derive a new layout from --steps. */
std::vector<VerifyRole>
manifestRoles(const NativeJson& manifest, std::uint64_t replicas, std::uint64_t steps)
{
  std::vector<VerifyRole> roles;
  if (replicas == 1 && manifest.value("dataset", std::string{}) != "qwen") {
    VerifyRole role;
    role.providerIdentity = manifest.value("provider_identity", std::string{});
    const auto& shard = manifest.at("shard");
    role.shardId = shard.at("id").get<std::string>();
    role.shardVersion = shard.at("version").get<std::string>();
    role.shardDigest = shard.at("digest").get<std::string>();
    role.rows = shard.at("rows").get<std::uint64_t>();
    const auto rowsPerStep = role.rows / steps;
    if (rowsPerStep == 0 || rowsPerStep * steps != role.rows)
      throw std::runtime_error("the shard row count is not divisible by --steps");
    for (std::uint64_t step = 0; step < steps; ++step)
      role.stepRanges.push_back({step * rowsPerStep, rowsPerStep});
    roles.push_back(std::move(role));
    return roles;
  }
  const auto& rows = manifest.at("roles");
  if (!rows.is_array() || rows.size() != replicas)
    throw std::runtime_error("this work root does not carry one role per requested replica; "
                             "re-run prepare with one --provider-identity per role");
  if (manifest.at("layout_steps").get<std::uint64_t>() != steps)
    throw std::runtime_error("this work root was laid out for " +
                             std::to_string(manifest.at("layout_steps").get<std::uint64_t>()) +
                             " steps; re-run prepare with --steps " + std::to_string(steps));
  for (const auto& row : rows) {
    if (row.at("role_index").get<std::uint64_t>() != roles.size())
      throw std::runtime_error("probe manifest roles are not ascending");
    VerifyRole role;
    role.providerIdentity = row.at("provider_identity").get<std::string>();
    const auto& shard = row.at("shard");
    role.shardId = shard.at("id").get<std::string>();
    role.shardVersion = shard.at("version").get<std::string>();
    role.shardDigest = shard.at("digest").get<std::string>();
    role.rows = shard.at("rows").get<std::uint64_t>();
    const auto& ranges = row.at("step_ranges");
    if (!ranges.is_array() || ranges.size() != steps)
      throw std::runtime_error("probe manifest role has no step table for --steps " +
                               std::to_string(steps));
    for (const auto& range : ranges)
      role.stepRanges.push_back({range.at("begin").get<std::uint64_t>(),
                                 range.at("count").get<std::uint64_t>()});
    roles.push_back(std::move(role));
  }
  return roles;
}

/** FedAvg owns one shard per role. Only Qwen partitions it into round ranges. */
std::vector<VerifyRole>
manifestFedAvgRoles(const NativeJson& manifest, std::uint64_t replicas, std::uint64_t rounds)
{
  if (manifest.value("mode", std::string{}) != "fedavg")
    throw std::runtime_error("this work root was not prepared with --mode fedavg");
  if (manifest.at("layout_rounds").get<std::uint64_t>() != rounds)
    throw std::runtime_error("this work root was laid out for " +
                             std::to_string(manifest.at("layout_rounds").get<std::uint64_t>()) +
                             " rounds; re-run prepare with --rounds " + std::to_string(rounds));
  const auto& rows = manifest.at("roles");
  if (!rows.is_array() || rows.size() != replicas)
    throw std::runtime_error("this work root does not carry one role per requested replica; "
                             "re-run prepare with one --provider-identity per role");
  std::vector<VerifyRole> roles;
  for (const auto& row : rows) {
    if (row.at("role_index").get<std::uint64_t>() != roles.size())
      throw std::runtime_error("probe manifest roles are not ascending");
    VerifyRole role;
    role.providerIdentity = row.at("provider_identity").get<std::string>();
    const auto& shard = row.at("shard");
    role.shardId = shard.at("id").get<std::string>();
    role.shardVersion = shard.at("version").get<std::string>();
    role.shardDigest = shard.at("digest").get<std::string>();
    role.rows = shard.at("rows").get<std::uint64_t>();
    if (manifest.value("dataset", std::string{}) == "qwen") {
      for (const auto& range : row.at("step_ranges"))
        role.stepRanges.push_back({range.at("begin").get<std::uint64_t>(),
                                   range.at("count").get<std::uint64_t>()});
    }
    roles.push_back(std::move(role));
  }
  return roles;
}

const std::vector<std::string> kRelativeFileKeys{
  "trust_schema_file", "requester_private_key_file", "authority_public_key_file",
  "authority_private_key_file", "content_key_file", "verification_key_file", "key_file",
  "tokenizer_file", "private_handle_file", "preparation_state_file"};

/** Resolve deployment-relative file references against the deployment directory
 * so a derived configuration written under the work root still finds them. */
void
absolutizePaths(NativeJson& node, const std::filesystem::path& base, const std::string& key)
{
  if (node.is_object()) {
    for (auto& entry : node.items()) {
      if (entry.key() == "public_key_files" && entry.value().is_object()) {
        for (auto& file : entry.value().items()) {
          if (file.value().is_string()) {
            const std::filesystem::path value(file.value().get<std::string>());
            if (!value.is_absolute())
              file.value() = (base / value).lexically_normal().string();
          }
        }
        continue;
      }
      absolutizePaths(entry.value(), base, entry.key());
    }
    return;
  }
  if (node.is_array()) {
    for (auto& entry : node)
      absolutizePaths(entry, base, key);
    return;
  }
  if (node.is_string() &&
      std::find(kRelativeFileKeys.begin(), kRelativeFileKeys.end(), key) !=
        kRelativeFileKeys.end()) {
    const std::filesystem::path value(node.get<std::string>());
    if (!value.is_absolute())
      node = (base / value).lexically_normal().string();
  }
}

std::filesystem::path
writeDerivedRequesterConfig(const std::filesystem::path& deployment, const NativeJson& catalog,
                            const std::filesystem::path& destination)
{
  auto root = nativeParseJson(readFile(deployment));
  if (!root.is_object() || root.value("schema", std::string{}) !=
      "ndnsf-di-native-requester-v1")
    throw std::runtime_error("requester configuration is not ndnsf-di-native-requester-v1");
  absolutizePaths(root, absolutePath(deployment).parent_path(), "");
  root["catalog"] = catalog;
  writeFile(destination, nativeCanonicalJson(root));
  return destination;
}


// ---------------------------------------------------------------------------
// Failure and cancellation scenarios (synthetic fixture only)
// ---------------------------------------------------------------------------

/** One ordinary prediction request through the installed inference path, with
 *  the initial (zero-B) adapter that reproduces the frozen base. It checks the
 *  logits against the independent FP64 reference. */
bool
ordinaryInferenceAfterFailure(User& user, const std::string& providerIdentity,
                              const std::string& label, Report& report)
{
  const auto predictionModel = user.prepare(kPredictionModelKey, PrepareOptions{});
  NamedTensor features;
  features.name = "X";
  features.elementType = TensorElementType::Float32;
  features.shape = {kSampleCapacity, kFeatureWidth};
  const auto evaluation = predictionFeatures();
  features.payload.resize(evaluation.size() * sizeof(float));
  std::copy(evaluation.begin(), evaluation.end(), reinterpret_cast<float*>(features.payload.data()));
  std::vector<NamedTensor> tensors;
  tensors.push_back(features);
  const auto append = [&tensors] (const std::string& name,
                                  std::initializer_list<std::int64_t> shape,
                                  const std::vector<float>& values) {
    NamedTensor tensor;
    tensor.name = name;
    tensor.elementType = TensorElementType::Float32;
    tensor.shape.assign(shape.begin(), shape.end());
    tensor.payload.resize(values.size() * sizeof(float));
    std::copy(values.begin(), values.end(), reinterpret_cast<float*>(tensor.payload.data()));
    tensors.push_back(std::move(tensor));
  };
  append("A1", {1, kFeatureWidth}, initialA1());
  append("B1", {kHiddenWidth, 1}, std::vector<float>(static_cast<std::size_t>(kHiddenWidth), 0.0f));
  append("A2", {1, kHiddenWidth}, initialA2());
  append("B2", {kLabelWidth, 1}, std::vector<float>(static_cast<std::size_t>(kLabelWidth), 0.0f));
  const auto input = Input::inlineBytes(encodeTensorBundle(tensors));
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(120000);
  options.ackTimeout = std::chrono::milliseconds(30000);
  options.outputMode = "FULL";
  options.providerNames = {providerIdentity};
  try {
    const auto handle = user.request(predictionModel, input, options);
    const auto result = handle.result(std::chrono::milliseconds(120000));
    const auto bundle = decodeTensorBundle(result.payload);
    const NamedTensor* logits = nullptr;
    for (const auto& tensor : bundle)
      if (tensor.name == "logits")
        logits = &tensor;
    if (logits == nullptr) {
      report.check("scenario-ordinary-inference-" + label, false,
                   "prediction result carries no logits tensor");
      return false;
    }
    std::vector<float> values(logits->payload.size() / sizeof(float));
    std::copy(logits->payload.begin(), logits->payload.end(),
              reinterpret_cast<std::uint8_t*>(values.data()));
    const auto weights = effectiveWeights(initialFactorState());
    const auto expected = forwardLogits(weights,
      forwardHidden(weights, toDouble(evaluation), static_cast<std::size_t>(kSampleCapacity)),
      static_cast<std::size_t>(kSampleCapacity));
    const auto violation = firstViolation(values, expected, kAccumulatedAtol, kAccumulatedRtol,
                                          "logits");
    report.check("scenario-ordinary-inference-" + label, true, "");
    report.check("scenario-ordinary-reference-" + label, !violation.has_value(),
                 violation.value_or(""));
    return !violation.has_value();
  }
  catch (const std::exception& error) {
    report.check("scenario-ordinary-inference-" + label, false, describe(error));
    report.check("scenario-ordinary-reference-" + label, false,
                 "ordinary inference did not return logits");
    return false;
  }
}

/** Run one non-normal scenario: submit the training request, inject the
 *  failure or cancellation, check that no successful training result exists and
 *  that cleanup settled, then send an ordinary inference request to a surviving
 *  Provider and check its logits against the independent frozen-base reference. */
int
runSyntheticScenario(const VerifyArguments& options, Report& report, User& user,
                     std::shared_ptr<Runtime>& runtime, TrainingRequest& request,
                     const std::vector<VerifyRole>& roles,
                     const std::string& inferenceProvider)
{
  report.note("scenario=" + options.scenario + " cancelAfterMs=" +
              std::to_string(options.cancelAfterMs));
  RequestStatus finalStatus = RequestStatus::Pending;
  std::optional<Result> successResult;
  std::string failureCode;
  std::string failureDomain;
  std::string failureBoundary;
  std::string failureWhat;
  RequestDiagnostics diagnostics;
  bool cleanupSettled = false;
  bool cancelIssued = false;
  bool statusWasPendingAtCancel = false;
  RequestProgress finalProgress;

  if (options.scenario == "cancel") {
    const auto handle = user.request(std::move(request));
    const auto start = std::chrono::steady_clock::now();
    bool cancelled = false;
    while (std::chrono::steady_clock::now() - start <
           std::chrono::milliseconds(options.cancelAfterMs)) {
      if (handle.status() != RequestStatus::Pending)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    statusWasPendingAtCancel = handle.status() == RequestStatus::Pending;
    if (statusWasPendingAtCancel) {
      handle.cancel();
      cancelled = true;
      cancelIssued = true;
    }
    try {
      successResult = handle.result(std::chrono::milliseconds(120000));
    }
    catch (const DiError& error) {
      failureCode = error.code();
      failureDomain = error.domain();
      failureBoundary = error.boundary();
      failureWhat = error.what();
    }
    catch (const std::exception& error) {
      failureWhat = error.what();
    }
    finalStatus = handle.status();
    diagnostics = handle.diagnostics();
    finalProgress = handle.progress();
    cleanupSettled = handle.waitForCleanup(std::chrono::milliseconds(15000));
    report.check("scenario-cancel-issued", cancelIssued && statusWasPendingAtCancel,
                 "the training request settled before the cancel could be issued");
    report.check("scenario-cancel-status", finalStatus == RequestStatus::Cancelled,
                 "final status is not Cancelled");
    report.check("scenario-cancel-error", failureCode == "CANCELLED",
                 "cancel error code=" + failureCode + " what=" + failureWhat);
    // The public diagnostics expose the lease drain receipt; the remote
    // cancellation receipt (expected/fenced/drained roles) is logged by the
    // client as NDNSF_DI_NATIVE_CANCELLATION_RECEIPT and checked from the
    // verifier log by the host orchestration.
    report.note("leaseDrainConfirmed=" +
                (diagnostics.leaseDrainConfirmed.has_value()
                  ? std::to_string(*diagnostics.leaseDrainConfirmed) : std::string("none")) +
                " observationDropped=" + std::to_string(diagnostics.observationDropped));
    report.check("scenario-cancel-progress", finalProgress.phase == RequestPhase::CANCELLED,
                 "progress phase is not CANCELLED");
    report.note("cancel finalPhase=" + std::to_string(static_cast<int>(finalProgress.phase)) +
                " failureCode=" + failureCode + " boundary=" + failureBoundary);
  }
  else {
    const auto handle = user.request(std::move(request));
    try {
      successResult = handle.result(std::chrono::milliseconds(120000));
    }
    catch (const DiError& error) {
      failureCode = error.code();
      failureDomain = error.domain();
      failureBoundary = error.boundary();
      failureWhat = error.what();
    }
    catch (const std::exception& error) {
      failureWhat = error.what();
    }
    finalStatus = handle.status();
    diagnostics = handle.diagnostics();
    finalProgress = handle.progress();
    cleanupSettled = handle.waitForCleanup(std::chrono::milliseconds(15000));
    // The first failure boundary must be the injected condition, not a timeout
    // or an unrelated protocol error.
    std::vector<std::string> accepted;
    if (options.scenario == "missing-member")
      accepted = {"DI_NATIVE_NO_FEASIBLE_CANDIDATE",
                  "no distinct training Provider assignment"};
    else if (options.scenario == "unauthorized-shard")
      // The public error is the generic no-feasible-candidate wrapper; the
      // distinguishing reason is the placement rejection logged by the client
      // (fixed placement Provider ... does not authorize every training shard
      // of role trainer-1), which the host checks in the verifier log.
      accepted = {"DI_NATIVE_NO_FEASIBLE_CANDIDATE", "does not authorize every training shard",
                  "training shard"};
    else if (options.scenario == "inference-only-provider")
      accepted = {"was not admitted", "DI_TRAINING_NOT_AUTHORIZED", "not authorized",
                  "DI_NATIVE_NO_FEASIBLE_CANDIDATE"};
    bool matched = false;
    for (const auto& marker : accepted)
      if (failureWhat.find(marker) != std::string::npos ||
          failureBoundary.find(marker) != std::string::npos ||
          failureCode.find(marker) != std::string::npos)
        matched = true;
    report.check("scenario-expected-failure", matched && !failureCode.empty(),
                 "failure code=" + failureCode + " boundary=" + failureBoundary +
                 " what=" + failureWhat);
    report.note("failure code=" + failureCode + " domain=" + failureDomain +
                " boundary=" + failureBoundary + " what=" + failureWhat);
  }

  report.check("scenario-no-success-result", !successResult.has_value(),
               "the training request produced a successful result");
  report.check("scenario-cleanup-settled", cleanupSettled,
               "request-owned cleanup did not settle");

  // After the failure or cancellation an ordinary inference request to a
  // surviving Provider must still succeed with unchanged logits.
  ordinaryInferenceAfterFailure(user, inferenceProvider, "after-" + options.scenario, report);

  runtime->close();
  runtime->drain(std::chrono::milliseconds(30000));
  return report.finish();
}

// The real handwritten-digit task branch. Included inside this anonymous
// namespace so it reuses the probe's own Report, catalog writer and tensor
// helpers without a second implementation of the deployment path.
#include "tests/fixtures/spec294/digits-probe-branch.hpp"

int
runVerify(const VerifyArguments& options)
{
  Report report;
  const auto root = absolutePath(options.workRoot);
  const auto manifest = nativeParseJson(readFile(root / "probe-manifest.json"));
  if (manifest.value("schema", std::string{}) != kManifestSchema)
    throw std::runtime_error("probe manifest schema is not " + std::string(kManifestSchema));
  const bool isQwen = options.dataset == "qwen";
  if (manifest.value("dataset", std::string{"synthetic"}) != options.dataset)
    throw std::runtime_error("prepared work root and --dataset disagree");
  const auto providerIdentity = manifest.value("provider_identity", std::string{});
  if (providerIdentity.empty())
    throw std::runtime_error("probe manifest carries no provider identity");
  const bool fedAvg = options.mode == "fedavg";
  if (options.mode != "sync-dp" && !fedAvg)
    throw std::runtime_error("--mode must be sync-dp or fedavg");
  if (manifest.value("hierarchical", false) != options.hierarchical ||
      (options.hierarchical && options.replicas != 4))
    throw std::runtime_error("incompatible --hierarchical layout");
  if (manifest.value("adamw_resume", false) != options.adamwResume)
    throw std::runtime_error("prepare and verify disagree about --adamw-resume");
  if (fedAvg && options.replicas < 2)
    throw std::runtime_error("a FedAvg plan needs at least two Provider roles");
  if (isQwen)
    qwen_probe::checkLayout(manifest, options.replicas, fedAvg ? options.rounds : options.steps,
                            fedAvg);
  const bool qwenHasInterval = isQwen && manifest.count("optimizer");
  const bool localAdam = isQwen && manifest.value("optimizer", std::string{}) == "local-adamw";
  if (qwenHasInterval && options.binaryOptimizerDigest)
    throw std::invalid_argument("--binary-optimizer-digest requires synchronous Qwen AdamW");
  const auto roles = fedAvg ? manifestFedAvgRoles(manifest, options.replicas, options.rounds)
                            : manifestRoles(manifest, options.replicas, options.steps);
  const auto baselinePath = root / "adamw-continuous.json";
  NativeJson baseline;
  if (options.restoreDigest) {
    const auto wire = readFile(baselinePath);
    if (nativePlanningDigest(wire) != *options.restoreDigest)
      throw std::runtime_error("restore input differs from the continuous process's receipt");
    baseline = nativeParseJson(wire);
  }

  const auto program = TrainingProgram::fromCanonicalJson(
    manifest.at("program_canonical_json").get<std::string>());
  if (isQwen)
    qwen_probe::checkModel(manifest, program);
  const auto reference = isQwen ? qwen_probe::checkedJson(manifest, "reference") :
    nativeParseJson(readFile(manifest.at("reference").get<std::string>()));
  if (reference.value("schema", std::string{}) != kReferenceSchema)
    throw std::runtime_error("probe reference schema is not " + std::string(kReferenceSchema));

  const NativeJson* scenario = nullptr;
  if (fedAvg) {
    const auto& fedAvgReference = reference.at("fedavg");
    if (!fedAvgReference.is_object() ||
        fedAvgReference.value("rounds", std::uint64_t{0}) != options.rounds)
      throw std::runtime_error("the probe reference has no FedAvg expectation for --rounds " +
                               std::to_string(options.rounds));
    for (const auto& entry : fedAvgReference.at("scenarios"))
      if (entry.at("rounds").get<std::uint64_t>() == options.rounds)
        scenario = &entry;
    if (scenario == nullptr)
      throw std::runtime_error("the probe reference has no FedAvg expectation for --rounds " +
                               std::to_string(options.rounds));
  }
  else {
    for (const auto& entry : reference.at("scenarios"))
      if (entry.at("steps").get<std::uint64_t>() == options.steps)
        scenario = &entry;
    if (scenario == nullptr)
      throw std::runtime_error("the probe reference has no expectation for --steps " +
                               std::to_string(options.steps));
  }

  std::map<std::string, std::vector<double>> expectedParameters;
  for (const auto& parameter : scenario->at("parameters"))
    expectedParameters[parameter.at("name").get<std::string>()] =
      parameter.at("values").get<std::vector<double>>();

  // Temporary files of this phase only; removed before exit.
  const auto temporary = root / "verify-tmp";
  std::filesystem::remove_all(temporary);
  std::filesystem::create_directories(temporary);
  struct TemporaryGuard
  {
    std::filesystem::path path;
    ~TemporaryGuard()
    {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } guard{temporary};

  const auto trainingCatalog = nativeParseJson(readFile(manifest.at("training_catalog")));
  const auto predictionCatalog = nativeParseJson(readFile(manifest.at("prediction_catalog")));
  const auto trainingConfig = writeDerivedRequesterConfig(
    options.requesterConfig, trainingCatalog, temporary / "requester-train.json");
  const auto predictionConfig = writeDerivedRequesterConfig(
    options.requesterConfig, predictionCatalog, temporary / "requester-predict.json");
  const auto primaryConfig = writeDerivedRequesterConfig(
    options.requesterConfig, predictionCatalog, temporary / "requester-primary.json");

  RuntimeConfig config;
  config.nativeConfigPath = primaryConfig.string();
  config.models.push_back({kTrainingModelKey, trainingConfig.string()});
  config.models.push_back({kPredictionModelKey, predictionConfig.string()});
  // Both packages plus retained training material must fit in the cache.
  const bool twoBlocks = isQwen &&
    manifest.value("recipe_schema", std::string{}) == qwen_probe::TWO_BLOCK_SCHEMA;
  config.maxPreparedBytes = (twoBlocks ? 256U : 128U) << 20;
  config.preparationJobTimeout = std::chrono::seconds(120);
  // Fixed placement is an operator control: pin every logical role to the
  // Provider identity this work root prepared for it, and let the fixed
  // strategy validate that map instead of searching for an assignment.
  if (options.placement == "fixed") {
    std::map<std::string, std::string> providerByRole;
    for (std::size_t index = 0; index < roles.size(); ++index)
      providerByRole.emplace("trainer-" + std::to_string(index),
                             roles[index].providerIdentity);
    config.fixedPlacementStrategy =
      std::make_shared<NativeFixedProviderPlacement>(std::move(providerByRole));
  }

  auto runtime = Runtime::open(std::move(config));
  auto user = runtime->user();

  // One synchronous DP request over the prepared training model. A
  // multi-replica plan gives every role its own shard and its own per-step
  // range; the global per-step sample set is the same for every degree.
  const auto prepared = user.prepareTraining(program, PrepareOptions{});
  report.check("prepare-training", prepared.trainingBinding().has_value(),
               "prepared model carries no training binding");

  TrainingSpec spec;
  spec.hierarchical = options.hierarchical;
  spec.binaryOptimizerDigest = options.binaryOptimizerDigest;
  spec.mode = fedAvg ? TrainingReplicaMode::FedAvg : TrainingReplicaMode::SyncDp;
  spec.replicas = static_cast<std::uint64_t>(roles.size());
  spec.optimizer.kind = TrainingOptimizerKind::Sgd;
  spec.optimizer.learningRate = kLearningRate;
  if (isQwen) {
    spec.optimizer.learningRate = manifest.at("learning_rate").get<double>();
    if (localAdam) {
      spec.optimizer.kind = TrainingOptimizerKind::LocalAdamW;
      spec.optimizer.epsilon = qwen_probe::BLOCK_ADAM_EPSILON;
    }
    else if (!qwenHasInterval) {
      spec.optimizer.kind = TrainingOptimizerKind::AdamW;
      spec.optimizer.epsilon = twoBlocks ? qwen_probe::BLOCK_ADAM_EPSILON : 1e-8;
    }
  }
  if (options.adamwResume) {
    spec.optimizer = {TrainingOptimizerKind::AdamW, 0.001, 0.9, 0.999, 1e-8, 0.01};
    if (options.restoreDigest) {
      spec.restore = TrainingRestoreReferenceV1::fromCanonicalJson(
        baseline.at("checkpoint").get<std::string>());
      spec.restoreReference = spec.restore->snapshotDigest;
    }
    else {
      spec.checkpointEvery = CHECKPOINT_STEP;
      spec.checkpointOnce = true;
    }
  }
  spec.maxResultBytes = 1U << 20;
  const auto batchRows = isQwen ? manifest.at("geometry").at("batch_rows").get<std::uint64_t>()
                                : BATCH_ROWS;
  for (std::size_t index = 0; index < roles.size(); ++index) {
    TrainingRoleAssignment role;
    role.roleIndex = index;
    const auto width = isQwen ? qwen_probe::roleBatchRows(manifest, index, batchRows) : batchRows;
    role.shard = {roles[index].shardId, roles[index].shardVersion, roles[index].shardDigest,
                  0, roles[index].rows, width};
    spec.roles.push_back(role);
  }
  // An empty FedAvg table retains the synthetic fixture's whole-shard epochs.
  for (std::size_t step = 0; step < roles.front().stepRanges.size(); ++step) {
    TrainingStepAssignment assignment;
    assignment.stepIndex = step;
    for (std::size_t index = 0; index < roles.size(); ++index) {
      const auto& range = roles[index].stepRanges.at(step);
      TrainingStepRoleRange entry;
      entry.roleIndex = index;
      entry.range = spec.roles.at(index).shard;
      entry.range.begin = range.first;
      entry.range.count = range.second;
      assignment.ranges.push_back(entry);
    }
    spec.steps.push_back(assignment);
  }
  if (fedAvg) {
    spec.rounds = options.rounds;
    spec.accumulation = 1;
    if (isQwen)
      spec.lookaheadRoles = qwen_probe::checkedLookaheadRoles(manifest);
  }
  else {
    // A partial microbatch still takes one masked graph execution.
    spec.accumulation = isQwen
      ? (roles.front().stepRanges.front().second + batchRows - 1) / batchRows
      : SHARD_ROWS / options.steps / BATCH_ROWS;
  }
  if (options.checkCli) {
    writeDerivedRequesterConfig(options.requesterConfig, trainingCatalog,
                                root / "cli-requester.json");
    writeDerivedRequesterConfig(options.requesterConfig, predictionCatalog,
                                root / "cli-predict.json");
    writeFile(root / "cli-program.json", program.canonicalJson());
    writeFile(root / "cli-spec.json", spec.canonicalJson());
  }

  TrainingRequest request{prepared, spec, NativeRequestOptions{}, nullptr};
  request.options.timeoutMs = 600000;
  // A failing scenario may miss a Provider or its training grant; a shorter ACK
  // window keeps the injected failure prompt instead of waiting the full default.
  request.options.ackTimeoutMs = options.scenario == "normal" ? 30000 : 6000;
  request.options.outputMode = "FULL";
  // Declaring the expected Providers lets the client close the ACK stage as
  // soon as every one of them has answered, so the Selection is published well
  // inside each Provider's pending-request window instead of after the full
  // ACK timeout.
  for (const auto& role : roles)
    request.options.providerNames.push_back(ndn::Name(role.providerIdentity));
  if (options.placement == "fixed") {
    request.placement = runtime->placementStrategy("native-fixed-provider-map");
    report.check("fixed-placement-strategy", request.placement != nullptr,
                 "the fixed placement strategy was not registered");
    report.note("fixed-placement roles=" + std::to_string(roles.size()) +
                " strategy=native-fixed-provider-map");
  }

  if (options.scenario != "normal") {
    // A missing member leaves only the first Provider; an inference-only
    // Provider is the one that must still serve ordinary inference.
    const auto inferenceProvider = options.scenario == "inference-only-provider"
      ? roles.back().providerIdentity : roles.front().providerIdentity;
    return runSyntheticScenario(options, report, user, runtime, request, roles,
                                inferenceProvider);
  }

  const auto submittedAt = std::chrono::steady_clock::now();
  const auto handle = user.request(std::move(request));
  // Sample the public progress view while the request runs. The training
  // progress overlay is refreshed on a bounded interval, so fast runs may
  // finish before the first refresh; the observed samples are recorded either
  // way and the terminal phase is checked after the result arrives.
  struct ProgressSample
  {
    std::uint64_t completed = 0;
    std::uint64_t total = 0;
    bool completedKnown = false;
    bool totalKnown = false;
    std::set<int> phases;
  };
  auto progressSamples = std::make_shared<ProgressSample>();
  std::atomic<bool> progressStop{false};
  std::thread progressThread;
  if (options.checkProgress) {
    progressThread = std::thread([handle, progressSamples, &progressStop] {
      while (!progressStop.load()) {
        try {
          const auto snapshot = handle.progress();
          progressSamples->phases.insert(static_cast<int>(snapshot.phase));
          if (snapshot.completed.has_value()) {
            progressSamples->completedKnown = true;
            progressSamples->completed = std::max(progressSamples->completed, *snapshot.completed);
          }
          if (snapshot.total.has_value()) {
            progressSamples->totalKnown = true;
            progressSamples->total = std::max(progressSamples->total, *snapshot.total);
          }
        }
        catch (...) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    });
  }
  const auto stopProgress = [&] {
    progressStop.store(true);
    if (progressThread.joinable())
      progressThread.join();
  };
  const auto result = [&] {
    try {
      return handle.result(std::chrono::milliseconds(600000));
    }
    catch (...) {
      stopProgress();
      throw;
    }
  }();
  const auto trainingUs = std::chrono::duration_cast<std::chrono::microseconds>(
    std::chrono::steady_clock::now() - submittedAt).count();
  stopProgress();
  const auto trained = result.training();
  report.note("training-us=" + std::to_string(trainingUs));
  report.note("training-request-id=" + trained.requestId);

  const auto expectedVersion = fedAvg ? options.rounds : options.steps;
  report.check(fedAvg ? "committed-rounds" : "committed-steps",
               trained.finalVersion == expectedVersion,
               "final version " + std::to_string(trained.finalVersion) + " differs from " +
               std::to_string(expectedVersion));
  report.check("member-count", trained.memberCount == roles.size(),
               "member count " + std::to_string(trained.memberCount) + " differs from " +
               std::to_string(roles.size()));

  // Progress view: the terminal snapshot must report SUCCEEDED and any
  // observed global update count must never exceed the committed version.
  if (options.checkProgress || isQwen) {
    const auto terminal = handle.progress();
    report.check("progress-terminal-succeeded", terminal.phase == RequestPhase::SUCCEEDED,
                 "terminal progress phase is not SUCCEEDED");
    std::string observed = "observedCompleted=" +
      (progressSamples->completedKnown ? std::to_string(progressSamples->completed)
                                       : std::string("unknown")) +
      " observedTotal=" +
      (progressSamples->totalKnown ? std::to_string(progressSamples->total)
                                   : std::string("unknown")) +
      " terminalCompleted=" +
      (terminal.completed.has_value() ? std::to_string(*terminal.completed)
                                      : std::string("unknown")) +
      " terminalTotal=" +
      (terminal.total.has_value() ? std::to_string(*terminal.total) : std::string("unknown")) +
      " phases=";
    for (const auto phase : progressSamples->phases)
      observed += std::to_string(phase) + ",";
    report.note("progress " + observed);
    const auto consistent =
      (!progressSamples->completedKnown || progressSamples->completed <= expectedVersion) &&
      (!progressSamples->totalKnown || progressSamples->total == expectedVersion) &&
      terminal.completed.has_value() && *terminal.completed == expectedVersion &&
      terminal.total.has_value() && *terminal.total == expectedVersion;
    report.check("progress-updates-consistent", consistent,
                 "observed progress is inconsistent with the committed version: " + observed);
  }

  // The encoded result and its independently kept digest.
  const auto resultPath = temporary / "training-result.bin";
  writeFile(resultPath, std::string(result.payload.begin(), result.payload.end()));
  const auto expectedDigest =
    nativePlanningDigest(result.payload.data(), result.payload.size());
  const auto reloaded = TrainingResult::load(resultPath, program, expectedDigest);
  if (options.printResultDigest) {
    // The encoded result carries a fresh request id every round; the parameter
    // digest proves the trained weights and the reset initial state match.
    report.note("result-digest=" + expectedDigest);
    report.note("parameter-digest=" + reloaded.parameterDigest);
  }
  report.check("result-reload", true, "");

  // A FedAvg round already carries several local steps and one aggregation, so
  // it always uses the accumulated Spec 294 bounds.
  const bool singleStep = !fedAvg && options.steps == 1;
  const double parameterAtol = isQwen ? 5e-5 : singleStep ? kSingleStepAtol : kAccumulatedAtol;
  const double parameterRtol = isQwen ? 5e-4 : singleStep ? kSingleStepRtol : kAccumulatedRtol;

  std::vector<std::string> layoutNames;
  for (const auto& parameter : program.layout().parameters)
    layoutNames.push_back(parameter.name);
  std::vector<std::string> resultNames;
  for (const auto& parameter : reloaded.parameters)
    resultNames.push_back(parameter.name);
  report.check("trainable-parameters-only", resultNames == layoutNames,
               "result parameters differ from the trainable layout");

  for (const auto& parameter : reloaded.parameters) {
    const auto found = expectedParameters.find(parameter.name);
    if (found == expectedParameters.end()) {
      report.check("parameter-" + parameter.name, false, "reference has no such parameter");
      continue;
    }
    const auto violation = firstViolation(parameter.values, found->second, parameterAtol,
                                          parameterRtol, parameter.name);
    report.check("parameter-" + parameter.name, !violation.has_value(),
                 violation.value_or(""));
  }

  // The first step moves only B because B starts at zero; later steps move A.
  if (isQwen) {
    report.check("qwen-frozen-base",
                 trained.frozenBaseDigest == program.frozenBaseDigest() &&
                 reloaded.frozenBaseDigest == trained.frozenBaseDigest,
                 "Qwen training result does not match the frozen base");
    if (qwenHasInterval) {
      report.check(localAdam ? "qwen-local-adamw-stateless" : "qwen-sgd-stateless",
                   trained.optimizerDigest.empty() && reloaded.optimizerDigest.empty(),
                   "interval result contains persistent optimizer state");
    }
    else {
      report.check("qwen-adamw-state",
                   !trained.optimizerDigest.empty() &&
                   trained.optimizerDigest == reloaded.optimizerDigest,
                   "AdamW state digest missing or different after reload");
    }
    for (std::size_t i = 0; i < reloaded.parameters.size(); ++i) {
      const auto& parameter = reloaded.parameters[i];
      const auto& initial = program.initialValues().at(i);
      report.check("qwen-updated-" + parameter.name, parameter.values != initial,
                   "factor did not change");
    }
    std::string layers;
    for (const auto& port : program.layout().parameters) {
      if (port.loraFactor == "A")
        layers += (layers.empty() ? "" : ",") + port.loraLayer;
    }
    report.note("qwen-update layer=" + layers + " plan=" + trained.planDigest +
                (qwenHasInterval ? " optimizer_kind=" + manifest.at("optimizer").get<std::string>()
                                 : " optimizer=" + trained.optimizerDigest) +
                " frozen-base=" + trained.frozenBaseDigest);
  }
  else if (!options.adamwResume && expectedVersion >= 2) {
    // The first step leaves A untouched because B starts at zero; a later step
    // must move A. The initial values come from the program, not the result.
    const auto& layout = program.layout();
    const auto& initial = program.initialValues();
    bool movedA = false;
    for (std::size_t index = 0; index < reloaded.parameters.size() && index < initial.size();
         ++index) {
      const auto& parameter = reloaded.parameters[index];
      if (index >= layout.parameters.size() ||
          (parameter.name != "A1" && parameter.name != "A2"))
        continue;
      for (std::size_t i = 0; i < parameter.values.size() && i < initial[index].size(); ++i)
        if (std::abs(static_cast<double>(parameter.values[i]) -
                     static_cast<double>(initial[index][i])) > 1e-12)
          movedA = true;
    }
    report.check("lora-a-updated-after-first-step", movedA,
                 "no A factor moved although B was non-zero after the first step");
  }

  // Sealed parameter byte table of the prepared training binding, in port
  // order; both multi-replica plan checks rebuild the template from it.
  const auto parameterByteSizes = [&program, &prepared] () {
    const auto& binding = *prepared.trainingBinding();
    std::vector<std::uint64_t> sizes;
    for (const auto& name : binding.inputPorts) {
      if (name == TRAINING_FEATURES_INPUT || name == TRAINING_LABELS_INPUT ||
          name == TRAINING_MASK_INPUT)
        continue;
      const auto found = std::find_if(program.layout().parameters.begin(),
        program.layout().parameters.end(),
        [&name] (const TrainingParameterPort& port) { return port.name == name; });
      if (found == program.layout().parameters.end())
        throw std::runtime_error("prepared training port " + name +
                                 " is not a trainable layout parameter");
      std::uint64_t elements = 1;
      for (const auto dimension : found->shape)
        elements *= static_cast<std::uint64_t>(dimension);
      sizes.push_back(elements * sizeof(float));
    }
    return sizes;
  }();

  // Check the sealed layout for the Qwen control and all multi-replica DP runs.
  if (!fedAvg && (roles.size() > 1 || isQwen)) {
    // The sealed training template the Providers executed is rebuilt here from
    // this request's own facts; the result reports the digest of the template
    // it committed, so an equal digest ties the executed plan to this spec.
    const auto& binding = *prepared.trainingBinding();
    const auto plan = buildNativeTrainingPlanV1(spec,
      nativeTrainingGeometryFromLayout(program.layout()), binding.programDigest,
      binding.layoutDigest, binding.initializerDigest, binding.frozenBaseDigest,
      binding.trainingSourceDigest, binding.trainingGraphDigest, parameterByteSizes);
    const auto expectedPlanDigest =
      nativePlanningDigest(nativeCanonicalJson(plan.canonicalJson()));
    report.check("dp-sealed-plan", trained.planDigest == expectedPlanDigest,
                 "result plan digest " + trained.planDigest +
                 " differs from the plan this request sealed " + expectedPlanDigest);
    if (isQwen) {
      const auto batch = qwen_probe::globalBatch(manifest);
      const auto capacity = roles.size() * batchRows;
      report.check("qwen-sealed-accumulation",
                   plan.spec.accumulation == (batch + capacity - 1) / capacity &&
                   reloaded.planDigest == expectedPlanDigest,
                   "sealed accumulation or reloaded plan differs from the Qwen batch");
    }

    const auto planRoles = plan.roles();
    bool roleNamesMatch = planRoles.size() == roles.size();
    for (std::size_t index = 0; roleNamesMatch && index < planRoles.size(); ++index)
      roleNamesMatch = planRoles[index] == "trainer-" + std::to_string(index);
    report.check("dp-sealed-roles", roleNamesMatch,
                 "sealed role names are not trainer-0..trainer-N-1");

    if (roles.size() == 1) {
      report.check("dp-sealed-edges", plan.edges.empty(),
                   "a single Provider must have no training edges");
    }
    else {
      const auto edgeFor = [&plan] (const std::string& kind, const std::string& writer)
        -> const NativeTrainingPlanEdgeV1* {
        for (const auto& edge : plan.edges)
          if (edge.operationKind == kind && edge.writers.size() == 1 &&
              edge.writers.front() == writer)
            return &edge;
        return nullptr;
      };
      std::string edgeBoundary;
      for (std::size_t index = 0; index < planRoles.size() && edgeBoundary.empty(); ++index) {
        if (options.hierarchical) {
          const auto reaches = [&] (const char* kind, std::size_t target) {
            const auto* edge = edgeFor(kind, planRoles[index]);
            return edge && edge->readers == std::vector<std::string>{planRoles.at(target)};
          };
          const bool leader = (index % 2 == 0);
          if (edgeFor("GRADIENT", planRoles[index]) ||
              (leader && (!reaches("GRADIENT_GROUP", 2 - index) ||
                          !reaches("GRADIENT_DOWN", index + 1))) ||
              (!leader && !reaches("GRADIENT_UP", index - 1)))
            edgeBoundary = "incorrect hierarchical gradient edges for " + planRoles[index];
          continue;
        }
        std::vector<std::string> readers;
        for (std::size_t other = 0; other < planRoles.size(); ++other)
          if (other != index)
            readers.push_back(planRoles[other]);
        const auto* gradient = edgeFor("GRADIENT", planRoles[index]);
        if (gradient == nullptr)
          edgeBoundary = "role " + planRoles[index] + " writes no GRADIENT edge";
        else if (gradient->readers != readers)
          edgeBoundary = "the GRADIENT edge of " + planRoles[index] +
                         " does not name every other role as reader";
      }
      for (const auto& kind : {std::string("START"), std::string("DECISION"),
                               std::string("ADVANCE")}) {
        if (!edgeBoundary.empty())
          break;
        const std::vector<std::string> readers(planRoles.begin() + 1, planRoles.end());
        const auto* edge = edgeFor(kind, planRoles.front());
        if (edge == nullptr)
          edgeBoundary = "the coordinator writes no " + kind + " edge";
        else if (edge->readers != readers)
          edgeBoundary = "the " + kind + " edge readers are not the non-coordinator roles";
      }
      report.check("dp-sealed-edges", edgeBoundary.empty(), edgeBoundary);
    }

    std::string isolationBoundary;
    for (std::size_t index = 0; index < roles.size() && isolationBoundary.empty(); ++index) {
      const auto roleBinding = nativeTrainingRoleBindingFor(plan, index);
      const std::vector<NativeTrainingShardIdentityV1> expected{
        {roles[index].shardId, roles[index].shardVersion, roles[index].shardDigest}};
      if (roleBinding.shards != expected)
        isolationBoundary = "role " + std::to_string(index) + " is authorized for " +
          std::to_string(roleBinding.shards.size()) +
          " shard identities instead of exactly its own";
    }
    report.check("dp-role-own-shard", isolationBoundary.empty(), isolationBoundary);

    std::vector<float> committed;
    for (const auto& parameter : reloaded.parameters)
      committed.insert(committed.end(), parameter.values.begin(), parameter.values.end());
    const auto recomputed = nativeTrainingParameterDigest(program.layout(), committed);
    report.check("dp-committed-candidate", reloaded.parameterDigest == recomputed,
                 "delivered candidate digest " + reloaded.parameterDigest +
                 " does not describe the delivered parameters " + recomputed);
    if (roles.size() > 1)
      report.note("dp-role-agreement the sealed plan requires every member's Ready credential to "
                  "carry the same candidate digest and version; this probe observes the committed "
                  "version, the member count, the sealed plan and the delivered candidate table, "
                  "not the per-role credentials");
  }

  if (!fedAvg && roles.size() > 1 && !isQwen) {
    // Discriminating alternatives: the delivered result must be outside the
    // same tolerance of both wrong computations.
    const auto& alternatives = reference.at("alternatives");
    if (!alternatives.is_object() ||
        alternatives.value("steps", std::uint64_t{0}) != options.steps)
      throw std::runtime_error(
        "the probe reference carries no discriminating alternatives for this layout");
    std::vector<std::pair<std::string, std::string>> discriminators{
      {"dp-not-per-role-mean", "per_role_mean"}, {"dp-not-foreign-shard", "foreign_shard"}};
    if (options.adamwResume)
      discriminators.emplace_back("adamw-not-reset-at-checkpoint", "reset_moments");
    for (const auto& [name, key] : discriminators) {
      std::map<std::string, std::vector<double>> alternative;
      for (const auto& parameter : alternatives.at(key))
        alternative[parameter.at("name").get<std::string>()] =
          parameter.at("values").get<std::vector<double>>();
      std::string divergence;
      for (const auto& parameter : reloaded.parameters) {
        const auto found = alternative.find(parameter.name);
        if (found == alternative.end())
          continue;
        const auto violation = firstViolation(parameter.values, found->second, parameterAtol,
                                              parameterRtol, parameter.name);
        if (violation) {
          divergence = *violation;
          break;
        }
      }
      report.check(name, !divergence.empty(),
                   "the delivered result is indistinguishable from the " + key + " alternative");
      if (!divergence.empty())
        report.note(name + " first-divergence=" + divergence);
    }
  }

  // FedAvg-specific properties of the sealed multi-replica plan.
  if (fedAvg) {
    const auto& binding = *prepared.trainingBinding();
    const auto plan = buildNativeTrainingPlanV1(spec,
      nativeTrainingGeometryFromLayout(program.layout()), binding.programDigest,
      binding.layoutDigest, binding.initializerDigest, binding.frozenBaseDigest,
      binding.trainingSourceDigest, binding.trainingGraphDigest, parameterByteSizes);
    const auto expectedPlanDigest =
      nativePlanningDigest(nativeCanonicalJson(plan.canonicalJson()));
    report.check("fedavg-sealed-plan", trained.planDigest == expectedPlanDigest &&
                 reloaded.planDigest == expectedPlanDigest,
                 "result plan digest " + trained.planDigest +
                 " differs from the plan this request sealed " + expectedPlanDigest);
    report.check("fedavg-sealed-spec",
                 plan.spec.mode == TrainingReplicaMode::FedAvg && plan.spec.rounds == options.rounds &&
                 plan.spec.accumulation == 1 && plan.spec.hierarchical == options.hierarchical &&
                 plan.spec.lookaheadRoles == spec.lookaheadRoles &&
                 plan.spec.steps.size() == (isQwen ? options.rounds : 0),
                 "the sealed plan is not a federated plan of " + std::to_string(options.rounds) +
                 " rounds without gradient accumulation");

    const auto planRoles = plan.roles();
    bool roleNamesMatch = planRoles.size() == roles.size();
    for (std::size_t index = 0; roleNamesMatch && index < planRoles.size(); ++index)
      roleNamesMatch = planRoles[index] == "trainer-" + std::to_string(index);
    report.check("fedavg-sealed-roles", roleNamesMatch,
                 "sealed role names are not trainer-0..trainer-N-1");

    // Both FedAvg layouts exchange parameter deltas after the local updates.
    bool gradientEdge = false;
    for (const auto& edge : plan.edges)
      if (edge.operationKind.find("GRADIENT") == 0)
        gradientEdge = true;
    report.check("fedavg-no-gradient-object", !gradientEdge,
                 "the sealed federated plan carries a GRADIENT edge");

    const auto edgeFor = [&plan] (const std::string& kind, const std::string& writer)
      -> const NativeTrainingPlanEdgeV1* {
      for (const auto& edge : plan.edges)
        if (edge.operationKind == kind && edge.writers.size() == 1 &&
            edge.writers.front() == writer)
          return &edge;
      return nullptr;
    };
    const auto coordinator = planRoles.front();
    const std::vector<std::string> nonCoordinator(planRoles.begin() + 1, planRoles.end());
    const std::vector<std::string> coordinatorOnly{coordinator};
    std::string edgeBoundary;
    for (std::size_t i = 1; i < planRoles.size(); ++i) {
      const auto& role = planRoles[i];
      const bool leader = options.hierarchical && i == 2;
      const auto& reader = options.hierarchical && i == 3 ? planRoles.at(2) : coordinator;
      const auto* delta = edgeFor(leader ? "DELTA_GROUP" : "DELTA", role);
      if (!delta || delta->readers != std::vector<std::string>{reader} ||
          edgeFor(leader ? "DELTA" : "DELTA_GROUP", role)) {
        edgeBoundary = "unexpected delta edge or reader for " + role;
        break;
      }
    }
    for (const auto& kind : {std::string("CANDIDATE"), std::string("START"),
                             std::string("DECISION"), std::string("ADVANCE")}) {
      if (!edgeBoundary.empty())
        break;
      const auto* edge = edgeFor(kind, coordinator);
      if (edge == nullptr)
        edgeBoundary = "the coordinator writes no " + kind + " edge";
      else if (edge->readers != nonCoordinator)
        edgeBoundary = "the " + kind + " edge readers are not the non-coordinator roles";
    }
    for (const auto& kind : {std::string("READY"), std::string("APPLIED"),
                             std::string("COMPLETE")}) {
      if (!edgeBoundary.empty())
        break;
      for (const auto& role : nonCoordinator) {
        const auto* edge = edgeFor(kind, role);
        if (edge == nullptr) {
          edgeBoundary = "role " + role + " writes no " + kind + " edge";
          break;
        }
        if (edge->readers != coordinatorOnly) {
          edgeBoundary = "the " + kind + " edge of " + role +
                         " does not name the coordinator alone";
          break;
        }
      }
    }
    report.check("fedavg-sealed-edges", edgeBoundary.empty(), edgeBoundary);

    std::string isolationBoundary;
    std::set<std::string> shardIds;
    for (std::size_t index = 0; index < roles.size() && isolationBoundary.empty(); ++index) {
      const auto roleBinding = nativeTrainingRoleBindingFor(plan, index);
      const std::vector<NativeTrainingShardIdentityV1> expected{
        {roles[index].shardId, roles[index].shardVersion, roles[index].shardDigest}};
      if (roleBinding.shards != expected)
        isolationBoundary = "role " + std::to_string(index) + " is authorized for " +
          std::to_string(roleBinding.shards.size()) +
          " shard identities instead of exactly its own";
      else if (!shardIds.insert(roles[index].shardId).second)
        isolationBoundary = "two roles own the same shard identity " + roles[index].shardId;
    }
    report.check("fedavg-role-own-shard", isolationBoundary.empty(), isolationBoundary);

    // The synthetic fixture has a partial tail. Qwen has 32 full batches per role.
    std::string localBoundary;
    for (std::size_t index = 0; index < roles.size() && localBoundary.empty(); ++index) {
      const auto rows = roles[index].rows;
      if (isQwen) {
        const auto& shard = plan.spec.roles.at(index).shard;
        const auto& optimizer = plan.spec.optimizer;
        const auto kind = localAdam ? TrainingOptimizerKind::LocalAdamW : TrainingOptimizerKind::Sgd;
        if (optimizer.kind != kind || optimizer.learningRate != manifest.at("learning_rate") ||
            (localAdam && (optimizer.beta1 != 0.9 || optimizer.beta2 != 0.999 ||
                           optimizer.epsilon != qwen_probe::BLOCK_ADAM_EPSILON)) ||
            optimizer.weightDecay != 0.0 || shard.begin != 0 || shard.count != rows ||
            shard.batchRows != qwen_probe::roleBatchRows(manifest, index, batchRows) ||
            rows != qwen_probe::LOCAL_STEPS * shard.batchRows)
          localBoundary = "Qwen role does not cover 32 local updates at its declared width";
        const auto perRound = rows / options.rounds;
        for (const auto& round : plan.spec.steps) {
          const auto& range = round.ranges.at(index).range;
          if (range.begin != round.stepIndex * perRound || range.count != perRound ||
              range.batchRows != shard.batchRows)
            localBoundary = "Qwen role does not consume its sealed local interval";
        }
      }
      else if (rows <= 2 * BATCH_ROWS)
        localBoundary = "role " + std::to_string(index) + " owns " + std::to_string(rows) +
                        " rows, fewer than three local batches of " + std::to_string(BATCH_ROWS);
      else if (rows % BATCH_ROWS == 0)
        localBoundary = "role " + std::to_string(index) + " owns " + std::to_string(rows) +
                        " rows and has no tail batch";
    }
    report.check(isQwen ? "qwen-fedavg-local-steps" : "fedavg-local-steps-with-tail",
                 localBoundary.empty(), localBoundary);

    std::vector<float> committed;
    for (const auto& parameter : reloaded.parameters)
      committed.insert(committed.end(), parameter.values.begin(), parameter.values.end());
    const auto recomputed = nativeTrainingParameterDigest(program.layout(), committed);
    report.check("fedavg-committed-candidate", reloaded.parameterDigest == recomputed,
                 "delivered candidate digest " + reloaded.parameterDigest +
                 " does not describe the delivered parameters " + recomputed);
    report.note("fedavg-round-start the FP64 expectation starts every round from the single "
                "committed candidate on every member; this probe observes the committed version, "
                "the member count, the sealed plan and the delivered parameters, not the "
                "per-round per-member start state");
    report.note("fedavg-no-gradient-object the sealed plan carries no GRADIENT edge; this probe "
                "observes the sealed plan and the delivered result, not the objects each Provider "
                "published on the wire");
  }

  // Only the uneven synthetic shards distinguish equal weights and dropped tails.
  if (fedAvg && !isQwen) {
    const auto& alternatives = reference.at("fedavg").at("alternatives");
    const std::vector<std::pair<std::string, std::string>> discriminators{
      {"fedavg-not-equal-weight-deltas", "equal_weight_deltas"},
      {"fedavg-not-coordinator-excluded", "coordinator_excluded"},
      {"fedavg-not-dropped-tail", "dropped_tail"}};
    for (const auto& [name, key] : discriminators) {
      std::map<std::string, std::vector<double>> alternative;
      for (const auto& parameter : alternatives.at(key))
        alternative[parameter.at("name").get<std::string>()] =
          parameter.at("values").get<std::vector<double>>();
      std::string divergence;
      for (const auto& parameter : reloaded.parameters) {
        const auto found = alternative.find(parameter.name);
        if (found == alternative.end())
          continue;
        const auto violation = firstViolation(parameter.values, found->second, parameterAtol,
                                              parameterRtol, parameter.name);
        if (violation) {
          divergence = *violation;
          break;
        }
      }
      report.check(name, !divergence.empty(),
                   "the delivered result is indistinguishable from the " + key + " alternative");
      if (!divergence.empty())
        report.note(name + " first-divergence=" + divergence);
    }

    // The composed-product alternative (averaging the BA product instead of the
    // A and B deltas) is reported, not asserted: for this fixture it stays
    // inside the Spec 294 tolerance of the delivered result, so it cannot
    // discriminate. The per-factor comparison above is the check that the A and
    // B deltas are averaged separately.
    {
      std::map<std::string, std::vector<double>> alternative;
      for (const auto& parameter : alternatives.at("product_space"))
        alternative[parameter.at("name").get<std::string>()] =
          parameter.at("values").get<std::vector<double>>();
      double worst = -1.0;
      double worstAllowed = 0.0;
      std::size_t outside = 0;
      for (const auto& parameter : reloaded.parameters) {
        const auto found = alternative.find(parameter.name);
        if (found == alternative.end())
          continue;
        for (std::size_t i = 0; i < parameter.values.size() && i < found->second.size(); ++i) {
          const double allowed = parameterAtol + parameterRtol * std::abs(found->second[i]);
          const double difference =
            std::abs(static_cast<double>(parameter.values[i]) - found->second[i]);
          if (difference > allowed)
            ++outside;
          if (difference > worst) {
            worst = difference;
            worstAllowed = allowed;
          }
        }
      }
      std::ostringstream note;
      note << "fedavg-product-space-alternative max-divergence=" << worst
           << " allowed=" << worstAllowed
           << " elements-outside-tolerance=" << outside
           << (outside == 0
                 ? " (inside the Spec 294 tolerance for this fixture; not a discriminator)"
                 : " (distinguishable from the delivered result)");
      report.note(note.str());
    }
  }

  // Negative cases: a tampered file and a wrong expected digest are rejected.
  {
    const auto tamperedPath = temporary / "training-result-tampered.bin";
    auto tampered = result.payload;
    tampered[tampered.size() / 2] ^= 0x5a;
    writeFile(tamperedPath, std::string(tampered.begin(), tampered.end()));
    bool rejected = false;
    std::string boundary;
    try {
      TrainingResult::load(tamperedPath, program, expectedDigest);
    }
    catch (const std::exception& error) {
      rejected = true;
      boundary = describe(error);
    }
    report.check("reject-tampered-result", rejected, boundary);
    if (rejected)
      report.note("reject-tampered-result boundary=" + boundary);
  }
  {
    bool rejected = false;
    std::string boundary;
    try {
      TrainingResult::load(resultPath, program, nativePlanningDigest("wrong-expected-digest"));
    }
    catch (const std::exception& error) {
      rejected = true;
      boundary = describe(error);
    }
    report.check("reject-wrong-expected-digest", rejected, boundary);
    if (rejected)
      report.note("reject-wrong-expected-digest boundary=" + boundary);
  }

  if (isQwen) {
    bool rejected = false;
    try {
      const TrainingProgram wrong(kTrainingModelKey, kPredictionModelKey, program.layout(),
                                  program.initialValues(), nativePlanningDigest("wrong-base"));
      TrainingResult::load(resultPath, wrong, expectedDigest);
    }
    catch (const DiError& error) {
      rejected = error.code() == "TRAINING_RESULT_PROGRAM_MISMATCH";
      report.note("reject-wrong-model boundary=" + describe(error));
    }
    report.check("reject-wrong-model", rejected, "result accepted with a different model pin");
    const auto directory = root / "result";
    writeFile(directory / "training-result.bin", readFile(resultPath));
    writeFile(directory / "expected-digest.txt", expectedDigest + "\n");
    runtime->close();
    report.check("runtime-drained", runtime->drain(std::chrono::milliseconds(30000)),
                 "training runtime did not drain");
    return report.finish();
  }

  // Reloaded parameters drive an ordinary prediction request.
  const auto expectedLogits = scenario->at("logits").get<std::vector<double>>();
  const auto predictionModel = user.prepare(kPredictionModelKey, PrepareOptions{});
  NamedTensor features;
  features.name = "X";
  features.elementType = TensorElementType::Float32;
  features.shape = {kSampleCapacity, kFeatureWidth};
  const auto evaluation = predictionFeatures();
  features.payload.resize(evaluation.size() * sizeof(float));
  std::copy(evaluation.begin(), evaluation.end(), reinterpret_cast<float*>(features.payload.data()));
  const auto featureInput = Input::inlineBytes(encodeTensorBundle({features}));
  const auto predictionInput = reloaded.predictionInput(predictionModel, featureInput);

  RequestOptions predictionOptions;
  predictionOptions.timeout = std::chrono::milliseconds(120000);
  predictionOptions.ackTimeout = std::chrono::milliseconds(30000);
  predictionOptions.outputMode = "FULL";
  predictionOptions.providerNames = {roles.front().providerIdentity};
  const auto predictionHandle = user.request(predictionModel, predictionInput, predictionOptions);
  const auto predictionResult = predictionHandle.result(std::chrono::milliseconds(120000));

  // The full model and the zero-B LoRA model have the same initial weights.
  // Re-run the identical held-out features with the sealed initial parameters.
  std::vector<NamedTensor> initialInputs{features};
  for (std::size_t index = 0; index < program.layout().parameters.size(); ++index) {
    const auto& port = program.layout().parameters[index];
    const auto& values = program.initialValues().at(index);
    NamedTensor tensor;
    tensor.name = port.name;
    tensor.shape = port.shape;
    tensor.elementType = TensorElementType::Float32;
    tensor.payload.resize(values.size() * sizeof(float));
    std::memcpy(tensor.payload.data(), values.data(), tensor.payload.size());
    initialInputs.push_back(std::move(tensor));
  }
  const auto initialInput = Input::inlineBytes(encodeTensorBundle(initialInputs));
  const auto initialHandle = user.request(predictionModel, initialInput, predictionOptions);
  const auto initialResult = initialHandle.result(std::chrono::milliseconds(120000));
  const auto weights = effectiveWeights(initialFactorState());
  const auto initialLogits = forwardLogits(weights,
    forwardHidden(weights, toDouble(evaluation), kSampleCapacity), kSampleCapacity);

  // The synthetic target sequence cycles over all 17 equally spaced values
  // in [-0.5,0.5] in each column. Its population mean is zero. Use that fixed
  // regression target on every held-out row, independent of the trained model.
  const auto loss = [] (const auto& logits) {
    double sum = 0.0;
    for (const double value : logits)
      sum += 0.5 * value * value;
    return sum / kSampleCapacity;
  };
  const auto checkPrediction = [&] (const auto& response, const std::vector<double>& expected,
                                   const std::string& name) {
    const auto bundle = decodeTensorBundle(response.payload);
    for (const auto& tensor : bundle) {
      if (tensor.name != "logits")
        continue;
      if (tensor.elementType != TensorElementType::Float32 ||
          tensor.shape != Shape{kSampleCapacity, kLabelWidth} ||
          tensor.payload.size() != kSampleCapacity * kLabelWidth * sizeof(float))
        throw std::runtime_error("expected FP32 logits[4,3]");
      std::vector<float> values(kSampleCapacity * kLabelWidth);
      std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
      const auto violation = firstViolation(values, expected, kAccumulatedAtol,
                                            kAccumulatedRtol, "logits");
      report.check(name, !violation, violation.value_or(""));
      report.note(name + "=" + nativeCanonicalJson(NativeJson(values)));
      return loss(values);
    }
    throw std::runtime_error(name + " response has no logits");
  };
  const auto before = checkPrediction(initialResult, initialLogits, "initial-prediction");
  const auto after = checkPrediction(predictionResult, expectedLogits, "reloaded-prediction");
  report.note("holdout-loss=" + nativeCanonicalJson(NativeJson{
    {"initial", before}, {"final", after}, {"reference_initial", loss(initialLogits)},
    {"reference_final", loss(expectedLogits)}}));
  report.check("holdout-loss-decreased", after < before && loss(expectedLogits) < loss(initialLogits),
               "synthetic held-out mean half-squared loss did not decrease");

  if (options.adamwResume) {
    const auto tensors = decodeTensorBundle(predictionResult.payload);
    const auto logits = std::find_if(tensors.begin(), tensors.end(),
      [] (const auto& tensor) { return tensor.name == "logits"; });
    if (logits == tensors.end() || logits->payload.empty())
      throw std::runtime_error("AdamW prediction has no logits");
    const auto predictionDigest =
      nativePlanningDigest(logits->payload.data(), logits->payload.size());
    report.note("prediction-digest=" + predictionDigest);
    report.note("optimizer-digest=" + trained.optimizerDigest);
    report.note("restored-version=" + std::to_string(trained.restoredVersion));
    report.check("adamw-result-state",
                 !trained.optimizerDigest.empty() &&
                 reloaded.optimizerDigest == trained.optimizerDigest &&
                 reloaded.restoredVersion == trained.restoredVersion,
                 "missing or inconsistent optimizer or restoration evidence");
    if (options.restoreDigest) {
      report.check("adamw-new-request", trained.requestId != spec.restore->originalRequestId,
                   "restore reused the original request");
      report.check("adamw-restore-step-two",
                   trained.restoredVersion == CHECKPOINT_STEP && !trained.checkpoint,
                   "restore did not resume at step two or unexpectedly saved another checkpoint");
      report.check("adamw-moments-and-step", trained.optimizerDigest == baseline.at("optimizer"),
                   "optimizer state differs from the uninterrupted run");
      report.check("adamw-parameters", trained.parameterDigest == baseline.at("parameters"),
                   "parameters differ from the uninterrupted run");
      report.check("adamw-prediction", predictionDigest == baseline.at("prediction"),
                   "logits differ from the uninterrupted run");
    }
    else {
      if (!trained.checkpoint || !reloaded.checkpoint)
        throw std::runtime_error("continuous run returned no protected training checkpoint");
      const auto& saved = *trained.checkpoint;
      nativeValidateTrainingRestoreReference(saved);
      report.check("adamw-checkpoint",
                   trained.restoredVersion == 0 && saved.originalRequestId == trained.requestId &&
                   saved.saverIdentity == providerIdentity &&
                   saved.producerPrefix == providerIdentity + "/training" &&
                   saved.canonicalJson() == reloaded.checkpoint->canonicalJson(),
                   "checkpoint differs from its saver, request or reloaded reference");
      const auto wire = nativeCanonicalJson(NativeJson{
        {"checkpoint", saved.canonicalJson()}, {"optimizer", trained.optimizerDigest},
        {"parameters", trained.parameterDigest}, {"prediction", predictionDigest}});
      writeFile(baselinePath, wire);
      report.note("restore-digest=" + nativePlanningDigest(wire));
    }
  }

  runtime->close();
  runtime->drain(std::chrono::milliseconds(30000));
  return report.finish();
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

void
printUsage()
{
  std::cerr
    << "usage: di-training-probe prepare --work-root DIR [--shard-id ID]\n"
    << "                                  [--shard-version V] [--requester-identity NAME]\n"
    << "                                  [--provider-identity NAME]... [--steps N]\n"
    << "                                  [--mode sync-dp|fedavg] [--rounds N] [--hierarchical]\n"
    << "                                  [--adamw-resume] [--compact-shards]\n"
    << "                                  [--dataset synthetic|digits|qwen] [--data-dir DIR]\n"
    << "       di-training-probe verify --work-root DIR --requester-config DEPLOYMENT.json\n"
    << "                                 [--steps N] [--replicas N]\n"
    << "                                 [--mode sync-dp|fedavg] [--rounds N] [--hierarchical]\n"
    << "                                 [--binary-optimizer-digest]\n"
    << "                                 [--placement dynamic|fixed]\n"
    << "                                 [--adamw-resume [--restore DIGEST]] [--check-cli]\n"
    << "                                 [--dataset synthetic|digits|qwen] [--check-progress]\n"
    << "       di-training-probe evaluate --work-root DIR --requester-config DEPLOYMENT.json\n"
    << "                                   [--dataset digits|qwen]\n"
    << "  one --provider-identity per logical role; more than one writes one\n"
    << "  immutable shard, training configuration and printed argument line per\n"
    << "  Provider identity, and prepare --steps fixes that layout's step table;\n"
    << "  --mode fedavg writes one whole shard per role and --rounds rounds;\n"
    << "  --dataset digits selects the fixed UCI handwritten-digit task from\n"
    << "  --data-dir (DP-2 30 steps or FedAvg-2 3 rounds) instead of the synthetic\n"
    << "  fixture. --adamw-resume requires synthetic DP-2 with four steps.\n"
    << "  --dataset qwen prepares recipe.json, train.onnx and predict.onnx from\n"
    << "  --data-dir for DP-1/2/4 or four Providers with --mode fedavg and the prepared\n"
    << "  --rounds count (1, 2, 4, 8, 16 or 32). Interval recipes require four Providers.\n"
    << "  --compact-shards requires qwen-two-block-lora-v1 and defaults to --shard-version v2.\n"
    << "  --binary-optimizer-digest requires --dataset qwen --hierarchical during verify.\n"
    << "  Pass the continuous run's restore-digest to --restore in a new process.\n";
}

} // namespace

int
main(int argc, char** argv)
{
  if (argc < 2) {
    printUsage();
    return 2;
  }
  const std::string phase = argv[1];
  try {
    if (phase == "prepare") {
      PrepareArguments options;
      bool explicitVersion = false;
      for (int index = 2; index < argc; ++index) {
        const std::string option = argv[index];
        const auto value = [&] () -> std::string {
          if (index + 1 >= argc)
            throw std::invalid_argument("missing value for " + option);
          return argv[++index];
        };
        if (option == "--work-root") options.workRoot = value();
        else if (option == "--shard-id") options.shardId = value();
        else if (option == "--shard-version") {
          const auto version = value();
          if (explicitVersion && options.shardVersion != version)
            throw std::invalid_argument("conflicting --shard-version values");
          options.shardVersion = version;
          explicitVersion = true;
        }
        else if (option == "--compact-shards") options.compactShards = true;
        else if (option == "--requester-identity") options.requesterIdentity = value();
        else if (option == "--provider-identity") options.providerIdentities.push_back(value());
        else if (option == "--adamw-resume") options.adamwResume = true;
        else if (option == "--steps") options.steps = std::stoull(value());
        else if (option == "--mode") options.mode = value();
        else if (option == "--hierarchical") options.hierarchical = true;
        else if (option == "--rounds") options.rounds = std::stoull(value());
        else if (option == "--dataset") options.dataset = value();
        else if (option == "--data-dir") options.dataDirectory = value();
        else throw std::invalid_argument("unknown option " + option);
      }
      if (options.dataset != "synthetic" && options.dataset != "digits" &&
          options.dataset != "qwen") {
        std::cerr << "di-training-probe: --dataset must be synthetic, digits or qwen\n";
        return 2;
      }
      if (options.workRoot.empty()) {
        std::cerr << "di-training-probe: --work-root is required\n";
        return 2;
      }
      if (options.hierarchical && options.dataset == "digits")
        throw std::invalid_argument("--hierarchical requires synthetic or Qwen training");
      if (options.compactShards) {
        if (options.dataset != "qwen")
          throw std::invalid_argument("--compact-shards requires --dataset qwen");
        if (!explicitVersion)
          options.shardVersion = "v2";
        else if (options.shardVersion == "v1")
          throw std::invalid_argument("--compact-shards conflicts with --shard-version v1");
      }
      if (options.dataset == "digits") {
        if (options.adamwResume)
          throw std::invalid_argument("--adamw-resume requires the synthetic fixture");
        if (options.dataDirectory.empty()) {
          std::cerr << "di-training-probe: --dataset digits requires --data-dir\n";
          return 2;
        }
        digits_probe::DigitsPrepareOptions digits;
        digits.workRoot = options.workRoot;
        digits.dataDirectory = options.dataDirectory;
        digits.shardId = options.shardId;
        digits.shardVersion = options.shardVersion;
        digits.requesterIdentity = options.requesterIdentity;
        digits.providerIdentities = options.providerIdentities;
        digits.mode = options.mode;
        return digits_probe::runPrepare(digits);
      }
      return runPrepare(options);
    }
    if (phase == "verify") {
      VerifyArguments options;
      for (int index = 2; index < argc; ++index) {
        const std::string option = argv[index];
        const auto value = [&] () -> std::string {
          if (index + 1 >= argc)
            throw std::invalid_argument("missing value for " + option);
          return argv[++index];
        };
        if (option == "--work-root") options.workRoot = value();
        else if (option == "--requester-config") options.requesterConfig = value();
        else if (option == "--steps") options.steps = std::stoull(value());
        else if (option == "--replicas") options.replicas = std::stoull(value());
        else if (option == "--adamw-resume") options.adamwResume = true;
        else if (option == "--restore") options.restoreDigest = value();
        else if (option == "--check-cli") options.checkCli = true;
        else if (option == "--binary-optimizer-digest") options.binaryOptimizerDigest = true;
        else if (option == "--mode") options.mode = value();
        else if (option == "--hierarchical") options.hierarchical = true;
        else if (option == "--rounds") options.rounds = std::stoull(value());
        else if (option == "--placement") options.placement = value();
        else if (option == "--dataset") options.dataset = value();
        else if (option == "--data-dir") options.dataDirectory = value();
        else if (option == "--scenario") options.scenario = value();
        else if (option == "--cancel-after-ms") options.cancelAfterMs = std::stoull(value());
        else if (option == "--print-result-digest") options.printResultDigest = true;
        else if (option == "--check-progress") options.checkProgress = true;
        else throw std::invalid_argument("unknown option " + option);
      }
      if (options.binaryOptimizerDigest &&
          (options.dataset != "qwen" || !options.hierarchical || options.replicas != 4 ||
           options.mode != "sync-dp"))
        throw std::invalid_argument(
          "--binary-optimizer-digest requires --dataset qwen --hierarchical and four replicas");
      if (options.scenario != "normal" && options.scenario != "cancel" &&
          options.scenario != "missing-member" &&
          options.scenario != "unauthorized-shard" &&
          options.scenario != "inference-only-provider") {
        std::cerr << "di-training-probe: unknown --scenario " << options.scenario << "\n";
        return 2;
      }
      if (options.scenario != "normal" && options.dataset != "synthetic") {
        std::cerr << "di-training-probe: --scenario is only supported for --dataset synthetic\n";
        return 2;
      }
      if (options.restoreDigest && !options.adamwResume)
        throw std::invalid_argument("--restore requires --adamw-resume");
      if (options.adamwResume || options.checkCli) {
        if (options.dataset != "synthetic" || options.mode != "sync-dp" ||
            options.scenario != "normal")
          throw std::invalid_argument("AdamW and CLI checks require normal synthetic sync-dp");
        if (options.adamwResume && (options.replicas != 2 || options.steps != 4))
          throw std::invalid_argument("--adamw-resume requires two replicas and four steps");
        if (options.checkCli && options.replicas != 1)
          throw std::invalid_argument("--check-cli requires one replica");
        options.printResultDigest = true;
        options.checkProgress = true;
      }
      if (options.cancelAfterMs == 0) {
        std::cerr << "di-training-probe: --cancel-after-ms must be positive\n";
        return 2;
      }
      if (options.dataset != "synthetic" && options.dataset != "digits" &&
          options.dataset != "qwen") {
        std::cerr << "di-training-probe: --dataset must be synthetic, digits or qwen\n";
        return 2;
      }
      if (options.placement != "dynamic" && options.placement != "fixed") {
        std::cerr << "di-training-probe: --placement must be dynamic or fixed\n";
        return 2;
      }
      if (options.workRoot.empty() || options.requesterConfig.empty()) {
        std::cerr << "di-training-probe: --work-root and --requester-config are required\n";
        return 2;
      }
      if (options.mode != "sync-dp" && options.mode != "fedavg") {
        std::cerr << "di-training-probe: --mode must be sync-dp or fedavg\n";
        return 2;
      }
      if (options.hierarchical && options.dataset == "digits")
        throw std::invalid_argument("--hierarchical requires synthetic or Qwen training");
      if (options.dataset == "digits") {
        digits_probe::DigitsVerifyOptions digits;
        digits.workRoot = options.workRoot;
        digits.requesterConfig = options.requesterConfig;
        digits.dataDirectory = options.dataDirectory;
        digits.mode = options.mode;
        digits.replicas = options.replicas;
        digits.steps = options.steps;
        digits.rounds = options.rounds;
        digits.placement = options.placement;
        return digits_probe::runVerify(digits);
      }
      if (options.dataset == "qwen") {
        if (options.mode == "fedavg"
              ? options.replicas != 4 || !qwen_probe::dividesLocalSteps(options.rounds)
              : !qwen_probe::supportsReplicas(options.replicas) || options.steps < 2)
          throw std::invalid_argument("Qwen requires DP-1/2/4 or FedAvg-4 matching the recipe");
        options.printResultDigest = true;
        return runVerify(options);
      }
      if (options.mode == "fedavg") {
        if (std::find(kSupportedRounds.begin(), kSupportedRounds.end(), options.rounds) ==
            kSupportedRounds.end()) {
          std::cerr << "di-training-probe: --rounds must be one of 1, 2 or 3\n";
          return 2;
        }
        if (options.replicas < 2 || options.replicas > kMaxReplicas) {
          std::cerr << "di-training-probe: a FedAvg plan needs --replicas between 2 and "
                    << kMaxReplicas << "\n";
          return 2;
        }
      }
      else if (std::find(kSupportedSteps.begin(), kSupportedSteps.end(), options.steps) ==
               kSupportedSteps.end()) {
        std::cerr << "di-training-probe: --steps must be one of 1, 2 or 4\n";
        return 2;
      }
      if (options.replicas == 0 || options.replicas > kMaxReplicas) {
        std::cerr << "di-training-probe: --replicas must be between 1 and " << kMaxReplicas
                  << "\n";
        return 2;
      }
      return runVerify(options);
    }
    if (phase == "evaluate") {
      digits_probe::DigitsEvaluateOptions options;
      std::string dataset = "digits";
      for (int index = 2; index < argc; ++index) {
        const std::string option = argv[index];
        const auto value = [&] () -> std::string {
          if (index + 1 >= argc)
            throw std::invalid_argument("missing value for " + option);
          return argv[++index];
        };
        if (option == "--work-root") options.workRoot = value();
        else if (option == "--requester-config") options.requesterConfig = value();
        else if (option == "--dataset") dataset = value();
        else throw std::invalid_argument("unknown option " + option);
      }
      if (options.workRoot.empty() || options.requesterConfig.empty()) {
        std::cerr << "di-training-probe: evaluate requires --work-root and --requester-config\n";
        return 2;
      }
      if (dataset == "qwen")
        return qwen_probe::runEvaluate(options.workRoot, options.requesterConfig);
      if (dataset != "digits")
        throw std::invalid_argument("evaluate --dataset must be digits or qwen");
      return digits_probe::runEvaluate(options);
    }
    printUsage();
    return 2;
  }
  catch (const std::exception& error) {
    std::cerr << "di-training-probe: " << describe(error) << "\n";
    return 1;
  }
}
