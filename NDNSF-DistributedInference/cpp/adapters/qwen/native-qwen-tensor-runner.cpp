#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-runner.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/onnx-rank-region.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

#include <unistd.h>

namespace ndnsf::di::qwen {

namespace {

std::vector<NativeSubgraphEntryContract>
runtimeEntries(const std::vector<QwenTpEntryContract>& entries)
{
  std::vector<NativeSubgraphEntryContract> result;
  for (const auto& source : entries) {
    source.validate();
    NativeSubgraphEntryContract entry;
    entry.entryId = source.entryId;
    entry.unitId = source.unitId;
    entry.inputNames = source.inputNames;
    entry.outputNames = source.outputNames;
    entry.relativeGraphPath = source.relativeGraphPath;
    entry.graphDigest = source.graphDigest;
    entry.inputSlotByGraphName = source.inputSlotByGraphName;
    entry.inputTensorByGraphName = source.inputTensorByGraphName;
    entry.outputSlotByGraphName = source.outputSlotByGraphName;
    entry.passthroughSlotByInputGraphName = source.passthroughSlotByInputGraphName;
    std::set<std::string> stateOutputs(source.stateOutputGraphNames.begin(),
                                       source.stateOutputGraphNames.end());
    for (const auto& name : source.outputNames) {
      if (name.rfind("present.", 0) == 0) stateOutputs.insert(name);
    }
    for (const auto& name : stateOutputs) {
      if (std::find(entry.outputNames.begin(), entry.outputNames.end(), name) ==
          entry.outputNames.end())
        entry.outputNames.push_back(name);
    }
    for (const auto& name : source.inputNames) {
      const std::string prefix = "past_key_values.";
      if (name.rfind(prefix, 0) != 0) continue;
      const auto successor = "present." + name.substr(prefix.size());
      if (stateOutputs.erase(successor) == 0)
        throw std::invalid_argument("Qwen state input has no declared successor");
      entry.stateSuccessorByInputGraphName.emplace(name, successor);
    }
    if (!stateOutputs.empty())
      throw std::invalid_argument("Qwen state output has no declared input");
    result.push_back(std::move(entry));
  }
  return result;
}

} // namespace

NativeQwenTensorRunner::NativeQwenTensorRunner(
  std::vector<QwenTpEntryContract> entries, ChildFactory childFactory,
  std::function<NativeModelRunnerSpec(const QwenTpEntryContract&)> specFactory)
  : NativeEntryRunner(runtimeEntries(entries), std::move(childFactory),
      [&entries, &specFactory] (const NativeSubgraphEntryContract& entry) {
        if (!specFactory)
          throw std::invalid_argument("Qwen runner requires a spec factory");
        const auto source = std::find_if(entries.begin(), entries.end(),
          [&entry] (const auto& value) { return value.entryId == entry.entryId; });
        if (source == entries.end())
          throw std::logic_error("Qwen runtime entry has no source contract");
        return specFactory(*source);
      })
  , m_entries(std::move(entries))
{
}

NativeQwenTensorRunner::NativeQwenTensorRunner(
  std::vector<QwenTpEntryContract> sourceEntries,
  std::vector<NativeSubgraphEntryContract> executableEntries,
  ChildFactory childFactory, SpecFactory specFactory,
  const std::string& intervalEntry, NativeStepInterval interval)
  : NativeEntryRunner(std::move(executableEntries), std::move(childFactory),
                      std::move(specFactory))
  , m_entries(std::move(sourceEntries))
{
  bindStepInterval(intervalEntry, std::move(interval));
}

std::map<std::string, TensorBundle>
NativeQwenTensorRunner::run(const RoleExecutionContext& ctx)
{
  if (!ctx.activeStep || !ctx.generationLineage || ctx.generationInputTokenCount == 0)
    return NativeEntryRunner::run(ctx);
  const auto& entries = entryContracts();
  const auto entry = std::find_if(entries.begin(), entries.end(), [&] (const auto& item) {
    return item.entryId == ctx.activeStep->artifactEntry;
  });
  if (entry == entries.end() || entry->unitId != ctx.role)
    return NativeEntryRunner::run(ctx);
  const auto epochSlot = [&] (const std::string& graphName) -> const std::string* {
    const auto binding = entry->inputSlotByGraphName.find(graphName);
    if (binding == entry->inputSlotByGraphName.end())
      return nullptr;
    const auto& slots = ctx.activeStep->inputSlots;
    const auto found = std::find_if(slots.begin(), slots.end(), [&] (const auto& slot) {
      return slot.slotId == binding->second && slot.source == "EPOCH_INPUT";
    });
    return found == slots.end() ? nullptr : &found->slotId;
  };
  const auto* mask = epochSlot("attention_mask");
  const auto* positions = epochSlot("position_ids");
  if (mask == nullptr || positions == nullptr ||
      (ctx.stepInputsBySlot.count(*mask) != 0 && ctx.stepInputsBySlot.count(*positions) != 0))
    return NativeEntryRunner::run(ctx);

  CausalPositionInputContractV1 contract;
  contract.policy = "qwen-causal-position-v1";
  contract.attentionMaskInputName = "attention_mask";
  contract.positionIdsInputName = "position_ids";
  StatefulOnnxIoContractV1 io;
  io.inputNames = entry->inputNames;
  auto generated = materializeCausalPositionInputsV1(
    contract, io, *ctx.generationLineage, ctx.generationInputTokenCount);
  auto bound = ctx;
  bound.stepInputsBySlot.try_emplace(*mask, std::move(generated.at("attention_mask")));
  bound.stepInputsBySlot.try_emplace(*positions, std::move(generated.at("position_ids")));
  return NativeEntryRunner::run(bound);
}

std::string
NativeQwenTensorRunner::checkTemplate(const std::vector<NativeExecutionStepSpec>& steps,
                                      const std::string& unitId) const
{
  return NativeEntryRunner::checkTemplate(steps, unitId);
}

bool
NativeQwenTensorRunner::supportsOpaqueStateHandles() const
{
  return NativeEntryRunner::supportsOpaqueStateHandles();
}

std::optional<NativeOpaqueStateHandleV1>
NativeQwenTensorRunner::stateHandleSnapshot(const std::string& sessionId) const
{
  return NativeEntryRunner::stateHandleSnapshot(sessionId);
}

void
NativeQwenTensorRunner::releaseSessionState(const std::string& sessionId)
{
  NativeEntryRunner::releaseSessionState(sessionId);
}

bool
NativeQwenTensorRunner::supportsConversationStateTransfer() const
{
  return NativeEntryRunner::supportsConversationStateTransfer();
}

std::optional<NativeConversationStateHandleV1>
NativeQwenTensorRunner::promoteSessionStateToConversation(const std::string& sessionId, const std::string& conversationKey)
{
  return NativeEntryRunner::promoteSessionStateToConversation(sessionId, conversationKey);
}

bool
NativeQwenTensorRunner::restoreConversationState(const NativeConversationStateHandleV1& state,
                                               const std::string& sessionId)
{
  return NativeEntryRunner::restoreConversationState(state, sessionId);
}

bool
NativeQwenTensorRunner::releaseConversationState(const NativeConversationStateHandleV1& state)
{
  return NativeEntryRunner::releaseConversationState(state);
}

std::optional<ExecutionEvidence>
NativeQwenTensorRunner::executionEvidenceSnapshot() const
{
  return NativeEntryRunner::executionEvidenceSnapshot();
}

std::optional<NativeRuntimeMetrics>
NativeQwenTensorRunner::runtimeMetricsSnapshot() const
{
  return NativeEntryRunner::runtimeMetricsSnapshot();
}

namespace {

/** Parse the minimal step descriptors a spec may carry for validation.
 *
 * Only the fields the consistency check needs are read. The worker still owns the
 * authoritative template from the sealed plan; this copy exists so construction
 * can reject an obviously mismatched table.
 */
std::vector<NativeExecutionStepSpec>
parseDeclaredSteps(const std::string& json)
{
  const auto parsed = nativeParseJson(json);
  if (!parsed.is_array()) {
    throw std::invalid_argument("native-qwen-tensor step declaration is not an array");
  }
  std::vector<NativeExecutionStepSpec> steps;
  steps.reserve(parsed.size());
  for (const auto& item : parsed) {
    NativeExecutionStepSpec step;
    step.stepId = item.at("stepId").get<std::string>();
    step.unitId = item.at("unitId").get<std::string>();
    step.operation = item.at("operation").get<std::string>();
    step.artifactEntry = item.value("artifactEntry", std::string{});
    step.sourceLayers = item.value("sourceLayers", decltype(step.sourceLayers){});
    steps.push_back(std::move(step));
  }
  return steps;
}

/** Read one entry contract out of the spec metadata.
 *
 * The spec is a flat string map, so the entry table travels as one JSON value
 * under a fixed key. A role dispatched to this backend without a table is a
 * configuration error, not an empty unit.
 */
std::vector<QwenTpEntryContract>
entriesFromSpec(const NativeModelRunnerSpec& spec)
{
  const auto found = spec.metadata.find("tensorParallelEntries");
  if (found == spec.metadata.end() || found->second.empty()) {
    throw std::invalid_argument(
      "native-qwen-tensor spec carries no entry table");
  }
  const auto parsed = nativeParseJson(found->second);
  if (!parsed.is_array() || parsed.empty()) {
    throw std::invalid_argument(
      "native-qwen-tensor entry table is empty or not an array");
  }
  // One parser for the table, shared with the assembler, so the runner cannot
  // accept a table the writer would have refused.
  return parseQwenTpEntryTable(found->second);
}

/** Child specs inherit the parent's backend-neutral identity and point at one
 * entry's model file. The session cache is deliberately absent: C4 keeps a whole
 * prepared group in the parent and does not raise the default cache capacity.
 */
NativeModelRunnerSpec
childSpec(const NativeModelRunnerSpec& parent, const QwenTpEntryContract& entry)
{
  NativeModelRunnerSpec child;
  child.role = entry.entryId;
  child.kind = parent.kind;
  child.onnxCpuThreads = parent.onnxCpuThreads;
  child.residencyIdentity = parent.residencyIdentity;
  // Keep the admitted compute backend separate from this dispatch wrapper. Legacy direct
  // entry tables retain their generic default; production admission requires the binding.
  const auto backend = parent.metadata.find("tensorParallelChildBackend");
  child.backend = backend == parent.metadata.end() ? "onnxruntime" : backend->second;
  if (child.backend != "onnxruntime" && child.backend != "onnxruntime-cpu" &&
      child.backend != "onnxruntime-cuda")
    throw std::invalid_argument("tensor-parallel child requires an ordinary ONNX backend");
  // Each entry is one assembled subgraph file. The parent records the directory
  // it was handed, and the entry id names the file inside it.
  const auto root = parent.metadata.find("tensorParallelEntryRoot");
  if (root == parent.metadata.end() || root->second.empty()) {
    throw std::invalid_argument(
      "native-qwen-tensor spec carries no entry root");
  }
  // The contract names the file it was written from, relative to the root, so a
  // path never has to be re-derived from an id.
  child.path = root->second + "/" + entry.relativeGraphPath;
  child.metadata = parent.metadata;
  const auto coordinate = parent.metadata.find("artifactCoordinate." + entry.entryId);
  if (coordinate != parent.metadata.end())
    child.metadata["artifactCoordinate"] = coordinate->second;
  // The parent's passthrough list describes the whole role's boundary: values its role
  // publishes by carrying an input through. A single entry publishes only what its own
  // contract says, and the parent already handles an entry-level passthrough through
  // `passthroughSlotByInputGraphName`. Inheriting the role-level list made INIT try to pass
  // `attention_mask` through, which it never declares, so the child failed before running.
  child.metadata.erase("passthroughTensors");
  child.metadata.erase("passthrough_tensors");
  // Bind causal inputs against each stateful entry's signature below. Other entries
  // consume the values already bound to their sealed step slots.
  child.metadata.erase("positionInputPolicy");
  child.metadata.erase("attentionMaskInputName");
  child.metadata.erase("positionIdsInputName");
  child.metadata.erase("cachePositionInputName");
  // Ask for an encoded bundle on the wire path. The ordinary runner returns a single output's raw
  // bytes keyed by its scope, and a multi-output entry as one encoded bundle; a raw payload cannot
  // be decoded, so a single-output entry -- the head is one -- would arrive unreadable and the
  // failure would surface as "no logits" far from its cause. Declaring the bundle makes every
  // entry uniform for a caller that only reads bytes.
  //
  // A local value is always one bundle keyed by name, so the preference on the child context takes
  // precedence over this and the local path stays reachable. Without that precedence the child
  // would encode, the parent would decode, and every value would take the round trip this change
  // exists to remove.
  child.metadata["forceOutputBundle"] = "true";
  // The entry's own graph names are the IO contract; the runner maps scopes.
  for (std::size_t index = 0; index < entry.inputNames.size(); ++index)
    child.metadata["inputScope." + std::to_string(index)] = entry.inputNames[index];
  for (std::size_t index = 0; index < entry.outputNames.size(); ++index)
    child.metadata["outputScope." + std::to_string(index)] = entry.outputNames[index];
  // A KV successor is an output the child returns; a past tensor is an input it consumes.
  // Declaring them makes the child a stateful session, which is what lets it seed a
  // zero-state first round instead of failing on a missing input -- and that is the only
  // way a fresh request reaches an attention entry at all.
  // The entry decides whether it is stateful, not the role. An INIT entry carries no KV
  // pair, and inheriting `statefulModel` from the parent made it look like a causal graph
  // that owes the runtime a position policy, so it failed before running.
  child.metadata.erase("statefulModel");
  child.metadata.erase("stateInputNames");
  child.metadata.erase("stateOutputNames");
  child.metadata.erase("stateSuccessorMap");
  std::vector<std::string> stateInputs;
  std::vector<std::string> stateOutputs;
  for (const auto& name : entry.inputNames)
    if (name.rfind("past_key_values.", 0) == 0) stateInputs.push_back(name);
  // The successor may be recorded either as an output bound to a slot or as a declared state
  // name. The assembler puts `present.*` in the latter and leaves it out of `outputNames`, so
  // reading only `outputNames` found no state at all -- which made no child stateful, so the
  // parent never returned the KV its children computed and nothing above the worker could see it.
  for (const auto& name : entry.outputNames)
    if (name.rfind("present.", 0) == 0) stateOutputs.push_back(name);
  for (const auto& name : entry.stateOutputGraphNames)
    if (name.rfind("present.", 0) == 0 &&
        std::find(stateOutputs.begin(), stateOutputs.end(), name) == stateOutputs.end())
      stateOutputs.push_back(name);
  if (stateInputs.size() == stateOutputs.size() && !stateInputs.empty()) {
    const auto join = [] (const std::vector<std::string>& values) {
      std::string result;
      for (const auto& value : values) {
        if (!result.empty()) result += ',';
        result += value;
      }
      return result;
    };
    child.metadata["statefulModel"] = "true";
    child.metadata["stateInputNames"] = join(stateInputs);
    child.metadata["stateOutputNames"] = join(stateOutputs);
    // The successor map pairs each past tensor with its own `present` output, which is how
    // the child knows the two are one lineage rather than unrelated tensors.
    std::string successor;
    for (const auto& name : stateInputs) {
      const auto suffix = name.substr(std::string("past_key_values.").size());
      if (!successor.empty()) successor += ',';
      successor += name + "=present." + suffix;
    }
    child.metadata["stateSuccessorMap"] = successor;
    const auto policy = parent.metadata.find("positionInputPolicy");
    if (policy != parent.metadata.end() && !policy->second.empty()) {
      std::size_t declared = 0;
      std::size_t present = 0;
      for (const auto* key : {"attentionMaskInputName", "positionIdsInputName",
                              "cachePositionInputName"}) {
        const auto input = parent.metadata.find(key);
        if (input == parent.metadata.end() || input->second.empty()) continue;
        ++declared;
        if (std::find(entry.inputNames.begin(), entry.inputNames.end(), input->second) !=
            entry.inputNames.end()) {
          child.metadata.emplace(key, input->second);
          ++present;
        }
      }
      if (present != 0) {
        if (declared < 2 || present != declared)
          throw std::invalid_argument("Qwen tensor entry has incomplete causal position inputs");
        // NativeEntryRunner preserves the authenticated epoch lineage in the child context.
        child.metadata.emplace("positionInputPolicy", policy->second);
      }
    }
  }
  return child;
}

} // namespace

namespace {

class RegionGraphFile
{
public:
  explicit RegionGraphFile(std::shared_ptr<const void> source) : m_source(std::move(source)) {}

