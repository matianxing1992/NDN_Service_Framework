#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeObservedOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV4.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-io.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-admission.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/yolo/NativeYoloMergeRunner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeConversationWire.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-kv-restore.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-kv-restore-provider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-cancellation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/shared-model-source.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/FixedAssignmentWork.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeRequestOptionsTransport.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/collaboration-work-observer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalOnnxAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-whole-region-entry.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedProvider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModel.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/DistributedExecutionConsistency.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/DiTimelineTrace.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "local-pipeline-dependency-io.hpp"
#include "request-work-statistics.hpp"

#include "ndn-service-framework/utils.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/scope_exit.hpp>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <future>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace ndnsf::di {

namespace detail {

void
waitForRecoveryActivationUntil(std::uint64_t expiresAtMs,
  const std::function<std::uint64_t()>& now, const std::function<void()>& executionGuard,
  const std::function<bool()>& pollAndAccept)
{
  while (true) {
    executionGuard();
    if (now() >= expiresAtMs)
      throw std::runtime_error("KV_RECOVERY_ACTIVATION_TIMEOUT");
    if (pollAndAccept()) return;
  }
}

void
awaitExactReaders(std::chrono::steady_clock::time_point deadline,
                  const std::function<bool()>& current,
                  const std::function<bool()>& release)
{
  using Clock = std::chrono::steady_clock;
  while (Clock::now() < deadline && current()) {
    if (release()) {
      if (Clock::now() < deadline && current()) return;
      break;
    }
    std::this_thread::sleep_until(std::min(deadline, Clock::now() + std::chrono::milliseconds(5)));
  }
  throw std::runtime_error("DI_EXACT_RETENTION_AUTHORITY_EXPIRED");
}

} // namespace detail

namespace {
/** Joins before its borrowed Context; control receipt and execution drain are separate. */
void
settleExactPacketRetention(ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
                           const detail::NativeCancellationBinding& binding, bool terminal,
                           const std::function<bool()>& current)
{
  const auto* scope = detail::NATIVE_EXACT_RETENTION_SCOPE;
  const ndn::Name control(detail::NATIVE_EXACT_RETENTION_CONTROL);
  const auto publish = [&](const char* topic, const char* phase) {
    const auto wire = detail::nativeCancellationWire(binding, phase, scope);
    ctx.publish(scope, ndn::Name(topic), ndn::Buffer(wire.begin(), wire.end()));
  };
  ctx.allowData(scope, control);
  if (!current())
    throw std::runtime_error("DI_EXACT_RETENTION_AUTHORITY_EXPIRED");
  publish(detail::NATIVE_EXACT_RETENTION_READY, "ready");
  std::size_t inspected = 0;
  while (current()) {
    const auto records = ctx.waitFor(scope, control, inspected + 1, 50);
    if (records.size() > 64)
      throw std::runtime_error("DI_EXACT_RETENTION_CONTROL_BACKLOG");
    while (inspected < records.size()) {
      const auto& record = records[inspected++];
      if (record.producer == ctx.requesterName() && record.producerRole == "user-control-v1" &&
          record.sessionId == ctx.sessionId() && record.keyScope == scope &&
          record.topic == control && detail::nativeCancellationPhase(
            std::string(record.payload.begin(), record.payload.end()), binding, scope) == "release") {
        detail::awaitExactReaders(ctx.assignment().workDeadline, current,
          [&] { return ctx.tryReleaseExactPacketRetention(); });
        if (!terminal)
          publish(detail::NATIVE_EXACT_RETENTION_RELEASED, "released");
        logRuntimeEvidence("NDNSF_DI_EXACT_RETENTION_RELEASED requestId=" + ctx.sessionId() +
                           " role=" + binding.role);
        return;
      }
    }
  }
  throw std::runtime_error("DI_EXACT_RETENTION_CONTROL_TIMEOUT");
}

class NativeCancellationMonitor
{
public:
  NativeCancellationMonitor(
    ndn_service_framework::ServiceProvider::CollaborationContext& context,
    detail::NativeCancellationBinding binding, std::shared_ptr<std::mutex> commitMutex,
    std::shared_ptr<ProviderGroupCoordinator> groupCoordinator)
    : m_context(context)
    , m_binding(std::move(binding))
    , m_commitMutex(std::move(commitMutex))
    , m_groupCoordinator(std::move(groupCoordinator))
  {
    m_context.allowData(detail::NATIVE_CANCELLATION_SCOPE,
                        ndn::Name(detail::NATIVE_CANCELLATION_TOPIC));
    m_thread = std::thread([this] { watch(); });
  }

  ~NativeCancellationMonitor()
  {
    finish();
  }

  NativeCancellationMonitor(const NativeCancellationMonitor&) = delete;
  NativeCancellationMonitor& operator=(const NativeCancellationMonitor&) = delete;

  bool
  cancelled() const noexcept
  {
    return m_cancelled.load();
  }

  void
  finish() noexcept
  {
    if (m_finished) return;
    m_finished = true;
    m_stopping.store(true);
    if (m_thread.joinable()) m_thread.join();
    try { publish("drained"); }
    catch (...) { /* Missing proof remains unconfirmed at the requester. */ }
  }

private:
  void
  publish(const std::string& phase)
  {
    const auto wire = detail::nativeCancellationWire(m_binding, phase);
    m_context.publish(detail::NATIVE_CANCELLATION_SCOPE,
      ndn::Name(detail::NATIVE_CANCELLATION_PROOF_TOPIC), ndn::Buffer(wire.begin(), wire.end()));
  }

  void
  watch() noexcept
  {
    try {
      std::size_t inspected = 0;
      while (!m_stopping.load() &&
             std::chrono::steady_clock::now() < m_context.assignment().workDeadline) {
        const auto records = m_context.waitFor(detail::NATIVE_CANCELLATION_SCOPE,
          ndn::Name(detail::NATIVE_CANCELLATION_TOPIC), inspected + 1, 50);
        if (records.size() < inspected || records.size() - inspected > 64)
          throw std::runtime_error("DI_CANCELLATION_CONTROL_BACKLOG");
        while (inspected < records.size()) {
          const auto& record = records[inspected++];
          if (record.producer != m_context.requesterName() ||
              record.producerRole != "user-control-v1" ||
              record.sessionId != m_context.sessionId() ||
              record.keyScope != detail::NATIVE_CANCELLATION_SCOPE ||
              record.topic != ndn::Name(detail::NATIVE_CANCELLATION_TOPIC) ||
              detail::nativeCancellationPhase(
                std::string(record.payload.begin(), record.payload.end()), m_binding) != "cancel")
            continue;
          {
            std::lock_guard<std::mutex> lock(*m_commitMutex);
            m_cancelled.store(true);
            m_context.revokeCurrentWorkAuthority();
            // Dependency I/O already polls this invocation-owned terminal flag.
            // Interrupt its outstanding reads before acknowledging the fence.
            if (m_groupCoordinator) m_groupCoordinator->cancel("DI_EXECUTION_CANCELLED");
            // Core owns publisher fencing. Never access its private publisher
            // or write Context terminal state from this monitor thread.
            if (m_context.isStreamed() && !m_context.streamCancelled())
              throw std::runtime_error("DI_CANCELLATION_STREAM_NOT_FENCED");
          }
          publish("fenced");
          return;
        }
      }
    }
    catch (...) {
      std::lock_guard<std::mutex> lock(*m_commitMutex);
      m_context.revokeCurrentWorkAuthority();
      if (m_groupCoordinator) m_groupCoordinator->cancel("DI_CANCELLATION_MONITOR_FAILED");
      // No ACK is emitted on failure; the requester retains UNCONFIRMED.
    }
  }

private:
  ndn_service_framework::ServiceProvider::CollaborationContext& m_context;
  detail::NativeCancellationBinding m_binding;
  std::shared_ptr<std::mutex> m_commitMutex;
  std::shared_ptr<ProviderGroupCoordinator> m_groupCoordinator;
  std::atomic<bool> m_stopping{false};
  std::atomic<bool> m_cancelled{false};
  std::thread m_thread;
  bool m_finished = false;
};

struct RecoveryCancelPollState
{
  std::mutex mutex;
  std::size_t inspected = 0;
  bool cancelled = false;
};

struct DecodedNativeProviderAssignment
{
  std::map<std::string, std::string> fields;
  std::optional<NativeSelectionProjectionV3> projection;
};

DecodedNativeProviderAssignment
decodeNativeProviderAssignment(const ndn::Buffer& payload,
                               const std::string& selectedRole,
                               const NativeFixedRoleAssignmentV1* fixedAssignment = nullptr,
                               const NativeSelectionProjectionV3* validatedProjection = nullptr)
{
  DecodedNativeProviderAssignment decoded;
  auto& fields = decoded.fields;
  const std::string text(reinterpret_cast<const char*>(payload.data()),
                         payload.size());
  const auto first = text.find_first_not_of(" \t\r\n");
  if (first != std::string::npos && text[first] == '{') {
    const auto typedHeader = nativeParseJson(text, 64);
    boost::property_tree::ptree root;
    try {
      std::istringstream input(text);
      boost::property_tree::read_json(input, root);
    }
    catch (const boost::property_tree::json_parser::json_parser_error& exc) {
      throw std::invalid_argument(
        std::string("malformed V3 Selection projection: ") + exc.what());
    }
    const auto schema = root.get<std::string>("schema", "");
    const auto schemaVersion = root.get<int>("schema_version", 0);
    const bool referenced = (schema == "ndnsf-di-selection-invocation-v1" && schemaVersion == 1) ||
      (schema == "ndnsf-di-selection-invocation-v2" && schemaVersion == 2) ||
      (schema == "ndnsf-di-selection-invocation-v3" && schemaVersion == 3) ||
      (schema == "ndnsf-di-selection-invocation-v4" && schemaVersion == 4) ||
      (schema == "ndnsf-di-selection-invocation-v5" && schemaVersion == 5);
    if (!referenced && !((schema == "ndnsf-di-selection-v3" && schemaVersion == 3) ||
                         (schema == "ndnsf-di-selection-v4" && schemaVersion == 4) ||
                         (schema == NATIVE_TENSOR_SHARD_SELECTION_SCHEMA &&
                          schemaVersion == NATIVE_TENSOR_SHARD_SELECTION_VERSION))) {
      throw std::invalid_argument(
        "V3 Selection projection schema mismatch: schema=" + schema +
        " schema_version=" + std::to_string(schemaVersion));
    }
    NativeSelectionProjectionV3 projection;
    if (referenced && fixedAssignment) {
      std::istringstream input(text);
      projection = nativeSelectionInvocationV1FromJson(input, selectedRole, *fixedAssignment);
    }
    else if (referenced && validatedProjection) {
      const auto& checked = *validatedProjection;
      const bool automatic = schema == "ndnsf-di-selection-invocation-v4";
      if (automatic != checked.automaticShapeSeed.has_value())
        throw std::invalid_argument("validated invocation automatic version mismatch");
      if (automatic) {
        const auto& header = typedHeader;
        validateNativeSelectionInvocationBindingShapeV1(header);
        if (header.at("automatic_shape_seed") !=
              nativeAutomaticShapeSeedToJson(*checked.automaticShapeSeed) ||
            header.value("request_contract_digest", NativeJson{}) != checked.requestContractDigest)
          throw std::invalid_argument("validated invocation shape seed differs from its wire");
        validateNativeAutomaticSelectionBinding(checked);
      }
      if (root.get<std::string>("fixed_role_ref", "") != checked.fixedRoleReference ||
          checked.fixedRoleReference.empty() ||
          root.get<std::string>("provider", "") != checked.provider ||
          root.get<std::string>("request_id", "") != checked.requestId ||
          root.get<std::uint64_t>("attempt", 0) != checked.attempt ||
          root.get<std::string>("plan_core_digest", "") != checked.planCoreDigest ||
          root.get<std::string>("plan_digest", "") != checked.planDigest ||
          root.get<std::string>("security_policy_snapshot_digest", "") != checked.securityPolicySnapshotDigest ||
          root.get<std::string>("group_capability_v1", "") != checked.groupCapabilityV1 ||
          root.get<std::uint64_t>("deadline_ms", 0) != checked.deadlineMs ||
          checked.executionRole.roleId != selectedRole)
        throw std::invalid_argument("assignment fields differ from validated invocation");
      projection = checked;
    }
    else if (referenced) {
      throw std::invalid_argument("invocation requires cached role owner at ingress");
    }
    else {
      projection = detail::decodeNativeSelectionProjectionV3WithLegacyTree(text, root, selectedRole);
    }
    const auto assign = [&] (const char* outputName, const char* inputName) {
      const auto value = root.get_optional<std::string>(inputName);
      if (value && !value->empty()) {
        fields[outputName] = *value;
      }
    };
    assign("provider", "provider");
    assign("executionRequestId", "request_id");
    assign("planCoreDigest", "plan_core_digest");
    assign("executionPlanDigest", "plan_digest");
    assign("securityPolicySnapshotDigest",
           "security_policy_snapshot_digest");
    assign("groupCapabilityV1", "group_capability_v1");
    if (projection.plan.training)
      fields["trainingManifestAuthentication"] = "ecdsa-manifest";
    const auto attempt = root.get_optional<std::uint64_t>("attempt");
    if (attempt) {
      fields["executionAttemptEpoch"] = std::to_string(*attempt);
    }
    const auto deadline = root.get_optional<std::uint64_t>("deadline_ms");
    if (deadline) {
      fields["deadlineMs"] = std::to_string(*deadline);
    }

    const auto& selected = projection.selectedRoleContract();
    fields["role"] = selected.selectedRole;
    fields["backend"] = selected.backend;
    fields["artifactDigest"] = selected.artifactDigest;
    fields["fragmentDigest"] = selected.artifactDigest;
    fields["recipeDigest"] = selected.recipeDigest;
    fields["roleKind"] = selected.roleKind;
    fields["adapterId"] = selected.adapterId;
    fields["adapterVersion"] = selected.adapterVersion;
    fields["modelManifestDigest"] = selected.modelManifestDigest;
    fields["artifactProfileDigest"] = selected.artifactProfileDigest;
    fields["protectionEpoch"] = selected.protectionEpoch;
    if (projection.hasGrantBinding) {
      fields["grantName"] = projection.grantName;
      fields["grantDigest"] = projection.grantDigest;
    }
    fields["graphDigest"] = selected.graphDigest;
    fields["canonicalInitializerDigest"] = selected.canonicalInitializerDigest;
    fields["adapterDescriptorDigest"] = selected.adapterDescriptorDigest;
    fields["assemblerDescriptorDigest"] = selected.assemblerDescriptorDigest;
    fields["backendAbi"] = selected.backendAbi;
    fields["precision"] = selected.precision;
    fields["quantization"] = selected.quantization;
    fields["layout"] = selected.layout;
    fields["padding"] = selected.padding;
    fields["maxSourceBytes"] = std::to_string(selected.maxSourceBytes);
    fields["maxAssembledBytes"] = std::to_string(selected.maxAssembledBytes);
    fields["maxNodes"] = std::to_string(selected.maxNodes);
    fields["rank"] = std::to_string(selected.rank);
    if (selected.deviceSet.size() == 1) {
      fields["device"] = selected.deviceSet.front();
    }
    else if (projection.deviceBinding.mode == "CPU") {
      fields["device"] = "cpu:0";
    }

    // A DATA_V1 Selection may also carry execution-lease and activation
    // bindings. These are scoped to the projection's single local role. Do
    // not fall back to the legacy semicolon assignment for this path.
    if (const auto executionBindings =
          root.get_child_optional("execution_bindings")) {
        const auto& bindingRole = selected.selectedRole;
        const boost::property_tree::ptree* binding = nullptr;
        for (const auto& item : *executionBindings) {
          if (item.first == bindingRole) {
            if (binding != nullptr) {
              throw std::invalid_argument(
                "V3 Selection projection contains duplicate execution binding");
            }
            binding = &item.second;
          }
        }
        if (binding == nullptr) {
          throw std::invalid_argument(
            "V3 Selection projection is missing current execution binding");
        }
        const auto assignBinding = [&] (const char* outputName,
                                        const char* inputName) {
          const auto value = binding->get_optional<std::string>(inputName);
          if (value && !value->empty()) {
            fields[outputName] = *value;
          }
        };
        assignBinding("executionProviderBootId", "provider_boot_id");
        assignBinding("executionLeaseId", "lease_id");
        assignBinding("executionLeaseEpoch", "lease_epoch");
        assignBinding("executionLeasePlanDigest", "lease_plan_digest");
        assignBinding("executionLeaseBindingProof", "lease_binding_proof");
        assignBinding("executionLeaseProviderRoleCount",
                      "lease_provider_role_count");
        assignBinding("executionActivationDigest", "activation_digest");
        assignBinding("executionActivationMembers", "activation_members");
        assignBinding("executionActivationLocalMember",
                      "activation_local_member");
        assignBinding("executionFencingToken", "fencing_token");
    }
    decoded.projection = std::move(projection);
    return decoded;
  }

  std::size_t pos = 0;
  while (pos < text.size()) {
    const auto eq = text.find('=', pos);
    if (eq == std::string::npos) {
      break;
    }
    const auto end = text.find(';', eq + 1);
    fields[text.substr(pos, eq - pos)] =
      text.substr(eq + 1, (end == std::string::npos ? text.size() : end) - eq - 1);
    if (end == std::string::npos) {
      break;
    }
    pos = end + 1;
  }
  return decoded;
}
} // namespace

std::map<std::string, std::string>
parseNativeProviderAssignmentFields(const ndn::Buffer& payload,
                                    const std::string& selectedRole,
                                    const NativeSelectionProjectionV3* validatedProjection)
{
  return decodeNativeProviderAssignment(payload, selectedRole, nullptr, validatedProjection).fields;
}

bool
nativeRequestContractDigestMatches(const std::string& expectedDigest,
                                   const ndn::Buffer& requestPayload)
{
  if (expectedDigest.size() != 71 ||
      expectedDigest.compare(0, 7, "sha256:") != 0 ||
      !std::all_of(expectedDigest.begin() + 7, expectedDigest.end(),
                   [] (unsigned char value) {
                     return (value >= '0' && value <= '9') ||
                            (value >= 'a' && value <= 'f');
                   })) {
    return false;
  }
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
  SHA256(requestPayload.data(), requestPayload.size(), digest.data());
  std::ostringstream actual;
  actual << "sha256:" << std::hex << std::setfill('0');
  for (const auto byte : digest) {
    actual << std::setw(2) << static_cast<unsigned int>(byte);
  }
  return expectedDigest == actual.str();
}

ndn::Buffer
decodeInlineBytes(const std::string& encoded)
{
  if (encoded.empty()) return {};
  if (encoded.size() % 4 != 0 || encoded.size() > INT_MAX)
    throw std::invalid_argument("invalid DI inline base64 length");
  ndn::Buffer decoded(3 * (encoded.size() / 4));
  const auto size = EVP_DecodeBlock(decoded.data(),
    reinterpret_cast<const unsigned char*>(encoded.data()), static_cast<int>(encoded.size()));
  const auto padding = (encoded.back() == '=') + (encoded[encoded.size() - 2] == '=');
  if (size < padding) throw std::invalid_argument("invalid DI inline base64");
  decoded.resize(size - padding);
  return decoded;
}

bool
nativeGenerationIdMatchesStreamOptions(
  const std::string& generationId,
  const ndn_service_framework::StreamGenerationId& expected)
{
  if (generationId.size() != expected.size() * 2) {
    return false;
  }
  static constexpr char digits[] = "0123456789abcdef";
  for (std::size_t index = 0; index < expected.size(); ++index) {
    const auto byte = expected[index];
    if (generationId[index * 2] != digits[(byte >> 4) & 0x0F] ||
        generationId[index * 2 + 1] != digits[byte & 0x0F]) {
      return false;
    }
  }
  return true;
}

namespace {

std::string
executionControlScope(const ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
                      const std::string& activationDigest)
{
  if (activationDigest.empty()) {
    return {};
  }
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"requester", ctx.requesterName().toUri()}, {"service", ctx.assignment().service.toUri()},
    {"provider", ctx.localProvider().toUri()}, {"activation", activationDigest},
  }));
}

NativeProviderExecutionBindingResult
validateExecutionBinding(
  const std::map<std::string, std::string>& fields,
  const std::string& expectedProviderBootId,
  const std::string& expectedPlanDigest,
  ExecutionAttemptAuthority& authority,
  std::string controlScope)
{
  NativeProviderExecutionBindingResult result;
  result.attempt.requestId = nativeProviderFieldValue(
    fields, {"executionRequestId"});
  const auto epochText = nativeProviderFieldValue(
    fields, {"executionAttemptEpoch"});
  const auto providerBootId = nativeProviderFieldValue(
    fields, {"executionProviderBootId"});
  const auto planDigest = nativeProviderFieldValue(
    fields, {"executionPlanDigest", "executionLeasePlanDigest"});
  if (result.attempt.requestId.empty() || epochText.empty()) {
    result.reason = "DI_ATTEMPT_BINDING_MISSING";
    return result;
  }
  try {
    std::size_t consumed = 0;
    result.attempt.attemptEpoch = std::stoull(epochText, &consumed);
    if (consumed != epochText.size()) {
      throw std::invalid_argument("trailing epoch text");
    }
    result.attempt.validate();
  }
  catch (const std::exception&) {
    result.reason = "DI_ATTEMPT_EPOCH_INVALID";
    return result;
  }
  if (expectedProviderBootId.empty() || providerBootId != expectedProviderBootId) {
    result.reason = "DI_PROVIDER_BOOT_MISMATCH";
    return result;
  }
  if (expectedPlanDigest.empty() || planDigest != expectedPlanDigest) {
    result.reason = "DI_PLAN_BINDING_MISMATCH";
    return result;
  }
  const auto admission = authority.admit(result.attempt, std::move(controlScope));
  if (admission != ExecutionAttemptAdmission::Accepted) {
    result.reason = std::string("DI_ATTEMPT_") + toString(admission);
    return result;
  }
  result.status = true;
  result.reason = "OK";
  return result;
}

NativeProviderExecutionControlResult
applyExecutionControl(
  const std::map<std::string, std::string>& fields,
  ExecutionAttemptAuthority& authority,
  const ndn_service_framework::ServiceProvider::CollaborationContext* context,
  const std::string& wire)
{
  NativeProviderExecutionControlResult result;
  const auto schema = nativeProviderFieldValue(fields, {"schema"});
  if (schema != "ndnsf-di-execution-control-v2" &&
      schema != "ndnsf-di-execution-control-v1") {
    return result;
  }
  result.recognized = true;
  if (schema == "ndnsf-di-execution-control-v1") {
    logRuntimeInfo(
      "NDNSF_DI_LEGACY_IMPORT kind=execution-control-v1 count=1");
  }
  const auto operation = nativeProviderFieldValue(fields, {"operation"});
  result.attempt.requestId = nativeProviderFieldValue(fields, {"requestId"});
  try {
    const auto epoch = nativeProviderFieldValue(fields, {"attemptEpoch"});
    std::size_t consumed = 0;
    result.attempt.attemptEpoch = std::stoull(epoch, &consumed);
    if (consumed != epoch.size() || std::to_string(result.attempt.attemptEpoch) != epoch) {
      throw std::invalid_argument("invalid control attempt epoch");
    }
    result.attempt.validate();
    if (schema == "ndnsf-di-execution-control-v2") {
      const auto activation = nativeProviderFieldValue(fields, {"activationDigest"});
      const auto cancellationId = nativeProviderFieldValue(fields, {"cancellationId"});
      if (operation != "CANCEL" || !context || cancellationId.empty() ||
          nativeProviderFieldValue(fields, {"requesterIdentity"}) !=
            context->requesterName().toUri() ||
          nativeProviderFieldValue(fields, {"providerName"}) != context->localProvider().toUri() ||
          nativeProviderFieldValue(fields, {"providerRole"}) != context->role()) {
        result.reason = "CONTROL_BINDING_INVALID";
        return result;
      }
      result.status = authority.cancel(
        result.attempt, executionControlScope(*context, activation), nativePlanningDigest(wire));
      result.reason = result.status ? "CANCELLED" : "CANCEL_REJECTED";
      return result;
    }
    if (operation == "CANCEL") {
      result.status = authority.cancel(result.attempt, {}, {});
      result.reason = result.status ? "CANCELLED" : "CANCEL_REJECTED";
      return result;
    }
    if (operation == "SUPERSEDE") {
      const auto nextEpoch = std::stoull(nativeProviderFieldValue(
        fields, {"supersededByAttemptEpoch"}));
      result.status = authority.supersedeLegacy(result.attempt, nextEpoch);
      result.reason = result.status ? "SUPERSEDED" : "SUPERSEDE_REJECTED";
      return result;
    }
    result.reason = "CONTROL_OPERATION_UNSUPPORTED";
  }
  catch (const std::exception&) {
    result.reason = "CONTROL_BINDING_INVALID";
  }
  return result;
}

} // namespace

NativeProviderExecutionBindingResult
validateNativeProviderExecutionBinding(
  const std::map<std::string, std::string>& fields,
  const std::string& expectedProviderBootId,
  const std::string& expectedPlanDigest,
  ExecutionAttemptAuthority& authority)
{
  return validateExecutionBinding(fields, expectedProviderBootId, expectedPlanDigest, authority, {});
}

NativeProviderExecutionControlResult
applyNativeProviderExecutionControl(const std::map<std::string, std::string>& fields,
                                    ExecutionAttemptAuthority& authority)
{
  return applyExecutionControl(fields, authority, nullptr, {});
}

namespace {

struct LocalGenerationStateNames
{
  std::vector<std::string> inputs;
  std::vector<std::string> outputs;
};

LocalGenerationStateNames
localGenerationStateNames(const NativeSelectionProjectionV3& projection)
{
  if (projection.automaticShapeSeed) {
    auto value = automaticOnnxIoContractForProjection(projection);
    return {std::move(value.io.stateInputNames), std::move(value.io.stateOutputNames)};
  }
  const auto contains = [] (const auto& tensors, const std::string& name) {
    return std::any_of(tensors.begin(), tensors.end(),
                       [&name] (const auto& tensor) {
                         return tensor.name == name;
                       });
  };
  const auto& assembly = projection.assemblyContract();
  LocalGenerationStateNames result;
  for (const auto& name : projection.generationContract.stateInputNames) {
    if (contains(assembly.expectedInputs, name)) {
      result.inputs.push_back(name);
    }
  }
  for (const auto& name : projection.generationContract.stateOutputNames) {
    if (contains(assembly.expectedOutputs, name)) {
      result.outputs.push_back(name);
    }
  }
  if (!assembly.ggufMaterialIndexDigest.empty()) {
    const auto [input, output] = deepseek::ggufPipelineStatePorts(assembly.layerBegin);
    const auto pairs = parseNativeStateSuccessorMap(projection.generationContract.stateSuccessorMap);
    if (result.inputs != std::vector<std::string>{input.name} ||
        result.outputs != std::vector<std::string>{output.name} ||
        std::find(pairs.begin(), pairs.end(), std::make_pair(input.name, output.name)) ==
          pairs.end()) {
      throw std::invalid_argument("DI_GGUF_GENERATION_STATE_BINDING");
    }
  }
  if (result.inputs.size() != result.outputs.size() ||
      (result.inputs.empty() && (projection.dataflow.terminalResponseOwner ||
        !nativeCanonicalOnnxUsesRemoteGenerationLineage(projection.plan,
                                                       projection.assemblyContract())))) {
    throw std::invalid_argument(
      "authenticated generation state contract does not match local role");
  }
  return result;
}

std::vector<uint8_t>
bufferToVector(const ndn::Buffer& buffer)
{
  return std::vector<uint8_t>(buffer.begin(), buffer.end());
}

double
durationMs(std::chrono::steady_clock::time_point start,
           std::chrono::steady_clock::time_point end)
{
  return std::chrono::duration<double, std::milli>(end - start).count();
}

long long
epochMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
}

struct ConversationPromotionControl
{
  std::string action;
  std::string conversationId;
  std::uint64_t parentContextEpoch = 0;
  std::uint64_t successorContextEpoch = 0;
  std::string serviceName;
  std::string planRoleMapDigest;
  std::string roleName;
  std::string receiptDigest;
  std::string checkpointDigest;
  std::uint64_t expiresAtMs = 0;
};

ConversationPromotionControl
parseConversationPromotionControl(const ndn::Buffer& payload)
{
  const std::string text(reinterpret_cast<const char*>(payload.data()),
                         payload.size());
  boost::property_tree::ptree root;
  try {
    std::istringstream input(text);
    boost::property_tree::read_json(input, root);
  }
  catch (const std::exception& exc) {
    throw std::invalid_argument(
      std::string("malformed conversation promotion control: ") + exc.what());
  }
  static const std::set<std::string> allowedFields = {
    "schema", "action", "conversationId", "parentContextEpoch",
    "successorContextEpoch", "serviceName", "planRoleMapDigest",
    "roleName", "receiptDigest", "checkpointDigest", "expiresAtMs",
  };
  std::set<std::string> seenFields;
  for (const auto& field : root) {
    if (!allowedFields.count(field.first) ||
        !seenFields.insert(field.first).second) {
      throw std::invalid_argument(
        "conversation promotion control contains unknown or duplicate fields");
    }
  }
  if (seenFields.size() != allowedFields.size()) {
    throw std::invalid_argument(
      "conversation promotion control is missing required fields");
  }
  if (root.get<std::string>("schema", "") !=
        "ndnsf-di-conversation-promotion-control-v1") {
    throw std::invalid_argument("conversation promotion control schema mismatch");
  }
  ConversationPromotionControl control;
  control.action = root.get<std::string>("action", "");
  control.conversationId = root.get<std::string>("conversationId", "");
  control.parentContextEpoch = root.get<std::uint64_t>("parentContextEpoch", 0);
  control.successorContextEpoch = root.get<std::uint64_t>("successorContextEpoch", 0);
  control.serviceName = root.get<std::string>("serviceName", "");
  control.planRoleMapDigest = root.get<std::string>("planRoleMapDigest", "");
  control.roleName = root.get<std::string>("roleName", "");
  control.receiptDigest = root.get<std::string>("receiptDigest", "");
  control.checkpointDigest = root.get<std::string>("checkpointDigest", "");
  control.expiresAtMs = root.get<std::uint64_t>("expiresAtMs", 0);
  if (control.action != "COMMIT" && control.action != "ROLLBACK" && control.action != "FINALIZE") {
    throw std::invalid_argument("conversation promotion control action is invalid");
  }
  if (control.conversationId.empty() || control.conversationId.find('/') !=
        std::string::npos || control.successorContextEpoch !=
        control.parentContextEpoch + 1 || control.serviceName.empty() ||
      control.serviceName.front() != '/' || control.roleName.empty() ||
      control.expiresAtMs == 0) {
    throw std::invalid_argument("conversation promotion control identity is incomplete");
  }
  using decode_state_identity_detail::requireDigest;
  requireDigest(control.planRoleMapDigest, "conversation control plan-role map");
  requireDigest(control.receiptDigest, "conversation control receipt");
  requireDigest(control.checkpointDigest, "conversation control checkpoint");
  return control;
}

long long
approxEpochMs(std::chrono::steady_clock::time_point baseSteady,
              long long baseEpochMs,
              std::chrono::steady_clock::time_point point)
{
  return baseEpochMs + static_cast<long long>(durationMs(baseSteady, point));
}

std::string
plannedNameOrFalse(const std::string& plannedDataName)
{
  return plannedDataName.empty() ? "false" : plannedDataName;
}

std::string
plannedSegmentOrFalse(const std::vector<std::string>& plannedSegmentNames,
                      bool last = false)
{
  if (plannedSegmentNames.empty()) {
    return "false";
  }
  return last ? plannedSegmentNames.back() : plannedSegmentNames.front();
}

void
appendStageTransferObservation(std::ostringstream& record,
                               const std::shared_ptr<StageTransferObservation>& observation)
{
  if (!observation) {
    record << " stage_edge=unknown"
           << " stage_phase=unknown"
           << " stage_direction=unknown"
           << " stage_identity=unknown"
           << " actual_data_name=unknown"
           << " lineage_present=unknown"
           << " tensor_bytes=unknown"
           << " tensor_names=unknown"
           << " encoded_payload_bytes=unknown"
           << " transport_payload_bytes=unknown"
           << " metadata_bytes=unknown"
           << " wire_bytes=unknown"
           << " interest_count=unknown"
           << " retry_count=unknown"
           << " local_copy_bytes=unknown"
           << " transport_local_copy_bytes=unknown";
    return;
  }
  const auto optionalSize = [] (const auto& value) {
    return value ? std::to_string(*value) : std::string("unknown");
  };
  std::string tensorNames;
  for (const auto& name : observation->tensorNames) {
    if (!tensorNames.empty()) {
      tensorNames += ",";
    }
    tensorNames += name;
  }
  record << " stage_edge=" << observation->edgeScope
         << " stage_phase=" << observation->phase
         << " stage_direction=" << observation->direction
         << " stage_identity=" << observation->identity
         << " actual_data_name="
         << (observation->actualDataName.empty() ? "unknown" : observation->actualDataName)
         << " lineage_present=" << (observation->lineagePresent ? "true" : "false")
         << " tensor_bytes=" << observation->tensorBytes
         << " tensor_count=" << observation->tensorNames.size()
         << " tensor_names=" << (tensorNames.empty() ? "none" : tensorNames)
         << " encoded_payload_bytes=" << observation->encodedPayloadBytes
         << " transport_payload_bytes="
         << optionalSize(observation->transportPayloadBytes)
         << " metadata_bytes=" << optionalSize(observation->metadataBytes)
         << " wire_bytes=" << optionalSize(observation->wireBytes)
         << " interest_count=" << optionalSize(observation->interestCount)
         << " retry_count=" << optionalSize(observation->retryCount)
         << " local_copy_bytes=" << optionalSize(observation->localCopyBytes)
         << " transport_local_copy_bytes="
         << optionalSize(observation->transportLocalCopyBytes);
}

bool
runtimeTimingEnabled()
{
  const char* value = std::getenv("NDNSF_DI_RUNTIME_TIMING");
  if (value == nullptr) {
    return false;
  }
  const std::string text(value);
  return !(text.empty() || text == "0" || text == "false" || text == "FALSE" ||
           text == "off" || text == "OFF");
}

bool
nativeTraceEnabled()
{
  return runtimeTimingEnabled() || std::getenv("NDNSF_COLLAB_ASSIGNMENT_FETCH_TRACE") != nullptr;
}

void
logProviderStageMarker(const char* stage,
                       const std::string& requestId,
                       const std::string& provider,
                       const std::string& role,
                       const std::string& planDigest,
                       const char* status = "observed",
                       const std::string& reason = {},
                       const std::string& attemptEpoch = {},
                       const std::string& preparationId = {})
{
  std::ostringstream record;
  record << "NDNSF_DI_PROVIDER_STAGE"
         << " stage=" << stage
         << " status=" << status
         << " requestId=" << requestId
         << " provider=" << provider
         << " role=" << role
         << " planDigest=" << planDigest
         << " attemptEpoch=" << attemptEpoch
         << " steady_us=" << std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now().time_since_epoch()).count();
  if (!reason.empty()) {
    record << " reason=" << reason;
  }
  if (!preparationId.empty()) {
    record << " preparationId=" << preparationId;
  }
  logRuntimeEvidence(record.str());
}

void
logProviderBoundaryStdout(const char* stage,
                          const std::string& requestId,
                          const std::string& provider,
                          const std::string& role)
{
  std::ostringstream record;
  record << "NDNSF_DI_PROVIDER_BOUNDARY"
            << " stage=" << stage
            << " requestId=" << requestId
            << " provider=" << provider
            << " role=" << role;
  logRuntimeEvidence(record.str());
}

std::string
metadataValue(const NativeModelRunnerSpec& spec,
              std::initializer_list<const char*> names)
{
  for (const auto* name : names) {
    const auto found = spec.metadata.find(name);
    if (found != spec.metadata.end()) {
      return found->second;
    }
  }
  return "";
}

std::string
fragmentDigestFor(const NativeModelRunnerSpec& spec)
{
  auto digest = metadataValue(
    spec,
    {"fragmentDigest", "fragment_digest", "sha256", "digest"});
  if (!digest.empty()) {
    return digest;
  }
  return spec.role.empty() ? "unknown" : "role:" + spec.role;
}

