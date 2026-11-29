// Spec272 T01(c): run the generated DeepSeek-V4.1-Flash-1017 isomorphic toy ONNX
// artifacts on the real C++ whole-region runner and compare every execution step
// against the independent NumPy oracle.
//
// Three artifacts are exercised through the production path
// NativeSelectionProjectionV3 -> bindNativeWholeRegionEntry ->
// bindNativeRunnerPreparationContext -> RegistryNativeModelRunnerFactory ->
// NativeEntryRunner -> OnnxRuntimeModelRunner:
//
//   * full     one whole-region graph, prefill(7 tokens) + 3 single-token decodes;
//   * role0    layers [0,4), produces the mHC h/pre_mix stage handoff;
//   * role1    layers [4,8), consumes that handoff and produces logits.
//
// Every step is compared with the frozen independent reference exported by
// tests/fixtures/spec272/export_cpp_reference.py: greedy token id exactly, logits
// and epoch boundary tensors under abs(a-r) <= atol + rtol*abs(r), and every
// declared state successor with its exact dtype/shape and the frozen per-state
// valid-region rule.  The role path is additionally compared step by step with
// the whole graph, so a broken epoch handoff cannot pass silently.
//
// Each artifact runs twice: once with request-resident opaque state handles (the
// production streaming path, whose typed state values are intentionally not
// observable through the public runner API) and once with the previous step's
// typed state outputs fed back as the next epoch's state inputs, which is what
// lets this test compare all state values.  Both passes must agree, and the
// streaming pass must show exactly one state recompute and one predecessor hit
// per state input per decode epoch.
//
// Negative cases cover the runner-enforced failures and document the absent
// token-append/cursor bound instead of inventing one:
//   * a decode epoch with no Provider-owned predecessor state is rejected;
//   * a role-1 epoch without its epoch inputs is rejected before compute;
//   * a caller-supplied multi-token decode epoch is NOT rejected by the runner
//     (token-stream bounds belong to NativeEpochCoordinator, recorded unsupported);
//   * a cursor past the frozen 32-position table is rejected by the graph's Gather
//     node before any state is committed (first failure boundary is reported).

#include "tests/boost-test.hpp"
#include "tests/fixtures/test-resource-paths.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeSessionCache.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-whole-region-entry.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <cstdlib>
#include <unistd.h>

namespace ndnsf::di {
namespace {

constexpr const char* PROVIDER_IDENTITY = "/fixture/spec272-deepseek-toy-provider";
constexpr const char* PROVIDER_BOOT_ID = "spec272-deepseek-toy-boot";
constexpr const char* REQUEST_ID = "/fixture/spec272-deepseek-toy";
constexpr const char* REFERENCE_SCHEMA =
  "ndnsf.spec272.deepseek_v41_toy.cpp_reference/1";
// Frozen in tests/fixtures/spec272/generated/facts.json (compare.atol/rtol); the
// exported reference repeats them and the loader rejects any other value.
constexpr double FROZEN_ATOL = 1e-5;
constexpr double FROZEN_RTOL = 1e-5;
constexpr std::int64_t TOY_MAX_SEQ_LEN = 32;

using Ptree = boost::property_tree::ptree;
using Shape = std::vector<std::variant<std::int64_t, std::string>>;

[[noreturn]] void
fail(const std::string& message)
{
  throw std::runtime_error("spec272 deepseek toy: " + message);
}

bool
endsWith(const std::string& value, const std::string& suffix)
{
  return value.size() >= suffix.size() &&
         value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool
startsWith(const std::string& value, const std::string& prefix)
{
  return value.size() >= prefix.size() &&
         value.compare(0, prefix.size(), prefix) == 0;
}

Ptree
readJson(const std::filesystem::path& path)
{
  Ptree tree;
  try {
    boost::property_tree::read_json(path.string(), tree);
  }
  catch (const std::exception& error) {
    fail("cannot parse " + path.string() + ": " + error.what());
  }
  return tree;
}

std::vector<std::int64_t>
int64Array(const Ptree& node)
{
  std::vector<std::int64_t> values;
  for (const auto& item : node)
    values.push_back(item.second.get_value<std::int64_t>());
  return values;
}

std::vector<std::string>
stringArray(const Ptree& node)
{
  std::vector<std::string> values;
  for (const auto& item : node)
    values.push_back(item.second.get_value<std::string>());
  return values;
}

std::int64_t
elementCount(const std::vector<std::int64_t>& shape)
{
  std::int64_t count = 1;
  for (const auto dimension : shape) {
    if (dimension < 0) fail("negative element dimension in reference tensor");
    count *= dimension;
  }
  return count;
}

std::size_t
dtypeWidth(const std::string& dtype)
{
  if (dtype == "float32") return 4;
  if (dtype == "int64") return 8;
  if (dtype == "bool") return 1;
  fail("unsupported reference dtype: " + dtype);
}

std::vector<std::uint8_t>
readFile(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input)
    fail("cannot open fixture file: " + path.string() +
         " (run check_fixture.py --no-rebuild to regenerate the toy generated/ tree)");
  std::vector<char> bytes((std::istreambuf_iterator<char>(input)),
                          std::istreambuf_iterator<char>());
  return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
}

// ---------------------------------------------------------------- reference

struct PortRef
{
  std::string name;
  std::string dtype;
  std::vector<std::int64_t> shape;
};

struct StateRef
{
  std::string input;
  std::string output;
  std::string dtype;
  std::string kind;
  std::vector<std::int64_t> shape;
  // Frozen valid-region rule from facts.json compare.state_rules.
  std::string mode;      // full | exact | prefix_rows | remainder_rows
  std::string cursor;    // cursor output name for prefix/remainder rules
  std::int64_t ratio = 0;
};

/** One reference tensor, already decoded to doubles for comparison. */
struct TensorRef
{
  std::string kind;
  std::string graphOutput;
  std::string refKey;
  std::string dtype;
  std::vector<std::int64_t> shape;
  std::vector<double> values;   // float32/int64/scalar bool promoted to double
};

struct StepRef
{
  std::int64_t step = 0;
  std::vector<std::int64_t> inputIds;
  std::int64_t expectedToken = 0;

  const TensorRef&
  tensorFor(const std::string& graphOutput) const
  {
    for (const auto& tensor : tensors) {
      if (tensor.graphOutput == graphOutput) return tensor;
    }
    fail("reference has no tensor for graph output: " + graphOutput);
  }

  std::vector<TensorRef> tensors;
};

struct ArtifactRef
{
  std::string id;
  std::string file;
  std::string fileSha256;
  std::int64_t layerBegin = 0;
  std::int64_t layerEnd = 0;
  bool hasLogits = false;
  bool hasEpochBoundary = false;
  std::vector<PortRef> inputs;
  std::vector<PortRef> outputs;
  std::vector<StateRef> states;
  std::vector<std::string> nonStateInputs;
  std::vector<std::string> nonStateOutputs;
  std::vector<StepRef> steps;

  const PortRef&
  input(const std::string& name) const
  {
    for (const auto& port : inputs) {
      if (port.name == name) return port;
    }
    fail(id + " has no graph input " + name);
  }

  const PortRef&
  output(const std::string& name) const
  {
    for (const auto& port : outputs) {
      if (port.name == name) return port;
    }
    fail(id + " has no graph output " + name);
  }

  const StateRef&
  stateByInput(const std::string& name) const
  {
    for (const auto& state : states) {
      if (state.input == name) return state;
    }
    fail(id + " has no state input " + name);
  }

  const StateRef&
  stateByOutput(const std::string& name) const
  {
    for (const auto& state : states) {
      if (state.output == name) return state;
    }
    fail(id + " has no state output " + name);
  }

  std::string
  tokenInputName() const
  {
    for (const auto& name : nonStateInputs) {
      if (endsWith(name, ".input_ids")) return name;
    }
    fail(id + " has no input_ids boundary input");
  }
};

struct CaseRef
{
  std::vector<std::int64_t> prompt;
  std::vector<std::int64_t> tokens;
  std::map<std::string, std::vector<StepRef>> stepsByArtifact;
};

struct Reference
{
  std::filesystem::path fixtureRoot;
  std::filesystem::path generatedRoot;
  std::filesystem::path referenceRoot;
  double atol = 0;
  double rtol = 0;
  std::map<std::string, ArtifactRef> artifacts;
  std::map<std::string, CaseRef> cases;

