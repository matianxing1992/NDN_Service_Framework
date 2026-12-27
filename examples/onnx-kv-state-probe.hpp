#ifndef NDNSF_EXAMPLES_ONNX_KV_STATE_PROBE_HPP
#define NDNSF_EXAMPLES_ONNX_KV_STATE_PROBE_HPP

#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCheckpointExport.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-private-checkpoint-file.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/gguf-capture-blocks.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <sys/stat.h>

namespace ndnsf::di {

// Two complete 28-layer Qwen-0.6B turns need up to 1,848 records per rank.
inline constexpr std::size_t MAX_COMPLETE_KV_CAPTURE_RECORDS = 4096;
inline constexpr std::uint64_t MAX_COMPLETE_KV_CAPTURE_BYTES = 4ULL * 1024U * 1024U * 1024U;
// Complete capture is a diagnostic, not a checkpoint: one request may not grow
// without bound. The DeepSeek toy evidence path uses this default; a Provider
// that needs a larger qualification capture raises it explicitly.
inline constexpr std::uint64_t MAX_COMPLETE_KV_CAPTURE_REQUEST_BYTES = 32ULL * 1024U * 1024U;
// A named-output list stays short enough to inspect by eye in deployment logs.
inline constexpr std::size_t MAX_QUALIFICATION_OUTPUT_NAMES = 64;

/** Bounded private qualification output shared by this Provider's runners. */
class OnnxKvStateProbe final : public OnnxKvStateObserver,
                              public OnnxCompleteKvStateObserver,
                              public OnnxOutputTensorObserver
{
public:
  /** logitsOutput is a comma-separated list of bounded ONNX output names to
   *  capture. In sample mode only logits are allowed, with the same bounded
   *  index sampling as state. maxRequestBytes, when nonzero, bounds the encoded
   *  records of one requestId.
   */
  OnnxKvStateProbe(std::filesystem::path destination, std::string provider,
                   bool captureComplete = false, std::string logitsOutput = {},
                   std::uint64_t maxRequestBytes = 0)
    : m_destination(std::move(destination))
    , m_provider(std::move(provider))
    , m_captureComplete(captureComplete)
    , m_maxRequestBytes(maxRequestBytes)
  {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(m_destination, error);
    if (status.type() != std::filesystem::file_type::not_found ||
        (error && error != std::errc::no_such_file_or_directory))
      throw std::runtime_error("qualification KV destination must be absent");
    if (!m_destination.is_absolute() || m_provider.empty() || m_provider.size() > 4096)
      throw std::invalid_argument("invalid qualification KV destination or provider");
    if (!logitsOutput.empty() && !m_captureComplete && logitsOutput != "logits")
      throw std::invalid_argument("sampled generation requires the logits output");
    if (m_captureComplete && m_maxRequestBytes > MAX_COMPLETE_KV_CAPTURE_BYTES)
      throw std::invalid_argument("qualification request bound exceeds total bound");
    if (!logitsOutput.empty() && logitsOutput.size() > 4096)
      throw std::invalid_argument("logits qualification name list is too long");
    for (std::size_t begin = 0; !logitsOutput.empty();) {
      const auto comma = logitsOutput.find(',', begin);
      const auto piece = logitsOutput.substr(begin, comma == std::string::npos
        ? std::string::npos : comma - begin);
      if (piece.empty() || piece.size() > 1024 ||
          !m_outputNames.insert(piece).second ||
          m_outputNames.size() > MAX_QUALIFICATION_OUTPUT_NAMES)
        throw std::invalid_argument("invalid qualification output name");
      if (comma == std::string::npos)
        break;
      begin = comma + 1;
    }
    if ((m_captureComplete || !m_outputNames.empty()) && ::mkdir(m_destination.c_str(), S_IRWXU) != 0)
      throw std::runtime_error("cannot create private qualification KV directory");
  }

  bool
  wants(const RoleExecutionContext& context) const final
  {
    if (!context.generationLineage)
      return false;
    const auto& lineage = *context.generationLineage;
    return lineage.transitionKind == GenerationEpochLineageV1::PREFILL ||
      lineage.transitionKind == GenerationEpochLineageV1::CHECKPOINT_FINALIZE ||
      (lineage.transitionKind == GenerationEpochLineageV1::DECODE &&
       (m_captureComplete || !m_outputNames.empty() || context.inferenceEpoch == 1));
  }

  bool
  wantsCompleteSmallState(const RoleExecutionContext& context) const final
  {
    return m_captureComplete && wants(context);
  }

  void
  record(const RoleExecutionContext& context, std::vector<OnnxKvStateSample> samples) final
  {
    recordTensors(context, std::move(samples), false);
  }

  bool
  wantsOutput(const RoleExecutionContext& context, const std::string& name) const final
  {
    return m_outputNames.count(name) != 0 && wants(context);
  }

  void
  recordOutput(const RoleExecutionContext& context, OnnxKvStateSample sample) final
  {
    if (!wantsOutput(context, sample.inputName) ||
        (sample.elementType != "float32" && sample.elementType != "float16" &&
         sample.elementType != "bfloat16" &&
         sample.elementType != "int64" && sample.elementType != "int32" &&
         sample.elementType != "bool"))
      throw std::invalid_argument("invalid qualification output");
    std::vector<OnnxKvStateSample> samples;
    samples.push_back(std::move(sample));
    recordTensors(context, std::move(samples), true);
  }

  void
  recordReduction(const RoleExecutionContext& context, const TensorBundle& bundle)
  {
    if (!wantsOutput(context, bundle.name))
      return;
    const auto tensors = decodeTensorBundleViews(bundle);
    if (tensors.size() != 1 || tensors.front().name != bundle.name ||
        tensors.front().elementType != TensorElementType::Float32)
      throw std::invalid_argument("qualification reduction requires a named FP32 tensor");
    recordOutput(context, floatSample(tensors.front(), MAX_COMPLETE_ONNX_KV_ELEMENTS));
  }

  void
  recordGgufEpoch(const RoleSpec& role, const ProviderRoleResult& result,
                  std::optional<std::int64_t> token)
  {
    if (!m_captureComplete || !role.generationLineage || !role.candidateDecodeStateIdentity ||
        !role.deferStateCommit || !result.executionEvidence || !result.stateHandle) {
      throw std::invalid_argument("incomplete committed GGUF observation");
    }
    const auto& evidence = *result.executionEvidence;
    const auto& state = *role.candidateDecodeStateIdentity;
    const auto& handle = *result.stateHandle;
    const auto& lineage = *role.generationLineage;
    const bool observedRunner = evidence.runnerKind == RunnerKind::NativeGgufCpu ||
      evidence.runnerKind == RunnerKind::NativeGgufCuda ||
      (token && (evidence.runnerKind == RunnerKind::GgufFolderCpu ||
                 evidence.runnerKind == RunnerKind::GgufFolderCuda ||
                 evidence.runnerKind == RunnerKind::GgufStrataCuda));
    if (!observedRunner || !evidence.executionCompleted ||
        evidence.requestId != lineage.requestId || evidence.attemptEpoch != lineage.attemptEpoch ||
        evidence.planDigest != lineage.planDigest || evidence.modelDigest != state.modelDigest ||
        evidence.artifactDigests.at(role.role) != state.artifactDigest ||
        evidence.providerBootId != handle.providerBootId || handle.role != role.role ||
        handle.stateInferenceEpoch != lineage.inferenceEpoch ||
        state.prefixDigest != lineage.logicalPrefixDigest ||
        state.prefixTokenCount != lineage.logicalPrefixTokenCount ||
        state.positionDigest != lineage.positionDigest || state.generationId != lineage.generationId) {
      throw std::invalid_argument("committed GGUF observation identity mismatch");
    }

    const auto cut = std::to_string(state.layerEnd);
    const auto bundleName = token ? std::string("logits") : "gguf-stage-" + cut;
    const auto expected = token ? std::set<std::string>{"logits"}
                                : std::set<std::string>{"h." + cut, "pre_mix." + cut};
    if (m_outputNames != expected)
      throw std::invalid_argument("GGUF qualification must select all stage outputs");
    NativeJson qualification{{"modelDigest", state.modelDigest},
      {"artifactDigest", state.artifactDigest}, {"tokenizerDigest", state.tokenizerDigest},
      {"layerBegin", state.layerBegin}, {"layerEnd", state.layerEnd}};
    if (static_cast<bool>(result.backendBlocks) != (role.ggufBlockCaptureBytes != 0) ||
        (result.backendBlocks && !result.backendTensors.empty())) {
      throw std::invalid_argument("GGUF observation format mismatch");
    }
    NativeJson layerTensors = NativeJson::object();
    for (const auto& tensor : result.backendTensors) {
      if (layerTensors.contains(tensor.name))
        throw std::invalid_argument("duplicate GGUF layer tensor");
      layerTensors[tensor.name] = captureGgufLayerTensor(tensor);
    }
    if (!result.backendBlocks)
      qualification["layerTensors"] = std::move(layerTensors);
    // Runtime scopes are group-qualified even though the tensors keep local names.
    const auto& edges = token ? role.inputs : role.outputs;
    const auto edge = std::find_if(edges.begin(), edges.end(),
      [](const auto& item) { return item.operationKind == "PIPELINE"; });
    if (edge == edges.end() || edge->plannedDataName.empty() ||
        std::any_of(std::next(edge), edges.end(),
          [](const auto& item) { return item.operationKind == "PIPELINE"; })) {
      throw std::invalid_argument("GGUF qualification requires one named pipeline cut");
    }
    if (token) {
      const auto found = std::find_if(result.inputTimings.begin(), result.inputTimings.end(),
        [&](const auto& timing) { return timing.scope == edge->scope; });
      if (found == result.inputTimings.end() || found->plannedDataName != edge->plannedDataName ||
          found->bytes == 0 || found->producerRole != edge->producerRole) {
        throw std::invalid_argument("GGUF qualification requires admitted cut evidence");
      }
      qualification["sampledToken"] = *token;
      qualification["receivedDataName"] = found->plannedDataName;
    }
    else {
      const auto found = std::find_if(result.outputTimings.begin(), result.outputTimings.end(),
        [&](const auto& timing) { return timing.scope == edge->scope; });
      if (found == result.outputTimings.end() || found->publishDeferred ||
          found->plannedDataName != edge->plannedDataName || found->bytes == 0 ||
          found->producerRole != role.role) {
        throw std::invalid_argument("GGUF qualification requires published cut evidence");
      }
      qualification["publishedDataName"] = found->plannedDataName;
    }

    std::vector<OnnxKvStateSample> samples;
    std::set<std::string> captured;
    for (auto tensor : decodeTensorBundleViews(result.outputsByScope.at(bundleName))) {
      if (expected.count(tensor.name) == 0)
        continue;
      if (tensor.elementType != TensorElementType::Float32)
        throw std::invalid_argument("GGUF qualification requires float32 tensors");
      if (token) {
        if (tensor.shape.size() != 3 || tensor.shape.front() != 1 || tensor.shape[1] <= 0 ||
            tensor.shape.back() <= *token || *token < 0)
          throw std::invalid_argument("GGUF qualification logits shape mismatch");
        const auto rowBytes = tensor.payload.size() / tensor.shape[1];
        tensor.payload = tensor.payload.subspan(tensor.payload.size() - rowBytes);
        tensor.shape[1] = 1;
      }
      if (!captured.insert(tensor.name).second)
        throw std::invalid_argument("duplicate GGUF output tensor");
      if (result.backendBlocks) {
        result.backendBlocks->appendBytes(tensor.name, "float32", tensor.shape,
                                          tensor.payload.data(), tensor.payload.size());
      }
      else {
        samples.push_back(floatSample(std::move(tensor), MAX_GGUF_CAPTURE_ELEMENTS));
      }
    }
    if (captured != expected)
      throw std::invalid_argument("GGUF qualification output tensor missing");
    RoleExecutionContext context;
    context.requestId = role.requestId;
    context.sessionId = handle.sessionId;
    context.role = role.role;
    context.providerBootId = handle.providerBootId;
    context.attemptEpoch = role.attemptEpoch;
    context.inferenceEpoch = role.inferenceEpoch;
    context.generationLineage = lineage;
    recordTensors(context, std::move(samples), true, std::move(qualification),
                  result.backendBlocks.get());
  }

private:
  static NativeJson
  captureGgufLayerTensor(const NamedTensor& tensor)
  {
    std::size_t count = 1;
    if (tensor.name.empty() || tensor.name.size() > 1024 ||
        tensor.shape.size() < 2 || tensor.shape.size() > 3) {
      throw std::invalid_argument("invalid GGUF layer tensor identity");
    }
    for (const auto dimension : tensor.shape) {
      if (dimension <= 0 || static_cast<std::uint64_t>(dimension) > MAX_GGUF_CAPTURE_ELEMENTS / count)
        throw std::invalid_argument("GGUF layer tensor exceeds the element bound");
      count *= static_cast<std::size_t>(dimension);
    }
    static_assert(sizeof(float) == sizeof(std::int32_t));
    if (tensor.payload.size() != count * sizeof(float))
      throw std::invalid_argument("incomplete GGUF layer tensor payload");
    if (tensor.elementType == TensorElementType::Int32) {
      std::vector<std::int32_t> values(count);
      std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
      return {{"dtype", "int32"}, {"shape", tensor.shape}, {"values", std::move(values)}};
    }
    if (tensor.elementType != TensorElementType::Float32)
      throw std::invalid_argument("invalid GGUF layer tensor dtype");
    std::vector<float> values(count);
    std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
    if (!std::all_of(values.begin(), values.end(), [](float x) { return std::isfinite(x); }))
      throw std::invalid_argument("nonfinite GGUF layer observation");
    return {{"dtype", "float32"}, {"shape", tensor.shape}, {"values", std::move(values)}};
  }

  static OnnxKvStateSample
  floatSample(NamedTensorView tensor, std::size_t maxElements)
  {
    const auto count = tensor.payload.size() / sizeof(float);
    if (count == 0 || count > maxElements || count * sizeof(float) != tensor.payload.size())
      throw std::invalid_argument("FP32 qualification tensor exceeds the element bound");
    OnnxKvStateSample sample;
    sample.inputName = std::move(tensor.name);
    sample.elementType = "float32";
    sample.shape = std::move(tensor.shape);
    sample.indices.reserve(count);
    sample.values.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      float value;
      std::memcpy(&value, tensor.payload.data() + index * sizeof(float), sizeof(float));
      sample.indices.push_back(index);
      sample.values.push_back(value);
    }
    return sample;
  }