  ~RegionGraphFile()
  {
    if (!path.empty()) {
      std::error_code error;
      std::filesystem::remove(path, error);
    }
  }

  void
  write(const std::filesystem::path& root, const std::string& bytes)
  {
    auto filename = (root / "tp-region-XXXXXX").string();
    const int fd = ::mkstemp(filename.data());
    if (fd < 0)
      throw std::runtime_error("cannot create the derived ONNX rank graph");
    path = std::move(filename);
    FILE* output = ::fdopen(fd, "wb");
    if (output == nullptr) {
      ::close(fd);
      throw std::runtime_error("cannot open the derived ONNX rank graph");
    }
    const bool written = std::fwrite(bytes.data(), 1, bytes.size(), output) == bytes.size();
    const bool closed = std::fclose(output) == 0;
    if (!written || !closed)
      throw std::runtime_error("cannot write the derived ONNX rank graph");
  }

  std::string path;

private:
  std::shared_ptr<const void> m_source;
};

std::string
joinPorts(const std::vector<std::string>& ports)
{
  std::string joined;
  for (const auto& port : ports) {
    if (port.find(',') != std::string::npos)
      throw std::invalid_argument("Qwen ONNX interval port has a reserved separator");
    if (!joined.empty()) joined += ',';
    joined += port;
  }
  return joined;
}

} // namespace

std::shared_ptr<NativeModelRunner>
prepareQwenTensorInterval(const NativeModelRunnerSpec& spec,
                          const std::vector<NativeExecutionStepSpec>& steps,
                          const NativeModelRunnerFactory& factory,
                          bool sampleLastLogitsOnly,
                          const std::function<void()>& requireActive)
{
  const auto& childBackend = spec.metadata.at("tensorParallelChildBackend");
  if (spec.backend != QWEN_TENSOR_RUNNER_BACKEND ||
      (childBackend != "onnxruntime-cpu" && childBackend != "onnxruntime-cuda") ||
      steps.size() < 4 || !requireActive)
    throw std::invalid_argument("unsupported Qwen rank interval");
  requireActive();
  const auto root = std::filesystem::path(spec.metadata.at("tensorParallelEntryRoot"));
  const auto limit = std::stoull(spec.metadata.at("maxAssembledBytes"));
  auto sources = entriesFromSpec(spec);
  const auto init = std::find_if(sources.begin(), sources.end(),
    [&] (const auto& entry) { return entry.entryId == steps.front().artifactEntry; });
  if (init == sources.end() || init->kind != "INIT")
    throw std::invalid_argument("Qwen rank interval requires a separate INIT");
  const auto problem = verifyQwenTpRankEntries(root, spec.role, sources, steps, limit);
  if (!problem.empty())
    throw std::invalid_argument("Qwen rank interval source verification failed: " + problem);

  auto allContracts = runtimeEntries(sources);
  std::map<std::string, NativeSubgraphEntryContract> entries;
  for (auto& entry : allContracts) {
    if (!entry.entryId.empty())
      entries.emplace(entry.entryId, std::move(entry));
  }

  // Only the first CALL in an interval admits remote inputs. Keep all earlier
  // CALLs and SUMs on the ordinary path, including separate admissions of the
  // same embedding when multiple consumers have different dependency scopes.
  auto first = steps.begin() + 1;
  for (auto step = first; step != steps.end(); ++step) {
    if (step->operation == "CALL_SUBGRAPH" &&
        std::any_of(step->inputSlots.begin(), step->inputSlots.end(),
                    [] (const auto& slot) { return slot.source == "REMOTE_STEP"; }))
      first = step;
  }
  if (std::none_of(first, steps.end(), [] (const auto& step) { return step.operation == "SUM"; }))
    throw std::invalid_argument("Qwen rank interval has no SUM suffix");

  std::vector<NativeSubgraphEntryContract> executables;
  std::map<std::string, NativeModelRunnerSpec> executableSpecs;
  for (auto step = steps.begin(); step != first; ++step) {
    if (step->operation != "CALL_SUBGRAPH") continue;
    const auto source = std::find_if(sources.begin(), sources.end(),
      [&] (const auto& entry) { return entry.entryId == step->artifactEntry; });
    if (source == sources.end())
      throw std::logic_error("Qwen runtime entry has no source contract");
    auto child = childSpec(spec, *source);
    child.lifetime = spec.lifetime;
    executableSpecs.emplace(source->entryId, std::move(child));
    executables.push_back(std::move(entries.at(source->entryId)));
    entries.erase(source->entryId);
  }

  const std::vector<NativeExecutionStepSpec> suffix(first, steps.end());
  NativeStepInterval interval;
  interval.firstStep = suffix.front().stepId;
  std::set<std::string> suffixSteps;
  for (const auto& step : suffix)
    suffixSteps.insert(step.stepId);
  std::map<OnnxRankSlot, std::string> portByProducer;
  for (const auto& step : suffix) {
    if (step.operation != "CALL_SUBGRAPH") continue;
    const auto& entry = entries.at(step.artifactEntry);
    for (const auto& [graphPort, slotId] : entry.inputSlotByGraphName) {
      const auto slot = std::find_if(step.inputSlots.begin(), step.inputSlots.end(),
        [&] (const auto& candidate) { return candidate.slotId == slotId; });
      if (slot == step.inputSlots.end())
        throw std::invalid_argument("Qwen rank interval references an unknown input slot");
      if (slot->source == "LOCAL_STEP" && suffixSteps.count(slot->producerStepId) != 0) continue;
      if (slot->producerStepId.empty() ||
          (slot->source != "LOCAL_STEP" &&
           (slot->source != "REMOTE_STEP" || step.stepId != interval.firstStep)))
        throw std::invalid_argument("Qwen rank interval has an unsupported external input " +
          step.stepId + "/" + slotId + " from " + slot->source + " " + slot->producerStepId +
          "/" + slot->producerSlotId + " starting at " + interval.firstStep);
      const auto key = OnnxRankSlot{slot->producerStepId, slot->producerSlotId};
      const auto port = portByProducer.emplace(key, graphPort).first;
      interval.inputs.emplace(OnnxRankSlot{step.stepId, slotId}, port->second);
    }
  }
  const auto& final = suffix.back();
  for (const auto& slot : final.outputSlots)
    interval.outputs.emplace(OnnxRankSlot{final.stepId, slot.slotId}, slot.slotId);

  std::map<std::string, std::string> referencedGraphs;
  auto region = compileOnnxRankRegion(suffix, entries, interval.inputs, interval.outputs,
    [&](const NativeSubgraphEntryContract& entry) {
      requireActive();
      const auto path = root / entry.relativeGraphPath;
      const auto size = std::filesystem::file_size(path);
      if (size == 0 || size > limit || size > std::numeric_limits<int>::max())
        throw std::invalid_argument("Qwen rank interval fragment exceeds its byte bound");
      std::string bytes(static_cast<std::size_t>(size), '\0');
      std::ifstream input(path, std::ios::binary);
      if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
          nativePlanningDigest(bytes) != entry.graphDigest)
        throw std::invalid_argument("Qwen rank interval fragment changed after verification");
      onnx::ModelProto result;
      if (!result.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())))
        throw std::invalid_argument("Qwen rank interval fragment is not ONNX");
      // Packed K slices live inline in the verified fragments. The compiled
      // graph can exceed protobuf's 2 GiB limit if it copies all of them.
      // Reuse an exact byte range in the immutable file kept by RegionGraphFile.
      for (auto& weight : *result.mutable_graph()->mutable_initializer()) {
        if (weight.data_type() != onnx::TensorProto::UINT8 || weight.dims_size() != 3 ||
            weight.raw_data().empty() || weight.data_location() == onnx::TensorProto::EXTERNAL)
          continue;
        const auto length = weight.raw_data().size();
        const auto offset = bytes.find(weight.raw_data());
        if (offset == std::string::npos || weight.external_data_size() != 0)
          throw std::invalid_argument("invalid inline Qwen packed weight");
        std::string{}.swap(*weight.mutable_raw_data());
        weight.clear_raw_data();
        weight.set_data_location(onnx::TensorProto::EXTERNAL);
        const auto addField = [&](const char* key, const std::string& value) {
          auto* field = weight.add_external_data();
          field->set_key(key);
          field->set_value(value);
        };
        addField("location", entry.relativeGraphPath);
        addField("offset", std::to_string(offset));
        addField("length", std::to_string(length));
        referencedGraphs.emplace(entry.relativeGraphPath, entry.graphDigest);
      }
      return result;
    });
  requireActive();
  // Retain the source identity in the executable digest even when two
  // variants have the same file names and offsets.
  for (const auto& [name, digest] : referencedGraphs) {
    auto* property = region.model.add_metadata_props();
    property->set_key("ndnsf.fragment." + name);
    property->set_value(digest);
  }
  if (region.model.ByteSizeLong() > std::min<std::uint64_t>(limit, std::numeric_limits<int>::max()))
    throw std::invalid_argument("Qwen rank interval exceeds the assembled byte limit");
  std::string wire;
  if (!region.model.SerializeToString(&wire))
    throw std::runtime_error("could not serialize the derived Qwen rank graph");
  auto file = std::make_shared<RegionGraphFile>(spec.lifetime);
  file->write(root, wire);

  NativeSubgraphEntryContract merged;
  merged.unitId = spec.role;
  merged.entryId = spec.role + "/INTERVAL";
  merged.relativeGraphPath = std::filesystem::path(file->path).filename().string();
  merged.graphDigest = nativePlanningDigest(wire);
  for (const auto& input : region.model.graph().input())
    merged.inputNames.push_back(input.name());
  for (const auto& output : region.model.graph().output())
    merged.outputNames.push_back(output.name());
  merged.stateSuccessorByInputGraphName = std::move(region.stateSuccessors);

  auto mergedSpec = executableSpecs.at(init->entryId);
  mergedSpec.role = merged.entryId;
  mergedSpec.path = file->path;
  mergedSpec.lifetime = file;
  mergedSpec.onnxExchangeSteps = std::move(region.exchangeSteps);
  if (sampleLastLogitsOnly && childBackend == "onnxruntime-cuda" &&
      final.stepId == spec.role + "/HEAD" && final.outputSlots.size() == 1 &&
      final.outputSlots.front().slotId == "logits" &&
      final.outputSlots.front().source == "LOCAL_STEP") {
    mergedSpec.onnxLastSequenceRowOutput = "logits";
  }
  mergedSpec.deferDependencyInputWarmup = true;
  mergedSpec.metadata["assembledModelDigest"] = merged.graphDigest;
  mergedSpec.metadata["inputNames"] = joinPorts(merged.inputNames);
  mergedSpec.metadata["outputNames"] = joinPorts(merged.outputNames);
  for (const auto& name : merged.inputNames)
    mergedSpec.metadata["inputScope." + name] = name;
  for (const auto& name : merged.outputNames)
    mergedSpec.metadata["outputScope." + name] = name;

  std::vector<std::string> stateInputs;
  std::vector<std::string> stateOutputs;
  std::vector<std::string> stateBindings;
  for (const auto& [from, to] : merged.stateSuccessorByInputGraphName) {
    stateInputs.push_back(from);
    stateOutputs.push_back(to);
    stateBindings.push_back(from + "=" + to);
  }
  if (stateInputs.empty())
    throw std::invalid_argument("Qwen rank interval has no state successors");
  mergedSpec.metadata["statefulModel"] = "true";
  mergedSpec.metadata["stateInputNames"] = joinPorts(stateInputs);
  mergedSpec.metadata["stateOutputNames"] = joinPorts(stateOutputs);
  mergedSpec.metadata["stateSuccessorMap"] = joinPorts(stateBindings);

  const auto id = merged.entryId;
  executables.push_back(std::move(merged));
  return std::make_shared<NativeQwenTensorRunner>(
    std::move(sources), std::move(executables),
    [&](const NativeModelRunnerSpec& child) {
      requireActive();
      return factory.create(child);
    },
    [&](const NativeSubgraphEntryContract& entry) {
      return entry.entryId == id ? mergedSpec : executableSpecs.at(entry.entryId);
    }, id, std::move(interval));
}