  static Reference
  load(const std::filesystem::path& fixtureRoot)
  {
    Reference reference;
    reference.fixtureRoot = fixtureRoot;
    reference.generatedRoot = fixtureRoot / "generated";
    reference.referenceRoot = reference.generatedRoot / "cpp_reference";
    const auto indexPath = reference.referenceRoot / "index.json";
    if (!std::filesystem::is_regular_file(indexPath)) {
      fail("missing " + indexPath.string() +
           "; run tests/fixtures/spec272/check_fixture.py --no-rebuild first");
    }
    const auto root = readJson(indexPath);
    if (root.get<std::string>("schema", "") != REFERENCE_SCHEMA)
      fail("unexpected C++ reference schema");
    if (root.get<std::string>("byte_order", "") != "little-endian")
      fail("C++ reference is not little-endian");
    reference.atol = root.get<double>("atol");
    reference.rtol = root.get<double>("rtol");
    if (reference.atol != FROZEN_ATOL || reference.rtol != FROZEN_RTOL)
      fail("exported tolerance differs from the frozen fixture contract");

    for (const auto& item : root.get_child("artifacts")) {
      auto artifact = reference.parseArtifact(item.second);
      artifact.id = item.first;
      reference.artifacts.emplace(item.first, std::move(artifact));
    }

    for (const auto& item : root.get_child("cases"))
      reference.cases.emplace(item.first, reference.parseCase(item.second));

    for (const auto& artifact : reference.artifacts) {
      const auto modelPath = reference.generatedRoot / artifact.second.file;
      if (!std::filesystem::is_regular_file(modelPath)) {
        fail("missing generated ONNX artifact: " + modelPath.string() +
             "; run tests/fixtures/spec272/check_fixture.py --no-rebuild first");
      }
    }
    return reference;
  }

private:
  std::vector<std::int64_t>
  symbolicShape(const Ptree& node) const
  {
    auto shape = int64Array(node);
    for (auto& dimension : shape) {
      if (dimension < 0) dimension = -1;  // exported dynamic seq dimension
    }
    return shape;
  }

  std::vector<PortRef>
  parsePorts(const Ptree& node) const
  {
    std::vector<PortRef> ports;
    for (const auto& item : node) {
      PortRef port;
      port.name = item.second.get<std::string>("name");
      port.dtype = item.second.get<std::string>("dtype");
      port.shape = symbolicShape(item.second.get_child("shape"));
      ports.push_back(std::move(port));
    }
    return ports;
  }

  ArtifactRef
  parseArtifact(const Ptree& node) const
  {
    ArtifactRef artifact;
    artifact.file = node.get<std::string>("file");
    artifact.fileSha256 = node.get<std::string>("file_sha256");
    const auto layers = int64Array(node.get_child("layers"));
    if (layers.size() != 2) fail("artifact layer interval is malformed");
    artifact.layerBegin = layers[0];
    artifact.layerEnd = layers[1];
    artifact.hasLogits = node.get<bool>("has_logits");
    artifact.hasEpochBoundary = node.get<bool>("has_epoch_boundary");
    artifact.inputs = parsePorts(node.get_child("inputs"));
    artifact.outputs = parsePorts(node.get_child("outputs"));
    artifact.nonStateInputs = stringArray(node.get_child("non_state_inputs"));
    artifact.nonStateOutputs = stringArray(node.get_child("non_state_outputs"));
    for (const auto& item : node.get_child("state_slots")) {
      StateRef state;
      state.input = item.second.get<std::string>("input");
      state.output = item.second.get<std::string>("output");
      state.dtype = item.second.get<std::string>("dtype");
      state.kind = item.second.get<std::string>("kind");
      state.shape = int64Array(item.second.get_child("shape"));
      const auto& compare = item.second.get_child("compare");
      state.mode = compare.get<std::string>("mode");
      state.cursor = compare.get<std::string>("cursor", "");
      state.ratio = compare.get<std::int64_t>("ratio", 0);
      if (state.mode != "full" && state.mode != "exact" &&
          state.mode != "prefix_rows" && state.mode != "remainder_rows")
        fail("unknown state compare mode: " + state.mode);
      artifact.states.push_back(std::move(state));
    }
    return artifact;
  }

  CaseRef
  parseCase(const Ptree& node) const
  {
    CaseRef result;
    result.prompt = int64Array(node.get_child("prompt"));
    result.tokens = int64Array(node.get_child("tokens"));
    for (const auto& artifactItem : node.get_child("artifacts")) {
      auto& steps = result.stepsByArtifact[artifactItem.first];
      for (const auto& stepItem : artifactItem.second.get_child("steps"))
        steps.push_back(parseStep(stepItem.second));
    }
    return result;
  }

  StepRef
  parseStep(const Ptree& node) const
  {
    StepRef step;
    step.step = node.get<std::int64_t>("step");
    step.inputIds = int64Array(node.get_child("input_ids"));
    step.expectedToken = node.get<std::int64_t>("expected_token");
    const auto relative = node.get<std::string>("bin");
    const auto binPath = referenceRoot / relative;
    auto payload = readFile(binPath);
    const auto expectedSha = node.get<std::string>("bin_sha256");
    const auto digest = nativePlanningDigest(payload.data(), payload.size());
    if (digest != "sha256:" + expectedSha) {
      fail("reference bin digest mismatch: " + binPath.string());
    }
    if (payload.size() != node.get<std::uint64_t>("bin_bytes"))
      fail("reference bin size mismatch: " + binPath.string());

    for (const auto& item : node.get_child("tensors")) {
      TensorRef tensor;
      tensor.kind = item.second.get<std::string>("kind");
      tensor.graphOutput = item.second.get<std::string>("graph_output");
      tensor.refKey = item.second.get<std::string>("ref_key");
      tensor.dtype = item.second.get<std::string>("dtype");
      tensor.shape = int64Array(item.second.get_child("shape"));
      const auto offset = item.second.get<std::uint64_t>("offset");
      const auto bytes = item.second.get<std::uint64_t>("bytes");
      const auto elements = item.second.get<std::uint64_t>("elements");
      const auto width = dtypeWidth(tensor.dtype);
      if (elements != static_cast<std::uint64_t>(elementCount(tensor.shape)) ||
          bytes != elements * width || offset + bytes > payload.size())
        fail("reference tensor descriptor is inconsistent: " + tensor.refKey);
      tensor.values.reserve(elements);
      const auto* base = payload.data() + offset;
      if (tensor.dtype == "float32") {
        for (std::uint64_t index = 0; index < elements; ++index) {
          float value;
          std::memcpy(&value, base + index * width, sizeof(value));
          tensor.values.push_back(value);
        }
      }
      else if (tensor.dtype == "int64") {
        for (std::uint64_t index = 0; index < elements; ++index) {
          std::int64_t value;
          std::memcpy(&value, base + index * width, sizeof(value));
          tensor.values.push_back(static_cast<double>(value));
        }
      }
      else {
        for (std::uint64_t index = 0; index < elements; ++index)
          tensor.values.push_back(base[index] == 0 ? 0.0 : 1.0);
      }
      step.tensors.push_back(std::move(tensor));
    }
    return step;
  }
};

// ---------------------------------------------------------------- fixtures

/** Owns one scratch directory and removes it after the case. */
class ScratchRoot
{
public:
  ScratchRoot()
  {
    auto templ = ndnsf::test::makeTestScratchTemplate("ndnsf-spec272-deepseek-toy");
    std::vector<char> buffer(templ.begin(), templ.end());
    buffer.push_back('\0');
    const char* created = ::mkdtemp(buffer.data());
    if (created == nullptr) fail("cannot create the toy scratch directory");
    m_path = created;
  }

  ~ScratchRoot()
  {
    std::error_code error;
    std::filesystem::remove_all(m_path, error);
  }

  ScratchRoot(const ScratchRoot&) = delete;
  ScratchRoot& operator=(const ScratchRoot&) = delete;

  const std::filesystem::path& path() const { return m_path; }

private:
  std::filesystem::path m_path;
};

/** Copies one generated ONNX artifact into the whole-region `model.onnx` anchor. */
class ArtifactFixture
{
public:
  ArtifactFixture(const Reference& reference, const std::string& id,
                  const std::filesystem::path& scratch)
    : m_meta(reference.artifacts.at(id))
  {
    m_root = scratch / id;
    std::filesystem::create_directories(m_root);
    m_path = m_root / "model.onnx";
    const auto source = reference.generatedRoot / m_meta.file;
    std::error_code error;
    std::filesystem::copy_file(source, m_path,
      std::filesystem::copy_options::overwrite_existing, error);
    if (error)
      fail("cannot copy " + source.string() + ": " + error.message());
    const auto wire = readFile(m_path);
    m_digest = nativePlanningDigest(wire.data(), wire.size());
    if (m_digest != "sha256:" + m_meta.fileSha256) {
      fail("generated ONNX digest differs from the exported reference for " + id);
    }
  }

