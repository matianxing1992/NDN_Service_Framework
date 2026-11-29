#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionEvidence.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <algorithm>
#include <set>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <cstdlib>
#include <unistd.h>

namespace ndnsf::di {
namespace {

using boost::property_tree::ptree;

bool isRealRunner(RunnerKind kind)
{
  return kind == RunnerKind::OnnxRuntimeCpu ||
         kind == RunnerKind::OnnxRuntimeCuda ||
         kind == RunnerKind::Transformers ||
         kind == RunnerKind::LlamaServer;
}

void requireSchema(const std::string& actual, const std::string& expected)
{
  if (actual != expected) {
    throw std::invalid_argument("unsupported or missing schema: " + actual);
  }
}

void rejectSecretFields(const ptree& root)
{
  static const std::set<std::string> forbidden{
    "key", "privateKey", "token", "userToken", "providerToken",
    "prompt", "payload", "tensor", "kvPayload"
  };
  for (const auto& item : root) {
    if (forbidden.count(item.first) != 0) {
      throw std::invalid_argument("execution evidence contains forbidden field: " + item.first);
    }
  }
}

ptree stringArray(const std::vector<std::string>& values)
{
  ptree output;
  for (const auto& value : values) {
    ptree item;
    item.put_value(value);
    output.push_back({"", item});
  }
  return output;
}

std::vector<std::string> readStringArray(const ptree& root, const std::string& key)
{
  const auto child = root.get_child_optional(key);
  if (!child) {
    return {};
  }
  std::vector<std::string> values;
  for (const auto& item : child.get()) {
    values.push_back(item.second.get_value<std::string>());
  }
  return values;
}

std::string writeJson(const ptree& root)
{
  std::ostringstream output;
  boost::property_tree::write_json(output, root, false);
  auto value = output.str();
  if (!value.empty() && value.back() == '\n') value.pop_back();
  return value;
}

ptree readJson(const std::string& json)
{
  std::istringstream input(json);
  ptree root;
  boost::property_tree::read_json(input, root);
  return root;
}

} // namespace

std::string toString(RunnerKind kind)
{
  switch (kind) {
    case RunnerKind::SyntheticDelay: return "synthetic-delay";
    case RunnerKind::WiringOnly: return "wiring-only";
    case RunnerKind::OnnxRuntimeCpu: return "onnxruntime-cpu";
    case RunnerKind::OnnxRuntimeCuda: return "onnxruntime-cuda";
    case RunnerKind::NativeYoloPostprocess: return "native-yolo-postprocess";
    case RunnerKind::Transformers: return "transformers";
    case RunnerKind::LlamaServer: return "llama-server";
    case RunnerKind::Unknown: return "unknown";
  }
  return "unknown";
}

RunnerKind runnerKindFromString(const std::string& value)
{
  if (value == "synthetic-delay") return RunnerKind::SyntheticDelay;
  if (value == "wiring-only") return RunnerKind::WiringOnly;
  if (value == "onnxruntime-cpu") return RunnerKind::OnnxRuntimeCpu;
  if (value == "onnxruntime-cuda") return RunnerKind::OnnxRuntimeCuda;
  if (value == "native-yolo-postprocess") return RunnerKind::NativeYoloPostprocess;
  if (value == "transformers") return RunnerKind::Transformers;
  if (value == "llama-server") return RunnerKind::LlamaServer;
  if (value == "unknown") return RunnerKind::Unknown;
  throw std::invalid_argument("unknown execution runner kind: " + value);
}

namespace {
// The approved C5 contract exception: bounded integer control/state tensors may
// run on the host. These limits are the contract, not tuning knobs.
constexpr std::uint64_t MAX_HOST_INTEGER_TENSOR_ELEMENTS = 4096;
constexpr std::size_t MAX_HOST_INTEGER_TENSORS = 1024;

const char*
integerMetadataCategory(const std::string& op)
{
  if (op == "Shape" || op == "Size") return "shape";
  if (op == "Gather" || op == "GatherElements" || op == "Slice" || op == "Range" ||
      op == "Reshape" || op == "Squeeze" || op == "Unsqueeze" || op == "Concat" ||
      op == "Expand" || op == "Tile" || op == "ConstantOfShape")
    return "index";
  if (op == "Identity" || op == "Cast") return "state";
  return "control";
}
} // namespace

void ExecutionEvidence::validate() const
{
  requireSchema(schema, "ndnsf-di-execution-evidence-v1");
  if (providerName.empty() || providerBootId.empty() || runtimeVersion.empty() ||
      modelDigest.empty() || planDigest.empty() || deviceKind.empty() ||
      roles.empty() || artifactDigests.empty() || createdAtMs == 0) {
    throw std::invalid_argument("execution evidence missing required field");
  }
  if (runnerKind == RunnerKind::Unknown || realCompute != isRealRunner(runnerKind)) {
    throw std::invalid_argument("execution evidence real-compute classification mismatch");
  }
  if (runnerKind == RunnerKind::OnnxRuntimeCuda && deviceId.empty()) {
    throw std::invalid_argument("CUDA execution evidence missing device id");
  }
  if (deviceId == "multi" && deviceIds.empty()) {
    throw std::invalid_argument("multi-device evidence missing device id list");
  }
  if (gpuUuid == "multi" && gpuUuids.empty()) {
    throw std::invalid_argument("multi-device evidence missing GPU UUID list");
  }
  if (warmupCompleted && !loadCompleted) {
    throw std::invalid_argument(
      "execution evidence cannot warm before model load");
  }
  if (warmupSkippedUnrankedInput && !loadCompleted) {
    throw std::invalid_argument(
      "execution evidence cannot skip warm-up before model load");
  }
  if (warmupDeferredDependencyInput && (!loadCompleted || warmupCompleted ||
      runnerKind != RunnerKind::OnnxRuntimeCpu || deviceKind != "cpu"))
    throw std::invalid_argument("invalid deferred dependency warmup evidence");
  if (executionCompleted && (processId == 0 || requestId.empty() ||
                            attemptEpoch == 0 || exactForwardCacheHit)) {
    throw std::invalid_argument("completed execution evidence lacks a fresh request observation");
  }
  if (cpuIntegerMetadataTensors.size() > MAX_HOST_INTEGER_TENSORS)
    throw std::invalid_argument("host integer metadata tensor count exceeds limit");
  std::set<std::string> metadataNames;
  for (const auto& tensor : cpuIntegerMetadataTensors) {
    if (tensor.nodeName.empty() || tensor.op.empty() || tensor.category.empty() ||
        tensor.elements == 0 || tensor.elements > MAX_HOST_INTEGER_TENSOR_ELEMENTS ||
        !metadataNames.insert(tensor.nodeName).second)
      throw std::invalid_argument("invalid host integer metadata tensor record");
  }
  std::set<std::string> entries, paths;
  for (const auto& profile : entryProfiles) {
    if (runnerKind != RunnerKind::OnnxRuntimeCuda || profile.entryId.empty() ||
        profile.path.empty() || profile.requestId.empty() || profile.attemptEpoch == 0 ||
        !entries.insert(profile.entryId).second || !paths.insert(profile.path).second)
      throw std::invalid_argument("invalid per-entry CUDA profile evidence");
  }
}

const ExecutionEvidence::NodeProviderAssignments&
ExecutionEvidence::getNodeProviderAssignments() const noexcept
{
  static const NodeProviderAssignments empty;
  return m_nodeProviderAssignments ? *m_nodeProviderAssignments : empty;
}

void
ExecutionEvidence::setNodeProviderAssignments(const NodeProviderAssignments& assignments)
{
  if (assignments.empty()) {
    m_nodeProviderAssignments.reset();
    return;
  }
  auto replacement = std::make_shared<const NodeProviderAssignments>(assignments);
  m_nodeProviderAssignments.swap(replacement);
}

void
ExecutionEvidence::concatenateNodeProviderAssignments(
  const std::vector<std::reference_wrapper<const NodeProviderAssignments>>& groups)
{
  NodeProviderAssignments combined;
  std::size_t total = 0;
  for (const auto& group : groups) {
    const auto count = group.get().size();
    if (count > combined.max_size() - total) {
      throw std::length_error("execution evidence node inventory exceeds vector capacity");
    }
    total += count;
  }
  if (total == 0) {
    m_nodeProviderAssignments.reset();
    return;
  }
  combined.reserve(total);
  for (const auto& group : groups) {
    const auto& assignments = group.get();
    combined.insert(combined.end(), assignments.begin(), assignments.end());
  }
  auto replacement = std::make_shared<const NodeProviderAssignments>(std::move(combined));
  m_nodeProviderAssignments.swap(replacement);
}

void bindExecutionObservation(ExecutionEvidence& evidence,
                              const std::string& requestId,
                              std::uint64_t attemptEpoch, bool cacheHit)
{
  evidence.processId = static_cast<std::uint64_t>(getpid());
  const auto* visible = std::getenv("CUDA_VISIBLE_DEVICES");
  evidence.cudaVisibleDevices = visible == nullptr ? "" : visible;
  evidence.requestId = requestId;
  evidence.attemptEpoch = attemptEpoch;
  evidence.exactForwardCacheHit = cacheHit;
  // Legacy unbound calls remain usable but cannot claim qualified execution.
  evidence.executionCompleted = !cacheHit && !requestId.empty() && attemptEpoch != 0;
  evidence.validate();
}

std::string executionEvidenceToJson(const ExecutionEvidence& evidence)
{
  evidence.validate();
  ptree root;
  root.put("schema", evidence.schema);
  root.put("providerName", evidence.providerName);
  root.put("providerBootId", evidence.providerBootId);
  root.put("evidenceEpoch", evidence.evidenceEpoch);
  root.put("runnerKind", toString(evidence.runnerKind));
  root.put("realCompute", evidence.realCompute);
  root.put("device.kind", evidence.deviceKind);
  root.put("device.id", evidence.deviceId);
  if (!evidence.deviceIds.empty()) {
    root.add_child("device.ids", stringArray(evidence.deviceIds));
  }
  root.put("runtimeVersion", evidence.runtimeVersion);
  root.put("modelDigest", evidence.modelDigest);
  root.put("planDigest", evidence.planDigest);
  ptree artifacts;
  for (const auto& item : evidence.artifactDigests) artifacts.put(item.first, item.second);
  root.add_child("artifactDigests", artifacts);
  root.add_child("roles", stringArray(evidence.roles));
  ptree assignments;
  for (const auto& value : evidence.getNodeProviderAssignments()) {
    ptree item;
    item.put("role", value.role);
    item.put("nodeName", value.nodeName);
    item.put("provider", value.provider);
    item.put("modelNode", value.modelNode);
    assignments.push_back({"", item});
  }
  root.add_child("nodeProviderAssignments", assignments);
  if (!evidence.cpuIntegerMetadataTensors.empty()) {
    ptree metadata;
    for (const auto& value : evidence.cpuIntegerMetadataTensors) {
      ptree item;
      item.put("nodeName", value.nodeName);
      item.put("op", value.op);
      item.put("category", value.category);
      item.put("elements", value.elements);
      metadata.push_back({"", item});
    }
    root.add_child("cpuIntegerMetadataTensors", metadata);
  }
  root.put("cpuFallbackUsed", evidence.cpuFallbackUsed);
  root.put("loadCompleted", evidence.loadCompleted);
  root.put("warmupCompleted", evidence.warmupCompleted);
  root.put("warmupSkippedUnrankedInput", evidence.warmupSkippedUnrankedInput);
  if (evidence.warmupDeferredDependencyInput)
    root.put("warmupDeferredDependencyInput", true);
  root.put("gpuUuid", evidence.gpuUuid);
  if (!evidence.gpuUuids.empty()) {
    root.add_child("gpuUuids", stringArray(evidence.gpuUuids));
  }
  root.put("providerProfilePath", evidence.providerProfilePath);
  root.put("createdAtMs", evidence.createdAtMs);
  root.put("processId", evidence.processId);
  root.put("cudaVisibleDevices", evidence.cudaVisibleDevices);
  root.put("gpuIdentitySource", evidence.gpuIdentitySource);
  root.put("requestId", evidence.requestId);
  root.put("attemptEpoch", evidence.attemptEpoch);
  root.put("executionCompleted", evidence.executionCompleted);
  root.put("exactForwardCacheHit", evidence.exactForwardCacheHit);
  root.put("profileRequestId", evidence.profileRequestId);
  root.put("profileAttemptEpoch", evidence.profileAttemptEpoch);
  if (!evidence.entryProfiles.empty()) {
    ptree profiles;
    for (const auto& profile : evidence.entryProfiles) {
      ptree item;
      item.put("entryId", profile.entryId);
      item.put("path", profile.path);
      item.put("requestId", profile.requestId);
      item.put("attemptEpoch", profile.attemptEpoch);
      profiles.push_back({"", item});
    }
    root.add_child("entryProfiles", profiles);
  }
  return writeJson(root);
}

ExecutionEvidence executionEvidenceFromJson(const std::string& json)
{
  const auto root = readJson(json);
  rejectSecretFields(root);
  ExecutionEvidence evidence;
  evidence.schema = root.get<std::string>("schema", "");
  requireSchema(evidence.schema, "ndnsf-di-execution-evidence-v1");
  evidence.providerName = root.get<std::string>("providerName", "");
  evidence.providerBootId = root.get<std::string>("providerBootId", "");
  evidence.evidenceEpoch = root.get<std::uint64_t>("evidenceEpoch", 0);
  evidence.runnerKind = runnerKindFromString(root.get<std::string>("runnerKind", "unknown"));
  evidence.realCompute = root.get<bool>("realCompute", false);
  evidence.deviceKind = root.get<std::string>("device.kind", "");
  evidence.deviceId = root.get<std::string>("device.id", "");
  evidence.deviceIds = readStringArray(root, "device.ids");
  evidence.runtimeVersion = root.get<std::string>("runtimeVersion", "");
  evidence.modelDigest = root.get<std::string>("modelDigest", "");
  evidence.planDigest = root.get<std::string>("planDigest", "");
  if (const auto artifacts = root.get_child_optional("artifactDigests")) {
    for (const auto& item : artifacts.get()) {
      evidence.artifactDigests[item.first] = item.second.get_value<std::string>();
    }
  }
  evidence.roles = readStringArray(root, "roles");
  if (const auto assignments = root.get_child_optional("nodeProviderAssignments")) {
    ExecutionEvidence::NodeProviderAssignments values;
    for (const auto& item : assignments.get()) {
      values.push_back({
        item.second.get<std::string>("role", ""),
        item.second.get<std::string>("nodeName", ""),
        item.second.get<std::string>("provider", ""),
        item.second.get<bool>("modelNode", true),
      });
    }
    evidence.setNodeProviderAssignments(values);
  }
  if (const auto metadata = root.get_child_optional("cpuIntegerMetadataTensors")) {
    for (const auto& item : *metadata) {
      if (!item.first.empty())
        throw std::invalid_argument("cpuIntegerMetadataTensors must be an array");
      evidence.cpuIntegerMetadataTensors.push_back({
        item.second.get<std::string>("nodeName"),
        item.second.get<std::string>("op"),
        item.second.get<std::string>("category"),
        item.second.get<std::uint64_t>("elements")});
    }
  }
  evidence.cpuFallbackUsed = root.get<bool>("cpuFallbackUsed", false);
  evidence.loadCompleted = root.get<bool>("loadCompleted", false);
  evidence.warmupCompleted = root.get<bool>("warmupCompleted", false);
  evidence.warmupSkippedUnrankedInput =
    root.get<bool>("warmupSkippedUnrankedInput", false);
  evidence.warmupDeferredDependencyInput =
    root.get<bool>("warmupDeferredDependencyInput", false);
  evidence.gpuUuid = root.get<std::string>("gpuUuid", "");
  evidence.gpuUuids = readStringArray(root, "gpuUuids");
  evidence.providerProfilePath = root.get<std::string>("providerProfilePath", "");
  evidence.createdAtMs = root.get<std::uint64_t>("createdAtMs", 0);
  evidence.processId = root.get<std::uint64_t>("processId", 0);
  evidence.cudaVisibleDevices = root.get<std::string>("cudaVisibleDevices", "");
  evidence.gpuIdentitySource = root.get<std::string>("gpuIdentitySource", "");
  evidence.requestId = root.get<std::string>("requestId", "");
  evidence.attemptEpoch = root.get<std::uint64_t>("attemptEpoch", 0);
  evidence.executionCompleted = root.get<bool>("executionCompleted", false);
  evidence.exactForwardCacheHit = root.get<bool>("exactForwardCacheHit", false);
  evidence.profileRequestId = root.get<std::string>("profileRequestId", "");
  evidence.profileAttemptEpoch = root.get<std::uint64_t>("profileAttemptEpoch", 0);
  if (const auto profiles = root.get_child_optional("entryProfiles")) {
    for (const auto& item : *profiles) {
      if (!item.first.empty())
        throw std::invalid_argument("entryProfiles must be an array");
      rejectSecretFields(item.second);
      evidence.entryProfiles.push_back({
        item.second.get<std::string>("entryId"), item.second.get<std::string>("path"),
        item.second.get<std::string>("requestId"), item.second.get<std::uint64_t>("attemptEpoch")
      });
    }
  }
  evidence.validate();
  return evidence;
}

void
applyOnnxRuntimeProviderProfile(ExecutionEvidence& evidence,
                                const std::string& profilePath,
                                const std::string& role,
                                bool cpuFallbackUsed,
                                const std::string& gpuUuid)
{
  applyOnnxRuntimeProviderProfile(evidence, profilePath, role, cpuFallbackUsed, gpuUuid,
                                  {}, {}, {});
}

void
applyOnnxRuntimeProviderProfile(
  ExecutionEvidence& evidence, const std::string& profilePath, const std::string& role,
  bool cpuFallbackUsed, const std::string& gpuUuid,
  const std::map<std::string, std::string>& hostMetadataNodes,
  const std::map<std::string, std::string>& modelNodes,
  const std::map<std::string, std::string>& optionalModelNodes,
  const std::map<std::string, std::string>& modelNodeAliases)
{
  std::ifstream input(profilePath);
  if (!input) {
    throw std::runtime_error("cannot open ONNX Runtime provider profile: " + profilePath);
  }
  ptree root;
  boost::property_tree::read_json(input, root);
  std::vector<ExecutionEvidence::NodeProviderAssignment> assignments;
  const bool graphAdmission = evidence.runnerKind == RunnerKind::OnnxRuntimeCuda &&
                             !hostMetadataNodes.empty();
  std::set<std::string> covered;
  bool cudaModelObserved = false;
  for (const auto& alias : modelNodeAliases) {
    const auto source = optionalModelNodes.find(alias.first);
    const auto target = modelNodes.find(alias.second);
    if (source == optionalModelNodes.end() || target == modelNodes.end() ||
        source->second != "Cast" || target->second != "Cast")
      throw std::runtime_error("invalid ONNX Runtime model cast alias inventory");
  }
  // Bounded integral/boolean tensors are the approved host exception. Every
  // tensor of an admitted CPU metadata node must be integral, within the
  // per-tensor element limit, and the node count is bounded below.
  std::uint64_t metadataMaxElements = 0;
  auto smallIntegralTypes = [&] (const ptree& event, const std::string& key) {
    const auto types = event.get_child_optional("args." + key);
    if (!types || types->empty()) return false;
    for (const auto& tensor : *types) {
      if (tensor.second.size() != 1) return false;
      const auto& typedShape = *tensor.second.begin();
      if (typedShape.first != "int64" && typedShape.first != "int32" &&
          typedShape.first != "bool") return false;
      std::uint64_t elements = 1;
      for (const auto& dimension : typedShape.second) {
        const auto size = dimension.second.get_value<std::int64_t>();
        // A zero-sized dimension is an empty shape tensor, which carries no
        // element at all; it is the shape literal a scalar Reshape consumes.
        if (size == 0) {
          elements = 0;
          continue;
        }
        if (size < 0 || size > MAX_HOST_INTEGER_TENSOR_ELEMENTS ||
            elements > MAX_HOST_INTEGER_TENSOR_ELEMENTS /
              static_cast<std::uint64_t>(size))
          return false;
        elements *= static_cast<std::uint64_t>(size);
      }
      metadataMaxElements = std::max(metadataMaxElements, elements);
    }
    return true;
  };
  std::set<std::string> recordedIntegerMetadata;
  for (const auto& event : root) {
    const auto& value = event.second;
    if (value.get<std::string>("cat", "") != "Node") {
      continue;
    }
    const auto provider = value.get<std::string>("args.provider", "");
    if (provider.empty()) {
      const auto name = value.get<std::string>("name", "");
      if (name.size() >= 12 && name.compare(name.size() - 12, 12, "_kernel_time") == 0) {
        throw std::runtime_error("ONNX Runtime model-node event lacks provider identity");
      }
      continue;
    }
    bool modelNode = true;
    if (graphAdmission) {
      const auto name = value.get<std::string>("name", "");
      if (name.size() < 12 || name.compare(name.size() - 12, 12, "_kernel_time") != 0)
        throw std::runtime_error("ONNX Runtime provider event lacks a kernel identity");
      const auto sourceName = name.substr(0, name.size() - 12);
      const auto op = value.get<std::string>("args.op_name", "");
      const auto metadata = hostMetadataNodes.find(sourceName);
      const auto model = modelNodes.find(sourceName);
      const auto optional = optionalModelNodes.find(sourceName);
      if (metadata != hostMetadataNodes.end()) {
        if (op != metadata->second)
          throw std::runtime_error("ONNX Runtime metadata operator identity mismatch");
        modelNode = false;
        if (provider == "CPUExecutionProvider") {
          const bool shapeRead = op == "Shape" || op == "Size";
          metadataMaxElements = 0;
          if (!smallIntegralTypes(value, "output_type_shape") ||
              (!shapeRead && !smallIntegralTypes(value, "input_type_shape")))
            throw std::runtime_error("ONNX Runtime host metadata exceeds integral bounds");
          // ORT emits more than one provider event per node (for example the
          // kernel-time event and its matching provider record). The audit list
          // is per node, so a repeated node keeps its first bounded record.
          if (recordedIntegerMetadata.insert(sourceName).second) {
            if (recordedIntegerMetadata.size() > MAX_HOST_INTEGER_TENSORS)
              throw std::runtime_error("ONNX Runtime host integer metadata count exceeds limit");
            evidence.cpuIntegerMetadataTensors.push_back(
              {sourceName, op, integerMetadataCategory(op), metadataMaxElements});
          }
        }
        else if (provider != "CUDAExecutionProvider")
          throw std::runtime_error("ONNX Runtime metadata uses an unknown provider");
      }
      else if (model != modelNodes.end() || optional != optionalModelNodes.end()) {
        const auto& expected = model != modelNodes.end() ? model->second : optional->second;
        if (provider != "CUDAExecutionProvider" || op != expected)
          throw std::runtime_error("CUDA model computation fell back or changed identity: " +
                                   sourceName + " (" + op + ", " + provider + ")");
        covered.insert(sourceName);
        const auto alias = modelNodeAliases.find(sourceName);
        if (alias != modelNodeAliases.end()) covered.insert(alias->second);
        cudaModelObserved = true;
      }
      else if (provider == "CUDAExecutionProvider" &&
               (op == "MemcpyFromHost" || op == "MemcpyToHost")) {
        modelNode = false;
      }
      else throw std::runtime_error("ONNX Runtime profile contains an unknown graph node: " +
                                    sourceName + " (" + op + ", " + provider + ")");
    }
    else if (evidence.runnerKind == RunnerKind::OnnxRuntimeCuda &&
        provider != "CUDAExecutionProvider") {
      throw std::runtime_error("CUDA provider profile contains a non-CUDA model node");
    }
    assignments.push_back({role, value.get<std::string>("name", ""), provider, modelNode});
  }
  if (assignments.empty()) {
    throw std::runtime_error("ONNX Runtime provider profile contains no model-node assignments");
  }
  if (graphAdmission) {
    if (!cudaModelObserved || cpuFallbackUsed)
      throw std::runtime_error("CUDA provider profile lacks genuine CUDA model execution");
    for (const auto& required : modelNodes) {
      if (!covered.count(required.first))
        throw std::runtime_error("CUDA provider profile lacks a required model node: " +
                                 required.first);
    }
  }
  evidence.setNodeProviderAssignments(assignments);
  evidence.cpuFallbackUsed = cpuFallbackUsed;
  evidence.gpuUuid = gpuUuid;
  if (!gpuUuid.empty()) {
    evidence.gpuUuids = {gpuUuid};
  }
  evidence.providerProfilePath = profilePath;
}

ExecutionEvidence executionEvidenceFromRunnerSpec(const NativeModelRunnerSpec& spec,
                                                  RunnerKind kind,
                                                  std::string runtimeVersion,
                                                  std::string deviceKind,
                                                  std::string deviceId)
{
  auto metadata = [&spec] (const std::string& key) {
    const auto found = spec.metadata.find(key);
    return found == spec.metadata.end() ? std::string() : found->second;
  };
  ExecutionEvidence evidence;
  evidence.providerName = metadata("evidence.providerName");
  evidence.providerBootId = metadata("evidence.providerBootId");
  evidence.evidenceEpoch = static_cast<std::uint64_t>(
    std::stoull(metadata("evidence.epoch").empty() ? "0" : metadata("evidence.epoch")));
  evidence.runnerKind = kind;
  evidence.realCompute = isRealRunner(kind);
  evidence.deviceKind = std::move(deviceKind);
  evidence.deviceId = std::move(deviceId);
  if (!evidence.deviceId.empty()) {
    evidence.deviceIds = {evidence.deviceId};
  }
  evidence.runtimeVersion = std::move(runtimeVersion);
  evidence.modelDigest = metadata("evidence.modelDigest");
  evidence.planDigest = metadata("evidence.planDigest");
  auto artifactDigest = metadata("evidence.artifactDigest");
  if (artifactDigest.empty()) artifactDigest = metadata("sha256");
  if (artifactDigest.empty()) artifactDigest = metadata("digest");
  evidence.artifactDigests[spec.role] = artifactDigest;
  evidence.roles = {spec.role};
  evidence.createdAtMs = static_cast<std::uint64_t>(
    std::stoull(metadata("evidence.createdAtMs").empty() ? "0" : metadata("evidence.createdAtMs")));
  evidence.processId = static_cast<std::uint64_t>(getpid());
  const auto* visible = std::getenv("CUDA_VISIBLE_DEVICES");
  evidence.cudaVisibleDevices = visible == nullptr ? "" : visible;
  evidence.validate();
  return evidence;
}

std::string toString(TerminalReason reason)
{
  switch (reason) {
    case TerminalReason::None: return "NONE";
    case TerminalReason::ProviderLost: return "PROVIDER_LOST";
    case TerminalReason::StragglerDeadline: return "STRAGGLER_DEADLINE";
    case TerminalReason::DependencyMissing: return "DEPENDENCY_MISSING";
    case TerminalReason::DependencyHashMismatch: return "DEPENDENCY_HASH_MISMATCH";
    case TerminalReason::PlanStale: return "PLAN_STALE";
    case TerminalReason::TelemetryStale: return "TELEMETRY_STALE";
    case TerminalReason::CacheMissFullContextRequired: return "CACHE_MISS_FULL_CONTEXT_REQUIRED";
    case TerminalReason::AttemptCancelled: return "ATTEMPT_CANCELLED";
    case TerminalReason::NoCompatibleReplacement: return "NO_COMPATIBLE_REPLACEMENT";
    case TerminalReason::RequestDeadline: return "REQUEST_DEADLINE";
  }
  return "NONE";
}

TerminalReason terminalReasonFromString(const std::string& value)
{
  for (const auto reason : {TerminalReason::None, TerminalReason::ProviderLost,
                            TerminalReason::StragglerDeadline, TerminalReason::DependencyMissing,
                            TerminalReason::DependencyHashMismatch, TerminalReason::PlanStale,
                            TerminalReason::TelemetryStale, TerminalReason::CacheMissFullContextRequired,
                            TerminalReason::AttemptCancelled, TerminalReason::NoCompatibleReplacement,
                            TerminalReason::RequestDeadline}) {
    if (toString(reason) == value) return reason;
  }
  throw std::invalid_argument("unknown terminal reason: " + value);
}

void ExecutionAttemptMetadata::validate() const
{
  requireSchema(schema, "ndnsf-di-execution-attempt-v1");
  if (requestId.empty() || planId.empty() || attemptEpoch > 1) {
    throw std::invalid_argument("invalid execution attempt metadata");
  }
}

std::string executionAttemptToJson(const ExecutionAttemptMetadata& attempt)
{
  attempt.validate();
  ptree root;
  root.put("schema", attempt.schema);
  root.put("requestId", attempt.requestId);
  root.put("attemptEpoch", attempt.attemptEpoch);
  root.put("planId", attempt.planId);
  root.put("terminalReason", toString(attempt.terminalReason));
  return writeJson(root);
}

ExecutionAttemptMetadata executionAttemptFromJson(const std::string& json)
{
  const auto root = readJson(json);
  ExecutionAttemptMetadata attempt;
  attempt.schema = root.get<std::string>("schema", "");
  attempt.requestId = root.get<std::string>("requestId", "");
  attempt.attemptEpoch = root.get<std::uint64_t>("attemptEpoch", 2);
  attempt.planId = root.get<std::string>("planId", "");
  attempt.terminalReason = terminalReasonFromString(root.get<std::string>("terminalReason", "NONE"));
  attempt.validate();
  return attempt;
}

} // namespace ndnsf::di
