// Spec272 T01(b) first slice: explicit typed state on the real C++ whole-region
// runner.  Two behaviours are proved with a self-contained inline ONNX graph:
//   1. a persistent float state pair plus an explicit int64 cursor pair survive
//      PREFILL -> DECODE -> DECODE on the production OnnxRuntimeModelRunner;
//   2. an admitted two-stage Selection projection binds the same stateful role
//      through bindNativeRunnerPreparationContext/bindNativeWholeRegionEntry,
//      hands the stage-0 activation to stage 1, and produces logits that match
//      an independent recurrence oracle.
// A swapped successor map for two same-dtype/same-shape pairs is exercised as a
// negative case: it must be either rejected or observably wrong, never silent.

#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/native-onnx-entry-extraction.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-whole-region-entry.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"

#include <onnx/onnx_pb.h>
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

namespace ndnsf::di {
namespace {

constexpr const char* PROVIDER_IDENTITY = "/fixture/spec272-provider";
constexpr const char* PROVIDER_BOOT_ID = "spec272-boot";

constexpr double FLOAT_TOLERANCE = 1e-5;

void
addValueInfo(onnx::ValueInfoProto* value, const std::string& name, int elementType,
             std::initializer_list<std::int64_t> dimensions)
{
  value->set_name(name);
  auto* tensor = value->mutable_type()->mutable_tensor_type();
  tensor->set_elem_type(elementType);
  for (const auto dimension : dimensions)
    tensor->mutable_shape()->add_dim()->set_dim_value(dimension);
}

onnx::NodeProto*
addNode(onnx::GraphProto* graph, const std::string& operation, const std::string& name,
        std::initializer_list<std::string> inputs, const std::string& output)
{
  auto* node = graph->add_node();
  node->set_name(name);
  node->set_op_type(operation);
  for (const auto& input : inputs)
    node->add_input(input);
  node->add_output(output);
  return node;
}

void
addCastToFloat(onnx::GraphProto* graph, const std::string& name,
               const std::string& input, const std::string& output)
{
  auto* node = addNode(graph, "Cast", name, {input}, output);
  auto* attribute = node->add_attribute();
  attribute->set_name("to");
  attribute->set_type(onnx::AttributeProto::INT);
  attribute->set_i(onnx::TensorProto::FLOAT);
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
addFloatInitializer(onnx::GraphProto* graph, const std::string& name,
                    std::initializer_list<std::int64_t> dimensions,
                    std::initializer_list<float> values)
{
  auto* initializer = graph->add_initializer();
  initializer->set_name(name);
  initializer->set_data_type(onnx::TensorProto::FLOAT);
  for (const auto dimension : dimensions)
    initializer->add_dims(dimension);
  for (const auto value : values)
    initializer->add_float_data(value);
}

onnx::ModelProto
emptyModel(const std::string& graphName)
{
  onnx::ModelProto model;
  model.set_ir_version(8);
  model.set_producer_name("spec272-whole-region-fixture");
  model.add_opset_import()->set_version(17);
  model.mutable_graph()->set_name(graphName);
  return model;
}

/** Explicit float state pair + int64 cursor pair.
 *
 *   state_out = state_in + x
 *   y         = state_out * float(cursor_in)
 *   cursor_out = cursor_in + 1
 *
 * The cursor multiplies the activation, so exchanging the cursor pair with the
 * float pair changes both dtype and value and cannot pass silently.
 */
onnx::ModelProto
explicitTypedStateModel()
{
  auto model = emptyModel("spec272-explicit-typed-state");
  auto* graph = model.mutable_graph();
  addValueInfo(graph->add_input(), "x", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_input(), "state_in", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_input(), "cursor_in", onnx::TensorProto::INT64, {1});
  addValueInfo(graph->add_output(), "y", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_output(), "state_out", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_output(), "cursor_out", onnx::TensorProto::INT64, {1});
  addInt64Initializer(graph, "one_i64", {1}, {1});
  addNode(graph, "Add", "add-state", {"state_in", "x"}, "state_out");
  addCastToFloat(graph, "cast-cursor", "cursor_in", "cursor_f");
  addNode(graph, "Mul", "scale-by-cursor", {"state_out", "cursor_f"}, "y");
  addNode(graph, "Add", "increment-cursor", {"cursor_in", "one_i64"}, "cursor_out");
  return model;
}

/** Two same-dtype/same-shape float state pairs plus an int64 cursor.
 *
 *   a_out = a_in + x
 *   b_out = b_in - x
 *   y     = a_out + 3 * b_out + float(cursor_in)
 *   cursor_out = cursor_in + 2
 *
 * a and b are structurally indistinguishable, which is exactly why a swapped
 * successor map cannot be rejected by shape/dtype checks and must instead be
 * detected by the values it produces.
 */
onnx::ModelProto
swappableStateModel()
{
  auto model = emptyModel("spec272-swappable-state");
  auto* graph = model.mutable_graph();
  addValueInfo(graph->add_input(), "x", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_input(), "a_in", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_input(), "b_in", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_input(), "cursor_in", onnx::TensorProto::INT64, {1});
  addValueInfo(graph->add_output(), "y", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_output(), "a_out", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_output(), "b_out", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_output(), "cursor_out", onnx::TensorProto::INT64, {1});
  addInt64Initializer(graph, "two_i64", {1}, {2});
  addFloatInitializer(graph, "three_f", {1}, {3.0f});
  addNode(graph, "Add", "add-a", {"a_in", "x"}, "a_out");
  addNode(graph, "Sub", "sub-b", {"b_in", "x"}, "b_out");
  addNode(graph, "Add", "increment-cursor", {"cursor_in", "two_i64"}, "cursor_out");
  addCastToFloat(graph, "cast-cursor", "cursor_in", "cursor_f");
  addNode(graph, "Mul", "scale-b", {"b_out", "three_f"}, "b_scaled");
  addNode(graph, "Add", "combine", {"a_out", "b_scaled"}, "a_plus_b");
  addNode(graph, "Add", "combine-cursor", {"a_plus_b", "cursor_f"}, "y");
  return model;
}

/** Stage 0 of the two-role plan: state + cursor in, activation + both successors out.
 *
 *   state_out  = state_in + x
 *   activation = state_out + float(cursor_in)
 *   cursor_out = cursor_in + 1
 */
onnx::ModelProto
stageZeroModel()
{
  auto model = emptyModel("spec272-stage-0");
  auto* graph = model.mutable_graph();
  addValueInfo(graph->add_input(), "x", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_input(), "state_in", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_input(), "cursor_in", onnx::TensorProto::INT64, {1});
  addValueInfo(graph->add_output(), "activation", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_output(), "state_out", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_output(), "cursor_out", onnx::TensorProto::INT64, {1});
  addInt64Initializer(graph, "one_i64", {1}, {1});
  addNode(graph, "Add", "add-state", {"state_in", "x"}, "state_out");
  addCastToFloat(graph, "cast-cursor", "cursor_in", "cursor_f");
  addNode(graph, "Add", "add-cursor", {"state_out", "cursor_f"}, "activation");
  addNode(graph, "Add", "increment-cursor", {"cursor_in", "one_i64"}, "cursor_out");
  return model;
}

/** Stage 1 of the two-role plan: stateless activation -> logits.
 *
 *   logits = activation * 2 + 1
 */
onnx::ModelProto
stageOneModel()
{
  auto model = emptyModel("spec272-stage-1");
  auto* graph = model.mutable_graph();
  addValueInfo(graph->add_input(), "activation", onnx::TensorProto::FLOAT, {1, 4});
  addValueInfo(graph->add_output(), "logits", onnx::TensorProto::FLOAT, {1, 4});
  addFloatInitializer(graph, "two_f", {1}, {2.0f});
  addFloatInitializer(graph, "one_f", {1}, {1.0f});
  addNode(graph, "Mul", "scale-activation", {"activation", "two_f"}, "scaled");
  addNode(graph, "Add", "bias-activation", {"scaled", "one_f"}, "logits");
  return model;
}

/** Owns one serialized ONNX model named exactly `model.onnx`, as the whole-region
 * artifact contract requires, and removes it after the case. */
class ModelFile
{
public:
  explicit ModelFile(const onnx::ModelProto& model, const std::string& stem)
  {
    static std::atomic<std::uint64_t> sequence{0};
    const auto unique = std::to_string(::getpid()) + "-" +
      std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + "-" +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    m_root = std::filesystem::temp_directory_path() /
      ("ndnsf-spec272-" + stem + "-" + unique);
    if (!std::filesystem::create_directory(m_root))
      throw std::runtime_error("spec272 fixture directory already exists");
    path = m_root / "model.onnx";
    std::string wire;
    if (!model.SerializeToString(&wire))
      throw std::runtime_error("spec272 fixture serialization failed");
    {
      std::ofstream output(path, std::ios::binary);
      output.write(wire.data(), static_cast<std::streamsize>(wire.size()));
      output.close();
      if (!output)
        throw std::runtime_error("spec272 fixture write failed");
    }
    digest = nativePlanningDigest(wire);
    bytes = wire.size();
  }

  ~ModelFile()
  {
    std::error_code error;
    std::filesystem::remove_all(m_root, error);
  }

  ModelFile(const ModelFile&) = delete;
  ModelFile& operator=(const ModelFile&) = delete;

  std::filesystem::path root() const { return m_root; }
  std::filesystem::path path;
  std::string digest;
  std::uint64_t bytes = 0;

private:
  std::filesystem::path m_root;
};

/** Complete small-state observer: records every element of the resident successor
 * state, which is what lets the test compare float and int64 state values against
 * its own recurrence oracle instead of the runner's returned handles. */
class CapturingStateProbe
  : public OnnxKvStateObserver
  , public OnnxCompleteKvStateObserver
{
public:
  bool
  wants(const RoleExecutionContext& context) const override
  {
    // Session construction runs a lineage-free warmup invocation; only a real
    // streamed request epoch owns resident state to observe.
    return context.streamingStateExecution && !context.requestId.empty();
  }

  bool
  wantsCompleteSmallState(const RoleExecutionContext&) const override
  {
    return true;
  }

  void
  record(const RoleExecutionContext& context,
         std::vector<OnnxKvStateSample> samples) override
  {
    records[context.inferenceEpoch] = std::move(samples);
  }

  std::map<std::uint64_t, std::vector<OnnxKvStateSample>> records;
};

const OnnxKvStateSample*
findSample(const std::vector<OnnxKvStateSample>& samples, const std::string& name)
{
  const auto found = std::find_if(samples.begin(), samples.end(),
    [&name] (const auto& sample) { return sample.inputName == name; });
  return found == samples.end() ? nullptr : &*found;
}

std::string
successorMap(const std::vector<std::pair<std::string, std::string>>& pairs)
{
  std::string result;
  for (const auto& pair : pairs) {
    if (!result.empty()) result += ',';
    result += pair.first + '=' + pair.second;
  }
  return result;
}

TensorBundle
floatInput(const std::string& name, const std::vector<float>& values)
{
  NamedTensor tensor;
  tensor.name = name;
  tensor.elementType = TensorElementType::Float32;
  tensor.shape = {1, static_cast<std::int64_t>(values.size())};
  tensor.payload.resize(values.size() * sizeof(float));
  std::memcpy(tensor.payload.data(), values.data(), tensor.payload.size());
  return makeEncodedTensorBundle(name, {std::move(tensor)});
}

std::string
textPayload(const NamedTensorView& view)
{
  return std::string(reinterpret_cast<const char*>(view.payload.data()), view.payload.size());
}

std::vector<float>
floatValues(const NamedTensorView& view)
{
  if (view.elementType != TensorElementType::Float32 ||
      view.payload.size() % sizeof(float) != 0)
    throw std::runtime_error("tensor is not a dense float32 vector: " + view.name);
  std::vector<float> values(view.payload.size() / sizeof(float));
  std::memcpy(values.data(), view.payload.data(), view.payload.size());
  return values;
}

void
checkFloatValues(const std::vector<float>& actual, const std::vector<float>& expected,
                 const std::string& what)
{
  BOOST_REQUIRE_EQUAL(actual.size(), expected.size());
  for (std::size_t index = 0; index < actual.size(); ++index) {
    const auto difference = static_cast<double>(actual[index]) -
                            static_cast<double>(expected[index]);
    BOOST_CHECK_MESSAGE(std::abs(difference) <= FLOAT_TOLERANCE,
      what << "[" << index << "] actual=" << actual[index]
           << " expected=" << expected[index]);
  }
}

bool
anyFloatDiffers(const std::vector<float>& actual, const std::vector<float>& expected,
                double tolerance)
{
  if (actual.size() != expected.size()) return true;
  for (std::size_t index = 0; index < actual.size(); ++index) {
    if (std::abs(static_cast<double>(actual[index]) -
                 static_cast<double>(expected[index])) > tolerance)
      return true;
  }
  return false;
}

/** Independent recurrence oracle for the explicit typed-state fixture. */
struct TypedStateReference
{
  std::vector<float> state;
  std::int64_t cursor = 0;
};

void
applyTypedStateReference(TypedStateReference& reference, const std::vector<float>& x,
                         std::vector<float>& expectedState,
                         std::vector<float>& expectedOutput,
                         std::int64_t& expectedCursor)
{
  expectedState.assign(reference.state.size(), 0.0f);
  expectedOutput.assign(reference.state.size(), 0.0f);
  for (std::size_t index = 0; index < reference.state.size(); ++index)
    expectedState[index] = reference.state[index] + x[index];
  for (std::size_t index = 0; index < reference.state.size(); ++index)
    expectedOutput[index] = expectedState[index] *
      static_cast<float>(reference.cursor);
  expectedCursor = reference.cursor + 1;
  reference.state = expectedState;
  reference.cursor = expectedCursor;
}

NativeModelRunnerSpec
typedStateRunnerSpec(const ModelFile& model)
{
  NativeModelRunnerSpec spec;
  spec.role = "role/whole-region";
  spec.kind = "onnx";
  spec.backend = "onnxruntime-cpu";
  spec.path = model.path.string();
  spec.metadata = {
    {"providerIdentity", PROVIDER_IDENTITY},
    {"providerBootId", PROVIDER_BOOT_ID},
    {"inputNames", "x,state_in,cursor_in"},
    {"outputNames", "y,state_out,cursor_out"},
    {"statefulModel", "true"},
    {"stateInputNames", "state_in,cursor_in"},
    {"stateOutputNames", "state_out,cursor_out"},
    {"stateSuccessorMap", successorMap({{"state_in", "state_out"},
                                       {"cursor_in", "cursor_out"}})},
    // Explicit shapes, not the shapeForInput name heuristic.
    {"inputShape.x", "1,4"},
    {"inputShape.state_in", "1,4"},
    {"inputShape.cursor_in", "1"},
    {"forceOutputBundle", "true"},
  };
  return spec;
}

NativeExecutionStepSpec
stepWithSlots(const std::string& stepId, const std::string& unitId,
              const std::string& artifactEntry,
              std::pair<std::uint64_t, std::uint64_t> sourceLayers,
              std::vector<NativeStepSlotSpec> inputSlots,
              std::vector<NativeStepSlotSpec> outputSlots,
              std::vector<std::string> localStateSlots)
{
  NativeExecutionStepSpec step;
  step.stepId = stepId;
  step.unitId = unitId;
  step.operation = "CALL_SUBGRAPH";
  step.artifactEntry = artifactEntry;
  step.sourceLayers = sourceLayers;
  step.inputSlots = std::move(inputSlots);
  step.outputSlots = std::move(outputSlots);
  step.localStateSlots = std::move(localStateSlots);
  return step;
}

NativeStepSlotSpec
slot(const std::string& slotId, const std::string& source, const std::string& dtype,
     std::initializer_list<std::int64_t> shape)
{
  NativeStepSlotSpec value;
  value.slotId = slotId;
  value.source = source;
  value.dtype = dtype;
  value.shape.assign(shape.begin(), shape.end());
  value.layoutDigest = nativePlanningDigest("spec272-layout:" + slotId);
  return value;
}

/** Two-role plan: one CALL_SUBGRAPH per degree-one stage. */
NativeExecutionPlan
twoRolePlan()
{
  NativeExecutionPlan plan;
  plan.serviceName = "/fixture/spec272";
  plan.modelName = "spec272-two-role";
  plan.modelFamily = "generic-onnx";
  plan.roles = {"stage0", "stage1"};
  plan.tensorDegree = 1;
  plan.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  plan.stageLayout = {
    {"stage-0", nativePlanningDigest("spec272-stage-0-region"), {"stage0"}},
    {"stage-1", nativePlanningDigest("spec272-stage-1-region"), {"stage1"}},
  };
  plan.steps = {
    stepWithSlots("stage0/call/0", "stage0", "spec272/stage0/call", {0, 1},
                  {slot("x", "EPOCH_INPUT", "float32", {1, 4})},
                  {slot("activation", "LOCAL_STEP", "float32", {1, 4})},
                  {"state_in", "cursor_in"}),
    stepWithSlots("stage1/call/0", "stage1", "spec272/stage1/call", {1, 2},
                  {slot("activation", "EPOCH_INPUT", "float32", {1, 4})},
                  {slot("logits", "LOCAL_STEP", "float32", {1, 4})},
                  {}),
  };
  return plan;
}

NativeSelectionRoleV3
roleContract(const std::string& name, std::uint64_t layerBegin, std::uint64_t layerEnd,
             std::vector<NativeAssemblyTensorContractV3> expectedInputs,
             std::vector<NativeAssemblyTensorContractV3> expectedOutputs)
{
  NativeSelectionRoleV3 role;
  role.role = name;
  role.selectedRole = name;
  role.rank = 0;
  role.layerBegin = layerBegin;
  role.layerEnd = layerEnd;
  role.backend = "onnxruntime-cpu";
  role.backendAbi = "onnxruntime-1-cpu";
  role.roleKind = "COMPONENT_SET";
  role.adapterId = "spec272-fixture";
  role.adapterVersion = "1";
  role.graphDigest = nativePlanningDigest("spec272-graph:" + name);
  role.artifactDigest = nativePlanningDigest("spec272-artifact:" + name);
  role.recipeDigest = nativePlanningDigest("spec272-recipe:" + name);
  role.modelManifestDigest = nativePlanningDigest("spec272-manifest:" + name);
  role.artifactProfileDigest = nativePlanningDigest("spec272-profile:" + name);
  role.canonicalInitializerDigest = nativePlanningDigest("spec272-initializer:" + name);
  role.adapterDescriptorDigest = nativePlanningDigest("spec272-adapter:" + name);
  role.assemblerDescriptorDigest = nativePlanningDigest("spec272-assembler:" + name);
  role.precision = "fp32";
  role.quantization = "none";
  role.layout = "native";
  role.padding = "none";
  role.maxSourceBytes = 1U << 20;
  role.maxAssembledBytes = 1U << 20;
  role.maxNodes = 16;
  role.tensorParallelDegree = 0;
  role.tensorParallelRank = 0;
  role.expectedInputs = std::move(expectedInputs);
  role.expectedOutputs = std::move(expectedOutputs);
  return role;
}

NativeAssemblyTensorContractV3
boundaryPort(const std::string& name, const std::string& dtype,
             std::initializer_list<std::int64_t> shape)
{
  NativeAssemblyTensorContractV3 port;
  port.name = name;
  port.dtype = dtype;
  port.shape.assign(shape.begin(), shape.end());
  return port;
}

NativeSelectionProjectionV3
twoRoleProjection(const NativeExecutionPlan& plan, bool stageZero)
{
  NativeSelectionProjectionV3 projection;
  projection.provider = PROVIDER_IDENTITY;
  projection.requestId = "/fixture/spec272";
  projection.attempt = 1;
  projection.planCoreDigest = nativePlanningDigest("spec272-plan-core");
  projection.planDigest = nativePlanningDigest("spec272-plan");
  projection.ackClosedDigest = nativePlanningDigest("spec272-ack");
  projection.offerDigest = nativePlanningDigest("spec272-offer");
  projection.securityPolicySnapshotDigest = nativePlanningDigest("spec272-security");
  projection.deadlineMs = 120000;
  if (stageZero) {
    projection.selectedRole = roleContract("stage0", 0, 1,
      {boundaryPort("x", "float32", {1, 4}),
       boundaryPort("state_in", "float32", {1, 4}),
       boundaryPort("cursor_in", "int64", {1})},
      {boundaryPort("activation", "float32", {1, 4}),
       boundaryPort("state_out", "float32", {1, 4}),
       boundaryPort("cursor_out", "int64", {1})});
    projection.generationContract.enabled = true;
    projection.generationContract.mode = "automatic";
    projection.generationContract.tokenInputName = "x";
    projection.generationContract.stateInputNames = {"state_in", "cursor_in"};
    projection.generationContract.stateOutputNames = {"state_out", "cursor_out"};
    projection.generationContract.stateSuccessorMap =
      successorMap({{"state_in", "state_out"}, {"cursor_in", "cursor_out"}});
  }
  else {
    projection.selectedRole = roleContract("stage1", 1, 2,
      {boundaryPort("activation", "float32", {1, 4})},
      {boundaryPort("logits", "float32", {1, 4})});
  }
  projection.assembly = projection.selectedRole;
  const auto& role = projection.selectedRole;
  projection.executionRole.roleId = role.role;
  projection.executionRole.stageId = role.role;
  projection.executionRole.rank = role.rank;
  projection.executionRole.layerBegin = role.layerBegin;
  projection.executionRole.layerEnd = role.layerEnd;
  projection.executionRole.backend = role.backend;
  projection.executionRole.adapterId = role.adapterId;
  projection.executionRole.adapterVersion = role.adapterVersion;
  projection.dataflow.role = role.role;
  projection.dataflow.requestId = projection.requestId;
  projection.dataflow.planDigest = projection.planDigest;
  projection.dataflow.dataflowDigest = nativePlanningDigest("spec272-dataflow");
  projection.dataflow.terminalResponseOwner = stageZero;
  projection.deviceBinding.mode = "CPU";
  projection.deviceBinding.provider = projection.provider;
  projection.deviceBinding.role = role.role;
  projection.deviceBinding.offerDigest = projection.offerDigest;
  projection.deviceBinding.topologyProfileDigest = nativePlanningDigest("spec272-topology");
  projection.deviceBinding.resourceSnapshotDigest = nativePlanningDigest("spec272-resources");
  projection.deviceBinding.resourceSequence = 1;
  projection.deviceBinding.sharingPolicy = "EXCLUSIVE_ROLE";
  projection.plan = plan;
  return projection;
}

NativeModelRunnerSpec
wholeRegionRunnerSpec(const ModelFile& model, const NativeSelectionRoleV3& role)
{
  NativeModelRunnerSpec spec;
  spec.role = role.selectedRole;
  spec.kind = "onnx";
  spec.backend = role.backend;
  spec.path = model.path.string();
  spec.metadata["assembledModelDigest"] = model.digest;
  spec.metadata["providerIdentity"] = PROVIDER_IDENTITY;
  spec.metadata["providerBootId"] = PROVIDER_BOOT_ID;
  spec.metadata["residentSession"] = "true";
  spec.metadata["inputShape.x"] = "1,4";
  spec.metadata["inputShape.state_in"] = "1,4";
  spec.metadata["inputShape.cursor_in"] = "1";
  spec.metadata["inputShape.activation"] = "1,4";
  return spec;
}

std::shared_ptr<const std::vector<NativeExecutionStepSpec>>
roleSteps(const NativeExecutionPlan& plan, const std::string& role)
{
  auto steps = std::make_shared<std::vector<NativeExecutionStepSpec>>();
  for (const auto& step : plan.steps) {
    if (step.unitId == role) steps->push_back(step);
  }
  return steps;
}

const NativeExecutionStepSpec&
roleCall(const NativeExecutionPlan& plan, const std::string& role)
{
  for (const auto& step : plan.steps) {
    if (step.unitId == role && step.operation == "CALL_SUBGRAPH") return step;
  }
  throw std::runtime_error("spec272 plan has no call for " + role);
}

void
checkStreamingHandleBundle(const TensorBundle& bundle,
                           const std::vector<std::pair<std::string, std::string>>& expected)
{
  const auto views = decodeTensorBundleViews(bundle);
  BOOST_REQUIRE_EQUAL(views.size(), expected.size());
  for (const auto& pair : expected) {
    const auto found = std::find_if(views.begin(), views.end(),
      [&pair] (const auto& view) { return view.name == pair.first; });
    BOOST_REQUIRE(found != views.end());
    BOOST_CHECK(found->elementType == TensorElementType::UInt8);
    const auto payload = textPayload(*found);
    BOOST_CHECK_MESSAGE(payload.find("ndnsf-resident-state-v1:") == 0,
                        "state handle for " << pair.first << " is " << payload);
    // The handle names the successor input, never the typed value.
    BOOST_CHECK(payload.find(":" + pair.second) != std::string::npos);
  }
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec272WholeRegion)

BOOST_AUTO_TEST_CASE(CanonicalCutsKeepDisjointTypedStateAcrossDecode)
{
  auto model = explicitTypedStateModel();
  auto* graph = model.mutable_graph();
  addNode(graph, "Identity", "forward-activation", {"state_out"}, "activation");
  graph->mutable_node(2)->set_input(0, "activation");
  for (int index = graph->node_size() - 1; index > 1; --index)
    graph->mutable_node()->SwapElements(index, index - 1);
  const ModelFile file(model, "typed-entry-cuts");
  const auto serialized = model.SerializeAsString();
  const std::vector<std::uint8_t> bytes(serialized.begin(), serialized.end());

  auto plan = twoRolePlan();
  plan.roles.resize(1);
  plan.stageLayout.resize(1);
  plan.steps.resize(1);
  auto& first = plan.steps.front();
  first.onnxNodeIndices = {0, 1};
  first.localStateSlots = {"state_in"};
  auto activation = first.outputSlots.front();
  activation.producerStepId = first.stepId;
  activation.producerSlotId = activation.slotId;
  auto second = stepWithSlots("stage0/call/1", "stage0", "spec272/stage0/cursor", {0, 1},
    {activation}, {slot("y", "LOCAL_STEP", "float32", {1, 4})}, {"cursor_in"});
  second.onnxNodeIndices = {2, 3, 4};
  plan.steps.push_back(second);
  auto projection = twoRoleProjection(plan, true);
  auto& role = projection.assembly;
  role.nodeIndices = {0, 1, 2, 3, 4};
  role.expectedOutputs.front().name = "y";
  projection.selectedRole = role;
  const auto capabilities = nativePlanRequiredCapabilities(plan);
  BOOST_CHECK(std::find(capabilities.begin(), capabilities.end(),
                        NATIVE_ONNX_STATEFUL_ENTRY_CAPABILITY_V1) != capabilities.end());

  auto invalid = projection;
  invalid.plan.steps[1].localStateSlots = {"state_in"};
  BOOST_CHECK_THROW(nativeCanonicalOnnxEntryContracts(invalid), std::invalid_argument);
  invalid.plan.steps[1].localStateSlots.clear();
  BOOST_CHECK_THROW(nativeCanonicalOnnxEntryContracts(invalid), std::invalid_argument);
  invalid = projection;
  invalid.generationContract.stateSuccessorMap = "state_in=cursor_out,cursor_in=state_out";
  BOOST_CHECK_NE(nativeCanonicalOnnxEntryBinding(projection),
                 nativeCanonicalOnnxEntryBinding(invalid));
  const NativeAssemblyControl control{std::chrono::steady_clock::now() + std::chrono::seconds(15),
                                      [] {}, role.maxSourceBytes, role.maxAssembledBytes};
  BOOST_CHECK_EXCEPTION(extractNativeOnnxEntryGraphs(invalid, bytes, 0, control,
    [] (const auto&, auto) { BOOST_FAIL("misowned state produced an ONNX graph"); }),
    std::runtime_error, [] (const auto& error) {
      return std::string(error.what()) == "DI_NATIVE_ONNX_ENTRY_BOUNDARY";
    });

  auto contracts = nativeCanonicalOnnxEntryContracts(projection);
  auto table = NativeJson::array();
  extractNativeOnnxEntryGraphs(projection, bytes, 0, control,
    [&] (const auto& step, const auto& child) {
      auto& entry = contracts.at(step.stepId);
      entry.graphDigest = nativePlanningDigest(child.data(), child.size());
      entry.relativeGraphPath = "entry-" + entry.graphDigest.substr(7) + ".onnx";
      std::ofstream output(file.root() / entry.relativeGraphPath, std::ios::binary);
      output.write(reinterpret_cast<const char*>(child.data()), child.size());
      output.close();
      BOOST_REQUIRE(output.good());
      table.push_back(nativeCanonicalOnnxEntryRow(entry));
    });
  BOOST_REQUIRE_EQUAL(table.size(), 2);
  auto spec = wholeRegionRunnerSpec(file, role);
  spec.metadata["inputNames"] = "x,state_in,cursor_in";
  spec.metadata["outputNames"] = "y,state_out,cursor_out";
  spec.metadata["initialState.state_in"] = "zeros";
  spec.metadata["initialState.cursor_in"] = "value:3";
  spec.metadata[NATIVE_ONNX_ENTRY_TABLE] = nativeCanonicalJson(table);
  spec.metadata["canonicalOnnxEntryBinding"] = nativeCanonicalOnnxEntryBinding(projection);
  auto tampered = spec;
  table.at(1).erase("stateSuccessors");
  tampered.metadata[NATIVE_ONNX_ENTRY_TABLE] = nativeCanonicalJson(table);
  BOOST_CHECK_THROW(validateNativeOnnxEntryTable(projection, tampered), std::invalid_argument);

  projection.plan.steps[1].artifactEntry = "current/cursor";
  bindNativeRunnerPreparationContext(spec, projection,
                                     {PROVIDER_IDENTITY, PROVIDER_BOOT_ID, 1, file.root().string()});
  validateNativeOnnxEntryTable(projection, spec);
  auto probe = std::make_shared<CapturingStateProbe>();
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr, probe);
  auto unownedInitial = spec;
  unownedInitial.metadata["initialState.other"] = "zeros";
  BOOST_CHECK_EXCEPTION(factory.create(unownedInitial), std::invalid_argument,
    [](const auto& error) {
      return std::string(error.what()) == "canonical ONNX initial state lacks a CALL owner: other";
    });
  const auto runner = factory.create(spec);
  BOOST_REQUIRE(runner);
  BOOST_CHECK(runner->supportsOpaqueStateHandles());

  RoleExecutionContext ctx;
  ctx.sessionId = "stateful-entry-session";
  ctx.requestId = projection.requestId;
  ctx.role = role.selectedRole;
  ctx.providerBootId = PROVIDER_BOOT_ID;
  ctx.attemptEpoch = projection.attempt;
  ctx.streamingStateExecution = true;
  ctx.roleSteps = roleSteps(projection.plan, ctx.role);
  TypedStateReference reference{{0, 0, 0, 0}, 3};
  const std::vector<std::vector<float>> tokens{{1, 2, 3, 4}, {1, -1, 2, 0}, {2, 3, -1, 1}};
  for (std::size_t epoch = 0; epoch < tokens.size(); ++epoch) {
    std::vector<float> expectedState, expectedOutput;
    std::int64_t expectedCursor = 0;
    applyTypedStateReference(reference, tokens[epoch], expectedState, expectedOutput,
                             expectedCursor);
    ctx.inferenceEpoch = epoch;
    ctx.activeStep = std::make_shared<const NativeExecutionStepSpec>(ctx.roleSteps->at(0));
    ctx.stepInputsBySlot = {{"x", floatInput("x", tokens[epoch])}};
    const auto prefix = runner->run(ctx);
    checkStreamingHandleBundle(prefix.at("state_out"), {{"state_out", "state_in"}});
    const auto& state = probe->records.at(epoch);
    BOOST_REQUIRE_EQUAL(state.size(), 1);
    BOOST_CHECK_EQUAL(state.front().inputName, "state_in");
    BOOST_CHECK_EQUAL(state.front().elementType, "float32");
    BOOST_CHECK(state.front().shape == std::vector<std::int64_t>({1, 4}));
    BOOST_REQUIRE_EQUAL(state.front().values.size(), expectedState.size());
    for (std::size_t i = 0; i < expectedState.size(); ++i) {
      BOOST_CHECK_EQUAL(state.front().indices.at(i), i);
      BOOST_CHECK_EQUAL(state.front().values.at(i), expectedState[i]);
    }
    ctx.activeStep = std::make_shared<const NativeExecutionStepSpec>(ctx.roleSteps->at(1));
    ctx.stepInputsBySlot = {{"activation", prefix.at("activation")}};
    const auto suffix = runner->run(ctx);
    checkStreamingHandleBundle(suffix.at("cursor_out"), {{"cursor_out", "cursor_in"}});
    const auto& cursor = probe->records.at(epoch);
    BOOST_REQUIRE_EQUAL(cursor.size(), 1);
    BOOST_CHECK_EQUAL(cursor.front().inputName, "cursor_in");
    BOOST_CHECK_EQUAL(cursor.front().elementType, "int64");
    BOOST_CHECK(cursor.front().shape == std::vector<std::int64_t>({1}));
    BOOST_REQUIRE_EQUAL(cursor.front().values.size(), 1);
    BOOST_CHECK_EQUAL(cursor.front().values.front(), expectedCursor);
    const auto activationViews = decodeTensorBundleViews(prefix.at("activation"));
    const auto outputViews = decodeTensorBundleViews(suffix.at("y"));
    BOOST_REQUIRE_EQUAL(activationViews.size(), 1);
    BOOST_REQUIRE_EQUAL(outputViews.size(), 1);
    checkFloatValues(floatValues(activationViews.front()), expectedState,
                     "canonical state epoch " + std::to_string(epoch));
    checkFloatValues(floatValues(outputViews.front()), expectedOutput,
                     "canonical output epoch " + std::to_string(epoch));
    BOOST_REQUIRE(runner->stateHandleSnapshot(ctx.sessionId));
  }
  runner->releaseSessionState(ctx.sessionId);
  BOOST_CHECK(!runner->stateHandleSnapshot(ctx.sessionId));
}

/** Real OnnxRuntimeModelRunner, explicit typed state, PREFILL -> DECODE -> DECODE.
 *
 * The runner owns the resident float state and int64 cursor between epochs; the
 * test compares the returned activation and every observed state element against
 * its own recurrence oracle, including dtype and shape. */
BOOST_AUTO_TEST_CASE(RunsExplicitTypedStateAcrossPrefillAndDecodeEpochs)
{
  const ModelFile model(explicitTypedStateModel(), "explicit-state");
  auto probe = std::make_shared<CapturingStateProbe>();
  RegistryNativeModelRunnerFactory factory;
  registerOnnxRuntimeBackend(factory, nullptr,
    std::static_pointer_cast<OnnxKvStateObserver>(probe));
  auto runner = factory.create(typedStateRunnerSpec(model));
  BOOST_REQUIRE(runner);
  BOOST_CHECK(runner->supportsOpaqueStateHandles());

  const std::string sessionId = "spec272-typed-state";
  const std::vector<std::vector<float>> tokens = {
    {1.0f, 2.0f, 3.0f, 4.0f},
    {0.5f, -1.0f, 2.0f, 3.0f},
    {1.0f, 1.0f, 1.0f, 1.0f},
  };
  TypedStateReference reference{{0.0f, 0.0f, 0.0f, 0.0f}, 0};

  for (std::uint64_t epoch = 0; epoch < tokens.size(); ++epoch) {
    BOOST_TEST_MESSAGE("spec272 explicit typed state epoch=" << epoch
                       << " cursor=" << reference.cursor);
    RoleExecutionContext context;
    context.sessionId = sessionId;
    context.role = "role/whole-region";
    context.requestId = "/fixture/spec272";
    context.providerBootId = PROVIDER_BOOT_ID;
    context.attemptEpoch = 1;
    context.inferenceEpoch = epoch;
    context.streamingStateExecution = true;
    // Epoch 0 deliberately carries no state inputs: the runner must materialize
    // the zero initial state from the declared graph dtype and the explicit
    // inputShape metadata, not from the input name.
    context.inputsByScope.emplace("x", floatInput("x", tokens[epoch]));
    const auto output = runner->run(context);

    std::vector<float> expectedState;
    std::vector<float> expectedOutput;
    std::int64_t expectedCursor = 0;
    applyTypedStateReference(reference, tokens[epoch], expectedState, expectedOutput,
                             expectedCursor);

    // Activation output: typed float32[1,4] with the oracle value.
    BOOST_REQUIRE(output.count("onnx-output-bundle") == 1);
    const auto outputViews = decodeTensorBundleViews(output.at("onnx-output-bundle"));
    BOOST_REQUIRE_EQUAL(outputViews.size(), 1u);
    BOOST_CHECK(outputViews.front().name == "y");
    BOOST_CHECK(outputViews.front().elementType == TensorElementType::Float32);
    BOOST_CHECK(outputViews.front().shape == std::vector<std::int64_t>({1, 4}));
    const auto actualOutput = floatValues(outputViews.front());
    checkFloatValues(actualOutput, expectedOutput,
                     "epoch " + std::to_string(epoch) + " y");
    BOOST_TEST_MESSAGE("spec272 epoch=" << epoch
                       << " y=" << actualOutput[0] << "," << actualOutput[1] << ","
                       << actualOutput[2] << "," << actualOutput[3]
                       << " state=" << expectedState[0] << "," << expectedState[1] << ","
                       << expectedState[2] << "," << expectedState[3]
                       << " cursor=" << expectedCursor);

    // The resident state leaves the adapter as an opaque handle, never as the
    // typed values; the values are asserted through the complete observer below.
    BOOST_REQUIRE(output.count("__ndnsf_provider_decode_state") == 1);
    checkStreamingHandleBundle(output.at("__ndnsf_provider_decode_state"),
      {{"state_out", "state_in"}, {"cursor_out", "cursor_in"}});
    BOOST_REQUIRE(runner->stateHandleSnapshot(sessionId));

    // Complete state observation: dtype, shape and exact values for both pairs.
    BOOST_REQUIRE(probe->records.count(epoch) == 1);
    const auto& samples = probe->records.at(epoch);
    const auto* stateSample = findSample(samples, "state_in");
    const auto* cursorSample = findSample(samples, "cursor_in");
    BOOST_REQUIRE(stateSample != nullptr);
    BOOST_REQUIRE(cursorSample != nullptr);
    BOOST_CHECK(stateSample->elementType == "float32");
    BOOST_CHECK(stateSample->shape == std::vector<std::int64_t>({1, 4}));
    BOOST_CHECK_EQUAL(stateSample->values.size(), 4u);
    for (std::size_t index = 0; index < expectedState.size(); ++index) {
      BOOST_CHECK_EQUAL(stateSample->indices.at(index), index);
      BOOST_CHECK_SMALL(stateSample->values.at(index) -
                        static_cast<double>(expectedState[index]), FLOAT_TOLERANCE);
    }
    BOOST_CHECK(cursorSample->elementType == "int64");
    BOOST_CHECK(cursorSample->shape == std::vector<std::int64_t>({1}));
    BOOST_REQUIRE_EQUAL(cursorSample->values.size(), 1u);
    BOOST_CHECK_EQUAL(static_cast<std::int64_t>(cursorSample->values.front()),
                      expectedCursor);

    // Resident-state reuse: one zero-state recompute at prefill, then exactly two
    // typed predecessor hits per decode epoch (float state + int64 cursor).
    const auto metrics = runner->runtimeMetricsSnapshot();
    BOOST_REQUIRE(metrics);
    BOOST_CHECK_EQUAL(metrics->stateRecomputes, 1u);
    BOOST_CHECK_EQUAL(metrics->stateInputHits, 2 * epoch);
    BOOST_CHECK_EQUAL(metrics->stateInputMisses, 0u);
  }

  runner->releaseSessionState(sessionId);
  BOOST_CHECK(!runner->stateHandleSnapshot(sessionId));
}

/** Negative case: two same-dtype/same-shape state pairs whose successor map is
 * exchanged.  Structural binding cannot distinguish them by design, so the
 * contract requires the resulting values to be visibly wrong; a malformed map
 * that names no successor at all must be rejected outright. */
BOOST_AUTO_TEST_CASE(DetectsOrRejectsASwappedSameTypedStatePair)
{
  const ModelFile model(swappableStateModel(), "swapped-state");
  const auto shape = std::vector<std::int64_t>{1, 4};
  const std::vector<std::vector<float>> tokens = {
    {1.0f, 2.0f, 3.0f, 4.0f},
    {0.5f, 1.0f, 1.5f, 2.0f},
  };

  const auto makeSpec = [&] (const std::string& successors) {
    NativeModelRunnerSpec spec;
    spec.role = "role/swappable-state";
    spec.kind = "onnx";
    spec.backend = "onnxruntime-cpu";
    spec.path = model.path.string();
    spec.metadata = {
      {"providerIdentity", PROVIDER_IDENTITY},
      {"providerBootId", PROVIDER_BOOT_ID},
      {"inputNames", "x,a_in,b_in,cursor_in"},
      {"outputNames", "y,a_out,b_out,cursor_out"},
      {"statefulModel", "true"},
      {"stateInputNames", "a_in,b_in,cursor_in"},
      {"stateOutputNames", "a_out,b_out,cursor_out"},
      {"stateSuccessorMap", successors},
      {"inputShape.x", "1,4"},
      {"inputShape.a_in", "1,4"},
      {"inputShape.b_in", "1,4"},
      {"inputShape.cursor_in", "1"},
      {"forceOutputBundle", "true"},
    };
    return spec;
  };

  const auto runPair = [&] (NativeModelRunner& runner, std::uint64_t epoch,
                            const std::vector<float>& x) {
    RoleExecutionContext context;
    context.sessionId = "spec272-swapped-state";
    context.role = "role/swappable-state";
    context.requestId = "/fixture/spec272";
    context.providerBootId = PROVIDER_BOOT_ID;
    context.attemptEpoch = 1;
    context.inferenceEpoch = epoch;
    context.streamingStateExecution = true;
    context.inputsByScope.emplace("x", floatInput("x", x));
    return runner.run(context);
  };
  const auto observedOutput = [&] (const std::map<std::string, TensorBundle>& output) {
    const auto views = decodeTensorBundleViews(output.at("onnx-output-bundle"));
    BOOST_REQUIRE_EQUAL(views.size(), 1u);
    return floatValues(views.front());
  };

  // Correct successor map: the recurrence oracle is reproduced per epoch.
  auto correctProbe = std::make_shared<CapturingStateProbe>();
  RegistryNativeModelRunnerFactory correctFactory;
  registerOnnxRuntimeBackend(correctFactory, nullptr,
    std::static_pointer_cast<OnnxKvStateObserver>(correctProbe));
  auto correct = correctFactory.create(makeSpec(
    successorMap({{"a_in", "a_out"}, {"b_in", "b_out"}, {"cursor_in", "cursor_out"}})));
  BOOST_REQUIRE(correct);
  std::vector<float> a(shape[1], 0.0f);
  std::vector<float> b(shape[1], 0.0f);
  std::int64_t cursor = 0;
  std::vector<std::vector<float>> correctOutputs;
  for (std::uint64_t epoch = 0; epoch < tokens.size(); ++epoch) {
    const auto output = runPair(*correct, epoch, tokens[epoch]);
    std::vector<float> expectedA(a.size());
    std::vector<float> expectedB(b.size());
    for (std::size_t index = 0; index < a.size(); ++index) {
      expectedA[index] = a[index] + tokens[epoch][index];
      expectedB[index] = b[index] - tokens[epoch][index];
    }
    std::vector<float> expectedY(a.size());
    for (std::size_t index = 0; index < a.size(); ++index)
      expectedY[index] = expectedA[index] + 3.0f * expectedB[index] +
                         static_cast<float>(cursor);
    checkFloatValues(observedOutput(output), expectedY,
                     "correct epoch " + std::to_string(epoch));
    const auto& samples = correctProbe->records.at(epoch);
    for (const auto* name : {"a_in", "b_in", "cursor_in"})
      BOOST_REQUIRE(findSample(samples, name) != nullptr);
    const auto* aSample = findSample(samples, "a_in");
    const auto* bSample = findSample(samples, "b_in");
    for (std::size_t index = 0; index < expectedA.size(); ++index) {
      BOOST_CHECK_SMALL(aSample->values.at(index) - expectedA[index], FLOAT_TOLERANCE);
      BOOST_CHECK_SMALL(bSample->values.at(index) - expectedB[index], FLOAT_TOLERANCE);
    }
    a = expectedA;
    b = expectedB;
    cursor += 2;
    correctOutputs.push_back(observedOutput(output));
  }
  correct->releaseSessionState("spec272-swapped-state");

  // Swapped successor map: structurally identical pairs, so the binding succeeds;
  // the second epoch must now deviate from the independent oracle.  A test that
  // ignored this would silently accept an exchanged float state pair.
  auto swappedProbe = std::make_shared<CapturingStateProbe>();
  RegistryNativeModelRunnerFactory swappedFactory;
  registerOnnxRuntimeBackend(swappedFactory, nullptr,
    std::static_pointer_cast<OnnxKvStateObserver>(swappedProbe));
  auto swapped = swappedFactory.create(makeSpec(
    successorMap({{"a_in", "b_out"}, {"b_in", "a_out"}, {"cursor_in", "cursor_out"}})));
  BOOST_REQUIRE(swapped);
  BOOST_CHECK_NO_THROW(runPair(*swapped, 0, tokens[0]));
  std::vector<float> swappedA(tokens[0].size(), 0.0f);
  std::vector<float> swappedB(tokens[0].size(), 0.0f);
  for (std::size_t index = 0; index < tokens[0].size(); ++index) {
    swappedA[index] = tokens[0][index];
    swappedB[index] = -tokens[0][index];
  }
  const auto swappedSecond = runPair(*swapped, 1, tokens[1]);
  const auto swappedValues = observedOutput(swappedSecond);
  // Epoch 0 committed a_out and b_out, but the exchanged map now feeds b_out
  // into a_in and a_out into b_in.  The observer names each sample by the
  // successor *input* it was stored for, so "a_in" holds the new b_out and
  // "b_in" holds the new a_out.
  std::vector<float> expectedSwappedY(tokens[0].size());
  std::vector<float> expectedStoredForAIn(tokens[0].size());
  std::vector<float> expectedStoredForBIn(tokens[0].size());
  for (std::size_t index = 0; index < tokens[0].size(); ++index) {
    const auto newAOut = swappedB[index] + tokens[1][index];
    const auto newBOut = swappedA[index] - tokens[1][index];
    expectedStoredForAIn[index] = newBOut;
    expectedStoredForBIn[index] = newAOut;
    expectedSwappedY[index] = newAOut + 3.0f * newBOut + 2.0f;
  }
  BOOST_CHECK_EQUAL(swappedProbe->records.count(1), 1u);
  const auto* swappedASample = findSample(swappedProbe->records.at(1), "a_in");
  const auto* swappedBSample = findSample(swappedProbe->records.at(1), "b_in");
  BOOST_REQUIRE(swappedASample != nullptr);
  BOOST_REQUIRE(swappedBSample != nullptr);
  for (std::size_t index = 0; index < swappedA.size(); ++index) {
    BOOST_CHECK_SMALL(swappedASample->values.at(index) - expectedStoredForAIn[index],
                      FLOAT_TOLERANCE);
    BOOST_CHECK_SMALL(swappedBSample->values.at(index) - expectedStoredForBIn[index],
                      FLOAT_TOLERANCE);
  }
  checkFloatValues(swappedValues, expectedSwappedY,
                   "swapped epoch 1 y (exchanged successor map)");
  BOOST_TEST_MESSAGE("spec272 swapped-map epoch=1 y=" << swappedValues[0] << ","
                     << swappedValues[1] << "," << swappedValues[2] << ","
                     << swappedValues[3] << " correct-y=" << correctOutputs.at(1)[0]
                     << "," << correctOutputs.at(1)[1] << "," << correctOutputs.at(1)[2]
                     << "," << correctOutputs.at(1)[3]);
  // The exchange is not silent: the same epoch is observably different from the
  // correctly wired recurrence.
  BOOST_CHECK_MESSAGE(anyFloatDiffers(swappedValues, correctOutputs.at(1), 1e-4),
                      "an exchanged same-typed state pair must change the epoch-1 output");
  swapped->releaseSessionState("spec272-swapped-state");

  // A map that leaves a declared state input without any successor is rejected
  // before the first execution, never accepted as a silent identity fallback.
  RegistryNativeModelRunnerFactory rejectingFactory;
  registerOnnxRuntimeBackend(rejectingFactory);
  BOOST_CHECK_THROW(rejectingFactory.create(makeSpec(
    successorMap({{"b_in", "b_out"}, {"cursor_in", "cursor_out"}}))),
    std::invalid_argument);
  BOOST_CHECK_THROW(rejectingFactory.create(makeSpec(
    successorMap({{"a_in", "a_out"}}))), std::invalid_argument);
}

/** Two-role, multi-epoch execution through the produced whole-region binding:
 * NativeSelectionProjectionV3 -> bindNativeRunnerPreparationContext ->
 * bindNativeWholeRegionEntry -> RegistryNativeModelRunnerFactory::create.
 *
 * Stage 0 owns the float state and int64 cursor; stage 1 is stateless and only
 * consumes the stage-0 activation.  The expected logits are computed from the
 * recurrence, never from a runner output. */
BOOST_AUTO_TEST_CASE(RunsExplicitTypedStateAcrossRolesAndEpochs)
{
  const ModelFile stageZeroFile(stageZeroModel(), "stage-0");
  const ModelFile stageOneFile(stageOneModel(), "stage-1");
  const auto plan = twoRolePlan();
  BOOST_REQUIRE_NO_THROW(plan.validateSteps());

  // --- Stage 0: admitted projection, direct whole-region binding, then context.
  auto stageZeroProjection = twoRoleProjection(plan, true);
  auto stageZeroSpec = wholeRegionRunnerSpec(stageZeroFile,
                                             stageZeroProjection.assemblyContract());
  BOOST_REQUIRE(detail::bindNativeWholeRegionEntry(stageZeroProjection, stageZeroSpec));
  BOOST_REQUIRE(stageZeroSpec.entryContract);
  const auto& stageZeroEntry = *stageZeroSpec.entryContract;
  BOOST_CHECK_EQUAL(stageZeroEntry.entryId, "spec272/stage0/call");
  BOOST_CHECK_EQUAL(stageZeroEntry.unitId, "stage0");
  BOOST_CHECK_EQUAL(stageZeroEntry.relativeGraphPath, "model.onnx");
  BOOST_CHECK_EQUAL(stageZeroEntry.graphDigest, stageZeroFile.digest);
  BOOST_CHECK(stageZeroEntry.inputNames == std::vector<std::string>(
    {"x", "state_in", "cursor_in"}));
  BOOST_CHECK(stageZeroEntry.outputNames == std::vector<std::string>(
    {"activation", "state_out", "cursor_out"}));
  BOOST_CHECK((stageZeroEntry.inputSlotByGraphName ==
    std::map<std::string, std::string>({{"x", "x"}})));
  BOOST_CHECK((stageZeroEntry.outputSlotByGraphName ==
    std::map<std::string, std::string>({{"activation", "activation"}})));
  BOOST_CHECK((stageZeroEntry.stateSuccessorByInputGraphName ==
    std::map<std::string, std::string>({{"state_in", "state_out"},
                                        {"cursor_in", "cursor_out"}})));
  // The step's explicit local-state inventory is the successor count, not a name guess.
  BOOST_CHECK_EQUAL(roleCall(plan, "stage0").localStateSlots.size(),
                    stageZeroEntry.stateSuccessorByInputGraphName.size());

  RegistryNativeModelRunnerFactory factory;
  registerOnnxRuntimeBackend(factory);
  const NativeRunnerPreparationContext preparation{
    PROVIDER_IDENTITY, PROVIDER_BOOT_ID, 1234, stageZeroFile.root().string()};
  bindNativeRunnerPreparationContext(stageZeroSpec, stageZeroProjection, preparation);
  BOOST_CHECK_EQUAL(stageZeroSpec.metadata.at("evidence.providerName"), PROVIDER_IDENTITY);
  BOOST_CHECK_EQUAL(stageZeroSpec.metadata.at("evidence.providerBootId"), PROVIDER_BOOT_ID);
  BOOST_CHECK_EQUAL(stageZeroSpec.metadata.at("evidence.planDigest"),
                    stageZeroProjection.planDigest);
  BOOST_CHECK_EQUAL(stageZeroSpec.metadata.at("stateInputNames"), "state_in,cursor_in");
  BOOST_CHECK_EQUAL(stageZeroSpec.metadata.at("stateOutputNames"), "state_out,cursor_out");
  BOOST_CHECK_EQUAL(stageZeroSpec.metadata.at("stateSuccessorMap"),
                    "state_in=state_out,cursor_in=cursor_out");
  BOOST_REQUIRE(stageZeroSpec.entryContract);
  auto stageZeroRunner = factory.create(stageZeroSpec);
  BOOST_REQUIRE(stageZeroRunner);
  BOOST_CHECK(std::dynamic_pointer_cast<NativeEntryRunner>(stageZeroRunner) != nullptr);
  BOOST_CHECK(stageZeroRunner->supportsOpaqueStateHandles());

  // --- Stage 1: stateless consumer of the stage-0 activation.
  auto stageOneProjection = twoRoleProjection(plan, false);
  auto stageOneSpec = wholeRegionRunnerSpec(stageOneFile,
                                            stageOneProjection.assemblyContract());
  BOOST_REQUIRE(detail::bindNativeWholeRegionEntry(stageOneProjection, stageOneSpec));
  BOOST_REQUIRE(stageOneSpec.entryContract);
  const auto& stageOneEntry = *stageOneSpec.entryContract;
  BOOST_CHECK_EQUAL(stageOneEntry.entryId, "spec272/stage1/call");
  BOOST_CHECK_EQUAL(stageOneEntry.unitId, "stage1");
  BOOST_CHECK(stageOneEntry.inputNames == std::vector<std::string>({"activation"}));
  BOOST_CHECK(stageOneEntry.outputNames == std::vector<std::string>({"logits"}));
  BOOST_CHECK(stageOneEntry.stateSuccessorByInputGraphName.empty());
  BOOST_CHECK(roleCall(plan, "stage1").localStateSlots.empty());
  bindNativeRunnerPreparationContext(stageOneSpec, stageOneProjection, preparation);
  BOOST_CHECK(stageOneSpec.metadata.count("statefulModel") == 0);
  auto stageOneRunner = factory.create(stageOneSpec);
  BOOST_REQUIRE(stageOneRunner);
  BOOST_CHECK(std::dynamic_pointer_cast<NativeEntryRunner>(stageOneRunner) != nullptr);
  BOOST_CHECK(!stageOneRunner->supportsOpaqueStateHandles());

  // --- Two epochs: stage 0 state advances, stage 1 consumes its activation.
  const std::string sessionId = "spec272-two-role";
  const std::vector<std::vector<float>> tokens = {
    {1.0f, 2.0f, 3.0f, 4.0f},
    {0.5f, -1.0f, 2.0f, 3.0f},
  };
  std::vector<float> state(4, 0.0f);
  std::int64_t cursor = 0;
  for (std::uint64_t epoch = 0; epoch < tokens.size(); ++epoch) {
    // gtest-style independent reference: no state tensor is read back from the
    // runner to build the expectation.
    std::vector<float> expectedState(state.size());
    for (std::size_t index = 0; index < state.size(); ++index)
      expectedState[index] = state[index] + tokens[epoch][index];
    std::vector<float> expectedActivation(state.size());
    for (std::size_t index = 0; index < state.size(); ++index)
      expectedActivation[index] = expectedState[index] + static_cast<float>(cursor);
    std::vector<float> expectedLogits(state.size());
    for (std::size_t index = 0; index < state.size(); ++index)
      expectedLogits[index] = expectedActivation[index] * 2.0f + 1.0f;

    RoleExecutionContext stageZeroContext;
    stageZeroContext.sessionId = sessionId;
    stageZeroContext.role = "stage0";
    stageZeroContext.requestId = "/fixture/spec272";
    stageZeroContext.providerBootId = PROVIDER_BOOT_ID;
    stageZeroContext.attemptEpoch = 1;
    stageZeroContext.inferenceEpoch = epoch;
    stageZeroContext.streamingStateExecution = true;
    stageZeroContext.activeStep =
      std::make_shared<const NativeExecutionStepSpec>(roleCall(plan, "stage0"));
    stageZeroContext.roleSteps = roleSteps(plan, "stage0");
    stageZeroContext.stepInputsBySlot.emplace("x", floatInput("x", tokens[epoch]));
    const auto stageZeroOutput = stageZeroRunner->run(stageZeroContext);
    BOOST_REQUIRE(stageZeroOutput.count("activation") == 1);
    const auto activationViews = decodeTensorBundleViews(stageZeroOutput.at("activation"));
    BOOST_REQUIRE_EQUAL(activationViews.size(), 1u);
    BOOST_CHECK(activationViews.front().elementType == TensorElementType::Float32);
    BOOST_CHECK(activationViews.front().shape == std::vector<std::int64_t>({1, 4}));
    checkFloatValues(floatValues(activationViews.front()), expectedActivation,
                     "stage0 epoch " + std::to_string(epoch) + " activation");
    // Both declared state outputs travel as opaque handles on this path.
    BOOST_CHECK(stageZeroOutput.count("state_out") == 1);
    BOOST_CHECK(stageZeroOutput.count("cursor_out") == 1);

    RoleExecutionContext stageOneContext;
    stageOneContext.sessionId = sessionId;
    stageOneContext.role = "stage1";
    stageOneContext.requestId = "/fixture/spec272";
    stageOneContext.providerBootId = PROVIDER_BOOT_ID;
    stageOneContext.attemptEpoch = 1;
    stageOneContext.inferenceEpoch = epoch;
    stageOneContext.activeStep =
      std::make_shared<const NativeExecutionStepSpec>(roleCall(plan, "stage1"));
    stageOneContext.roleSteps = roleSteps(plan, "stage1");
    stageOneContext.stepInputsBySlot.emplace("activation",
      stageZeroOutput.at("activation"));
    const auto stageOneOutput = stageOneRunner->run(stageOneContext);
    BOOST_REQUIRE(stageOneOutput.count("logits") == 1);
    const auto logitViews = decodeTensorBundleViews(stageOneOutput.at("logits"));
    BOOST_REQUIRE_EQUAL(logitViews.size(), 1u);
    BOOST_CHECK(logitViews.front().name == "logits");
    BOOST_CHECK(logitViews.front().elementType == TensorElementType::Float32);
    BOOST_CHECK(logitViews.front().shape == std::vector<std::int64_t>({1, 4}));
    checkFloatValues(floatValues(logitViews.front()), expectedLogits,
                     "stage1 epoch " + std::to_string(epoch) + " logits");
    BOOST_TEST_MESSAGE("spec272 two-role epoch=" << epoch
                       << " activation=" << expectedActivation[0] << ","
                       << expectedActivation[1] << ","
                       << expectedActivation[2] << ","
                       << expectedActivation[3]
                       << " logits=" << expectedLogits[0] << ","
                       << expectedLogits[1] << ","
                       << expectedLogits[2] << ","
                       << expectedLogits[3]);

    state = expectedState;
    cursor += 1;
  }

  // The stateless stage never received a state slot, so its entry runner has no
  // opaque handles to offer.
  BOOST_CHECK(!stageOneRunner->stateHandleSnapshot(sessionId));
  stageZeroRunner->releaseSessionState(sessionId);
  stageOneRunner->releaseSessionState(sessionId);
  BOOST_CHECK(!stageZeroRunner->stateHandleSnapshot(sessionId));
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di