  const ArtifactRef& meta() const { return m_meta; }
  const std::filesystem::path& path() const { return m_path; }
  const std::string& digest() const { return m_digest; }

private:
  const ArtifactRef& m_meta;
  std::filesystem::path m_root;
  std::filesystem::path m_path;
  std::string m_digest;
};

// ---------------------------------------------------------------- planning

Shape
slotShape(const std::vector<std::int64_t>& dimensions)
{
  Shape shape;
  shape.reserve(dimensions.size());
  for (const auto dimension : dimensions) {
    if (dimension < 0) shape.emplace_back(std::string("seq"));
    else shape.emplace_back(dimension);
  }
  return shape;
}

NativeStepSlotSpec
stepSlot(const std::string& slotId, const std::string& dtype, Shape shape,
         const std::string& source)
{
  NativeStepSlotSpec slot;
  slot.slotId = slotId;
  slot.dtype = dtype;
  slot.shape = std::move(shape);
  slot.source = source;
  slot.layoutDigest = nativePlanningDigest("spec272-deepseek-toy/layout:" + slotId);
  return slot;
}

NativeExecutionPlan
artifactPlan(const ArtifactRef& meta)
{
  NativeExecutionPlan plan;
  plan.serviceName = REQUEST_ID;
  plan.modelName = "spec272-deepseek-toy-" + meta.id;
  plan.modelFamily = "generic-onnx";
  plan.roles = {meta.id};
  plan.tensorDegree = 1;
  plan.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  plan.stageLayout = {
    {"stage-" + meta.id,
     nativePlanningDigest("spec272-deepseek-toy/stage:" + meta.id), {meta.id}},
  };

  NativeExecutionStepSpec step;
  step.stepId = meta.id + "/call/0";
  step.unitId = meta.id;
  step.operation = "CALL_SUBGRAPH";
  step.artifactEntry = "spec272/deepseek-toy/" + meta.id + "/call";
  step.sourceLayers = {static_cast<std::uint64_t>(meta.layerBegin),
                       static_cast<std::uint64_t>(meta.layerEnd)};
  // State ports are carried by localStateSlots/stateSuccessorMap, never by a
  // typed value slot; the entry binding checks that inventory against the map.
  for (const auto& name : meta.nonStateInputs) {
    const auto& port = meta.input(name);
    step.inputSlots.push_back(
      stepSlot(port.name, port.dtype, slotShape(port.shape), "EPOCH_INPUT"));
  }
  for (const auto& name : meta.nonStateOutputs) {
    const auto& port = meta.output(name);
    step.outputSlots.push_back(
      stepSlot(port.name, port.dtype, slotShape(port.shape), "LOCAL_STEP"));
  }
  for (const auto& state : meta.states)
    step.localStateSlots.push_back(state.input);
  plan.steps = {std::move(step)};
  return plan;
}

NativeAssemblyTensorContractV3
boundaryPort(const PortRef& port)
{
  NativeAssemblyTensorContractV3 value;
  value.name = port.name;
  value.dtype = port.dtype;
  value.shape = slotShape(port.shape);
  return value;
}

NativeSelectionRoleV3
artifactRole(const ArtifactRef& meta, const std::string& graphDigest)
{
  NativeSelectionRoleV3 role;
  role.role = meta.id;
  role.selectedRole = meta.id;
  role.rank = 0;
  role.layerBegin = static_cast<std::uint64_t>(meta.layerBegin);
  role.layerEnd = static_cast<std::uint64_t>(meta.layerEnd);
  role.backend = "onnxruntime-cpu";
  role.backendAbi = "onnxruntime-1-cpu";
  role.roleKind = "COMPONENT_SET";
  role.adapterId = "spec272-deepseek-toy";
  role.adapterVersion = "1";
  role.graphDigest = graphDigest;
  role.artifactDigest = nativePlanningDigest("spec272-deepseek-toy/artifact:" + meta.id);
  role.recipeDigest = nativePlanningDigest("spec272-deepseek-toy/recipe:" + meta.id);
  role.modelManifestDigest =
    nativePlanningDigest("spec272-deepseek-toy/manifest:" + meta.id);
  role.artifactProfileDigest =
    nativePlanningDigest("spec272-deepseek-toy/profile:" + meta.id);
  role.canonicalInitializerDigest =
    nativePlanningDigest("spec272-deepseek-toy/initializer:" + meta.id);
  role.adapterDescriptorDigest =
    nativePlanningDigest("spec272-deepseek-toy/adapter:" + meta.id);
  role.assemblerDescriptorDigest =
    nativePlanningDigest("spec272-deepseek-toy/assembler:" + meta.id);
  role.precision = "fp32";
  role.quantization = "none";
  role.layout = "native";
  role.padding = "none";
  role.maxSourceBytes = 64U << 20;
  role.maxAssembledBytes = 64U << 20;
  role.maxNodes = 16;
  role.tensorParallelDegree = 0;
  role.tensorParallelRank = 0;
  for (const auto& port : meta.inputs)
    role.expectedInputs.push_back(boundaryPort(port));
  for (const auto& port : meta.outputs)
    role.expectedOutputs.push_back(boundaryPort(port));
  return role;
}

std::string
successorMap(const ArtifactRef& meta)
{
  std::string encoded;
  for (const auto& state : meta.states) {
    if (!encoded.empty()) encoded += ',';
    encoded += state.input + '=' + state.output;
  }
  return encoded;
}

NativeSelectionProjectionV3
artifactProjection(const ArtifactRef& meta, const std::string& graphDigest,
                   const NativeExecutionPlan& plan)
{
  NativeSelectionProjectionV3 projection;
  projection.provider = PROVIDER_IDENTITY;
  projection.requestId = REQUEST_ID;
  projection.attempt = 1;
  projection.planCoreDigest = nativePlanningDigest("spec272-deepseek-toy/plan-core:" +
                                                   meta.id);
  projection.planDigest = nativePlanningDigest("spec272-deepseek-toy/plan:" + meta.id);
  projection.ackClosedDigest = nativePlanningDigest("spec272-deepseek-toy/ack");
  projection.offerDigest = nativePlanningDigest("spec272-deepseek-toy/offer");
  projection.securityPolicySnapshotDigest =
    nativePlanningDigest("spec272-deepseek-toy/security");
  projection.deadlineMs = 120000;
  projection.selectedRole = artifactRole(meta, graphDigest);
  projection.assembly = projection.selectedRole;
  const auto& role = projection.selectedRole;
  projection.executionRole.roleId = role.role;
  projection.executionRole.stageId = "stage-" + meta.id;
  projection.executionRole.rank = 0;
  projection.executionRole.layerBegin = role.layerBegin;
  projection.executionRole.layerEnd = role.layerEnd;
  projection.executionRole.backend = role.backend;
  projection.executionRole.adapterId = role.adapterId;
  projection.executionRole.adapterVersion = role.adapterVersion;
  projection.dataflow.role = role.role;
  projection.dataflow.requestId = projection.requestId;
  projection.dataflow.attempt = projection.attempt;
  projection.dataflow.planDigest = projection.planDigest;
  projection.dataflow.dataflowDigest =
    nativePlanningDigest("spec272-deepseek-toy/dataflow:" + meta.id);
  projection.dataflow.terminalResponseOwner = meta.hasLogits;
  projection.deviceBinding.mode = "CPU";
  projection.deviceBinding.provider = projection.provider;
  projection.deviceBinding.role = role.role;
  projection.deviceBinding.offerDigest = projection.offerDigest;
  projection.deviceBinding.topologyProfileDigest =
    nativePlanningDigest("spec272-deepseek-toy/topology");
  projection.deviceBinding.resourceSnapshotDigest =
    nativePlanningDigest("spec272-deepseek-toy/resources");
  projection.deviceBinding.resourceSequence = 1;
  projection.deviceBinding.sharingPolicy = "EXCLUSIVE_ROLE";

  // The generation contract is the projection-owned authority for the state
  // inventory.  It is what the real Provider path uses to bind successors.
  auto& generation = projection.generationContract;
  generation.enabled = true;
  generation.mode = "automatic";
  generation.maxGeneratedTokens = meta.steps.empty() ? 0 : meta.steps.size() - 1;
  generation.tokenInputName = meta.tokenInputName();
  for (const auto& state : meta.states) {
    generation.stateInputNames.push_back(state.input);
    generation.stateOutputNames.push_back(state.output);
  }
  generation.stateSuccessorMap = successorMap(meta);
  projection.plan = plan;
  return projection;
}

NativeModelRunnerSpec
artifactRunnerSpec(const ArtifactFixture& fixture,
                   const NativeSelectionRoleV3& role)
{
  NativeModelRunnerSpec spec;
  spec.role = role.selectedRole;
  spec.kind = "onnx";
  spec.backend = role.backend;
  spec.path = fixture.path().string();
  spec.metadata["assembledModelDigest"] = fixture.digest();
  spec.metadata["providerIdentity"] = PROVIDER_IDENTITY;
  spec.metadata["providerBootId"] = PROVIDER_BOOT_ID;
  spec.metadata["residentSession"] = "true";
  // Immutable resident-session identity inputs.  They are the values the
  // Provider path records for the same artifact; the session cache uses them to
  // prove a reuse hit can never cross an artifact, IO or state contract.
  spec.metadata["graphDigest"] = fixture.digest();
  spec.metadata["canonicalInitializerDigest"] =
    nativePlanningDigest("spec272-deepseek-toy/initializer:" + fixture.meta().id);
  spec.metadata["recipeDigest"] =
    nativePlanningDigest("spec272-deepseek-toy/recipe:" + fixture.meta().id);
  spec.metadata["backendAbi"] = "onnxruntime-1-cpu";
  return spec;
}

struct PreparedArtifact
{
  const ArtifactRef* meta = nullptr;
  NativeExecutionPlan plan;
  NativeModelRunnerSpec spec;
  std::shared_ptr<NativeModelRunner> runner;
};

PreparedArtifact
prepareArtifact(RegistryNativeModelRunnerFactory& factory,
                const ArtifactFixture& fixture,
                const std::filesystem::path& scratch)
{
  PreparedArtifact prepared;
  prepared.meta = &fixture.meta();
  prepared.plan = artifactPlan(fixture.meta());
  prepared.plan.validateSteps();
  auto projection = artifactProjection(fixture.meta(), fixture.digest(), prepared.plan);
  prepared.spec = artifactRunnerSpec(fixture, projection.assemblyContract());
  if (!detail::bindNativeWholeRegionEntry(projection, prepared.spec)) {
    fail("artifact " + fixture.meta().id + " did not bind as a whole-region entry");
  }
  const NativeRunnerPreparationContext preparation{
    PROVIDER_IDENTITY, PROVIDER_BOOT_ID, 1234, scratch.string()};
  bindNativeRunnerPreparationContext(prepared.spec, projection, preparation);
  prepared.runner = factory.create(prepared.spec);
  if (!prepared.runner) fail("runner factory returned no runner");
  return prepared;
}

/** Process-wide factory over a bounded resident-session cache.
 *
 * The toy graph is a 7,056-node whole-region graph; ORT 1.26 session admission
 * dominates this test's wall time.  The cache is the production reuse mechanism
 * (keyed by the same artifact/IO/state identity the Provider uses), so the three
 * artifacts are admitted once per process and every later test case reuses the
 * immutable session while still owning fresh request-scoped state.  It is
 * intentionally process-lifetime: destroying ORT sessions from a static
 * destructor risks teardown order, and the bound keeps the leak at three
 * sessions.
 */
RegistryNativeModelRunnerFactory&
sharedRunnerFactory()
{
  static auto* cache = new OnnxRuntimeSessionCache(
    OnnxRuntimeSessionCache::Config{std::chrono::milliseconds(600000), 8});
  static auto* factory = [] (OnnxRuntimeSessionCache* shared) {
    auto* created = new RegistryNativeModelRunnerFactory();
    registerOnnxRuntimeBackend(*created, std::shared_ptr<OnnxRuntimeSessionCache>(
      shared, [] (OnnxRuntimeSessionCache*) {}));
    return created;
  }(cache);
  return *factory;
}

/** Fixture directory anchor: README.md is the tracked file inside it, so the
 * shared explicit-root/containment resolver can locate the directory without
 * hard-coding the checkout path.  The generated tree it points at is script
 * output and is checked explicitly by Reference::load(). */
std::filesystem::path
toyFixtureRoot()
{
  return ndnsf::test::testFixturePath("spec272/README.md").parent_path();
}

/** Process-lifetime one-shot admission of the three whole-region artifacts.
 *
 * ORT 1.26 session admission of the 7,056-node whole graph dominates this test's
 * wall time and is CPU-bound, so the three independent artifacts are admitted on
 * three threads through the same bounded resident-session cache the production
 * Provider uses.  The prepared runners live for the process so the test cases
 * can exercise several independent token streams without paying admission again.
 * The cache key is the production identity (artifact digest + IO/state contract),
 * so no case can observe a foreign session; each pass still owns fresh
 * request-scoped state under its own session id.
 */
struct ToyAdmission
{
  std::once_flag once;
  std::mutex mutex;
  std::string error;
  std::unique_ptr<Reference> reference;
  std::unique_ptr<ScratchRoot> scratch;
  std::map<std::string, std::unique_ptr<PreparedArtifact>> artifacts;
};

ToyAdmission&
toyAdmission()
{
  static ToyAdmission admission;
  return admission;
}

void
prewarmArtifacts()
{
  auto& admission = toyAdmission();
  admission.reference = std::make_unique<Reference>(Reference::load(toyFixtureRoot()));
  admission.scratch = std::make_unique<ScratchRoot>();
  const std::vector<std::string> ids{"full", "role0", "role1"};
  std::vector<std::string> errors(ids.size());
  std::vector<std::unique_ptr<PreparedArtifact>> prepared(ids.size());
  std::vector<std::thread> threads;
  threads.reserve(ids.size());
  for (std::size_t index = 0; index < ids.size(); ++index) {
    threads.emplace_back([&admission, &errors, &prepared, &ids, index] {
      try {
        ArtifactFixture fixture(*admission.reference, ids[index],
                                admission.scratch->path());
        auto artifact = std::make_unique<PreparedArtifact>(
          prepareArtifact(sharedRunnerFactory(), fixture, admission.scratch->path()));
        prepared[index] = std::move(artifact);
      }
      catch (const std::exception& error) {
        errors[index] = ids[index] + ": " + error.what();
      }
    });
  }
  for (auto& thread : threads) thread.join();
  std::string failure;
  for (const auto& error : errors) {
    if (error.empty()) continue;
    if (!failure.empty()) failure += "; ";
    failure += error;
  }
  if (!failure.empty()) fail("concurrent session prewarm failed: " + failure);
  for (std::size_t index = 0; index < ids.size(); ++index) {
    if (!prepared[index]) fail("prewarm produced no runner for " + ids[index]);
    admission.artifacts.emplace(ids[index], std::move(prepared[index]));
  }
}

void
ensureToySessionsPrewarmed()
{
  const auto prewarmStarted = std::chrono::steady_clock::now();
  auto& admission = toyAdmission();
  std::call_once(admission.once, [&admission] {
    try {
      prewarmArtifacts();
    }
    catch (const std::exception& error) {
      std::lock_guard<std::mutex> lock(admission.mutex);
      admission.error = error.what();
    }
  });
  std::string error;
  {
    std::lock_guard<std::mutex> lock(admission.mutex);
    error = admission.error;
  }
  if (!error.empty()) fail(error);
  BOOST_TEST_MESSAGE("spec272 prewarm wall="
    << std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                     prewarmStarted).count() << "s");
}

const Reference&
toyReference()
{
  return *toyAdmission().reference;
}

const PreparedArtifact&
admittedArtifact(const std::string& id)
{
  const auto found = toyAdmission().artifacts.find(id);
  if (found == toyAdmission().artifacts.end()) fail("no admitted artifact " + id);
  return *found->second;
}

// ---------------------------------------------------------------- execution

TensorBundle
int64Input(const std::string& name, const std::vector<std::int64_t>& shape,
           const std::vector<std::int64_t>& values)
{
  if (elementCount(shape) != static_cast<std::int64_t>(values.size()))
    fail("int64 input shape does not match its values: " + name);
  NamedTensor tensor;
  tensor.name = name;
  tensor.elementType = TensorElementType::Int64;
  tensor.shape = shape;
  tensor.payload.resize(values.size() * sizeof(std::int64_t));
  std::memcpy(tensor.payload.data(), values.data(), tensor.payload.size());
  return makeEncodedTensorBundle(name, {std::move(tensor)});
}

TensorBundle
rebrand(const NamedTensor& tensor, const std::string& name)
{
  NamedTensor copy = tensor;
  copy.name = name;
  return makeEncodedTensorBundle(name, {std::move(copy)});
}

NamedTensor
decodeSingle(const TensorBundle& bundle, const std::string& what)
{
  const auto views = decodeTensorBundleViews(bundle);
  if (views.size() != 1)
    fail(what + " is not a single-tensor bundle");
  NamedTensor tensor;
  tensor.name = views.front().name;
  tensor.elementType = views.front().elementType;
  tensor.shape = views.front().shape;
  tensor.payload.assign(views.front().payload.begin(), views.front().payload.end());
  return tensor;
}

NamedTensor
namedOutput(const std::map<std::string, TensorBundle>& outputs,
            const std::string& scope)
{
  const auto found = outputs.find(scope);
  if (found == outputs.end()) fail("runner did not return output scope " + scope);
  return decodeSingle(found->second, scope);
}

std::vector<double>
floatValues(const NamedTensor& tensor)
{
  if (tensor.elementType != TensorElementType::Float32 ||
      tensor.shape.empty())
    fail("expected a dense float32 tensor: " + tensor.name);
  const auto count = static_cast<std::size_t>(elementCount(tensor.shape));
  if (tensor.payload.size() != count * sizeof(float))
    fail("float32 payload size mismatch: " + tensor.name);
  std::vector<double> values(count);
  for (std::size_t index = 0; index < count; ++index) {
    float value;
    std::memcpy(&value, tensor.payload.data() + index * sizeof(float), sizeof(value));
    values[index] = value;
  }
  return values;
}

std::vector<double>
int64Values(const NamedTensor& tensor)
{
  if (tensor.elementType != TensorElementType::Int64 ||
      tensor.payload.size() != static_cast<std::size_t>(elementCount(tensor.shape)) *
                               sizeof(std::int64_t))
    fail("expected a dense int64 tensor: " + tensor.name);
  const auto count = static_cast<std::size_t>(elementCount(tensor.shape));
  std::vector<double> values(count);
  for (std::size_t index = 0; index < count; ++index) {
    std::int64_t value;
    std::memcpy(&value, tensor.payload.data() + index * sizeof(value), sizeof(value));
    values[index] = static_cast<double>(value);
  }
  return values;
}

bool
sameInfinite(double left, double right)
{
  return std::isinf(left) && std::isinf(right) &&
         std::signbit(left) == std::signbit(right);
}

struct NumericStats
{
  std::uint64_t elements = 0;
  std::uint64_t comparisons = 0;
  std::uint64_t failures = 0;
  double maxAbs = 0;
  double maxExcess = 0;
  std::string firstFailure;