std::string
loadedResidencyFor(const NativeModelRunnerSpec& spec)
{
  auto device = metadataValue(
    spec,
    {"device", "runtimeDevice", "runtime_device", "executionProvider", "execution_provider"});
  std::transform(device.begin(), device.end(), device.begin(), [] (unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  if (device.find("cuda") != std::string::npos ||
      device.find("gpu") != std::string::npos) {
    return "GPU_LOADED";
  }
  return "CPU_RESIDENT";
}

void
logFragmentInventoryEvent(const char* event,
                          const NativeModelRunnerSpec& spec,
                          const std::string& provider = "")
{
  if (!nativeTraceEnabled()) {
    return;
  }
  std::ostringstream record;
  record << "NDNSF_DI_FRAGMENT_INVENTORY"
         << " event=" << event
         << " provider=" << (provider.empty() ? "unknown" : provider)
         << " role=" << spec.role
         << " fragmentDigest=" << fragmentDigestFor(spec)
         << " backend=" << (spec.backend.empty() ? "unknown" : spec.backend)
         << " path=" << (spec.path.empty() ? "none" : spec.path)
         << " residency="
         << (std::string(event) == "EVICTED" ||
             std::string(event) == "DISK_RESIDENT" ? "DISK_RESIDENT" : loadedResidencyFor(spec))
         << " epoch_ms=" << epochMs();
  logRuntimeInfo(record.str());
}

const NativeModelRunnerSpec*
runnerSpecForRole(const std::vector<NativeModelRunnerSpec>& specs,
                  const std::string& role)
{
  const auto found = std::find_if(specs.begin(), specs.end(),
                                  [&role] (const NativeModelRunnerSpec& spec) {
                                    return spec.role == role;
                                  });
  return found == specs.end() ? nullptr : &*found;
}

int
boundedProviderTimeoutMs(int configured)
{
  return std::max(50, configured);
}

int
collaborationFetchTimeoutMs(int configured)
{
  const char* value = std::getenv("NDNSF_COLLAB_LARGE_INTEREST_LIFETIME_MS");
  if (value == nullptr || std::string(value).empty()) {
    return boundedProviderTimeoutMs(configured);
  }
  char* end = nullptr;
  const long parsed = std::strtol(value, &end, 10);
  if (end == value || parsed <= 0) {
    return boundedProviderTimeoutMs(configured);
  }
  return static_cast<int>(std::max<long>(50, parsed));
}

NativeProviderTimeoutBudget
makeNativeProviderTimeoutBudget(const NativeProviderHandlerConfig& config)
{
  // The deployment override applies to the collaboration data-plane fetch;
  // the configured sources remain separate so a large model fetch budget
  // cannot silently extend readiness or conversation control deadlines.
  return {
    collaborationFetchTimeoutMs(config.dependencyFetchTimeoutMs),
    boundedProviderTimeoutMs(config.fetchTimeoutMs),
    boundedProviderTimeoutMs(config.fetchTimeoutMs),
  };
}

bool
isLocalPipelineDispatch(const ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
                        const NativeSelectionProjectionV3& projection)
{
  const auto& dispatch = ctx.assignment().localDispatchRoles;
  const auto& plan = projection.plan;
  if (!dispatch || dispatch->size() != 2 || plan.roles.size() != 2 ||
      !projection.generationContract.enabled || !projection.dataflow.endpointRange ||
      plan.tensorDegree != 1 || plan.executionPolicy != "DATA_DRIVEN_V2")
    return false;
  auto roles = plan.roles;
  std::sort(roles.begin(), roles.end());
  if (roles != *dispatch) return false;

  const NativeDependencySpec* activation = nullptr;
  const NativeDependencySpec* feedback = nullptr;
  for (const auto& dependency : plan.dependencies) {
    if (dependency.producers.size() != 1 || dependency.consumers.size() != 1) return false;
    if (dependency.operationKind == "TOKEN_FEEDBACK" &&
        dependency.producers == dependency.consumers)
      continue;
    if (!dependency.redistributions.empty()) return false;
    if (dependency.operationKind == "ACTIVATION" || dependency.operationKind == "PIPELINE") {
      if (activation != nullptr) return false;
      activation = &dependency;
    }
    else if (dependency.operationKind == "TOKEN_FEEDBACK") {
      if (feedback != nullptr) return false;
      feedback = &dependency;
    }
    else {
      return false;
    }
  }
  return activation && feedback && activation->producers != activation->consumers &&
         activation->producers == feedback->consumers && activation->consumers == feedback->producers;
}

class NativeProviderHandlerState
{
public:
  explicit NativeProviderHandlerState(const NativeProviderHandlerConfig& config)
    : plan(config.plan)
    , baseAssignment(config.assignment)
    , runnerSpecs(config.runnerSpecs)
    , runnerFactory(config.runnerFactory)
    , localProviderName(config.localProviderName)
    // Preserve the runtime's existing byte/entry capacities; only the explicit
    // per-host conversation TTL differs from its default construction.
    , runtime(config.workerCount, config.workerQueueCapacity,
              512ULL * 1024ULL * 1024ULL, 128,
              512ULL * 1024ULL * 1024ULL, 128,
              512ULL * 1024ULL * 1024ULL, 128,
              config.conversationRetentionMs, config.useApplicationRoleExecutor)
    , executionLeaseTable(config.executionLeaseTable)
    , executionLeaseCleanupIntervalMs(config.executionLeaseCleanupIntervalMs)
  {
    if (!runnerFactory) {
      throw std::invalid_argument(
        "NativeProviderHandlerState requires NativeModelRunnerFactory");
    }
    if (config.runnerPreparationFactory && !config.localProviderName.empty() &&
        !config.providerBootId.empty()) {
      runtime.bindConversationStateProvider(config.localProviderName, config.providerBootId, 1);
    }
    if (!config.runnerPreparationFactory) {
      for (auto& spec : runnerSpecs) {
        spec.onnxCpuThreads = config.onnxCpuThreads;
        logFragmentInventoryEvent("DISK_RESIDENT", spec, localProviderName);
        auto runner = runnerFactory->create(spec);
        if (auto evidence = runner->executionEvidenceSnapshot()) {
          executionEvidence.push_back(std::move(*evidence));
        }
        runtime.registerRunner(spec, std::move(runner));
        logFragmentInventoryEvent(loadedResidencyFor(spec).c_str(), spec, localProviderName);
      }
    }
    if (executionLeaseTable != nullptr && executionLeaseCleanupIntervalMs > 0) {
      executionLeaseCleanupThread = std::thread([this] {
        std::unique_lock<std::mutex> lock(executionLeaseCleanupMutex);
        const auto interval = std::chrono::milliseconds(
          executionLeaseCleanupIntervalMs);
        while (!executionLeaseCleanupStop) {
          if (executionLeaseCleanupCondition.wait_for(
                lock, interval, [this] { return executionLeaseCleanupStop; })) {
            break;
          }
          lock.unlock();
          const auto now = static_cast<uint64_t>(
            std::max<long long>(0, epochMs()));
          executionLeaseTable->cleanupExpired(now);
          {
            std::lock_guard<std::mutex> completedLock(executionLeaseMutex);
            for (auto it = leaseProgress.begin(); it != leaseProgress.end();) {
              if (it->second.deadline <= now) it = leaseProgress.erase(it);
              else ++it;
            }
          }
          lock.lock();
        }
      });
    }
  }

  bool roleExecutorBound = false;

  ~NativeProviderHandlerState()
  {
    {
      std::lock_guard<std::mutex> lock(executionLeaseCleanupMutex);
      executionLeaseCleanupStop = true;
    }
    executionLeaseCleanupCondition.notify_all();
    if (executionLeaseCleanupThread.joinable()) {
      executionLeaseCleanupThread.join();
    }
    if (executionLeaseTable != nullptr) {
      const auto now = static_cast<uint64_t>(
        std::max<long long>(0, epochMs()));
      executionLeaseTable->cleanupExpired(now);
    }
    if (!runnerSpecs.empty()) {
      for (const auto& spec : runnerSpecs) {
        logFragmentInventoryEvent("EVICTED", spec, localProviderName);
      }
    }
  }

  std::shared_ptr<LocalDependencyAttempt>
  localDependencyAttempt(const std::shared_ptr<const std::vector<std::string>>& dispatch,
                         const std::string& identity, std::size_t slots, std::size_t bytes)
  {
    std::lock_guard<std::mutex> lock(localDependencyMutex);
    for (auto it = localDependencies.begin(); it != localDependencies.end();) {
      if (it->first.expired()) it = localDependencies.erase(it);
      else ++it;
    }
    const auto existing = localDependencies.find(dispatch);
    if (existing != localDependencies.end()) return existing->second;
    if (localDependencies.size() >= 128)
      throw std::length_error("DI_LOCAL_DEPENDENCY_ATTEMPT_CAPACITY");
    auto attempt = std::make_shared<LocalDependencyAttempt>(identity, slots, bytes);
    localDependencies.emplace(dispatch, attempt);
    return attempt;
  }

  ndn_service_framework::ExecutionLeaseResult
  activateSharedExecutionLease(
    const std::string& leaseId, const std::string& providerEpoch,
    const ndn_service_framework::ExecutionLeaseBinding& binding,
    const std::string& activationKey, std::uint64_t now, std::uint64_t proposedDeadline)
  {
    std::lock_guard<std::mutex> lock(executionLeaseMutex);
    const auto existing = leaseProgress.find(leaseId);
    // All selected local roles activate the same authenticated reservation. The
    // first successful activation fixes the proposal used by Core's replay check.
    const auto activationDeadline = existing == leaseProgress.end() ?
      proposedDeadline : existing->second.activationDeadline;
    auto result = executionLeaseTable->validateAndActivate(
      leaseId, providerEpoch, binding, activationKey, now, activationDeadline);
    if (result.status && existing == leaseProgress.end()) {
      leaseProgress.emplace(leaseId, LeaseProgress{
        {}, result.lease.executionDeadlineMs, activationDeadline});
    }
    return result;
  }

  void
  completeExecutionLease(
    const std::string& leaseId,
    const std::string& providerEpoch,
    const std::string& requesterName,
    const std::string& role,
    std::size_t expectedRoles,
    std::uint64_t deadline,
    bool completedLocalPlan)
  {
    if (!executionLeaseTable || leaseId.empty()) {
      return;
    }
    bool shouldRelease = false;
    {
      std::lock_guard<std::mutex> lock(executionLeaseMutex);
      auto& completed = leaseProgress[leaseId];
      completed.deadline = deadline;
      completed.roles.insert(role);
      shouldRelease = completedLocalPlan ||
        completed.roles.size() >= std::max<std::size_t>(1, expectedRoles);
      if (shouldRelease) {
        leaseProgress.erase(leaseId);
      }
    }
    if (shouldRelease) {
      const auto now = static_cast<uint64_t>(std::max<long long>(0, epochMs()));
      executionLeaseTable->release(leaseId,
                     providerEpoch,
                     requesterName,
                     "provider-complete:" + leaseId,
                     now);
    }
  }

  std::shared_ptr<ndn_service_framework::BoundedWorkerPool>
  getDependencyReadyWorkers(std::size_t capacity)
  {
    std::call_once(dependencyReadyWorkersOnce, [&] {
      auto pool = std::make_shared<ndn_service_framework::BoundedWorkerPool>(
        "DI Provider dependency processing", capacity);
      pool->setThreadCount(1);
      dependencyReadyWorkers = std::move(pool);
    });
    return dependencyReadyWorkers;
  }

  NativeExecutionPlan plan;
  NativeFixedRoleAssignmentCache fixedRoleAssignments;
  NativeProviderAssignment baseAssignment;
  std::vector<NativeModelRunnerSpec> runnerSpecs;
  std::shared_ptr<NativeModelRunnerFactory> runnerFactory;
  std::string localProviderName;
  std::once_flag dependencyReadyWorkersOnce;
  std::shared_ptr<ndn_service_framework::BoundedWorkerPool> dependencyReadyWorkers;
  NativeProviderRuntime runtime;
  std::atomic<std::uint64_t> saveBatchRowExportAttempts{0};
  std::shared_ptr<ndn_service_framework::ProviderExecutionLeaseTable> executionLeaseTable;
  uint64_t executionLeaseCleanupIntervalMs = 0;
  std::mutex executionLeaseCleanupMutex;
  std::condition_variable executionLeaseCleanupCondition;
  bool executionLeaseCleanupStop = false;
  std::thread executionLeaseCleanupThread;
  std::vector<ExecutionEvidence> executionEvidence;
  struct LeaseProgress
  {
    std::set<std::string> roles;
    std::uint64_t deadline = 0;
    std::uint64_t activationDeadline = 0;
  };
  std::mutex executionLeaseMutex;
  std::map<std::string, LeaseProgress> leaseProgress;
  ExecutionAttemptAuthority attemptAuthority;
  std::mutex localDependencyMutex;
  std::map<std::weak_ptr<const std::vector<std::string>>, std::shared_ptr<LocalDependencyAttempt>,
           std::owner_less<>> localDependencies;
};

void
logProviderTiming(const std::string& sessionId,
                  const std::string& role,
                  const ProviderRoleResult& result,
                  std::chrono::steady_clock::time_point baseSteady,
                  long long baseEpochMs)
{
  if (!runtimeTimingEnabled()) {
    return;
  }

  const auto workerQueueWaitMs = durationMs(result.timing.queuedAt,
                                            result.timing.workerStartedAt);
  const auto inputFetchWaitMs = durationMs(result.timing.workerStartedAt,
                                           result.timing.startedAt);
  const auto runnerPublishMs = durationMs(result.timing.startedAt,
                                          result.timing.finishedAt);
  const auto handlerMs = durationMs(result.timing.workerStartedAt,
                                    result.timing.finishedAt);
  const auto totalMs = durationMs(result.timing.queuedAt,
                                  result.timing.finishedAt);
  const auto workerStartEpoch = approxEpochMs(baseSteady, baseEpochMs,
                                              result.timing.workerStartedAt);
  const auto startEpoch = approxEpochMs(baseSteady, baseEpochMs,
                                        result.timing.startedAt);
  const auto endEpoch = approxEpochMs(baseSteady, baseEpochMs, result.timing.finishedAt);

  std::ostringstream record;
  record << std::fixed << std::setprecision(3)
         << "NDNSF_DI_PROVIDER_HANDLER_TIMING"
         << " event=start"
         << " session=" << sessionId
         << " role=" << role
         << " submitted_epoch_ms=" << baseEpochMs
         << " worker_start_epoch_ms=" << workerStartEpoch
         << " start_epoch_ms=" << startEpoch
         << " queue_wait_ms=" << workerQueueWaitMs
         << " worker_queue_wait_ms=" << workerQueueWaitMs
         << " input_fetch_wait_ms=" << inputFetchWaitMs
         << " runner_publish_ms=0"
         << " total_ms=0"
         << " handler_ms=0";
  logRuntimeEvidence(record.str());

  record.str({});
  record.clear();
  record << std::fixed << std::setprecision(3)
         << "NDNSF_DI_PROVIDER_HANDLER_TIMING"
         << " event=end"
         << " session=" << sessionId
         << " role=" << role
         << " submitted_epoch_ms=" << baseEpochMs
         << " worker_start_epoch_ms=" << workerStartEpoch
         << " start_epoch_ms=" << startEpoch
         << " end_epoch_ms=" << endEpoch
         << " queue_wait_ms=" << workerQueueWaitMs
         << " worker_queue_wait_ms=" << workerQueueWaitMs
         << " input_fetch_wait_ms=" << inputFetchWaitMs
         << " runner_publish_ms=" << runnerPublishMs
         << " total_ms=" << totalMs
         << " handler_ms=" << handlerMs;
  logRuntimeEvidence(record.str());

  for (const auto& timing : result.inputTimings) {
    const auto fetchMs = durationMs(timing.prefetchStartedAt, timing.fetchCompletedAt);
    const auto prefetchTotalMs = fetchMs;
    const auto prefetchOverlapMs = std::max(
      0.0,
      durationMs(timing.prefetchStartedAt, result.timing.startedAt));
    record.str({});
    record.clear();
    record << std::fixed << std::setprecision(3)
           << "NDNSF_DI_DEPENDENCY_INPUT_TIMING"
           << " session=" << sessionId
           << " role=" << role
           << " producer=" << timing.producerRole
           << " scope=" << timing.scope
           << " future_wait_ms=" << fetchMs
           << " ref_wait_ms=0"
           << " fetch_ms=" << fetchMs
           << " decode_ms=0"
           << " prefetch_total_ms=" << prefetchTotalMs
           << " prefetch_overlap_ms=" << prefetchOverlapMs
           << " bytes=" << timing.bytes
           << " expected_segments=" << timing.expectedSegments
           << " expected_bytes=" << timing.expectedBytes
           << " planned_segment_count=" << timing.plannedSegmentNames.size()
           << " first_planned_segment="
           << plannedSegmentOrFalse(timing.plannedSegmentNames)
           << " last_planned_segment="
           << plannedSegmentOrFalse(timing.plannedSegmentNames, true)
           << " data_name=" << plannedNameOrFalse(timing.plannedDataName)
           << " planned_name=" << plannedNameOrFalse(timing.plannedDataName);
    appendStageTransferObservation(record, timing.transferObservation);
    logRuntimeEvidence(record.str());
  }

  for (const auto& timing : result.outputTimings) {
    const auto publishMs = durationMs(timing.outputReadyAt, timing.publishDoneAt);
    record.str({});
    record.clear();
    record << std::fixed << std::setprecision(3)
           << "NDNSF_DI_DEPENDENCY_OUTPUT_TIMING"
           << " session=" << sessionId
           << " role=" << role
           << " producer=" << timing.producerRole
           << " scope=" << timing.scope
           << " publish_ms=" << publishMs
           << " bytes=" << timing.bytes
           << " expected_segments=" << timing.expectedSegments
           << " expected_bytes=" << timing.expectedBytes
           << " planned_segment_count=" << timing.plannedSegmentNames.size()
           << " first_planned_segment="
           << plannedSegmentOrFalse(timing.plannedSegmentNames)
           << " last_planned_segment="
           << plannedSegmentOrFalse(timing.plannedSegmentNames, true)
           << " data_name=" << plannedNameOrFalse(timing.plannedDataName)
           << " output_ready_epoch_ms="
           << approxEpochMs(baseSteady, baseEpochMs, timing.outputReadyAt)
           << " publish_done_epoch_ms="
           << approxEpochMs(baseSteady, baseEpochMs, timing.publishDoneAt)
           << " planned_name=" << plannedNameOrFalse(timing.plannedDataName);
    appendStageTransferObservation(record, timing.transferObservation);
    logRuntimeEvidence(record.str());
  }

  record.str({});
  record.clear();
  const auto budgetSize = [] (std::size_t value, bool observed) {
    return observed ? std::to_string(value) : std::string("unknown");
  };
  record << "NDNSF_DI_STAGE_TRANSFER_BUDGET"
         << " session=" << sessionId
         << " role=" << role
         << " tensor_bytes=" << result.transferBudget.tensorBytes
         << " encoded_payload_bytes=" << result.transferBudget.encodedPayloadBytes
         << " transport_payload_bytes="
         << budgetSize(result.transferBudget.transportPayloadBytes,
                       result.transferBudget.transportPayloadObserved)
         << " metadata_bytes="
         << budgetSize(result.transferBudget.metadataBytes,
                       result.transferBudget.metadataObserved)
         << " wire_bytes="
         << budgetSize(result.transferBudget.wireBytes,
                       result.transferBudget.wireObserved)
         << " interest_count="
         << budgetSize(result.transferBudget.interestCount,
                       result.transferBudget.interestObserved)
         << " retry_count="
         << budgetSize(result.transferBudget.retryCount,
                       result.transferBudget.retryObserved)
         << " local_copy_bytes="
         << budgetSize(result.transferBudget.localCopyBytes,
                       result.transferBudget.localCopyObserved)
         << " transport_local_copy_bytes="
         << budgetSize(result.transferBudget.transportLocalCopyBytes,
                       result.transferBudget.transportLocalCopyObserved)
         << " transport_payload_observed="
         << (result.transferBudget.transportPayloadObserved ? "true" : "false")
         << " metadata_observed="
         << (result.transferBudget.metadataObserved ? "true" : "false")
         << " wire_observed="
         << (result.transferBudget.wireObserved ? "true" : "false")
         << " interest_observed="
         << (result.transferBudget.interestObserved ? "true" : "false")
         << " retry_observed="
         << (result.transferBudget.retryObserved ? "true" : "false")
         << " local_copy_observed="
         << (result.transferBudget.localCopyObserved ? "true" : "false")
         << " transport_local_copy_observed="
         << (result.transferBudget.transportLocalCopyObserved ? "true" : "false")
         << " observation_count=" << result.transferBudget.seenIdentities.size()
         << " snapshot_identity="
         << (result.transferBudget.snapshotIdentity.empty() ?
             "unknown" : result.transferBudget.snapshotIdentity);
  logRuntimeEvidence(record.str());
}

void
logProviderCapacity(const std::string& sessionId,
                    const std::string& role,
                    const char* event,
                    const ProviderRoleWorkerSnapshot& snapshot)
{
  if (!nativeTraceEnabled()) {
    return;
  }
  std::ostringstream record;
  record << "NDNSF_DI_PROVIDER_CAPACITY"
         << " event=" << event
         << " session=" << sessionId
         << " role=" << role
         << " workers=" << snapshot.workerCount
         << " active_workers=" << snapshot.activeWorkerCount
         << " idle_workers=" << snapshot.idleWorkerCount()
         << " ready_queue=" << snapshot.readyQueueDepth
         << " waiting_inputs=" << snapshot.waitingForInputCount
         << " pending_work=" << snapshot.pendingWorkCount()
         << " stopping=" << (snapshot.stopping ? "true" : "false");
  logRuntimeInfo(record.str());
}

std::map<std::string, TensorBundle>
initialInputsFromRequest(ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
                         const ndn_service_framework::RequestMessage& request,
                         bool applicationInputAuthorized,
                         const std::shared_ptr<NativeWorkStatistics>& statistics = {})
{
  // Apply the ownership check at the fetch boundary, before reading any
  // request bytes or invoking the repository. Fault injection calls this
  // same boundary; it must not manufacture a successful rejection marker.
  if (!applicationInputAuthorized) {
    throw std::invalid_argument("DI_INPUT_FETCH_ROLE_MISMATCH");
  }
  auto payload = request.getPayload();
  if (const auto reference = ndn_service_framework::parseLargeDataReferencePayload(payload)) {
    if (request.isInvocationV3())
      throw std::invalid_argument("DI_INPUT_REPO_REF_UNSUPPORTED");
    auto fetched = ctx.fetchEncryptedLargeData(reference->dataName);
    if (!fetched) {
      throw std::runtime_error("failed to fetch request input large-data reference: " +
                               reference->dataName.toUri());
    }
    payload = *fetched;
  }
  else {
    const std::string wire(payload.begin(), payload.end());
    const auto first = wire.find_first_not_of(" \t\r\n");
    if (first != std::string::npos && wire[first] == '{') {
      const auto parsed = parseNativeRequestEnvelope(wire);
      if (parsed) {
        const auto& root = *parsed;
        const auto transport = root.value("input_transport", std::string{});
        if (transport == "REPO_REF") {
          if (request.isInvocationV3())
            throw std::invalid_argument("DI_INPUT_REPO_REF_UNSUPPORTED");
          const auto& reference = root.at("input_reference");
          ndn_service_framework::ProtectedRequestInputReference bound;
          bound.requireSegmentManifests = request.requiresInputManifest();
          try {
            (void)DataRef::fromPublishedMetadata(nativeCanonicalJson(reference));
            bound.name = ndn::Name(reference.at("dataName").get_ref<const std::string&>());
            bound.plaintextSize = reference.at("plaintextSize").get<std::uint64_t>();
            // Runtime publications use the historical ciphertextDigest field for the
            // content digest. Automatic offload also carries an explicit plaintextDigest.
            bound.plaintextDigest = reference.value("plaintextDigest",
              reference.at("ciphertextDigest").get<std::string>());
            bound.manifestDigest = reference.at("manifestDigest").get<std::string>();
            bound.protectionEpoch = reference.at("protectionEpoch").get<std::string>();
            bound.authorizationScope = reference.at("authorizationScope").get<std::string>();
          }
          catch (const std::exception&) {
            throw std::invalid_argument("DI_INPUT_REPO_DIGEST_UNVERIFIED");
          }
          auto fetched = ctx.fetchProtectedRequestInput(bound);
          if (fetched.errorMessage == "PROTECTED_REQUEST_INPUT_SIZE_MISMATCH") {
            throw std::invalid_argument("DI_INPUT_REPO_SIZE_MISMATCH");
          }
          if (fetched.errorMessage == "PROTECTED_REQUEST_INPUT_COMMITMENT_MISMATCH" ||
              fetched.errorMessage == "PROTECTED_REQUEST_INPUT_SCOPE_MISMATCH" ||
              fetched.errorMessage == "PROTECTED_REQUEST_INPUT_PRODUCER_MISMATCH") {
            throw std::invalid_argument("DI_INPUT_REPO_DIGEST_UNVERIFIED");
          }
          if (!fetched.success) {
            throw std::runtime_error("failed to fetch native DI request input reference: " +
                                     fetched.errorMessage);
          }
          payload = std::move(fetched.plaintext);
        }
        else if (transport == "INLINE") {
          const auto encoded = root.value("input_payload_b64", std::string{});
          if (statistics) {
            statistics->addCount("request.encodedInputValueBytes", encoded.size());
            statistics->addCount("request.inputEnvelopeRepresentationBytes", wire.size());
          }
          payload = decodeInlineBytes(encoded);
        }
        else {
          throw std::invalid_argument(
            "native DI request uses unsupported input transport");
        }
      }
    }
  }

  TensorBundle bundle;
  bundle.name = "request-input";
  bundle.payload = bufferToVector(payload);
  // The request reference is one complete, already authenticated object.
  // Give the V3 APPLICATION_INPUT edge a concrete single-object witness so
  // ProviderRoleWorker can pre-satisfy that edge without issuing a second
  // dependency Interest.
  bundle.expectedSegments = 1;
  bundle.expectedBytes = bundle.payload.size();
  return {{"request-input", std::move(bundle)}};
}

class LocalDependencyIo final : public DependencyIo
{
public:
  std::future<TensorBundle>
  prefetchInput(const std::string& sessionId, const DependencyEdge& edge) final
  {
    auto promise = std::make_shared<std::promise<TensorBundle>>();
    auto future = promise->get_future();
    const auto itemKey = key(sessionId, edge);
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      const auto found = m_available.find(itemKey);
      if (found != m_available.end()) {
        promise->set_value(found->second);
        return future;
      }
      m_waiters[itemKey].push_back(std::move(promise));
    }
    return future;
  }

  void
  publishOutput(const std::string& sessionId,
                const DependencyEdge& edge,
                const TensorBundle& bundle) final
  {
    std::vector<std::shared_ptr<std::promise<TensorBundle>>> ready;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      const auto itemKey = key(sessionId, edge);
      m_available[itemKey] = bundle;
      const auto found = m_waiters.find(itemKey);
      if (found != m_waiters.end()) {
        ready = std::move(found->second);
        m_waiters.erase(found);
      }
    }
    for (auto& promise : ready) {
      promise->set_value(bundle);
    }
  }

private:
  static std::string
  key(const std::string& sessionId, const DependencyEdge& edge)
  {
    return sessionId + "|" + edge.plannedDataName;
  }

private:
  std::mutex m_mutex;
  std::map<std::string, TensorBundle> m_available;
  std::map<std::string, std::vector<std::shared_ptr<std::promise<TensorBundle>>>> m_waiters;
};

/** Serve one Provider's own self-feedback locally, everything else over the network.
 *
 * The sampler's next-epoch token is its own control loop: the same process produces and
 * consumes it, so it must not become a published object. A sharded plan also has real remote
 * dependencies, so replacing the whole IO object with the local one would break them -- the
 * two kinds of edge have to coexist inside one DependencyIo. Every other method is forwarded
 * to the network implementation unchanged.
 */
class SelfFeedbackDependencyIo final : public DependencyIo,
                                       public PromptCancellableDependencyIo
{
public:
  SelfFeedbackDependencyIo(std::shared_ptr<DependencyIo> network,
                           std::shared_ptr<DependencyIo> local)
    : m_network(std::move(network)), m_local(std::move(local))
    , m_cancellable(dynamic_cast<PromptCancellableDependencyIo*>(m_network.get()))
  {
  }

  static bool
  isSelfFeedback(const DependencyEdge& edge)
  {
    return edge.operationKind == "TOKEN_FEEDBACK" &&
           !edge.producerRole.empty() && edge.producerRole == edge.consumerRole;
  }

  std::future<TensorBundle>
  prefetchInput(const std::string& sessionId, const DependencyEdge& edge) final
  {
    if (isSelfFeedback(edge)) return m_local->prefetchInput(sessionId, edge);
    return m_network->prefetchInput(sessionId, edge);
  }

  bool
  supportsPromptPrefetchCancellation(const DependencyEdge& edge) const noexcept final
  {
    return !isSelfFeedback(edge) && m_cancellable &&
           m_cancellable->supportsPromptPrefetchCancellation(edge);
  }

  PrefetchOperation
  prefetchInputWithFirstReadBarrier(const std::string& sessionId,
                                   const DependencyEdge& edge) final
  {
    if (!supportsPromptPrefetchCancellation(edge))
      throw std::invalid_argument("feedback dependency cannot be prefetched with a read barrier");
    return m_cancellable->prefetchInputWithFirstReadBarrier(sessionId, edge);
  }

  PrefetchOperation
  prefetchInputWithCompletion(const std::string& sessionId, const DependencyEdge& edge) final
  {
    if (!supportsPromptPrefetchCancellation(edge))
      throw std::invalid_argument("feedback dependency has no cancellable prefetch");
    return m_cancellable->prefetchInputWithCompletion(sessionId, edge);
  }

  void
  cancelPendingPrefetches() noexcept final
  {
    if (m_cancellable) m_cancellable->cancelPendingPrefetches();
  }

  void
  drainPendingPrefetches() noexcept final
  {
    if (m_cancellable) m_cancellable->drainPendingPrefetches();
  }

  void
  publishOutput(const std::string& sessionId,
                const DependencyEdge& edge,
                const TensorBundle& bundle) final
  {
    if (isSelfFeedback(edge)) m_local->publishOutput(sessionId, edge, bundle);
    else m_network->publishOutput(sessionId, edge, bundle);
  }

private:
  std::shared_ptr<DependencyIo> m_network;
  std::shared_ptr<DependencyIo> m_local;
  PromptCancellableDependencyIo* const m_cancellable;
};

bool
allPlanRolesAssignedToLocal(const NativeExecutionPlan& plan,
                            const NativeProviderAssignment& assignment,
                            const std::string& localProvider)
{
  if (localProvider.empty()) {
    return false;
  }
  for (const auto& role : plan.roles) {
    // A missing mapping is not evidence that this provider owns the role.
    // Treating it as local (via providerForRole's fallback) can make a
    // distributed request enter the local full-plan path and ask a provider
    // that only hosts /Merge to execute /Backbone as well.
    const auto found = assignment.providerByRole.find(role);
    if (found == assignment.providerByRole.end() ||
        found->second != localProvider) {
      return false;
    }
  }
  return true;
}

std::uint64_t
parseRequiredUint64(const std::map<std::string, std::string>& fields,
                    const char* name)
{
  const auto value = nativeProviderFieldValue(fields, {name});
  if (value.empty()) {
    throw std::invalid_argument(std::string("missing KV binding field: ") + name);
  }
  std::size_t consumed = 0;
  const auto parsed = std::stoull(value, &consumed);
  if (consumed != value.size()) {
    throw std::invalid_argument(std::string("invalid KV binding field: ") + name);
  }
  return parsed;
}

KvStateBinding
kvBindingFromAssignment(const NativeModelRunnerSpec& spec,
                        const std::map<std::string, std::string>& fields,
                        const std::string& sessionId,
                        const std::string& role,
                        const std::string& providerName,
                        std::uint64_t expectedSecurityEpoch)
{
  KvStateBinding binding;
  binding.sessionId = nativeProviderFieldValue(fields, {"kvSessionId"});
  if (binding.sessionId.empty()) {
    binding.sessionId = sessionId;
  }
  binding.stage = role;
  binding.contextEpoch = parseRequiredUint64(fields, "kvContextEpoch");
  binding.providerName = providerName;
  binding.securityEpoch = parseRequiredUint64(fields, "kvSecurityEpoch");

  const auto expectedModel = nativeProviderFieldValue(
    spec.metadata, {"evidence.modelDigest"});
  const auto expectedPlan = nativeProviderFieldValue(
    spec.metadata, {"evidence.planDigest"});
  const auto expectedBoot = nativeProviderFieldValue(
    spec.metadata, {"evidence.providerBootId"});
  const auto requestedModel = nativeProviderFieldValue(fields, {"kvModelDigest"});
  const auto requestedPlan = nativeProviderFieldValue(fields, {"kvPlanDigest"});
  const auto requestedBoot = nativeProviderFieldValue(fields, {"kvProviderBootId"});
  if ((!requestedModel.empty() && requestedModel != expectedModel) ||
      (!requestedPlan.empty() && requestedPlan != expectedPlan) ||
      (!requestedBoot.empty() && requestedBoot != expectedBoot) ||
      binding.securityEpoch != expectedSecurityEpoch) {
    throw std::invalid_argument("KV_BINDING_MISMATCH");
  }
  binding.modelDigest = expectedModel;
  binding.planDigest = expectedPlan;
  binding.providerBootId = expectedBoot;
  binding.validate();
  return binding;
}

void
injectCachedKvInputs(std::map<std::string, TensorBundle>& inputs,
                     const NativeModelRunnerSpec& spec,
                     const TensorBundle& cached,
                     const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  NativeWorkScope work(workStatistics, "provider-kv-cache-bind", NativeWorkKind::LOCAL);
  const auto mapping = nativeProviderFieldValue(spec.metadata, {"kvTensorMap"});
  if (mapping.empty() || !isEncodedTensorBundle(cached.payload)) {
    throw std::invalid_argument("KV_STATE_UNAVAILABLE");
  }
  const auto tensors = decodeTensorBundle(cached.payload, workStatistics);
  std::size_t start = 0;
  while (start < mapping.size()) {
    const auto end = mapping.find(',', start);
    const auto item = mapping.substr(
      start, (end == std::string::npos ? mapping.size() : end) - start);
    const auto equals = item.find('=');
    if (equals == std::string::npos || equals == 0 || equals + 1 == item.size()) {
      throw std::invalid_argument("KV_BINDING_MISMATCH");
    }
    const auto inputName = item.substr(0, equals);
    auto tensor = findTensor(tensors, item.substr(equals + 1));
    tensor.name = inputName;
    inputs[inputName] = makeEncodedTensorBundle(inputName, {std::move(tensor)});
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
}

std::optional<std::vector<uint8_t>>
executeLocalPlanAndFinalPayload(NativeProviderHandlerState& state,
                                const NativeProviderHandlerConfig& config,
                                const NativeExecutionPlan& plan,
                                const std::string& sessionId,
                                const std::optional<ExecutionAttemptKey>& executionAttempt,
                                const NativeProviderAssignment& assignment,
                                const std::string& localProvider,
                                const std::map<std::string, TensorBundle>& initialInputs,
                                std::chrono::steady_clock::time_point submittedSteady,
                                long long submittedEpoch,
                                ProviderRoleWorker::NativeRunnerPreparation prepareRunner = {},
                                RoleExecutionContext::StreamEventSink eventSink = {},
                                std::function<void()> executionGuard = {},
                                const std::optional<NativeSelectionProjectionV3>& selectionProjection = std::nullopt,
                                const std::shared_ptr<ProtectedRuntime>& protectedRuntime = {},
                                NativeProviderHandlerConfig::RunnerReusePublisher runnerReusePublisher = {})
{
  auto io = std::make_shared<LocalDependencyIo>();
  std::atomic_bool rolesCancelled{false};
  const auto roleGuard = [&rolesCancelled, executionGuard] {
    if (rolesCancelled.load()) throw std::runtime_error("Provider role group cancelled");
    if (executionGuard) executionGuard();
  };
  std::vector<std::pair<std::string, std::future<ProviderRoleResult>>> futures;
  futures.reserve(plan.roles.size());
  BOOST_SCOPE_EXIT_ALL(&) {
    rolesCancelled.store(true);
    for (auto& pending : futures) {
      if (pending.second.valid()) pending.second.wait();
    }
  };
  for (const auto& role : plan.roles) {
    auto roleSpec = executionAttempt
      ? roleSpecFor(plan, role, *executionAttempt, assignment, localProvider)
      : roleSpecFor(plan, role, sessionId, assignment, localProvider);
    auto roleInputs = roleSpec.inputs.empty()
      ? initialInputs : std::map<std::string, TensorBundle>{};
    if (prepareRunner && plan.roles.size() != 1) {
      throw std::runtime_error(
        "post-Selection runner preparation requires one local role");
    }
    futures.emplace_back(role, std::future<ProviderRoleResult>{});
    futures.back().second = state.runtime.submitRole(
      sessionId, roleSpec, io, prepareRunner, std::move(roleInputs),
      nativeProviderRoleAnswersRequester(roleSpec)
        ? eventSink : RoleExecutionContext::StreamEventSink{},
      roleGuard);
  }

  std::optional<std::vector<uint8_t>> finalPayload;
  for (auto& item : futures) {
    auto roleSpec = executionAttempt
      ? roleSpecFor(plan, item.first, *executionAttempt, assignment, localProvider)
      : roleSpecFor(plan, item.first, sessionId, assignment, localProvider);
    NativeWorkScope roleWait(roleSpec.workStatistics, "provider-role-join",
                             NativeWorkKind::WAIT);
    auto result = item.second.get();
    roleWait.finish();
    if (result.runner && selectionProjection && runnerReusePublisher) {
      runnerReusePublisher(*selectionProjection, protectedRuntime, result.runner);
    }
    if (result.executionEvidence && config.executionEvidenceObserver &&
        *config.executionEvidenceObserver) {
      (*config.executionEvidenceObserver)(*result.executionEvidence);
    }
    logProviderTiming(sessionId,
                      item.first,
                      result,
                      submittedSteady,
                      submittedEpoch);
    auto payload = nativeProviderFinalResponsePayload(
      roleSpec,
      result,
      config.finalResponseScope);
    if (payload) {
      finalPayload = std::move(payload);
    }
  }
  return finalPayload;
}

} // namespace

bool
matchesFinalGeneration(const std::string& wire, const NativeSelectionProjectionV3& projection)
{
  const auto root = parseNativeRequestEnvelope(wire);
  if (!root || root->at("task").value("generation_mode", "") != "TOKEN_FINAL" ||
      root->value("options_transport", "INLINE") != "INLINE" ||
      projection.conversationTurnBinding || projection.attempt != 1)
    return false;
  const auto& generation = projection.generationContract;
  const auto bytes = decodeInlineBytes(root->at("options_payload_b64").get<std::string>());
  const auto options = nativeParseJson(std::string(bytes.begin(), bytes.end()));
  if (options.value("generationId", "") != generation.generationId)
    return false;
  const bool gguf = !projection.assemblyContract().ggufMaterialIndexDigest.empty();
  auto expected = nativeGenerationFromOptions(
    {bytes.begin(), bytes.end()}, generation.generationId, gguf);
  if (gguf) {
    // The prepared catalog owns one state pair per stage. Check this role's
    // ports against the cut before comparing the caller-owned options.
    if (generation.stateInputNames.size() != projection.plan.roles.size() ||
        generation.stateOutputNames.size() != projection.plan.roles.size())
      return false;
    localGenerationStateNames(projection);
    expected.stateInputNames = generation.stateInputNames;
    expected.stateOutputNames = generation.stateOutputNames;
    expected.stateSuccessorMap = generation.stateSuccessorMap;
  }
  expected.streamingOperationStride = generation.streamingOperationStride;
  return nativeGenerationJson(expected) == nativeGenerationJson(generation);
}

NativeProviderTimeoutBudget
nativeProviderTimeoutBudget(const NativeProviderHandlerConfig& config)
{
  return makeNativeProviderTimeoutBudget(config);
}

