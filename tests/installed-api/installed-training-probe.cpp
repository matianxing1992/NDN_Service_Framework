// Spec 294 installed training probe.
//
// Two phases, and this program never spawns a Provider:
//
//   di-training-probe prepare --work-root DIR [--shard-id ID] [--shard-version V]
//                             [--requester-identity NAME] [--provider-identity NAME]
//   di-training-probe verify  --work-root DIR --requester-config DEPLOYMENT.json
//                             [--steps N]
//
// `prepare` writes every piece of material under the explicit work root: the
// training and prediction ONNX graphs, their FULL ONNX_SOURCE catalogs, the
// Provider-local shard, the encoded program material, the Provider-local
// training configuration and an independent FP64 reference.  It then prints
// the digests and every Provider startup argument the orchestration must pass
// to the installed `di-native-provider`.
//
// `verify` opens a Runtime on a deployment-provided requester configuration
// whose `catalog` it replaces with the generated one, so requester identity,
// certificates and trust come from the deployment.  It runs one single-replica
// training request through the public API, saves the encoded result with an
// independently kept digest, reloads it with TrainingResult::load, predicts
// through the ordinary inference path and compares every value against the
// independent reference with the Spec 294 tolerances.
//
// The FP64 reference below never calls the product aggregator, optimizer or
// any ONNX gradient output: it recomputes forward, backward, the LoRA chain
// rule, the DP division and the SGD update in plain double loops.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/api.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program-material.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"

#include <onnx/onnx_pb.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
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

/** Rows written into the Provider-local shard. Every step count in
 * kSupportedSteps divides this row count exactly. */
constexpr std::uint64_t kShardRows = 16;
constexpr std::uint64_t kBatchRows = 4;

const std::vector<std::uint64_t> kSupportedSteps{1, 2, 4};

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
  std::string wire((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
  if (wire.empty())
    throw std::runtime_error("file is empty: " + path.string());
  return wire;
}

void
writeFile(const std::filesystem::path& path, const std::string& wire)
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
shardFeatures()
{
  std::vector<float> values(kShardRows * static_cast<std::uint64_t>(kFeatureWidth));
  for (std::uint64_t row = 0; row < kShardRows; ++row)
    for (std::int64_t column = 0; column < kFeatureWidth; ++column)
      values[row * static_cast<std::uint64_t>(kFeatureWidth) + column] = static_cast<float>(
        (static_cast<double>((row * 7 + static_cast<std::uint64_t>(column) * 3) % 13) / 12.0) *
        0.5 - 0.25);
  return values;
}

std::vector<float>
shardLabels()
{
  std::vector<float> values(kShardRows * static_cast<std::uint64_t>(kLabelWidth));
  for (std::uint64_t row = 0; row < kShardRows; ++row)
    for (std::int64_t column = 0; column < kLabelWidth; ++column)
      values[row * static_cast<std::uint64_t>(kLabelWidth) + column] = static_cast<float>(
        (static_cast<double>((row * 5 + static_cast<std::uint64_t>(column) * 11) % 17) / 16.0) -
        0.5);
  return values;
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

/** Write one inline graph and return its maintained FULL ONNX_SOURCE catalog. */
SourceIdentity
writeSourceCatalog(const std::filesystem::path& directory, const std::string& stem,
                   const std::string& dataPrefix, const onnx::ModelProto& model)
{
  std::string wire;
  if (!model.SerializeToString(&wire))
    throw std::runtime_error("failed to serialize the probe ONNX model");
  const auto file = directory / (stem + ".onnx");
  writeFile(file, wire);

  NativeCanonicalSource source;
  source.modelBytes = toBytes(wire);
  const NativeAssemblyControl control{std::chrono::steady_clock::now() + std::chrono::seconds(60),
    [] {}, 8U << 20, 8U << 20};

  NativeModelDescriptor descriptor;
  descriptor.modelName = stem;
  descriptor.contentDigest = nativePlanningDigest(stem + "-content");
  descriptor.semanticsDigest = nativePlanningDigest(stem + "-semantics");
  descriptor.graphDigest = "sha256:" + std::string(64, '0');
  descriptor.modelFormat = "onnx";
  descriptor.precision = "float32";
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
                {"quantization", "none"}, {"layout", "native"}, {"padding", "none"},
                {"protection_epoch", "epoch-1"},
                {"max_source_bytes", 8U << 20}, {"max_assembled_bytes", 8U << 20},
                {"max_nodes", 256}}},
    {"publication", {{"artifact_root", dataPrefix + "/artifacts"}}},
    {"input_format", "OPAQUE"},
    {"max_payload_bytes", 65536},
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
  std::string requesterIdentity = "/ndnsf-di-training/requester";
  std::string providerIdentity = "/ndnsf-di-training/provider";
};