  void
  recordTensors(const RoleExecutionContext& context, std::vector<OnnxKvStateSample> samples,
                bool logits, NativeJson ggufQualification = nullptr,
                const GgufBlockWriter* blocks = nullptr)
  {
    if (!wants(context) || (!blocks && samples.empty()) || samples.size() > 256 ||
        context.requestId.empty() || context.providerBootId.empty() || context.attemptEpoch == 0)
      throw std::invalid_argument("invalid qualification KV observation");
    for (const auto* text : {&context.requestId, &context.sessionId, &context.role,
                             &context.providerBootId})
      if (text->empty() || text->size() > 4096)
        throw std::invalid_argument("qualification KV context bound exceeded");
    const auto& lineage = *context.generationLineage;
    lineage.validateCore();
    if (lineage.requestId != context.requestId || lineage.attemptEpoch != context.attemptEpoch ||
        lineage.inferenceEpoch != context.inferenceEpoch)
      throw std::invalid_argument("qualification KV lineage mismatch");
    NativeJson tensors = NativeJson::array();
    std::vector<NativeJson> batches;
    std::set<std::string> names;
    std::size_t elements = 0;
    const auto maxElements = ggufQualification.is_null()
      ? MAX_COMPLETE_ONNX_KV_ELEMENTS : MAX_GGUF_CAPTURE_ELEMENTS;
    for (const auto& sample : samples) {
      if (sample.inputName.empty() || sample.inputName.size() > 1024 ||
          !names.insert(sample.inputName).second || sample.shape.empty() ||
          sample.shape.size() > 8 ||
          sample.indices.empty() ||
          sample.indices.size() > (m_captureComplete ? maxElements : 16) ||
          sample.indices.size() != sample.values.size())
        throw std::invalid_argument("qualification KV sample bound exceeded");
      if (sample.elementType != "float32" && sample.elementType != "float16" &&
          sample.elementType != "bfloat16" &&
          sample.elementType != "int64" && sample.elementType != "int32" &&
          !(logits && sample.elementType == "bool"))
        throw std::invalid_argument("unsupported qualification KV sample type");
      for (const auto value : sample.values)
        if (!std::isfinite(value))
          throw std::invalid_argument("nonfinite qualification KV observation");
      NativeJson tensor{{"inputName", sample.inputName}, {"elementType", sample.elementType},
                        {"shape", sample.shape}, {"values", sample.values}};
      if (m_captureComplete) {
        std::size_t extent = 1;
        for (auto dimension : sample.shape) {
          if (dimension <= 0 ||
              static_cast<std::uint64_t>(dimension) > maxElements / extent)
            throw std::runtime_error("complete qualification KV tensor exceeds element bound");
          extent *= static_cast<std::size_t>(dimension);
        }
        if (extent != sample.indices.size())
          throw std::runtime_error("complete qualification KV coverage failed");
        for (std::size_t index = 0; index < extent; ++index) {
          if (sample.indices[index] != index)
            throw std::runtime_error("complete qualification KV coverage is not contiguous");
        }
        if (extent > 2 * maxElements - elements) {
          batches.push_back(std::move(tensors));
          tensors = NativeJson::array();
          elements = 0;
        }
        elements += extent;
      }
      else {
        tensor["indices"] = sample.indices;
      }
      tensors.push_back(std::move(tensor));
    }
    NativeJson observation{{"requestId", context.requestId}, {"sessionId", context.sessionId},
      {"role", context.role}, {"providerBootId", context.providerBootId},
      {"attemptEpoch", context.attemptEpoch}, {"inferenceEpoch", context.inferenceEpoch},
      {"transitionKind", lineage.transitionKind}, {"planDigest", lineage.planDigest},
      {"streamEpoch", lineage.streamEpoch}, {"positionDigest", lineage.positionDigest},
      {"operationIndex", lineage.operationIndex},
      {"generationId", lineage.generationId},
      {"logicalPrefixDigest", lineage.logicalPrefixDigest},
      {"logicalPrefixTokenCount", lineage.logicalPrefixTokenCount}};
    if (!ggufQualification.is_null())
      observation["gguf"] = std::move(ggufQualification);
    std::lock_guard<std::mutex> lock(m_mutex);
    const EpochKey key{context.requestId, context.attemptEpoch, context.role,
                       context.inferenceEpoch, logits};
    if (blocks) {
      if (m_completeRecords >= MAX_COMPLETE_KV_CAPTURE_RECORDS || m_completeKeys.count(key))
        throw std::runtime_error("duplicate or excessive GGUF block record");
      const auto used = m_requestBytes.find(context.requestId);
      auto remaining = MAX_COMPLETE_KV_CAPTURE_BYTES - m_completeBytes;
      if (m_maxRequestBytes) {
        const auto charged = used == m_requestBytes.end() ? 0 : used->second;
        remaining = std::min(remaining, m_maxRequestBytes - charged);
      }
      const NativeJson document{{"schema", "ndnsf-di-gguf-provider-blocks-v1"},
                                {"provider", m_provider}, {"record", std::move(observation)}};
      const auto file = m_destination / (std::to_string(m_completeRecords) + ".ggcap");
      const auto bytes = blocks->publish(file, document, remaining);
      m_completeKeys.emplace(key, m_outputNames);
      m_requestBytes[context.requestId] += bytes;
      ++m_completeRecords;
      m_completeBytes += bytes;
      return;
    }
    if (m_captureComplete || !m_outputNames.empty()) {
      // Stateful child entries may observe disjoint tensors for the same epoch.
      batches.push_back(std::move(tensors));
      if (batches.size() > MAX_COMPLETE_KV_CAPTURE_RECORDS - m_completeRecords)
        throw std::runtime_error("complete qualification KV record bound exceeded");
      const auto found = m_completeKeys.find(key);
      if (found != m_completeKeys.end()) {
        for (const auto& name : names) {
          if (found->second.count(name))
            throw std::runtime_error("duplicate complete qualification KV tensor");
        }
      }
      auto& seen = m_completeKeys[key];
      for (auto& batch : batches) {
        std::set<std::string> batchNames;
        for (const auto& tensor : batch)
          batchNames.insert(tensor.at("inputName").get<std::string>());
        NativeJson document{{"schema", m_captureComplete ? "ndnsf-di-kv-complete-v1"
                                                        : "ndnsf-di-generation-samples-v1"},
          {"provider", m_provider}, {"record", observation}};
        document["record"][logits ? "logits" : "tensors"] = std::move(batch);
        // Encode each record once while retaining round-trip floating-point precision.
        const auto wire = document.dump();
        if (wire.size() > MAX_COMPLETE_KV_CAPTURE_BYTES - m_completeBytes)
          throw std::runtime_error("complete qualification KV directory byte bound exceeded");
        if (m_maxRequestBytes) {
          auto& requestBytes = m_requestBytes[context.requestId];
          if (wire.size() > m_maxRequestBytes - requestBytes)
            throw std::runtime_error("complete qualification KV per-request byte bound exceeded");
          requestBytes += wire.size();
        }
        detail::writePrivateCheckpointBytes(
          m_destination / (std::to_string(m_completeRecords) + ".json"), wire);
        seen.merge(batchNames);
        ++m_completeRecords;
        m_completeBytes += wire.size();
      }
      return;
    }
    if (m_keys.size() >= 64 || !m_keys.insert(key).second)
      throw std::runtime_error("qualification KV record bound or duplicate observation");
    observation["tensors"] = std::move(tensors);
    m_records.push_back(std::move(observation));
    const NativeJson document{{"schema", "ndnsf-di-kv-value-samples-v1"},
      {"provider", m_provider}, {"records", m_records}};
    if (nativeCanonicalJson(document).size() > 8 * 1024 * 1024)
      throw std::runtime_error("qualification KV file bound exceeded");
    nativeExportPrivateCheckpoint(m_destination, document);
  }

  static constexpr std::size_t MAX_GGUF_CAPTURE_ELEMENTS = 1U << 20;
  using EpochKey = std::tuple<std::string, std::uint64_t, std::string, std::uint64_t, bool>;

  const std::filesystem::path m_destination;
  const std::string m_provider;
  const bool m_captureComplete;
  const std::uint64_t m_maxRequestBytes;
  std::set<std::string> m_outputNames;
  std::mutex m_mutex;
  std::uint64_t m_completeBytes = 0;
  std::size_t m_completeRecords = 0;
  std::map<std::string, std::uint64_t> m_requestBytes;
  std::map<EpochKey, std::set<std::string>> m_completeKeys;
  NativeJson m_records = NativeJson::array();
  std::set<EpochKey> m_keys;
};

} // namespace ndnsf::di

#endif // NDNSF_EXAMPLES_ONNX_KV_STATE_PROBE_HPP