bool
nativeProviderRoleAnswersRequester(const RoleSpec& roleSpec)
{
  if (roleSpec.steps == nullptr || roleSpec.steps->empty()) {
    // A pipeline terminal is exactly the role with no output edges.
    return roleSpec.outputs.empty();
  }
  // A step-carrying role answers when its template produces a terminal value: an
  // output slot no later step consumes. That is the sharded egress unit, which
  // keeps its partial edges and still reports.
  std::set<std::string> consumed;
  for (const auto& step : *roleSpec.steps) {
    for (const auto& slot : step.inputSlots) {
      if (slot.producerStepId.empty()) continue;
      consumed.insert(slot.producerStepId + "\n" + slot.producerSlotId);
    }
  }
  for (const auto& step : *roleSpec.steps) {
    for (const auto& slot : step.outputSlots) {
      if (consumed.count(step.stepId + "\n" + slot.slotId) == 0) return true;
    }
  }
  return roleSpec.outputs.empty();
}

static bool
roleMayAnswerRequester(const RoleSpec& roleSpec, std::optional<bool> sealedTerminalOwner)
{
  return sealedTerminalOwner ? *sealedTerminalOwner : nativeProviderRoleAnswersRequester(roleSpec);
}

/** Return the transport bytes for a terminal value.
 *
 * A step-produced value is a local tensor view with no wire payload; forwarding
 * it unchanged would send an empty response while claiming success. Materialize
 * it once at the network boundary, exactly as an output edge already does.
 */
static std::vector<uint8_t>
terminalBundlePayload(const TensorBundle& bundle)
{
  if (!bundle.localTensors) return bundle.payload;
  return materializeTensorBundleWire(bundle).payload;
}

static std::optional<std::vector<uint8_t>>
finalResponsePayloadForRole(const RoleSpec& roleSpec, const ProviderRoleResult& result,
  const std::string& finalResponseScope, std::optional<bool> sealedTerminalOwner)
{
  if (roleSpec.training) {
    // Only the sealed terminal owner returns the canonical training result, and
    // only from the session's terminal scope, which the session fills once after
    // the final Advance. No ordinary role output can answer instead.
    if (!roleMayAnswerRequester(roleSpec, sealedTerminalOwner)) return std::nullopt;
    const auto found = result.outputsByScope.find(NATIVE_TRAINING_RESULT_SCOPE);
    if (found == result.outputsByScope.end()) return std::nullopt;
    auto payload = terminalBundlePayload(found->second);
    if (payload.size() > roleSpec.training->spec.maxResultBytes) {
      throw std::runtime_error("training result exceeds the sealed result bound");
    }
    return payload;
  }
  if (!roleMayAnswerRequester(roleSpec, sealedTerminalOwner) || finalResponseScope.empty()) {
    return std::nullopt;
  }

  const auto found = result.outputsByScope.find(finalResponseScope);
  if (found != result.outputsByScope.end()) {
    return terminalBundlePayload(found->second);
  }
  // A sealed terminal owner that carries a step template binds its result to
  // the unconsumed output slot the template declared. Only a step-less sealed
  // owner must publish the literal final-response scope.
  if (sealedTerminalOwner &&
      (roleSpec.steps == nullptr || roleSpec.steps->empty())) {
    return std::nullopt;
  }
  // A step-carrying role has no final-response edge; its terminal value is keyed by
  // the slot the template declared (logits for a sharded head).
  if (roleSpec.steps != nullptr && !roleSpec.steps->empty()) {
    std::set<std::string> consumed;
    for (const auto& step : *roleSpec.steps)
      for (const auto& slot : step.inputSlots)
        if (!slot.producerStepId.empty())
          consumed.insert(slot.producerStepId + "\n" + slot.producerSlotId);
    for (const auto& step : *roleSpec.steps) {
      for (const auto& slot : step.outputSlots) {
        if (consumed.count(step.stepId + "\n" + slot.slotId) != 0) continue;
        const auto terminal = result.outputsByScope.find(slot.slotId);
        if (terminal != result.outputsByScope.end())
          return terminalBundlePayload(terminal->second);
      }
    }
  }
  return std::nullopt;
}

std::optional<std::vector<uint8_t>>
nativeProviderFinalResponsePayload(const RoleSpec& roleSpec,
                                   const ProviderRoleResult& result,
                                   const std::string& finalResponseScope)
{
  return finalResponsePayloadForRole(roleSpec, result, finalResponseScope, std::nullopt);
}

bool
nativeProviderShouldExecuteLocalPlan(const NativeExecutionPlan& plan,
                                     const NativeProviderAssignment& assignment,
                                     const RoleSpec& currentRole,
                                     const std::string& localProvider)
{
  // An intermediate role (for example /Backbone) normally has outputs.  Its
  // output edges describe the dataflow graph; they must not force the handler
  // back into the one-role network path when every role is assigned locally.
  if (currentRole.role.empty()) {
    return false;
  }
  return allPlanRolesAssignedToLocal(plan, assignment, localProvider);
}

void
validateNativeProviderExecutionPolicy(
  const NativeProviderHandlerConfig& config)
{
  if (config.plan.executionPolicy != config.executionPolicy) {
    throw std::invalid_argument(
      "native Provider execution policy is not plan-bound");
  }
  if (config.executionPolicy == "DATA_DRIVEN_V2") {
    if (config.requireExecutionActivation ||
        config.allowLegacyPeerReadinessBarrier) {
      throw std::invalid_argument(
        "DATA_DRIVEN_V2 rejects legacy execution activation/barrier flags");
    }
    return;
  }
  if (config.executionPolicy == "LEGACY_READY_SET_V1") {
    if (!config.requireExecutionActivation ||
        !config.allowLegacyPeerReadinessBarrier) {
      throw std::invalid_argument(
        "LEGACY_READY_SET_V1 requires explicit activation and readiness barrier");
    }
    return;
  }
  throw std::invalid_argument("unsupported NDNSF-DI execution policy");
}

std::optional<std::string>
validateNativeProviderRuntimeReadiness(
  const ExecutionEvidence& evidence,
  const std::string& expectedRole,
  const std::string& expectedBackend,
  const std::string& expectedDevice,
  const std::string& expectedArtifactDigest)
{
  if (expectedRole.empty() || expectedBackend.empty() ||
      expectedDevice.empty() || expectedArtifactDigest.empty()) {
    return "DI_RUNTIME_ASSIGNMENT_INCOMPLETE";
  }
  const bool backendRequestsGgufCpu = expectedBackend == "deepseek-v41-gguf-cpu";
  const bool backendRequestsGgufCuda = expectedBackend == "deepseek-v41-gguf-cuda";
  const bool folderCpu = expectedBackend == GGUF_FOLDER_CPU_BACKEND;
  const bool chatCpu = expectedBackend == GGUF_CHAT_CPU_BACKEND;
  const bool folderCuda = expectedBackend == GGUF_FOLDER_CUDA_BACKEND;
  const bool strataCuda = expectedBackend == GGUF_STRATA_CUDA_BACKEND;
  if (evidence.runnerKind == RunnerKind::NativeYoloPostprocess) {
    // NATIVE_POSTPROCESS is a declared CPU dependency consumer, not a CPU
    // model execution. Keep this branch explicit so a CPU ORT model-layer
    // fallback cannot satisfy the Merge readiness contract.
    const bool nativeMergeRequestsCpu = expectedBackend == "cpu" ||
      (expectedBackend.size() > 4 &&
       expectedBackend.compare(expectedBackend.size() - 4, 4, "-cpu") == 0);
    const bool nativeMergeUsesCpuDevice = expectedDevice == "cpu" ||
      (expectedDevice.size() > 4 &&
       expectedDevice.compare(0, 4, "cpu:") == 0 &&
       std::all_of(expectedDevice.begin() + 4, expectedDevice.end(),
                   [] (unsigned char ch) { return std::isdigit(ch) != 0; }));
    if (!nativeMergeRequestsCpu || !nativeMergeUsesCpuDevice ||
        backendRequestsGgufCpu || folderCpu || chatCpu) {
      logRuntimeWarn(
        "NDNSF_DI_NATIVE_MERGE_ASSIGNMENT_DIAG expected_backend=" +
        expectedBackend + " expected_device=" + expectedDevice);
      return "DI_RUNTIME_NATIVE_MERGE_ASSIGNMENT_MISMATCH";
    }
    try {
      evidence.validate();
    }
    catch (const std::exception&) {
      return "DI_RUNTIME_EVIDENCE_INVALID";
    }
    if (evidence.realCompute || evidence.cpuFallbackUsed ||
        evidence.loadCompleted || evidence.warmupCompleted ||
        evidence.deviceKind != "cpu") {
      return "DI_RUNTIME_NATIVE_MERGE_MODEL_EXECUTION";
    }
    if (std::find(evidence.roles.begin(), evidence.roles.end(), expectedRole) ==
        evidence.roles.end()) {
      return "DI_RUNTIME_ROLE_MISMATCH";
    }
    const auto artifact = evidence.artifactDigests.find(expectedRole);
    if (artifact == evidence.artifactDigests.end() ||
        !nativeProviderDigestEquals(artifact->second, expectedArtifactDigest)) {
      return "DI_RUNTIME_ARTIFACT_MISMATCH";
    }
    return std::nullopt;
  }
  const bool deviceRequestsCuda = expectedDevice.rfind("cuda:", 0) == 0;
  const bool backendRequestsCuda = expectedBackend == "onnxruntime-cuda";
  const bool backendRequestsCpu = expectedBackend == "cpu" ||
                                  expectedBackend == "onnxruntime-cpu";
  const bool backendIsGenericOnnx = expectedBackend == "onnxruntime";
  if (!backendRequestsCuda && !backendRequestsCpu && !backendRequestsGgufCpu &&
      !backendRequestsGgufCuda && !folderCpu && !folderCuda && !strataCuda && !chatCpu &&
      !backendIsGenericOnnx) {
    return "DI_RUNTIME_BACKEND_MISMATCH";
  }
  const bool expectsCuda = backendRequestsCuda || backendRequestsGgufCuda || folderCuda || strataCuda ||
                           (backendIsGenericOnnx && deviceRequestsCuda);
  try {
    evidence.validate();
  }
  catch (const std::exception&) {
    return "DI_RUNTIME_EVIDENCE_INVALID";
  }
  if (expectsCuda) {
    const auto cudaRunner = strataCuda ? RunnerKind::GgufStrataCuda :
      folderCuda ? RunnerKind::GgufFolderCuda :
      (backendRequestsGgufCuda ? RunnerKind::NativeGgufCuda : RunnerKind::OnnxRuntimeCuda);
    if (!evidence.realCompute ||
        evidence.runnerKind != cudaRunner ||
        evidence.deviceKind != "cuda" || evidence.cpuFallbackUsed) {
      return "DI_RUNTIME_CUDA_REQUIRED";
    }
  }
  else {
    if (evidence.cpuFallbackUsed) {
      return "DI_RUNTIME_CPU_FALLBACK_USED";
    }
    const auto cpuRunner = chatCpu ? RunnerKind::LlamaServer :
      folderCpu ? RunnerKind::GgufFolderCpu :
      (backendRequestsGgufCpu ? RunnerKind::NativeGgufCpu : RunnerKind::OnnxRuntimeCpu);
    if (!evidence.realCompute ||
        evidence.runnerKind != cpuRunner ||
        evidence.deviceKind != "cpu") {
      return "DI_RUNTIME_CPU_REQUIRED";
    }
  }
  if (!evidence.loadCompleted) {
    return "DI_RUNTIME_MODEL_NOT_LOADED";
  }
  if (!evidence.warmupReady()) {
    return "DI_RUNTIME_WARMUP_INCOMPLETE";
  }
  if (std::find(evidence.roles.begin(), evidence.roles.end(), expectedRole) ==
      evidence.roles.end()) {
    return "DI_RUNTIME_ROLE_MISMATCH";
  }
  if (expectsCuda) {
    auto expectedDeviceId = expectedDevice;
    if (expectedDeviceId.rfind("cuda:", 0) == 0) {
      expectedDeviceId = expectedDeviceId.substr(5);
    }
    if (expectedDevice.rfind("cuda:", 0) != 0 ||
        expectedDeviceId.empty() || evidence.deviceId != expectedDeviceId) {
      return "DI_RUNTIME_DEVICE_MISMATCH";
    }
  }
  else if (expectedDevice != "cpu") {
    auto expectedDeviceId = expectedDevice;
    if (expectedDeviceId.rfind("cpu:", 0) == 0) {
      expectedDeviceId = expectedDeviceId.substr(4);
    }
    if (expectedDeviceId.empty() ||
        (evidence.deviceId != expectedDeviceId &&
         evidence.deviceId != "cpu" + expectedDeviceId)) {
      return "DI_RUNTIME_DEVICE_MISMATCH";
    }
  }
  const auto artifact = evidence.artifactDigests.find(expectedRole);
  if (artifact == evidence.artifactDigests.end() ||
      !nativeProviderDigestEquals(artifact->second, expectedArtifactDigest)) {
    return "DI_RUNTIME_ARTIFACT_MISMATCH";
  }
  return std::nullopt;
}

static std::optional<std::string>
validateExpectedRuntimeReadiness(const ExecutionEvidence& evidence, bool expectNativePostprocess,
  const std::string& role, const std::string& backend, const std::string& device,
  const std::string& artifactDigest)
{
  if (expectNativePostprocess != (evidence.runnerKind == RunnerKind::NativeYoloPostprocess))
    return "DI_RUNTIME_RUNNER_KIND_MISMATCH";
  return validateNativeProviderRuntimeReadiness(evidence, role, backend, device, artifactDigest);
}

std::optional<std::string>
validateNativePreparedRunnerSpec(
  const NativeSelectionProjectionV3& projection,
  const NativeModelRunnerSpec& spec)
{
  const auto& assembly = projection.assemblyContract();
  if (assembly.mergeKind == "NATIVE_POSTPROCESS") {
    if (assembly.expectedOutputs.size() != 1 ||
        assembly.expectedOutputs.front().name != assembly.postprocessOutputName ||
        assembly.expectedOutputs.front().dtype != "float32") {
      return "DI_PROVIDER_NATIVE_MERGE_METADATA_MISMATCH";
    }
    std::string expectedOutputShape;
    for (const auto& dimension : assembly.expectedOutputs.front().shape) {
      if (!expectedOutputShape.empty()) expectedOutputShape += ',';
      expectedOutputShape += std::holds_alternative<std::int64_t>(dimension)
        ? std::to_string(std::get<std::int64_t>(dimension)) : std::get<std::string>(dimension);
    }
    if (spec.role != assembly.selectedRole ||
        spec.kind != "native-yolo-postprocess" ||
        spec.backend != "native-yolo-postprocess" || !spec.path.empty()) {
      return "DI_PROVIDER_NATIVE_MERGE_RUNNER_MISMATCH";
    }
    const auto matches = [&spec] (
      std::initializer_list<const char*> keys, const std::string& expected) {
      const auto actual = metadataValue(spec, keys);
      return !actual.empty() && actual == expected;
    };
    if (!matches({"fragmentDigest", "fragment_digest"}, assembly.artifactDigest) ||
        !matches({"recipeDigest", "recipe_digest"}, assembly.recipeDigest) ||
        !matches({"mergeKind", "merge_kind"}, assembly.mergeKind) ||
        !matches({"postprocessIdentity", "postprocess_identity"},
                 assembly.postprocessIdentity) ||
        !matches({"postprocessOutputName", "postprocess_output_name"},
                 assembly.postprocessOutputName) ||
        !matches({"postprocessSort", "postprocess_sort"}, assembly.postprocessSort) ||
        !matches({"expectedOutputShape"}, expectedOutputShape) ||
        !matches({"postprocessConfidenceThreshold",
                  "postprocess_confidence_threshold"},
                 std::to_string(assembly.postprocessConfidenceThreshold))) {
      return "DI_PROVIDER_NATIVE_MERGE_METADATA_MISMATCH";
    }
    if (assembly.postprocessIdentity != NATIVE_YOLO_POSTPROCESS_LEGACY_IDENTITY &&
        assembly.postprocessIdentity != NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY) {
      return "DI_PROVIDER_NATIVE_MERGE_METADATA_MISMATCH";
    }
    if (assembly.postprocessIdentity == NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY) {
      // Derive the admitted interleaved order from the signed role. The runner
      // must consume that metadata rather than infer names from shapes.
      std::string expectedInputNames;
      try {
        expectedInputNames = nativeCanonicalJson(NativeJson(
          nativeYoloPostprocessInputNames(
            assembly.postprocessIdentity, assembly.expectedInputs)));
      }
      catch (const std::invalid_argument&) {
        return "DI_PROVIDER_NATIVE_MERGE_METADATA_MISMATCH";
      }
      if (!matches({"postprocessInputNames"}, expectedInputNames)) {
        return "DI_PROVIDER_NATIVE_MERGE_METADATA_MISMATCH";
      }
    }
    return std::nullopt;
  }
  if (projection.canonicalArtifactName.empty()) {
    return "DI_PROVIDER_ASSEMBLY_ROOT_MISSING";
  }
  if (!assembly.ggufMaterialIndexDigest.empty()) {
    const bool chat = assembly.backend == GGUF_CHAT_CPU_BACKEND;
    if (spec.role != assembly.selectedRole || spec.kind != (chat ? "llama-server" : "gguf") ||
        spec.backend != assembly.backend || spec.entryContract ||
        !spec.ggufPipelineMaterials || spec.ggufPipelineMaterials->shards.empty() ||
        !spec.ggufPipelineMaterials->contract || !nativeSelectionRoleContractsEqualV3(
          *spec.ggufPipelineMaterials->contract, assembly) ||
        (chat ? (!spec.preparedLlamaSidecar ||
                 spec.path != spec.ggufPipelineMaterials->shards.front().path) :
                (!spec.path.empty() || spec.preparedLlamaSidecar))) {
      return "DI_GGUF_PIPELINE_RUNNER_MISMATCH";
    }
    return std::nullopt;
  }
  if (spec.ggufPipelineMaterials)
    return "DI_GGUF_PIPELINE_RUNNER_MISMATCH";
  if (assembly.modelManifestDigest.empty() ||
      assembly.artifactProfileDigest.empty() || assembly.graphDigest.empty() ||
      assembly.canonicalInitializerDigest.empty() ||
      assembly.adapterDescriptorDigest.empty() ||
      assembly.assemblerDescriptorDigest.empty() || assembly.backendAbi.empty() ||
      assembly.nodeIndices.empty() || assembly.expectedInputs.empty() ||
      assembly.expectedOutputs.empty() || assembly.precision.empty() ||
      assembly.quantization.empty() || assembly.layout.empty() ||
      assembly.padding.empty() || assembly.maxSourceBytes == 0 ||
      assembly.maxAssembledBytes == 0 || assembly.maxNodes == 0) {
    return "DI_PROVIDER_ASSEMBLY_IDENTITY_INCOMPLETE";
  }
  // A tensor-parallel role assembles the same artifact and then re-targets its spec at the
  // parent runner: the file on disk is one rank's model, but what executes is the entry
  // table behind it. The sealed contract still names the backend it was assembled for, so
  // accepting the parent backend here is a declared exception rather than a loosened check
  // -- and it only applies when the spec actually carries a table.
  const bool tensorParallelBackend =
    spec.backend == "native-qwen-tensor" &&
    spec.metadata.count("tensorParallelEntries") != 0 &&
    spec.metadata.count("tensorParallelEntryRoot") != 0;
  if (tensorParallelBackend) {
    const auto childBackend = metadataValue(spec, {"tensorParallelChildBackend"});
    if (assembly.adapterId != "qwen" || childBackend != assembly.backend ||
        (childBackend != "onnxruntime" && childBackend != "onnxruntime-cpu" &&
         childBackend != "onnxruntime-cuda"))
      return "DI_PROVIDER_ASSEMBLY_CHILD_BACKEND_MISMATCH";
    std::vector<NativeExecutionStepSpec> roleSteps;
    for (const auto& step : projection.plan.steps)
      if (step.unitId == assembly.selectedRole) roleSteps.push_back(step);
    if (roleSteps.empty() || spec.entryContract ||
        metadataValue(spec, {"tensorParallelSteps"}) != qwen::qwenTpStepDeclarationJson(roleSteps))
      return "DI_PROVIDER_ASSEMBLY_STEP_CONTRACT_MISMATCH";
  }
  bool sourceProgram = false;
  try {
    auto expected = spec;
    expected.metadata.erase("sourceEntryProgram");
    sourceProgram = detail::bindNativeSourceProgramEntries(projection, expected);
    if (spec.deferDependencyInputWarmup ||
        ((sourceProgram || spec.metadata.count(NATIVE_ONNX_ENTRY_TABLE) == 0) &&
         spec.dependencyInputWarmupEntries != expected.dependencyInputWarmupEntries))
      return "DI_PROVIDER_SOURCE_PROGRAM_ENTRY_MISMATCH";
    if (sourceProgram && metadataValue(spec, {"sourceEntryProgram"}) !=
                         expected.metadata.at("sourceEntryProgram"))
      return "DI_PROVIDER_SOURCE_PROGRAM_ENTRY_MISMATCH";
    if (!sourceProgram && spec.metadata.count("sourceEntryProgram") != 0)
      return "DI_PROVIDER_SOURCE_PROGRAM_ENTRY_MISMATCH";
  }
  catch (const std::exception&) {
    return "DI_PROVIDER_SOURCE_PROGRAM_ENTRY_MISMATCH";
  }
  const bool canonicalEntries = std::any_of(projection.plan.steps.begin(), projection.plan.steps.end(),
    [](const auto& step) { return !step.onnxNodeIndices.empty(); });
  if (canonicalEntries || spec.metadata.count(NATIVE_ONNX_ENTRY_TABLE) != 0) {
    try {
      if (sourceProgram || !canonicalEntries || tensorParallelBackend)
        return "DI_PROVIDER_ASSEMBLY_ENTRY_TABLE_MISMATCH";
      validateNativeOnnxEntryTable(projection, spec);
      if (spec.dependencyInputWarmupEntries !=
          nativeDependencyInputEntries(projection.plan, spec.role))
        return "DI_PROVIDER_ASSEMBLY_ENTRY_TABLE_MISMATCH";
    }
    catch (const std::exception&) {
      return "DI_PROVIDER_ASSEMBLY_ENTRY_TABLE_MISMATCH";
    }
  }
  else if (!sourceProgram &&
           (spec.entryContract || (!projection.plan.steps.empty() && !tensorParallelBackend))) {
    try {
      auto expected = spec;
      expected.entryContract.reset();
      const bool wholeRegion = detail::bindNativeWholeRegionEntry(projection, expected);
      if (!wholeRegion || wholeRegion != static_cast<bool>(spec.entryContract) ||
          (wholeRegion && !(*spec.entryContract == *expected.entryContract)))
        return "DI_PROVIDER_WHOLE_REGION_ENTRY_MISMATCH";
    }
    catch (const std::exception&) {
      return "DI_PROVIDER_WHOLE_REGION_ENTRY_MISMATCH";
    }
  }
  if (spec.role != assembly.selectedRole ||
      (spec.backend != assembly.backend && !tensorParallelBackend) ||
      spec.path.empty()) {
    return "DI_PROVIDER_ASSEMBLY_RUNNER_MISMATCH";
  }
  const std::filesystem::path modelPath(spec.path);
  if (!modelPath.is_absolute() || modelPath.filename() != "model.onnx") {
    return "DI_PROVIDER_ASSEMBLY_PATH_UNSAFE";
  }
  for (const auto& part : modelPath) {
    if (part == "..") {
      return "DI_PROVIDER_ASSEMBLY_PATH_UNSAFE";
    }
  }
  const auto matches = [&spec] (
    std::initializer_list<const char*> keys, const std::string& expected) {
    const auto actual = metadataValue(spec, keys);
    return !actual.empty() && actual == expected;
  };
  if (!matches({"fragmentDigest", "fragment_digest"},
               assembly.artifactDigest) ||
      !matches({"recipeDigest", "recipe_digest"}, assembly.recipeDigest) ||
      !matches({"modelManifestDigest", "model_manifest_digest"},
               assembly.modelManifestDigest) ||
      !matches({"artifactProfileDigest", "artifact_profile_digest"},
               assembly.artifactProfileDigest) ||
      !matches({"graphDigest", "graph_digest"}, assembly.graphDigest) ||
      !matches({"canonicalInitializerDigest", "canonical_initializer_digest"},
               assembly.canonicalInitializerDigest) ||
      !matches({"adapterDescriptorDigest", "adapter_descriptor_digest"},
               assembly.adapterDescriptorDigest) ||
      !matches({"assemblerDescriptorDigest", "assembler_descriptor_digest"},
               assembly.assemblerDescriptorDigest) ||
      !matches({"backendAbi", "backend_abi"}, assembly.backendAbi) ||
      !matches({"precision"}, assembly.precision) ||
      !matches({"quantization"}, assembly.quantization) ||
      !matches({"layout"}, assembly.layout) ||
      !matches({"padding"}, assembly.padding) ||
      !matches({"maxSourceBytes", "max_source_bytes"},
               std::to_string(assembly.maxSourceBytes)) ||
      !matches({"maxAssembledBytes", "max_assembled_bytes"},
               std::to_string(assembly.maxAssembledBytes)) ||
      !matches({"maxNodes", "max_nodes"},
               std::to_string(assembly.maxNodes))) {
    return "DI_PROVIDER_ASSEMBLY_METADATA_MISMATCH";
  }
  if (projection.automaticShapeSeed) {
    try {
      const auto actual = readAutomaticOnnxRunnerIo(spec);
      if (!actual || actual->canonicalJson() !=
          automaticOnnxIoContractForProjection(projection).canonicalJson())
        return "DI_PROVIDER_AUTOMATIC_IO_MISMATCH";
    }
    catch (const std::invalid_argument&) {
      return "DI_PROVIDER_AUTOMATIC_IO_MISMATCH";
    }
    catch (const NativeJson::exception&) {
      return "DI_PROVIDER_AUTOMATIC_IO_MISMATCH";
    }
  }
  else if (spec.metadata.count("automaticIoContract") != 0) {
    return "DI_PROVIDER_AUTOMATIC_IO_MISMATCH";
  }
  return std::nullopt;
}

std::string
digestIdentityFields(const std::string& domain,
                     const std::vector<std::string>& fields)
{
  std::ostringstream canonical;
  canonical << domain;
  for (const auto& field : fields) {
    canonical << "\n" << field.size() << ":" << field;
  }
  const auto value = canonical.str();
  return sha256TensorBytes(
    std::vector<std::uint8_t>(value.begin(), value.end()));
}

std::string
stateTensorContractIdentity(const NativeSelectionRoleV3& assembly,
                            const std::string& name,
                            bool input)
{
  const auto& contracts = input ? assembly.expectedInputs : assembly.expectedOutputs;
  const auto found = std::find_if(contracts.begin(), contracts.end(), [&] (const auto& item) {
    return item.name == name;
  });
  if (found == contracts.end() || found->dtype.empty() || found->shape.empty()) {
    throw std::invalid_argument(
      "DI_PROVIDER_DECODE_STATE_CONTRACT_INCOMPLETE");
  }
  std::ostringstream shape;
  for (const auto& dimension : found->shape) {
    const bool numeric = std::holds_alternative<std::int64_t>(dimension);
    const auto text = numeric ? std::to_string(std::get<std::int64_t>(dimension))
                              : std::get<std::string>(dimension);
    shape << (numeric ? 'i' : 's') << text.size() << ":" << text << ";";
  }
  return name + "|" + found->dtype + "|" + shape.str();
}

struct TrustedDecodeStateTemplate
{
  DecodeStateIdentityV1 identity;
  std::string positionPolicyDigest;
};

TrustedDecodeStateTemplate
trustedDecodeStateTemplateFor(
  const NativeSelectionProjectionV3& projection,
  const NativeModelRunnerSpec* runnerSpec,
  const std::string& providerBootId)
{
  if (runnerSpec != nullptr) {
    if (const auto error = validateNativePreparedRunnerSpec(projection, *runnerSpec)) {
      throw std::invalid_argument(*error);
    }
  }
  const auto& assembly = projection.assemblyContract();
  const auto& generation = projection.generationContract;
  if (!generation.enabled || generation.tokenizerDigest.empty() ||
      providerBootId.empty() || projection.provider.empty() ||
      projection.requestId.empty() || projection.attempt == 0 ||
      projection.executionRole.layerBegin >
        std::numeric_limits<std::uint32_t>::max() ||
      projection.executionRole.layerEnd >
        std::numeric_limits<std::uint32_t>::max()) {
    throw std::invalid_argument(
      "DI_PROVIDER_DECODE_STATE_AUTHORITY_INCOMPLETE");
  }
  const auto localState = localGenerationStateNames(projection);

  std::vector<std::string> stateContracts;
  std::vector<std::string> stateComponentDigests;
  stateContracts.reserve(localState.inputs.size() * 2);
  stateComponentDigests.reserve(localState.inputs.size());
  for (std::size_t index = 0; index < localState.inputs.size(); ++index) {
    const auto input = stateTensorContractIdentity(
      assembly, localState.inputs[index], true);
    const auto output = stateTensorContractIdentity(
      assembly, localState.outputs[index], false);
    stateContracts.push_back(input);
    stateContracts.push_back(output);
    stateComponentDigests.push_back(digestIdentityFields(
      "NDNSF-DI-STATE-COMPONENT-V1", {input, output}));
  }

  TrustedDecodeStateTemplate result;
  auto& identity = result.identity;
  identity.modelDigest = assembly.modelManifestDigest;
  identity.graphSemanticDigest = assembly.graphDigest;
  identity.artifactDigest = assembly.artifactDigest;
  identity.adapterDigest = assembly.adapterDescriptorDigest;
  identity.tokenizerDigest = generation.tokenizerDigest;
  identity.runnerDigest = digestIdentityFields(
    "NDNSF-DI-RUNNER-V1",
    {assembly.assemblerDescriptorDigest, assembly.canonicalInitializerDigest,
     assembly.backend, assembly.backendAbi, assembly.artifactDigest});
  identity.roleName = projection.executionRole.roleId;
  identity.roleSplitDigest = assembly.recipeDigest;
  identity.layerBegin = static_cast<std::uint32_t>(
    projection.executionRole.layerBegin);
  identity.layerEnd = static_cast<std::uint32_t>(
    projection.executionRole.layerEnd);
  // Prefix/count/position are intentionally unbound in this static template.
  // NativeEpochCoordinator derives all three from admitted token lineage.
  identity.prefixDigest.clear();
  identity.prefixTokenCount = 0;
  identity.positionDigest.clear();
  identity.precision = assembly.precision;
  identity.layoutDigest = assembly.artifactProfileDigest;
  identity.stateSchemaDigest = digestIdentityFields(
    "NDNSF-DI-STATE-SCHEMA-V1", stateContracts);
  identity.stateComponentDigests = std::move(stateComponentDigests);
  identity.runtimeAbiDigest = digestIdentityFields(
    "NDNSF-DI-RUNTIME-ABI-V1", {assembly.backend, assembly.backendAbi});
  identity.securityDomainDigest = projection.securityPolicySnapshotDigest;
  identity.providerIdentity = projection.provider;
  identity.providerBootId = providerBootId;
  identity.stateInferenceEpoch = 0;
  identity.predecessorInferenceEpoch = std::nullopt;
  identity.cacheEpoch = 1;
  identity.requestId = projection.requestId;
  identity.attemptEpoch = projection.attempt;
  identity.generationId = generation.generationId.empty()
    ? projection.requestId + ":generation:" +
      std::to_string(projection.attempt)
    : generation.generationId;
  result.positionPolicyDigest = digestIdentityFields(
    "NDNSF-DI-POSITION-POLICY-V1",
    {assembly.adapterDescriptorDigest, generation.tokenInputName,
     assembly.graphDigest});
  return result;
}

ProtectedResidentIdentityV1
protectedResidentIdentityFor(const NativeSelectionProjectionV3& projection,
                             const ProtectedRuntime& runtime,
                             const std::string& providerBootId)
{
  ProtectedResidentIdentityV1 identity;
  identity.provider = projection.provider;
  identity.providerBootId = providerBootId;
  identity.role = projection.executionRole.roleId;
  identity.modelManifestDigest = projection.assemblyContract().modelManifestDigest;
  identity.graphDigest = projection.assemblyContract().graphDigest;
  identity.initializerDigest = projection.assemblyContract().canonicalInitializerDigest;
  identity.artifactDigest = projection.assemblyContract().artifactDigest;
  identity.recipeDigest = projection.assemblyContract().recipeDigest;
  identity.backend = projection.assemblyContract().backend;
  identity.backendAbi = projection.assemblyContract().backendAbi;
  identity.protectionEpoch = projection.selectedRoleContract().protectionEpoch;
  identity.planCoreDigest = projection.planCoreDigest;
  identity.planDigest = projection.planDigest;
  identity.securityPolicySnapshotDigest = projection.securityPolicySnapshotDigest;
  identity.grantDigest = projection.grantDigest;
  identity.fencingToken = runtime.binding().fencingToken;
  identity.revocationSequence = runtime.binding().revocationSequence;
  return identity;
}

std::optional<std::string>
validateProtectedRuntimeBinding(
  const NativeSelectionProjectionV3& projection,
  const ProtectedRuntime& runtime,
  const std::shared_ptr<ProviderGroupCoordinator>& groupCoordinator,
  const std::string& expectedProviderBootId,
  const std::string& expectedFencingToken,
  const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope bindingWork(statistics, "protected-binding-validate", NativeWorkKind::LOCAL);
  const auto& binding = runtime.binding();
  std::set<std::string> mayPublish;
  std::set<std::string> mustFetch;
  std::map<std::string, std::string> mayPublishConsumers;
  std::map<std::string, std::string> mustFetchProducers;
  for (const auto& endpoint : projection.dataflow.mayPublish) {
    mayPublish.insert(endpoint.endpointDigest);
    mayPublishConsumers[endpoint.endpointDigest] = endpoint.consumerRole;
  }
  for (const auto& endpoint : projection.dataflow.mustFetch) {
    // APPLICATION_INPUT is request-backed and has no Provider producer.  It
    // is authenticated and pre-satisfied by initialInputsFromRequest at the
    // selected ingress role, so it is not a protected inter-role dataflow
    // endpoint and must not be converted into an empty producer binding.
    if (endpoint.sourceKind == "APPLICATION_INPUT" ||
        endpoint.operation == "APPLICATION_INPUT") {
      continue;
    }
    mustFetch.insert(endpoint.endpointDigest);
    mustFetchProducers[endpoint.endpointDigest] = endpoint.producerRole;
  }
  if (!projection.hasGrantBinding || expectedProviderBootId.empty() ||
      expectedFencingToken.empty() || binding.provider != projection.provider ||
      binding.role != projection.executionRole.roleId ||
      binding.requestId != projection.requestId ||
      binding.attempt != projection.attempt ||
      binding.planCoreDigest != projection.planCoreDigest ||
      binding.planDigest != projection.planDigest ||
      binding.securityPolicySnapshotDigest !=
        projection.securityPolicySnapshotDigest ||
      binding.protectionEpoch != projection.selectedRoleContract().protectionEpoch ||
      binding.grantName != projection.grantName ||
      binding.grantDigest != projection.grantDigest ||
      binding.providerBootId != expectedProviderBootId ||
      binding.fencingToken != expectedFencingToken ||
      binding.compactDataflow.has_value() != projection.dataflow.endpointRange.has_value() ||
      (binding.compactDataflow &&
       binding.compactDataflow->dataflowDigest != projection.dataflow.dataflowDigest) ||
      binding.mayPublishEndpointDigests != mayPublish ||
      binding.mustFetchEndpointDigests != mustFetch ||
      binding.mayPublishConsumerByEndpoint != mayPublishConsumers ||
      binding.mustFetchProducerByEndpoint != mustFetchProducers) {
    return "DI_PROTECTED_RUNTIME_BINDING_MISMATCH";
  }
  if (groupCoordinator && groupCoordinator->hasCapability()) {
    const auto& capability = groupCoordinator->capability();
    if (binding.capabilityDigest != capability.capabilityDigest ||
        binding.groupId != capability.groupId ||
        binding.groupEpoch != capability.epoch ||
        binding.epochKeyId != capability.epochKeyId ||
        capability.requestId != projection.requestId ||
        capability.attemptId !=
          "attempt-" + std::to_string(projection.attempt) ||
        capability.planDigest != projection.planDigest) {
      return "DI_PROTECTED_CAPABILITY_BINDING_MISMATCH";
    }
  }
  else if (!binding.capabilityDigest.empty() || !binding.groupId.empty() ||
           binding.groupEpoch != 0 || !binding.epochKeyId.empty()) {
    return "DI_PROTECTED_CAPABILITY_BINDING_MISMATCH";
  }
  return std::nullopt;
}

std::optional<std::string> validateFixedProviderOwnership(
  const NativeSelectionProjectionV3& projection,
  const std::shared_ptr<ProviderGroupCoordinator>& coordinator)
{
  if (coordinator && coordinator->hasCapability()) {
    const auto& members = coordinator->capability().orderedMembers;
    const auto localMember = std::find_if(members.begin(), members.end(),
      [&](const auto& member) { return member.provider == projection.provider; });
    if (localMember == members.end() || localMember->offerDigest != projection.offerDigest ||
        std::any_of(members.begin(), members.end(), [](const auto& member) {
          return ndn::Name(member.provider) != ndn::Name(member.endpointPrefix);
        }))
      return "DI_PROVIDER_GROUP_MEMBER_MISMATCH";
  }
  if (projection.providerOwnership().empty()) {
    if (std::any_of(projection.plan.dependencies.begin(), projection.plan.dependencies.end(),
                    isSharedTensorPartial)) return "DI_FIXED_PROVIDER_OWNERSHIP_MISMATCH";
    return std::nullopt;
  }
  const auto& owners = projection.providerOwnership();
  const auto local = owners.find(projection.executionRole.roleId);
  if (local == owners.end() || local->second != projection.provider ||
      (projection.grantLeaseScope && projection.grantLeaseScope->providerByRole != owners))
    return "DI_FIXED_PROVIDER_OWNERSHIP_MISMATCH";
  for (const auto* endpoints : {&projection.dataflow.mayPublish, &projection.dataflow.mustFetch}) {
    for (const auto& endpoint : *endpoints) {
      if (endpoint.sourceKind != "ROLE") continue;
      if (!coordinator || !coordinator->hasCapability()) return "DI_FIXED_PROVIDER_GROUP_MISSING";
      const auto& members = coordinator->capability().orderedMembers;
      const auto producer = owners.find(endpoint.producerRole);
      if (producer == owners.end()) return "DI_FIXED_PROVIDER_OWNERSHIP_MISMATCH";
      const auto member = std::find_if(members.begin(), members.end(),
        [&](const auto& item) { return item.provider == producer->second; });
      if (member == members.end() || member->rank != endpoint.producerRank ||
          member->endpointPrefix != endpoint.producerNamespace)
        return "DI_FIXED_PROVIDER_ENDPOINT_MISMATCH";
      const bool shared = endpoint.operation == "TENSOR_PARTIAL" &&
                          endpoint.consumerRoles.size() > 1;
      std::set<std::string> consumerRanks;
      for (const auto& consumer : endpoint.consumerRoles) {
        const auto owner = owners.find(consumer);
        if (owner == owners.end()) return "DI_FIXED_PROVIDER_OWNERSHIP_MISMATCH";
        const auto receiver = std::find_if(members.begin(), members.end(),
          [&](const auto& item) { return item.provider == owner->second; });
        if (receiver == members.end()) return "DI_FIXED_PROVIDER_OWNERSHIP_MISMATCH";
        if (shared) consumerRanks.insert(std::to_string(receiver->rank));
      }
      if (shared) {
        try {
          const auto operation = coordinator->capability().operation(endpoint.round);
          if (operation.kind != endpoint.operation ||
              operation.producerRanks != std::vector<std::string>{std::to_string(member->rank)} ||
              std::set<std::string>(operation.consumerRanks.begin(),
                                    operation.consumerRanks.end()) != consumerRanks) {
            return "DI_FIXED_PROVIDER_ENDPOINT_MISMATCH";
          }
        }
        catch (const std::exception&) {
          return "DI_FIXED_PROVIDER_ENDPOINT_MISMATCH";
        }
      }
    }
  }
  return std::nullopt;
}