  void
  merge(const NumericStats& other)
  {
    elements += other.elements;
    comparisons += other.comparisons;
    failures += other.failures;
    maxAbs = std::max(maxAbs, other.maxAbs);
    maxExcess = std::max(maxExcess, other.maxExcess);
    if (firstFailure.empty()) firstFailure = other.firstFailure;
  }
};

class Comparator
{
public:
  Comparator(const Reference& reference, NumericStats& stats)
    : m_atol(reference.atol)
    , m_rtol(reference.rtol)
    , m_stats(stats)
  {
  }

  /** Compare `count` contiguous elements under the frozen tolerance formula.
   *
   * The formula is applied exactly as frozen; only mathematically equal
   * infinities (the toy initializes score_state with -inf, whose stale rows stay
   * -inf) are treated as equal instead of producing a NaN comparison.
   */
  NumericStats
  floats(const std::string& what, const std::vector<double>& actual,
         const std::vector<double>& expected, std::size_t count)
  {
    NumericStats stats;
    if (actual.size() < count || expected.size() < count)
      fail(what + ": tensor is shorter than the compared region");
    stats.elements = count;
    stats.comparisons = 1;
    for (std::size_t index = 0; index < count; ++index) {
      const auto a = actual[index];
      const auto r = expected[index];
      if (!std::isfinite(a) || !std::isfinite(r)) {
        if (sameInfinite(a, r)) continue;
        ++stats.failures;
        if (stats.firstFailure.empty()) {
          stats.firstFailure = what + "[" + std::to_string(index) + "] actual=" +
                               std::to_string(a) + " reference=" + std::to_string(r);
        }
        continue;
      }
      const auto difference = std::abs(a - r);
      const auto allowed = m_atol + m_rtol * std::abs(r);
      stats.maxAbs = std::max(stats.maxAbs, difference);
      stats.maxExcess = std::max(stats.maxExcess, difference - allowed);
      if (difference > allowed) {
        ++stats.failures;
        if (stats.firstFailure.empty()) {
          stats.firstFailure = what + "[" + std::to_string(index) + "] actual=" +
                               std::to_string(a) + " reference=" + std::to_string(r) +
                               " excess=" + std::to_string(difference - allowed);
        }
      }
    }
    m_stats.merge(stats);
    return stats;
  }