void
registerQwenTensorBackend(RegistryNativeModelRunnerFactory& factory)
{
  // The children are created through this same registry, so the ONNX backend
  // must already be present. Registering this one first would make every child
  // construction fail at run time instead of at startup.
  if (!factory.hasBackend("onnxruntime")) {
    throw std::invalid_argument(
      "native-qwen-tensor requires the onnxruntime backend to be registered first");
  }
  factory.registerBackend(QWEN_TENSOR_RUNNER_BACKEND,
    [&factory] (const NativeModelRunnerSpec& spec) {
      auto entries = entriesFromSpec(spec);
      auto runner = std::make_shared<NativeQwenTensorRunner>(
        std::move(entries),
        [&factory] (const NativeModelRunnerSpec& child) {
          return factory.create(child);
        },
        [&spec] (const QwenTpEntryContract& entry) {
          return childSpec(spec, entry);
        });
      // The runner is the only place that holds both the table and, later, the
      // template the worker will drive. Validate the pair the caller declared, so
      // a mismatch surfaces at construction rather than after partials are
      // published. A spec without a declared template skips the check: the
      // worker supplies the template at admission.
      const auto declared = spec.metadata.find("tensorParallelSteps");
      if (declared != spec.metadata.end() && !declared->second.empty()) {
        const auto steps = parseDeclaredSteps(declared->second);
        const auto problem = runner->checkTemplate(steps, spec.role);
        if (!problem.empty()) {
          throw std::invalid_argument(
            "native-qwen-tensor entry table does not match its template: " + problem);
        }
      }
      return runner;
    });
}

} // namespace ndnsf::di::qwen