void
publishConversationStateReady(
  ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
  const NativeSelectionProjectionV3& projection, const ConversationStateBinding& binding,
  const std::string& scope, const std::shared_ptr<NativeWorkStatistics>& statistics,
  const char* reason)
{
  const auto& parent = *projection.conversationStateReference;
  boost::property_tree::ptree ready;
  ready.put("schema", "ndnsf-di-conversation-state-ready-v1");
  ready.put("requestId", projection.requestId);
  ready.put("attemptEpoch", projection.attempt);
  ready.put("generationId", projection.generationContract.generationId);
  ready.put("planDigest", projection.planDigest);
  ready.put("conversationId", parent.conversationId);
  ready.put("contextEpoch", parent.contextEpoch);
  ready.put("serviceName", parent.serviceName);
  ready.put("planRoleMapDigest", parent.planRoleMapDigest);
  ready.put("checkpointDigest", parent.checkpointDigest);
  ready.put("roleName", parent.roleName);
  ready.put("roleReceiptDigest", parent.roleReceiptDigest);
  ready.put("providerIdentity", ctx.localProvider().toUri());
  ready.put("providerBootId", binding.identity.providerBootId);
  ready.put("cacheEpoch", binding.identity.cacheEpoch);
  ready.put("ready", true);
  ready.put("reason", reason);
  ready.put("residency", "GPU_RESIDENT");
  std::ostringstream encoded;
  boost::property_tree::write_json(encoded, ready, false);
  const auto payload = encoded.str();
  NativeWorkScope submit(statistics, "conversation-control-publish-submit",
    NativeWorkKind::UNCLASSIFIED);
  ctx.publish(scope, ndn::Name("/ndnsf-di/conversation/ready"),
    ndn::Buffer(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()),
    detail::makeCollaborationWorkObserver(statistics));
  submit.finish();
  std::ostringstream record;
  record << "NDNSF_DI_CONVERSATION_STATE event=state-ready-published"
         << " requestId=" << projection.requestId << " conversationId=" << parent.conversationId
         << " contextEpoch=" << parent.contextEpoch << " role=" << parent.roleName;
  logRuntimeInfo(record.str());
}

bool canCacheFixedProviderCover(const NativeSelectionProjectionV3& projection)
{
  if (!projection.providerOwnership().empty()) return true;
  // Legacy complete V3 has no peer ownership table. It can still execute,
  // but cannot create a reusable complete template with invented peer owners.
  const auto& local = projection.selectedRoleContract().selectedRole;
  const auto localOnly = [&](const auto& roles) {
    return std::all_of(roles.begin(), roles.end(), [&](const auto& role) { return role == local; });
  };
  for (const auto& dependency : projection.plan.dependencies)
    if (!localOnly(dependency.producers) || !localOnly(dependency.consumers)) return false;
  for (const auto* endpoints : {&projection.dataflow.mayPublish, &projection.dataflow.mustFetch})
    for (const auto& endpoint : *endpoints)
      if ((endpoint.sourceKind == "ROLE" && endpoint.producerRole != local) || !localOnly(endpoint.consumerRoles)) return false;
  return true;
}

struct NativeAuthenticatedGenerationConfig
{
  bool enabled = false;
  std::size_t maxEpochs = 0;
  std::string tokenInputName;
  std::vector<std::string> stateInputNames;
  std::vector<std::string> stateOutputNames;
  std::set<std::int64_t> eosTokenIds;
  std::string samplingDigest;
  std::string samplingMode = "Greedy";
  double samplingTemperature = 0.0;
  std::size_t samplingTopK = 1;
  double samplingTopP = 1.0;
  double samplingRepetitionPenalty = 1.0;
  std::uint64_t samplingSeed = 1'750'001;
  std::vector<std::string> stopStrings;
  std::function<std::string(const std::vector<std::int64_t>&)> textDecoder;
  std::function<std::string(const std::vector<std::int64_t>&, bool)> stableTextDecoder;
  bool requireTextOutput = false;
  std::vector<std::int64_t> committedPrefixTokenIds;
};

NativeAuthenticatedGenerationConfig
generationConfigFromAuthenticatedRequest(
  const NativeProviderHandlerConfig& base,
  const std::optional<NativeSelectionProjectionV3>& projection)
{
  NativeAuthenticatedGenerationConfig result{
    base.enableNativeEpochCoordinator,
    base.maxGenerationEpochs,
    base.generationTokenInputName,
    base.generationStateInputNames,
    base.generationStateOutputNames,
    base.generationEosTokenIds,
    base.generationSamplingDigest,
    base.generationSamplingMode,
    base.generationSamplingTemperature,
    base.generationSamplingTopK,
    base.generationSamplingTopP,
    base.generationSamplingRepetitionPenalty,
    base.generationSamplingSeed,
    base.generationStopStrings,
    base.generationTextDecoder,
    {},
    base.requireGenerationTextOutput,
    base.generationCommittedPrefixTokenIds,
  };
  if (projection && projection->generationContract.enabled) {
    const auto& sealed = projection->generationContract;
    const auto localState = localGenerationStateNames(*projection);
    result.enabled = true;
    if (sealed.mode == "TOKEN_FINAL" && projection->dataflow.terminalResponseOwner)
      result.requireTextOutput = true;
    result.maxEpochs = sealed.maxGeneratedTokens;
    result.tokenInputName = sealed.tokenInputName;
    result.stateInputNames = localState.inputs;
    result.stateOutputNames = localState.outputs;
    result.eosTokenIds = std::set<std::int64_t>(
      sealed.eosTokenIds.begin(), sealed.eosTokenIds.end());
    result.samplingDigest = sealed.samplingDigest;
    result.samplingMode = sealed.samplingMode;
    result.samplingTemperature = sealed.samplingTemperature;
    result.samplingTopK = static_cast<std::size_t>(sealed.samplingTopK);
    result.samplingTopP = sealed.samplingTopP;
    result.samplingRepetitionPenalty = sealed.samplingRepetitionPenalty;
    result.samplingSeed = sealed.samplingSeed;
    result.stopStrings = sealed.stopStrings;
    result.committedPrefixTokenIds = sealed.committedPrefixTokenIds;
  }
  return result;
}

namespace {

// Owns the outcomes and leases for one selected Provider role.
struct NativeProviderInvocation : std::enable_shared_from_this<NativeProviderInvocation>
{
  using Context = ndn_service_framework::ServiceProvider::CollaborationContext;

  NativeProviderInvocation(std::shared_ptr<const NativeProviderHandlerConfig> config,
                           std::shared_ptr<NativeProviderHandlerState> state,
                           Context& context, bool streamedRequest)
    : config(std::move(config))
    , state(std::move(state))
    , ctx(context)
    , streamedRequest(streamedRequest)
    , statisticsObserver(this->config->requestStatisticsObserver)
  {
    if (statisticsObserver && *statisticsObserver) {
      requestStatistics.emplace();
      requestStatistics->workStatistics = makeNativeWorkStatistics();
      requestStatistics->startedProcessCpuNs = detail::nativeProcessCpuTimeNs();
      requestStatistics->startedSteadyNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    }
  }

  ~NativeProviderInvocation()
  {
    epochCoordinator.reset();
    drainApplicationIo();
    if (generationCompletion) {
      // A closed Core invocation discards its continuation on the handler
      // executor. Retire its local authority without publishing a response.
      try {
        if (protectedRuntime) protectedRuntime->cancel("deferred generation closed");
      }
      catch (...) {
        // FailedClosed is sufficient for local authorization.
      }
      try {
        if (deferredAttempt) state->attemptAuthority.cancel(*deferredAttempt);
        completeExecutionLease();
      }
      catch (...) {
        // The lease table retains its original expiration bound.
      }
      if (requestStatistics) {
        try {
          requestStatistics->failureReason = "deferred generation closed before settlement";
        }
        catch (...) {
          // Statistics must not delay retirement.
        }
      }
    }
    reportStatistics();
    if (localAttempt) {
      try {
        if (!localDispatchSucceeded && localAttemptAuthority)
          state->attemptAuthority.cancel(*localAttemptAuthority);
        localAttempt->finishRole(ctx.role(), localDispatchSucceeded);
        completeExecutionLease();
      }
      catch (...) {
        // Scope exit must preserve the already reported work failure.
      }
    }
  }

  void
  drainApplicationIo() noexcept
  {
    if (auto io = std::exchange(applicationNetworkIo, {})) {
      io->cancelPendingPrefetches();
      io->drainPendingPrefetches();
    }
  }

  void
  advanceGeneration()
  {
    const detail::ScopedFixedAssignmentWork fixedWork(
      ctx.sessionId(), "provider-generation-continuation");
    const auto workStatistics = requestStatistics ? requestStatistics->workStatistics : nullptr;
    NativeWorkScope work(workStatistics, "provider-generation-continuation",
                         NativeWorkKind::UNCLASSIFIED);
    try {
      if (!epochCoordinator->advanceWithOwnedWork([this] {
            auto turn = std::make_shared<GenerationTurn>(shared_from_this());
            auto ready = ctx.deferOwnedWork([turn](Context&) {
              auto self = std::exchange(turn->owner, {});
              self->advanceGeneration();
            });
            turn->armed = true;
            return ready;
          })) {
        return;
      }
      auto result = epochCoordinator->takeResult();
      epochCoordinator.reset();
      generationCompletion(std::move(result));
      generationCompletion = {};
      drainApplicationIo();
    }
    catch (const std::exception& error) {
      if (retireGeneration()) {
        if (requestStatistics) statisticsError = std::current_exception();
        // Core owns the failed terminal result. The retained handler turn owns teardown.
        throw;
      }
      epochCoordinator.reset();
      drainApplicationIo();
      generationCompletion = {};
      handleFailure(error, true);
      // Core must retire the step even if its submission had already reserved a resume.
      throw;
    }
  }

  bool
  retireGeneration() noexcept
  {
    if (generationRetiring) return true;
    if (!epochCoordinator) return false;
    try {
      std::function<void()> release = [owner = shared_from_this()] {};
      generationRetiring = epochCoordinator->retireOwnedWork(
        [submit = ownedWork, release = std::move(release)]() mutable {
          submit(std::move(release));
        });
      if (generationRetiring) {
        logProviderBoundaryStdout("EPOCH_COORDINATOR_RETIRING", stageRequestId,
                                  ctx.localProvider().toUri(), ctx.role());
      }
    }
    catch (...) {
      // The private role worker still supports synchronous teardown if reservation fails.
    }
    return generationRetiring;
  }

  struct GenerationTurn
  {
    explicit GenerationTurn(std::shared_ptr<NativeProviderInvocation> invocation)
      : owner(std::move(invocation))
    {
    }

    ~GenerationTurn()
    {
      if (armed && owner) owner->retireGeneration();
    }

    std::shared_ptr<NativeProviderInvocation> owner;
    bool armed = false;
  };

  void handleFailure(const std::exception& exc, bool requireCurrentWork = false);

  void
  completeExecutionLease()
  {
    state->completeExecutionLease(activatedLeaseId,
                                  activatedProviderEpoch,
                                  activatedRequester,
                                  activatedRole,
                                  expectedProviderRoles,
                                  activatedLeaseDeadline,
                                  completedLocalPlan);
    activatedLeaseId.clear();
  }

  void
  failInvocation(const std::string& reason)
  {
    if (reportedFailure) {
      return;
    }
    // A local selection status does not terminate the requester's stream
    // or unary invocation. Reuse Core's selected-request terminal owner.
    reportedFailure = reason;
    if (cancellationMonitor) cancellationMonitor->finish();
    try {
      ctx.fail(reason);
      if (cancellationMonitor && cancellationMonitor->cancelled()) {
        // The publisher was fenced without sending an early failure Response.
        // Release this role's execution slot after its drain proof; the user
        // owns the already-cancelled terminal and clears its request afterward.
        ctx.completeRole();
        return;
      }
      if (streamedRequest && ctx.assignment().ownsStreamTerminal) {
        ctx.failStream(ndn_service_framework::StreamedInvocationErrorCode::ProviderFailure,
                       reason);
      }
      else {
        ctx.publishFinalFailureResponse({}, reason);
      }
    }
    catch (const std::exception& error) {
      // Keep the original execution failure and its cleanup authoritative.
      // Never bypass a stream terminal fence with a unary response retry.
      logRuntimeError(std::string("NDNSF_DI_FAILURE_NOTIFICATION_REJECTED reason=") +
                      reason + " notification=" + error.what());
    }
  }

  void
  reportStatistics() noexcept
  {
    if (requestStatistics) {
      try {
        auto& statistics = *requestStatistics;
        // Only fill the finish in if the handler did not already record one. The handler
        // stamps it at the end of its own work, before any wait that exists only because the
        // requester asked for a handoff; overwriting here would make the interval end at
        // teardown instead, which is after the requester has already finished -- exactly the
        // false "provider was slower" this check reported.
        if (statistics.finishedSteadyNs == 0) {
          statistics.finishedSteadyNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
          statistics.finishedProcessCpuNs = detail::nativeProcessCpuTimeNs();
        }
        statistics.requestId = stageRequestId.empty() ? ctx.sessionId() : stageRequestId;
        statistics.planDigest = stagePlanDigest;
        statistics.provider = ctx.localProvider().toUri();
        statistics.providerBootId = config->providerBootId;
        statistics.role = ctx.role();
        statistics.attemptEpoch = stageAttemptEpoch.empty() ? 0 : std::stoull(stageAttemptEpoch);
        statistics.stoppedByUpstream = executionStopped;
        if (statisticsError) {
          try {
            std::rethrow_exception(statisticsError);
          }
          catch (const std::exception& error) {
            statistics.failureReason = error.what();
          }
          catch (...) {
            statistics.failureReason = "non-standard exception";
          }
        }
        else if (reportedFailure) {
          statistics.failureReason = *reportedFailure;
        }
        (*statisticsObserver)(statistics);
      }
      catch (...) {
        // Missing statistics cannot change an admitted response or cleanup.
      }
    }
  }

  struct RoleCompletion
  {
    std::string role;
    std::string planDigest;
    std::optional<std::uint64_t> selectionAttempt;
    std::optional<ExecutionAttemptKey> executionAttempt;
    std::shared_ptr<DependencyIo> io;
    std::function<bool()> localWorkCurrent;
    std::function<void()> executionGuard;
    std::function<void()> reportExecutionDone;
    std::optional<bool> sealedTerminalOwner;
    std::size_t roleOutputCount;
    bool localFullPlan;
    bool terminalRole;
  };

  void
  completeRole(const RoleCompletion& completion,
               std::optional<std::vector<std::uint8_t>> finalPayload,
               std::size_t eventsPublished)
  {
    const auto& [role, requestPlanDigest, selectionAttempt, executionAttempt, io,
                 localWorkCurrent, executionGuard, reportExecutionDone, sealedTerminalOwner,
                 roleOutputCount, localFullPlan, terminalRole] = completion;
    const auto workStatistics = requestStatistics ? requestStatistics->workStatistics : nullptr;
    logProviderCapacity(ctx.sessionId(),
                        role,
                        "after_complete",
                        state->runtime.snapshot());
    if (protectedRuntime) {
      executionGuard();
      protectedRuntime->complete();
    }
    if (localAttempt) {
      localAttempt->markComputed(role);
      if (sealedTerminalOwner.value_or(false)) localAttempt->awaitComputed(localWorkCurrent);
    }
    if (ctx.assignment().scopeKeys.count(detail::NATIVE_EXACT_RETENTION_SCOPE)) {
      if (!selectionAttempt || !io || ctx.isStreamed() ||
          (terminalRole && !finalPayload))
        throw std::runtime_error("DI_EXACT_RETENTION_CONTEXT_MISMATCH");
      if (auto* cancellable = dynamic_cast<PromptCancellableDependencyIo*>(io.get()))
        cancellable->drainPendingPrefetches();
      settleExactPacketRetention(ctx,
        {ctx.sessionId(), *selectionAttempt, role, requestPlanDigest},
        terminalRole, localWorkCurrent);
    }
    if (executionAttempt && (!localAttempt || sealedTerminalOwner.value_or(false)) &&
        !state->attemptAuthority.complete(*executionAttempt)) {
      std::ostringstream record;
      record << "NDNSF_DI_EXECUTION_ATTEMPT"
             << " decision=reject"
             << " reason=DI_ATTEMPT_DUPLICATE_TERMINAL"
             << " requestId=" << executionAttempt->requestId
             << " attemptEpoch=" << executionAttempt->attemptEpoch;
      logRuntimeWarn(record.str());
      completeExecutionLease();
      // A stale, cancelled or already-terminal attempt cannot claim another
      // requester terminal response.
      ctx.fail("DI_ATTEMPT_DUPLICATE_TERMINAL");
      return;
    }
    if (cancellationMonitor) cancellationMonitor->finish();
    completeExecutionLease();
    reportExecutionDone();
    if (nativeTraceEnabled()) {
      std::ostringstream record;
      record << "NDNSF_DI_NATIVE_FINAL_RESPONSE_DECISION"
             << " session=" << ctx.sessionId()
             << " role=" << role
             << " role_outputs=" << roleOutputCount
             << " local_full_plan="
             << (localFullPlan ? "true" : "false")
             << " final_scope=" << config->finalResponseScope
             << " has_payload=" << (finalPayload ? "true" : "false");
      logRuntimeInfo(record.str());
    }
    {
      std::ostringstream record;
      record << "NDNSF_DI_NATIVE_PROVIDER_EXECUTION_COMPLETED"
             << " requestId=" << ctx.sessionId()
             << " attemptEpoch=" << (executionAttempt
                   ? executionAttempt->attemptEpoch
                   : (selectionAttempt ? *selectionAttempt : 1))
             << " epochMs=" << std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count()
             << " provider=" << ctx.localProvider().toUri()
             << " planDigest=" << requestPlanDigest;
      logRuntimeEvidence(record.str());
    }
    if (finalPayload && sealedTerminalOwner.value_or(true)) {
      // The conversation receipt is published before this point, so the
      // requester can authorize the promotion without seeing a terminal
      // response first.  Keep the terminal response behind the authenticated
      // commit/finalize gate; an invalid control must fail the request rather
      // than expose a successful terminal result.
      const std::vector<std::pair<std::string, std::string>> completionTimingFields = {
        {"executionRole", role},
        {"providerName", ctx.localProvider().toUri()}};
      // Report the request as finished before waiting on anything caused by the requester.
      //
      // A handoff turn makes the provider wait for the requester to authorize the conversation
      // promotion, and that wait is a round trip to a party whose own interval has already
      // ended by then -- so a provider that stamped its finish after it always looked like the
      // slower side (measured: 5.3 ms over, exactly the promotion round trip). The interval is
      // meant to describe the provider's own work, so it ends when that work ends.
      if (requestStatistics && requestStatistics->finishedSteadyNs == 0) {
        requestStatistics->finishedSteadyNs =
          std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        requestStatistics->finishedProcessCpuNs = detail::nativeProcessCpuTimeNs();
      }
      if (waitConversationPromotion) {
        logRuntimePhase("di-provider", "conversationPromotionWaitBegin", stageRequestId,
          stageAttemptEpoch, completionTimingFields);
        NativeWorkScope promotionWait(workStatistics,
          "provider-conversation-promotion-wait", NativeWorkKind::WAIT);
        waitConversationPromotion();
        promotionWait.finish();
        logRuntimePhase("di-provider", "conversationPromotionWaitEnd", stageRequestId,
          stageAttemptEpoch, completionTimingFields);
      }
      std::unique_lock<std::mutex> terminalCommitLock;
      if (executionCommitMutex)
        terminalCommitLock = std::unique_lock<std::mutex>(*executionCommitMutex);
      // The model content-key lease has already been retired. Terminal transport uses
      // Core's request authority and stream key, not the completed model lease.
      if (executionCommitMutex && !ctx.hasCurrentWorkAuthority())
        throw std::runtime_error("DI_EXECUTION_CANCELLED_OR_EXPIRED");
      if (ctx.isStreamed() &&
          eventsPublished == 0) {
        const ndn::Buffer eventPayload(finalPayload->data(), finalPayload->size());
        if (ctx.publishStreamEvent(eventPayload) == 0) {
          ctx.failStream(ndn_service_framework::StreamedInvocationErrorCode::ProviderFailure,
                         "native streamed event admission failed");
          return;
        }
      }
      logRuntimePhase("di-provider", "finalResponsePublishBegin", stageRequestId,
        stageAttemptEpoch, completionTimingFields);
      ndn::Buffer responsePayload;
      responsePayload.swap(*finalPayload);
      ctx.publishFinalResponse(responsePayload);
      if (kvRestore) kvRestore->retain = true;
      logRuntimePhase("di-provider", "finalResponsePublishEnd", stageRequestId,
        stageAttemptEpoch, completionTimingFields);
      if (selectionAttempt) {
        logProviderStageMarker("EXECUTION_COMPLETED", stageRequestId,
                               ctx.localProvider().toUri(), role,
                               requestPlanDigest,
                               executionStopped ? "stopped" : "observed",
                               executionStopped ? "upstream-stop" : "",
                               stageAttemptEpoch);
        if (!executionStopped) {
          logProviderStageMarker("TERMINAL", stageRequestId,
                                 ctx.localProvider().toUri(), role,
                                 requestPlanDigest, "observed", {},
                                 stageAttemptEpoch);
        }
      }
      if (!sharedSourceNames.empty())
        config->sharedModelSource->complete(sharedSourceNames);
      if (requestStatistics) requestStatistics->completionAdmitted = true;
      localDispatchSucceeded = true;
    }
    else {
      if (terminalRole) {
        // A terminal role that did not produce the sealed final scope is a
        // failed invocation, not a successful role completion.  Completing
        // it here would leave the user waiting for an End/Response that can
        // never be produced.
        if (selectionAttempt) {
          logProviderStageMarker("EXECUTION_COMPLETED", stageRequestId,
                                 ctx.localProvider().toUri(), role,
                                 requestPlanDigest, "failed",
                                 "DI_FINAL_RESPONSE_MISSING",
                                 stageAttemptEpoch);
          logProviderStageMarker("TERMINAL", stageRequestId,
                                 ctx.localProvider().toUri(), role,
                                 requestPlanDigest, "failed",
                                 "DI_FINAL_RESPONSE_MISSING",
                                 stageAttemptEpoch);
        }
        failInvocation("DI_FINAL_RESPONSE_MISSING");
      }
      else {
        // A non-terminal pipeline role has completed its selected work but
        // does not own the user-facing End/Response.  Release only this
        // Provider-side execution slot; terminal ownership remains with the
        // final role and the shared streamed lifecycle.
        //
        // The finish is stamped here for the same reason as on the terminal branch, and here it
        // matters more: a non-terminal role has no response of its own, so without an explicit
        // stamp its interval ended at teardown -- after the promotion round trip it was waiting
        // on. The three moments are distinct and are now recorded as such: execution finished
        // (this stamp), the promotion wait (measured separately), and the handler's lifetime
        // (the scope exit, which no longer overwrites).
        if (requestStatistics && requestStatistics->finishedSteadyNs == 0) {
          requestStatistics->finishedSteadyNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now().time_since_epoch()).count();
          requestStatistics->finishedProcessCpuNs = detail::nativeProcessCpuTimeNs();
        }
        if (waitConversationPromotion) {
          NativeWorkScope promotionWait(workStatistics,
            "provider-conversation-promotion-wait", NativeWorkKind::WAIT);
          waitConversationPromotion();
          promotionWait.finish();
        }
        if (selectionAttempt) {
          logProviderStageMarker("EXECUTION_COMPLETED", stageRequestId,
                                 ctx.localProvider().toUri(), role,
                                 requestPlanDigest,
                                 executionStopped ? "stopped" : "observed",
                                 executionStopped ? "upstream-stop" : "",
                                 stageAttemptEpoch);
        }
        ctx.completeRole();
        if (kvRestore) kvRestore->retain = true;
        // Non-final ranks also complete successfully on terminal token feedback.
        if (!sharedSourceNames.empty())
          config->sharedModelSource->complete(sharedSourceNames);
        if (requestStatistics) requestStatistics->completionAdmitted = true;
        localDispatchSucceeded = true;
      }
    }
  }

  void
  completeGeneration(NativeEpochCoordinatorResult coordinated,
                     const NativeSelectionProjectionV3& selectionProjection,
                     const std::string& executionSessionId,
                     const NativeProviderTimeoutBudget& timeoutBudget,
                     const RoleCompletion& completion)
  {
    const auto& role = completion.role;
    const auto workStatistics = requestStatistics ? requestStatistics->workStatistics : nullptr;
    logProviderBoundaryStdout("EPOCH_COORDINATOR_DONE", stageRequestId,
                              ctx.localProvider().toUri(), role);
    if (config->epochCoordinatorCompletionObserver &&
        *config->epochCoordinatorCompletionObserver) {
      try {
        (*config->epochCoordinatorCompletionObserver)(role, coordinated);
      }
      catch (...) {
        // Observability must not alter native execution semantics.
      }
    }
    executionStopped = coordinated.stoppedByUpstream;
    if (requestStatistics) {
      requestStatistics->hasEpochStatistics = true;
      requestStatistics->epochsExecuted = coordinated.epochsExecuted;
      requestStatistics->eventsPublished = coordinated.eventsPublished;
      requestStatistics->prefixTokensRecomputed = coordinated.prefixTokensRecomputed;
      requestStatistics->runtimeMetrics = std::move(coordinated.runtimeMetrics);
      requestStatistics->cacheObservations = std::move(coordinated.cacheObservations);
      requestStatistics->finalExecutionEvidence = std::move(coordinated.finalExecutionEvidence);
    }
    if (selectionProjection.conversationTurnBinding) {
      if (!coordinated.finalizedRole ||
          !coordinated.finalizedRole->candidateDecodeStateIdentity) {
        throw std::runtime_error(
          "PROVIDER_CONVERSATION_FINAL_STATE_MISSING");
      }
      if (ctx.assignment().scopeKeys.count(
            config->conversationStateKeyScope) == 0) {
        throw std::runtime_error(
          "PROVIDER_CONVERSATION_RECEIPT_SCOPE_MISSING");
      }
      const auto& turn = *selectionProjection.conversationTurnBinding;
      const auto& finalized = *coordinated.finalizedRole;
      const auto& identity = *finalized.candidateDecodeStateIdentity;
      ProviderConversationStateReceiptV1 receipt;
      receipt.conversationId = turn.conversationId;
      receipt.parentContextEpoch = turn.parentContextEpoch;
      receipt.successorContextEpoch = turn.successorContextEpoch;
      receipt.originRequestId = identity.requestId;
      receipt.originGenerationId = identity.generationId;
      receipt.serviceName = turn.serviceName;
      receipt.requesterIdentity = ctx.requesterName().toUri();
      receipt.securityDomainDigest = identity.securityDomainDigest;
      receipt.modelDigest = identity.modelDigest;
      receipt.graphSemanticDigest = identity.graphSemanticDigest;
      receipt.adapterDigest = identity.adapterDigest;
      receipt.roleName = identity.roleName;
      receipt.roleSplitDigest = identity.roleSplitDigest;
      receipt.layoutDigest = identity.layoutDigest;
      receipt.planRoleMapDigest = turn.planRoleMapDigest;
      receipt.providerIdentity = identity.providerIdentity;
      receipt.providerBootId = identity.providerBootId;
      receipt.cacheEpoch = identity.cacheEpoch;
      receipt.prefixDigest = identity.prefixDigest;
      receipt.prefixTokenCount = identity.prefixTokenCount;
      receipt.positionDigest = identity.positionDigest;
      receipt.stateSchemaDigest = identity.stateSchemaDigest;
      receipt.stateComponentDigests = identity.stateComponentDigests;
      // Use one time sample for the advertised receipt, binding and
      // actual store admission, so advertised retention cannot outlive KV.
      const auto promotionNowMs = static_cast<std::uint64_t>(
        std::max<long long>(0, epochMs()));
      const auto maximumDeadline = std::numeric_limits<std::uint64_t>::max();
      const auto localDeadline = promotionNowMs > maximumDeadline - config->conversationRetentionMs
        ? maximumDeadline : promotionNowMs + config->conversationRetentionMs;
      receipt.expiresAtMs = std::min(turn.retentionDeadlineMs, localDeadline);
      receipt.validate();

      ConversationStateBinding conversationBinding;
      conversationBinding.conversationId = turn.conversationId;
      conversationBinding.contextEpoch = turn.successorContextEpoch;
      conversationBinding.serviceName = turn.serviceName;
      conversationBinding.planRoleMapDigest = turn.planRoleMapDigest;
      conversationBinding.receiptDigest = receipt.computedDigest();
      conversationBinding.expiresAtMs = receipt.expiresAtMs;
      conversationBinding.identity = identity;
      ConversationSaveMetadataV1 saveMetadata{ctx.requesterName().toUri(), receipt};
      if (!state->runtime.stageDecodeStatePromotion(
            executionSessionId, finalized, conversationBinding,
            promotionNowMs, std::move(saveMetadata),
            conversationAdmission ? &*conversationAdmission : nullptr)) {
        // The conversation-enabled coordinator retained the final
        // request-local decode state for this handoff.  A failed stage
        // must release that state before surfacing the boundary error.
        (void)state->runtime.releaseDecodeState(executionSessionId,
                                                 finalized.role);
        throw std::runtime_error(
          "PROVIDER_CONVERSATION_PROMOTION_STAGE_FAILED");
      }
      // The receipt is only a Provider-authored candidate.  Keep the
      // candidate invisible until the requester has atomically committed
      // the complete role set.  The control record uses the existing
      // encrypted collaboration substrate; it is not a new Core wire
      // message and is accepted only from this request's requester.
      // All controls share one request-scoped encrypted topic.  The role
      // remains an authenticated field in the control payload; using one
      // canonical topic avoids URI-component ambiguity for role names that
      // themselves contain slashes.
      const ndn::Name controlTopic("/ndnsf-di/conversation/control");
      ctx.subscribe(
        config->conversationStateKeyScope,
        controlTopic,
        [] (const ndn_service_framework::ServiceProvider::CollaborationData&) {});
      const auto receiptPayload = nativeEncodeProviderConversationReceipt(receipt);
      ndn::Name receiptTopic("/ndnsf-di/conversation/receipt");
      receiptTopic.append(ndn::Name(finalized.role));
      NativeWorkScope publishSubmit(workStatistics,
        "conversation-control-publish-submit", NativeWorkKind::UNCLASSIFIED);
      ctx.publish(
        config->conversationStateKeyScope,
        std::move(receiptTopic),
        ndn::Buffer(receiptPayload.begin(), receiptPayload.end()),
        detail::makeCollaborationWorkObserver(workStatistics));
      publishSubmit.finish();
      std::ostringstream record;
      record << "NDNSF_DI_CONVERSATION_STATE"
             << " event=staged-receipt-published"
             << " requestId=" << ctx.sessionId()
             << " conversationId=" << turn.conversationId
             << " contextEpoch=" << turn.successorContextEpoch
             << " role=" << finalized.role
             << " receiptDigest=" << receipt.computedDigest();
      logRuntimeInfo(record.str());

      conversationPromotionStaged = true;
      rollbackConversationPromotion = [this, executionSessionId, conversationBinding] {
        if (!conversationPromotionStaged || conversationPromotionCommitted) {
          return;
        }
        if (!state->runtime.rollbackStagedDecodeStatePromotion(conversationBinding))
          throw std::runtime_error("PROVIDER_CONVERSATION_STAGED_ROLLBACK_FAILED");
        (void)state->runtime.releaseDecodeState(executionSessionId,
                                                 conversationBinding.identity.roleName);
        conversationPromotionStaged = false;
      };
      waitConversationPromotion =
        [this, turn, finalized, identity, receipt, conversationBinding, controlTopic,
         requestId = selectionProjection.requestId, attempt = selectionProjection.attempt,
         generationId = selectionProjection.generationContract.generationId,
         planDigest = selectionProjection.planDigest, workStatistics, timeoutBudget,
         committedCheckpoint = std::string{}]() mutable {
        if (!conversationPromotionStaged || conversationPromotionCommitted) {
          return;
        }
        const auto nowForControl = static_cast<std::uint64_t>(
          std::max<long long>(0, epochMs()));
        const auto waitBudget = static_cast<std::uint64_t>(
          std::max(1, timeoutBudget.conversationControlMs));
        const auto controlDeadline = std::min(
          receipt.expiresAtMs, nowForControl + waitBudget);
        const auto publishAck = [&](bool committed, const std::string& checkpointDigest) {
          NativeJson ack{{"schema", committed ? "ndnsf-di-provider-conversation-commit-ack-v1" :
                                                 "ndnsf-di-provider-conversation-rollback-ack-v1"},
            {"requestId", requestId}, {"attemptEpoch", attempt},
            {"generationId", generationId}, {"planDigest", planDigest},
            {"conversationId", turn.conversationId},
            {"parentContextEpoch", turn.parentContextEpoch}, {"successorContextEpoch", turn.successorContextEpoch},
            {"serviceName", turn.serviceName}, {"planRoleMapDigest", turn.planRoleMapDigest},
            {"roleName", finalized.role}, {"receiptDigest", receipt.computedDigest()},
            {"checkpointDigest", checkpointDigest}, {"providerIdentity", ctx.localProvider().toUri()},
            {"providerBootId", identity.providerBootId}, {"cacheEpoch", identity.cacheEpoch}};
          ack[committed ? "committed" : "rolledBack"] = true;
          const auto wire = nativeCanonicalJson(ack);
          NativeWorkScope publishSubmit(workStatistics,
            "conversation-control-publish-submit", NativeWorkKind::UNCLASSIFIED);
          ctx.publish(config->conversationStateKeyScope,
            ndn::Name(committed ? "/ndnsf-di/conversation/commit" : "/ndnsf-di/conversation/rollback"),
            ndn::Buffer(wire.begin(), wire.end()),
            detail::makeCollaborationWorkObserver(workStatistics));
          publishSubmit.finish();
        };
        const auto logControl = [&](const char* event,
                                    const std::string& action,
                                    const char* reason,
                                    std::uint64_t sequence) {
          std::ostringstream record;
          record << "NDNSF_DI_CONVERSATION_CONTROL"
                 << " event=" << event
                 << " requestId=" << ctx.sessionId()
                 << " conversationId=" << turn.conversationId
                 << " role=" << finalized.role
                 << " action=" << (action.empty() ? "unknown" : action)
                 << " sequence=" << sequence
                 << " reason=" << (reason ? reason : "none");
          logRuntimeEvidence(record.str());
        };
        // waitFor returns the complete matching collaboration history on each
        // poll.  Ask for one more record than the last complete history so a
        // retained history does not make waitFor return immediately and cause
        // a tight replay scan until the deadline. Keep control handling
        // idempotent at the wire-sequence level as a second safety fence.
        NativeProviderControlSequenceGuard controlSequenceGuard;
        const auto logControlReplaySummary = [&] {
          if (controlSequenceGuard.duplicateCount() == 0 &&
              controlSequenceGuard.reorderedCount() == 0) {
            return;
          }
          std::ostringstream record;
          record << "NDNSF_DI_CONVERSATION_CONTROL"
                 << " event=replay-summary"
                 << " requestId=" << ctx.sessionId()
                 << " conversationId=" << turn.conversationId
                 << " role=" << finalized.role
                 << " duplicateCount=" << controlSequenceGuard.duplicateCount()
                 << " reorderedCount=" << controlSequenceGuard.reorderedCount();
          logRuntimeEvidence(record.str());
        };
        std::size_t nextControlCount = 1;
        while (true) {
          const auto now = static_cast<std::uint64_t>(
            std::max<long long>(0, epochMs()));
          if (now >= controlDeadline) {
            break;
          }
          const auto remaining = static_cast<int>(std::max<std::uint64_t>(
            1, std::min<std::uint64_t>(100, controlDeadline - now)));
          NativeWorkScope controlWait(workStatistics, "provider-control-wait",
                                      NativeWorkKind::WAIT);
          const auto controls = ctx.waitFor(
            config->conversationStateKeyScope, controlTopic,
            nextControlCount, remaining);
          controlWait.finish();
          if (!controls.empty()) {
            if (controls.size() == std::numeric_limits<std::size_t>::max()) {
              throw std::runtime_error("PROVIDER_CONVERSATION_CONTROL_HISTORY_OVERFLOW");
            }
            nextControlCount = controls.size() + 1;
          }
          for (const auto& item : controls) {
            if (!item.producer.equals(ctx.requesterName()) ||
                item.producerRole != "user-control-v1") {
              logControl("rejected", {}, "producer_binding", item.sequence);
              continue;
            }
            ConversationPromotionControl control;
            try {
              control = parseConversationPromotionControl(item.payload);
            }
            catch (const std::exception&) {
              logControl("rejected", {}, "malformed", item.sequence);
              continue;
            }
            const bool bindingMatches = control.conversationId == turn.conversationId &&
              control.parentContextEpoch == turn.parentContextEpoch &&
              control.successorContextEpoch == turn.successorContextEpoch &&
              control.serviceName == turn.serviceName &&
              control.planRoleMapDigest == turn.planRoleMapDigest &&
              control.roleName == finalized.role &&
              control.receiptDigest == receipt.computedDigest() &&
              control.expiresAtMs <= receipt.expiresAtMs && control.expiresAtMs > now;
            const auto sequenceDecision = controlSequenceGuard.observeBound(
              item.sequence, bindingMatches);
            if (sequenceDecision == NativeProviderControlSequenceGuard::Decision::Unbound) {
              logControl("rejected", control.action, "binding_or_expiry", item.sequence);
              continue;
            }
            if (sequenceDecision != NativeProviderControlSequenceGuard::Decision::Accepted) {
              continue;
            }
            logControl("received", control.action, "authenticated", item.sequence);
            ConversationStateReferenceV1 reference;
            reference.conversationId = control.conversationId;
            reference.contextEpoch = control.successorContextEpoch;
            reference.serviceName = control.serviceName;
            reference.planRoleMapDigest = control.planRoleMapDigest;
            reference.checkpointDigest = control.checkpointDigest;
            reference.roleName = control.roleName;
            reference.roleReceiptDigest = control.receiptDigest;
            reference.expiresAtMs = control.expiresAtMs;
            try {
              if (conversationPromotionCommitted) {
                if (control.checkpointDigest != committedCheckpoint) {
                  logControl("rejected", control.action, "checkpoint_binding", item.sequence);
                  continue;
                }
                if (control.action == "FINALIZE") {
                  logControl("accepted", control.action, "retention_closed", item.sequence);
                  logControlReplaySummary();
                  return;
                }
                if (control.action == "COMMIT") {
                  publishAck(true, committedCheckpoint);
                  logControl("accepted", control.action, "duplicate_commit", item.sequence);
                  continue;
                }
                auto committedBinding = conversationBinding;
                committedBinding.checkpointDigest = committedCheckpoint;
                if (!state->runtime.releaseConversationState(committedBinding))
                  throw std::runtime_error("PROVIDER_CONVERSATION_COMMITTED_ROLLBACK_FAILED");
                conversationPromotionCommitted = false;
                publishAck(false, committedCheckpoint);
                logControl("accepted", control.action, "post_commit_rollback", item.sequence);
                throw std::runtime_error("PROVIDER_CONVERSATION_PROMOTION_ROLLED_BACK");
              }
              if (control.action == "FINALIZE") {
                logControl("rejected", control.action, "before_commit", item.sequence);
                continue;
              }
              const auto resolved = state->runtime
                .resolveStagedConversationState(reference, now, ctx.requesterName().toUri());
              if (!resolved || resolved->receiptDigest != receipt.computedDigest()) {
                logControl("rejected", control.action, "staged_state_missing", item.sequence);
                continue;
              }
              if (control.action == "ROLLBACK") {
                rollbackConversationPromotion();
                publishAck(false, control.checkpointDigest);
                logControl("accepted", control.action, "staged_rollback", item.sequence);
                throw std::runtime_error(
                  "PROVIDER_CONVERSATION_PROMOTION_ROLLED_BACK");
              }
              if (!state->runtime.commitStagedDecodeStatePromotion(
                    *resolved, control.checkpointDigest)) {
                logControl("rejected", control.action, "commit_rejected", item.sequence);
                continue;
              }
              conversationPromotionCommitted = true;
              conversationPromotionStaged = false;
              committedCheckpoint = control.checkpointDigest;
              // The requester needs an authenticated per-role commit
              // acknowledgement.  Receipt publication proves only that
              // a candidate was staged; this record is emitted after the
              // Provider has atomically committed the successor and
              // released its request-local owner.
              publishAck(true, committedCheckpoint);
              std::ostringstream record;
              record << "NDNSF_DI_CONVERSATION_STATE"
                     << " event=promotion-committed"
                     << " requestId=" << ctx.sessionId()
                     << " conversationId=" << turn.conversationId
                     << " contextEpoch=" << turn.successorContextEpoch
                     << " role=" << finalized.role
                     << " checkpointDigest=" << control.checkpointDigest;
              logRuntimeInfo(record.str());
              // Keep a bounded authenticated compensation window open
              // until the requester confirms its durable journal commit.
              logControl("accepted", control.action, "staged_commit", item.sequence);
            }
            catch (const std::runtime_error&) {
              logControl("error", control.action, "state_transition", item.sequence);
              throw;
            }
            catch (const std::exception&) {
              logControl("error", control.action, "processing_exception", item.sequence);
              continue;
            }
          }
        }
        // A lost FINALIZE cannot prove that the requester failed to commit.
        // Keep a committed successor until its original retention deadline.
        if (conversationPromotionCommitted) {
          logControlReplaySummary();
          logControl("timeout", "FINALIZE", "retention_preserved", 0);
          return;
        }
        logControlReplaySummary();
        rollbackConversationPromotion();
        logControl("timeout", "COMMIT", "uncommitted_rollback", 0);
        throw std::runtime_error(
          "PROVIDER_CONVERSATION_PROMOTION_COMMIT_TIMEOUT");
      };
    }
    if (coordinated.stoppedByUpstream) {
      completedLocalPlan = false;
    }
    completeRole(completion, std::move(coordinated.finalPayload), coordinated.eventsPublished);
  }