std::filesystem::path
absolutePath(const std::filesystem::path& path)
{
  return std::filesystem::absolute(path).lexically_normal();
}

int
runPrepare(const PrepareArguments& options)
{
  const auto root = absolutePath(options.workRoot);
  const auto modelsDirectory = root / "models";
  const auto catalogDirectory = root / "catalog";
  const auto shardRoot = root / "shards";
  const auto materialDirectory = root / "program-material";
  const auto saveDirectory = root / "provider-save";
  const auto providerCache = root / "provider-artifact-cache";
  const std::vector<std::filesystem::path> directories{modelsDirectory, catalogDirectory,
    shardRoot, materialDirectory, saveDirectory, providerCache};
  for (const auto& directory : directories)
    std::filesystem::create_directories(directory);

  // Graphs and catalogs.
  const auto training = writeSourceCatalog(modelsDirectory, "probe-train",
                                           "/ndnsf-di-training/probe/train", trainingModel());
  const auto prediction = writeSourceCatalog(modelsDirectory, "probe-predict",
                                             "/ndnsf-di-training/probe/predict",
                                             predictionModel());
  const auto trainingCatalogPath = catalogDirectory / "train-catalog.json";
  const auto predictionCatalogPath = catalogDirectory / "predict-catalog.json";
  writeFile(trainingCatalogPath, nativeCanonicalJson(training.catalog));
  writeFile(predictionCatalogPath, nativeCanonicalJson(prediction.catalog));

  // Program, sealed frozen-base digest and encoded program material.
  const TrainingProgram program(kTrainingModelKey, kPredictionModelKey, probeLayout(),
                                probeInitialValues());
  const auto trainingBytes = toBytes(readFile(modelsDirectory / "probe-train.onnx"));
  const auto predictionBytes = toBytes(readFile(modelsDirectory / "probe-predict.onnx"));
  const auto frozenBaseDigest = program.validateSource(trainingBytes, &predictionBytes);
  const auto material = encodeTrainingProgramMaterial(program);
  const auto materialPath = materialDirectory / (program.digest() + ".json");
  writeFile(materialPath, material);

  // Provider-local shard document.
  NativeJson shardDocument{
    {"schema", TRAINING_PROVIDER_SHARD_SCHEMA_V1},
    {"id", options.shardId},
    {"version", options.shardVersion},
    {"feature_width", static_cast<std::uint64_t>(kFeatureWidth)},
    {"label_width", static_cast<std::uint64_t>(kLabelWidth)},
    {"samples", NativeJson::array()}};
  const auto features = shardFeatures();
  const auto labels = shardLabels();
  for (std::uint64_t row = 0; row < kShardRows; ++row) {
    NativeJson featureRow = NativeJson::array();
    NativeJson labelRow = NativeJson::array();
    for (std::int64_t column = 0; column < kFeatureWidth; ++column)
      featureRow.push_back(static_cast<double>(
        features[row * static_cast<std::uint64_t>(kFeatureWidth) + column]));
    for (std::int64_t column = 0; column < kLabelWidth; ++column)
      labelRow.push_back(static_cast<double>(
        labels[row * static_cast<std::uint64_t>(kLabelWidth) + column]));
    shardDocument["samples"].push_back(
      NativeJson{{"features", featureRow}, {"labels", labelRow}});
  }
  const auto shardWire = nativeCanonicalJson(shardDocument);
  const auto shardDigest = nativePlanningDigest(shardWire);
  const auto shardPath = shardRoot / options.shardId / (options.shardVersion + ".shard");
  writeFile(shardPath, shardWire);

  // Provider-local training configuration: exactly the eight schema fields.
  NativeTrainingOfferGrantV1 grant;
  grant.requesterIdentity = options.requesterIdentity;
  grant.programDigest = program.digest();
  grant.trainingSourceDigest = training.sourceDigest;
  grant.trainingGraphDigest = training.graphDigest;
  grant.shards = {{options.shardId, options.shardVersion, shardDigest}};
  // A single-replica plan publishes no update object, so it authorizes no
  // update receiver.
  grant.updateReceivers = {};
  NativeJson permissions = NativeJson::array();
  permissions.push_back(nativeParseJson(grant.canonicalJson()));
  NativeJson trainingConfig = NativeJson::object();
  trainingConfig["schema"] = "ndnsf-di-local-training-config-v1";
  trainingConfig["shard_root"] = shardRoot.string();
  trainingConfig["save_dir"] = saveDirectory.string();
  trainingConfig["max_shard_samples"] = kShardRows;
  trainingConfig["max_shard_bytes"] = static_cast<std::uint64_t>(1U << 20);
  trainingConfig["max_program_material_bytes"] = static_cast<std::uint64_t>(1U << 20);
  trainingConfig["shard_permissions"] = permissions;
  trainingConfig["program_material_dir"] = materialDirectory.string();
  const auto trainingConfigPath = root / "provider-training.json";
  writeFile(trainingConfigPath, nativeCanonicalJson(trainingConfig));

  // Independent FP64 reference for every supported step count.
  const auto referenceFeatures = toDouble(features);
  const auto referenceLabels = toDouble(labels);
  const auto evaluation = toDouble(predictionFeatures());
  NativeJson scenarios = NativeJson::array();
  for (const auto steps : kSupportedSteps) {
    const auto rowsPerStep = static_cast<std::size_t>(kShardRows / steps);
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
    NativeJson parameters = NativeJson::array();
    const std::vector<std::pair<std::string, const std::vector<double>*>> ordered{
      {"A1", &state.a1}, {"B1", &state.b1}, {"A2", &state.a2}, {"B2", &state.b2}};
    for (const auto& [name, values] : ordered) {
      NativeJson row = NativeJson::array();
      for (const auto value : *values)
        row.push_back(value);
      parameters.push_back(NativeJson{{"name", name}, {"values", row}});
    }
    NativeJson expectedLogits = NativeJson::array();
    for (const auto value : logits)
      expectedLogits.push_back(value);
    scenarios.push_back(NativeJson{{"steps", steps}, {"parameters", parameters},
                                   {"logits", expectedLogits}});
  }
  const NativeJson reference{
    {"schema", kReferenceSchema},
    {"prediction_features", [&] {
       NativeJson row = NativeJson::array();
       for (const auto value : predictionFeatures())
         row.push_back(static_cast<double>(value));
       return row;
     }()},
    {"scenarios", scenarios}};
  const auto referencePath = root / "reference.json";
  writeFile(referencePath, nativeCanonicalJson(reference));

  const NativeJson manifest{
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
    {"training_model_file", (modelsDirectory / "probe-train.onnx").string()},
    {"prediction_model_file", (modelsDirectory / "probe-predict.onnx").string()},
    {"program_material", materialPath.string()},
    {"reference", referencePath.string()},
    {"provider_training_config", trainingConfigPath.string()},
    {"shard", {{"id", options.shardId}, {"version", options.shardVersion},
               {"digest", shardDigest}, {"rows", kShardRows}, {"path", shardPath.string()}}},
    {"geometry", {{"feature_width", static_cast<std::uint64_t>(kFeatureWidth)},
                  {"label_width", static_cast<std::uint64_t>(kLabelWidth)},
                  {"sample_capacity", static_cast<std::uint64_t>(kSampleCapacity)},
                  {"batch_rows", kBatchRows}}},
    {"requester_identity", options.requesterIdentity},
    {"provider_identity", options.providerIdentity},
    {"supported_steps", [&] {
       NativeJson row = NativeJson::array();
       for (const auto steps : kSupportedSteps)
         row.push_back(steps);
       return row;
     }()}};
  const auto manifestPath = root / "probe-manifest.json";
  writeFile(manifestPath, nativeCanonicalJson(manifest));

  std::cout << "PHASE prepare\n";
  std::cout << "WORK_ROOT " << root.string() << "\n";
  std::cout << "PROGRAM_DIGEST " << program.digest() << "\n";
  std::cout << "LAYOUT_DIGEST " << program.layoutDigest() << "\n";
  std::cout << "INITIALIZER_DIGEST " << program.initializerDigest() << "\n";
  std::cout << "FROZEN_BASE_DIGEST " << frozenBaseDigest << "\n";
  std::cout << "TRAINING_SOURCE_DIGEST " << training.sourceDigest << "\n";
  std::cout << "TRAINING_GRAPH_DIGEST " << training.graphDigest << "\n";
  std::cout << "PREDICTION_SOURCE_DIGEST " << prediction.sourceDigest << "\n";
  std::cout << "PREDICTION_GRAPH_DIGEST " << prediction.graphDigest << "\n";
  std::cout << "SHARD id=" << options.shardId << " version=" << options.shardVersion
            << " rows=" << kShardRows << " digest=" << shardDigest << "\n";
  std::cout << "REQUESTER_IDENTITY " << options.requesterIdentity << "\n";
  std::cout << "PROVIDER_IDENTITY " << options.providerIdentity << "\n";
  std::cout << "MANIFEST " << manifestPath.string() << "\n";
  std::cout << "REFERENCE " << referencePath.string() << "\n";
  std::cout << "SUPPORTED_STEPS";
  for (const auto steps : kSupportedSteps)
    std::cout << " " << steps;
  std::cout << "\n";

  // Every Provider startup argument this probe knows the training path needs.
  // `--config` and `--selection-offer-key-file` are deployment-owned: this
  // probe never invents Provider credentials.
  std::cout << "PROVIDER_ARG --config <orchestration-supplied local-provider.json>\n";
  std::cout << "PROVIDER_ARG --serve\n";
  std::cout << "PROVIDER_ARG --selection-provisioned\n";
  std::cout << "PROVIDER_ARG --selection-offer-key-file <orchestration-supplied ed25519.pem>\n";
  std::cout << "PROVIDER_ARG --training-config " << trainingConfigPath.string() << "\n";
  std::cout << "PROVIDER_ARG --artifact-cache-dir " << providerCache.string() << "\n";
  std::cout << "PROVIDER_ARG --offer-backend onnxruntime-cpu\n";
  std::cout << "PROVIDER_ARG --tensor-auth ecdsa-manifest\n";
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
  std::cout << "CONTROLLER_GRANT_SERVICE " << EXECUTION_LEASE_SERVICE_NAME << "\n";
  std::cout << "CONTROLLER_NOTE the Controller policy must grant this service to the Provider "
               "identity and to the requester identity, in addition to the served service\n";

  std::cout << "VERIFY_COMMAND di-training-probe verify --work-root " << root.string()
            << " --requester-config <deployment requester.json> --steps 4\n";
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
};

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