  /** Compare a discrete tensor element by element; equality is required. */
  NumericStats
  discretes(const std::string& what, const std::vector<double>& actual,
            const std::vector<double>& expected)
  {
    NumericStats stats;
    if (actual.size() != expected.size())
      fail(what + ": discrete tensor size differs from its reference");
    stats.elements = actual.size();
    stats.comparisons = 1;
    for (std::size_t index = 0; index < actual.size(); ++index) {
      if (actual[index] != expected[index]) {
        ++stats.failures;
        if (stats.firstFailure.empty()) {
          stats.firstFailure = what + "[" + std::to_string(index) + "] actual=" +
                               std::to_string(actual[index]) + " reference=" +
                               std::to_string(expected[index]);
        }
      }
    }
    m_stats.merge(stats);
    return stats;
  }

private:
  double m_atol;
  double m_rtol;
  NumericStats& m_stats;
};

/** Decode the exact shape/dtype of a runner tensor before its values are read. */
void
checkDtypeShape(const NamedTensor& actual, const std::string& dtype,
                const std::vector<std::int64_t>& shape, const std::string& what)
{
  const auto expectedType = dtype == "float32" ? TensorElementType::Float32 :
    (dtype == "int64" ? TensorElementType::Int64 : TensorElementType::Bool);
  BOOST_CHECK_MESSAGE(actual.elementType == expectedType,
                      what << " dtype is not " << dtype);
  BOOST_CHECK_MESSAGE(actual.shape == shape,
                      what << " shape is not the frozen artifact shape");
}

std::int64_t
argmaxLastToken(const NamedTensor& logits)
{
  if (logits.shape.size() != 3 || logits.shape[0] != 1)
    fail("logits tensor is not [1,seq,vocab]: " + logits.name);
  const auto seq = logits.shape[1];
  const auto vocab = logits.shape[2];
  const auto values = floatValues(logits);
  if (static_cast<std::int64_t>(values.size()) != seq * vocab)
    fail("logits element count does not match its shape");
  const auto start = static_cast<std::size_t>((seq - 1) * vocab);
  std::size_t best = 0;
  for (std::size_t index = 1; index < static_cast<std::size_t>(vocab); ++index) {
    // ArgMax(select_last_index=0): the lowest position wins every tie.
    if (values[start + index] > values[start + best]) best = index;
  }
  return static_cast<std::int64_t>(best);
}

struct StepOutputs
{
  std::map<std::string, NamedTensor> tensors;
};

using PassOutputs = std::map<std::int64_t, StepOutputs>;

std::string
logitsOutputName(const ArtifactRef& meta)
{
  for (const auto& name : meta.nonStateOutputs) {
    if (endsWith(name, ".logits")) return name;
  }
  return {};
}

std::vector<std::string>
epochBoundaryNames(const ArtifactRef& meta)
{
  std::vector<std::string> names;
  for (const auto& name : meta.nonStateOutputs) {
    if (name.find(".epoch_output.") != std::string::npos) names.push_back(name);
  }
  return names;
}

std::vector<std::string>
epochInputNames(const ArtifactRef& meta)
{
  std::vector<std::string> names;
  const auto token = meta.tokenInputName();
  for (const auto& name : meta.nonStateInputs) {
    if (name != token) names.push_back(name);
  }
  return names;
}

std::set<std::string>
observedOutputNames(const ArtifactRef& meta)
{
  std::set<std::string> names;
  for (const auto& state : meta.states) names.insert(state.output);
  const auto logits = logitsOutputName(meta);
  if (!logits.empty()) names.insert(logits);
  for (const auto& name : epochBoundaryNames(meta)) names.insert(name);
  return names;
}

/** Translate `role0.x` to `full.x` for cross-artifact step comparison. */
std::string
retarget(const std::string& name, const std::string& prefix)
{
  const auto dot = name.find('.');
  if (dot == std::string::npos) fail("artifact tensor name has no prefix: " + name);
  return prefix + name.substr(dot);
}

std::map<std::string, TensorBundle>
epochInputs(const PreparedArtifact& artifact, const StepRef& step,
            const StepOutputs* previous, const StepOutputs* handoff)
{
  std::map<std::string, TensorBundle> slots;
  const auto& meta = *artifact.meta;
  const auto tokenName = meta.tokenInputName();
  slots.emplace(tokenName,
    int64Input(tokenName, {1, static_cast<std::int64_t>(step.inputIds.size())},
               step.inputIds));

  const auto extraInputs = epochInputNames(meta);
  if (!extraInputs.empty()) {
    if (handoff == nullptr)
      fail(meta.id + " needs an epoch handoff but none was supplied");
    for (const auto& name : extraInputs) {
      // Stage 0 publishes `<role0>.epoch_output.h`; stage 1 consumes it under
      // `<role1>.epoch_input.h`.  The entry contract owns that rename; the test
      // performs the same explicit translation for its out-of-plan handoff.
      std::string wanted;
      const auto marker = name.rfind(".epoch_input.");
      if (marker != std::string::npos) {
        wanted = ".epoch_output." +
                 name.substr(marker + std::string(".epoch_input.").size());
      }
      bool matched = false;
      for (const auto& item : handoff->tensors) {
        if ((!wanted.empty() && endsWith(item.first, wanted)) || item.first == name) {
          slots.emplace(name, rebrand(item.second, name));
          matched = true;
          break;
        }
      }
      if (!matched) fail("epoch handoff has no tensor for input " + name);
    }
  }

  if (previous != nullptr) {
    for (const auto& state : meta.states) {
      const auto found = previous->tensors.find(state.output);
      if (found == previous->tensors.end())
        fail("previous epoch has no state output " + state.output);
      slots.emplace(state.input, rebrand(found->second, state.input));
    }
  }
  return slots;
}

PassOutputs
runPass(const PreparedArtifact& artifact, const std::string& sessionId, bool streaming,
        const CaseRef& implementation, const PassOutputs* handoffPass = nullptr)
{
  const auto& meta = *artifact.meta;
  const auto& steps = implementation.stepsByArtifact.at(meta.id);
  const auto observed = observedOutputNames(meta);
  const auto logitsName = logitsOutputName(meta);
  const auto baseline = artifact.runner->runtimeMetricsSnapshot();
  if (!baseline) fail("runner has no baseline runtime metrics");
  PassOutputs pass;

  for (std::size_t index = 0; index < steps.size(); ++index) {
    const auto& step = steps[index];
    const auto epoch = static_cast<std::uint64_t>(step.step);
    const StepOutputs* previous = index == 0 ? nullptr : &pass.at(step.step - 1);
    const StepOutputs* handoff = nullptr;
    if (handoffPass != nullptr) {
      const auto found = handoffPass->find(step.step);
      if (found == handoffPass->end())
        fail("epoch handoff has no step " + std::to_string(step.step));
      handoff = &found->second;
    }
    RoleExecutionContext context;
    context.sessionId = sessionId;
    context.role = meta.id;
    context.requestId = REQUEST_ID;
    context.providerBootId = PROVIDER_BOOT_ID;
    context.attemptEpoch = 1;
    context.inferenceEpoch = epoch;
    context.streamingStateExecution = streaming;
    context.activeStep =
      std::make_shared<const NativeExecutionStepSpec>(artifact.plan.steps.front());
    context.roleSteps =
      std::make_shared<const std::vector<NativeExecutionStepSpec>>(artifact.plan.steps);
    context.stepInputsBySlot =
      epochInputs(artifact, step, streaming ? nullptr : previous, handoff);

    std::map<std::string, TensorBundle> outputs;
    try {
      outputs = artifact.runner->run(context);
    }
    catch (const std::exception& error) {
      fail("runner failed at " + meta.id + " step " + std::to_string(step.step) +
           ": " + error.what());
    }

    StepOutputs produced;
    for (const auto& name : observed)
      produced.tensors.emplace(name, namedOutput(outputs, name));
    pass.emplace(step.step, std::move(produced));

    // Token agreement is a separate claim from numerical agreement.
    if (!logitsName.empty()) {
      const auto& logits = pass.at(step.step).tensors.at(logitsName);
      const auto actualToken = argmaxLastToken(logits);
      BOOST_CHECK_MESSAGE(actualToken == step.expectedToken,
                          meta.id << " step " << step.step << " greedy token "
                          << actualToken << " != reference " << step.expectedToken);
      BOOST_CHECK_EQUAL(actualToken,
        implementation.tokens.at(static_cast<std::size_t>(step.step)));
      BOOST_TEST_MESSAGE("spec272 token " << meta.id << " step " << step.step
                         << " = " << actualToken << " (reference "
                         << step.expectedToken << ")");
    }

    // State delivery differs between the two passes; assert the mechanism, not
    // just the values, so a silent loss of resident state cannot pass.
    const auto metrics = artifact.runner->runtimeMetricsSnapshot();
    if (!metrics) fail("runner has no runtime metrics");
    BOOST_CHECK_EQUAL(metrics->stateRecomputes, baseline->stateRecomputes + 1);
    BOOST_CHECK_EQUAL(metrics->stateInputMisses, baseline->stateInputMisses);
    if (streaming) {
      BOOST_CHECK_EQUAL(metrics->stateInputHits,
                        baseline->stateInputHits +
                        static_cast<std::uint64_t>(meta.states.size()) * epoch);
      const auto handle = artifact.runner->stateHandleSnapshot(sessionId);
      BOOST_CHECK(handle.has_value());
      for (const auto& state : meta.states) {
        const auto& tensor = pass.at(step.step).tensors.at(state.output);
        BOOST_CHECK(tensor.elementType == TensorElementType::UInt8);
        const auto text = std::string(
          reinterpret_cast<const char*>(tensor.payload.data()), tensor.payload.size());
        BOOST_CHECK_MESSAGE(startsWith(text, "ndnsf-resident-state-v1:"),
                            "state handle for " << state.output << " is " << text);
        BOOST_CHECK_MESSAGE(endsWith(text, ":" + state.input),
                            "state handle names the wrong successor: " << text);
      }
    }
    else {
      BOOST_CHECK_EQUAL(metrics->stateInputHits, baseline->stateInputHits);
      BOOST_CHECK(!artifact.runner->stateHandleSnapshot(sessionId));
      // The typed pass exposes the state outputs as ordinary typed tensors, not
      // opaque handles; the streaming pass asserted UInt8 handles above.
      for (const auto& state : meta.states) {
        BOOST_CHECK(pass.at(step.step).tensors.at(state.output).elementType ==
                    (state.dtype == "int64" ? TensorElementType::Int64
                                            : TensorElementType::Float32));
      }
    }
  }
  artifact.runner->releaseSessionState(sessionId);
  return pass;
}

/** Compare one typed step against the exported independent reference. */
NumericStats
compareTypedStep(const PreparedArtifact& artifact, const StepRef& step,
                 const StepOutputs& outputs, Comparator& comparator)
{
  const auto& meta = *artifact.meta;
  const auto label = meta.id + " step " + std::to_string(step.step);
  NumericStats stats;

  const auto logitsName = logitsOutputName(meta);
  if (!logitsName.empty()) {
    const auto& referenceTensor = step.tensorFor(logitsName);
    const auto& actual = outputs.tensors.at(logitsName);
    checkDtypeShape(actual, referenceTensor.dtype, referenceTensor.shape,
                    label + " logits");
    stats.merge(comparator.floats(label + " logits", floatValues(actual),
                                  referenceTensor.values,
                                  referenceTensor.values.size()));
  }

  for (const auto& name : epochBoundaryNames(meta)) {
    const auto& referenceTensor = step.tensorFor(name);
    const auto& actual = outputs.tensors.at(name);
    checkDtypeShape(actual, referenceTensor.dtype, referenceTensor.shape,
                    label + " boundary " + name);
    stats.merge(comparator.floats(label + " boundary " + name, floatValues(actual),
                                  referenceTensor.values,
                                  referenceTensor.values.size()));
  }

  for (const auto& state : meta.states) {
    const auto& referenceTensor = step.tensorFor(state.output);
    const auto& actual = outputs.tensors.at(state.output);
    checkDtypeShape(actual, state.dtype, state.shape, label + " state " + state.output);
    if (state.mode == "exact") {
      stats.merge(comparator.discretes(label + " state " + state.output,
                                       int64Values(actual), referenceTensor.values));
      continue;
    }
    std::size_t compared = referenceTensor.values.size();
    if (state.mode == "prefix_rows" || state.mode == "remainder_rows") {
      const auto cursor = static_cast<std::int64_t>(
        int64Values(outputs.tensors.at(state.cursor)).front());
      const std::int64_t rows = state.mode == "prefix_rows"
        ? std::min<std::int64_t>(cursor, state.shape[1])
        : cursor % state.ratio;
      const auto rowWidth = static_cast<std::int64_t>(elementCount(state.shape)) /
                            (state.shape[0] * state.shape[1]);
      compared = static_cast<std::size_t>(rows * rowWidth);
      BOOST_CHECK_LE(compared, referenceTensor.values.size());
    }
    stats.merge(comparator.floats(label + " state " + state.output,
                                  floatValues(actual), referenceTensor.values, compared));
  }
  BOOST_TEST_MESSAGE("spec272 compare " << label << ": elements=" << stats.elements
                     << " max|a-r|=" << stats.maxAbs
                     << " max_excess=" << stats.maxExcess
                     << " failures=" << stats.failures);
  return stats;
}

/** Compare two runner tensors (same graph, different role split) directly. */
NumericStats
compareRunnerTensors(const std::string& what, const NamedTensor& left,
                     const NamedTensor& right, Comparator& comparator)
{
  BOOST_CHECK_MESSAGE(left.elementType == right.elementType &&
                      left.shape == right.shape,
                      what << " tensor metadata differs between artifacts");
  if (left.elementType == TensorElementType::Int64) {
    return comparator.discretes(what, int64Values(left), int64Values(right));
  }
  return comparator.floats(what, floatValues(left), floatValues(right),
                           floatValues(right).size());
}

void
reportStats(const std::string& what, const NumericStats& stats)
{
  BOOST_TEST_MESSAGE("spec272 toy " << what << ": elements=" << stats.elements
                     << " comparisons=" << stats.comparisons
                     << " failures=" << stats.failures
                     << " max|a-r|=" << stats.maxAbs
                     << " max_excess=" << stats.maxExcess);
}

std::string
joinNames(const std::vector<std::string>& names)
{
  std::string result;
  for (const auto& name : names) {
    if (!result.empty()) result += ',';
    result += name;
  }
  return result;
}

void
checkEntryContract(const PreparedArtifact& artifact)
{
  const auto& meta = *artifact.meta;
  BOOST_REQUIRE(artifact.spec.entryContract);
  const auto& entry = *artifact.spec.entryContract;
  BOOST_CHECK_EQUAL(entry.entryId, "spec272/deepseek-toy/" + meta.id + "/call");
  BOOST_CHECK_EQUAL(entry.unitId, meta.id);
  BOOST_CHECK_EQUAL(entry.relativeGraphPath, "model.onnx");
  BOOST_CHECK_EQUAL(entry.graphDigest, artifact.spec.metadata.at("assembledModelDigest"));
  BOOST_CHECK_EQUAL(entry.inputNames.size(), meta.inputs.size());
  BOOST_CHECK_EQUAL(entry.outputNames.size(), meta.outputs.size());
  BOOST_CHECK_EQUAL(entry.stateSuccessorByInputGraphName.size(), meta.states.size());
  BOOST_CHECK_EQUAL(artifact.plan.steps.front().localStateSlots.size(),
                    meta.states.size());
  for (const auto& state : meta.states) {
    const auto found = entry.stateSuccessorByInputGraphName.find(state.input);
    BOOST_REQUIRE(found != entry.stateSuccessorByInputGraphName.end());
    BOOST_CHECK_EQUAL(found->second, state.output);
  }
  BOOST_CHECK_EQUAL(artifact.spec.metadata.at("stateInputNames"),
                    joinNames([&meta] {
                      std::vector<std::string> names;
                      for (const auto& state : meta.states) names.push_back(state.input);
                      return names;
                    }()));
}

const CaseRef&
mainCase(const Reference& reference)
{
  const auto found = reference.cases.find("main");
  if (found == reference.cases.end()) fail("reference has no main case");
  return found->second;
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec272DeepSeekToy)

/** Whole-graph artifact: prefill(7 tokens) + 3 single-token decode epochs.
 *
 * Both supported state-transport modes are exercised: the request-resident
 * opaque-handle path and the typed recurrence path whose visible state outputs
 * are what makes the full state comparison possible.  The two passes must agree
 * on every value they both expose.
 */
BOOST_AUTO_TEST_CASE(MatchesIndependentReferenceOnTheWholeGraph)
{
  ensureToySessionsPrewarmed();
  const auto& reference = toyReference();
  const auto& implementation = mainCase(reference);
  const auto& meta = reference.artifacts.at("full");
  const auto& steps = implementation.stepsByArtifact.at("full");
  BOOST_REQUIRE_EQUAL(steps.size(), 4u);
  BOOST_REQUIRE_EQUAL(steps.front().inputIds.size(), 7u);
  for (std::size_t index = 1; index < steps.size(); ++index)
    BOOST_REQUIRE_EQUAL(steps[index].inputIds.size(), 1u);
  BOOST_REQUIRE_EQUAL(meta.states.size(), 25u);

  const auto& full = admittedArtifact("full");
  checkEntryContract(full);
  BOOST_CHECK(std::dynamic_pointer_cast<NativeEntryRunner>(full.runner) != nullptr);
  BOOST_CHECK(full.runner->supportsOpaqueStateHandles());

  NumericStats typedStats;
  Comparator typedComparator(reference, typedStats);
  const auto typedPass =
    runPass(full, "spec272-full-typed", false, implementation);
  for (const auto& step : steps) {
    typedStats.merge(
      compareTypedStep(full, step, typedPass.at(step.step), typedComparator));
  }

  NumericStats streamingStats;
  Comparator streamingComparator(reference, streamingStats);
  const auto streamingPass =
    runPass(full, "spec272-full-streaming", true, implementation);
  // The resident path intentionally exposes opaque handles, not typed state, so
  // its comparison anchor is the equally production-exposed logits and stage
  // boundary; typed and streaming must agree on both.
  const auto logitsName = logitsOutputName(meta);
  const auto boundaryNames = epochBoundaryNames(meta);
  BOOST_REQUIRE_EQUAL(boundaryNames.size(), 2u);
  for (const auto& step : steps) {
    const auto label = "full step " + std::to_string(step.step);
    streamingStats.merge(compareRunnerTensors(
      label + " streaming-vs-typed logits",
      streamingPass.at(step.step).tensors.at(logitsName),
      typedPass.at(step.step).tensors.at(logitsName), streamingComparator));
    for (const auto& name : boundaryNames) {
      streamingStats.merge(compareRunnerTensors(
        label + " streaming-vs-typed " + name,
        streamingPass.at(step.step).tensors.at(name),
        typedPass.at(step.step).tensors.at(name), streamingComparator));
    }
  }

  reportStats("full typed", typedStats);
  reportStats("full streaming", streamingStats);
  BOOST_CHECK_EQUAL(typedStats.failures, 0U);
  BOOST_CHECK_EQUAL(streamingStats.failures, 0U);
  // 25 state successors per step plus logits and the two boundary tensors.
  BOOST_CHECK_GT(typedStats.elements, 9000U);
}

/** Two roles with the frozen mHC epoch handoff, compared with the whole graph.
 *
 * role0 owns layers [0,4) and publishes h/pre_mix; role1 consumes them and owns
 * [4,8).  Each role's numeric output and every owned state tensor must equal the
 * whole graph's value at the same step, which is what proves the epoch wiring.
 */
BOOST_AUTO_TEST_CASE(MatchesTheWholeGraphAcrossTheTwoRoleEpochHandoff)
{
  ensureToySessionsPrewarmed();
  const auto& reference = toyReference();
  const auto& implementation = mainCase(reference);
  const auto& role0Meta = reference.artifacts.at("role0");
  const auto& role1Meta = reference.artifacts.at("role1");
  const auto& steps = implementation.stepsByArtifact.at("role0");
  const auto& role1Steps = implementation.stepsByArtifact.at("role1");
  const auto& fullSteps = implementation.stepsByArtifact.at("full");
  BOOST_REQUIRE_EQUAL(steps.size(), 4u);
  BOOST_REQUIRE_EQUAL(role1Steps.size(), 4u);
  BOOST_REQUIRE_EQUAL(fullSteps.size(), 4u);
  BOOST_REQUIRE_EQUAL(role0Meta.states.size(), 14u);
  BOOST_REQUIRE_EQUAL(role1Meta.states.size(), 12u);
  BOOST_REQUIRE_EQUAL(epochInputNames(role1Meta).size(), 2u);

  const auto& role0 = admittedArtifact("role0");
  const auto& role1 = admittedArtifact("role1");
  const auto& full = admittedArtifact("full");
  checkEntryContract(role0);
  checkEntryContract(role1);
  BOOST_CHECK(role0.runner->supportsOpaqueStateHandles());
  BOOST_CHECK(role1.runner->supportsOpaqueStateHandles());

  NumericStats typedStats;
  Comparator typedComparator(reference, typedStats);
  const auto role0Pass =
    runPass(role0, "spec272-role0-typed", false, implementation);
  const auto role1Pass =
    runPass(role1, "spec272-role1-typed", false, implementation, &role0Pass);
  const auto fullPass =
    runPass(full, "spec272-full-typed-roles", false, implementation);
  for (std::size_t index = 0; index < steps.size(); ++index) {
    typedStats.merge(compareTypedStep(role0, steps.at(index),
                                      role0Pass.at(steps.at(index).step),
                                      typedComparator));
    typedStats.merge(compareTypedStep(role1, role1Steps.at(index),
                                      role1Pass.at(role1Steps.at(index).step),
                                      typedComparator));
    typedStats.merge(compareTypedStep(full, fullSteps.at(index),
                                      fullPass.at(fullSteps.at(index).step),
                                      typedComparator));
  }

  // Cross-artifact agreement: the split path must equal the whole graph on every
  // handoff tensor, logit and owned state slot, step by step.
  NumericStats agreementStats;
  Comparator agreementComparator(reference, agreementStats);
  for (const auto& step : steps) {
    const auto label = "step " + std::to_string(step.step);
    const auto& role0Step = role0Pass.at(step.step);
    const auto& role1Step = role1Pass.at(step.step);
    const auto& fullStep = fullPass.at(step.step);
    for (const auto& name : epochBoundaryNames(role0Meta)) {
      agreementStats.merge(compareRunnerTensors(
        "role0 " + label + " handoff " + name, role0Step.tensors.at(name),
        fullStep.tensors.at(retarget(name, "full")), agreementComparator));
    }
    for (const auto& state : role0Meta.states) {
      agreementStats.merge(compareRunnerTensors(
        "role0 " + label + " state " + state.output, role0Step.tensors.at(state.output),
        fullStep.tensors.at(retarget(state.output, "full")), agreementComparator));
    }
    const auto role1Logits = logitsOutputName(role1Meta);
    agreementStats.merge(compareRunnerTensors(
      "role1 " + label + " logits", role1Step.tensors.at(role1Logits),
      fullStep.tensors.at(retarget(role1Logits, "full")), agreementComparator));
    for (const auto& state : role1Meta.states) {
      agreementStats.merge(compareRunnerTensors(
        "role1 " + label + " state " + state.output, role1Step.tensors.at(state.output),
        fullStep.tensors.at(retarget(state.output, "full")), agreementComparator));
    }
  }

  // The resident streaming path proves the handle mechanism on the real graphs
  // and must agree with the typed path on the exposed values.
  NumericStats streamingStats;
  Comparator streamingComparator(reference, streamingStats);
  const auto role0Stream =
    runPass(role0, "spec272-role0-streaming", true, implementation);
  const auto role1Stream =
    runPass(role1, "spec272-role1-streaming", true, implementation, &role0Stream);
  for (const auto& step : steps) {
    const auto label = "step " + std::to_string(step.step);
    for (const auto& name : epochBoundaryNames(role0Meta)) {
      streamingStats.merge(compareRunnerTensors(
        "role0 " + label + " streaming-vs-typed " + name,
        role0Stream.at(step.step).tensors.at(name),
        role0Pass.at(step.step).tensors.at(name), streamingComparator));
    }
    const auto logitsName = logitsOutputName(role1Meta);
    streamingStats.merge(compareRunnerTensors(
      "role1 " + label + " streaming-vs-typed logits",
      role1Stream.at(step.step).tensors.at(logitsName),
      role1Pass.at(step.step).tensors.at(logitsName), streamingComparator));
  }

  reportStats("two-role typed", typedStats);
  reportStats("two-role vs-full agreement", agreementStats);
  reportStats("two-role streaming", streamingStats);
  BOOST_CHECK_EQUAL(typedStats.failures, 0U);
  BOOST_CHECK_EQUAL(agreementStats.failures, 0U);
  BOOST_CHECK_EQUAL(streamingStats.failures, 0U);
  BOOST_CHECK_GT(agreementStats.elements, 4U * 2000U);
}

/** A decode epoch that loses the Provider-owned predecessor state must fail. */
BOOST_AUTO_TEST_CASE(RejectsADecodeEpochWithoutPredecessorState)
{
  ensureToySessionsPrewarmed();
  const auto& reference = toyReference();
  const auto& implementation = mainCase(reference);
  const auto& artifact = admittedArtifact("full");

  const auto& meta = *artifact.meta;
  const auto& step = implementation.stepsByArtifact.at("full").at(1);
  const auto baseline = artifact.runner->runtimeMetricsSnapshot();
  BOOST_REQUIRE(baseline);
  RoleExecutionContext context;
  context.sessionId = "spec272-missing-predecessor";
  context.role = meta.id;
  context.requestId = REQUEST_ID;
  context.providerBootId = PROVIDER_BOOT_ID;
  context.attemptEpoch = 1;
  context.inferenceEpoch = 1;
  context.streamingStateExecution = true;
  context.activeStep =
    std::make_shared<const NativeExecutionStepSpec>(artifact.plan.steps.front());
  context.roleSteps =
    std::make_shared<const std::vector<NativeExecutionStepSpec>>(artifact.plan.steps);
  const auto tokenName = meta.tokenInputName();
  context.stepInputsBySlot.emplace(tokenName,
    int64Input(tokenName, {1, 1}, step.inputIds));

  std::string message;
  BOOST_CHECK_EXCEPTION(artifact.runner->run(context), std::runtime_error,
    [&message] (const std::runtime_error& error) {
      message = error.what();
      return message.find("predecessor state") != std::string::npos;
    });
  BOOST_TEST_MESSAGE("spec272 missing-predecessor rejection: " << message);
  // The rejection happens before any ORT execution or state commit, and the
  // first state input lookup is the one that fails.
  BOOST_CHECK(!artifact.runner->stateHandleSnapshot(context.sessionId));
  const auto metrics = artifact.runner->runtimeMetricsSnapshot();
  BOOST_REQUIRE(metrics);
  BOOST_CHECK_EQUAL(metrics->stateInputMisses, baseline->stateInputMisses + 1);
}

/** Role 1 cannot start an epoch without the stage-0 h/pre_mix handoff. */
BOOST_AUTO_TEST_CASE(RejectsARoleOneEpochWithoutItsEpochInputs)
{
  ensureToySessionsPrewarmed();
  const auto& reference = toyReference();
  const auto& implementation = mainCase(reference);
  const auto& artifact = admittedArtifact("role1");
  const auto& meta = *artifact.meta;
  const auto& step = implementation.stepsByArtifact.at("role1").front();

  const auto makeContext = [&] (const std::string& sessionId, bool withEpochInputs) {
    RoleExecutionContext context;
    context.sessionId = sessionId;
    context.role = meta.id;
    context.requestId = REQUEST_ID;
    context.providerBootId = PROVIDER_BOOT_ID;
    context.attemptEpoch = 1;
    context.inferenceEpoch = 0;
    context.streamingStateExecution = true;
    context.activeStep =
      std::make_shared<const NativeExecutionStepSpec>(artifact.plan.steps.front());
    context.roleSteps =
      std::make_shared<const std::vector<NativeExecutionStepSpec>>(artifact.plan.steps);
    const auto tokenName = meta.tokenInputName();
    const auto seq = static_cast<std::int64_t>(step.inputIds.size());
    context.stepInputsBySlot.emplace(tokenName,
      int64Input(tokenName, {1, seq}, step.inputIds));
    if (withEpochInputs) {
      // Zero-valued handoff: enough to prove the failed call committed nothing,
      // not a numerical claim (the real handoff case covers that).
      NamedTensor h;
      h.name = epochInputNames(meta)[0];
      h.elementType = TensorElementType::Float32;
      h.shape = {1, seq, 4, 64};
      h.payload.assign(static_cast<std::size_t>(seq) * 4 * 64 * sizeof(float), 0);
      context.stepInputsBySlot.emplace(h.name,
        makeEncodedTensorBundle(h.name, {h}));
      NamedTensor preMix;
      preMix.name = epochInputNames(meta)[1];
      preMix.elementType = TensorElementType::Float32;
      preMix.shape = {1, seq, 4};
      preMix.payload.assign(static_cast<std::size_t>(seq) * 4 * sizeof(float), 0);
      context.stepInputsBySlot.emplace(preMix.name,
        makeEncodedTensorBundle(preMix.name, {preMix}));
    }
    return context;
  };

  std::string missingInputMessage;
  BOOST_CHECK_EXCEPTION(artifact.runner->run(
    makeContext("spec272-role1-missing-epoch", false)), std::out_of_range,
    [&missingInputMessage] (const std::out_of_range& error) {
      missingInputMessage = error.what();
      return missingInputMessage.find("epoch_input") != std::string::npos;
    });
  BOOST_TEST_MESSAGE("spec272 role1 missing epoch-input rejection: "
                     << missingInputMessage);
  BOOST_CHECK(!artifact.runner->stateHandleSnapshot("spec272-role1-missing-epoch"));
  artifact.runner->releaseSessionState("spec272-role1-missing-epoch");

  // Nothing was committed by the rejected call: a complete epoch still starts.
  BOOST_CHECK_NO_THROW(artifact.runner->run(
    makeContext("spec272-role1-recovered", true)));
  BOOST_CHECK(artifact.runner->stateHandleSnapshot("spec272-role1-recovered"));
  artifact.runner->releaseSessionState("spec272-role1-recovered");
}

/** Runner-level capability boundary for token append and cursor extent.
 *
 * The runner owns graph I/O and state lineage, not token-stream or context
 * bounds.  A caller-supplied multi-token decode epoch is therefore accepted and
 * recorded as unsupported rather than faked as a rejection.  A cursor past the
 * frozen 32-position table is rejected by the graph's Gather node before any
 * state is committed; that boundary is the graph's, not the runner's.
 */
BOOST_AUTO_TEST_CASE(DocumentsAbsentRunnerTokenAppendAndCursorBounds)
{
  ensureToySessionsPrewarmed();
  const auto& reference = toyReference();
  const auto& implementation = mainCase(reference);
  const auto& artifact = admittedArtifact("full");
  const auto& meta = *artifact.meta;

  const auto makeContext = [&] (const std::string& sessionId, std::uint64_t epoch,
                                const std::vector<std::int64_t>& tokens) {
    RoleExecutionContext context;
    context.sessionId = sessionId;
    context.role = meta.id;
    context.requestId = REQUEST_ID;
    context.providerBootId = PROVIDER_BOOT_ID;
    context.attemptEpoch = 1;
    context.inferenceEpoch = epoch;
    context.streamingStateExecution = true;
    context.activeStep =
      std::make_shared<const NativeExecutionStepSpec>(artifact.plan.steps.front());
    context.roleSteps =
      std::make_shared<const std::vector<NativeExecutionStepSpec>>(artifact.plan.steps);
    const auto tokenName = meta.tokenInputName();
    context.stepInputsBySlot.emplace(tokenName,
      int64Input(tokenName, {1, static_cast<std::int64_t>(tokens.size())}, tokens));
    return context;
  };

  // Prefill, then a two-token decode epoch.  The runner has no token-append
  // contract, so this is accepted: recorded as unsupported scope, not a pass.
  const auto& prefillStep = implementation.stepsByArtifact.at("full").front();
  BOOST_CHECK_NO_THROW(
    artifact.runner->run(makeContext("spec272-append-probe", 0, prefillStep.inputIds)));
  const auto appended = artifact.runner->run(
    makeContext("spec272-append-probe", 1, {prefillStep.expectedToken, 20}));
  const auto appendedLogits = namedOutput(appended, logitsOutputName(meta));
  BOOST_CHECK(appendedLogits.shape == std::vector<std::int64_t>({1, 2, 64}));
  BOOST_TEST_MESSAGE("spec272 UNSUPPORTED: the whole-region runner accepts a "
                     "caller-supplied multi-token decode epoch (seq=2); token-append "
                     "bounds belong to NativeEpochCoordinator, not this runner");
  artifact.runner->releaseSessionState("spec272-append-probe");

  // Cursor past the frozen 32-position table: the graph's Gather rejects it and
  // no state is committed.
  auto overflow = makeContext("spec272-cursor-overflow", 0, {0, 0});
  for (const auto& state : meta.states) {
    if (state.kind != "window_cursor") continue;
    const std::vector<std::int64_t> value{TOY_MAX_SEQ_LEN - 1};
    overflow.stepInputsBySlot.emplace(state.input,
      int64Input(state.input, {1}, value));
  }
  std::string firstFailure;
  try {
    (void)artifact.runner->run(overflow);
    firstFailure = "no rejection";
  }
  catch (const std::exception& error) {
    firstFailure = error.what();
  }
  BOOST_TEST_MESSAGE("spec272 cursor-overflow first failure boundary: " << firstFailure);
  BOOST_CHECK_MESSAGE(firstFailure.find("Gather") != std::string::npos &&
                      firstFailure.find("out of data bounds") != std::string::npos,
                      "cursor overflow must be rejected by the frozen Gather bound: "
                      << firstFailure);
  BOOST_CHECK(!artifact.runner->stateHandleSnapshot("spec272-cursor-overflow"));
  BOOST_TEST_MESSAGE("spec272 UNSUPPORTED: the runner has no cursor/context bound; "
                     "the frozen toy graph rejects position 32 in its Gather table");
}

BOOST_AUTO_TEST_SUITE_END()


} // namespace ndnsf::di