  void execute(const ndn_service_framework::RequestMessage& request);

  Context::WorkRetirement ownedWork;
  std::shared_ptr<const NativeProviderHandlerConfig> config;
  std::shared_ptr<NativeProviderHandlerState> state;
  Context& ctx;
  bool streamedRequest;
  decltype(NativeProviderHandlerConfig::requestStatisticsObserver) statisticsObserver;
  std::string activatedLeaseId;
  std::string activatedProviderEpoch;
  std::string activatedRequester;
  std::string activatedRole;
  std::size_t expectedProviderRoles = 1;
  std::uint64_t activatedLeaseDeadline = 0;
  bool completedLocalPlan = false;
  bool executionStopped = false;
  std::set<std::string> sharedSourceNames;
  bool selectionObserved = false;
  std::string stageRequestId;
  std::string stagePlanDigest;
  std::string stageAttemptEpoch;
  std::shared_ptr<ProtectedRuntime> protectedRuntime;
  std::function<void()> waitConversationPromotion;
  std::function<void()> rollbackConversationPromotion;
  bool conversationPromotionStaged = false;
  bool conversationPromotionCommitted = false;
  std::optional<ConversationStateStore::ExecutionAdmission> conversationAdmission;
  std::shared_ptr<LocalDependencyAttempt> localAttempt;
  std::optional<ExecutionAttemptKey> localAttemptAuthority;
  bool localDispatchSucceeded = false;
  bool localDependencyRoute = false;
  std::unique_ptr<NativeKvRestoreAdmission> kvRestore;
  std::uint64_t recoveryActivationExpiresAtMs = 0;
  std::unique_ptr<NativeCancellationMonitor> cancellationMonitor;
  std::shared_ptr<std::mutex> executionCommitMutex;
  std::optional<std::string> reportedFailure;
  std::optional<NativeRequestStatistics> requestStatistics;
  std::exception_ptr statisticsError;
  std::shared_ptr<NdnsfCollaborationDependencyIo> applicationNetworkIo;
  std::atomic<std::size_t> streamedEventsPublished{0};
  std::optional<ExecutionAttemptKey> deferredAttempt;
  std::function<void(NativeEpochCoordinatorResult)> generationCompletion;
  std::unique_ptr<NativeEpochCoordinator> epochCoordinator;
  bool generationRetiring = false;
};

} // namespace

NativeProviderCollaborationRuntime
makeNativeProviderCollaborationRuntime(NativeProviderHandlerConfig config)
{
  validateNativeProviderExecutionPolicy(config);
  if (!config.runnerFactory) {
    throw std::invalid_argument(
      "NativeProviderHandlerConfig requires NativeModelRunnerFactory");
  }
  auto state = std::make_shared<NativeProviderHandlerState>(config);

  NativeProviderCollaborationRuntime runtime;
  runtime.capacitySnapshot = [state] {
    return state->runtime.snapshot();
  };
  runtime.decodeStateSnapshot = [state] {
    return state->runtime.decodeStateSnapshot();
  };
  runtime.conversationStateSnapshot = [state] {
    auto snapshot = state->runtime.conversationStateSnapshot();
    snapshot.saveBatchRowExportAttempts = state->saveBatchRowExportAttempts.load(
      std::memory_order_relaxed);
    return snapshot;
  };
  runtime.exportCommittedConversationState = [state](const ConversationStateReferenceV1& reference,
    const NativePortableKvLimitsV1& limits, std::uint64_t nowMs) {
    const auto binding = state->runtime.resolveConversationState(reference, nowMs);
    if (!binding) throw std::runtime_error("KV_EXPORT_COMMITTED_STATE_MISSING");
    return state->runtime.exportConversationState(*binding, limits, nowMs);
  };
  runtime.beginConversationSaveFence = [state](
    const std::string& requester, const std::string& service,
    const std::string& conversation) {
    return state->runtime.beginConversationSaveFence(requester, service, conversation);
  };
  runtime.beginServiceWithdrawalSaveFence = [state](
    const std::string& service, const std::string& operationId,
    std::uint64_t registrationGeneration) {
    return state->runtime.beginServiceWithdrawalSaveFence(
      service, operationId, registrationGeneration);
  };
  runtime.beginProviderWithdrawalSaveFence = [state](
    const std::string& operationId, std::uint64_t registrationGeneration) {
    return state->runtime.beginProviderWithdrawalSaveFence(
      operationId, registrationGeneration);
  };
  runtime.borrowServiceWithdrawalSaveFence = [state](
    const ConversationStateStore::SaveFence& parent,
    const std::string& service, const std::string& operationId,
    std::uint64_t registrationGeneration) {
    return state->runtime.borrowServiceWithdrawalSaveFence(
      parent, service, operationId, registrationGeneration);
  };
  runtime.matchesServiceWithdrawalSaveFence = [state](
    const ConversationStateStore::SaveFence& fence,
    const std::string& service, const std::string& operationId,
    std::uint64_t registrationGeneration) {
    return state->runtime.matchesServiceWithdrawalSaveFence(
      fence, service, operationId, registrationGeneration);
  };
  runtime.borrowConversationWithdrawalSaveFence = [state](
    const ConversationStateStore::SaveFence& parent,
    const std::string& requester, const std::string& service,
    const std::string& conversation, const std::string& operationId,
    std::uint64_t registrationGeneration) {
    return state->runtime.borrowConversationWithdrawalSaveFence(
      parent, requester, service, conversation,
      operationId, registrationGeneration);
  };
  runtime.isSaveFenceQuiescent = [state](
    const ConversationStateStore::SaveFence& fence) {
    return state->runtime.isSaveFenceQuiescent(fence);
  };
  runtime.tryAcquireCommittedSaveBatch = [state](
    const ConversationStateStore::SaveFence& fence,
    ConversationSaveBatchLimitsV1 limits, std::uint64_t nowMs) {
    return state->runtime.tryAcquireCommittedSaveBatch(fence, limits, nowMs);
  };
  runtime.exportCommittedSaveBatchRow = [state](
    const ConversationStateStore::SaveBatch& batch, std::size_t index,
    const NativePortableKvLimitsV1& limits, std::uint64_t nowMs) {
    state->saveBatchRowExportAttempts.fetch_add(1, std::memory_order_relaxed);
    return state->runtime.exportConversationState(batch, index, limits, nowMs);
  };
  runtime.executionEvidence = state->executionEvidence;
  runtime.handler =
    [config = std::make_shared<const NativeProviderHandlerConfig>(std::move(config)),
     state = std::move(state)] (
        ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
        const ndn_service_framework::RequestMessage& request) {
      const detail::ScopedFixedAssignmentWork fixedWork(ctx.sessionId(), "provider-handler");
      if (config->deferGenerationOnHandlerWorker) {
        auto invocation = std::make_shared<NativeProviderInvocation>(
          config, state, ctx, request.hasStreamRequestOptions());
        invocation->execute(request);
      }
      else {
        NativeProviderInvocation invocation(config, state, ctx, request.hasStreamRequestOptions());
        invocation.execute(request);
      }
    };
  return runtime;
}