int
runVerify(const VerifyArguments& options)
{
  Report report;
  const auto root = absolutePath(options.workRoot);
  const auto manifest = nativeParseJson(readFile(root / "probe-manifest.json"));
  if (manifest.value("schema", std::string{}) != kManifestSchema)
    throw std::runtime_error("probe manifest schema is not " + std::string(kManifestSchema));
  const auto providerIdentity = manifest.value("provider_identity", std::string{});
  if (providerIdentity.empty())
    throw std::runtime_error("probe manifest carries no provider identity");

  const auto program = TrainingProgram::fromCanonicalJson(
    manifest.at("program_canonical_json").get<std::string>());
  const auto reference = nativeParseJson(readFile(manifest.at("reference").get<std::string>()));
  if (reference.value("schema", std::string{}) != kReferenceSchema)
    throw std::runtime_error("probe reference schema is not " + std::string(kReferenceSchema));

  const NativeJson* scenario = nullptr;
  for (const auto& entry : reference.at("scenarios"))
    if (entry.at("steps").get<std::uint64_t>() == options.steps)
      scenario = &entry;
  if (scenario == nullptr)
    throw std::runtime_error("the probe reference has no expectation for --steps " +
                             std::to_string(options.steps));

  std::map<std::string, std::vector<double>> expectedParameters;
  for (const auto& parameter : scenario->at("parameters"))
    expectedParameters[parameter.at("name").get<std::string>()] =
      parameter.at("values").get<std::vector<double>>();
  const auto expectedLogits = scenario->at("logits").get<std::vector<double>>();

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
  // Each generated catalog declares 8 MiB source and 8 MiB assembled material,
  // and the training package stays retained after its request, so the
  // preparation cache has to hold both packages plus the retained training
  // material. The earlier 32 MiB budget contradicted the probe's own catalogs.
  config.maxPreparedBytes = 128U * 1024U * 1024U;
  config.preparationJobTimeout = std::chrono::seconds(120);

  auto runtime = Runtime::open(std::move(config));
  auto user = runtime->user();

  // One single-replica synchronous DP request over the prepared training model.
  const auto prepared = user.prepareTraining(program, PrepareOptions{});
  report.check("prepare-training", prepared.trainingBinding().has_value(),
               "prepared model carries no training binding");

  const auto shardId = manifest.at("shard").at("id").get<std::string>();
  const auto shardVersion = manifest.at("shard").at("version").get<std::string>();
  const auto shardDigest = manifest.at("shard").at("digest").get<std::string>();
  const auto shardRows = manifest.at("shard").at("rows").get<std::uint64_t>();
  const auto rowsPerStep = shardRows / options.steps;
  if (rowsPerStep == 0 || rowsPerStep * options.steps != shardRows)
    throw std::runtime_error("the shard row count is not divisible by --steps");

  TrainingSpec spec;
  spec.mode = TrainingReplicaMode::SyncDp;
  spec.replicas = 1;
  spec.accumulation = (rowsPerStep + kBatchRows - 1) / kBatchRows;
  spec.optimizer.kind = TrainingOptimizerKind::Sgd;
  spec.optimizer.learningRate = kLearningRate;
  spec.maxResultBytes = 1U << 20;
  {
    TrainingRoleAssignment role;
    role.roleIndex = 0;
    role.shard = {shardId, shardVersion, shardDigest, 0, shardRows, kBatchRows};
    spec.roles.push_back(role);
    for (std::uint64_t step = 0; step < options.steps; ++step) {
      TrainingStepAssignment assignment;
      assignment.stepIndex = step;
      TrainingStepRoleRange range;
      range.roleIndex = 0;
      range.range = {shardId, shardVersion, shardDigest, step * rowsPerStep, rowsPerStep,
                     kBatchRows};
      assignment.ranges.push_back(range);
      spec.steps.push_back(assignment);
    }
  }

  TrainingRequest request{prepared, spec, NativeRequestOptions{}};
  request.options.timeoutMs = 600000;
  request.options.ackTimeoutMs = 30000;
  request.options.outputMode = "FULL";
  // Declaring the expected Provider lets the client close the ACK stage as
  // soon as that Provider has answered, so the Selection is published well
  // inside the Provider's pending-request window instead of after the full
  // ACK timeout.
  request.options.providerNames = {ndn::Name(providerIdentity)};

  const auto handle = user.request(std::move(request));
  const auto result = handle.result(std::chrono::milliseconds(600000));
  const auto trained = result.training();

  report.check("committed-steps", trained.finalVersion == options.steps,
               "final version " + std::to_string(trained.finalVersion) + " differs from " +
               std::to_string(options.steps));
  report.check("member-count", trained.memberCount == 1,
               "member count " + std::to_string(trained.memberCount) + " differs from 1");

  // The encoded result and its independently kept digest.
  const auto resultPath = temporary / "training-result.bin";
  writeFile(resultPath, std::string(result.payload.begin(), result.payload.end()));
  const auto expectedDigest =
    nativePlanningDigest(result.payload.data(), result.payload.size());

  const auto reloaded = TrainingResult::load(resultPath, program, expectedDigest);
  report.check("result-reload", true, "");

  const bool singleStep = options.steps == 1;
  const double parameterAtol = singleStep ? kSingleStepAtol : kAccumulatedAtol;
  const double parameterRtol = singleStep ? kSingleStepRtol : kAccumulatedRtol;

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
  if (options.steps >= 2) {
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

  // Reloaded parameters drive an ordinary prediction request.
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
  predictionOptions.providerNames = {providerIdentity};
  const auto predictionHandle = user.request(predictionModel, predictionInput, predictionOptions);
  const auto predictionResult = predictionHandle.result(std::chrono::milliseconds(120000));

  const auto logitsMatch = predictionResult.matchesFloat32Tensor(
    "logits", [&] {
      std::vector<float> values(expectedLogits.begin(), expectedLogits.end());
      return values;
    }(), {kSampleCapacity, kLabelWidth}, kAccumulatedAtol, kAccumulatedRtol);

  std::string logitsBoundary;
  if (!logitsMatch) {
    logitsBoundary = "logits differ from the independent reference";
    try {
      const auto bundle = decodeTensorBundle(predictionResult.payload);
      for (const auto& tensor : bundle) {
        if (tensor.name != "logits")
          continue;
        std::vector<float> values(tensor.payload.size() / sizeof(float));
        std::copy(tensor.payload.begin(), tensor.payload.end(),
                  reinterpret_cast<std::uint8_t*>(values.data()));
        const auto violation = firstViolation(values, expectedLogits, kAccumulatedAtol,
                                              kAccumulatedRtol, "logits");
        if (violation)
          logitsBoundary = *violation;
      }
    }
    catch (const std::exception& error) {
      logitsBoundary += " (payload is not a tensor bundle: " + std::string(error.what()) + ")";
    }
  }
  report.check("reloaded-prediction", logitsMatch, logitsBoundary);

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
    << "                                  [--provider-identity NAME]\n"
    << "       di-training-probe verify --work-root DIR --requester-config DEPLOYMENT.json\n"
    << "                                 [--steps N]\n";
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
      for (int index = 2; index < argc; ++index) {
        const std::string option = argv[index];
        const auto value = [&] () -> std::string {
          if (index + 1 >= argc)
            throw std::invalid_argument("missing value for " + option);
          return argv[++index];
        };
        if (option == "--work-root") options.workRoot = value();
        else if (option == "--shard-id") options.shardId = value();
        else if (option == "--shard-version") options.shardVersion = value();
        else if (option == "--requester-identity") options.requesterIdentity = value();
        else if (option == "--provider-identity") options.providerIdentity = value();
        else throw std::invalid_argument("unknown option " + option);
      }
      if (options.workRoot.empty()) {
        std::cerr << "di-training-probe: --work-root is required\n";
        return 2;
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
        else throw std::invalid_argument("unknown option " + option);
      }
      if (options.workRoot.empty() || options.requesterConfig.empty()) {
        std::cerr << "di-training-probe: --work-root and --requester-config are required\n";
        return 2;
      }
      if (std::find(kSupportedSteps.begin(), kSupportedSteps.end(), options.steps) ==
          kSupportedSteps.end()) {
        std::cerr << "di-training-probe: --steps must be one of 1, 2 or 4\n";
        return 2;
      }
      return runVerify(options);
    }
    printUsage();
    return 2;
  }
  catch (const std::exception& error) {
    std::cerr << "di-training-probe: " << describe(error) << "\n";
    return 1;
  }
}