void
NativeProviderInvocation::execute(const ndn_service_framework::RequestMessage& request)
{
    const auto& config = *this->config;
    const auto& state = this->state;
    auto& ctx = this->ctx;
    const auto timeoutBudget = nativeProviderTimeoutBudget(config);
    const auto workStatistics = requestStatistics ? requestStatistics->workStatistics : nullptr;
    NativeWorkScope handlerWork(workStatistics, "provider-handler", NativeWorkKind::UNCLASSIFIED);
    bool handedOffGeneration = false;
    try {
      if (workStatistics) {
        const auto& receipt = ctx.assignment().preparationFetchReceipt;
        workStatistics->addCount("core.preparationReceiptPresent", receipt ? 1 : 0);
        if (receipt) {
          workStatistics->addCount("core.assignmentRetrievedBytes", receipt->assignmentBytes);
          workStatistics->addCount("core.assignmentRetrievedObjects", receipt->assignmentObjects);
          workStatistics->addCount("core.scopeKeyRetrievedBytes", receipt->scopeKeyBytes);
          workStatistics->addCount("core.scopeKeyRetrievedObjects", receipt->scopeKeyObjects);
          workStatistics->addCount("core.artifactRetrievedBytes", receipt->artifactBytes);
          workStatistics->addCount("core.artifactRetrievedObjects", receipt->artifactObjects);
          workStatistics->addCount("core.requestInputRetrievedBytes", receipt->inputBytes);
          workStatistics->addCount("core.requestInputRetrievedObjects", receipt->inputObjects);
          workStatistics->addCount("core.requestInputRetrievedPackets", receipt->inputPackets);
          using InputDisposition = ndn_service_framework::ServiceProvider::InputFetchDisposition;
          workStatistics->addCount("core.requestInputShared",
            receipt->inputDisposition == InputDisposition::SHARED ? 1 : 0);
          workStatistics->addCount("core.requestInputMissing",
            receipt->inputDisposition == InputDisposition::MISSING ? 1 : 0);
          workStatistics->addCount("core.requestInputNestedInSelection",
            receipt->inputNestedInSelection ? 1 : 0);
          workStatistics->addCount("core.requestInputNestedInRequest",
            receipt->inputNestedInRequest ? 1 : 0);
          workStatistics->addCount("core.preparationReceiptComplete", receipt->complete ? 1 : 0);
        }
      }
      logRuntimePhase("di-provider", "nativeHandlerEntered", ctx.sessionId(), {},
        {{"executionRole", "provider-admission"},
         {"providerName", ctx.localProvider().toUri()}, {"modelRole", ctx.role()}});
      // The request payload is normally the authenticated generic request
      // envelope (JSON ndnsf-di-request-envelope-v2).  It is not an
      // execution-control or Selection-assignment payload.  The old control
      // probe reused the assignment parser, which treats every JSON object as
      // a V3 Selection projection and consequently rejected the real request
      // before the authenticated Selection projection was examined below.
      // Execution-control messages remain the legacy semicolon field format;
      // keep that probe scoped to non-JSON payloads and leave all JSON
      // assignment validation fail-closed at the Selection boundary.
      const auto requestPayloadText = std::string(
        reinterpret_cast<const char*>(request.getPayload().data()),
        request.getPayload().size());
      if (request.isInvocationV3()) {
        const auto discovery = request.hasDiscoveryPayload() ?
          request.getDiscoveryPayload() : ndn::Buffer{};
        if ((config.selectionProvisionedRoles || !discovery.empty() ||
             parseNativeRequestEnvelope(requestPayloadText)) &&
            !matchesNativeRequestDiscovery(requestPayloadText,
              std::string(discovery.begin(), discovery.end()))) {
          failInvocation("DI_SELECTION_REQUEST_CONTRACT_MISMATCH");
          return;
        }
      }
      const bool selectionGenerationOptions = detail::requiresSelectionGenerationOptions(
        requestPayloadText, config.allowSelectionGenerationOptions);
      const auto requestPayloadFirst = requestPayloadText.find_first_not_of(
        " \t\r\n");
      const auto controlFields =
        (requestPayloadFirst != std::string::npos &&
         requestPayloadText[requestPayloadFirst] == '{')
          ? std::map<std::string, std::string>{}
          : parseNativeProviderAssignmentFields(request.getPayload());
      if (config.selectionProvisionedRoles &&
          nativeProviderFieldValue(controlFields, {"schema"}) == "ndnsf-di-execution-control-v1") {
        failInvocation("DI_PROTECTED_SELECTION_REQUIRED");
        return;
      }
      const auto control = applyExecutionControl(
        controlFields, state->attemptAuthority, &ctx, requestPayloadText);
      if (control.recognized) {
        requestStatistics.reset();
        std::ostringstream record;
        record << "NDNSF_DI_EXECUTION_ATTEMPT"
               << " decision=" << (control.status ? "control-applied" : "control-rejected")
               << " reason=" << control.reason
               << " requestId=" << control.attempt.requestId
               << " attemptEpoch=" << control.attempt.attemptEpoch;
        logRuntimeInfo(record.str());
        const auto response = std::string("schema=ndnsf-di-execution-control-v2;") +
          "status=" + (control.status ? "1;" : "0;") +
          "reason=" + control.reason + ";";
        ctx.publishFinalResponse(ndn::Buffer(
          reinterpret_cast<const std::uint8_t*>(response.data()), response.size()));
        return;
      }
      auto assignment = state->baseAssignment;
      for (const auto& item : ctx.assignment().roleProviders) {
        assignment.providerByRole[item.first] = item.second.toUri();
      }
      if (!ctx.role().empty()) {
        assignment.providerByRole[ctx.role()] = ctx.localProvider().toUri();
      }

      const auto role = ctx.role();
      const std::string assignmentText(
        reinterpret_cast<const char*>(ctx.assignment().assignmentPayload.data()),
        ctx.assignment().assignmentPayload.size());
      const auto assignmentFirst = assignmentText.find_first_not_of(" \t\r\n");
      const bool jsonAssignment = assignmentFirst != std::string::npos &&
                                  assignmentText[assignmentFirst] == '{';
      if (config.selectionProvisionedRoles && !jsonAssignment) {
        failInvocation("DI_PROTECTED_SELECTION_REQUIRED");
        return;
      }
      if (jsonAssignment) {
        logRuntimePhase("di-provider", "selectionAssignmentDecodeBegin", ctx.sessionId(), {},
          {{"executionRole", "provider-admission"},
           {"providerName", ctx.localProvider().toUri()}, {"modelRole", role}});
      }
      const auto assignmentDecodeStarted = detail::nativePhaseStarted();
      NativeWorkScope assignmentWork(workStatistics, "selection-assignment-decode",
                                     NativeWorkKind::UNCLASSIFIED);
      std::shared_ptr<const NativeFixedRoleAssignmentV1> referencedFixed;
      NativeWorkScope ingressWork(workStatistics, "selection-ingress-parse",
                                  NativeWorkKind::LOCAL);
      const auto header = jsonAssignment ? nativeParseJson(assignmentText, 64) : NativeJson::object();
      validateNativeAutomaticSelectionRequestBinding(requestPayloadText, header);
      if (jsonAssignment) {
        const auto invocationSchema = header.value("schema", std::string{});
        const bool automaticInvocation = invocationSchema == "ndnsf-di-selection-invocation-v4";
        const bool lazyRangeInvocation = invocationSchema == "ndnsf-di-selection-invocation-v5";
        const bool compactInvocation = invocationSchema == "ndnsf-di-selection-invocation-v2" ||
          (automaticInvocation && header.value("binding_encoding", NativeJson{}) == "compact");
        const bool rangeInvocation = invocationSchema == "ndnsf-di-selection-invocation-v3" ||
          lazyRangeInvocation ||
          (automaticInvocation && header.value("binding_encoding", NativeJson{}) == "range");
        if (invocationSchema == "ndnsf-di-selection-invocation-v1" || compactInvocation ||
            rangeInvocation || automaticInvocation) {
          validateNativeSelectionInvocationBindingShapeV1(header);
          const auto ref = header.at("fixed_role_ref").get<std::string>();
          if (!header.at("schema_version").is_number_integer() ||
              header.at("schema_version") != NativeJson(automaticInvocation ? 4 :
                lazyRangeInvocation ? 5 : rangeInvocation ? 3 : compactInvocation ? 2 : 1) ||
              header.at("provider").get<std::string>() != ctx.localProvider().toUri() ||
              header.at("request_id").get<std::string>() != ctx.sessionId() ||
              !header.at("execution_role").is_object() || header.at("execution_role").size() != 1 ||
              !header.at("execution_role").contains("role_id") ||
              !header.at("execution_role").at("role_id").is_string() ||
              header.at("execution_role").at("role_id").get<std::string>() != role ||
              !header.at("attempt").is_number_unsigned() || header.at("attempt").get<std::uint64_t>() == 0 ||
              !header.at("deadline_ms").is_number_unsigned() || header.at("deadline_ms").get<std::uint64_t>() == 0 ||
              ref.size() != 71 || ref.compare(0, 7, "sha256:") != 0 ||
              !std::all_of(ref.begin() + 7, ref.end(), [](char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
              }) || header.contains("roles") || header.contains("assembly") ||
              header.contains("assembly_same_as_role"))
            throw std::invalid_argument("fixed invocation ingress identity is invalid");
          const auto ingressSteadyNow = std::chrono::steady_clock::now();
          const auto ingressEpochNow = static_cast<std::uint64_t>(std::max<long long>(0, epochMs()));
          const auto invocationExpiry = header.at("deadline_ms").get<std::uint64_t>();
          if (invocationExpiry <= ingressEpochNow || ctx.assignment().workDeadline <= ingressSteadyNow)
            throw std::invalid_argument("fixed invocation has expired before source lookup");
          const auto dispatchRemaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            ctx.assignment().workDeadline - ingressSteadyNow).count();
          // Bound the unsigned wire interval before constructing a duration;
          // this also prevents a forged far-future epoch from overflowing it.
          auto sourceDeadline = ingressSteadyNow + std::chrono::milliseconds(
            std::min(invocationExpiry - ingressEpochNow, static_cast<std::uint64_t>(dispatchRemaining)));
          if (request.hasStreamRequestOptions()) {
            sourceDeadline = std::min(sourceDeadline,
              ingressSteadyNow + ctx.streamRemainingDeadline());
          }
          ingressWork.finish();
          referencedFixed = state->fixedRoleAssignments.find(
            ctx.requesterName().toUri(), ctx.assignment().service.toUri(),
            ctx.localProvider().toUri(), role, ref, workStatistics);
          if (workStatistics)
            workStatistics->addCount(referencedFixed ? "fixedRole.cacheHits" : "fixedRole.cacheMisses", 1);
          if (!referencedFixed) {
            NativeWorkScope sourceReference(workStatistics, "fixed-source-reference",
                                            NativeWorkKind::LOCAL);
            const auto& source = header.at("fixed_role_source");
            const auto dataName = source.at("data_name").get<std::string>();
            const auto digest = source.at("plaintext_digest").get<std::string>();
            if (!source.at("plaintext_size").is_number_unsigned())
              throw std::invalid_argument("fixed source size must be unsigned");
            const auto bytes = source.at("plaintext_size").get<std::uint64_t>();
            if (dataName.empty() || dataName.front() != '/' || dataName.size() > 4096 ||
                bytes == 0 || bytes > (4U << 20) || digest.size() != 71 ||
                digest.compare(0, 7, "sha256:") != 0 ||
                !std::all_of(digest.begin() + 7, digest.end(), [](char ch) {
                  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
                }))
              throw std::invalid_argument("fixed source bounds are invalid");
            nativeValidateFixedRoleSourceProducer(
              NativeFixedRoleSourceV1{dataName, digest, bytes, {}}, ctx.requesterName().toUri(), role);
            sourceReference.finish();
            NativeWorkScope sourceWait(workStatistics, "fixed-source-fetch", NativeWorkKind::WAIT);
            std::optional<ndn::Buffer> data;
            // A source object can span multiple encrypted segments.  Under
            // packet loss one failed segment fetch must not discard the whole
            // request; retry the bounded read while the source deadline
            // remains valid.
            for (int sourceAttempt = 0; sourceAttempt < 3 && !data; ++sourceAttempt) {
              data = ctx.fetchEncryptedLargeDataCurrent(ndn::Name(dataName), sourceDeadline);
              if (!data && std::chrono::steady_clock::now() >= sourceDeadline)
                break;
            }
            sourceWait.finish();
            NativeWorkScope sourceDecode(workStatistics, "fixed-source-decode", NativeWorkKind::LOCAL);
            if (workStatistics && data) {
              workStatistics->addCount("fixedSource.fetchedPlaintextBytes", data->size());
              workStatistics->addCount("fixedSource.fetchedObjects", 1);
            }
            if (!data || data->size() != bytes ||
                nativePlanningDigest(data->data(), data->size()) != digest)
              throw std::invalid_argument("fixed source fetch or plaintext commitment failed");
            referencedFixed = nativeFixedRoleAssignmentV1FromWire(
              {reinterpret_cast<const char*>(data->data()), data->size()});
            if (referencedFixed->digest() != ref || referencedFixed->provider() != ctx.localProvider().toUri() ||
                referencedFixed->roleOwner()->selectedRole != role)
              throw std::invalid_argument("fixed source role identity differs from invocation");
            sourceDecode.finish();
            logRuntimeEvidence("NDNSF_DI_FIXED_ROLE_SOURCE_FETCH requestId=" + ctx.sessionId() +
              " role=" + role + " bytes=" + std::to_string(bytes));
          }
          else {
            logRuntimeEvidence("NDNSF_DI_FIXED_ROLE_CACHE_HIT requestId=" + ctx.sessionId() +
              " role=" + role + " digest=" + ref);
          }
        }
      }
      ingressWork.finish();
      NativeWorkScope decodeWork(workStatistics, "selection-codec-decode", NativeWorkKind::LOCAL);
      auto decodedAssignment = decodeNativeProviderAssignment(
        ctx.assignment().assignmentPayload, role, referencedFixed.get());
      decodeWork.finish();
      assignmentWork.finish();
      if (jsonAssignment) {
        detail::logNativeWorkPhase(ctx.sessionId(), "selection_assignment_decode",
                                  assignmentDecodeStarted, role);
        logRuntimePhase("di-provider", "selectionAssignmentDecodeEnd", ctx.sessionId(), {},
          {{"executionRole", "provider-admission"},
           {"providerName", ctx.localProvider().toUri()}, {"modelRole", role}});
      }
      const auto assignmentFields = std::move(decodedAssignment.fields);
      auto selectionProjection = std::move(decodedAssignment.projection);
      if (config.selectionProvisionedRoles &&
          (!selectionProjection || !selectionProjection->hasGrantBinding ||
           selectionProjection->requestContractDigest.empty() ||
           selectionProjection->selectedRoleContract().protectionEpoch == "plaintext-v1")) {
        failInvocation("DI_PROTECTED_SELECTION_REQUIRED");
        return;
      }
      if (selectionProjection && selectionProjection->automaticShapeSeed &&
          (selectionProjection->conversationTurnBinding ||
           selectionProjection->conversationStateReference || selectionProjection->protectedKvRestore))
        throw std::invalid_argument("AUTOMATIC_CONVERSATION_UNSUPPORTED");

      bool offeredGroupMac = false;
      if (selectionGenerationOptions &&
          (!selectionProjection || !selectionProjection->generationContract.enabled ||
           selectionProjection->requestContractDigest.empty())) {
        failInvocation("DI_SELECTION_GENERATION_OPTIONS_REQUIRED");
        return;
      }
      if (selectionProjection) {
        const auto& flow = selectionProjection->dataflow;
        const auto unsupportedManifest = [&] (const NativeTensorEndpointV3& endpoint) {
          if (!endpoint.segmentManifest && !endpoint.continuationSegmentManifest) {
            return false;
          }
          using ndn_service_framework::DependencyRedundancy;
          const bool generation = selectionProjection->generationContract.enabled;
          const auto validChunk = [&](const auto& geometry) {
            return !geometry || ndn::Name(endpoint.producerNamespace) != ctx.localProvider() ||
                   geometry->segmentPayloadBytes == config.maxSegmentSize;
          };
          return !config.segmentManifestEnabled ||
            ctx.assignment().dependencyTransport.redundancy != DependencyRedundancy::None ||
            (generation && !flow.endpointRange) ||
            !request.hasRequestCapabilities() ||
            !request.getRequestCapabilities().hasField(NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_FIELD) ||
            request.getRequestCapabilities().getField(NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_FIELD) !=
              (generation ? NATIVE_GENERATION_SEGMENT_MANIFEST_REQUEST : "optional") ||
            !validChunk(endpoint.segmentManifest) || !validChunk(endpoint.continuationSegmentManifest);
        };
        if (std::any_of(flow.mayPublish.begin(), flow.mayPublish.end(), unsupportedManifest) ||
            std::any_of(flow.mustFetch.begin(), flow.mustFetch.end(), unsupportedManifest)) {
          failInvocation("DI_SELECTION_SEGMENT_MANIFEST_UNSUPPORTED");
          return;
        }
        validateNativeAutomaticSelectionRequestBinding(requestPayloadText, *selectionProjection);
        if (request.isInvocationV3() && (selectionProjection->modelObjectKeys ||
                                         !selectionProjection->plan.dependencies.empty())) {
          const auto* metadata = request.getLocalAckMetaData();
          if (!metadata) {
            failInvocation("DI_SELECTION_OFFER_MISSING");
            return;
          }
          const auto offer = decodeNativeProviderOfferV3(
            std::string(metadata->begin(), metadata->end()));
          if (offer.provider != ctx.localProvider().toUri() ||
              offer.service != ctx.assignment().service.toUri() ||
              offer.requestId != selectionProjection->requestId ||
              offer.attempt != selectionProjection->attempt ||
              offer.offerDigest != selectionProjection->offerDigest ||
              offer.tensorRecipientV1.empty()) {
            failInvocation("DI_SELECTION_OFFER_MISMATCH");
            return;
          }
          const auto supports = [&](const char* feature) {
            return std::find(offer.capabilities.begin(), offer.capabilities.end(), feature) !=
                   offer.capabilities.end();
          };
          offeredGroupMac = supports(NATIVE_GROUP_TENSOR_MAC_V1);
          const bool exactMembers = supports(NATIVE_DIRECTIONAL_TENSOR_V1);
          const bool sharedMembers = offeredGroupMac && supports(NATIVE_SHARED_TP_MEMBERS_V1);
          const auto directional = [](const auto& endpoint) {
            return (endpoint.segmentManifest && endpoint.segmentManifest->memberBytes) ||
              (endpoint.continuationSegmentManifest && endpoint.continuationSegmentManifest->memberBytes) ||
              (endpoint.prefillTailSegmentManifest && endpoint.prefillTailSegmentManifest->memberBytes);
          };
          const auto unsupported = [&](const auto& endpoint) {
            return directional(endpoint) &&
              (!exactMembers || (endpoint.consumerRoles.size() > 1 && !sharedMembers));
          };
          if (std::any_of(flow.mayPublish.begin(), flow.mayPublish.end(), unsupported) ||
              std::any_of(flow.mustFetch.begin(), flow.mustFetch.end(), unsupported)) {
            failInvocation("DI_SELECTION_DIRECTION_UNSUPPORTED");
            return;
          }
          const auto budget = config.exactPacketDiskBudget
            ? config.exactPacketDiskBudget : NATIVE_EXACT_MEMORY_BYTES;
          if (offer.onnxCpuThreads != config.onnxCpuThreads) {
            failInvocation("DI_SELECTION_CPU_BUDGET_MISMATCH");
            return;
          }
          if (offer.tensorRetentionBytes > budget) {
            failInvocation("DI_SELECTION_RETENTION_CAPACITY");
            return;
          }
          if (offer.bootEpoch != config.providerBootId) {
            failInvocation("DI_PROVIDER_BOOT_MISMATCH");
            return;
          }
        }
        if (selectionProjection->provider != ctx.localProvider().toUri()) {
          failInvocation("DI_SELECTION_PROVIDER_MISMATCH");
          return;
        }
        if (selectionProjection->requestId != ctx.sessionId()) {
          failInvocation("DI_SELECTION_REQUEST_MISMATCH");
          return;
        }
        {
          const auto publicRequestId = request.getPublicRequestId();
          const auto& dataflow = selectionProjection->dataflow;
          for (const auto* endpoints : {&dataflow.mayPublish, &dataflow.mustFetch}) {
            if (std::any_of(endpoints->begin(), endpoints->end(), [&](const auto& endpoint) {
                  return endpoint.publicRequestId != publicRequestId;
                })) {
              failInvocation("DI_SELECTION_PUBLIC_REQUEST_MISMATCH");
              return;
            }
          }
        }
        if (!selectionProjection->automaticShapeSeed &&
            !selectionProjection->requestContractDigest.empty()) {
          if (!nativeRequestContractDigestMatches(
                selectionProjection->requestContractDigest,
                request.getPayload())) {
            failInvocation("DI_SELECTION_REQUEST_CONTRACT_MISMATCH");
            return;
          }
        }
        const auto& generation = selectionProjection->generationContract;
        if (generation.enabled) {
          const bool valid = generation.mode == "TOKEN_FINAL"
            ? request.isInvocationV3() && !request.hasStreamRequestOptions() &&
                matchesFinalGeneration(requestPayloadText, *selectionProjection)
            : request.hasStreamRequestOptions() &&
                nativeGenerationIdMatchesStreamOptions(generation.generationId,
                  request.getStreamRequestOptions().generationId);
          if (!valid) {
            failInvocation("DI_SELECTION_GENERATION_MISMATCH");
            return;
          }
        }
        if (!config.runnerPreparationFactory &&
            (!config.allowPreassembledV3Compatibility ||
             selectionProjection->selectedRoleContract().protectionEpoch != "plaintext-v1")) {
          failInvocation("DI_PROVIDER_ASSEMBLY_FACTORY_MISSING");
          return;
        }
        if (config.runnerPreparationFactory &&
            ctx.assignment().assignedArtifact.empty()) {
          failInvocation("DI_PROVIDER_ASSEMBLY_ROOT_MISSING");
          return;
        }
        if (!ctx.assignment().assignedArtifact.empty()) {
          // The root comes from the authenticated assignment envelope, never
          // from the opaque projection JSON.  Both the normal post-Selection
          // preparation path and the explicit preassembled compatibility path
          // need the same binding because decode-state authority validation is
          // shared by both paths.
          selectionProjection->canonicalArtifactName =
            ctx.assignment().assignedArtifact.toUri();
        }
        if (config.runnerPreparationFactory) {
          // The counter belongs to this authenticated Selection, not to one
          // assembler instance. Cache eviction and runner retries must keep
          // the signed operation stream strictly monotonic.
          selectionProjection->assemblyProgressSequence =
            std::make_shared<std::atomic<std::uint64_t>>(0);
        }
        // Model/backend allow-lists remain Provider configuration.  The
        // request-scoped roles and dependency graph come only from the sealed
        // Selection projection, as required by Placement V3.
        selectionProjection->plan.serviceName = state->plan.serviceName;
        selectionProjection->plan.modelName = state->plan.modelName;
        selectionProjection->plan.modelFamily = state->plan.modelFamily;
        selectionProjection->plan.modelFormat = state->plan.modelFormat;
        selectionProjection->plan.plannerKind = state->plan.plannerKind;
      }
      if (selectionProjection) {
        std::ostringstream record;
        record << "NDNSF_DI_NATIVE_SELECTION_ACCEPTED"
               << " requestId=" << selectionProjection->requestId
               << " attemptEpoch=" << selectionProjection->attempt
               << " epochMs=" << std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::system_clock::now().time_since_epoch()).count()
               << " provider=" << ctx.localProvider().toUri()
               << " role=" << role
               << " rank=" << selectionProjection->selectedRoleContract().rank
               << " tensorRank=" << selectionProjection->selectedRoleContract().tensorParallelRank
               << " tensorDegree=" << selectionProjection->selectedRoleContract().tensorParallelDegree
               << " providerBootId=" << config.providerBootId
               << " planDigest=" << selectionProjection->planDigest
               << " manifestDigest="
               << selectionProjection->selectedRoleContract().modelManifestDigest
               << " graphDigest=" << selectionProjection->selectedRoleContract().graphDigest
               << " initializerDigest="
               << selectionProjection->selectedRoleContract().canonicalInitializerDigest
               << " artifactDigest="
               << selectionProjection->selectedRoleContract().artifactDigest
               << " layerBegin=" << selectionProjection->selectedRoleContract().layerBegin
               << " layerEnd=" << selectionProjection->selectedRoleContract().layerEnd
               << " ackDigest=" << selectionProjection->ackClosedDigest;
        logRuntimeEvidence(record.str());
      }
      const NativeExecutionPlan& executionPlan = selectionProjection
        ? selectionProjection->plan : state->plan;
      auto authenticatedGeneration =
        generationConfigFromAuthenticatedRequest(config, selectionProjection);
      const bool localPipelineDispatch = selectionProjection &&
        isLocalPipelineDispatch(ctx, *selectionProjection);
      const std::string requestPlanDigest = selectionProjection
        ? selectionProjection->planDigest : config.planDigest;
      selectionObserved = selectionProjection.has_value();
      stageRequestId = selectionProjection
        ? selectionProjection->requestId : ctx.sessionId();
      stagePlanDigest = requestPlanDigest;
      stageAttemptEpoch = selectionProjection
        ? std::to_string(selectionProjection->attempt) : "";
      auto groupCoordinator = config.groupCoordinator;
      const auto independentRanks = [&] {
        const auto degree = executionPlan.degreeForRole(role);
        if (degree < 2 || assignment.providerByRole.size() != degree ||
            executionPlan.stageLayout.size() > 1)
          return false;
        // One compiled exchange accepts one publication per local slot.
        // A peer without shared-partial support can require pairwise outputs.
        std::set<std::pair<std::string, std::string>> publications;
        for (const auto& edge : executionPlan.dependencies) {
          if (edge.operationKind == "TENSOR_PARTIAL" &&
              !publications.emplace(edge.producerStepId, edge.producerSlotId).second)
            return false;
        }
        std::set<std::string> providers;
        for (const auto& [unit, provider] : assignment.providerByRole) {
          if (provider.empty() || !providers.insert(provider).second ||
              qwen::usesQwenFullKProjection(executionPlan.steps, unit))
            return false;
        }
        return true;
      };
      const bool compileTpOnnx = config.compileTpOnnx && selectionProjection &&
        authenticatedGeneration.enabled && !selectionProjection->automaticShapeSeed &&
        !selectionProjection->protectedKvRestore && !localPipelineDispatch &&
        !selectionProjection->plan.steps.empty() &&
        selectionProjection->assemblyContract().adapterId == "qwen" &&
        (selectionProjection->assemblyContract().backend == "onnxruntime-cpu" ||
         selectionProjection->assemblyContract().backend == "onnxruntime-cuda") &&
        independentRanks();
      const bool needsDedicatedRole = !authenticatedGeneration.enabled ||
        (selectionProjection && selectionProjection->protectedKvRestore) || compileTpOnnx;
      const bool shareReadyCompletions = !needsDedicatedRole &&
        config.deferGenerationOnHandlerWorker &&
        ctx.usesHandlerForCollaborationCompletions();
      if (config.useApplicationRoleExecutor) {
        if (!shareReadyCompletions) {
          state->runtime.requireDedicatedExecutor();
        }
        else if (!state->roleExecutorBound) {
          state->runtime.attachApplicationExecutor(ctx.attachHandlerWorkSource(
            [weak = std::weak_ptr<NativeProviderHandlerState>(state)] {
              if (auto owner = weak.lock()) return owner->runtime.runApplicationTurn();
              return std::chrono::steady_clock::time_point::max();
            }));
        }
        state->roleExecutorBound = true;
      }
      std::future<std::shared_ptr<ProviderGroupCoordinator>> groupCoordinatorFuture;
      BOOST_SCOPE_EXIT_ALL(&) {
        // The scheduled factory borrows ctx. Drain it if grant preparation exits early.
        if (groupCoordinatorFuture.valid()) groupCoordinatorFuture.wait();
      };
      const bool canOverlapGroupPreparation =
        !shareReadyCompletions && selectionProjection &&
        selectionProjection->selectedRoleContract().protectionEpoch != "plaintext-v1" &&
        config.overlapGroupCoordinatorFactory &&
        config.groupCoordinatorFactory &&
        config.protectedRuntimeFactory;
      if (canOverlapGroupPreparation) {
        // The production group factory only reads immutable context identity and
        // assignment fields.  Copy the fields into the worker so the expensive
        // TPM unwrap cannot hold up the grant fetch.  No execution path consumes
        // the result until the explicit get() below.
        const auto groupFactory = config.groupCoordinatorFactory;
        const auto groupFields = assignmentFields;
        logProviderBoundaryStdout("GROUP_COORDINATOR_FACTORY_BEGIN", stageRequestId,
                                  ctx.localProvider().toUri(), role);
        auto groupWork = std::make_shared<
          std::packaged_task<std::shared_ptr<ProviderGroupCoordinator>()>>(
          [groupFactory, &ctx, groupFields, workStatistics] {
            return groupFactory(ctx, groupFields, workStatistics);
          });
        auto pendingGroup = groupWork->get_future();
        if (!ctx.makeDependencyCompletionSubmitter()([groupWork] { (*groupWork)(); })) {
          throw std::runtime_error("protected group preparation queue is full or stopped");
        }
        groupCoordinatorFuture = std::move(pendingGroup);
      }
      else if (config.groupCoordinatorFactory) {
        groupCoordinator = config.groupCoordinatorFactory(ctx, assignmentFields, workStatistics);
      }
      if (selectionProjection &&
          selectionProjection->selectedRoleContract().protectionEpoch != "plaintext-v1") {
        if (!config.protectedRuntimeFactory) {
          failInvocation("DI_PROTECTED_RUNTIME_FACTORY_MISSING");
          return;
        }
        logProviderBoundaryStdout("PROTECTED_RUNTIME_FACTORY_BEGIN", stageRequestId,
                                  ctx.localProvider().toUri(), role);
        protectedRuntime = config.protectedRuntimeFactory(
          ctx, *selectionProjection, groupCoordinator, workStatistics);
        logProviderBoundaryStdout("PROTECTED_RUNTIME_FACTORY_DONE", stageRequestId,
                                  ctx.localProvider().toUri(), role);
        if (groupCoordinatorFuture.valid()) {
          // This is the authorization join: no binding validation, assembly,
          // runner creation, or execution can proceed with a missing or failed
          // request-scoped coordinator.
          {
            NativeWorkScope groupWait(workStatistics, "protected-group-join", NativeWorkKind::WAIT);
            groupCoordinator = groupCoordinatorFuture.get();
          }
          logProviderBoundaryStdout("GROUP_COORDINATOR_FACTORY_DONE", stageRequestId,
                                    ctx.localProvider().toUri(), role);
        }
        if (!protectedRuntime ||
            protectedRuntime->state() != ProtectedRuntimeState::GrantVerified) {
          // Preparation requires a newly verified grant, not a drained runtime
          // or a binding-only consistency result.
          failInvocation("DI_PROTECTED_GRANT_UNAVAILABLE");
          return;
        }
        const auto fencingToken = nativeProtectedFencingToken(
          *selectionProjection, config.providerBootId, assignmentFields);
        logProviderBoundaryStdout("PROTECTED_BINDING_VALIDATE_BEGIN", stageRequestId,
                                  ctx.localProvider().toUri(), role);
          if (const auto error = validateProtectedRuntimeBinding(
              *selectionProjection, *protectedRuntime, groupCoordinator,
              config.providerBootId, fencingToken, workStatistics)) {
          logProviderStageMarker("GRANT_REJECTED", stageRequestId,
                                 ctx.localProvider().toUri(), role,
                                 requestPlanDigest, "failed", *error,
                                 stageAttemptEpoch);
          if (config.protectedResidentAuthority) {
            config.protectedResidentAuthority->retire(
              protectedResidentIdentityFor(*selectionProjection, *protectedRuntime,
                                           config.providerBootId));
          }
          protectedRuntime->cancel(*error);
          failInvocation(*error);
          return;
        }
        logProviderBoundaryStdout("PROTECTED_BINDING_VALIDATE_DONE", stageRequestId,
                                  ctx.localProvider().toUri(), role);
        logProviderStageMarker("GRANT_VERIFIED", stageRequestId,
                               ctx.localProvider().toUri(), role,
                               requestPlanDigest, "observed", {},
                               stageAttemptEpoch);
        logProviderBoundaryStdout("GRANT_STAGE_MARKER_DONE", stageRequestId,
                                  ctx.localProvider().toUri(), role);
        logProviderStageMarker("POST_GRANT_CONTINUING", stageRequestId,
                               ctx.localProvider().toUri(), role,
                               requestPlanDigest, "observed", {},
                               stageAttemptEpoch);
        logProviderBoundaryStdout("POST_GRANT_CONTINUING", stageRequestId,
                                  ctx.localProvider().toUri(), role);
      }
      if (groupCoordinator && groupCoordinator->hasCapability() &&
          groupCoordinator->capability().groupMac &&
          (!offeredGroupMac || config.tensorSignatureKeyType != ndn::KeyType::NONE)) {
        if (protectedRuntime) protectedRuntime->cancel("DI_SELECTION_GROUP_MAC_UNSUPPORTED");
        failInvocation("DI_SELECTION_GROUP_MAC_UNSUPPORTED");
        return;
      }
      if (executionPlan.training) {
        const auto& keys = ctx.assignment().scopeKeys;
        for (std::size_t i = 0; i < executionPlan.dependencies.size(); ++i) {
          const auto& edge = executionPlan.dependencies[i];
          if (!ProviderGroupCoordinator::usesTrainingEdgeKey(edge.operationKind))
            continue;
          const bool participates = edge.producers.front() == role || edge.consumers.front() == role;
          const auto key = keys.find(edge.keyScope);
          if (!groupCoordinator || participates != (key != keys.end())) {
            const bool delta = edge.operationKind == "DELTA" ||
                               edge.operationKind == "DELTA_GROUP";
            failInvocation(delta ? "DI_TRAINING_DELTA_SCOPE_MISMATCH"
                                 : "DI_TRAINING_GRADIENT_SCOPE_MISMATCH");
            return;
          }
          if (participates)
            groupCoordinator->installTrainingEdgeKey(i, key->second);
        }
      }
      logProviderBoundaryStdout("POST_PROTECTED_GRANT_DONE", stageRequestId,
                                ctx.localProvider().toUri(), role);
      const bool collectWorkerDiagnostics =
        workStatistics || runtimeTimingEnabled() || diTimelineEnvEnabled();
      if (!config.exactPacketDiskBudget &&
          ctx.assignment().scopeKeys.count(detail::NATIVE_EXACT_RETENTION_SCOPE))
        ctx.trackExactPacketRetention();
      const auto makeNetworkIo = [&] (std::size_t prefetchWorkerCount,
                                      bool useCoreFetchWorker = false,
                                      bool deferInlineRootSetup = false) {
        ProviderRoleWorker::DependencyReadySubmitter submitReady;
        if (useCoreFetchWorker) {
          const bool parallelInputs = std::any_of(executionPlan.dependencies.begin(),
            executionPlan.dependencies.end(), isSharedTensorPartial);
          auto submit = ctx.makeDependencyCompletionSubmitter(shareReadyCompletions, parallelInputs);
          submitReady = [submit = std::move(submit)](auto task) {
            return submit(std::move(task.run));
          };
        }
        auto network = std::make_shared<NdnsfCollaborationDependencyIo>(
          ctx, timeoutBudget.dependencyFetchMs, config.maxSegmentSize,
          config.freshnessMs, groupCoordinator, protectedRuntime, prefetchWorkerCount,
          workStatistics, config.exactPacketDiskBudget,
          prefetchWorkerCount != 0 && !useCoreFetchWorker
            ? state->getDependencyReadyWorkers(config.workerQueueCapacity) : nullptr,
          std::move(submitReady), collectWorkerDiagnostics, deferInlineRootSetup);
        if (config.tensorOnDemand)
          network->setManifestMemberPrefetch(false);
        if (config.tensorSignatureKeyType != ndn::KeyType::NONE)
          network->setSignaturePathOnly(true, config.tensorSignatureKeyType);
        return network;
      };
      std::shared_ptr<DependencyIo> io;
      BOOST_SCOPE_EXIT_ALL(&) {
        if (!handedOffGeneration) drainApplicationIo();
      };
      const auto assignmentExecutionPolicy = nativeProviderFieldValue(
        assignmentFields, {"executionPolicy"});
      const bool legacyPolicy =
        config.executionPolicy == "LEGACY_READY_SET_V1";
      if ((!assignmentExecutionPolicy.empty() &&
           assignmentExecutionPolicy != config.executionPolicy) ||
          (legacyPolicy && assignmentExecutionPolicy != config.executionPolicy)) {
        failInvocation("DI_EXECUTION_POLICY_MISMATCH");
        return;
      }
      std::optional<ExecutionAttemptKey> executionAttempt;
      if (config.requireExecutionAttemptBinding) {
        logProviderBoundaryStdout("EXECUTION_BINDING_BEGIN", stageRequestId,
                                  ctx.localProvider().toUri(), role);
        auto binding = validateExecutionBinding(
          assignmentFields,
          config.providerBootId,
          requestPlanDigest,
          state->attemptAuthority,
          executionControlScope(ctx, nativeProviderFieldValue(
            assignmentFields, {"executionActivationDigest"})));
        if (!binding.status) {
          std::ostringstream record;
          record << "NDNSF_DI_EXECUTION_ATTEMPT"
                 << " decision=reject"
                 << " reason=" << binding.reason
                 << " role=" << role;
          logRuntimeWarn(record.str());
          failInvocation(binding.reason);
          return;
        }
        executionAttempt = std::move(binding.attempt);
        logProviderBoundaryStdout("EXECUTION_BINDING_DONE", stageRequestId,
                                  ctx.localProvider().toUri(), role);
      }
      std::string localDependencyIdentity;
      if (localPipelineDispatch) {
        if (ctx.assignment().localDispatchHandlerThreads < 2)
          throw std::runtime_error("DI_LOCAL_DEPENDENCY_HANDLER_CAPACITY");
        if (!protectedRuntime || !groupCoordinator || !groupCoordinator->hasCapability())
          throw std::runtime_error("DI_LOCAL_DEPENDENCY_AUTHORITY_MISSING");
        const auto& projection = *selectionProjection;
        const auto& range = *projection.dataflow.endpointRange;
        if (range.epochCount > std::numeric_limits<std::size_t>::max() / 2)
          throw std::length_error("DI_LOCAL_DEPENDENCY_EPOCH_RANGE");
        const auto groupDigest = groupCoordinator->capability().capabilityDigest;
        localDependencyIdentity = nativePlanningDigest(nativeCanonicalJson(NativeJson{
          {"requester", ctx.requesterName().toUri()}, {"service", ctx.assignment().service.toUri()},
          {"request", projection.requestId}, {"attempt", projection.attempt},
          {"plan", projection.planDigest}, {"selection", ctx.assignment().selectionDigest},
          {"group", groupDigest},
          {"lease", nativeProviderFieldValue(assignmentFields, {"executionLeaseId"})},
          {"epoch_count", range.epochCount}, {"operation_stride", range.operationStride}}));
        localAttemptAuthority = executionAttempt;
        localAttempt = state->localDependencyAttempt(ctx.assignment().localDispatchRoles,
          localDependencyIdentity, 2 * range.epochCount,
          std::min<std::uint64_t>(groupCoordinator->capability().maxInflightBytes, 64ULL << 20));
      }
      if (selectionProjection && selectionProjection->selectedRoleContract().nicBytesPerSecond &&
          (!config.selectionProvisionedRoles || config.executionLeaseTable == nullptr)) {
        failInvocation("LEASE_BINDING_MISMATCH");
        return;
      }
      if (config.executionLeaseTable != nullptr) {
        const auto& fields = assignmentFields;
        const auto leaseId = nativeProviderFieldValue(fields, {"executionLeaseId"});
        const auto providerEpoch = nativeProviderFieldValue(
          fields, {"executionLeaseEpoch"});
        const auto transactionId = nativeProviderFieldValue(
          fields, {"executionLeaseTransactionId", "executionRequestId"});
        const auto planDigest = nativeProviderFieldValue(
          fields, {"executionLeasePlanDigest"});
        const auto bindingProofText = nativeProviderFieldValue(
          fields, {"executionLeaseBindingProof"});
        const auto providerRoleCountText = nativeProviderFieldValue(
          fields, {"executionLeaseProviderRoleCount"});
        if (leaseId.empty() || providerEpoch.empty() || transactionId.empty() ||
            planDigest.empty() || bindingProofText.empty() ||
            config.executionLeaseTargetService.empty()) {
          failInvocation("LEASE_BINDING_MISMATCH");
          return;
        }
        if (config.selectionProvisionedRoles) {
          const auto& ownership = selectionProjection->providerOwnership();
          std::vector<std::string> localRoles;
          for (const auto& [ownedRole, owner] : ownership) {
            if (owner == selectionProjection->provider)
              localRoles.push_back(ownedRole);
          }
          expectedProviderRoles = localRoles.size();
          const auto proof = nativeExecutionLeaseProof(
            ctx.requesterName().toUri(), selectionProjection->provider,
            config.executionLeaseTargetService, selectionProjection->requestId,
            requestPlanDigest, config.providerBootId, localRoles);
          const auto resources = NativeLeaseResourceProof::decode(bindingProofText);
          const auto selectedCharge = resources.charges.find(role);
          const auto admittedCharge = nativeLeaseResourceCharge(
            selectionProjection->selectedRoleContract(), config.onnxCpuThreads);
          if (transactionId != selectionProjection->requestId || planDigest != requestPlanDigest ||
              expectedProviderRoles == 0 || resources.binding != proof ||
              selectedCharge == resources.charges.end() ||
              selectedCharge->second.hostBytes != admittedCharge.hostBytes ||
              selectedCharge->second.stagingBytes != admittedCharge.stagingBytes ||
              selectedCharge->second.deviceMemoryMiB != admittedCharge.deviceMemoryMiB ||
              selectedCharge->second.cpuMillicores != admittedCharge.cpuMillicores ||
              selectedCharge->second.nicBytesPerSecond != admittedCharge.nicBytesPerSecond ||
              (!providerRoleCountText.empty() &&
               providerRoleCountText != std::to_string(expectedProviderRoles))) {
            failInvocation("LEASE_BINDING_MISMATCH");
            return;
          }
        }
        ndn_service_framework::ExecutionLeaseBinding binding;
        binding.requesterName = ctx.requesterName().toUri();
        binding.requestId = transactionId;
        binding.serviceName = config.executionLeaseTargetService;
        binding.planDigest = planDigest;
        binding.resourceBindingSchema = config.selectionProvisionedRoles
          ? NATIVE_EXECUTION_RESOURCE_SCHEMA : "ndnsf-di-binding-v1";
        binding.resourceBindingProof = ndn::Buffer(
          reinterpret_cast<const uint8_t*>(bindingProofText.data()),
          bindingProofText.size());
        const auto activationStart = std::chrono::steady_clock::now();
        const auto now = static_cast<uint64_t>(std::max<long long>(0, epochMs()));
        if (config.requireExecutionActivation) {
          const auto activationDigest = nativeProviderFieldValue(
            fields, {"executionActivationDigest"});
          const auto activationMembers = nativeProviderFieldValue(
            fields, {"executionActivationMembers"});
          const auto activationLocalMember = nativeProviderFieldValue(
            fields, {"executionActivationLocalMember"});
          if (activationDigest.empty() || activationMembers.empty() ||
              activationLocalMember.empty() ||
              activationMembers.find(activationLocalMember) == std::string::npos) {
            failInvocation("DI_EXECUTION_ACTIVATION_BINDING_MISMATCH");
            return;
          }
        }
        logProviderBoundaryStdout("LEASE_ACTIVATION_BEGIN", stageRequestId,
                                  ctx.localProvider().toUri(), role);
        const auto proposedDeadline = now + std::max<uint64_t>(1, config.executionLeaseHardDeadlineMs);
        const auto activationKey = "activate:" + transactionId;
        const auto deadlineProposal =
          localAttempt ? localAttempt->leaseDeadline(proposedDeadline) : proposedDeadline;
        const auto activated = config.selectionProvisionedRoles && expectedProviderRoles > 1 ?
          state->activateSharedExecutionLease(
            leaseId, providerEpoch, binding, activationKey, now, deadlineProposal) :
          config.executionLeaseTable->validateAndActivate(
            leaseId, providerEpoch, binding, activationKey, now, deadlineProposal);
        if (!activated.status || activated.lease.executionDeadlineMs <= now) {
          failInvocation(activated.status ? "LEASE_EXPIRED" : activated.reasonCode);
          return;
        }
        logProviderBoundaryStdout("LEASE_ACTIVATION_DONE", stageRequestId,
                                  ctx.localProvider().toUri(), role);
        activatedLeaseId = leaseId;
        activatedProviderEpoch = providerEpoch;
        activatedRequester = binding.requesterName;
        activatedRole = role;
        activatedLeaseDeadline = activated.lease.executionDeadlineMs;
        // All material access, adapter work and child rounds share the tighter
        // local/authority execution fence, including for older Requesters.
        ctx.limitWorkDeadline(activationStart +
          std::chrono::milliseconds(activatedLeaseDeadline - now));
        if (!config.selectionProvisionedRoles && localPipelineDispatch) expectedProviderRoles = 2;
        if (!config.selectionProvisionedRoles && !providerRoleCountText.empty()) {
          try {
            const auto declaredRoles = std::max<std::size_t>(
              1, static_cast<std::size_t>(std::stoull(providerRoleCountText)));
            if (localPipelineDispatch && declaredRoles != expectedProviderRoles)
              throw std::invalid_argument("co-located lease must name both roles");
            expectedProviderRoles = declaredRoles;
          }
          catch (const std::exception&) {
            completeExecutionLease();
            failInvocation("LEASE_BINDING_MISMATCH");
            return;
          }
        }
      }
      const auto bindingError = (selectionProjection &&
                                 config.runnerPreparationFactory)
        ? std::optional<std::string>{}
        : validateNativeProviderAssignmentPayload(
            state->runnerSpecs, role, ctx.assignment().assignmentPayload,
            selectionProjection ? &*selectionProjection : nullptr);
      if (bindingError) {
        if (nativeTraceEnabled()) {
          std::ostringstream record;
          record << "NDNSF_DI_RESOURCE_BINDING_REJECTED"
                 << " session=" << ctx.sessionId()
                 << " role=" << role
                 << " reason=" << *bindingError;
          logRuntimeWarn(record.str());
        }
        completeExecutionLease();
        failInvocation(*bindingError);
        return;
      }
      if (selectionProjection) {
        if (const auto ownershipError = validateFixedProviderOwnership(*selectionProjection, groupCoordinator)) {
          completeExecutionLease();
          failInvocation(*ownershipError);
          return;
        }
        if (config.sharedModelSource && !selectionProjection->modelObjectKeys)
          throw std::runtime_error("DI_SHARED_MODEL_STORED_LEASE_REQUIRED");
        // Material reads follow current authorization and lease activation.
        if (selectionProjection->modelObjectKeys) {
          if (!protectedRuntime || protectedRuntime->state() != ProtectedRuntimeState::GrantVerified)
            throw std::invalid_argument("model object keys require the verified current role grant");
          NativeWorkScope modelKeys(workStatistics, "model-object-key-admission",
                                    NativeWorkKind::UNCLASSIFIED);
          auto objectKeyLease = nativeInstallModelObjectKeys(
            ctx, *selectionProjection, config.providerBootId,
            ctx.assignment().workDeadline, workStatistics);
          const bool storedReference = selectionProjection->modelObjectKeys->value(
            "schema", std::string{}) == "ndnsf-di-stored-model-object-keys-reference-v1";
          if (storedReference != static_cast<bool>(objectKeyLease))
            throw std::runtime_error("DI_STORED_MODEL_OBJECT_KEY_LEASE_MISMATCH");
          if (config.sharedModelSource) {
            if (!objectKeyLease)
              throw std::runtime_error("DI_SHARED_MODEL_STORED_LEASE_REQUIRED");
            const auto start = std::chrono::steady_clock::now();
            const auto bytes = nativeAcquireSharedModelSource(
              ctx, *objectKeyLease, *selectionProjection, *config.sharedModelSource);
            sharedSourceNames = objectKeyLease->objectNames();
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - start).count();
            logRuntimeEvidence("NDNSF_DI_SHARED_MODEL_READY requestId=" + stageRequestId +
              " role=" + role + " verifiedBytes=" + std::to_string(bytes) +
              " acquisitionUs=" + std::to_string(us));
          }
          selectionProjection->storedModelObjectKeyLease = std::move(objectKeyLease);
          if (selectionProjection->storedModelObjectKeyLease) {
            selectionProjection->storedModelCacheIdentity =
              selectionProjection->storedModelObjectKeyLease->cacheIdentity();
          }
        }
        if (selectionProjection->generationContract.enabled) {
          const auto& digest = selectionProjection->generationContract.tokenizerDigest;
          if (config.generationDecodersFactory) {
            auto decoders = config.generationDecodersFactory(digest);
            authenticatedGeneration.textDecoder = std::move(decoders.full);
            authenticatedGeneration.stableTextDecoder = std::move(decoders.stable);
          }
          else if (config.generationTextDecoderFactory) {
            if (authenticatedGeneration.requireTextOutput)
              throw std::invalid_argument(
                "streamed generation requires paired full/stable token decoders");
            authenticatedGeneration.textDecoder = config.generationTextDecoderFactory(digest);
          }
          else if (config.selectionProvisionedRoles && authenticatedGeneration.requireTextOutput) {
            auto decoders = makeNativeStoredTokenizerDecoders(ctx, *selectionProjection);
            authenticatedGeneration.textDecoder = std::move(decoders.full);
            authenticatedGeneration.stableTextDecoder = std::move(decoders.stable);
          }
        }
      }
      if (selectionProjection && canCacheFixedProviderCover(*selectionProjection)) {
        // Cache storage follows current authorization. A cache hit never
        // substitutes for any of the grant/lease checks above.
        const auto requester = ctx.requesterName().toUri();
        const auto service = ctx.assignment().service.toUri();
        auto fixed = referencedFixed
          ? state->fixedRoleAssignments.find(requester, service, referencedFixed->provider(),
              referencedFixed->roleOwner()->selectedRole, referencedFixed->digest(), workStatistics)
          : state->fixedRoleAssignments.findMatching(requester, service, *selectionProjection,
              workStatistics);
        if (!fixed) {
          fixed = state->fixedRoleAssignments.remember(requester, service,
            referencedFixed ? referencedFixed : nativeFixedRoleAssignmentV1FromProjection(*selectionProjection),
            workStatistics);
        }
        selectionProjection->fixedRoleOwner = fixed->roleOwner();
        selectionProjection->fixedExecutionTemplateOwner = fixed->executionTemplate();
        selectionProjection->selectedRole = {};
        selectionProjection->assembly = {};
      }
      // The V3 Selection projection is itself the authenticated request
      // identity.  A non-lease local full-plan execution still reconstructs
      // RoleSpec objects from the plan below; preserve the projection's
      // request/attempt binding for those objects so execution evidence is
      // correlated with the Selection that authorized the run.  Keep this
      // separate from executionAttempt: only lease-bound attempts were
      // admitted to attemptAuthority and may be completed below.
      const auto roleExecutionAttempt = executionAttempt
        ? executionAttempt
        : (selectionProjection
             ? std::optional<ExecutionAttemptKey>{ExecutionAttemptKey{
                 selectionProjection->requestId,
                 selectionProjection->attempt}}
             : std::nullopt);
      const auto executionSessionId = executionAttempt
        ? executionAttempt->scopedSessionId()
        : ctx.sessionId();
      auto roleSpec = selectionProjection
        ? roleSpecFromSelectionProjectionV3(
            *selectionProjection, ctx.localProvider().toUri())
        : (executionAttempt
            ? roleSpecFor(executionPlan,
                          role,
                          *executionAttempt,
                          assignment,
                          ctx.localProvider().toUri())
            : roleSpecFor(executionPlan,
                          role,
                          executionSessionId,
                              assignment,
                              ctx.localProvider().toUri()));
      if (selectionProjection && !authenticatedGeneration.enabled &&
          roleSpec.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2) {
        const bool readsRequest = std::any_of(roleSpec.steps->begin(), roleSpec.steps->end(),
          [] (const auto& step) {
            return std::any_of(step.inputSlots.begin(), step.inputSlots.end(),
              [] (const auto& slot) { return slot.source == "EPOCH_INPUT"; });
          });
        const auto requestEdge = std::find_if(roleSpec.inputs.begin(), roleSpec.inputs.end(),
          [] (const auto& edge) { return edge.operationKind == "APPLICATION_INPUT"; });
        if (readsRequest != (requestEdge != roleSpec.inputs.end()) ||
            (readsRequest && std::count_if(roleSpec.inputs.begin(), roleSpec.inputs.end(),
               [&] (const auto& edge) {
                 return edge.operationKind == "APPLICATION_INPUT" ||
                        edge.scope == requestEdge->scope;
               }) != 1)) {
          throw std::invalid_argument("V3 finite step plan has no unique application input binding");
        }
      }
      logProviderBoundaryStdout("ROLE_SPEC_READY", stageRequestId,
                                ctx.localProvider().toUri(), role);
      const bool trainingRole = roleSpec.training != nullptr;
      const std::string trainingPlanDigest = trainingRole
        ? nativePlanningDigest(nativeCanonicalJson(roleSpec.training->canonicalJson()))
        : std::string{};
      std::optional<NativeTrainingRoleBindingV1> trainingBinding;
      std::string trainingProgramMaterial;
      bool trainingRoleAnswers = false;
      if (trainingRole) {
        // A training role is admitted before any runner starts and before any
        // sample is read: the attempt must still be current, the role must
        // carry no inference contract, the sealed plan must be the one this
        // Selection binds, and a training adapter must be configured.
        const bool attemptCurrent = ctx.hasCurrentWorkAuthority() &&
          (!executionAttempt || state->attemptAuthority.isAuthoritative(*executionAttempt)) &&
          std::chrono::steady_clock::now() < ctx.assignment().workDeadline &&
          (!ctx.isStreamed() || !ctx.streamCancelled());
        if (!attemptCurrent) {
          completeExecutionLease();
          failInvocation("DI_TRAINING_ATTEMPT_EXPIRED");
          return;
        }
        // A multi-replica training role carries its sealed training edges in the
        // ordinary input/output sets, because the worker builds the delivery
        // port from them. Only an edge that is not a sealed training edge of
        // this role's own plan conflicts; a step template or an authenticated
        // generation still does.
        bool trainingContractConflict =
          roleSpec.steps != nullptr || authenticatedGeneration.enabled;
        if (roleSpec.training) {
          const auto& sealedEdges = roleSpec.training->edges;
          const auto isSealedEdge = [&sealedEdges, &roleSpec] (const DependencyEdge& edge,
                                                                bool output) {
            return std::any_of(sealedEdges.begin(), sealedEdges.end(),
              [&edge, &roleSpec, output] (const NativeTrainingPlanEdgeV1& sealed) {
                if (sealed.operationKind != edge.operationKind ||
                    sealed.writers.front() != edge.producerRole) {
                  return false;
                }
                if (output) return edge.producerRole == roleSpec.role;
                return edge.consumerRole == roleSpec.role &&
                  std::find(sealed.readers.begin(), sealed.readers.end(), roleSpec.role) !=
                    sealed.readers.end();
              });
          };
          for (const auto& edge : roleSpec.inputs)
            if (!isSealedEdge(edge, false)) trainingContractConflict = true;
          for (const auto& edge : roleSpec.outputs)
            if (!isSealedEdge(edge, true)) trainingContractConflict = true;
        }
        else if (!roleSpec.inputs.empty() || !roleSpec.outputs.empty()) {
          trainingContractConflict = true;
        }
        if (trainingContractConflict) {
          completeExecutionLease();
          failInvocation("DI_TRAINING_ROLE_CONTRACT_CONFLICT");
          return;
        }
        if (selectionProjection) {
          const auto& contract = selectionProjection->selectedRoleContract();
          if (!contract.trainingBinding ||
              contract.trainingBinding->planDigest != trainingPlanDigest) {
            completeExecutionLease();
            failInvocation("DI_TRAINING_FOREIGN_PLAN");
            return;
          }
          trainingBinding = contract.trainingBinding;
          trainingRoleAnswers = selectionProjection->dataflow.terminalResponseOwner;
        }
        if (!trainingBinding) {
          completeExecutionLease();
          failInvocation("DI_TRAINING_FOREIGN_PLAN");
          return;
        }
        if (config.executionPolicy != "DATA_DRIVEN_V2" || !config.runnerPreparationFactory ||
            !config.training || !config.trainingSessionPreparationFactory) {
          completeExecutionLease();
          failInvocation("DI_TRAINING_ADAPTER_MISSING");
          return;
        }
        // The Requester checked the signed offers during placement. Independently
        // enforce this Provider's permission before preparing a runner or opening a shard.
        const auto& owners = selectionProjection->grantLeaseScope
          ? selectionProjection->grantLeaseScope->providerByRole : assignment.providerByRole;
        if (!config.training->authorizesRole(ctx.requesterName().toUri(), *trainingBinding,
                                             owners)) {
          completeExecutionLease();
          failInvocation("DI_TRAINING_ROLE_NOT_AUTHORIZED");
          return;
        }
        // The program material is protected request input. It is read from the
        // admitted request envelope, which the parser already verified against
        // the request's own training binding, and never from an ACK or a
        // discovery projection.
        const auto trainingRequest = parseNativeRequestEnvelope(requestPayloadText);
        const auto delivered = trainingRequest
          ? nativeRequestTrainingProgramMaterial(*trainingRequest) : std::nullopt;
        if (delivered) {
          if (delivered->size() > config.training->maxProgramMaterialBytes) {
            completeExecutionLease();
            failInvocation("DI_TRAINING_PROGRAM_MATERIAL_TOO_LARGE");
            return;
          }
          trainingProgramMaterial = *delivered;
        }
        else if (config.training->programMaterialSource) {
          trainingProgramMaterial =
            config.training->programMaterialSource(trainingBinding->programDigest);
        }
        if (trainingProgramMaterial.empty()) {
          completeExecutionLease();
          failInvocation("DI_TRAINING_PROGRAM_MATERIAL_MISSING");
          return;
        }
      }
      const auto localWorkCurrent = [&ctx, state, executionAttempt] {
        return ctx.hasCurrentWorkAuthority() &&
               (!executionAttempt || state->attemptAuthority.isAuthoritative(*executionAttempt)) &&
               std::chrono::steady_clock::now() < ctx.assignment().workDeadline &&
               (!ctx.isStreamed() || !ctx.streamCancelled());
      };
      if (localAttempt) {
        localAttempt->attach(role, localDependencyIdentity,
                             selectionProjection->deviceBinding.mode == "CPU",
                             ctx.assignment().workDeadline);
        localDependencyRoute = localAttempt->awaitRoute(localWorkCurrent);
      }
      if (selectionProjection && selectionProjection->conversationTurnBinding &&
          selectionProjection->conversationTurnBinding->serviceName !=
            ctx.assignment().service.toUri()) {
        completeExecutionLease();
        failInvocation("CONVERSATION_SERVICE_BINDING_MISMATCH");
        return;
      }
      if (selectionProjection && selectionProjection->conversationTurnBinding) {
        const auto& turn = *selectionProjection->conversationTurnBinding;
        const auto acquire = [&] {
          return state->runtime.tryAcquireConversationExecution(
            ctx.requesterName().toUri(), ctx.assignment().service.toUri(), turn.conversationId);
        };
        conversationAdmission = localAttempt
          ? localAttempt->acquireConversationUse(acquire) : acquire();
        if (!conversationAdmission) {
          completeExecutionLease();
          failInvocation("PROVIDER_CONVERSATION_SAVE_FENCED");
          return;
        }
      }
      if (selectionProjection &&
          selectionProjection->conversationStateReference && !selectionProjection->protectedKvRestore) {
        if (config.conversationStateKeyScope.empty()) {
          completeExecutionLease();
          failInvocation("PROVIDER_CONVERSATION_READY_SCOPE_MISSING");
          return;
        }
        if (selectionProjection->generationContract.generationId.empty()) {
          completeExecutionLease();
          failInvocation("PROVIDER_CONVERSATION_GENERATION_ID_MISSING");
          return;
        }
        const auto lookupNowMs = static_cast<std::uint64_t>(
          std::max<long long>(0, epochMs()));
        auto resolved = state->runtime.resolveConversationState(
          *selectionProjection->conversationStateReference, lookupNowMs,
          ctx.requesterName().toUri());
        if (!resolved) {
          completeExecutionLease();
          failInvocation("PROVIDER_CONVERSATION_STATE_MISSING");
          return;
        }
        const auto& selected = selectionProjection->selectedRoleContract();
        if (selected.backend == "onnxruntime-cuda" && selected.roleKind == "PIPELINE_RANGE") {
          const auto runner = state->runtime.committedConversationRunner(*resolved, lookupNowMs);
          const auto evidence = runner ? runner->executionEvidenceSnapshot() : std::nullopt;
          if (!evidence || selected.deviceSet.size() != 1 ||
              validateExpectedRuntimeReadiness(*evidence, false, selected.selectedRole,
                selected.backend, selected.deviceSet.front(), selected.artifactDigest)) {
            completeExecutionLease();
            failInvocation("PROVIDER_CONVERSATION_CUDA_RUNNER_MISMATCH");
            return;
          }
        }
        roleSpec.conversationStateBinding = std::move(*resolved);
        roleSpec.conversationStateLookupNowMs = lookupNowMs;

        // This publishes local state admission. Existing data dependencies
        // remain the computation gate for this selected role.
        publishConversationStateReady(ctx, *selectionProjection, *roleSpec.conversationStateBinding,
          config.conversationStateKeyScope, workStatistics, "state-hit");
      }
      // Request-scoped serving prepares its runner after authenticated Selection.
      const auto* readinessRunnerSpec = config.runnerPreparationFactory
        ? nullptr : runnerSpecForRole(state->runnerSpecs, role);
      const auto deploymentRevision = nativeProviderFieldValue(
        assignmentFields, {"deploymentRevision", "revision", "planRevision"});
      const auto adapterIdentity = readinessRunnerSpec == nullptr
        ? std::string("native")
        : (!readinessRunnerSpec->backend.empty()
             ? readinessRunnerSpec->backend
             : readinessRunnerSpec->kind);
      const auto reportStatus =
        [this, role, selected = selectionProjection.has_value(), deploymentRevision,
         requestPlanDigest, adapterIdentity,
         attemptEpoch = executionAttempt ? executionAttempt->attemptEpoch : std::uint64_t{1}]
        (const std::string& operationId, const std::string& operation,
         const std::string& stateName, std::uint64_t sequence, double progress,
         const std::string& phase) {
        auto& ctx = this->ctx;
        if (selected) {
          logProviderBoundaryStdout("STATUS_REPORT_BEGIN", stageRequestId,
                                    ctx.localProvider().toUri(), role);
          logRuntimeEvidence(
            std::string("NDNSF_DI_STATUS_REPORT_BEGIN provider=") +
            ctx.localProvider().toUri() + " requestId=" + stageRequestId +
            " role=" + role + " operationId=" + operationId +
            " state=" + stateName + " phase=" + phase);
        }
        ndn_service_framework::ServiceProvider::ServiceOperationStatus status;
        status.operationId = operationId;
        status.operation = operation;
        status.role = role;
        status.attempt = attemptEpoch;
        status.epoch = 1;
        status.sequence = sequence;
        status.state = stateName;
        status.progressKnown = true;
        status.progress = progress;
        status.createdAtMs = static_cast<std::uint64_t>(
          std::max<long long>(0, epochMs()));
        status.updatedAtMs = status.createdAtMs;
        status.expiresAtMs = status.createdAtMs + 120000;
        status.detailsSchema = "ndnsf-di-preparation-progress-v1";
        const auto details = std::string("{\"phase\":\"") + phase +
          "\",\"deploymentRevision\":\"" +
              (deploymentRevision.empty() ? requestPlanDigest : deploymentRevision) +
          "\",\"adapter\":\"" + adapterIdentity + "\"}";
        status.detailsPayload = ndn::Buffer(
          reinterpret_cast<const std::uint8_t*>(details.data()), details.size());
        ctx.reportOperationStatus(std::move(status));
        if (selected) {
          logProviderBoundaryStdout("STATUS_REPORT_DONE", stageRequestId,
                                    ctx.localProvider().toUri(), role);
          logRuntimeEvidence(
            std::string("NDNSF_DI_STATUS_REPORT_DONE provider=") +
            ctx.localProvider().toUri() + " requestId=" + stageRequestId +
            " role=" + role + " operationId=" + operationId +
            " state=" + stateName + " phase=" + phase);
        }
      };
      const auto readinessOperationId =
        ctx.assignment().selectionDigest + ":" + role + ":readiness";
      const auto executionOperationId =
        ctx.assignment().selectionDigest + ":" + role + ":execution";
      const auto preparationStatusSequence =
        std::make_shared<std::atomic<std::uint64_t>>(0);
      const auto runnerPreparationSequence =
        std::make_shared<std::atomic<std::uint64_t>>(0);
      std::function<void()> executionGuard;
      if (protectedRuntime) {
        executionGuard = [protectedRuntime = protectedRuntime] {
          protectedRuntime->withContentKey(epochMs(), [] (const auto&) {});
        };
      }
      if (selectionProjection && !selectionProjection->conversationTurnBinding &&
          ctx.assignment().scopeKeys.count(detail::NATIVE_CANCELLATION_SCOPE)) {
        executionCommitMutex = std::make_shared<std::mutex>();
        cancellationMonitor = std::make_unique<NativeCancellationMonitor>(ctx,
          detail::NativeCancellationBinding{ctx.sessionId(), selectionProjection->attempt,
            role, selectionProjection->planDigest}, executionCommitMutex, groupCoordinator);
        executionGuard = [&ctx, prior = std::move(executionGuard)] {
          if (!ctx.hasCurrentWorkAuthority())
            throw std::runtime_error("DI_EXECUTION_CANCELLED_OR_EXPIRED");
          if (prior) prior();
        };
      }
      if (selectionProjection && selectionProjection->automaticShapeSeed) {
        executionGuard = [&ctx, prior = std::move(executionGuard)] {
          if (!ctx.hasCurrentWorkAuthority() ||
              std::chrono::steady_clock::now() >= ctx.assignment().workDeadline ||
              (ctx.isStreamed() && ctx.streamCancelled()))
            throw std::runtime_error("DI_EXECUTION_CANCELLED_OR_EXPIRED");
          if (prior) prior();
        };
      }
      ProviderRoleWorker::NativeRunnerPreparation prepareRunner;
      if (config.executionPolicy == "DATA_DRIVEN_V2") {
        const auto expectedBackend = nativeProviderFieldValue(
          assignmentFields, {"backend", "executionBackend"});
        const auto expectedDevice = nativeProviderFieldValue(
          assignmentFields, {"device", "executionDevice"});
        const auto expectedArtifact = nativeProviderFieldValue(
          assignmentFields,
          {"artifactDigest", "fragmentDigest", "modelFragmentDigest"});
        if (selectionProjection && config.runnerPreparationFactory) {
          const auto projection = *selectionProjection;
          const auto preparationFactory = config.runnerPreparationFactory;
          const auto runnerFactory = state->runnerFactory;
          const auto runnerReuseLookup = config.runnerReuseLookup;
          prepareRunner = [&ctx, projection, preparationFactory, runnerFactory,
                           protectedRuntime = protectedRuntime, executionGuard,
                           runnerReuseLookup, compileTpOnnx, onnxCpuThreads = config.onnxCpuThreads,
                           expectedBackend, expectedDevice, expectedArtifact,
                           role, reportStatus, readinessOperationId,
                           preparationStatusSequence, runnerPreparationSequence,
                           stageAttemptEpoch = stageAttemptEpoch] () -> NativePreparedRunner {
            const detail::ScopedFixedAssignmentWork fixedWork(projection.requestId, "provider-preparation");
            const auto preparationId = std::to_string(
              runnerPreparationSequence->fetch_add(1, std::memory_order_relaxed) + 1);
            logProviderBoundaryStdout("RUNNER_PREPARATION_BEGIN", projection.requestId,
                                      ctx.localProvider().toUri(), role);
            logProviderStageMarker("ASSEMBLY_STARTED", projection.requestId,
                                   ctx.localProvider().toUri(), role,
                                   projection.planDigest, "observed", {},
                                   stageAttemptEpoch, preparationId);
            if (executionGuard) executionGuard();
            const auto admitCurrentAutomaticRunner = [&] (const auto& runner)
                -> std::shared_ptr<const AutomaticOnnxRequestBinding> {
              if (!projection.automaticShapeSeed) return {};
              NativeRequestControl control;
              control.requestId = projection.requestId;
              control.attempt = projection.attempt;
              control.deadline = ctx.assignment().workDeadline;
              control.cancelled = [&ctx, executionGuard] {
                if (!ctx.hasCurrentWorkAuthority() ||
                    (ctx.isStreamed() && ctx.streamCancelled())) return true;
                if (executionGuard) executionGuard();
                return false;
              };
              control.requireActive();
              auto binding = runner->validateAutomaticRequestBinding(projection, control);
              if (!binding) throw std::invalid_argument("AUTOMATIC_REQUEST_BINDING_REQUIRED");
              if (binding->envelope().maxNewTokens != 0)
                (void)binding->generation();
              control.requireActive();
              return binding;
            };
            if (runnerReuseLookup) {
              auto runner = runnerReuseLookup(projection, protectedRuntime);
              if (runner && (runner->stepInterval() != nullptr) == compileTpOnnx) {
                logRuntimeEvidence(
                  std::string("NDNSF_DI_PROVIDER_PREPARATION phase=RUNNER_REUSE_HIT") +
                  " requestId=" + projection.requestId +
                  " attemptEpoch=" + stageAttemptEpoch +
                  " provider=" + ctx.localProvider().toUri() +
                  " role=" + role + " planDigest=" + projection.planDigest +
                  " detail=live-runner");
                if (executionGuard) executionGuard();
                const auto evidence = runner->executionEvidenceSnapshot();
                if (!evidence) {
                  throw std::runtime_error("DI_RUNTIME_EVIDENCE_MISSING");
                }
                if (const auto error = validateExpectedRuntimeReadiness(
                      *evidence, projection.assemblyContract().mergeKind == "NATIVE_POSTPROCESS",
                      role, expectedBackend, expectedDevice,
                      expectedArtifact)) {
                  throw std::runtime_error(*error);
                }
                const auto binding = admitCurrentAutomaticRunner(runner);
                logProviderStageMarker("RUNNER_READY", projection.requestId,
                                       ctx.localProvider().toUri(), role,
                                       projection.planDigest, "observed", {},
                                       stageAttemptEpoch, preparationId);
                reportStatus(readinessOperationId, "ensure-deployment", "DONE",
                             preparationStatusSequence->fetch_add(
                               1, std::memory_order_relaxed) + 1,
                             1.0, "READY");
                return {std::move(runner), binding};
              }
            }
            logProviderBoundaryStdout("RUNNER_PREPARATION_FACTORY_BEGIN",
                                      projection.requestId,
                                      ctx.localProvider().toUri(), role);
            auto spec = preparationFactory(ctx, projection, protectedRuntime);
            spec.onnxCpuThreads = onnxCpuThreads;
            logProviderBoundaryStdout("RUNNER_PREPARATION_FACTORY_DONE",
                                      projection.requestId,
                                      ctx.localProvider().toUri(), role);
            if (const auto error = validateNativePreparedRunnerSpec(
                  projection, spec)) {
              throw std::runtime_error(*error);
            }
            if (executionGuard) executionGuard();
            logProviderBoundaryStdout("RUNNER_CREATE_BEGIN", projection.requestId,
                                      ctx.localProvider().toUri(), role);
            auto runner = [&] {
              if (!compileTpOnnx) return runnerFactory->create(spec);
              std::vector<NativeExecutionStepSpec> steps;
              for (const auto& step : projection.plan.steps)
                if (step.unitId == role) steps.push_back(step);
              const auto headStep = role + "/HEAD";
              const bool sampleLastLogitsOnly = projection.dataflow.terminalResponseOwner &&
                std::none_of(projection.plan.dependencies.begin(), projection.plan.dependencies.end(),
                  [&] (const auto& edge) {
                    if (edge.operationKind == "TOKEN_FEEDBACK") return false;
                    if (!edge.producerStepId.empty()) return edge.producerStepId == headStep;
                    return std::find(edge.producers.begin(), edge.producers.end(), role) !=
                      edge.producers.end();
                  });
              return qwen::prepareQwenTensorInterval(spec, steps, *runnerFactory,
                                                    sampleLastLogitsOnly, [&] {
                if (!ctx.hasCurrentWorkAuthority() ||
                    std::chrono::steady_clock::now() >= ctx.assignment().workDeadline ||
                    (ctx.isStreamed() && ctx.streamCancelled()))
                  throw std::runtime_error("DI_RANK_INTERVAL_CANCELLED_OR_EXPIRED");
                if (executionGuard) executionGuard();
              });
            }();
            logProviderBoundaryStdout("RUNNER_CREATE_DONE", projection.requestId,
                                      ctx.localProvider().toUri(), role);
            if (executionGuard) executionGuard();
            const auto evidence = runner->executionEvidenceSnapshot();
            if (!evidence) {
              throw std::runtime_error("DI_RUNTIME_EVIDENCE_MISSING");
            }
            if (const auto error = validateExpectedRuntimeReadiness(
                  *evidence, projection.assemblyContract().mergeKind == "NATIVE_POSTPROCESS",
                  role, expectedBackend, expectedDevice,
                  expectedArtifact)) {
              throw std::runtime_error(*error);
            }
            const auto binding = admitCurrentAutomaticRunner(runner);
            logProviderStageMarker("RUNNER_READY", projection.requestId,
                                   ctx.localProvider().toUri(), role,
                                   projection.planDigest, "observed", {},
                                   stageAttemptEpoch, preparationId);
            reportStatus(readinessOperationId, "ensure-deployment", "DONE",
                         preparationStatusSequence->fetch_add(
                           1, std::memory_order_relaxed) + 1,
                         1.0, "READY");
            return {std::move(runner), binding};
          };
        }
        else {
          const auto evidence = std::find_if(
            state->executionEvidence.begin(), state->executionEvidence.end(),
            [&role] (const ExecutionEvidence& item) {
              return std::find(item.roles.begin(), item.roles.end(), role) !=
                item.roles.end();
            });
          if (evidence == state->executionEvidence.end()) {
            completeExecutionLease();
            failInvocation("DI_RUNTIME_EVIDENCE_MISSING");
            return;
          }
          if (readinessRunnerSpec == nullptr) {
            completeExecutionLease();
            failInvocation("DI_RUNTIME_ASSIGNMENT_INCOMPLETE");
            return;
          }
          const bool nativePostprocess = readinessRunnerSpec->kind == "native-yolo-postprocess";
          if (selectionProjection && nativePostprocess !=
              (selectionProjection->assemblyContract().mergeKind == "NATIVE_POSTPROCESS")) {
            completeExecutionLease();
            failInvocation("DI_RUNTIME_RUNNER_KIND_MISMATCH");
            return;
          }
          const auto readinessError = validateExpectedRuntimeReadiness(
            *evidence, nativePostprocess, role, expectedBackend, expectedDevice, expectedArtifact);
          if (readinessError) {
            completeExecutionLease();
            failInvocation(*readinessError);
            return;
          }
          // Preassembled compatibility is READY before queue execution because
          // its configured runner was already loaded and warmed at startup.
          reportStatus(readinessOperationId, "ensure-deployment", "DONE", 1,
                       1.0, "READY");
        }
      }
      else {
        reportStatus(readinessOperationId, "ensure-deployment", "DONE", 1,
                     1.0, "READY");
      }

      if (trainingRole && prepareRunner) {
        // A training role is prepared by the configured adapter, and the
        // prepared runner must be a training session bound to exactly this
        // Selection's plan, request, attempt, role and adapter. A wrong adapter
        // or a foreign plan is rejected here, before the session starts and
        // before any sample is read.
        auto trainingPreparation = std::move(prepareRunner);
        const auto expectedAdapter = selectionProjection
          ? selectionProjection->selectedRoleContract().adapterId : std::string{};
        const auto expectedRequestId = roleExecutionAttempt
          ? roleExecutionAttempt->requestId : ctx.sessionId();
        const auto expectedAttempt = roleExecutionAttempt
          ? roleExecutionAttempt->attemptEpoch : std::uint64_t{1};
        const auto trainingStatusSequence =
          std::make_shared<std::atomic<std::uint64_t>>(0);
        const auto trainingStatusAttempt = expectedAttempt;
        // Every wait of the session is bounded by the earliest of the request
        // validity of the authenticated Selection, the execution lease and the
        // local fence. The lease deadline already carries the tighter local
        // execution fence, so it is also the local bound; a request deadline
        // beyond it cannot extend anything and is clamped to it.
        const auto trainingLeaseDeadline = ctx.assignment().workDeadline;
        std::optional<std::chrono::steady_clock::time_point> trainingRequestDeadline;
        if (selectionProjection && selectionProjection->deadlineMs != 0) {
          const auto trainingSteadyNow = std::chrono::steady_clock::now();
          const auto trainingNowEpoch =
            static_cast<std::uint64_t>(std::max<long long>(0, epochMs()));
          const auto trainingLeaseRemainingMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(
              trainingLeaseDeadline - trainingSteadyNow).count();
          const auto trainingRemainingMs = selectionProjection->deadlineMs > trainingNowEpoch
            ? std::min<std::int64_t>(
                static_cast<std::int64_t>(std::min<std::uint64_t>(
                  selectionProjection->deadlineMs - trainingNowEpoch,
                  static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))),
                std::max<std::int64_t>(0, trainingLeaseRemainingMs))
            : std::int64_t{0};
          trainingRequestDeadline =
            trainingSteadyNow + std::chrono::milliseconds(trainingRemainingMs);
        }
        if (roleSpec.training && !roleSpec.training->spec.restoreReference.empty()) {
          const auto& restore = roleSpec.training->spec.restore;
          if (!restore || (role == roleSpec.training->coordinatorRole() &&
                           restore->saverIdentity != ctx.localProvider().toUri()))
            throw std::runtime_error("DI_TRAINING_RESTORE_SAVER_MISMATCH");
        }
        const auto trainingStatus = [this, role, executionOperationId, trainingStatusSequence,
                                     trainingStatusAttempt, trainingPlanDigest]
          (const NativeTrainingProgressReport& entry) {
          auto& ctx = this->ctx;
          ndn_service_framework::ServiceProvider::ServiceOperationStatus status;
          // A member status is keyed by (role, operation id), and the handler
          // already published its own execution status under this operation id
          // at epoch 1 / sequence 1. Training progress therefore carries its
          // own operation id so the two can never collide; the requester
          // selects training progress by its details schema, not by this id.
          status.operationId = executionOperationId + "/training";
          status.operation = "training";
          status.role = role;
          status.attempt = trainingStatusAttempt;
          status.epoch = 1;
          status.sequence = trainingStatusSequence->fetch_add(1, std::memory_order_relaxed) + 1;
          status.state = entry.phase == "complete" ? "DONE"
            : (entry.phase == "failed" ? "FAILED" : "RUNNING");
          status.progressKnown = entry.total != 0;
          status.progress = entry.total == 0 ? 0.0
            : static_cast<double>(entry.completed) / static_cast<double>(entry.total);
          status.createdAtMs = static_cast<std::uint64_t>(
            std::max<long long>(0, epochMs()));
          status.updatedAtMs = status.createdAtMs;
          status.expiresAtMs = status.createdAtMs + 120000;
          status.detailsSchema = NATIVE_TRAINING_PROGRESS_SCHEMA_V1;
          status.detailsPayload = ndn::Buffer(
            reinterpret_cast<const std::uint8_t*>(entry.details.data()),
            entry.details.size());
          logRuntimeEvidence(
            std::string("NDNSF_DI_TRAINING_PROGRESS_REPORT provider=") +
            ctx.localProvider().toUri() + " requestId=" + stageRequestId +
            " role=" + role + " operationId=" + status.operationId +
            " phase=" + entry.phase + " completed=" + std::to_string(entry.completed) +
            " total=" + std::to_string(entry.total) +
            " sequence=" + std::to_string(status.sequence) +
            " planDigest=" + trainingPlanDigest);
          ctx.reportOperationStatus(std::move(status));
        };
        prepareRunner = [trainingPreparation, trainingStatus, role, trainingPlanDigest,
                         expectedAdapter, expectedRequestId, expectedAttempt,
                         trainingSessionFactory = config.trainingSessionPreparationFactory,
                         trainingPlan = roleSpec.training, trainingBinding,
                         trainingProgramMaterial, trainingRoleAnswers, executionGuard,
                         trainingRequestDeadline, trainingLeaseDeadline,
                         trainingRequester = ctx.requesterName().toUri(),
                         trainingDeadlineMs = selectionProjection->deadlineMs]
          () -> NativePreparedRunner {
          auto prepared = trainingPreparation();
          if (!trainingPlan || !trainingBinding) {
            throw std::runtime_error("DI_TRAINING_FOREIGN_PLAN");
          }
          // The bound session runner comes from the configured Provider-local
          // owner; the prepared runner is the training-graph runner it wraps.
          NativeTrainingRoleAdmission admission;
          admission.plan = trainingPlan;
          admission.binding = *trainingBinding;
          admission.role = role;
          admission.requestId = expectedRequestId;
          admission.attemptEpoch = expectedAttempt;
          admission.adapterId = expectedAdapter;
          admission.programMaterial = trainingProgramMaterial;
          admission.trainingRunner = prepared.runner;
          admission.executionGuard = executionGuard;
          admission.answers = trainingRoleAnswers;
          admission.deadlines.request = trainingRequestDeadline;
          admission.deadlines.lease = trainingLeaseDeadline;
          admission.requesterIdentity = trainingRequester;
          admission.requestDeadlineMs = trainingDeadlineMs;
          auto sessionRunner = trainingSessionFactory(std::move(admission));
          if (!sessionRunner) {
            throw std::runtime_error("DI_TRAINING_ADAPTER_MISMATCH");
          }
          prepared.runner = std::move(sessionRunner);
          const auto session = nativeTrainingSessionOf(prepared.runner);
          if (!session) {
            throw std::runtime_error("DI_TRAINING_ADAPTER_MISMATCH");
          }
          if (session->role() != role || session->planDigest() != trainingPlanDigest ||
              session->requestId() != expectedRequestId ||
              session->attemptEpoch() != expectedAttempt ||
              (!expectedAdapter.empty() && session->adapterId() != expectedAdapter)) {
            throw std::runtime_error("DI_TRAINING_SESSION_BINDING_MISMATCH");
          }
          session->setProgressSink(trainingStatus);
          return prepared;
        };
      }

      if (selectionProjection && selectionProjection->protectedKvRestore) {
        if (!config.handoff || config.conversationStateKeyScope.empty() ||
            !authenticatedGeneration.enabled)
          throw std::runtime_error("KV_RECOVERY_NOT_CONFIGURED");
        const auto trusted = trustedDecodeStateTemplateFor(*selectionProjection,
          readinessRunnerSpec, config.providerBootId);
        const auto cancelProjection = *selectionProjection;
        const auto cancelBootId = config.providerBootId;
        const auto cancelScope = config.conversationStateKeyScope;
        const ndn::Name cancelTopic("/ndnsf-di/conversation/recovery-cancel");
        ctx.allowData(cancelScope, cancelTopic);
        auto cancelPoll = std::make_shared<RecoveryCancelPollState>();
        const auto current = [&ctx, prior = executionGuard, cancelProjection, cancelBootId,
                              cancelScope, cancelTopic, cancelPoll] {
          if (!ctx.hasCurrentWorkAuthority() ||
              std::chrono::steady_clock::now() >= ctx.assignment().workDeadline)
            throw std::runtime_error("KV_RECOVERY_DISPATCH_EXPIRED");
          if (prior) prior();
          const auto now = static_cast<std::uint64_t>(std::max<long long>(0, epochMs()));
          std::lock_guard<std::mutex> lock(cancelPoll->mutex);
          if (cancelPoll->cancelled) throw std::runtime_error("KV_RECOVERY_CANCELLED");
          const auto controls = ctx.waitFor(cancelScope, cancelTopic, 1, 0);
          if (controls.size() < cancelPoll->inspected)
            throw std::runtime_error("KV_RECOVERY_CANCEL_CONTROL_QUEUE_CHANGED");
          if (controls.size() - cancelPoll->inspected > 64)
            throw std::runtime_error("KV_RECOVERY_CANCEL_CONTROL_BACKLOG");
          while (cancelPoll->inspected < controls.size()) {
            const auto& control = controls[cancelPoll->inspected++];
            if (control.producer != ctx.requesterName() || control.producerRole != "user-control-v1" ||
                control.sessionId != ctx.sessionId() || control.keyScope != cancelScope ||
                control.topic != cancelTopic || control.payload.empty() || control.payload.size() > 16 * 1024)
              continue;
            try {
              const auto cancel = nativeConversationRecoveryCancelV1FromJson(
                std::string(control.payload.begin(), control.payload.end()));
              nativeValidateConversationRecoveryCancelV1(cancel, cancelProjection, cancelBootId, now);
              cancelPoll->cancelled = true;
            }
            catch (const std::exception&) {
              // Unauthenticated or stale controls never cancel this invocation.
            }
          }
          if (cancelPoll->cancelled) throw std::runtime_error("KV_RECOVERY_CANCELLED");
        };
        const auto loadRunner = [state, prepareRunner, current, role] {
          current();
          return prepareRunner ? state->runtime.prepareRunnerAsync(prepareRunner, current).get().runner
                               : state->runtime.registeredRunnerForRole(role);
        };
        kvRestore = nativeRestoreKvForInvocation(state->runtime, ctx, *config.handoff,
          *selectionProjection, trusted.identity, loadRunner,
          conversationAdmission ? &*conversationAdmission : nullptr, current);
        roleSpec.conversationStateBinding = kvRestore->use->binding;
        roleSpec.conversationStateLookupNowMs = static_cast<std::uint64_t>(epochMs());
        prepareRunner = {};
        executionGuard = current;
        current();
        const auto restore = nativeReadKvRestore(*selectionProjection->protectedKvRestore,
          *selectionProjection, ctx.requesterName(), ctx.assignment().service,
          static_cast<std::uint64_t>(epochMs()));
        NativeConversationStateReadyV2 ready;
        ready.requestId = selectionProjection->requestId;
        ready.attemptEpoch = selectionProjection->attempt;
        ready.generationId = selectionProjection->generationContract.generationId;
        ready.planDigest = selectionProjection->planDigest;
        ready.parent = *selectionProjection->conversationStateReference;
        ready.parent.expiresAtMs = std::min({ready.parent.expiresAtMs, selectionProjection->deadlineMs,
          selectionProjection->conversationTurnBinding->retentionDeadlineMs,
          restore.recipient.expiresAtMs, restore.saved.receipt.expiresAtMs,
          kvRestore->use->binding.expiresAtMs});
        ready.providerIdentity = kvRestore->use->binding.identity.providerIdentity;
        ready.providerBootId = kvRestore->use->binding.identity.providerBootId;
        ready.cacheEpoch = kvRestore->use->binding.identity.cacheEpoch;
        ready.reason = kvRestore->ownership ? "repo-import" : "state-hit";
        ready.originProviderIdentity = restore.saved.receipt.providerIdentity;
        ready.protectedKvWireDigest = restore.saved.protection.wireDigest;
        const auto readyWire = nativeConversationCanonicalJson(nativeConversationStateReadyV2ToJson(ready));
        ready = nativeConversationStateReadyV2FromJson(readyWire);
        const ndn::Name activationTopic("/ndnsf-di/conversation/recovery-activate");
        ctx.allowData(config.conversationStateKeyScope, activationTopic);
        const auto now = [] { return static_cast<std::uint64_t>(std::max<long long>(0, epochMs())); };
        current();
        if (ready.parent.expiresAtMs <= now()) throw std::runtime_error("KV_RECOVERY_READY_EXPIRED");
        ctx.publish(config.conversationStateKeyScope, ndn::Name("/ndnsf-di/conversation/ready"),
          ndn::Buffer(readyWire.begin(), readyWire.end()));
        bool activated = false;
        std::string activationWire;
        std::size_t nextCount = 1;
        detail::waitForRecoveryActivationUntil(ready.parent.expiresAtMs, now, current, [&] {
          const auto controls = ctx.waitFor(config.conversationStateKeyScope, activationTopic, nextCount, 20);
          nextCount = controls.size() + 1;
          for (const auto& control : controls) {
            if (control.producer != ctx.requesterName() || control.producerRole != "user-control-v1" ||
                control.sessionId != ctx.sessionId() || control.keyScope != config.conversationStateKeyScope ||
                control.topic != activationTopic) continue;
            const auto activation = nativeConversationRecoveryActivationV1FromJson(
              std::string(control.payload.begin(), control.payload.end()));
            if (activation.roleName != role) continue;
            nativeValidateConversationRecoveryActivationV1(activation, ready, now());
            const auto canonical = nativeConversationCanonicalJson(
              nativeConversationRecoveryActivationV1ToJson(activation));
            if (activated && canonical != activationWire)
              throw std::runtime_error("KV_RECOVERY_ACTIVATION_CONFLICT");
            current();
            activationWire = canonical;
            recoveryActivationExpiresAtMs = activation.expiresAtMs;
            activated = true;
          }
          return activated;
        });
      }

      // Readiness status is observational.  Before entering any runner, every
      // selected role rendezvous over one request-scoped encrypted
      // Collaboration channel and validates exact selection/revision/plan
      // membership.  This is a DI payload above NDNSF Core, not a new base
      // protocol message.
      logProviderBoundaryStdout("READINESS_BARRIER_CHECK", stageRequestId,
                                ctx.localProvider().toUri(), role);
      if (config.allowLegacyPeerReadinessBarrier) {
        logProviderBoundaryStdout("READINESS_BARRIER_BEGIN", stageRequestId,
                                  ctx.localProvider().toUri(), role);
        constexpr const char* readinessScope = "ndnsf-di-readiness-v1";
        const ndn::Name readinessTopic("/ndnsf-di/readiness");
        auto expected = ctx.assignment().roleProviders;
        expected[role] = ctx.localProvider();
        const auto activationDigest = nativeProviderFieldValue(
          assignmentFields, {"executionActivationDigest"});
        const auto activationMembersText = nativeProviderFieldValue(
          assignmentFields, {"executionActivationMembers"});
        const auto localMember = nativeProviderFieldValue(
          assignmentFields, {"executionActivationLocalMember"});
        const auto declaredBindingDigest = nativeProviderFieldValue(
          assignmentFields, {"readinessBindingDigest"});
        const auto declaredRolesText = nativeProviderFieldValue(
          assignmentFields, {"readinessRoles"});
        const auto declaredRoleCountText = nativeProviderFieldValue(
          assignmentFields, {"readinessRoleCount"});
        std::set<std::string> activationMembers;
        std::size_t memberStart = 0;
        while (memberStart <= activationMembersText.size()) {
          const auto comma = activationMembersText.find(',', memberStart);
          const auto member = activationMembersText.substr(
            memberStart,
            comma == std::string::npos ? std::string::npos : comma - memberStart);
          if (!member.empty()) {
            activationMembers.insert(member);
          }
          if (comma == std::string::npos) {
            break;
          }
          memberStart = comma + 1;
        }
        const bool activationBound = !activationDigest.empty() &&
          !localMember.empty() && !activationMembers.empty();
        if (activationBound && activationMembers.count(localMember) == 0) {
          completeExecutionLease();
          failInvocation("DI_READINESS_ACTIVATION_MEMBER_MISMATCH");
          return;
        }
        std::set<std::string> declaredRoles;
        memberStart = 0;
        while (memberStart <= declaredRolesText.size()) {
          const auto comma = declaredRolesText.find(',', memberStart);
          const auto declaredRole = declaredRolesText.substr(
            memberStart,
            comma == std::string::npos ? std::string::npos : comma - memberStart);
          if (!declaredRole.empty()) {
            declaredRoles.insert(declaredRole);
          }
          if (comma == std::string::npos) {
            break;
          }
          memberStart = comma + 1;
        }
        std::size_t declaredRoleCount = 0;
        try {
          declaredRoleCount = declaredRoleCountText.empty()
            ? 0 : static_cast<std::size_t>(std::stoull(declaredRoleCountText));
        }
        catch (const std::exception&) {
          declaredRoleCount = 0;
        }
        const bool declaredBound = !activationBound &&
          !declaredBindingDigest.empty() && !declaredRoles.empty() &&
          declaredRoleCount == declaredRoles.size() &&
          declaredRoles.count(role) != 0;
        const auto expectedReadinessCount = activationBound
          ? activationMembers.size()
          : (declaredBound ? declaredRoles.size() : expected.size());
        const auto readinessBindingDigest = activationBound
          ? activationDigest
          : (declaredBound ? declaredBindingDigest
                           : ctx.assignment().selectionDigest);
        const auto effectiveRevision = deploymentRevision.empty()
          ? requestPlanDigest : deploymentRevision;
        const auto effectivePlanDigest = requestPlanDigest.empty()
          ? effectiveRevision : requestPlanDigest;
        const auto attemptEpoch = executionAttempt
          ? executionAttempt->attemptEpoch : 1;
        const auto artifactDigest = readinessRunnerSpec == nullptr
          ? std::string("role:") + role
          : fragmentDigestFor(*readinessRunnerSpec);
        const auto localPayload = std::string("schema=ndnsf-di-readiness-v1;") +
          "revision=" + effectiveRevision + ";" +
          "planDigest=" + effectivePlanDigest + ";" +
          "bindingDigest=" + readinessBindingDigest + ";" +
          "memberId=" + (activationBound ? localMember : role) + ";" +
          "role=" + role + ";" +
          "provider=" + ctx.localProvider().toUri() + ";" +
          "attempt=" + std::to_string(attemptEpoch) + ";" +
          "adapter=" + adapterIdentity + ";" +
          "artifactDigest=" + artifactDigest + ";";
        const auto publishReadiness = [&] {
          NativeWorkScope publishSubmit(workStatistics,
            "conversation-control-publish-submit", NativeWorkKind::UNCLASSIFIED);
          ctx.publish(
            readinessScope,
            readinessTopic,
            ndn::Buffer(reinterpret_cast<const std::uint8_t*>(localPayload.data()),
                        localPayload.size()),
            detail::makeCollaborationWorkObserver(workStatistics));
          publishSubmit.finish();
        };
        publishReadiness();

        std::map<std::string, std::string> observed;
        observed.emplace(activationBound ? localMember : role, localPayload);
        std::map<std::string, std::string> observedRoleProviders;
        observedRoleProviders.emplace(role, ctx.localProvider().toUri());
        const auto barrierDeadline = std::chrono::steady_clock::now() +
          std::chrono::milliseconds(timeoutBudget.readinessMs);
        auto nextReadinessPublish = std::chrono::steady_clock::now() +
          std::chrono::milliseconds(250);
        while (observed.size() < expectedReadinessCount &&
               std::chrono::steady_clock::now() < barrierDeadline) {
          if (std::chrono::steady_clock::now() >= nextReadinessPublish) {
            // Collaboration notifications may race assignment/scope-key
            // installation.  Re-publish the same idempotent snapshot at a
            // bounded rate so late peers recover without an event log.
            publishReadiness();
            nextReadinessPublish = std::chrono::steady_clock::now() +
              std::chrono::milliseconds(250);
          }
          const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            barrierDeadline - std::chrono::steady_clock::now()).count();
          NativeWorkScope readinessWait(workStatistics, "provider-readiness-wait",
                                         NativeWorkKind::WAIT);
          const auto items = ctx.waitFor(
            readinessScope, readinessTopic, 1,
            static_cast<int>(std::max<long long>(1, std::min<long long>(100, remaining))));
          readinessWait.finish();
          for (const auto& item : items) {
            const std::string payload(item.payload.begin(), item.payload.end());
            const auto fields = parseNativeProviderAssignmentFields(item.payload);
            const auto itemRole = nativeProviderFieldValue(fields, {"role"});
            const auto providerText = nativeProviderFieldValue(fields, {"provider"});
            const auto memberId = nativeProviderFieldValue(fields, {"memberId"});
            const auto expectedProvider = expected.find(itemRole);
            const bool exactMember = activationBound
              ? activationMembers.count(memberId) != 0
              : (declaredBound ? declaredRoles.count(itemRole) != 0
                               : expectedProvider != expected.end());
            const bool exactProvider = activationBound
              ? !providerText.empty() && item.producer.toUri() == providerText
              : (expectedProvider != expected.end()
                   ? item.producer.equals(expectedProvider->second) &&
                     providerText == expectedProvider->second.toUri()
                   : declaredBound && !providerText.empty() &&
                     item.producer.toUri() == providerText);
            if (nativeProviderFieldValue(fields, {"schema"}) !=
                  "ndnsf-di-readiness-v1" ||
                !exactMember || !exactProvider || itemRole.empty() ||
                item.producerRole != itemRole ||
                nativeProviderFieldValue(fields, {"revision"}) != effectiveRevision ||
                nativeProviderFieldValue(fields, {"planDigest"}) != effectivePlanDigest ||
                nativeProviderFieldValue(fields, {"bindingDigest"}) !=
                  readinessBindingDigest ||
                nativeProviderFieldValue(fields, {"attempt"}) !=
                  std::to_string(attemptEpoch) ||
                nativeProviderFieldValue(fields, {"adapter"}).empty() ||
                nativeProviderFieldValue(fields, {"artifactDigest"}).empty()) {
              completeExecutionLease();
              failInvocation("DI_READINESS_BINDING_MISMATCH");
              return;
            }
            const auto roleOwner = observedRoleProviders.find(itemRole);
            if (roleOwner != observedRoleProviders.end() &&
                roleOwner->second != providerText) {
              completeExecutionLease();
              failInvocation("DI_READINESS_ROLE_CONFLICT");
              return;
            }
            const auto previous = observed.find(memberId);
            if (previous != observed.end() && previous->second != payload) {
              completeExecutionLease();
              failInvocation("DI_READINESS_REPLAY_CONFLICT");
              return;
            }
            observedRoleProviders[itemRole] = providerText;
            observed[memberId] = payload;
          }
          if (observed.size() < expectedReadinessCount) {
            NativeWorkScope readinessBackoff(workStatistics,
              "provider-readiness-backoff", NativeWorkKind::WAIT);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            readinessBackoff.finish();
          }
        }
        if (observed.size() != expectedReadinessCount) {
          completeExecutionLease();
          failInvocation("DI_READINESS_BARRIER_TIMEOUT");
          return;
        }
        std::ostringstream record;
        record << "NDNSF_DI_READINESS_BARRIER"
               << " status=ready"
               << " session=" << ctx.sessionId()
               << " role=" << ctx.role()
               << " observed_roles=" << observed.size()
               << " revision=" << effectiveRevision
               << " binding_digest=" << readinessBindingDigest;
        logRuntimeInfo(record.str());
        logProviderBoundaryStdout("READINESS_BARRIER_DONE", stageRequestId,
                                  ctx.localProvider().toUri(), role);
      }
      logProviderBoundaryStdout("EXECUTION_STATUS_BEGIN", stageRequestId,
                                ctx.localProvider().toUri(), role);
      reportStatus(executionOperationId, "distributed-inference", "RUNNING", 1,
                   0.0, "EXECUTING");
      logProviderBoundaryStdout("EXECUTION_STATUS_DONE", stageRequestId,
                                ctx.localProvider().toUri(), role);
      if (const auto* spec = runnerSpecForRole(state->runnerSpecs, role)) {
        logFragmentInventoryEvent("EXECUTION_OBSERVED",
                                  *spec,
                                  ctx.localProvider().toUri());
      }
      std::optional<KvStateBinding> kvBinding;
      std::optional<TensorBundle> cachedKvState;
      const auto kvMode = nativeProviderFieldValue(assignmentFields, {"kvMode"});
      if (!kvMode.empty()) {
        if (prepareRunner) {
          completeExecutionLease();
          failInvocation("KV_STATE_POST_SELECTION_PREPARATION_UNSUPPORTED");
          return;
        }
        const auto* runnerSpec = runnerSpecForRole(state->runnerSpecs, role);
        if (runnerSpec == nullptr || !config.kvStateStore) {
          completeExecutionLease();
          failInvocation("KV_STATE_UNAVAILABLE");
          return;
        }
        try {
          kvBinding = kvBindingFromAssignment(
            *runnerSpec,
            assignmentFields,
            ctx.sessionId(),
            role,
            ctx.localProvider().toUri(),
            config.kvSecurityEpoch);
        }
        catch (const std::exception&) {
          completeExecutionLease();
          failInvocation("KV_BINDING_MISMATCH");
          return;
        }
        if (kvMode == "cache-hit" || kvMode == "delta-only") {
          cachedKvState = config.kvStateStore->lookup(*kvBinding);
          std::ostringstream record;
          record << "NDNSF_DI_KV_STATE event=lookup"
                 << " session=" << kvBinding->sessionId
                 << " role=" << role
                 << " context_epoch=" << kvBinding->contextEpoch
                 << " mode=" << kvMode
                 << " status=" << (cachedKvState ? "hit" : "miss");
          logRuntimeInfo(record.str());
          if (!cachedKvState) {
            completeExecutionLease();
            failInvocation(kvMode == "delta-only" ?
                       "CACHE_MISS_FULL_CONTEXT_REQUIRED" : "KV_STATE_UNAVAILABLE");
            return;
          }
        }
        else if (kvMode != "full-context") {
          completeExecutionLease();
          failInvocation("KV_BINDING_MISMATCH");
          return;
        }
      }
      if (requestStatistics && selectionProjection) {
        try {
          const auto& admitted = selectionProjection->assemblyContract();
          requestStatistics->admittedModelDigest = admitted.modelManifestDigest.empty()
            ? selectionProjection->planDigest : admitted.modelManifestDigest;
          requestStatistics->admittedArtifactDigest = admitted.artifactDigest;
          if (roleSpec.steps) {
            std::set<std::string> entries;
            for (const auto& step : *roleSpec.steps) {
              if (step.unitId == roleSpec.role && step.operation == "CALL_SUBGRAPH")
                entries.insert(step.artifactEntry);
            }
            requestStatistics->sealedComputeEntries.assign(entries.begin(), entries.end());
          }
        }
        catch (...) {
          // Missing measurements must not replace native execution/admission.
          requestStatistics->admittedModelDigest.clear();
          requestStatistics->admittedArtifactDigest.clear();
          requestStatistics->sealedComputeEntries.clear();
        }
      }
      std::optional<bool> sealedTerminalOwner;
      if (selectionProjection) {
        if (selectionProjection->executionRole.roleId != roleSpec.role ||
            selectionProjection->dataflow.role != roleSpec.role)
          throw std::invalid_argument("V3 Selection role differs from the admitted execution role");
        sealedTerminalOwner = selectionProjection->dataflow.terminalResponseOwner;
      }
      const bool localFullPlan = (!sealedTerminalOwner || authenticatedGeneration.enabled) &&
        nativeProviderShouldExecuteLocalPlan(
          executionPlan,
          assignment,
          roleSpec,
          ctx.localProvider().toUri());
      if (authenticatedGeneration.enabled && localFullPlan &&
          executionPlan.roles.size() == 1) {
        // A one-role generation has a self TOKEN_FEEDBACK edge. Keep that
        // exact dependency inside the selected Provider process; an external
        // SVS publication is not a reliable loopback fetch source and is not
        // needed to cross a trust boundary.
        io = std::make_shared<LocalDependencyIo>();
      }
      completedLocalPlan = localFullPlan && !localAttempt;
      std::map<std::string, TensorBundle> initialInputs;
      const bool hasApplicationInput = selectionProjection &&
        std::any_of(roleSpec.inputs.begin(), roleSpec.inputs.end(),
                    [] (const auto& edge) {
                      return edge.operationKind == "APPLICATION_INPUT";
                    });
      if (nativeTraceEnabled() && selectionProjection) {
        std::ostringstream record;
        record << "NDNSF_DI_INPUT_CONTRACT"
               << " role=" << role
               << " input_count=" << roleSpec.inputs.size()
               << " application_input=" << (hasApplicationInput ? "true" : "false");
        for (const auto& edge : roleSpec.inputs) {
          record << " edge=" << edge.operationKind << "@" << edge.scope;
        }
        logRuntimeInfo(record.str());
      }
      if (selectionProjection && !hasApplicationInput) {
        if (config.spec180YnMutation == "Y-N-I") {
          try {
            initialInputsFromRequest(ctx, request, false);
          }
          catch (const std::invalid_argument& error) {
            if (std::string(error.what()) != "DI_INPUT_FETCH_ROLE_MISMATCH") {
              throw;
            }
            completeExecutionLease();
            failInvocation("DI_INPUT_FETCH_ROLE_MISMATCH");
            std::ostringstream record;
            record << "SPEC180_YN_NEGATIVE_RESULT status=PASS"
                    << " subcase=Y-N-I"
                    << " boundary=PROVIDER_EXECUTION_STARTED"
                    << " reason=NON_INGRESS_INPUT_REJECTED"
                    << " requestId=" << selectionProjection->requestId
                    << " attemptId=attempt-" << selectionProjection->attempt
                    << " observedPhase=PROVIDER_EXECUTION_STARTED"
                    << " provider=" << ctx.localProvider().toUri()
                    << " planDigest=" << selectionProjection->planDigest
                    << " errorCode=DI_INPUT_FETCH_ROLE_MISMATCH";
            logRuntimeEvidence(record.str());
            return;
          }
          completeExecutionLease();
          failInvocation("DI_INPUT_FETCH_ROLE_MISMATCH_ACCEPTED");
          return;
        }
      }
      else {
        if (selectionProjection && hasApplicationInput) {
          for (const auto& endpoint : selectionProjection->dataflow.mustFetch) {
            if (endpoint.sourceKind == "APPLICATION_INPUT" &&
                (ndn::Name(endpoint.requester) != ctx.requesterName() ||
                 ndn::Name(endpoint.producerNamespace) != ctx.requesterName())) {
              throw std::invalid_argument("DI_INPUT_AUTHENTICATED_OWNER_MISMATCH");
            }
          }
        }
        initialInputs = initialInputsFromRequest(
          ctx, request, !selectionProjection || hasApplicationInput, workStatistics);
        if (selectionProjection && hasApplicationInput) {
          const auto requestInput = initialInputs.find("request-input");
          if (requestInput == initialInputs.end()) {
            completeExecutionLease();
            failInvocation("DI_INPUT_FETCH_ROLE_MISMATCH");
            return;
          }
          // Remove the authenticated source alias before installing the
          // certified edge scopes.  An APPLICATION_INPUT endpoint is allowed
          // to use group_id=request-input, so erasing the alias after mapping
          // would also erase the real execution input.
          const auto requestInputBundle = requestInput->second;
          initialInputs.erase(requestInput);
          for (const auto& edge : roleSpec.inputs) {
            if (edge.operationKind != "APPLICATION_INPUT") {
              continue;
            }
            auto applicationInput = requestInputBundle;
            applicationInput.name = edge.tensors.size() == 1
              ? edge.tensors.front() : edge.scope;
            applicationInput.expectedSegments = 1;
            applicationInput.expectedBytes = applicationInput.payload.size();
            initialInputs[edge.scope] = std::move(applicationInput);
          }
        }
      }
      if (nativeTraceEnabled() && selectionProjection) {
        for (const auto& item : initialInputs) {
          std::ostringstream record;
          record << "NDNSF_DI_INPUT_BUNDLE"
                 << " scope=" << item.first
                 << " name=" << item.second.name
                 << " bytes=" << item.second.payload.size()
                 << " encoded="
                 << (isEncodedTensorBundle(item.second.payload) ? "true" : "false");
          if (isEncodedTensorBundle(item.second.payload)) {
            try {
              record << " tensors=";
              const auto tensors = decodeTensorBundle(item.second.payload);
              for (std::size_t index = 0; index < tensors.size(); ++index) {
                if (index != 0) record << ',';
                record << tensors[index].name;
              }
            }
            catch (const std::exception&) {
              record << " tensors=<decode-error>";
            }
          }
          logRuntimeInfo(record.str());
        }
      }
      if (cachedKvState) {
        const auto* runnerSpec = runnerSpecForRole(state->runnerSpecs, role);
        try {
          injectCachedKvInputs(initialInputs, *runnerSpec, *cachedKvState, workStatistics);
        }
        catch (const std::exception&) {
          completeExecutionLease();
          failInvocation("KV_STATE_UNAVAILABLE");
          return;
        }
      }
      if (selectionProjection) {
        logProviderStageMarker("EXECUTION_ENTERED", stageRequestId,
                               ctx.localProvider().toUri(), role,
                               requestPlanDigest, "observed", {},
                               stageAttemptEpoch);
      }
      const auto submittedSteady = std::chrono::steady_clock::now();
      const auto submittedEpoch = epochMs();
      logProviderCapacity(ctx.sessionId(),
                          role,
                          "before_submit",
                          state->runtime.snapshot());
      std::optional<std::vector<uint8_t>> finalPayload;
      RoleExecutionContext::StreamEventSink eventSink;
      // The sealed terminal response owner is the authority both here and in the
      // coordinator. Inferring it from the shape of this role's outputs excluded a sharded
      // sampler, whose HEAD publishes partials as well as the token: it then sampled and
      // published feedback internally while never installing a sink, so no token reached
      // the Requester. A projection carries the owner explicitly; the older inference stays
      // for a plan that has none.
      const bool terminalRole = sealedTerminalOwner
        ? roleMayAnswerRequester(roleSpec, sealedTerminalOwner)
        : roleSpec.outputs.empty() ||
          nativeRoleHasOnlyInternalFeedbackOutputs(roleSpec);
      if (ctx.isStreamed() && terminalRole) {
        eventSink = [this, executionCommitMutex = executionCommitMutex, executionGuard] (
                      const std::vector<std::uint8_t>& payload) {
          std::unique_lock<std::mutex> commitLock;
          if (executionCommitMutex) commitLock = std::unique_lock<std::mutex>(*executionCommitMutex);
          if (executionGuard) executionGuard();
          const auto cursor = this->ctx.publishStreamEvent(
            ndn::Buffer(payload.data(), payload.size()));
          if (cursor != 0) {
            streamedEventsPublished.fetch_add(1, std::memory_order_relaxed);
            return true;
          }
          return false;
        };
      }
      const auto makeCompletion = [&] {
        return RoleCompletion{role, requestPlanDigest,
                              selectionProjection
                                ? std::optional<std::uint64_t>{selectionProjection->attempt}
                                : std::nullopt,
                              executionAttempt, io, localWorkCurrent, executionGuard,
                              [reportStatus, executionOperationId] {
                                reportStatus(executionOperationId, "distributed-inference",
                                             "DONE", 2, 1.0, "EXECUTED");
                              },
                              sealedTerminalOwner, roleSpec.outputs.size(),
                              localFullPlan, terminalRole};
      };
      // Stateful streamed generation must use the same request-scoped epoch
      // coordinator even when the whole selected plan is local.  The ordinary
      // one-shot local-plan executor waits for every declared input before its
      // first run; a self TOKEN_FEEDBACK edge therefore deadlocks at epoch 0
      // and bypasses Provider-owned state transactions.
      if (localFullPlan && !authenticatedGeneration.enabled) {
        finalPayload = executeLocalPlanAndFinalPayload(*state,
                                                       config,
                                                       executionPlan,
                                                       executionSessionId,
                                                       roleExecutionAttempt,
                                                       assignment,
                                                       ctx.localProvider().toUri(),
                                                       initialInputs,
                                                       submittedSteady,
                                                       submittedEpoch,
                                                       prepareRunner,
                                                       std::move(eventSink),
                                                       executionGuard,
                                                       selectionProjection,
                                                       protectedRuntime,
                                                       config.runnerReusePublisher);
        if (config.stageServiceTimeObserver && *config.stageServiceTimeObserver) {
          const auto elapsed = std::max(
            std::chrono::milliseconds(1),
            std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - submittedSteady));
          (*config.stageServiceTimeObserver)(elapsed);
        }
      }
      else if (authenticatedGeneration.enabled) {
        if (authenticatedGeneration.maxEpochs == 0 ||
            authenticatedGeneration.samplingDigest.empty() ||
            !selectionProjection) {
          throw std::runtime_error(
            "native epoch coordinator authenticated authority is incomplete");
        }
        const auto trustedState = trustedDecodeStateTemplateFor(
          *selectionProjection, readinessRunnerSpec, config.providerBootId);
        const auto streamAttemptEpoch =
          request.hasStreamRequestOptions()
            ? request.getStreamRequestOptions().attemptEpoch
            : 1;
        if (!io) {
          // Use the admitted role before epoch-specific input pruning so the pool
          // covers both step prefetches and the coordinator's first-read barriers.
          applicationNetworkIo = makeNetworkIo(ProviderRoleWorker::generationReadWidth(roleSpec),
                                              true, compileTpOnnx && !shareReadyCompletions);
          io = applicationNetworkIo;
        }
        // The sampler's own next-epoch token is local control; this rank's peer partials are
        // not. Composing the two keeps both inside the coordinator's single IO, instead of
        // either publishing a loopback object or breaking the remote edges by taking the
        // whole role local.
        // Read the sealed plan, not this epoch's projected role: epoch zero deliberately
        // drops the feedback edge from the executable inputs, so asking the role would answer
        // "no local loop" exactly when the loop about to run is the local one.
        const auto selfFeedbackInput = std::any_of(
          executionPlan.dependencies.begin(), executionPlan.dependencies.end(),
          [] (const NativeDependencySpec& dependency) {
            return dependency.operationKind == "TOKEN_FEEDBACK" &&
                   dependency.producers.size() == 1 &&
                   dependency.producers == dependency.consumers;
          });
        if (authenticatedGeneration.enabled && selfFeedbackInput) {
          io = std::make_shared<SelfFeedbackDependencyIo>(
            io, std::make_shared<LocalDependencyIo>());
        }
        if (localDependencyRoute) {
          io = std::make_shared<LocalPipelineDependencyIo>(localAttempt, io, protectedRuntime,
            groupCoordinator, executionSessionId, role, ctx.localProvider().toUri(),
            localWorkCurrent, workStatistics);
        }
        NativeEpochCoordinatorConfig coordinatorConfig{
          state->runtime, executionPlan, assignment, io};
        coordinatorConfig.sessionId = executionSessionId;
        coordinatorConfig.workStatistics = workStatistics;
        coordinatorConfig.collectWorkerDiagnostics = collectWorkerDiagnostics;
        coordinatorConfig.requestId = executionAttempt
          ? executionAttempt->requestId : ctx.sessionId();
        coordinatorConfig.attemptEpoch = executionAttempt
          ? executionAttempt->attemptEpoch : streamAttemptEpoch;
        coordinatorConfig.streamEpoch = 1;
        coordinatorConfig.executionDeadline = ctx.assignment().workDeadline;
        coordinatorConfig.lineagePlanDigest = selectionProjection->planDigest;
        coordinatorConfig.localProvider = ctx.localProvider().toUri();
        coordinatorConfig.role = role;
        coordinatorConfig.initialInputs = std::move(initialInputs);
        coordinatorConfig.prepareRunner = prepareRunner;
        coordinatorConfig.terminalRole = sealedTerminalOwner
          ? sealedTerminalOwner
          : std::optional<bool>{std::any_of(
              roleSpec.outputs.begin(), roleSpec.outputs.end(),
              [] (const auto& edge) {
                return edge.operationKind == "TOKEN_FEEDBACK";
              })};
        if (selectionProjection) {
          NativeWorkScope factoryBuild(workStatistics, "epoch-role-factory-build",
                                       NativeWorkKind::LOCAL);
          const auto projection = *selectionProjection;
          const auto assignmentForCoordinator = assignment;
          const auto providerName = ctx.localProvider().toUri();
          std::function<void(const RoleSpec&)> preparePrefetchedRole;
          if (protectedRuntime && compileTpOnnx) {
            preparePrefetchedRole = [runtime = std::weak_ptr<ProtectedRuntime>(protectedRuntime)]
              (const RoleSpec& spec) {
                if (const auto active = runtime.lock())
                  active->prepareCompactDataflow(spec);
              };
          }
          const auto roleFactory = std::make_shared<
            NativeSelectionProjectionRoleFactory>(projection, providerName,
                                                 std::move(preparePrefetchedRole));
          const bool sharedPartials = std::any_of(projection.plan.dependencies.begin(),
            projection.plan.dependencies.end(), isSharedTensorPartial);
          NativeExecutionPlan controlPlan;
          if (sharedPartials) {
            controlPlan.streamingOperationStride = projection.plan.streamingOperationStride;
            controlPlan.roles = {projection.executionRole.roleId};
            for (const auto& dependency : projection.plan.dependencies) {
              if (dependency.operationKind == "TOKEN_FEEDBACK" &&
                  dependency.producers == controlPlan.roles &&
                  dependency.consumers == controlPlan.roles) {
                controlPlan.dependencies.push_back(dependency);
              }
            }
            const auto expected = projection.dataflow.terminalResponseOwner ? 1U : 0U;
            if (controlPlan.dependencies.size() != expected)
              throw std::invalid_argument("shared TP partial plan has invalid local token feedback");
          }
          else {
            controlPlan = projection.plan;
          }
          coordinatorConfig.roleSpecFactory =
            [controlPlan = std::move(controlPlan), assignmentForCoordinator, roleFactory,
             workStatistics, observeReduction = config.observeReduction, compileTpOnnx,
             onDemand = config.tensorOnDemand,
             roleId = projection.executionRole.roleId,
             request = projection.requestId, generation = projection.generationContract.enabled]
            (std::size_t sequence) {
              auto projected = (*roleFactory)(sequence, workStatistics);
              projected.observeReduction = observeReduction;
              if (onDemand) projected.stepScopedDependencyReads = true;
              projected.independentStepCompletions = compileTpOnnx;
              // Cross-role feedback is a signed C04 endpoint in the role factory; only an
              // exact same-role loop remains local control served by LocalDependencyIo. The
              // loop belongs to the sampler, so it is restored exactly when this role is the
              // terminal response owner -- not when the whole plan happens to have one role.
              // Requiring one role dropped the sampler's own loop in a sharded plan, and the
              // next epoch then had no lineage because nothing could carry the token back.
              if (!generation || controlPlan.dependencies.empty()) {
                return projected;
              }
              const auto control = roleSpecFor(controlPlan, roleId, request,
                                              assignmentForCoordinator, "", sequence);
              const bool isSampler = std::any_of(
                control.outputs.begin(), control.outputs.end(),
                [&projected] (const DependencyEdge& edge) {
                  return edge.operationKind == "TOKEN_FEEDBACK" &&
                         edge.producerRole == edge.consumerRole &&
                         edge.producerRole == projected.role;
                });
              if (!isSampler) return projected;
              for (const auto& edge : control.inputs) {
                if (edge.operationKind == "TOKEN_FEEDBACK" &&
                    edge.producerRole == edge.consumerRole)
                  projected.inputs.push_back(edge);
              }
              for (const auto& edge : control.outputs) {
                if (edge.operationKind == "TOKEN_FEEDBACK" &&
                    edge.producerRole == edge.consumerRole)
                  projected.outputs.push_back(edge);
              }
              return projected;
            };
        }
        coordinatorConfig.executionGuard = localDependencyRoute
          ? std::function<void()>{[localWorkCurrent, executionGuard] {
              if (!localWorkCurrent()) throw std::runtime_error("DI_LOCAL_DEPENDENCY_WORK_EXPIRED");
              if (executionGuard) executionGuard();
            }}
          : executionGuard;
        coordinatorConfig.executionCommitMutex = executionCommitMutex;
        coordinatorConfig.finalResponseScope = config.finalResponseScope;
        coordinatorConfig.maxEpochs = authenticatedGeneration.maxEpochs;
        coordinatorConfig.tokenInputName = authenticatedGeneration.tokenInputName;
        coordinatorConfig.stateInputNames = authenticatedGeneration.stateInputNames;
        coordinatorConfig.stateOutputNames = authenticatedGeneration.stateOutputNames;
        coordinatorConfig.stateIdentityTemplate = trustedState.identity;
        coordinatorConfig.positionPolicyDigest = trustedState.positionPolicyDigest;
        coordinatorConfig.eosTokenIds = authenticatedGeneration.eosTokenIds;
        coordinatorConfig.samplingDigest = authenticatedGeneration.samplingDigest;
        coordinatorConfig.samplingMode = authenticatedGeneration.samplingMode;
        coordinatorConfig.samplingTemperature =
          authenticatedGeneration.samplingTemperature;
        coordinatorConfig.samplingTopK = authenticatedGeneration.samplingTopK;
        coordinatorConfig.samplingTopP = authenticatedGeneration.samplingTopP;
        coordinatorConfig.samplingRepetitionPenalty =
          authenticatedGeneration.samplingRepetitionPenalty;
        coordinatorConfig.samplingSeed = authenticatedGeneration.samplingSeed;
        if (selectionProjection->assemblyContract().backendAbi == GGUF_STRATA_WHOLE_ABI) {
          const auto& ports = selectionProjection->assemblyContract().expectedOutputs;
          const auto logits = std::find_if(ports.begin(), ports.end(), [](const auto& port) {
            return port.name == "logits" && port.dtype == "float32" && port.shape.size() == 3;
          });
          if (logits == ports.end() || executionPlan.roles.size() != 1 ||
              selectionProjection->conversationTurnBinding)
            throw std::invalid_argument("DI_GGUF_STRATA_COORDINATOR");
          const auto* vocabulary = std::get_if<std::int64_t>(&logits->shape.back());
          if (!vocabulary || *vocabulary <= 0 || *vocabulary > UINT32_MAX)
            throw std::invalid_argument("DI_GGUF_STRATA_VOCABULARY");
          coordinatorConfig.localGreedyVocabulary = static_cast<std::size_t>(*vocabulary);
        }
        coordinatorConfig.stopStrings = authenticatedGeneration.stopStrings;
        coordinatorConfig.textDecoder = authenticatedGeneration.textDecoder;
        coordinatorConfig.stableTextDecoder = authenticatedGeneration.stableTextDecoder;
        coordinatorConfig.requireTextOutput =
          authenticatedGeneration.requireTextOutput;
        coordinatorConfig.checkpointFinalize =
          selectionProjection->conversationTurnBinding.has_value();
        coordinatorConfig.maxCheckpointFinalizeTokens = 32;
        coordinatorConfig.committedPrefixTokenIds =
          authenticatedGeneration.committedPrefixTokenIds;
        coordinatorConfig.conversationStateBinding =
          roleSpec.conversationStateBinding;
        coordinatorConfig.conversationStateLookupNowMs =
          roleSpec.conversationStateLookupNowMs;
        if (kvRestore) {
          executionGuard();
          const auto currentMs = static_cast<std::uint64_t>(std::max<long long>(0, epochMs()));
          if (!recoveryActivationExpiresAtMs || currentMs >= recoveryActivationExpiresAtMs)
            throw std::runtime_error("KV_RECOVERY_ACTIVATION_EXPIRED_BEFORE_DISPATCH");
          coordinatorConfig.conversationStateLookupNowMs = currentMs;
          coordinatorConfig.firstEpochConversationUse = std::move(kvRestore->use);
          kvRestore->use.reset();
          coordinatorConfig.prepareRunner = {};
        }
        if (request.hasStreamRequestOptions()) {
          // Every selected role receives the authenticated absolute stream
          // deadline, even though only the terminal role owns the external
          // StreamEventPublisher.  Gate deadline checks on the request
          // contract, not on publisher ownership.  Cancellation lifecycle is
          // currently local to the terminal publisher, so observe it only
          // when this context owned that publisher at coordinator creation.
          const bool observesStreamCancellation = ctx.isStreamed();
          coordinatorConfig.stopCheck = [this, observesStreamCancellation] ()
            -> std::optional<NativeEpochStopReason> {
            if (this->ctx.streamRemainingDeadline() <= std::chrono::milliseconds(0)) {
              return std::optional<NativeEpochStopReason>{
                NativeEpochStopReason::Deadline};
            }
            if (observesStreamCancellation && this->ctx.streamCancelled()) {
              return std::optional<NativeEpochStopReason>{
                NativeEpochStopReason::Cancelled};
            }
            return std::nullopt;
          };
        }
        else {
          coordinatorConfig.stopCheck = [localWorkCurrent, deadline = ctx.assignment().workDeadline] ()
            -> std::optional<NativeEpochStopReason> {
            if (std::chrono::steady_clock::now() >= deadline)
              return NativeEpochStopReason::Deadline;
            if (!localWorkCurrent()) return NativeEpochStopReason::Cancelled;
            return std::nullopt;
          };
        }
        coordinatorConfig.eventSink = std::move(eventSink);
        coordinatorConfig.finalOnly = selectionProjection->generationContract.mode == "TOKEN_FINAL";
        if (!selectionProjection->assemblyContract().ggufMaterialIndexDigest.empty()) {
          coordinatorConfig.committedEpochObserver = config.ggufCommittedEpochObserver;
          coordinatorConfig.ggufBlockCaptureBytes = config.ggufBlockCaptureBytes;
        }
        auto completion = makeCompletion();
        auto projection = std::make_shared<const NativeSelectionProjectionV3>(
          std::move(*selectionProjection));
        coordinatorConfig.resultObserver =
          [this, projection, role, submittedSteady, submittedEpoch,
           protectedRuntime = protectedRuntime, stageRequestId = stageRequestId,
           boundRunnerReusePublisher =
             std::optional<NativeProviderHandlerConfig::BoundRunnerReusePublisher>{}]
          (const RoleSpec& executedRole, const ProviderRoleResult& result) mutable {
            const auto& config = *this->config;
            if (result.executionEvidence && config.executionEvidenceObserver &&
                *config.executionEvidenceObserver) {
              (*config.executionEvidenceObserver)(*result.executionEvidence);
            }
            if (result.runner) {
              if (config.runnerReusePublisherFactory) {
                if (!boundRunnerReusePublisher) {
                  const auto bindingTiming = detail::nativePhaseStarted();
                  boundRunnerReusePublisher = config.runnerReusePublisherFactory(
                    *projection, protectedRuntime);
                  detail::logNativeWorkPhase(stageRequestId, "epoch_runner_reuse_bind",
                                            bindingTiming, role, executedRole.attemptEpoch);
                }
                if (*boundRunnerReusePublisher) {
                  const auto publicationTiming = detail::nativePhaseStarted();
                  (*boundRunnerReusePublisher)(result.runner);
                  detail::logNativeWorkPhase(stageRequestId, "epoch_runner_reuse_publish",
                                            publicationTiming, role, executedRole.attemptEpoch);
                }
              }
              else if (config.runnerReusePublisher) {
                config.runnerReusePublisher(
                  *projection, protectedRuntime, result.runner);
              }
            }
            logProviderTiming(this->ctx.sessionId(), executedRole.role, result,
                              submittedSteady, submittedEpoch);
            if (config.stageServiceTimeObserver && *config.stageServiceTimeObserver) {
              const auto elapsed = std::max(
                std::chrono::milliseconds(1),
                std::chrono::duration_cast<std::chrono::milliseconds>(
                  result.timing.finishedAt - result.timing.startedAt));
              (*config.stageServiceTimeObserver)(elapsed);
            }
          };
        logProviderBoundaryStdout("EPOCH_COORDINATOR_BEGIN", stageRequestId,
                                  ctx.localProvider().toUri(), role);
        if (config.deferGenerationOnHandlerWorker) {
          ownedWork = ctx.reserveOwnedWork();
          generationCompletion =
            [this, projection, executionSessionId, timeoutBudget,
             completion = std::move(completion)]
            (NativeEpochCoordinatorResult result) {
              completeGeneration(std::move(result), *projection, executionSessionId,
                                 timeoutBudget, completion);
            };
          epochCoordinator = std::make_unique<NativeEpochCoordinator>(std::move(coordinatorConfig));
          deferredAttempt = executionAttempt;
          handedOffGeneration = true;
          advanceGeneration();
          return;
        }
        auto coordinated = runNativeEpochCoordinator(
          std::move(coordinatorConfig));
        completeGeneration(std::move(coordinated), *projection, executionSessionId,
                           timeoutBudget, completion);
        return;
      }
      else {
        std::vector<RoleSpec> localRoleSpecs;
        bool selectionRoleMatched = false;
        for (const auto& plannedRole : executionPlan.roles) {
          const auto assigned = assignment.providerByRole.find(plannedRole);
          if (assigned == assignment.providerByRole.end() ||
              assigned->second != ctx.localProvider().toUri()) {
            continue;
          }
          if (selectionProjection) {
            if (plannedRole != selectionProjection->executionRole.roleId) {
              // A V3 assignment envelope authorizes exactly one local role.
              // Other roles owned by this Provider are launched by their own
              // envelope; they must not make this envelope fail closed.
              continue;
            }
            selectionRoleMatched = true;
            auto localSpec = roleSpecFromSelectionProjectionV3(
              *selectionProjection, ctx.localProvider().toUri());
            if (localSpec.role == roleSpec.role) {
              localSpec.conversationStateBinding =
                roleSpec.conversationStateBinding;
              localSpec.conversationStateLookupNowMs =
                roleSpec.conversationStateLookupNowMs;
            }
            localRoleSpecs.push_back(std::move(localSpec));
          }
          else {
            localRoleSpecs.push_back(
              executionAttempt
                ? roleSpecFor(executionPlan,
                              plannedRole,
                              *executionAttempt,
                              assignment,
                              ctx.localProvider().toUri())
                : roleSpecFor(executionPlan,
                              plannedRole,
                              executionSessionId,
                              assignment,
                              ctx.localProvider().toUri()));
          }
        }
        if (selectionProjection && !selectionRoleMatched) {
          throw std::invalid_argument(
            "V3 Selection cannot execute an undeclared local role");
        }
        // Register every local consumer's dependency wait before a colocated
        // source can publish.  SVSPubSub subscriptions are prospective; this
        // ordering removes a same-Provider source/consumer startup race while
        // preserving the plan's data dependencies and concurrent execution.
        std::stable_sort(
          localRoleSpecs.begin(), localRoleSpecs.end(),
          [] (const RoleSpec& lhs, const RoleSpec& rhs) {
            return !lhs.inputs.empty() && rhs.inputs.empty();
          });
        for (auto& spec : localRoleSpecs) {
          if (spec.training) {
            // A training role disables backend tensor capture and sample
            // dumping, keeps its counters and timings, and bounds its own wait
            // by the admitted work horizon.
            spec.captureBackendTensors = false;
            spec.workStatistics = workStatistics;
            spec.executionDeadline = ctx.assignment().workDeadline;
          }
          if (selectionProjection && !authenticatedGeneration.enabled && !kvBinding &&
              spec.steps && !spec.steps->empty() &&
              spec.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2) {
            // A cold runner can still be preparing when the worker's fallback wait expires.
            // Use the admitted work horizon, as for streamed epochs, with each read bounded
            // by its own transport deadline.
            spec.executionDeadline = ctx.assignment().workDeadline;
            spec.stepScopedDependencyReads = true;
            spec.publishedStepResponseScope = config.finalResponseScope;
          }
        }
        if (!io) {
          std::size_t readWidth = 0;
          bool hasExactPartial = false;
          bool hasStepScopedReads = false;
          for (const auto& spec : localRoleSpecs) {
            readWidth += spec.dependencyReadWidth();
            hasStepScopedReads |= spec.stepScopedDependencyReads;
            hasExactPartial |= std::any_of(spec.inputs.begin(), spec.inputs.end(),
              [] (const auto& edge) {
                return edge.operationKind == "TENSOR_PARTIAL" && edge.useNdnsfDataV1 &&
                       edge.declaredByV3 && !edge.manifestDataName.empty();
              });
          }
          io = makeNetworkIo(hasExactPartial || hasStepScopedReads ? readWidth : 0);
        }
        // The sampler's self-feedback loop stays in this process while its shard's remote
        // partials still travel over Named Data, so the two kinds of edge are served by one
        // composed IO rather than by choosing one implementation for the whole role.
        const auto hasSelfFeedback = [&localRoleSpecs] {
          for (const auto& spec : localRoleSpecs)
            for (const auto& edge : spec.inputs)
              if (SelfFeedbackDependencyIo::isSelfFeedback(edge) ||
                  (edge.operationKind == "TOKEN_FEEDBACK" &&
                   edge.producerRole == edge.consumerRole))
                return true;
          return false;
        }();
        if (!authenticatedGeneration.enabled || !hasSelfFeedback) {
          // Nothing to serve locally.
        }
        else if (localFullPlan) {
          io = std::make_shared<LocalDependencyIo>();
        }
        else {
          io = std::make_shared<SelfFeedbackDependencyIo>(
            io, std::make_shared<LocalDependencyIo>());
        }
        std::vector<std::pair<RoleSpec, std::future<ProviderRoleResult>>> localRoles;
        std::atomic_bool rolesCancelled{false};
        const auto roleGuard = [&rolesCancelled, executionGuard] {
          if (rolesCancelled.load()) throw std::runtime_error("Provider role group cancelled");
          if (executionGuard) executionGuard();
        };
        localRoles.reserve(localRoleSpecs.size());
        BOOST_SCOPE_EXIT_ALL(&) {
          rolesCancelled.store(true);
          auto* cancellable = dynamic_cast<PromptCancellableDependencyIo*>(io.get());
          if (cancellable) cancellable->cancelPendingPrefetches();
          for (auto& pending : localRoles) {
            if (pending.second.valid()) pending.second.wait();
          }
          if (cancellable) cancellable->drainPendingPrefetches();
        };
        for (auto& localRoleSpec : localRoleSpecs) {
          // A training role carries no application input and never streams.
          auto roleInputs = localRoleSpec.training || !localRoleSpec.inputs.empty()
            ? std::map<std::string, TensorBundle>{}
            : initialInputs;
          for (const auto& edge : localRoleSpec.inputs) {
            if (edge.operationKind != "APPLICATION_INPUT") {
              continue;
            }
            const auto input = initialInputs.find(edge.scope);
            if (input == initialInputs.end()) {
              throw std::runtime_error(
                "V3 input-ingress role is missing its application input");
            }
            roleInputs.emplace(edge.scope, input->second);
          }
          if (prepareRunner && (localRoleSpecs.size() != 1 || localRoleSpec.role != role)) {
            throw std::runtime_error(
              "post-Selection runner preparation requires one local role");
          }
          localRoles.emplace_back(localRoleSpec, std::future<ProviderRoleResult>{});
          localRoles.back().second = state->runtime.submitRole(
            executionSessionId, localRoleSpec, io, prepareRunner, std::move(roleInputs),
            !localRoleSpec.training && nativeProviderRoleAnswersRequester(localRoleSpec)
              ? eventSink : RoleExecutionContext::StreamEventSink{},
            roleGuard);
        }
        if (localRoles.empty()) {
          throw std::runtime_error(
            "V3 Selection projection assigns no executable role to Provider");
        }

        for (auto& localRole : localRoles) {
          NativeWorkScope roleWait(workStatistics, "provider-role-join",
                                   NativeWorkKind::WAIT);
          auto result = localRole.second.get();
          roleWait.finish();
          const auto& executedRoleSpec = localRole.first;
          // A training session runner is request-scoped and is never published
          // to the reuse cache: two requests on the same model must not share
          // mutable state, and a warm round starts from the sealed initial
          // values.
          if (result.runner && selectionProjection && !executedRoleSpec.training &&
              config.runnerReusePublisher) {
            config.runnerReusePublisher(
              *selectionProjection, protectedRuntime, result.runner);
          }
          if (result.executionEvidence && config.executionEvidenceObserver &&
              *config.executionEvidenceObserver) {
            (*config.executionEvidenceObserver)(*result.executionEvidence);
          }
          if (requestStatistics && selectionProjection && localRoles.size() == 1 &&
              result.executionEvidence &&
              (result.executionEvidence->runnerKind == RunnerKind::OnnxRuntimeCpu ||
               result.executionEvidence->runnerKind == RunnerKind::OnnxRuntimeCuda)) {
            auto evidence = *result.executionEvidence;
            if (evidence.planDigest.empty()) {
              evidence.planDigest = selectionProjection->planDigest;
            }
            requestStatistics->finalExecutionEvidence = std::move(evidence);
            if (result.runtimeMetrics) {
              requestStatistics->runtimeMetrics.push_back({
                executedRoleSpec.role, executedRoleSpec.inferenceEpoch, *result.runtimeMetrics,
                result.stepBackendTimings, result.outputTimings});
            }
          }
          if (kvBinding && config.kvStateStore) {
            auto kvOutput = result.outputsByScope.find(config.kvOutputScope);
            if (kvOutput == result.outputsByScope.end()) {
              kvOutput = std::find_if(
                result.outputsByScope.begin(), result.outputsByScope.end(), [] (const auto& item) {
                  return isEncodedTensorBundle(item.second.payload);
                });
            }
            auto storedBinding = *kvBinding;
            const auto nextEpoch = nativeProviderFieldValue(
              assignmentFields, {"kvNextContextEpoch"});
            if (!nextEpoch.empty()) {
              try {
                std::size_t consumed = 0;
                storedBinding.contextEpoch = std::stoull(nextEpoch, &consumed);
                if (consumed != nextEpoch.size() ||
                    storedBinding.contextEpoch <= kvBinding->contextEpoch) {
                  throw std::invalid_argument("invalid next epoch");
                }
              }
              catch (const std::exception&) {
                completeExecutionLease();
                failInvocation("KV_BINDING_MISMATCH");
                return;
              }
            }
            if (kvOutput != result.outputsByScope.end() &&
                !config.kvStateStore->put(std::move(storedBinding), kvOutput->second)) {
              completeExecutionLease();
              failInvocation("KV_STATE_CAPACITY_EXCEEDED");
              return;
            }
            if (kvOutput != result.outputsByScope.end()) {
              std::ostringstream record;
              record << "NDNSF_DI_KV_STATE event=store"
                     << " session=" << kvBinding->sessionId
                     << " role=" << executedRoleSpec.role
                     << " context_epoch="
                     << (nextEpoch.empty() ? kvBinding->contextEpoch : std::stoull(nextEpoch))
                     << " bytes=" << kvOutput->second.payload.size();
              logRuntimeInfo(record.str());
            }
          }
          logProviderTiming(ctx.sessionId(), executedRoleSpec.role,
                            result, submittedSteady, submittedEpoch);
          if (config.stageServiceTimeObserver && *config.stageServiceTimeObserver) {
            const auto elapsed = std::max(
              std::chrono::milliseconds(1),
              std::chrono::duration_cast<std::chrono::milliseconds>(
                result.timing.finishedAt - result.timing.startedAt));
            (*config.stageServiceTimeObserver)(elapsed);
          }

          auto localFinalPayload = finalResponsePayloadForRole(
            executedRoleSpec,
            result,
            config.finalResponseScope,
            sealedTerminalOwner);
          if (localFinalPayload) {
            finalPayload = std::move(localFinalPayload);
          }
        }
      }
      completeRole(makeCompletion(), std::move(finalPayload),
                   streamedEventsPublished.load(std::memory_order_relaxed));
    }
    catch (const std::exception& exc) {
      if (handedOffGeneration) throw;
      handleFailure(exc);
    }
}

void
NativeProviderInvocation::handleFailure(const std::exception& exc, bool requireCurrentWork)
{
  if (requestStatistics) statisticsError = std::current_exception();
  if (conversationPromotionStaged && !conversationPromotionCommitted &&
      rollbackConversationPromotion) {
    rollbackConversationPromotion();
  }
  if (protectedRuntime) {
    try {
      protectedRuntime->cancel(exc.what());
    }
    catch (...) {
      // The runtime remains FailedClosed; preserve the original failure.
    }
  }
  completeExecutionLease();
  if (requireCurrentWork && !ctx.hasCurrentWorkAuthority()) {
    if (deferredAttempt) state->attemptAuthority.cancel(*deferredAttempt);
    return;
  }
  if (config->nativeFailureObserver && *config->nativeFailureObserver) {
    try {
      (*config->nativeFailureObserver)(ctx.role(), exc.what());
    }
    catch (...) {
      // Observability must never replace the original native failure.
    }
  }
  if (nativeTraceEnabled()) {
    std::ostringstream record;
    record << "NDNSF_DI_NATIVE_FAILURE session=" << ctx.sessionId()
           << " role=" << ctx.role()
           << " reason=" << exc.what();
    logRuntimeError(record.str());
  }
  if (selectionObserved) {
    logProviderStageMarker("TERMINAL", stageRequestId,
                           ctx.localProvider().toUri(), ctx.role(),
                           stagePlanDigest, "failed", exc.what(),
                           stageAttemptEpoch);
  }
  if (!requireCurrentWork || ctx.hasCurrentWorkAuthority()) {
    failInvocation(exc.what());
  }
}

ndn_service_framework::ServiceProvider::CollaborationHandler
makeNativeProviderCollaborationHandler(NativeProviderHandlerConfig config)
{
  return makeNativeProviderCollaborationRuntime(std::move(config)).handler;
}

} // namespace ndnsf::di
