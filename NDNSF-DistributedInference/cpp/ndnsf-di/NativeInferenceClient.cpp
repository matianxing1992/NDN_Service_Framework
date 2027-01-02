#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/conflict-permit.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-probe-refresh.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/pipeline-recovery.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Conversation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGenerationLimits.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/llama/llama-cache-hint.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeRequestOptionsTransport.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-cancellation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.hpp"
#include "random-feasible.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV4.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderResidencyV4.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-replica-strategy.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/DecodeStateIdentity.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-kv-owner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/control-byte-inventory.hpp"
#include "ndn-service-framework/NetworkProbeRate.hpp"
#include "ndn-service-framework/ServiceUser.hpp"
#include "ndn-service-framework/detail/exclusive-ack.hpp"

#include <atomic>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <utility>
#include <openssl/rand.h>
#include <unistd.h>

namespace ndnsf::di {

namespace {

std::atomic<std::uint64_t> NEXT_REQUEST_ID{1};

std::vector<std::string>
candidateProviderUris(const std::vector<ndn::Name>& providers)
{
  std::vector<std::string> result;
  result.reserve(providers.size());
  for (const auto& provider : providers) {
    if (provider.empty())
      throw std::invalid_argument("native candidate Provider name must not be empty");
    result.push_back(provider.toUri());
  }
  return result;
}

bool
hasAuthenticatedResponseSigner(
  const ndn_service_framework::ResponseMessage& response,
  const std::string& expectedProvider) noexcept
{
  if (response.getDataName().empty() || response.getSignerCertificate().empty() ||
      response.getWireDigest().empty())
    return false;
  try {
    return ndn::security::extractIdentityFromCertName(
      ndn::Name(response.getSignerCertificate())).toUri() == expectedProvider;
  }
  catch (const std::exception&) {
    return false;
  }
}

std::string
newHandoffOperationId()
{
  std::array<unsigned char, 16> bytes{};
  if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1)
    throw NativeDiError("HANDOFF_ID_ALLOCATION_FAILED", "local", "handoff",
                        "conversation handoff operation ID allocation failed");
  static constexpr char hex[] = "0123456789abcdef";
  std::string result = "handoff-";
  result.reserve(result.size() + bytes.size() * 2);
  for (const auto byte : bytes) {
    result.push_back(hex[byte >> 4]);
    result.push_back(hex[byte & 0x0f]);
  }
  return result;
}

std::string
nativeRoleMapDigest(const std::map<std::string, std::string>& providersByRole)
{
  NativeJson roles = NativeJson::array();
  for (const auto& [role, provider] : providersByRole)
    roles.push_back(NativeJson::array({role, provider}));
  return nativePlanningDigest(nativeCanonicalJson(roles));
}

bool
isCanonicalHandoffDigest(const std::string& digest)
{
  return digest.size() == 71 && digest.compare(0, 7, "sha256:") == 0 &&
    std::all_of(digest.begin() + 7, digest.end(), [](unsigned char value) {
      return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
    });
}

std::uint64_t
handoffDeadlineUnixMs(std::chrono::steady_clock::time_point deadline)
{
  const auto nowSteady = std::chrono::steady_clock::now();
  if (deadline <= nowSteady)
    throw NativeDiError("HANDOFF_DEADLINE_EXPIRED", "conversation", "handoff",
                        "conversation handoff deadline has expired");
  const auto remaining = deadline - nowSteady;
  auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count();
  if (std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::milliseconds(remainingMs)) < remaining)
    ++remainingMs;
  const auto nowSystem = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  if (nowSystem <= 0 || remainingMs <= 0 ||
      static_cast<std::uint64_t>(nowSystem) >
        std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(remainingMs))
    throw NativeDiError("INVALID_HANDOFF_DEADLINE", "local", "handoff",
                        "conversation handoff deadline cannot be represented on the wire");
  return static_cast<std::uint64_t>(nowSystem) + static_cast<std::uint64_t>(remainingMs);
}

struct NativeHandoffPendingResponse
{
  std::mutex mutex;
  std::condition_variable changed;
  bool dispatchFinished = false;
  bool dispatchAccepted = false;
  bool dispatchAbandoned = false;
  std::exception_ptr dispatchError;
  bool complete = false;
  bool success = false;
  bool timedOut = false;
  std::string error;
  std::vector<std::uint8_t> payload;
};

std::shared_ptr<NativeHandoffPendingResponse>
dispatchHandoffWire(
  const std::shared_ptr<ndn_service_framework::ServiceUser>& user,
  const ndn::Name& provider,
  const ndn::Name& service,
  const std::string& wire,
  const char* capability,
  std::chrono::steady_clock::time_point deadline)
{
  if (!user || provider.empty() || service.empty())
    throw NativeDiError("INVALID_HANDOFF_TARGET", "local", "handoff",
                        "conversation handoff requires a Provider, service, and ServiceUser");
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
    deadline - std::chrono::steady_clock::now());
  if (remaining.count() <= 0)
    throw NativeDiError("HANDOFF_DEADLINE_EXPIRED", "conversation", "handoff",
                        "conversation handoff deadline expired before targeted dispatch");
  if (wire.empty() || wire.size() > (128U << 10) ||
      (capability == nullptr ? (service != ndn::Name(EXECUTION_LEASE_SERVICE_NAME) &&
                                service != ndn::Name(detail::NATIVE_CONFLICT_SERVICE_NAME)) :
       std::string_view(capability) != "NativeConversationHandoffV1" &&
       std::string_view(capability) != "NativeConversationHandoffV2" &&
       std::string_view(capability) != LLAMA_CACHE_HINT_CAPABILITY))
    throw NativeDiError("INVALID_HANDOFF_WIRE", "local", "handoff",
                        "targeted handoff control has invalid wire or capability");
  auto pending = std::make_shared<NativeHandoffPendingResponse>();
  ndn_service_framework::RequestMessage request;
  ndn::Buffer payload(wire.begin(), wire.end());
  request.setPayload(payload, payload.size());
  // Handoff replies carry Owner publication references and can exceed the
  // inline response threshold. Do not depend on a Controller default to
  // establish the per-invocation response key for this targeted control call.
  // Request-scoped input moves the JSON body out of the bootstrap Request, so
  // the Provider uses this authenticated capability to route its ACK decision
  // to the handoff control path before the encrypted input is fetched.
  ndn_service_framework::RequestCapabilities capabilities;
  capabilities.setField("RequestScopedConfidentialityV1", "required");
  if (capability)
    capabilities.setField(capability, "required");
  request.setRequestCapabilities(std::move(capabilities));
  // RequestServiceTargeted owns Face-side admission state and timers. Keep
  // dispatch on the User Face thread, then wait only for that admission result
  // here; the Provider response remains asynchronous in `pending`.
  user->postToIo([user, provider, service, request = std::move(request), pending, deadline]() mutable {
    {
      std::lock_guard<std::mutex> lock(pending->mutex);
      if (pending->dispatchAbandoned) return;
    }
    std::exception_ptr dispatchError;
    bool dispatchAccepted = false;
    try {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
      if (remaining.count() <= 0)
        throw NativeDiError("HANDOFF_DEADLINE_EXPIRED", "conversation", "handoff",
                            "conversation handoff deadline expired before targeted dispatch");
      // Bound Core's pending request by the same absolute handoff deadline.
      const auto timeoutMs = static_cast<int>(std::min<std::int64_t>(
        remaining.count(), std::numeric_limits<int>::max()));
      const auto requestName = user->RequestServiceTargeted(provider, service, std::move(request), timeoutMs,
        [pending](const ndn::Name&) {
          std::lock_guard<std::mutex> lock(pending->mutex);
          if (pending->complete) return;
          pending->complete = true;
          pending->timedOut = true;
          pending->error = "targeted conversation handoff request timed out";
          pending->changed.notify_all();
        },
        [pending, expectedProvider = provider.toUri()]
        (const ndn_service_framework::ResponseMessage& response) {
          std::vector<std::uint8_t> bytes;
          std::string error;
          if (!response.getStatus())
            error = response.getErrorInfo().empty() ? "targeted handoff request was rejected"
                                                    : response.getErrorInfo();
          else if (!hasAuthenticatedResponseSigner(response, expectedProvider))
            error = "targeted handoff response signer does not match the selected Provider";
          else {
            const auto received = response.getPayload();
            if (received.empty() || received.size() > (128U << 10))
              error = "targeted handoff reply is empty or exceeds its wire bound";
            else
              bytes.assign(received.begin(), received.end());
          }
          std::lock_guard<std::mutex> lock(pending->mutex);
          if (pending->complete) return;
          pending->complete = true;
          pending->success = error.empty();
          pending->error = std::move(error);
          pending->payload = std::move(bytes);
          pending->changed.notify_all();
        });
      if (requestName.empty())
        throw NativeDiError("HANDOFF_DISPATCH_FAILED", "conversation", "handoff",
                            "Core rejected the targeted handoff request before dispatch");
      dispatchAccepted = true;
    }
    catch (...) { dispatchError = std::current_exception(); }
    {
      std::lock_guard<std::mutex> lock(pending->mutex);
      pending->dispatchAccepted = dispatchAccepted;
      pending->dispatchError = dispatchError;
      pending->dispatchFinished = true;
    }
    pending->changed.notify_all();
  });
  std::unique_lock<std::mutex> lock(pending->mutex);
  if (!pending->changed.wait_until(lock, deadline, [&] { return pending->dispatchFinished; })) {
    pending->dispatchAbandoned = true;
    throw NativeDiError("HANDOFF_DEADLINE_EXPIRED", "conversation", "handoff",
                        "conversation handoff deadline expired before targeted dispatch");
  }
  if (pending->dispatchError) std::rethrow_exception(pending->dispatchError);
  if (!pending->dispatchAccepted)
    throw NativeDiError("HANDOFF_DISPATCH_FAILED", "conversation", "handoff",
                        "Core rejected the targeted handoff request before dispatch");
  return pending;
}

std::shared_ptr<NativeHandoffPendingResponse>
dispatchHandoffControl(
  const std::shared_ptr<ndn_service_framework::ServiceUser>& user,
  const ndn::Name& provider,
  const ndn::Name& service,
  const NativeConversationHandoffControlV1& control,
  std::chrono::steady_clock::time_point deadline)
{
  return dispatchHandoffWire(user, provider, service,
    nativeCanonicalJson(nativeConversationHandoffControlV1ToJson(control)),
    "NativeConversationHandoffV1", deadline);
}

std::string
awaitHandoffResponse(const std::shared_ptr<NativeHandoffPendingResponse>& pending,
                     std::chrono::steady_clock::time_point deadline,
                     const std::function<bool()>& cancelled = {})
{
  if (!pending)
    throw NativeDiError("HANDOFF_DISPATCH_FAILED", "conversation", "handoff",
                        "targeted handoff request has no pending response owner");
  std::unique_lock<std::mutex> lock(pending->mutex);
  while (!pending->complete) {
    if (cancelled && cancelled())
      throw NativeDiError("CANCELLED", "conversation", "handoff",
                          "conversation handoff was cancelled");
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
      throw NativeDiError("HANDOFF_DEADLINE_EXPIRED", "conversation", "handoff",
                          "conversation handoff deadline expired while awaiting a Provider");
    pending->changed.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(25)));
  }
  if (!pending->success && pending->error == "BUDGET_EXCEEDED")
    throw NativeDiError("BUDGET_EXCEEDED", "resource", "handoff",
                        "Provider handoff exceeds a configured resource limit");
  if (pending->timedOut)
    throw NativeDiError("HANDOFF_PROVIDER_TIMEOUT", "conversation", "targeted",
                        pending->error);
  if (!pending->success)
    throw NativeDiError("HANDOFF_PROVIDER_REQUEST_FAILED", "conversation", "targeted",
                        pending->error.empty() ? "targeted handoff request failed" : pending->error);
  return std::string(pending->payload.begin(), pending->payload.end());
}

std::optional<std::string>
queryLlamaChatCacheHint(const std::shared_ptr<ndn_service_framework::ServiceUser>& user,
                       const NativeRequestRuntime& runtime, const std::string& token,
                       const std::vector<NativeAdmittedOfferV3>& offers,
                       const NativeSelectionRoleV3& role, const NativeRequestControl& control)
{
  using namespace std::chrono;
  const auto deadline = std::min(control.deadline, steady_clock::now() + milliseconds(750));
  const ndn::Name service(runtime.contract.serviceName);
  const auto scope = NativeJson::array({runtime.security.policyDigest, runtime.protectionEpoch,
    role.ggufMaterialIndexDigest, role.artifactProfileDigest});
  struct Query
  {
    std::string provider;
    NativeJson binding;
    std::shared_ptr<NativeHandoffPendingResponse> pending;
  };
  std::vector<Query> queries;
  for (const auto& admitted : offers) {
    if (queries.size() == 8 || steady_clock::now() >= deadline ||
        (control.cancelled && control.cancelled()))
      break;
    const auto& offer = admitted.observation();
    if (std::find(offer.capabilities.begin(), offer.capabilities.end(),
                  LLAMA_CACHE_HINT_CAPABILITY) == offer.capabilities.end())
      continue;
    try {
      NativeJson binding = {{"request_id", control.requestId}, {"attempt", control.attempt},
        {"boot", offer.bootEpoch}, {"nonce", newHandoffOperationId()}};
      auto wire = binding;
      wire["scope"] = scope;
      wire["token"] = token;
      auto pending = dispatchHandoffWire(user, ndn::Name(offer.provider), service,
        nativeCanonicalJson(wire), LLAMA_CACHE_HINT_CAPABILITY, deadline);
      queries.push_back({offer.provider, std::move(binding), std::move(pending)});
    }
    catch (const std::exception&) {
      // The signed model offer remains eligible when its optional hint is unavailable.
    }
  }
  for (const auto& query : queries) {
    try {
      auto response = nativeParseJson(
        awaitHandoffResponse(query.pending, deadline, control.cancelled), 4);
      const auto hit = response.at("hit").get<bool>();
      response.erase("hit");
      if (response == query.binding) {
        logRuntimeEvidence(std::string("NDNSF_DI_LLAMA_CACHE_HINT status=") +
          (hit ? "hit" : "miss") + " requestId=" +
          control.requestId + " provider=" + query.provider);
        if (hit)
          return query.provider;
      }
    }
    catch (const std::exception&) {
      // Placement continues with its ordinary observations.
    }
  }
  return std::nullopt;
}

class NativeExecutionLeaseTransaction
{
public:
  explicit
  NativeExecutionLeaseTransaction(std::shared_ptr<ndn_service_framework::ServiceUser> user,
      std::shared_ptr<const detail::ConflictAdmissionConfig> conflictAdmission)
    : m_user(std::move(user))
    , m_conflictAdmission(std::move(conflictAdmission))
  {
  }

  ~NativeExecutionLeaseTransaction()
  {
    if (m_submitted || m_requests.empty())
      return;
    try {
      m_user->postToIo([weakUser = std::weak_ptr<ndn_service_framework::ServiceUser>(m_user),
                        requests = std::move(m_requests)]() mutable {
        const auto user = weakUser.lock();
        if (!user)
          return;
        for (auto& [provider, request] : requests) {
          try {
            request.operation = LeaseOperation::Abort;
            request.idempotencyKey += ":abort";
            const auto wire = encodeLeaseOperationRequest(request);
            ndn_service_framework::RequestMessage message;
            ndn::Buffer payload(wire.begin(), wire.end());
            message.setPayload(payload, payload.size());
            ndn_service_framework::RequestCapabilities capabilities;
            capabilities.setField("RequestScopedConfidentialityV1", "required");
            message.setRequestCapabilities(std::move(capabilities));
            user->RequestServiceTargeted(ndn::Name(provider), ndn::Name(EXECUTION_LEASE_SERVICE_NAME),
              std::move(message), 1000, [](const ndn::Name&) {},
              [](const ndn_service_framework::ResponseMessage&) {});
          }
          catch (const std::exception&) {
            // A pre-activation reservation also expires at its original deadline.
          }
        }
      });
    }
    catch (const std::exception&) {
      // The reservation's deadline is still enforced by its Provider.
    }
  }

  void
  acquire(NativePlannedRequest& planned,
          const ndn_service_framework::CollaborationAckClosure& closure,
          const NativeRequestControl& control)
  {
    const auto& core = planned.sealed.core;
    auto& plan = planned.corePlan;
    if (m_conflictAdmission)
      acquirePermit(planned, closure, control);
    for (const auto& [provider, boot] : planned.executionLeaseBootByProvider) {
      LeaseOperationRequest request;
      request.requestId = core.requestId;
      request.planDigest = planned.sealed.planDigest;
      request.idempotencyKey = nativePlanningDigest(core.requesterIdentity + "\n" +
        core.requestId + "\n" + provider + "\n" + request.planDigest);
      request.targetServiceName = core.executionPlan.serviceName;
      request.providerEpoch = boot;
      request.expiresAtMs = core.expiresAtMs;
      if (m_conflictAdmission) {
        request.attempt = core.attempt;
        request.conflictPermit = m_permit;
      }
      request.resourceBindingSchema = NATIVE_EXECUTION_RESOURCE_SCHEMA;
      NativeLeaseResourceProof proof;
      for (const auto& [role, owner] : core.assignment.providerByRole) {
        if (owner == provider) {
          request.roles.push_back(role);
          proof.charges.emplace(role, nativeLeaseResourceCharge(core.roleContracts().at(role),
            planned.onnxCpuThreadsByProvider.at(provider)));
        }
      }
      proof.binding = nativeExecutionLeaseProof(core.requesterIdentity, provider,
        request.targetServiceName, request.requestId, request.planDigest, boot, request.roles);
      const auto wire = proof.encode();
      request.resourceBindingProof = ndn::Buffer(wire.begin(), wire.end());
      request.leaseId = call(provider, request, "PREPARED", control).leaseId;
      request.conflictPermit.clear();
      m_requests.emplace(provider, std::move(request));
    }
    for (const auto& [provider, prepared] : m_requests) {
      auto request = prepared;
      request.operation = LeaseOperation::Commit;
      request.idempotencyKey += ":commit";
      call(provider, request, "COMMITTED", control);
    }
    auto participants = plan.participantSelector->select(closure.candidates, plan.roles);
    for (auto& participant : participants) {
      const auto found = m_requests.find(participant.provider.toUri());
      if (found == m_requests.end())
        continue;
      const auto& request = found->second;
      auto payload = nativeParseJson(std::string(participant.assignmentPayload.begin(),
                                                 participant.assignmentPayload.end()));
      payload["execution_bindings"] = {{participant.role, {
        {"lease_id", request.leaseId}, {"lease_epoch", request.providerEpoch},
        {"lease_plan_digest", request.planDigest},
        {"lease_binding_proof", std::string(request.resourceBindingProof.begin(),
                                            request.resourceBindingProof.end())},
        {"lease_provider_role_count", request.roles.size()}}}};
      const auto wire = nativeCanonicalJson(payload);
      if (wire.size() > (4U << 20))
        throw std::invalid_argument("leased Selection exceeds assignment wire limit");
      participant.assignmentPayload = ndn::Buffer(wire.begin(), wire.end());
      const auto role = std::find_if(plan.roles.begin(), plan.roles.end(), [&](const auto& value) {
        return value.role == participant.role;
      });
      if (role == plan.roles.end())
        throw std::logic_error("leased participant has no role spec");
      role->assignmentPayload = participant.assignmentPayload;
    }
    plan.setSelectedParticipants(std::move(participants));
  }

  void
  submitted() noexcept
  {
    m_submitted = true;
    for (auto& [provider, lease] : m_requests) {
      lease.resourceBindingProof.clear();
      lease.roles.clear();
    }
  }

  bool
  confirmDrainAndReleasePermit(const NativeRequestControl& control) noexcept
  {
    // A terminal token can precede the last upstream worker's drain. Strict
    // placement must not immediately consume an offer charged to its prior turn.
    try {
      const auto deadline = std::min(control.deadline,
        std::chrono::steady_clock::now() + std::chrono::seconds(2));
      for (const auto& [provider, lease] : m_requests) {
        auto query = lease;
        query.operation = LeaseOperation::Inspect;
        for (;;) {
          control.requireActive();
          const auto pending = dispatchHandoffWire(m_user, ndn::Name(provider),
            ndn::Name(EXECUTION_LEASE_SERVICE_NAME), encodeLeaseOperationRequest(query), nullptr,
            deadline);
          const auto response = decodeLeaseOperationResponse(
            awaitHandoffResponse(pending, deadline, control.cancelled));
          if (!response.status || response.leaseId != lease.leaseId ||
              response.providerEpoch != lease.providerEpoch ||
              response.operation != LeaseOperation::Inspect)
            throw std::runtime_error("Provider did not confirm lease state");
          if (response.state == "RELEASED" || response.state == "ABORTED")
            break;
          if (response.state == "EXPIRED")
            throw std::runtime_error("lease expired before Provider confirmed cleanup");
          std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
      }
      if (m_permitId.empty()) {
        logRuntimeEvidence("NDNSF_DI_EXECUTION_LEASE_DRAINED requestId=" + control.requestId +
                           " providers=" + std::to_string(m_requests.size()));
        return true;
      }
      const auto result = authorityCall({{"operation", "RELEASE"}, {"permitId", m_permitId}},
                                        deadline, control);
      if (!result.at("released").get<bool>())
        throw std::runtime_error("Authority did not release the permit");
      logRuntimeEvidence("NDNSF_DI_CONFLICT_PERMIT_RELEASED requestId=" + control.requestId);
      return true;
    }
    catch (...) {
      // If any Provider's drain is unconfirmed, the Authority keeps its original deadline.
      try {
        logRuntimeEvidence(std::string(m_permitId.empty()
          ? "NDNSF_DI_EXECUTION_LEASE_DRAIN_UNCONFIRMED requestId="
          : "NDNSF_DI_CONFLICT_PERMIT_EXPIRY_FALLBACK requestId=") + control.requestId);
      }
      catch (...) {
      }
      return false;
    }
  }

private:
  NativeJson
  authorityCall(const NativeJson& message, std::chrono::steady_clock::time_point deadline,
                const NativeRequestControl& control)
  {
    const auto pending = dispatchHandoffWire(m_user, ndn::Name(m_conflictAdmission->authorityIdentity),
      ndn::Name(detail::NATIVE_CONFLICT_SERVICE_NAME), nativeCanonicalJson(message), nullptr,
      deadline);
    return nativeParseJson(awaitHandoffResponse(pending, deadline, control.cancelled), 8);
  }

  void
  acquirePermit(const NativePlannedRequest& planned,
                const ndn_service_framework::CollaborationAckClosure& closure,
                const NativeRequestControl& control)
  {
    const auto epochNow = [] {
      return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    };
    const auto& core = planned.sealed.core;
    std::set<std::string> providers;
    for (const auto& [role, provider] : core.assignment.providerByRole)
      providers.insert(provider);
    if (providers.empty() || providers.size() != planned.executionLeaseBootByProvider.size())
      throw std::runtime_error("selected plan lacks conflict-capable Provider lease bindings");
    auto claims = NativeJson::array();
    for (const auto& provider : providers) {
      const auto& claim = m_conflictAdmission->providers.at(provider);
      claims.push_back({{"resource", claim.resource}, {"quantity", claim.quantity},
                        {"exclusive", claim.exclusive}});
    }
    const auto now = epochNow();
    if (core.expiresAtMs <= now)
      throw std::runtime_error("plan deadline reached before conflict admission");
    NativeJson request{{"operation", "ACQUIRE"}, {"requesterIdentity", core.requesterIdentity},
      {"requestId", core.requestId}, {"attempt", core.attempt}, {"planDigest", planned.sealed.planDigest},
      {"absoluteDeadline", core.expiresAtMs}, {"permitMs", core.expiresAtMs - now},
      {"requireFullDeadline", true},
      {"claims", std::move(claims)}};
    auto proofs = NativeJson::object();
    for (const auto& ack : closure.candidates) {
      const auto provider = ack.providerName.toUri();
      if (!providers.count(provider) || !ack.ack.getStatus() ||
          !ack.ack.hasProviderCapabilityOffer())
        continue;
      const auto& fields = ack.ack.getProviderCapabilityOffer();
      if (fields.hasField(detail::CONFLICT_RESOURCE_PROOF_FIELD)) {
        const auto wire = fields.getField(detail::CONFLICT_RESOURCE_PROOF_FIELD);
        if (wire.size() > 4096)
          throw std::invalid_argument("conflict resource proof exceeds its wire bound");
        const auto& resource = m_conflictAdmission->providers.at(provider).resource;
        if (!proofs.emplace(resource, nativeParseJson(wire, 4)).second)
          throw std::invalid_argument("more than one selected proof for a conflict resource");
      }
    }
    if (!proofs.empty())
      request["resourceProofs"] = std::move(proofs);
    bool queued = false;
    for (;;) {
      control.requireActive();
      const auto reply = authorityCall(request, std::min(control.deadline,
        std::chrono::steady_clock::now() + std::chrono::seconds(5)), control);
      if (!reply.at("admitted").get<bool>()) {
        if (reply.at("state") == "STALE_PROVIDER_BOOT")
          throw NativeDiError("STALE_PROVIDER_BOOT", "authority", "conflict-admission",
            "Provider restarted while conflict admission was pending", control.requestId,
            control.attempt);
        if (reply.at("state") == "PERMIT_TOO_SHORT")
          throw NativeDiError("DI_CONFLICT_PERMIT_TOO_SHORT", "authority", "conflict-admission",
            "Authority TTL cannot cover the selected plan", control.requestId, control.attempt);
        if (reply.at("state") != "QUEUED")
          throw std::runtime_error("Authority rejected conflict admission");
        if (!queued) {
          logRuntimeEvidence("NDNSF_DI_CONFLICT_PERMIT_QUEUED requestId=" + control.requestId);
          queued = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
      const auto& permit = reply.at("permit");
      if (permit.at("claims").size() != providers.size())
        throw std::runtime_error("conflict permit does not cover the complete selected plan");
      for (const auto& provider : providers) {
        const auto& claim = m_conflictAdmission->providers.at(provider);
        const detail::ConflictPermitBinding binding{m_conflictAdmission->authority,
          core.requesterIdentity, core.requestId, core.attempt, claim.resource, provider,
          planned.executionLeaseBootByProvider.at(provider)};
        const auto verified = detail::verifyNativeConflictPermit(permit,
          *m_conflictAdmission->publicKey, binding, planned.sealed.planDigest, epochNow());
        if (verified.quantity != claim.quantity || verified.expiresAt != core.expiresAtMs)
          throw std::runtime_error("Authority returned a mismatched conflict claim");
        m_permitId = verified.permitId;
      }
      m_permit = nativeCanonicalJson(permit);
      logRuntimeEvidence("NDNSF_DI_CONFLICT_PERMIT_ACQUIRED requestId=" + control.requestId);
      return;
    }
  }

  LeaseOperationResponse
  call(const std::string& provider, const LeaseOperationRequest& request,
       const char* expectedState, const NativeRequestControl& control)
  {
    control.requireActive();
    const auto deadline = std::min(control.deadline,
      std::chrono::steady_clock::now() + std::chrono::seconds(5));
    const auto pending = dispatchHandoffWire(m_user, ndn::Name(provider),
      ndn::Name(EXECUTION_LEASE_SERVICE_NAME), encodeLeaseOperationRequest(request),
      nullptr, deadline);
    // If cancellation races a successful PREPARE, read its outcome so the
    // reservation is known to rollback. Core bounds the wait by this attempt.
    const auto response = decodeLeaseOperationResponse(awaitHandoffResponse(pending, deadline));
    if (!response.status || response.operation != request.operation ||
        response.providerEpoch != request.providerEpoch || response.state != expectedState ||
        response.expiresAtMs != request.expiresAtMs || response.leaseId.empty() ||
        (!request.leaseId.empty() && response.leaseId != request.leaseId)) {
      throw NativeDiError("NATIVE_EXECUTION_LEASE_REJECTED", "provider", "execution-lease",
        provider + " " + response.reasonCode, control.requestId, control.attempt);
    }
    return response;
  }

  std::shared_ptr<ndn_service_framework::ServiceUser> m_user;
  std::shared_ptr<const detail::ConflictAdmissionConfig> m_conflictAdmission;
  std::map<std::string, LeaseOperationRequest> m_requests;
  std::string m_permit;
  std::string m_permitId;
  bool m_submitted = false;
};

std::string
targetedBatchCountEvidence(const ndn_service_framework::ResponseMessage& response)
{
  return std::to_string(response.getValidatedBatchCount());
}

void
validateNativePlacementRoster(const NativeRequestOptions& options,
                              const NativeStrategyIdentity& placement)
{
  if (options.providerNames.size() > 16)
    throw NativeDiError("INVALID_REQUEST", "local", "placement",
                        "native provider roster exceeds 16 names");
  auto providers = candidateProviderUris(options.providerNames);
  std::sort(providers.begin(), providers.end());
  if (std::adjacent_find(providers.begin(), providers.end()) != providers.end())
    throw NativeDiError("INVALID_REQUEST", "local", "placement",
                        "native provider roster contains duplicate names");
  if (options.preferredProvidersByRole.size() > 128 ||
      std::any_of(options.preferredProvidersByRole.begin(), options.preferredProvidersByRole.end(),
        [] (const auto& item) {
          const auto& [role, provider] = item;
          return role.empty() || role.size() > 256 || provider.empty() || provider.front() != '/' ||
                 provider.size() > 1024 || ndn::Name(provider).empty() ||
                 ndn::Name(provider).toUri() != provider;
        }))
    throw NativeDiError("INVALID_REQUEST", "local", "placement",
                        "native preferred Provider map is invalid");
  if (placement.name == "native-observation-aware-v4" && providers.empty())
    throw NativeDiError("INVALID_REQUEST", "local", "placement",
                        "observation-aware placement requires 1-16 providers");
}

std::optional<NativeCandidateArtifactInventoryV4>
candidateArtifactInventoryFor(const NativeRequestRuntime* runtime,
                              const NativeStrategyIdentity& splitter)
{
  if (runtime == nullptr || !runtime->planningCache)
    return std::nullopt;
  const auto& prepared = runtime->planningCache->splitter;
  if (prepared.name != splitter.name || prepared.version != splitter.version ||
      prepared.configurationDigest != splitter.configurationDigest ||
      prepared.deterministic != splitter.deterministic)
    return std::nullopt;
  return buildNativeCandidateArtifactInventoryV4(
    runtime->residencyCandidates(), runtime->budget.maxCandidates, runtime->residencyManifestDigest,
    runtime->storedAcquisition.get());
}

std::optional<NativePlacementProbeAllowlistV4>
candidateProbeAllowlistFor(const NativeRequestRuntime* runtime,
                           const NativeStrategyIdentity& splitter,
                           const std::vector<ndn::Name>& providers)
{
  if (runtime == nullptr || !runtime->planningCache)
    return std::nullopt;
  const auto& prepared = runtime->planningCache->splitter;
  if (prepared.name != splitter.name || prepared.version != splitter.version ||
      prepared.configurationDigest != splitter.configurationDigest ||
      prepared.deterministic != splitter.deterministic)
    return std::nullopt;
  return buildNativePlacementProbeAllowlistV4(
    runtime->residencyCandidates(), runtime->budget.maxCandidates,
    candidateProviderUris(providers), runtime->adaptiveSplitter,
    runtime->sampling ? runtime->sampling->fixedProbePairs()
                      : std::vector<NativePlacementProbeEdgeV1>{});
}

std::string
processRequestOwnerScope()
{
  std::array<unsigned char, 16> bytes{};
  if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
    // RAND_bytes is expected to be available after OpenSSL initialization;
    // retain a per-client uniqueness fallback if the provider is not
    // initialized yet.  The PID and monotonic clock make this distinct from
    // the deterministic unit-test scope without claiming cryptographic use.
    const auto tick = static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
    const auto pid = static_cast<std::uint64_t>(::getpid());
    for (std::size_t i = 0; i < sizeof(tick); ++i)
      bytes[i] = static_cast<unsigned char>(tick >> (i * 8));
    for (std::size_t i = 0; i < sizeof(pid); ++i)
      bytes[sizeof(tick) + i] = static_cast<unsigned char>(pid >> (i * 8));
  }
  static constexpr char hex[] = "0123456789abcdef";
  std::string value;
  value.reserve(bytes.size() * 2);
  for (const auto byte : bytes) {
    value += hex[byte >> 4];
    value += hex[byte & 0x0f];
  }
  return value;
}

constexpr char kConversationStateScope[] = "ndnsf-di-conversation-state-v1";
constexpr char kConversationReceiptTopic[] = "/ndnsf-di/conversation/receipt";
constexpr char kConversationCommitTopic[] = "/ndnsf-di/conversation/commit";
constexpr char kConversationRollbackTopic[] = "/ndnsf-di/conversation/rollback";
constexpr char kConversationControlTopic[] = "/ndnsf-di/conversation/control";

std::function<std::chrono::steady_clock::time_point()>
defaultClock()
{
  return [] { return std::chrono::steady_clock::now(); };
}


NativeJson
conversationControlJson(const char* action,
                        const NativeConversationTurn& turn,
                        const ProviderConversationStateReceiptV1& receipt,
                        const std::string& checkpointDigest,
                        std::uint64_t expiresAtMs)
{
  return NativeJson{
    {"schema", "ndnsf-di-conversation-promotion-control-v1"},
    {"action", action},
    {"conversationId", turn.parent.conversationId},
    {"parentContextEpoch", receipt.parentContextEpoch},
    {"successorContextEpoch", receipt.successorContextEpoch},
    {"serviceName", turn.parent.serviceName},
    {"planRoleMapDigest", turn.parent.planRoleMapDigest},
    {"roleName", receipt.roleName},
    {"receiptDigest", receipt.computedDigest()},
    {"checkpointDigest", checkpointDigest},
    {"expiresAtMs", expiresAtMs},
  };
}

} // namespace

// DI request phase (CD-007 State Authority): the serial executor advances
// NEW → PREPARING_INPUT → REQUESTING → PLANNING → COMMITTED, and every
// outcome funnels into the single TERMINAL state exactly once.  Core network
// state stays with Core; this phase is request-side bookkeeping only and late
// results can never resurrect a terminal.
enum class DiRequestPhase { New, PreparingInput, Requesting, Planning, Committed, Terminal };

struct NativeIoCleanupState
{
  std::function<std::shared_ptr<void>()> acquireCleanup;
  std::atomic<std::size_t> pending{0};
  mutable std::mutex mutex;
  std::condition_variable condition;
  std::function<void()> notifyOwner;
};

void notifyIoCleanupSettled(const std::shared_ptr<NativeIoCleanupState>& state) noexcept
{
  if (!state)
    return;
  state->pending.fetch_sub(1, std::memory_order_acq_rel);
  state->condition.notify_all();
  std::function<void()> notifier;
  try {
    std::lock_guard<std::mutex> lock(state->mutex);
    notifier = state->notifyOwner;
  }
  catch (...) {
    return;
  }
  if (notifier) {
    try { notifier(); }
    catch (...) {}
  }
}

struct NativeInferenceHandle::Operation
{
  // The caller's Core owner survives asynchronous work and handle waits.
  // It does not transfer ownership of the application's Face to DI.
  std::shared_ptr<ndn_service_framework::ServiceUser> user;
  std::shared_ptr<void> ownerLease;
  // PreparedModel attaches its cache lease before exposing the handle.  Keep
  // that lease with the operation until terminal cleanup so refresh/eviction
  // cannot replace identities still used by asynchronous work.
  std::shared_ptr<void> packageLease;
  // Submission values are owned snapshots. Worker/callback work must never
  // read the caller's model/input/options or borrow the client's lifetime.
  NativeModelRef model;
  NativeApplicationInput input;
  NativeRequestOptions options;
  std::shared_ptr<ndn_service_framework::ControlByteStatistics> controlStatistics;
  // Bind the initial splitter identity for request encoding and retain both
  // strategies for planning after ACK closure and on replacement.
  NativeStrategyIdentity splitterIdentity;
  std::shared_ptr<const CooperativeModelSplitStrategy> cooperativeSplitter;
  std::shared_ptr<const CooperativePlacementStrategy> cooperativePlacement;
  std::shared_ptr<NativeRequestPreparation> preparation;
  std::optional<NativePreparedInput> preparedInput;
  std::string chatCacheHint;
  bool forceExternalInput = false;
  std::shared_ptr<const NativeRequestContract> requestContract;
  std::uint64_t wireDeadlineMs = 0;
  std::optional<NativeEncodedRequest> encodedRequest;
  std::shared_ptr<ndn_service_framework::OperationRuntime> operationRuntime;
  std::shared_ptr<ndn_service_framework::OperationRuntime> adviceWorker;
  std::shared_ptr<NativePlacementAdviceState> advice;
  std::shared_ptr<ndn_service_framework::OperationState<NativeInferenceResult,
                                                        NativeInferenceEvent>> coreState;
  ndn_service_framework::OperationSubscription deadlineSubscription;
  std::vector<ndn_service_framework::OperationSubscription> observerSubscriptions;
  std::shared_ptr<const NativeRequestRuntime> runtime;
  std::shared_ptr<NativeExecutionLeaseTransaction> completionLeaseTransaction;
  std::shared_ptr<const NativeOfferAdmission> admission;
  std::shared_ptr<const NativeAdapterRegistry> adapters;
  std::weak_ptr<NativeOperationRegistry> registry;
  std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
  std::shared_ptr<NativeIoCleanupState> ioCleanupState;
  std::condition_variable cleanupChanged;
  bool cleanupPending = false;
  NativeRequestOptions coreOptions;
  // Own one immutable inspection snapshot across ACK and targeted-probe
  // planning continuations; none of them needs another graph copy.
  std::shared_ptr<const NativeInspectedModel> inspected;
  std::optional<NativePlannedRequest> planned;
  std::shared_ptr<NativeConversationCoordinator> conversations;
  std::optional<NativeConversationTurn> conversationTurn;
  // Stored only after NativeConversationCoordinator::commitTurn returns.  It
  // is an opaque authenticated wire owned by the native coordinator; no
  // transcript or Provider state is copied into the handle.
  std::optional<std::string> conversationCheckpointWire;
  bool conversationCommitted = false;
  bool conversationTransactionActive = false;
  bool conversationCleanupDeferred = false;
  bool conversationCancelDeferred = false;
  bool coreActive = false;
  std::uint64_t exactReleaseAuthorizedAttempt = 0;
  mutable std::mutex mutex;
  std::string requestId;
  std::string publicRequestId;
  std::string applicationRequestId;
  std::string coreRequestId; // Per-attempt transport identity; public requestId remains stable.
  std::optional<NativeGenerationRecovery> recovery;
  DiRequestPhase phase = DiRequestPhase::New;
  std::uint64_t attempt = 1;
  std::chrono::steady_clock::time_point deadline{};
  std::chrono::steady_clock::time_point selectionProbeDeadline{};
  std::function<void()> cancelDeadline;
  std::function<void()> cancelBootstrapRetry;
  std::function<void()> cancelRecoveryRetry;
  std::function<void()> cancelProbeRefresh;
  std::shared_ptr<const std::map<std::string, NativeConversationRecoveryExpectationV1>> recoveryExpectations;
  std::map<std::string, NativeConversationStateReadyV2> recoveryReadyByRole;
  bool recoveryPending = false;
  bool recoveryActivated = false;
  std::uint64_t staleCallbacks = 0;    // late/duplicate terminal attempts: counted, never resurrecting
  NativeInferenceDiagnostics cancellationReceipt; // Protected by mutex.
  std::uint64_t deliveryOverflows = 0; // reliable stream publication failures (internal)
  std::uint64_t nextEventSequence = 0;

  /** One member's last accepted training progress sample. */
  struct TrainingProgressRole
  {
    std::uint64_t expiresAtMs = 0;
    std::uint64_t sequence = 0;
    std::uint64_t completed = 0;
    std::string phase;
    std::string failureBoundary;
  };

  /** Training progress consumed from authenticated Provider status. A status
   * message is an observation only; it never decides a commit. Guarded by
   * `mutex`. */
  struct TrainingProgress
  {
    /** Committed plan roles and their Provider identities. */
    std::map<std::string, std::string> providerByRole;
    /** Core's authoritative Selection digest per Provider, fixed on first sight. */
    std::map<std::string, std::string> selectionDigestByProvider;
    std::map<std::string, TrainingProgressRole> roles;
    /** Providers with one outstanding QuerySelectionStatus. */
    std::set<std::string> queriesInFlight;
    bool queriesDisabled = false;
  } trainingProgress;
  std::function<void()> cancelTrainingProgressRefresh;

  // Requester acceptance is process-local state, not a Provider commit or a
  // durable conversation checkpoint. Only the serial request worker accepts
  // events; the mutex also fences concurrent cancel/deadline transitions.
  std::vector<std::int64_t> acceptedTokenIds;
  std::string acceptedText;
  std::string acceptedTerminalHint = "NONE";
  std::string generationId;
  std::string samplingDigest;
  std::size_t maxGenerationTokens = 0;
  bool replacementStarted = false;
  std::size_t queuedStreamEvents = 0;

  bool acceptGenerationEvent(std::uint64_t sourceAttempt,
                             const std::vector<std::uint8_t>& payload)
  {
    const bool corePending = coreState && coreState->isPending();
    std::lock_guard<std::mutex> lock(mutex);
    if (!corePending || cancelled->load() ||
        phase == DiRequestPhase::Terminal || sourceAttempt != attempt) {
      ++staleCallbacks;
      return false;
    }
    if (recoveryPending && !recoveryActivated)
      throw NativeDiError("NATIVE_CONVERSATION_RECOVERY_NOT_ACTIVATED", "provider", "stream-accept",
                          "generation event preceded all-role recovery activation", requestId, attempt);
    const auto reject = [&](const char* message) {
      throw NativeDiError("StreamEventLineageMismatch", "provider", "stream-accept",
                          message, requestId, attempt);
    };
    // Bound allocation before JSON parsing; the transport applies its own
    // smaller per-event wire limit as well.
    if (payload.size() > (1U << 20)) reject("generation event exceeds wire bound");
    const auto event = nativeParseJson(std::string(payload.begin(), payload.end()));
    if (!event.is_object() || event.value("schema", std::string{}) != "GenerationTokenEventV1" ||
        !event.contains("tokenId") || !event.at("tokenId").is_number_integer() ||
        !event.contains("tokenEpoch") || !event.at("tokenEpoch").is_number_unsigned() ||
        !event.contains("textDelta") || !event.at("textDelta").is_string() ||
        !event.contains("finishHint") || !event.at("finishHint").is_string() ||
        !event.contains("acceptedPrefixDigest") || !event.at("acceptedPrefixDigest").is_string())
      reject("invalid generation event fields");
    const auto& tokenValue = event.at("tokenId");
    if ((tokenValue.is_number_unsigned() && tokenValue.get<std::uint64_t>() >
         static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) ||
        tokenValue.get<std::int64_t>() < 0)
      reject("invalid generation token ID");
    const auto token = tokenValue.get<std::int64_t>();
    const auto hint = event.at("finishHint").get<std::string>();
    if (acceptedTerminalHint != "NONE" || !maxGenerationTokens ||
        acceptedTokenIds.size() >= maxGenerationTokens ||
        event.at("tokenEpoch").get<std::uint64_t>() != acceptedTokenIds.size() + 1 ||
        (hint != "NONE" && hint != "EOS" && hint != "STOP_SEQUENCE" && hint != "MAX_TOKENS"))
      reject("generation epoch or terminal hint mismatch");
    // Legacy GenerationTokenEventV1 omits request/generation IDs; Core's
    // authenticated stream binding supplies them. If present, require equality.
    for (const auto& identity : {std::pair<const char*, std::string>{"requestId", coreRequestId},
                                 {"generationId", generationId}, {"samplingDigest", samplingDigest}}) {
      if (event.contains(identity.first) &&
          (!event.at(identity.first).is_string() || event.at(identity.first) != identity.second))
        reject("generation event identity mismatch");
    }
    auto tokens = acceptedTokenIds;
    tokens.push_back(token);
    std::string transcript;
    for (const auto id : tokens) {
      if (!transcript.empty()) transcript += ',';
      transcript += std::to_string(id);
    }
    if (event.at("acceptedPrefixDigest") != nativePlanningDigest(transcript))
      reject("generation token prefix digest mismatch");
    auto text = acceptedText + event.at("textDelta").get<std::string>();
    if (text.size() > (16U << 20)) reject("generation text exceeds output bound");
    // Prepare every allocation before committing any accepted state.
    // Advance the coordinator before publishing the process-local prefix.
    // If the turn was concurrently aborted/replaced, no half-accepted token
    // may remain in the requester operation.
    if (conversationTurn && conversations) {
      conversations->acceptTokenPrefix(*conversationTurn, tokens);
    }
    auto terminalHint = hint;
    acceptedTokenIds.swap(tokens);
    acceptedText.swap(text);
    acceptedTerminalHint.swap(terminalHint);
    logRuntimePhase(
      "di-cli", "tokenReceived", requestId, std::to_string(attempt),
      {{"executionRole", "requester"},
       {"conversationId", conversationTurn ? conversationTurn->parent.conversationId : "none"},
       {"contextEpoch", conversationTurn ?
          std::to_string(conversationTurn->parent.parentContextEpoch) : "none"},
       {"inferenceEpoch", std::to_string(attempt)},
       {"tokenIndex", std::to_string(acceptedTokenIds.size())}});
    return true;
  }

  bool validateGenerationFinal(std::uint64_t sourceAttempt,
                               const std::vector<std::uint8_t>& payload)
  {
    const bool corePending = coreState && coreState->isPending();
    std::lock_guard<std::mutex> lock(mutex);
    if (!corePending || cancelled->load() ||
        phase == DiRequestPhase::Terminal || sourceAttempt != attempt) {
      ++staleCallbacks;
      return false;
    }
    if (recoveryPending && !recoveryActivated)
      throw NativeDiError("NATIVE_CONVERSATION_RECOVERY_NOT_ACTIVATED", "provider", "stream-final",
                          "generation final preceded all-role recovery activation", requestId, attempt);
    if (payload.size() > (64U << 20))
      throw NativeDiError("StreamFinalMismatch", "provider", "stream-final",
                          "generation final exceeds wire bound", requestId, attempt);
    const auto value = nativeParseJson(std::string(payload.begin(), payload.end()));
    if (options.generation && options.generation->mode == "TOKEN_FINAL") {
      if (!matchesNativeGenerationResult(value, coreRequestId, *options.generation))
        throw NativeDiError("INVALID_GENERATION_RESULT", "provider", "response",
                            "final answer disagrees with the sealed generation", requestId, attempt);
      acceptedTokenIds = value.at("tokenIds").get<std::vector<std::int64_t>>();
      acceptedTerminalHint = value.at("finishHint").get<std::string>();
      return true;
    }
    bool tokensMatch = value.is_object() && value.contains("tokenIds") &&
      value.at("tokenIds").is_array() && value.at("tokenIds").size() == acceptedTokenIds.size();
    if (tokensMatch) {
      for (std::size_t i = 0; i < acceptedTokenIds.size(); ++i) {
        const auto& token = value.at("tokenIds").at(i);
        if (!token.is_number_integer() || token != acceptedTokenIds[i]) {
          tokensMatch = false;
          break;
        }
      }
    }
    if (!tokensMatch || acceptedTerminalHint == "NONE" ||
        value.value("schema", std::string{}) != "NDNSF-DI-FINAL-V1" ||
        !value.contains("text") || !value.at("text").is_string() || value.at("text") != acceptedText ||
        !value.contains("finishHint") || value.at("finishHint") != acceptedTerminalHint)
      throw NativeDiError("StreamFinalMismatch", "provider", "stream-final",
                          "final payload disagrees with accepted generation", requestId, attempt);
    for (const auto& identity : {std::pair<const char*, std::string>{"requestId", coreRequestId},
                                 {"generationId", generationId}}) {
      if (value.contains(identity.first) &&
          (!value.at(identity.first).is_string() || value.at(identity.first) != identity.second))
        throw NativeDiError("StreamFinalMismatch", "provider", "stream-final",
                            "generation final identity mismatch", requestId, attempt);
    }
    return true;
  }
};

void
logClientLifecyclePhase(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                        const char* phase)
{
  if (!operation || !phase || operation->requestId.empty()) return;
  std::string conversationId = "none";
  std::string contextEpoch = "none";
  std::uint64_t attempt = 1;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    attempt = operation->attempt;
    if (operation->conversationTurn) {
      conversationId = operation->conversationTurn->parent.conversationId;
      contextEpoch = std::to_string(operation->conversationTurn->successorContextEpoch);
    }
  }
  logRuntimePhase(
    "di-cli", phase, operation->requestId, std::to_string(attempt),
    {{"executionRole", "requester"},
     {"conversationId", conversationId},
     {"contextEpoch", contextEpoch},
     {"inferenceEpoch", std::to_string(attempt)}});
}

// The client must retain every pending operation until it reaches a terminal
// state, even when the caller drops its public handle.  A weak-only client
// index lets close() miss such an operation while an executor task still owns
// it, so the request can begin after the client has been closed.  The registry
// owns pending operations strongly and is referenced weakly by each operation;
// terminal completion removes the entry without retaining completed results.
struct NativeOperationRegistry
{
  std::mutex mutex;
  std::shared_ptr<const NativePreparedPlanningCandidate> lastLayout;
  std::unordered_map<NativeInferenceHandle::Operation*,
                     std::shared_ptr<NativeInferenceHandle::Operation>> pending;
};

namespace {

void
unregisterOperation(const std::shared_ptr<NativeInferenceHandle::Operation>& operation) noexcept
{
  if (auto registry = operation->registry.lock()) {
    std::lock_guard<std::mutex> lock(registry->mutex);
    registry->pending.erase(operation.get());
  }
}

NativeInferenceEvent
makeTerminalEvent(const NativeInferenceHandle::Operation& operation)
{
  NativeInferenceEvent event;
  event.requestId = operation.requestId;
  event.terminal = true;
  return event;
}

// ---------------------------------------------------------------------------
// Training progress consumption.
// ---------------------------------------------------------------------------

constexpr std::chrono::milliseconds NATIVE_TRAINING_PROGRESS_INTERVAL{1000};
constexpr int NATIVE_TRAINING_PROGRESS_QUERY_TIMEOUT_MS = 500;

std::uint64_t
nativeWallClockMs()
{
  const auto value = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  return value > 0 ? static_cast<std::uint64_t>(value) : 0;
}

/** Consume one authenticated status row of a training request. Runs on the
 * Face I/O thread. Every Provider, Selection, attempt, sequence and validity
 * binding is checked; a rejected or expired sample never moves a role
 * backwards and never decides a commit. */
void
consumeTrainingProgressStatus(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                              const ndn_service_framework::SelectionExecutionStatus& status,
                              std::uint64_t attempt)
{
  std::string coreRequestId;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (operation->cancelled->load() || operation->attempt != attempt ||
        operation->phase == DiRequestPhase::Terminal || !operation->planned)
      return;
    coreRequestId = operation->coreRequestId;
  }
  if (status.requestId.toUri() != coreRequestId)
    return;
  const auto provider = status.providerName.toUri();
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    auto& progress = operation->trainingProgress;
    const auto known = progress.selectionDigestByProvider.find(provider);
    if (known == progress.selectionDigestByProvider.end()) {
      // Only a Provider of the committed plan may contribute, and its Selection
      // digest is fixed on first sight.
      bool committed = false;
      for (const auto& [role, name] : progress.providerByRole) {
        if (name == provider) {
          committed = true;
          break;
        }
      }
      if (!committed || status.selectionDigest.empty())
        return;
      progress.selectionDigestByProvider.emplace(provider, status.selectionDigest);
    }
    else if (status.selectionDigest != known->second) {
      return;
    }
  }
  const auto nowMs = nativeWallClockMs();
  for (const auto& member : status.memberStatuses) {
    if (!member.providerName.equals(status.providerName) ||
        member.requestId.toUri() != coreRequestId ||
        member.selectionDigest != status.selectionDigest || member.attempt != attempt ||
        member.operation != "training" ||
        member.detailsSchema != NATIVE_TRAINING_PROGRESS_SCHEMA_V1 ||
        member.detailsPayload.empty() || member.expiresAtMs <= nowMs)
      continue;
    NativeJson details;
    try {
      details = nativeParseJson(std::string(member.detailsPayload.begin(),
                                            member.detailsPayload.end()));
    }
    catch (const std::exception&) {
      continue;
    }
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (operation->cancelled->load() || operation->attempt != attempt ||
        operation->phase == DiRequestPhase::Terminal || !operation->planned)
      return;
    const auto& core = operation->planned->sealed.core;
    const auto& plan = core.executionPlan.training;
    const auto& role = member.role;
    auto& progress = operation->trainingProgress;
    const auto owner = progress.providerByRole.find(role);
    const auto contract = core.roleContracts().find(role);
    if (!plan || owner == progress.providerByRole.end() || owner->second != provider ||
        contract == core.roleContracts().end() || !contract->second.trainingBinding ||
        !NativeTrainingProgressReport::matchesPlan(details, role, *plan) ||
        details.at("request_id") != coreRequestId ||
        details.at("plan_digest") != contract->second.trainingBinding->planDigest ||
        details.at("sequence") != member.sequence)
      continue;

    const auto completed = details.at("completed").get<std::uint64_t>();
    auto& entry = progress.roles[role];
    if (member.sequence <= entry.sequence || completed < entry.completed)
      continue;
    entry.expiresAtMs = member.expiresAtMs;
    entry.sequence = member.sequence;
    entry.completed = completed;
    entry.phase = details.at("phase").get<std::string>();
    entry.failureBoundary = details.at("failure_boundary").get<std::string>();
  }
}

/** Read the authenticated status snapshot and refresh every member that has no
 * valid sample, with at most one in-flight query per member. Runs on the Face
 * I/O thread. */
void
refreshTrainingProgress(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                        std::uint64_t attempt)
{
  std::string coreRequestId;
  std::string serviceName;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (operation->cancelled->load() || operation->attempt != attempt ||
        operation->phase == DiRequestPhase::Terminal || !operation->runtime)
      return;
    coreRequestId = operation->coreRequestId;
    serviceName = operation->runtime->contract.serviceName;
  }
  if (serviceName.empty())
    return;
  const auto statuses = operation->user->GetCollaborationStatusSnapshot(ndn::Name(coreRequestId));
  for (const auto& status : statuses)
    consumeTrainingProgressStatus(operation, status, attempt);

  std::vector<std::pair<std::string, std::string>> pending;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    auto& progress = operation->trainingProgress;
    if (progress.queriesDisabled || operation->cancelled->load())
      return;
    if (std::chrono::steady_clock::now() >= operation->deadline) {
      progress.queriesDisabled = true;
      return;
    }
    for (const auto& [role, provider] : progress.providerByRole) {
      if (progress.queriesInFlight.count(provider) != 0)
        continue;
      const auto digest = progress.selectionDigestByProvider.find(provider);
      if (digest == progress.selectionDigestByProvider.end() || digest->second.empty())
        continue;
      const auto entry = progress.roles.find(role);
      if (entry != progress.roles.end() && entry->second.expiresAtMs > nativeWallClockMs())
        continue;
      pending.emplace_back(provider, digest->second);
      progress.queriesInFlight.insert(provider);
    }
  }
  for (const auto& [provider, digest] : pending) {
    const auto weak = std::weak_ptr<NativeInferenceHandle::Operation>(operation);
    try {
      operation->user->QuerySelectionStatus(
        ndn::Name(provider), ndn::Name(serviceName), digest,
        [weak, attempt, provider] (const ndn_service_framework::SelectionExecutionStatus& status) {
          const auto current = weak.lock();
          if (!current)
            return;
          {
            std::lock_guard<std::mutex> lock(current->mutex);
            current->trainingProgress.queriesInFlight.erase(provider);
          }
          consumeTrainingProgressStatus(current, status, attempt);
        },
        [weak, provider] (const ndn::Name&) {
          if (const auto current = weak.lock()) {
            std::lock_guard<std::mutex> lock(current->mutex);
            current->trainingProgress.queriesInFlight.erase(provider);
          }
        },
        NATIVE_TRAINING_PROGRESS_QUERY_TIMEOUT_MS);
    }
    catch (const std::exception&) {
      std::lock_guard<std::mutex> lock(operation->mutex);
      operation->trainingProgress.queriesInFlight.erase(provider);
    }
  }
}

/** Schedule the next bounded training progress refresh. The refresh stops at
 * the request deadline, at a terminal transition and after cancellation, so no
 * query outlives its request. */
void
scheduleTrainingProgressRefresh(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                                std::uint64_t attempt) noexcept
{
  try {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (!operation->options.training || operation->cancelled->load() ||
        operation->attempt != attempt || operation->phase != DiRequestPhase::Committed ||
        operation->trainingProgress.queriesDisabled || !operation->planned)
      return;
    auto& progress = operation->trainingProgress;
    if (progress.providerByRole.empty()) {
      progress.providerByRole = operation->planned->sealed.core.assignment.providerByRole;
    }
    if (progress.providerByRole.empty())
      return;
    const auto due = std::min(operation->deadline,
                              std::chrono::steady_clock::now() + NATIVE_TRAINING_PROGRESS_INTERVAL);
    if (due >= operation->deadline)
      return;
    auto ticket = operation->operationRuntime->acquire();
    const auto weak = std::weak_ptr<NativeInferenceHandle::Operation>(operation);
    operation->cancelTrainingProgressRefresh = operation->operationRuntime->scheduleAt(
      ticket, due, [weak, attempt] {
        const auto current = weak.lock();
        if (!current)
          return;
        {
          std::lock_guard<std::mutex> guard(current->mutex);
          current->cancelTrainingProgressRefresh = {};
          if (current->cancelled->load() || current->attempt != attempt ||
              current->phase != DiRequestPhase::Committed)
            return;
        }
        try {
          current->user->postToIo([current, attempt] {
            refreshTrainingProgress(current, attempt);
          });
        }
        catch (const std::exception&) {
          return;
        }
        scheduleTrainingProgressRefresh(current, attempt);
      });
  }
  catch (const std::exception&) {
    // A stopping scheduler cannot invalidate an already committed request.
  }
}

/** Overlay the last accepted training progress on the request lifecycle
 * snapshot. A status message never decides a terminal phase. */
void
applyTrainingProgress(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                      RequestProgress& snapshot)
{
  std::lock_guard<std::mutex> lock(operation->mutex);
  if (!operation->options.training || !operation->planned)
    return;
  const auto& plan = operation->planned->sealed.core.executionPlan.training;
  if (!plan)
    return;
  snapshot.total = plan->totalSteps();
  if (snapshot.phase == RequestPhase::SUCCEEDED) {
    snapshot.completed = snapshot.total;
    return;
  }
  // Only the coordinator can report an all-member Applied boundary. Keep
  // sequence numbers after expiry to reject stale observations.
  const auto& roles = operation->trainingProgress.roles;
  const auto found = roles.find(plan->coordinatorRole());
  if (found == roles.end() || found->second.expiresAtMs <= nativeWallClockMs())
    return;
  const auto& progress = found->second;
  snapshot.completed = progress.completed;
  if (snapshot.phase == RequestPhase::FAILED || snapshot.phase == RequestPhase::CANCELLED)
    return;
  if (progress.phase != "start" && snapshot.phase == RequestPhase::AWAITING_EXECUTION)
    snapshot.phase = RequestPhase::EXECUTING;
  if (progress.phase == "failed" && snapshot.failureCode.empty()) {
    snapshot.failureCode = "NATIVE_TRAINING_MEMBER_FAILED";
    snapshot.failureBoundary = progress.failureBoundary;
  }
}

/** Request lifecycle snapshot without any training overlay. */
RequestProgress
lifecycleProgress(const std::shared_ptr<NativeInferenceHandle::Operation>& operation);

void
publishEvent(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
             NativeInferenceEvent event, bool requirePending = false);

// Single-terminal gate (M02/CD-007): an operation leaves Pending at most
// once.  Every later terminal attempt — a duplicate cancel, a late dispatch,
// a Core callback landing after the terminal — is counted as stale and
// consumed; it can never resurrect or replace the recorded outcome.  Callers
// must not hold the operation lock.
using RecoveryExpectations =
  std::shared_ptr<const std::map<std::string, NativeConversationRecoveryExpectationV1>>;

// Runs on the Core Face before its request keys are erased. This is best effort,
// not a remote acknowledgment; the Provider's original deadline still fences work.
void publishRecoveryCancellation(const std::shared_ptr<ndn_service_framework::ServiceUser>& user,
                                 const RecoveryExpectations& expectations) noexcept
{
  if (!user || !expectations) return;
  for (const auto& item : *expectations) {
    try {
      const auto& projection = item.second.projection;
      if (!projection.conversationStateReference || !projection.conversationTurnBinding ||
          !projection.protectedKvRestore) continue;
      NativeConversationRecoveryCancelV1 cancel;
      cancel.requestId = projection.requestId; cancel.attemptEpoch = projection.attempt;
      cancel.generationId = projection.generationContract.generationId;
      cancel.planDigest = projection.planDigest; cancel.parent = *projection.conversationStateReference;
      cancel.providerIdentity = projection.provider; cancel.providerBootId = item.second.admittedBootEpoch;
      cancel.parent.expiresAtMs = std::min({cancel.parent.expiresAtMs, projection.deadlineMs,
        projection.protectedKvRestore->at("expiresAtMs").get<std::uint64_t>(),
        projection.conversationTurnBinding->retentionDeadlineMs});
      const auto now = static_cast<std::uint64_t>(std::max<std::int64_t>(0,
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count()));
      nativeValidateConversationRecoveryCancelV1(cancel, projection, item.second.admittedBootEpoch, now);
      const auto wire = nativeConversationCanonicalJson(nativeConversationRecoveryCancelV1ToJson(cancel));
      user->publishCollaborationData(ndn::Name(projection.provider), ndn::Name(projection.requestId),
        kConversationStateScope, ndn::Name("/ndnsf-di/conversation/recovery-cancel"),
        ndn::Buffer(wire.begin(), wire.end()));
    }
    catch (...) {
      // A failed role send must not prevent other sends or terminal cleanup.
    }
  }
}

using NativeCancellationTargets =
  std::map<std::string, std::pair<ndn::Name, detail::NativeCancellationBinding>>;

void
awaitNativeCancellation(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                        const NativeCancellationTargets& targets, bool fenceBeforeRemote)
{
  std::set<std::string> fenced;
  std::set<std::string> drained;
  const auto id = ndn::Name(targets.begin()->second.second.requestId);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  // Initial publication is serialized after any in-flight Core commit on its Face.
  operation->user->postToIo([user = operation->user, targets, id, fenceBeforeRemote] {
    if (fenceBeforeRemote)
      user->CancelCollaboration(id, detail::NATIVE_CANCELLATION_SCOPE);
    for (const auto& item : targets) {
      try {
        const auto wire = detail::nativeCancellationWire(item.second.second, "cancel");
        user->publishCollaborationData(item.second.first, id, detail::NATIVE_CANCELLATION_SCOPE,
          ndn::Name(detail::NATIVE_CANCELLATION_TOPIC), ndn::Buffer(wire.begin(), wire.end()));
      }
      catch (...) { /* Missing confirmation remains visible in the receipt. */ }
    }
  });
  std::size_t inspected = 0;
  while (drained.size() != targets.size() && std::chrono::steady_clock::now() < deadline) {
    const auto records = operation->user->waitForVerifiedCollaborationData(id,
      detail::NATIVE_CANCELLATION_SCOPE, ndn::Name(detail::NATIVE_CANCELLATION_PROOF_TOPIC),
      1, 50, true);
    inspected += records.size();
    if (inspected > 64 * targets.size()) break;
    for (const auto& record : records) {
      const auto expected = targets.find(record.producerRole);
      if (expected == targets.end() || record.producer != expected->second.first ||
          record.requestId != id || record.keyScope != detail::NATIVE_CANCELLATION_SCOPE ||
          record.topic != ndn::Name(detail::NATIVE_CANCELLATION_PROOF_TOPIC))
        continue;
      const auto phase = detail::nativeCancellationPhase(
        std::string(record.payload.begin(), record.payload.end()), expected->second.second);
      if (phase == "fenced") fenced.insert(expected->first);
      else if (phase == "drained") drained.insert(expected->first);
    }
    std::lock_guard<std::mutex> lock(operation->mutex);
    operation->cancellationReceipt.cancellationFencedRoles = fenced.size();
    operation->cancellationReceipt.cancellationDrainedRoles = drained.size();
  }
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    operation->cancellationReceipt.cancellationUnconfirmed = drained.size() != targets.size();
  }
  std::ostringstream receipt;
  receipt << "NDNSF_DI_NATIVE_CANCELLATION_RECEIPT requestId=" << id.toUri()
          << " expected=" << targets.size() << " fenced=" << fenced.size()
          << " drained=" << drained.size();
  logRuntimeEvidence(receipt.str());
}

bool
markTerminal(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
             NativeRequestStatus terminal,
             std::shared_ptr<NativeDiError> error = nullptr,
             NativeInferenceResult* result = nullptr,
             std::uint64_t expectedAttempt = 0,
             bool inlineCoreCleanup = false)
{
  std::function<void()> cancelDeadline;
  std::function<void()> cancelBootstrapRetry;
  bool cancelCore = false;
  std::function<void()> cancelRecoveryRetry;
  std::function<void()> cancelProbeRefresh;
  std::function<void()> cancelTrainingProgressRefresh;
  RecoveryExpectations cancelledRecovery;
  NativeCancellationTargets cancellationTargets;
  bool fenceBeforeRemote = false;
  std::vector<std::string> releaseScopes;
  std::shared_ptr<NativeConversationCoordinator> conversations;
  std::optional<NativeConversationTurn> conversationTurn;
  bool conversationCommitted = false;
  bool deferConversationCleanup = false;
  std::function<void()> conversationTerminal;
  std::uint64_t terminalAttempt = 0;
  bool won = false;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (operation->cancelled->load() ||
        (expectedAttempt && operation->attempt != expectedAttempt)) {
      ++operation->staleCallbacks;
      return false;
    }
    // Once the coordinator's durable commit gate has published the
    // checkpoint, that decision wins over a concurrent cancel/deadline or
    // late failure callback.  The stream-final worker still owns the
    // succeeding terminal transition; refusing the competing terminal here
    // prevents a committed parent from being reported as an ordinary failed
    // or cancelled handle.
    if (operation->conversationCommitted && terminal != NativeRequestStatus::Succeeded) {
      ++operation->staleCallbacks;
      return false;
    }
    if (!operation->coreState ||
        (terminal == NativeRequestStatus::Succeeded && !result)) {
      ++operation->staleCallbacks;
      return false;
    }
    if (terminal == NativeRequestStatus::Succeeded && expectedAttempt &&
        !operation->options.stream && std::chrono::steady_clock::now() >= operation->deadline) {
      terminal = NativeRequestStatus::Failed;
      error = std::make_shared<NativeDiError>("NATIVE_REQUEST_TIMEOUT", "local", "response",
        "request expired before result commit", operation->requestId, expectedAttempt);
    }
    if (!error && terminal != NativeRequestStatus::Succeeded)
      error = std::make_shared<NativeDiError>(
        terminal == NativeRequestStatus::Cancelled ? "CANCELLED" : "NATIVE_REQUEST_FAILED",
        "runtime", "request",
        terminal == NativeRequestStatus::Cancelled ? "native request was cancelled" :
          "native request failed",
        operation->requestId, operation->attempt);
    // Claim the DI terminal transition before releasing this mutex, so a
    // concurrent cancel/deadline cannot enter Core and a synchronous test
    // submit hook cannot re-enter markTerminal while the lock is held.
    operation->cancelled->store(true);
    cancelCore = operation->coreActive;
    conversations = operation->conversations;
    conversationTurn = operation->conversationTurn;
    terminalAttempt = operation->attempt;
    conversationCommitted = operation->conversationCommitted;
    if (terminal != NativeRequestStatus::Succeeded && !conversationCommitted)
      cancelledRecovery = operation->recoveryExpectations;
    if (operation->options.conversation && operation->options.conversation->onTerminal)
      conversationTerminal = operation->options.conversation->onTerminal;
    deferConversationCleanup = operation->conversationTransactionActive;
    if (deferConversationCleanup) {
      if (inlineCoreCleanup) {
        // The Runtime Face is already in its failure boundary.  Do not leave
        // a deferred conversation cleanup queued behind the callback that
        // just failed; the inline path below owns it and the guard will see
        // both deferred flags cleared when it later unwinds.
        operation->conversationCleanupDeferred = false;
        operation->conversationCancelDeferred = false;
        deferConversationCleanup = false;
      }
      else {
        operation->conversationCleanupDeferred = true;
        if (cancelCore) operation->conversationCancelDeferred = true;
      }
    }
    if (operation->planned) {
      if (terminal == NativeRequestStatus::Succeeded && operation->planned->adaptiveLayout) {
        if (auto registry = operation->registry.lock())
          std::atomic_store(&registry->lastLayout, operation->planned->adaptiveLayout);
      }
      for (const auto& scope : operation->planned->corePlan.keyScopes) releaseScopes.push_back(scope.name);
      if (terminal == NativeRequestStatus::Cancelled && !operation->conversationTurn &&
          std::find(releaseScopes.begin(), releaseScopes.end(), detail::NATIVE_CANCELLATION_SCOPE) !=
            releaseScopes.end()) {
        fenceBeforeRemote = std::find(releaseScopes.begin(), releaseScopes.end(),
                                      detail::NATIVE_EXACT_RETENTION_SCOPE) != releaseScopes.end();
        for (const auto& item : operation->planned->sealed.core.assignment.providerByRole) {
          cancellationTargets.emplace(item.first, std::make_pair(ndn::Name(item.second),
            detail::NativeCancellationBinding{operation->coreRequestId, operation->attempt,
              item.first, operation->planned->sealed.planDigest}));
        }
      }
    }
    if (terminal == NativeRequestStatus::Cancelled) {
      operation->cancellationReceipt.cancellationRequested = true;
      operation->cancellationReceipt.cancellationExpectedRoles = cancellationTargets.size();
      operation->cancellationReceipt.cancellationUnconfirmed = true;
    }
    operation->cleanupPending = cancelCore && !deferConversationCleanup;
    operation->phase = DiRequestPhase::Terminal;
    cancelDeadline = std::move(operation->cancelDeadline);
    cancelBootstrapRetry = std::move(operation->cancelBootstrapRetry);
    cancelRecoveryRetry = std::move(operation->cancelRecoveryRetry);
    cancelProbeRefresh = std::move(operation->cancelProbeRefresh);
    cancelTrainingProgressRefresh = std::move(operation->cancelTrainingProgressRefresh);
    // No status query may outlive its request: a cancelled or terminal
    // training request leaves no dangling query behind.
    operation->trainingProgress.queriesDisabled = true;
    operation->trainingProgress.queriesInFlight.clear();
  }
  // A result waiter may drop both the model and its client as soon as it sees
  // the terminal event. Runtime holds clients weakly. Keep the Face serving
  // outstanding decisions until the cancellation callback settles.
  const auto cleanupState = operation->ioCleanupState;
  std::shared_ptr<void> cleanupLease;
  if (cancelCore && !deferConversationCleanup && cleanupState) {
    cleanupState->pending.fetch_add(1, std::memory_order_acq_rel);
    if (cleanupState->acquireCleanup && terminal != NativeRequestStatus::Succeeded) {
      try { cleanupLease = cleanupState->acquireCleanup(); }
      catch (...) {
        // Runtime may already be draining this client under its close fence.
      }
    }
  }
  // Conversation rollback is part of the internal terminal transition. It
  // must finish before either the event reader or result waiter can observe a
  // terminal request; otherwise a caller can submit the next turn while the
  // coordinator still owns the previous transaction.
  if (conversations && conversationTurn && !conversationCommitted) {
    try {
      const NativeDiError cancelledError(
        terminal == NativeRequestStatus::Cancelled ? "CANCELLED" : "NATIVE_REQUEST_FAILED",
        "conversation", "terminal", "native conversation turn terminated",
        operation->requestId, conversationTurn->attempt);
      conversations->abortTurn(*conversationTurn, cancelledError);
    }
    catch (...) {
      // Preserve the terminal request outcome. The lifecycle hook below is
      // still best-effort; close/drain remains the owner of any failed retry.
    }
  }
  if (conversationTerminal) {
    try { conversationTerminal(); }
    catch (...) {}
    if (terminal == NativeRequestStatus::Succeeded && conversationTurn) {
      logRuntimePhase(
        "di-cli", "turnReady", operation->requestId,
        std::to_string(conversationTurn->attempt),
        {{"executionRole", "requester"},
         {"conversationId", conversationTurn->parent.conversationId},
         {"inferenceEpoch", std::to_string(conversationTurn->attempt)},
         {"contextEpoch", std::to_string(conversationTurn->successorContextEpoch)}});
    }
  }
  {
    const auto contextEpoch = conversationTurn
      ? (terminal == NativeRequestStatus::Succeeded
          ? std::to_string(conversationTurn->successorContextEpoch)
          : std::to_string(conversationTurn->parent.parentContextEpoch))
      : std::string("none");
    logRuntimePhase(
      "di-cli", "terminal", operation->requestId,
      std::to_string(terminalAttempt),
      {{"executionRole", "requester"},
       {"conversationId", conversationTurn
          ? conversationTurn->parent.conversationId : std::string("none")},
       {"inferenceEpoch", std::to_string(terminalAttempt)},
       {"contextEpoch", contextEpoch}});
  }
  // Seal Core's bounded inventory before either result readers or event
  // observers can serialize the request statistics. Recovery shares this
  // owner; later cleanup and late packets are outside the terminal inventory.
  if (operation->controlStatistics && operation->options.workStatistics) {
    const auto inventory = operation->controlStatistics->seal();
    (void)detail::mergeControlByteInventory(*operation->options.workStatistics, inventory,
                                          detail::ControlInventoryScope::MAIN);
  }
  // Publish the terminal frame before completing the Core state. Core wakes a
  // pending reader during complete/fail; publishing first prevents an EOF
  // callback from racing ahead of the terminal observation. Event history or
  // observer bookkeeping is best-effort at this boundary: an allocation or
  // copy exception must never strand the operation before Core owns a result.
  try {
    publishEvent(operation, makeTerminalEvent(*operation));
  }
  catch (...) {
    {
      std::lock_guard<std::mutex> lock(operation->mutex);
      ++operation->deliveryOverflows;
    }
    // The reliable stream is an observation channel.  A terminal frame
    // allocation/insertion failure must make that channel explicitly gapped,
    // while Core still owns the authoritative business result/status below.
    operation->coreState->failReader(
      ndn_service_framework::OperationErrorCode::EventGap,
      "terminal event delivery failed");
  }
  // Core callbacks are dispatched after the DI lock is released.  Production
  // runtimes are asynchronous, but test ports may invoke a submit hook inline;
  // the lock-free boundary is required for both modes.
  try {
    if (terminal == NativeRequestStatus::Succeeded)
      won = operation->coreState->complete(std::move(*result));
    else
      won = operation->coreState->fail(std::make_exception_ptr(*error));
  }
  catch (...) {
    // A throwing completion still has one terminal Core outcome. Preserve
    // the exception as the failure delivered to waiters.
    try { won = operation->coreState->fail(std::current_exception()); }
    catch (...) { won = false; }
  }
  if (!won) {
    if (cancelCore && !deferConversationCleanup)
      notifyIoCleanupSettled(cleanupState);
    std::lock_guard<std::mutex> lock(operation->mutex);
    ++operation->staleCallbacks;
    return false;
  }
  unregisterOperation(operation);
  if (cancelDeadline) cancelDeadline();
  if (cancelBootstrapRetry) cancelBootstrapRetry();
  if (cancelRecoveryRetry) cancelRecoveryRetry();
  if (cancelProbeRefresh) cancelProbeRefresh();
  if (cancelTrainingProgressRefresh) cancelTrainingProgressRefresh();
  if (cancelCore && !deferConversationCleanup) {
    const auto user = operation->user;
    const auto id = ndn::Name(operation->coreRequestId);
    const auto operationRuntime = operation->operationRuntime;
    const auto settle = [operation, cleanupState, operationRuntime, cleanupLease] {
      notifyIoCleanupSettled(cleanupState);
      if (operationRuntime)
        operationRuntime->notifyWaiters();
      {
        std::lock_guard lock(operation->mutex);
        operation->cleanupPending = false;
      }
      operation->cleanupChanged.notify_all();
    };
    auto cleanup = [user, id, scopes = std::move(releaseScopes), cancelledRecovery, settle] {
      bool pendingReleases = false;
      try {
        publishRecoveryCancellation(user, cancelledRecovery);
        pendingReleases = user->cancelAndDrainOffers(id, settle);
        // A conversation commit may still need the request-scope key for
        // ROLLBACK/FINALIZE. The transaction owner clears it after its callback
        // leaves the coordinator; ordinary terminal paths clear immediately.
        for (const auto& scope : scopes)
          user->clearVerifiedCollaborationData(id, scope);
      }
      catch (...) {
        // Terminal delivery already won.  Keep the cleanup ticket until this
        // task has finished so Runtime cannot mistake a throwing cleanup for
        // an empty Face queue.
      }
      if (!pendingReleases) settle();
    };
    if (!cancellationTargets.empty() && !inlineCoreCleanup && operationRuntime) {
      try {
        auto ticket = operationRuntime->acquire();
        operationRuntime->post(ticket,
          [operation, targets = std::move(cancellationTargets), cleanup, settle,
           fenceBeforeRemote] {
            try { awaitNativeCancellation(operation, targets, fenceBeforeRemote); }
            catch (...) {
              std::lock_guard<std::mutex> lock(operation->mutex);
              operation->cancellationReceipt.cancellationUnconfirmed = true;
            }
            try { operation->user->postToIo(cleanup); }
            catch (...) { settle(); }
          });
        return true;
      }
      catch (...) {
        // Runtime close must not strand the original Face cleanup or invent
        // a remote receipt. The local terminal has already been delivered.
        std::lock_guard<std::mutex> lock(operation->mutex);
        operation->cancellationReceipt.cancellationUnconfirmed = true;
      }
    }
    if (inlineCoreCleanup && user->isOnIoThread()) {
      cleanup();
    }
    else {
      try {
        user->postToIo(std::move(cleanup));
      }
      catch (...) {
        settle();
        throw;
      }
    }
  }
  return true;
}

void
settleExecutionLeases(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation, std::uint64_t attempt)
{
  std::shared_ptr<NativeExecutionLeaseTransaction> transaction;
  NativeRequestControl control;
  {
    std::lock_guard lock(operation->mutex);
    if (operation->cancelled->load() || operation->attempt != attempt)
      return;
    transaction = std::move(operation->completionLeaseTransaction);
    control = {operation->coreRequestId, attempt, operation->deadline,
               [flag = operation->cancelled] { return flag->load(); }, {}, operation->publicRequestId};
  }
  if (transaction) {
    const bool confirmed = transaction->confirmDrainAndReleasePermit(control);
    std::lock_guard lock(operation->mutex);
    if (!operation->cancelled->load() && operation->attempt == attempt)
      operation->cancellationReceipt.leaseDrainConfirmed = confirmed;
  }
}

// Bounded observer delivery (M09/CD-007): appends one non-secret event to the
// operation queue, then drains pending events to every registered observer
// from its own cursor.  Cursors advance before the callbacks run, so a
// throwing observer never receives a replay and never changes the request
// outcome; observer exceptions are isolated.
void
publishEvent(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
             NativeInferenceEvent event, bool requirePending)
{
  if (!operation->coreState)
    return;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (event.sequence == 0)
      event.sequence = ++operation->nextEventSequence;
  }
  const auto bytes = event.payload.size() + event.requestId.size() + 1;
  bool admitted = !requirePending;
  const bool published = requirePending
    ? operation->coreState->publishIf(
        std::move(event), bytes, [operation, &admitted] {
          std::lock_guard<std::mutex> lock(operation->mutex);
          if (operation->cancelled->load() || operation->phase == DiRequestPhase::Terminal)
            return false;
          admitted = true;
          return true;
        })
    : operation->coreState->publishTerminal(std::move(event), bytes);
  if (requirePending && !admitted) {
    std::lock_guard<std::mutex> lock(operation->mutex);
    ++operation->staleCallbacks;
    return;
  }
  if (!published) {
    std::lock_guard<std::mutex> lock(operation->mutex);
    ++operation->deliveryOverflows;
  }
}

void
failOperation(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
              NativeDiError error, std::uint64_t expectedAttempt = 0)
{
  if (!markTerminal(operation, NativeRequestStatus::Failed,
                    std::make_shared<NativeDiError>(std::move(error)), nullptr, expectedAttempt)) {
    return;
  }
}

void
cancelOperation(const std::shared_ptr<NativeInferenceHandle::Operation>& operation)
{
  if (!markTerminal(operation, NativeRequestStatus::Cancelled)) {
    return;
  }
}

void enqueueOperation(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                      std::function<void()> work, const std::string& boundary,
                      std::uint64_t expectedAttempt = 0,
                      std::shared_ptr<ndn_service_framework::OperationRuntime> worker = nullptr)
{
  try {
    // The main client must not drain while an isolated planning task is active.
    using Ticket = ndn_service_framework::OperationRuntime::WorkTicket;
    std::shared_ptr<Ticket> hold;
    if (worker)
      hold = std::make_shared<Ticket>(operation->operationRuntime->acquire());
    else
      worker = operation->operationRuntime;
    auto ticket = worker->acquire();
    worker->post(ticket, [operation, work = std::move(work), boundary, hold, expectedAttempt] {
      if (operation->cancelled->load()) return;
      try { work(); }
      catch (const NativeDiError& error) { failOperation(operation, error, expectedAttempt); }
      catch (const std::exception& error) {
        failOperation(operation, NativeDiError("NATIVE_REQUEST_STAGE_FAILED", "runtime", boundary,
          std::string("native request stage failed at ") + boundary + ": " + error.what(),
          operation->requestId, expectedAttempt ? expectedAttempt : operation->attempt),
          expectedAttempt);
      }
      catch (...) {
        failOperation(operation, NativeDiError("NATIVE_REQUEST_STAGE_FAILED", "runtime", boundary,
          "native request stage failed", operation->requestId,
          expectedAttempt ? expectedAttempt : operation->attempt), expectedAttempt);
      }
    });
  }
  catch (const std::exception&) {
    if (!operation->cancelled->load()) failOperation(operation, NativeDiError(
      "NATIVE_REQUEST_DISPATCH_FAILED", "local", boundary, "request worker is unavailable",
      operation->requestId, expectedAttempt ? expectedAttempt : operation->attempt),
      expectedAttempt);
  }
}

struct ExactRetentionSettlement
{
  NativeCancellationTargets targets;
  std::string terminalRole;
  std::set<std::string> observed;
  std::size_t inspected = 0;
  bool releasing = false;
};

void
pollExactRetention(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                   const std::shared_ptr<ExactRetentionSettlement>& settlement,
                   std::uint64_t attempt)
{
  const auto* scope = detail::NATIVE_EXACT_RETENTION_SCOPE;
  const auto requestId = ndn::Name(settlement->targets.begin()->second.second.requestId);
  const ndn::Name topic(settlement->releasing ? detail::NATIVE_EXACT_RETENTION_RELEASED
                                             : detail::NATIVE_EXACT_RETENTION_READY);
  {
    std::lock_guard lock(operation->mutex);
    if (operation->cancelled->load() || operation->attempt != attempt ||
        operation->phase != DiRequestPhase::Committed)
      return;
  }
  if (std::chrono::steady_clock::now() >= operation->deadline)
    throw std::runtime_error("DI_EXACT_RETENTION_PROOF_TIMEOUT");
  const auto records = operation->user->waitForVerifiedCollaborationData(
    requestId, scope, topic, 1, 20, true);
  settlement->inspected += records.size();
  if (settlement->inspected > 8 * settlement->targets.size())
    throw std::runtime_error("DI_EXACT_RETENTION_PROOF_BACKLOG");
  for (const auto& record : records) {
    const auto target = settlement->targets.find(record.producerRole);
    if (target == settlement->targets.end() || record.producer != target->second.first ||
        record.requestId != requestId || record.keyScope != scope || record.topic != topic ||
        (settlement->releasing && record.producerRole == settlement->terminalRole) ||
        detail::nativeCancellationPhase(std::string(record.payload.begin(), record.payload.end()),
          target->second.second, scope) != (settlement->releasing ? "released" : "ready"))
      throw std::runtime_error("DI_EXACT_RETENTION_PROOF_BINDING");
    settlement->observed.insert(record.producerRole);
  }

  auto scheduleNext = [&] {
    auto ticket = operation->operationRuntime->acquire();
    auto weak = std::weak_ptr<NativeInferenceHandle::Operation>(operation);
    operation->operationRuntime->scheduleAt(ticket,
      std::min(operation->deadline,
               std::chrono::steady_clock::now() + std::chrono::milliseconds(75)),
      [weak, settlement, attempt] {
        if (const auto current = weak.lock()) {
          if (current->cancelled->load()) return;
          enqueueOperation(current, [current, settlement, attempt] {
            pollExactRetention(current, settlement, attempt);
          }, "exact-retention");
        }
      });
  };
  const auto needed = settlement->targets.size() - (settlement->releasing ? 1 : 0);
  if (settlement->observed.size() != needed) {
    scheduleNext();
    return;
  }

  const bool authorizeTerminal = settlement->releasing;
  operation->user->postToIo([operation, settlement, requestId, attempt, authorizeTerminal] {
    try {
      {
        std::lock_guard lock(operation->mutex);
        if (operation->cancelled->load() || operation->attempt != attempt ||
            operation->phase != DiRequestPhase::Committed)
          return;
      }
      if (std::chrono::steady_clock::now() >= operation->deadline)
        throw std::runtime_error("DI_EXACT_RETENTION_PROOF_TIMEOUT");
      const auto* scope = detail::NATIVE_EXACT_RETENTION_SCOPE;
      for (const auto& [role, target] : settlement->targets) {
        if ((role == settlement->terminalRole) != authorizeTerminal) continue;
        const auto wire = detail::nativeCancellationWire(target.second, "release", scope);
        if (!operation->user->publishCollaborationData(target.first, requestId, scope,
              ndn::Name(detail::NATIVE_EXACT_RETENTION_CONTROL),
              ndn::Buffer(wire.begin(), wire.end())))
          throw std::runtime_error("DI_EXACT_RETENTION_CONTROL_PUBLICATION_FAILED");
      }
      if (authorizeTerminal) {
        std::lock_guard lock(operation->mutex);
        operation->exactReleaseAuthorizedAttempt = attempt;
      }
    }
    catch (const std::exception& error) {
      failOperation(operation, NativeDiError("DI_EXACT_RETENTION_CONTROL_FAILED", "runtime",
        "exact-retention", error.what(), operation->requestId, attempt), attempt);
    }
  });
  if (!authorizeTerminal) {
    settlement->releasing = true;
    settlement->observed.clear();
    scheduleNext();
  }
}

void pollConversationRecovery(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
  std::uint64_t sourceAttempt)
{
  try {
    using Expectations = std::map<std::string, NativeConversationRecoveryExpectationV1>;
    std::shared_ptr<const Expectations> expected;
    std::string coreRequest;
    {
      std::lock_guard<std::mutex> lock(operation->mutex);
      if (operation->cancelled->load() || operation->attempt != sourceAttempt ||
          operation->phase != DiRequestPhase::Committed || !operation->recoveryPending ||
          operation->recoveryActivated)
        return;
      expected = operation->recoveryExpectations;
      coreRequest = operation->coreRequestId;
    }
    if (!operation->coreState || !operation->coreState->isPending()) return;
    if (std::chrono::steady_clock::now() >= operation->deadline)
      throw NativeDiError("NATIVE_REQUEST_TIMEOUT", "conversation", "recovery-ready",
        "all-role recovery readiness exceeded the original deadline", operation->requestId, sourceAttempt);
    if (!expected || expected->empty())
      throw std::runtime_error("recovery barrier has no immutable selected-role expectations");
    const ndn::Name readyTopic("/ndnsf-di/conversation/ready");
    const auto records = operation->user->waitForVerifiedCollaborationData(
      ndn::Name(coreRequest), kConversationStateScope, readyTopic, 1, 20, true);
    const auto nowMs = static_cast<std::uint64_t>(std::max<std::int64_t>(0,
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()));
    std::map<std::string, NativeConversationStateReadyV2> observed;
    for (const auto& record : records) {
      const auto role = expected->find(record.producerRole);
      if (record.requestId != ndn::Name(coreRequest) || record.keyScope != kConversationStateScope ||
          record.topic != readyTopic || role == expected->end())
        throw std::runtime_error("recovery READY transport or selected-role binding mismatch");
      auto ready = nativeConversationStateReadyV2FromJson(
        std::string(record.payload.begin(), record.payload.end()));
      nativeValidateConversationStateReadyV2(ready, role->second.projection,
        role->second.admittedBootEpoch, record.producer.toUri(), record.producerRole, nowMs);
      const auto [found, inserted] = observed.emplace(record.producerRole, ready);
      if (!inserted && found->second.readyDigest != ready.readyDigest)
        throw std::runtime_error("conflicting recovery READY for one selected role");
    }
    {
      std::lock_guard<std::mutex> lock(operation->mutex);
      if (operation->cancelled->load() || operation->attempt != sourceAttempt ||
          operation->phase != DiRequestPhase::Committed || operation->recoveryExpectations != expected)
        return;
      for (const auto& [role, ready] : observed) {
        const auto [found, inserted] = operation->recoveryReadyByRole.emplace(role, ready);
        if (!inserted && found->second.readyDigest != ready.readyDigest)
          throw std::runtime_error("conflicting recovery READY across poll rounds");
      }
      observed = operation->recoveryReadyByRole;
    }
    if (observed.size() != expected->size()) {
      auto ticket = operation->operationRuntime->acquire();
      const auto weak = std::weak_ptr<NativeInferenceHandle::Operation>(operation);
      auto cancelRetry = operation->operationRuntime->scheduleAt(ticket,
        std::min(operation->deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(20)),
        [weak, sourceAttempt] {
          if (const auto current = weak.lock()) {
            {
              std::lock_guard<std::mutex> lock(current->mutex);
              if (current->attempt != sourceAttempt || current->cancelled->load()) return;
              current->cancelRecoveryRetry = {};
            }
            enqueueOperation(current, [current, sourceAttempt] {
              pollConversationRecovery(current, sourceAttempt);
            }, "recovery-ready");
          }
        });
      bool retained = false;
      {
        std::lock_guard<std::mutex> lock(operation->mutex);
        if (!operation->cancelled->load() && operation->attempt == sourceAttempt &&
            operation->phase == DiRequestPhase::Committed && operation->recoveryExpectations == expected) {
          operation->cancelRecoveryRetry = cancelRetry;
          retained = true;
        }
      }
      if (!retained && cancelRetry) cancelRetry();
      return;
    }
    const auto setDigest = nativeConversationRecoveryReadySetDigest(observed);
    const auto expiry = std::min_element(observed.begin(), observed.end(),
      [](const auto& a, const auto& b) { return a.second.parent.expiresAtMs < b.second.parent.expiresAtMs; })
        ->second.parent.expiresAtMs;
    for (const auto& [role, ready] : observed) {
      {
        std::lock_guard<std::mutex> lock(operation->mutex);
        if (operation->cancelled->load() || operation->attempt != sourceAttempt ||
            operation->phase != DiRequestPhase::Committed || operation->recoveryExpectations != expected)
          return;
      }
      if (std::chrono::steady_clock::now() >= operation->deadline)
        throw NativeDiError("NATIVE_REQUEST_TIMEOUT", "conversation", "recovery-activate",
          "recovery activation exceeded the original deadline", operation->requestId, sourceAttempt);
      NativeConversationRecoveryActivationV1 activation;
      activation.requestId = ready.requestId; activation.attemptEpoch = ready.attemptEpoch;
      activation.generationId = ready.generationId; activation.planDigest = ready.planDigest;
      activation.conversationId = ready.parent.conversationId; activation.contextEpoch = ready.parent.contextEpoch;
      activation.serviceName = ready.parent.serviceName; activation.planRoleMapDigest = ready.parent.planRoleMapDigest;
      activation.checkpointDigest = ready.parent.checkpointDigest; activation.roleName = role;
      activation.readyDigest = ready.readyDigest; activation.readySetDigest = setDigest; activation.expiresAtMs = expiry;
      const auto activationNowMs = static_cast<std::uint64_t>(std::max<std::int64_t>(0,
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count()));
      nativeValidateConversationRecoveryActivationV1(activation, ready, activationNowMs);
      const auto wire = nativeConversationCanonicalJson(nativeConversationRecoveryActivationV1ToJson(activation));
      if (!operation->user->publishCollaborationData(ndn::Name(expected->at(role).projection.provider),
            ndn::Name(coreRequest), kConversationStateScope,
            ndn::Name("/ndnsf-di/conversation/recovery-activate"), ndn::Buffer(wire.begin(), wire.end())))
        throw std::runtime_error("recovery activation publication was rejected");
    }
    // Token/response/final bodies use this same serial worker. They may already
    // be queued, but cannot check acceptance until the entire set is published.
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (!operation->cancelled->load() && operation->attempt == sourceAttempt &&
        operation->phase == DiRequestPhase::Committed && operation->recoveryExpectations == expected)
      operation->recoveryActivated = true;
  }
  catch (const NativeDiError& error) { failOperation(operation, error, sourceAttempt); }
  catch (const std::exception& error) {
    failOperation(operation, NativeDiError("NATIVE_CONVERSATION_RECOVERY_FAILED", "conversation",
      "recovery-ready", error.what(), operation->requestId, sourceAttempt), sourceAttempt);
  }
  catch (...) {
    failOperation(operation, NativeDiError("NATIVE_CONVERSATION_RECOVERY_FAILED", "conversation",
      "recovery-ready", "recovery barrier failed", operation->requestId, sourceAttempt), sourceAttempt);
  }
}

void dispatchPlacementProbeIntentOnce(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
  const NativePlacementProbeIntentV1& intent,
  std::shared_ptr<const NativeOfferBindingContext> cacheContext,
  const std::chrono::steady_clock::time_point probeDeadline,
  const std::uint64_t sourceAttempt,
  const bool remeasurement,
  std::function<void(NativePlacementProbeRoundV1)> onComplete,
  const detail::PlacementRefreshScope& refresh = {})
{
  struct FanIn
  {
    std::mutex mutex;
    NativePlacementProbeRoundV1 round;
    std::size_t remaining = 0;
    std::function<void(NativePlacementProbeRoundV1)> complete;
  };
  auto fanIn = std::make_shared<FanIn>();
  fanIn->round.intent = intent;
  fanIn->remaining = intent.observers.size();
  fanIn->complete = std::move(onComplete);
  if (intent.observers.empty()) {
    auto complete = std::move(fanIn->complete);
    if (complete) complete(std::move(fanIn->round));
    return;
  }

  const auto user = operation->user;
  const auto runtime = operation->runtime;
  std::string requestId;
  std::uint64_t deadlineMs = 0;
  std::vector<std::string> roster;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (operation->attempt == sourceAttempt && !operation->cancelled->load() &&
        operation->phase != DiRequestPhase::Terminal && operation->encodedRequest) {
      requestId = operation->coreRequestId;
      deadlineMs = operation->wireDeadlineMs;
      roster = operation->encodedRequest->candidateProviders;
    }
  }
  if (!runtime || roster.empty()) {
    auto complete = std::move(fanIn->complete);
    if (complete) complete(std::move(fanIn->round));
    return;
  }
  if (!refresh.boots.empty()) {
    roster.clear();
    for (const auto& entry : refresh.boots)
      roster.push_back(entry.first);
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
    deadlineMs = std::min<std::uint64_t>(deadlineMs,
      nowMs + refresh.window.count());
  }
  const auto service = runtime->contract.serviceName;
  const auto requester = runtime->requesterIdentity;
  const auto inferenceRoster = roster;
  if (!intent.repoSource.empty()) {
    roster.push_back(intent.repoSource);
    std::sort(roster.begin(), roster.end());
  }
  const auto rosterDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson(roster)));

  // Core owns the Interest request ID and generates one fresh targeted Interest
  // per selected observer. The payload nonce additionally binds each result to
  // the exact attempt-scoped measurement request.
  for (const auto& requested : intent.observers) {
    const auto observer = requested.observerProvider;
    const auto nonce = refresh.prefix + processRequestOwnerScope();
    fanIn->round.intentNonceByObserver.emplace(observer, nonce);
  }

  try {
    user->postToIo([operation, user, intent, fanIn, cacheContext,
                    sourceAttempt, service, requester, requestId, deadlineMs,
                    roster, inferenceRoster, rosterDigest, probeDeadline, remeasurement,
                    boots = refresh.boots] {
      NativeJson currentBoots = boots;
      try {
        const auto now = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        if (cacheContext && cacheContext->requestId == requestId &&
            cacheContext->attempt == sourceAttempt &&
            cacheContext->requesterIdentity == requester &&
            cacheContext->serviceName == service &&
            cacheContext->deadlineMs == deadlineMs && deadlineMs > now &&
            cacheContext->candidateProviders == inferenceRoster &&
            !cacheContext->placementObservationSnapshotDigest.empty() &&
            cacheContext->placementObservationSnapshot.at("expires_at_ms")
              .get<std::uint64_t>() > now) {
          for (const auto& offer : cacheContext->placementObservationSnapshot.at("provider_offers")) {
            if (offer.at("expires_at_ms").get<std::uint64_t>() <= now)
              throw std::invalid_argument("probe cache ACK binding expired");
            currentBoots[offer.at("provider").get<std::string>()] = offer.at("boot_epoch");
          }
        }
      }
      catch (const std::exception&) { currentBoots.clear(); }
      const auto targetedTokens = [currentBoots](const std::string& provider) {
        std::map<std::string, std::string> tokens{{"targeted.batch_hint", "1"}};
        const auto found = currentBoots.find(provider);
        if (found != currentBoots.end() && found->is_string()) {
          const auto boot = found->get<std::string>();
          // Core binds the identity separately from the numeric boot epoch.
          if (!boot.empty() && std::all_of(boot.begin(), boot.end(),
                [](unsigned char c) { return c >= '0' && c <= '9'; }))
            tokens["targeted.expected_provider_boot"] = boot;
        }
        return tokens;
      };
      for (const auto& requested : intent.observers) {
        const auto observer = requested.observerProvider;
        const auto nonce = fanIn->round.intentNonceByObserver.at(observer);
        auto completeOne = [fanIn, observer, probeDeadline,
                            once = std::make_shared<std::atomic<bool>>(false)]
          (std::optional<NativeJson> response) mutable {
          if (once->exchange(true)) return;
          if (std::chrono::steady_clock::now() >= probeDeadline)
            response.reset();
          std::function<void(NativePlacementProbeRoundV1)> complete;
          std::optional<NativePlacementProbeRoundV1> round;
          {
            std::lock_guard<std::mutex> lock(fanIn->mutex);
            if (response)
              fanIn->round.responseByObserver[observer] = std::move(*response);
            if (--fanIn->remaining == 0) {
              complete = std::move(fanIn->complete);
              round = std::move(fanIn->round);
            }
          }
          if (complete && round) complete(std::move(*round));
        };

        try {
          bool staleAttempt;
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            staleAttempt = operation->cancelled->load() ||
              operation->phase == DiRequestPhase::Terminal || operation->attempt != sourceAttempt;
          }
          if (staleAttempt) {
            completeOne(std::nullopt);
            continue;
          }
          const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::min(operation->deadline, probeDeadline) - std::chrono::steady_clock::now()).count();
          if (remaining <= 0) {
            completeOne(std::nullopt);
            continue;
          }

          NativeJson rttPairs = NativeJson::array();
          for (const auto& edge : requested.rttPairs)
            rttPairs.push_back({{"src_provider", edge.sourceProvider},
                                {"dst_provider", edge.destinationProvider}});
          NativeJson goodputEdges = NativeJson::array();
          for (const auto& edge : requested.goodputEdges)
            goodputEdges.push_back({{"src_provider", edge.sourceProvider},
                                    {"dst_provider", edge.destinationProvider}});
          auto scope = NativeJson{
            {"schema", "ndnsf-di-placement-probe-scope-v1"},
            {"request_id", requestId}, {"attempt", sourceAttempt},
            {"requester_identity", requester}, {"observer_provider", observer},
            {"service", service}, {"provider_roster", roster},
            {"roster_digest", rosterDigest}, {"rtt_pairs", rttPairs},
            {"goodput_edges", goodputEdges}, {"deadline_ms", deadlineMs},
            {"intent_nonce", nonce}};
          if (!intent.repoSource.empty() ||
              (!boots.empty() && !requested.rttPairs.empty() && !requested.goodputEdges.empty()))
            scope["train_profile_digest"] = ndn_service_framework::NETWORK_PROBE_SHORT_PROFILE_DIGEST;
          const auto scopeDigest = nativePlanningDigest(nativeCanonicalJson(scope));
          NativeJson kinds = NativeJson::array();
          if (!requested.goodputEdges.empty()) kinds.push_back("active_probe_goodput");
          if (!requested.rttPairs.empty()) kinds.push_back("active_probe_rtt");
          auto probeRequest = std::move(scope);
          probeRequest["action"] = "measure";
          probeRequest["schema"] = "ndnsf-di-placement-probe-request-v1";
          probeRequest["measurement_kinds"] = std::move(kinds);
          probeRequest["scope_digest"] = scopeDigest;
          const auto wire = nativeCanonicalJson(probeRequest);
          if (wire.empty() || wire.size() > 4096) {
            completeOne(std::nullopt);
            continue;
          }
          std::vector<std::string> authorizationTargets;
          for (const auto& edge : requested.rttPairs) {
            if (edge.sourceProvider == observer &&
                edge.destinationProvider != observer) {
              authorizationTargets.push_back(edge.destinationProvider);
            }
          }
          for (const auto& edge : requested.goodputEdges) {
            if (edge.destinationProvider == observer &&
                edge.sourceProvider != observer) {
              authorizationTargets.push_back(edge.sourceProvider);
            }
          }
          std::sort(authorizationTargets.begin(), authorizationTargets.end());
          authorizationTargets.erase(
            std::unique(authorizationTargets.begin(), authorizationTargets.end()),
            authorizationTargets.end());
          if (authorizationTargets.size() > roster.size() ||
              std::any_of(authorizationTargets.begin(), authorizationTargets.end(),
                [&roster](const auto& target) {
                  return !std::binary_search(roster.begin(), roster.end(), target);
                })) {
            completeOne(std::nullopt);
            continue;
          }

          auto sendProbe =
            [operation, user, service, observer, requestId, sourceAttempt,
             scopeDigest, nonce, probeRequest, targetedTokens, probeDeadline, remeasurement]
            (NativeJson peerBootEpochHints, bool cacheOnly,
             std::function<void(std::optional<NativeJson>)> completion) mutable {
              auto completeOne =
                [completion = std::move(completion),
                 once = std::make_shared<std::atomic<bool>>(false)]
                (std::optional<NativeJson> response) mutable {
                  if (!once->exchange(true)) completion(std::move(response));
                };
              const std::string recordPrefix = nonce.rfind(detail::PlacementRefreshScope::TAG, 0) == 0
                ? "NDNSF_DI_NATIVE_PLACEMENT_REFRESH" : cacheOnly
                ? "NDNSF_DI_NATIVE_PLACEMENT_CACHE" : (remeasurement
                    ? "NDNSF_DI_NATIVE_PLACEMENT_PROBE_REMEASURE"
                    : "NDNSF_DI_NATIVE_PLACEMENT_PROBE");
              try {
              bool operationIsStale;
              {
                std::lock_guard<std::mutex> lock(operation->mutex);
                operationIsStale = operation->cancelled->load() ||
                    operation->phase == DiRequestPhase::Terminal ||
                    operation->attempt != sourceAttempt;
              }
              if (operationIsStale) {
                completeOne(std::nullopt);
                return;
              }
              const auto remaining = std::chrono::duration_cast<
                std::chrono::milliseconds>(std::min(operation->deadline, probeDeadline) -
                  std::chrono::steady_clock::now()).count();
              if (remaining <= 0) {
                completeOne(std::nullopt);
                return;
              }
              auto measure = probeRequest;
              measure["action"] = cacheOnly ? "cache" : "measure";
              // Cache reads use the admitted discovery ACK boots; measurements
              // use fresh authorization ACK boots. Neither hint grants a scope.
              if (!peerBootEpochHints.empty())
                measure["peer_boot_epochs"] = std::move(peerBootEpochHints);
              auto measureWire = nativeCanonicalJson(measure);
              if (!cacheOnly && measureWire.size() > 4096 && measure.contains("peer_boot_epochs")) {
                measure.erase("peer_boot_epochs");
                measureWire = nativeCanonicalJson(measure);
              }
              if (measureWire.empty() || measureWire.size() > 4096) {
                completeOne(std::nullopt);
                return;
              }
              ndn::Buffer payload(
                reinterpret_cast<const std::uint8_t*>(measureWire.data()),
                measureWire.size());
              ndn_service_framework::RequestMessage request;
              request.setTargetProvider(ndn::Name(observer));
              request.setPayload(payload, payload.size());
              // Cold calls bootstrap; protected warm calls consume and replace
              // one pair without an independent refill round.
              request.setTokens(targetedTokens(observer));
              const auto timeoutMs = static_cast<int>(std::max<std::int64_t>(1,
                std::min<std::int64_t>(remaining, 5000)));
              std::ostringstream dispatchRecord;
              dispatchRecord << recordPrefix << "_DISPATCH"
                             << " requestId=" << requestId
                             << " attempt=" << sourceAttempt
                             << " observer=" << observer
                             << " rttCount=" << measure.at("rtt_pairs").size()
                             << " goodputEdgeCount="
                             << measure.at("goodput_edges").size()
                             << " rttPairs=" << measure.at("rtt_pairs").dump()
                             << " goodputEdges=" << measure.at("goodput_edges").dump()
                             << " payloadBytes=" << measureWire.size()
                             << " scopeDigest=" << scopeDigest
                             << " intentNonce=" << nonce
                             << " invocation=NDNSF_Targeted";
              logRuntimeEvidence(dispatchRecord.str());
              const auto requestName = user->RequestServiceTargeted(
                ndn::Name(observer),
                ndn::Name(ndn_service_framework::NETWORK_PROBE_SERVICE),
                std::move(request), timeoutMs,
                [completeOne, requestId, observer, recordPrefix](const ndn::Name&) mutable {
                  logRuntimeEvidence(
                    recordPrefix + "_RESPONSE requestId=" +
                    requestId + " observer=" + observer + " status=timeout");
                  completeOne(std::nullopt);
                },
                [completeOne, requestId, observer, sourceAttempt, scopeDigest,
                 nonce, recordPrefix](const ndn_service_framework::ResponseMessage& response) mutable {
                  if (!response.getStatus()) {
                    logRuntimeEvidence(
                      recordPrefix + "_RESPONSE requestId=" +
                      requestId + " observer=" + observer + " status=rejected");
                    completeOne(std::nullopt);
                    return;
                  }
                  if (!hasAuthenticatedResponseSigner(response, observer)) {
                    logRuntimeEvidence(
                      recordPrefix + "_RESPONSE requestId=" +
                      requestId + " observer=" + observer +
                      " status=authenticated_signer_mismatch");
                    completeOne(std::nullopt);
                    return;
                  }
                  const auto bytes = response.getPayload();
                  if (bytes.empty() || bytes.size() > NATIVE_PLACEMENT_PROBE_RESPONSE_MAX_BYTES) {
                    logRuntimeEvidence(
                      recordPrefix + "_RESPONSE requestId=" +
                      requestId + " observer=" + observer +
                      " status=invalid_payload payloadBytes=" +
                      std::to_string(bytes.size()));
                    completeOne(std::nullopt);
                    return;
                  }
                  try {
                    const std::string text(
                      reinterpret_cast<const char*>(bytes.data()), bytes.size());
                    auto parsed = nativeParseJson(text);
                    if (parsed.at("schema").get<std::string>() !=
                          "ndnsf-di-placement-probe-response-v1" ||
                        parsed.at("request_id").get<std::string>() != requestId ||
                        parsed.at("attempt").get<std::uint64_t>() != sourceAttempt ||
                        parsed.at("observer_provider").get<std::string>() != observer ||
                        parsed.at("scope_digest").get<std::string>() != scopeDigest ||
                        parsed.at("intent_nonce").get<std::string>() != nonce) {
                      throw std::invalid_argument(
                        "placement probe response binding mismatch");
                    }
                    logRuntimeEvidence(
                      recordPrefix + "_RESPONSE requestId=" +
                      requestId + " observer=" + observer +
                      " status=accepted payloadBytes=" +
                      std::to_string(bytes.size()) + " scopeDigest=" + scopeDigest +
                      " intentNonce=" + nonce + " targetedBatchCount=" +
                      targetedBatchCountEvidence(response));
                    completeOne(std::move(parsed));
                  }
                  catch (const std::exception&) {
                    logRuntimeEvidence(
                      recordPrefix + "_RESPONSE requestId=" +
                      requestId + " observer=" + observer +
                      " status=invalid_response_binding payloadBytes=" +
                      std::to_string(bytes.size()));
                    completeOne(std::nullopt);
                  }
                });
              if (requestName.empty()) {
                logRuntimeEvidence(
                  recordPrefix + "_REQUEST requestId=" +
                  requestId + " observer=" + observer + " status=not_started");
                completeOne(std::nullopt);
              }
              else {
                logRuntimeEvidence(
                  recordPrefix + "_REQUEST requestId=" +
                  requestId + " observer=" + observer + " status=started coreRequestId=" +
                  requestName.toUri());
              }
              }
              catch (const std::exception&) { completeOne(std::nullopt); }
            };

          auto sendMeasurement = [sendProbe, completeOne, fanIn, observer,
                                  source = intent.repoSource]
            (NativeJson hints = NativeJson::object()) mutable {
              if (!source.empty()) {
                const auto epoch = hints.value(source, std::string{});
                if (epoch.empty()) {
                  completeOne(std::nullopt);
                  return;
                }
                std::lock_guard<std::mutex> lock(fanIn->mutex);
                fanIn->round.repoBootByObserver[observer] = epoch;
              }
              sendProbe(std::move(hints), false, completeOne);
            };
          auto authorizeAndMeasure =
            [operation, user, observer, requestId, sourceAttempt, scopeDigest,
             probeRequest, authorizationTargets, sendMeasurement, completeOne, targetedTokens,
             probeDeadline]() mutable {
          if (authorizationTargets.empty()) {
            sendMeasurement();
            return;
          }
          struct GrantFanIn
          {
            std::mutex mutex;
            std::size_t remaining = 0;
            bool failed = false;
            bool measurementStarted = false;
            NativeJson peerBootEpochHints = NativeJson::object();
          };
          auto grants = std::make_shared<GrantFanIn>();
          grants->remaining = authorizationTargets.size();
          auto settleGrant =
            [grants, user, requestId, observer, scopeDigest, completeOne,
             sendMeasurement](const std::string& target, bool accepted,
                              std::string peerBootEpoch = {}) mutable {
              bool startMeasurement = false;
              bool reportFailure = false;
              NativeJson peerBootEpochHints;
              {
                std::lock_guard<std::mutex> lock(grants->mutex);
                if (!accepted && !grants->failed) {
                  grants->failed = true;
                  reportFailure = true;
                }
                if (accepted && !peerBootEpoch.empty())
                  grants->peerBootEpochHints[target] = std::move(peerBootEpoch);
                if (grants->remaining > 0) --grants->remaining;
                if (grants->remaining == 0 && !grants->failed &&
                    !grants->measurementStarted) {
                  grants->measurementStarted = true;
                  startMeasurement = true;
                  peerBootEpochHints = grants->peerBootEpochHints;
                }
              }
              logRuntimeEvidence(
                std::string("NDNSF_DI_NATIVE_PLACEMENT_PROBE_GRANT requestId=") +
                requestId + " observer=" + observer + " target=" + target +
                " scope=" + scopeDigest +
                (accepted ? " status=accepted" : " status=rejected"));
              if (reportFailure) completeOne(std::nullopt);
              if (startMeasurement) {
                user->postToIo([sendMeasurement,
                               peerBootEpochHints = std::move(peerBootEpochHints)]() mutable {
                  sendMeasurement(std::move(peerBootEpochHints));
                });
              }
            };
          for (const auto& target : authorizationTargets) {
            auto authorization = probeRequest;
            authorization["action"] = "authorize";
            const auto authorizationWire = nativeCanonicalJson(authorization);
            if (authorizationWire.empty() || authorizationWire.size() > 4096) {
              settleGrant(target, false);
              continue;
            }
            bool operationIsStale = false;
            {
              std::lock_guard<std::mutex> lock(operation->mutex);
              operationIsStale = operation->cancelled->load() ||
                operation->phase == DiRequestPhase::Terminal ||
                operation->attempt != sourceAttempt;
            }
            if (operationIsStale) {
              settleGrant(target, false);
              continue;
            }
            const auto grantRemaining = std::chrono::duration_cast<
              std::chrono::milliseconds>(std::min(operation->deadline, probeDeadline) -
                std::chrono::steady_clock::now()).count();
            if (grantRemaining <= 0) {
              settleGrant(target, false);
              continue;
            }
            ndn::Buffer grantPayload(
              reinterpret_cast<const std::uint8_t*>(authorizationWire.data()),
              authorizationWire.size());
            ndn_service_framework::RequestMessage grantRequest;
            grantRequest.setTargetProvider(ndn::Name(target));
            grantRequest.setPayload(grantPayload, grantPayload.size());
            grantRequest.setTokens(targetedTokens(target));
            const auto timeoutMs = static_cast<int>(std::max<std::int64_t>(1,
              std::min<std::int64_t>(grantRemaining, 5000)));
            const auto grantOnce = std::make_shared<std::atomic<bool>>(false);
            auto finishGrant =
              [settleGrant, grantOnce, target, observer, requestId, scopeDigest]
              (std::optional<ndn_service_framework::ResponseMessage> response) mutable {
                if (grantOnce->exchange(true)) return;
                bool accepted = false;
                std::string peerBootEpoch;
                std::string diagnosis = "transport=timeout";
                if (response) {
                  diagnosis = response->getStatus()
                    ? "transport=accepted" : "transport=rejected";
                  if (!response->getStatus() && !response->getErrorInfo().empty()) {
                    diagnosis += " error=" + response->getErrorInfo();
                  }
                }
                if (response && response->getStatus()) {
                  const bool signerMatches =
                    hasAuthenticatedResponseSigner(*response, target);
                  const auto bytes = response->getPayload();
                  diagnosis += " payloadBytes=" + std::to_string(bytes.size());
                  diagnosis += " signerMatches=" + std::to_string(signerMatches);
                  diagnosis += " targetedBatchCount=" + targetedBatchCountEvidence(*response);
                  if (signerMatches && !bytes.empty() && bytes.size() <= 512) {
                    try {
                      const std::string text(
                        reinterpret_cast<const char*>(bytes.data()), bytes.size());
                      const auto parsed = nativeParseJson(text);
                      const bool schemaMatches =
                        parsed.at("schema").get<std::string>() ==
                        "ndnsf-di-placement-probe-scope-ack-v1";
                      const bool providerMatches =
                        parsed.at("provider").get<std::string>() == target;
                      const bool observerMatches =
                        parsed.at("observer_provider").get<std::string>() == observer;
                      const bool scopeMatches =
                        parsed.at("scope_digest").get<std::string>() == scopeDigest;
                      const bool statusMatches =
                        parsed.at("status").get<std::string>() == "authorized";
                      if (parsed.contains("boot_epoch")) {
                        peerBootEpoch = parsed.at("boot_epoch").get<std::string>();
                        if (peerBootEpoch.empty() || peerBootEpoch.size() > 128)
                          throw std::invalid_argument("invalid targeted probe ACK boot epoch");
                      }
                      accepted = schemaMatches && providerMatches &&
                        observerMatches && scopeMatches && statusMatches;
                      diagnosis += " schemaMatches=" +
                        std::to_string(schemaMatches) + " providerMatches=" +
                        std::to_string(providerMatches) + " observerMatches=" +
                        std::to_string(observerMatches) + " scopeMatches=" +
                        std::to_string(scopeMatches) + " statusMatches=" +
                        std::to_string(statusMatches);
                    }
                    catch (const std::exception&) {
                      diagnosis += " payload=invalid_json_or_fields";
                    }
                  }
                  else {
                    diagnosis += " payload=empty_or_oversize";
                  }
                }
                logRuntimeEvidence(
                  "NDNSF_DI_NATIVE_PLACEMENT_PROBE_GRANT_ACK requestId=" +
                  requestId + " observer=" + observer + " target=" + target +
                  " " + diagnosis);
                settleGrant(target, accepted, std::move(peerBootEpoch));
              };
            logRuntimeEvidence(
              "NDNSF_DI_NATIVE_PLACEMENT_PROBE_GRANT_DISPATCH requestId=" +
              requestId + " observer=" + observer + " target=" + target +
              " scope=" + scopeDigest + " invocation=NDNSF_Targeted");
            const auto grantName = user->RequestServiceTargeted(
              ndn::Name(target),
              ndn::Name(ndn_service_framework::NETWORK_PROBE_SERVICE),
              std::move(grantRequest),
              timeoutMs,
              [finishGrant](const ndn::Name&) mutable { finishGrant(std::nullopt); },
              [finishGrant](const ndn_service_framework::ResponseMessage& response) mutable {
                finishGrant(response);
              });
            if (grantName.empty()) finishGrant(std::nullopt);
            else logRuntimeEvidence(
              "NDNSF_DI_NATIVE_PLACEMENT_PROBE_GRANT_REQUEST requestId=" + requestId +
              " observer=" + observer + " target=" + target +
              " status=started coreRequestId=" + grantName.toUri());
          }
          };

          auto fallback = [authorizeAndMeasure, completeOne,
                           once = std::make_shared<std::atomic<bool>>(false)]() mutable {
            if (once->exchange(true)) return;
            try { authorizeAndMeasure(); }
            catch (const std::exception&) { completeOne(std::nullopt); }
          };
          NativeJson cachedBoots = NativeJson::object();
          for (const auto& target : authorizationTargets) {
            const auto boot = currentBoots.find(target);
            if (boot != currentBoots.end()) cachedBoots[target] = *boot;
          }
          if (!intent.repoSource.empty() || remeasurement || !cacheContext ||
              cachedBoots.size() != authorizationTargets.size()) {
            fallback();
            continue;
          }
          sendProbe(std::move(cachedBoots), true,
            [operation, user, sourceAttempt, cacheContext, requested, nonce, requestId,
             observer, completeOne, fallback](std::optional<NativeJson> response) mutable {
              bool stale;
              {
                std::lock_guard<std::mutex> lock(operation->mutex);
                stale = operation->cancelled->load() ||
                  operation->phase == DiRequestPhase::Terminal ||
                  operation->attempt != sourceAttempt;
              }
              if (stale || std::chrono::steady_clock::now() >= operation->deadline) {
                completeOne(std::nullopt);
                return;
              }
              const auto now = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch()).count());
              const bool hit = response && isCompleteNativePlacementProbeCacheResponseV1(
                *cacheContext, requested, nonce, *response, now);
              logRuntimeEvidence("NDNSF_DI_NATIVE_PLACEMENT_CACHE_RESULT requestId=" +
                requestId + " observer=" + observer + (hit ? " status=hit" : " status=miss"));
              if (hit) {
                completeOne(std::move(response));
                return;
              }
              // Cache replies can run on different Core workers. Only the Face I/O
              // thread may issue grants and update ServiceUser's pending calls.
              try {
                user->postToIo(std::move(fallback));
              }
              catch (const std::exception&) {
                completeOne(std::nullopt);
              }
            });
        }
        catch (const std::exception&) {
          completeOne(std::nullopt);
        }
      }
    });
  }
  catch (const std::exception&) {
    for (std::size_t i = 0; i < intent.observers.size(); ++i) {
      std::function<void(NativePlacementProbeRoundV1)> complete;
      std::optional<NativePlacementProbeRoundV1> round;
      {
        std::lock_guard<std::mutex> lock(fanIn->mutex);
        if (fanIn->remaining > 0) --fanIn->remaining;
        if (fanIn->remaining == 0) {
          complete = std::move(fanIn->complete);
          round = std::move(fanIn->round);
        }
      }
      if (complete && round) complete(std::move(*round));
    }
  }
}

// This diagnostic is post-Selection. Record both timings even when dispersion
// rules reject the rate. Never feed the current request's score from here.
NativeJson
pairedRefreshEvidence(const NativeJson& reply, const detail::PlacementProbeRefresh::Item& item,
                      const std::string& boot)
{
  try {
    const auto& rows = reply.at("observations");
    if (reply.at("observer_boot_epoch") != boot || !rows.is_array() || rows.size() != 2)
      return nullptr;
    const auto& peer = item.observer.goodputEdges.front().sourceProvider;
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
    NativeJson evidence;
    for (const auto& row : rows) {
      if (row.at("observer") != item.observer.observerProvider || row.at("target") != peer ||
          row.at("peer_boot_epoch") != item.pairedPeerBoot ||
          !row.value("target_signature_validated", false) ||
          row.at("observed_at_ms").get<std::int64_t>() > now ||
          row.at("expires_at_ms").get<std::int64_t>() <= now ||
          row.at("expires_at_ms") > reply.at("deadline_ms"))
        return nullptr;
      if (row.at("kind") == "active_probe_rtt") {
        evidence["rtt_ms"] = row.at("value");
      }
      else if (row.at("kind") == "active_probe_goodput" &&
               row.at("profile_digest") == ndn_service_framework::NETWORK_PROBE_SHORT_PROFILE_DIGEST &&
               row.value("train_complete", false) && row.value("probe_profile_validated", false) &&
               row.at("received_segments") == 4 && row.at("sent_segments") == 4) {
        for (const auto* key : {"probe_train_goodput_mbps", "probe_rate_reason",
                               "probe_rate_status", "wire_bytes", "probe_data_arrival_gaps_ms",
                               "probe_source_timing_validated", "probe_source_send_gaps_ms"})
          evidence[key] = row.at(key);
      }
    }
    if (evidence.contains("rtt_ms") && evidence.contains("probe_rate_status"))
      return evidence;
  }
  catch (const std::exception&) {
  }
  return nullptr;
}

// Maintenance never resumes the planner. Each tick has its own nonce, signed
// authorization and deadline, and only updates the Provider's dedicated cache.
void
scheduleProbeRefresh(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                     std::uint64_t attempt,
                     std::shared_ptr<detail::PlacementProbeRefresh> queue = {}) noexcept
{
  using Clock = std::chrono::steady_clock;
  using Mode = NativeRequestRuntime::ProbeRefresh;
  try {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (!operation->runtime || operation->runtime->probeRefresh == Mode::Off ||
        operation->cancelled->load() || operation->attempt != attempt ||
        operation->phase != DiRequestPhase::Committed || !operation->planned ||
        !operation->encodedRequest)
      return;
    const auto& boots = operation->planned->executionLeaseBootByProvider;
    if (!queue) {
      const auto& input = *operation->encodedRequest;
      const auto mode = operation->runtime->probeRefresh;
      const auto now = Clock::now();
      const auto seed = std::random_device{}();
      if (mode == Mode::PairedShort) {
        queue = std::make_shared<detail::PlacementProbeRefresh>(seed);
        queue->addInferencePairs(boots, input.allowedRttPairs, input.allowedGoodputEdges, now);
        for (const auto& path : operation->planned->repoRefresh)
          queue->addPair(path.source, path.observer, path.sourceBoot, now);
      }
      else {
        queue = std::make_shared<detail::PlacementProbeRefresh>(
          boots, input.allowedRttPairs, input.allowedGoodputEdges, mode == Mode::ShortPeriod,
          now, seed);
      }
    }
    auto* item = queue->next();
    if (!item || item->dispatchAt() >= operation->deadline)
      return;
    const auto& observer = item->observer;
    const auto& peer = observer.rttPairs.empty() ? observer.goodputEdges.front().sourceProvider
                                                : observer.rttPairs.front().destinationProvider;
    using Scope = detail::PlacementRefreshScope;
    const auto& localBoot = boots.at(observer.observerProvider);
    const auto& peerBoot = item->pairedPeerBoot.empty() ? boots.at(peer) : item->pairedPeerBoot;
    const Scope scope{{{observer.observerProvider, localBoot}, {peer, peerBoot}},
                      Scope::TAG + Scope::bootTag(localBoot) + Scope::bootTag(peerBoot),
                      item->pairedPeerBoot.empty() ? Scope::WINDOW : Scope::PAIR_WINDOW};
    auto ticket = operation->operationRuntime->acquire();
    const auto weak = std::weak_ptr<NativeInferenceHandle::Operation>(operation);
    operation->cancelProbeRefresh = operation->operationRuntime->scheduleAt(
      ticket, item->dispatchAt(), [weak, attempt, queue, item, scope] {
        auto current = weak.lock();
        if (!current)
          return;
        {
          std::lock_guard<std::mutex> guard(current->mutex);
          if (current->attempt != attempt || current->cancelled->load() ||
              current->phase != DiRequestPhase::Committed)
            return;
          current->cancelProbeRefresh = {};
        }
        const auto until = std::min(current->deadline,
                                    Clock::now() + scope.window);
        dispatchPlacementProbeIntentOnce(current, {{item->observer}}, nullptr, until,
          attempt, false, [weak, attempt, queue, item, scope](NativePlacementProbeRoundV1 result) {
            const auto active = weak.lock();
            if (!active)
              return;
            const auto row = result.responseByObserver.find(item->observer.observerProvider);
            const auto& observer = item->observer.observerProvider;
            const bool paired = !item->pairedPeerBoot.empty();
            const auto nonce = result.intentNonceByObserver.find(observer);
            NativeJson evidence;
            if (paired && row != result.responseByObserver.end())
              evidence = pairedRefreshEvidence(row->second, *item, scope.boots.at(observer));
            const bool ok = paired ? !evidence.is_null() :
              row != result.responseByObserver.end() && row->second.contains("observations") &&
              row->second.at("observations").is_array() && row->second.at("observations").size() == 1;
            queue->finish(*item, Clock::now(), ok);
            logRuntimeEvidence("NDNSF_DI_PROBE_REFRESH observer=" + observer +
              " kind=" + (paired ? "paired-short" : item->observer.rttPairs.empty() ? "goodput" : "rtt") +
              " status=" + (ok ? "observed" : "unavailable") +
              (paired ? " peer=" + item->observer.goodputEdges.front().sourceProvider +
                " attempt=" + std::to_string(attempt) +
                " nonce=" + (nonce == result.intentNonceByObserver.end() ? "-" : nonce->second) +
                " sample=" + nativeCanonicalJson(evidence) : ""));
            scheduleProbeRefresh(active, attempt, queue);
          }, scope);
      });
  }
  catch (const std::exception&) {
    // A stopping scheduler cannot invalidate an already committed request.
    logRuntimeEvidence("NDNSF_DI_PROBE_REFRESH status=stopped");
  }
}

void dispatchPlacementProbeIntent(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
  const NativePlacementProbeIntentV1& intent,
  std::shared_ptr<const NativeOfferBindingContext> context,
  std::function<void(NativePlacementProbeRoundV1)> onComplete)
{
  // One logical planning round, with at most one fresh-scope remeasurement
  // per unstable observer. All grants and measurements share this deadline.
  const auto bounds = [&] {
    std::lock_guard<std::mutex> lock(operation->mutex);
    return std::make_pair(operation->attempt, operation->selectionProbeDeadline);
  }();
  const auto sourceAttempt = bounds.first;
  auto deadline = std::min(operation->deadline, bounds.second);
  if (!intent.repoSource.empty())
    deadline = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::seconds(1));
  dispatchPlacementProbeIntentOnce(operation, intent, context, deadline, sourceAttempt, false,
    [operation, context, deadline, sourceAttempt, onComplete = std::move(onComplete)]
    (NativePlacementProbeRoundV1 first) mutable {
      const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<
        std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
      bool stale;
      {
        std::lock_guard<std::mutex> lock(operation->mutex);
        stale = operation->cancelled->load() || operation->phase != DiRequestPhase::Planning ||
          operation->attempt != sourceAttempt || (context && context->attempt != sourceAttempt);
      }
      const auto retry = !stale && context && std::chrono::steady_clock::now() < deadline
        ? selectNativePlacementProbeRemeasurementV1(*context, first, now)
        : NativePlacementProbeIntentV1{};
      if (retry.observers.empty()) {
        onComplete(std::move(first));
        return;
      }
      for (const auto& observer : retry.observers) {
        logRuntimeEvidence("NDNSF_DI_NATIVE_PLACEMENT_PROBE_REMEASURE_SELECTED requestId=" +
          operation->coreRequestId + " observer=" + observer.observerProvider +
          " reason=UNSTABLE_PACKET_TRAIN priorScopeDigest=" +
          first.responseByObserver.at(observer.observerProvider).at("scope_digest").get<std::string>());
      }
      dispatchPlacementProbeIntentOnce(operation, retry, context, deadline, sourceAttempt, true,
        [operation, context, deadline, sourceAttempt,
         first = std::move(first), onComplete = std::move(onComplete)]
        (NativePlacementProbeRoundV1 second) mutable {
          bool stale;
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            stale = operation->cancelled->load() || operation->phase != DiRequestPhase::Planning ||
              operation->attempt != sourceAttempt;
          }
          const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
          if (stale || std::chrono::steady_clock::now() >= deadline ||
              context->placementObservationSnapshot.at("expires_at_ms").get<std::uint64_t>() <= now) {
            onComplete(std::move(first));
            return;
          }
          NativePlacementObservationSnapshotV4 snapshot;
          snapshot.value = {{"provider_offers", context->placementObservationSnapshot.at("provider_offers")},
                            {"eligible_link_observations", NativeJson::array()}};
          snapshot.expiresAtMs = context->placementObservationSnapshot.at("expires_at_ms").get<std::uint64_t>();
          const auto admitted = mergeNativePlacementProbeRoundV1(snapshot, second, *context, now);
          for (auto& response : second.responseByObserver) {
            const auto requested = std::find_if(second.intent.observers.begin(), second.intent.observers.end(),
              [&](const auto& observer) { return observer.observerProvider == response.first; });
            const auto& rows = admitted.value.at("eligible_link_observations");
            const auto count = std::count_if(rows.begin(), rows.end(), [&](const auto& row) {
              return row.at("source_kind") == "TARGETED_RESPONSE" && row.at("reported_by") == response.first;
            });
            if (requested == second.intent.observers.end() ||
                static_cast<std::size_t>(count) != requested->rttPairs.size() + requested->goodputEdges.size())
              continue;
            // Replace the observer's entire reply together with its own nonce.
            // Missing/rejected retries retain the original UNKNOWN evidence.
            first.intentNonceByObserver.at(response.first) =
              second.intentNonceByObserver.at(response.first);
            first.responseByObserver.at(response.first) = std::move(response.second);
          }
          onComplete(std::move(first));
        });
    });
}

int conversationWaitBudgetMs(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation)
{
  std::chrono::steady_clock::time_point deadline;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    deadline = operation->deadline;
  }
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
    deadline - std::chrono::steady_clock::now()).count();
  if (remaining <= 0) {
    throw NativeDiError("NATIVE_REQUEST_TIMEOUT", "conversation", "receipt",
      "conversation transaction exceeded the request deadline", operation->requestId,
      operation->attempt);
  }
  return static_cast<int>(std::min<std::int64_t>(remaining,
    static_cast<std::int64_t>(std::numeric_limits<int>::max())));
}

void finishConversationTransaction(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation) noexcept
{
  std::vector<std::string> scopes;
  bool clearScopes = false;
  bool cancelCore = false;
  RecoveryExpectations cancelledRecovery;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (!operation->conversationTransactionActive) return;
    operation->conversationTransactionActive = false;
    clearScopes = operation->conversationCleanupDeferred;
    operation->conversationCleanupDeferred = false;
    cancelCore = operation->conversationCancelDeferred;
    if (cancelCore && !operation->conversationCommitted)
      cancelledRecovery = operation->recoveryExpectations;
    operation->conversationCancelDeferred = false;
    if (clearScopes && operation->planned) {
      for (const auto& scope : operation->planned->corePlan.keyScopes)
        scopes.push_back(scope.name);
    }
  }
  if (!clearScopes && !cancelCore) return;
  std::shared_ptr<NativeIoCleanupState> cleanupState;
  const auto operationRuntime = operation->operationRuntime;
  try {
    const auto user = operation->user;
    const auto id = ndn::Name(operation->coreRequestId);
    cleanupState = operation->ioCleanupState;
    if (cleanupState)
      cleanupState->pending.fetch_add(1, std::memory_order_acq_rel);
    auto cleanup = [user, id, scopes = std::move(scopes), cancelCore, cleanupState, cancelledRecovery,
                    operationRuntime] {
      try {
        publishRecoveryCancellation(user, cancelledRecovery);
        if (cancelCore) user->CancelCollaboration(id);
        for (const auto& scope : scopes)
          user->clearVerifiedCollaborationData(id, scope);
      }
      catch (...) {
        // The operation is already terminal; preserve lifecycle accounting
        // even if a late conversation cleanup cannot reach the Core map.
      }
      notifyIoCleanupSettled(cleanupState);
      if (operationRuntime)
        operationRuntime->notifyWaiters();
    };
    user->postToIo(std::move(cleanup));
  }
  catch (...) {
    notifyIoCleanupSettled(cleanupState);
    if (operationRuntime)
      operationRuntime->notifyWaiters();
    // The terminal outcome is already fenced. A failed asynchronous cleanup
    // remains observable through the request-scope retention bound.
  }
}

struct ConversationTransactionGuard
{
  std::shared_ptr<NativeInferenceHandle::Operation> operation;

  ~ConversationTransactionGuard()
  {
    finishConversationTransaction(operation);
  }
};

std::vector<ProviderConversationStateReceiptV1>
collectConversationReceipts(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
  const NativeConversationTurn& turn,
  const NativePlannedRequest& planned)
{
  const std::set<std::string> expectedRoles(turn.parent.expectedRoles.begin(),
                                             turn.parent.expectedRoles.end());
  if (expectedRoles.empty())
    throw NativeDiError("NATIVE_CONVERSATION_RECEIPTS_INCOMPLETE", "conversation", "receipt",
      "conversation turn has no expected Provider roles", operation->requestId, turn.attempt);
  const auto records = operation->user->waitForVerifiedCollaborationData(
    ndn::Name(operation->coreRequestId), kConversationStateScope,
    ndn::Name(kConversationReceiptTopic), expectedRoles.size(),
    conversationWaitBudgetMs(operation), true);
  if (records.size() != expectedRoles.size())
    throw NativeDiError("NATIVE_CONVERSATION_RECEIPTS_INCOMPLETE", "conversation", "receipt",
      "authenticated conversation receipt set is incomplete", operation->requestId, turn.attempt);

  std::vector<ProviderConversationStateReceiptV1> receipts;
  std::set<std::string> seenRoles;
  for (const auto& record : records) {
    if (record.requestId != ndn::Name(operation->coreRequestId) ||
        record.keyScope != kConversationStateScope ||
        !ndn::Name(kConversationReceiptTopic).isPrefixOf(record.topic) ||
        record.producerRole.empty()) {
      throw NativeDiError("NATIVE_CONVERSATION_RECEIPT_BINDING", "conversation", "receipt",
        "conversation receipt transport binding mismatch", operation->requestId, turn.attempt);
    }
    ProviderConversationStateReceiptV1 receipt;
    try {
      receipt = nativeDecodeProviderConversationReceipt(
        std::string(record.payload.begin(), record.payload.end()));
    }
    catch (const std::exception&) {
      throw NativeDiError("NATIVE_CONVERSATION_RECEIPT_INVALID", "conversation", "receipt",
        "authenticated conversation receipt is malformed", operation->requestId, turn.attempt);
    }
    const auto assigned = planned.sealed.core.assignment.providerByRole.find(receipt.roleName);
    if (assigned == planned.sealed.core.assignment.providerByRole.end() ||
        !seenRoles.insert(receipt.roleName).second ||
        expectedRoles.count(receipt.roleName) == 0 ||
        record.producer != ndn::Name(receipt.providerIdentity) ||
        record.producerRole != receipt.roleName ||
        receipt.conversationId != turn.parent.conversationId ||
        receipt.parentContextEpoch != turn.parent.parentContextEpoch ||
        receipt.successorContextEpoch != turn.successorContextEpoch ||
        receipt.serviceName != turn.parent.serviceName ||
        receipt.planRoleMapDigest != turn.parent.planRoleMapDigest ||
        receipt.originRequestId != turn.executionRequestId ||
        receipt.originGenerationId != turn.parent.generationId ||
        receipt.requesterIdentity != operation->runtime->requesterIdentity ||
        receipt.expiresAtMs <= static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()) ||
        assigned->second != receipt.providerIdentity) {
      throw NativeDiError("NATIVE_CONVERSATION_RECEIPT_BINDING", "conversation", "receipt",
        "conversation receipt identity does not match the sealed placement", operation->requestId,
        turn.attempt);
    }
    receipts.push_back(std::move(receipt));
  }
  if (seenRoles != expectedRoles)
    throw NativeDiError("NATIVE_CONVERSATION_RECEIPTS_INCOMPLETE", "conversation", "receipt",
      "authenticated conversation receipt roles are incomplete", operation->requestId, turn.attempt);
  std::sort(receipts.begin(), receipts.end(),
    [](const auto& left, const auto& right) { return left.roleName < right.roleName; });
  return receipts;
}

void publishConversationControls(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
  const NativeConversationTurn& turn,
  const std::vector<ProviderConversationStateReceiptV1>& receipts,
  const char* action,
  const std::string& checkpointDigest,
  std::uint64_t expiresAtMs)
{
  for (const auto& receipt : receipts) {
    const auto payload = nativeCanonicalJson(conversationControlJson(
      action, turn, receipt, checkpointDigest, expiresAtMs));
    const auto queued = operation->user->publishCollaborationData(
      ndn::Name(receipt.providerIdentity), ndn::Name(operation->coreRequestId),
      kConversationStateScope, ndn::Name(kConversationControlTopic),
      ndn::Buffer(payload.begin(), payload.end()));
    if (!queued) {
      logRuntimeError(
        std::string("NDNSF_DI_CONVERSATION_CONTROL event=publish_error action=") + action +
        " requestId=" + operation->requestId +
        " attemptEpoch=" + std::to_string(turn.attempt) +
        " conversationId=" + turn.parent.conversationId +
        " role=" + receipt.roleName +
        " provider=" + receipt.providerIdentity +
        " reason=local_publish_rejected");
      throw NativeDiError("NATIVE_CONVERSATION_CONTROL_FAILED", "conversation", "control",
        "conversation control publication failed", operation->requestId, turn.attempt);
    }
    logRuntimeEvidence(
      std::string("NDNSF_DI_CONVERSATION_CONTROL event=publish_queued action=") + action +
      " requestId=" + operation->requestId +
      " attemptEpoch=" + std::to_string(turn.attempt) +
      " conversationId=" + turn.parent.conversationId +
      " role=" + receipt.roleName +
      " provider=" + receipt.providerIdentity +
      " checkpointDigest=" + checkpointDigest);
  }
}

void waitConversationCommitAcks(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
  const NativeConversationTurn& turn,
  const std::vector<ProviderConversationStateReceiptV1>& receipts,
  const NativePlannedRequest& planned,
  const std::string& checkpointDigest)
{
  const auto records = operation->user->waitForVerifiedCollaborationData(
    ndn::Name(operation->coreRequestId), kConversationStateScope,
    ndn::Name(kConversationCommitTopic), receipts.size(),
    conversationWaitBudgetMs(operation), true);
  if (records.size() != receipts.size())
    throw NativeDiError("NATIVE_CONVERSATION_COMMIT_ACK_INCOMPLETE", "conversation", "commit",
      "conversation Provider commit acknowledgement set is incomplete", operation->requestId,
      turn.attempt);
  std::set<std::string> seen;
  for (const auto& record : records) {
    NativeJson value;
    try { value = nativeParseJson(std::string(record.payload.begin(), record.payload.end())); }
    catch (...) {
      throw NativeDiError("NATIVE_CONVERSATION_COMMIT_ACK_INVALID", "conversation", "commit",
        "conversation Provider commit acknowledgement is malformed", operation->requestId, turn.attempt);
    }
    static const std::set<std::string> fields = {
      "schema", "requestId", "attemptEpoch", "generationId", "planDigest",
      "conversationId", "parentContextEpoch", "successorContextEpoch", "serviceName",
      "planRoleMapDigest", "roleName", "receiptDigest", "checkpointDigest",
      "providerIdentity", "providerBootId", "cacheEpoch", "committed",
    };
    std::set<std::string> seenFields;
    if (!value.is_object()) {
      throw NativeDiError("NATIVE_CONVERSATION_COMMIT_ACK_INVALID", "conversation", "commit",
        "conversation Provider commit acknowledgement is not an object", operation->requestId, turn.attempt);
    }
    for (const auto& item : value.items()) seenFields.insert(item.key());
    const auto role = value.value("roleName", std::string{});
    const auto provider = value.value("providerIdentity", std::string{});
    const auto receipt = std::find_if(receipts.begin(), receipts.end(),
      [&](const auto& item) { return item.roleName == role; });
    const auto assigned = planned.sealed.core.assignment.providerByRole.find(role);
    if (seenFields != fields || receipt == receipts.end() || assigned == planned.sealed.core.assignment.providerByRole.end() ||
        !seen.insert(role).second || record.requestId != ndn::Name(operation->coreRequestId) ||
        record.keyScope != kConversationStateScope || record.producer != ndn::Name(provider) ||
        record.producerRole != role || provider != receipt->providerIdentity ||
        value.value("schema", std::string{}) != "ndnsf-di-provider-conversation-commit-ack-v1" ||
        value.value("requestId", std::string{}) != operation->coreRequestId ||
        value.value("attemptEpoch", std::uint64_t{0}) != turn.attempt ||
        value.value("generationId", std::string{}) != turn.parent.generationId ||
        value.value("planDigest", std::string{}) != planned.sealed.planDigest ||
        value.value("conversationId", std::string{}) != turn.parent.conversationId ||
        value.value("parentContextEpoch", std::uint64_t{0}) != turn.parent.parentContextEpoch ||
        value.value("successorContextEpoch", std::uint64_t{0}) != turn.successorContextEpoch ||
        value.value("serviceName", std::string{}) != turn.parent.serviceName ||
        value.value("planRoleMapDigest", std::string{}) != turn.parent.planRoleMapDigest ||
        value.value("receiptDigest", std::string{}) != receipt->computedDigest() ||
        value.value("checkpointDigest", std::string{}) != checkpointDigest ||
        value.value("providerBootId", std::string{}) != receipt->providerBootId ||
        value.value("cacheEpoch", std::uint64_t{0}) != receipt->cacheEpoch ||
        value.value("committed", false) != true) {
      throw NativeDiError("NATIVE_CONVERSATION_COMMIT_ACK_BINDING", "conversation", "commit",
        "conversation Provider commit acknowledgement identity mismatch", operation->requestId, turn.attempt);
    }
  }
  if (seen.size() != receipts.size())
    throw NativeDiError("NATIVE_CONVERSATION_COMMIT_ACK_INCOMPLETE", "conversation", "commit",
      "conversation Provider commit acknowledgement roles are incomplete", operation->requestId, turn.attempt);
}

void logConversationCheckpointPhase(const std::string& requestId,
  const NativeConversationTurn& turn, const char* phase) noexcept
{
  try {
    logRuntimePhase("di-cli", phase, requestId, std::to_string(turn.attempt),
      {{"executionRole", "requester-completion"},
       {"conversationId", turn.parent.conversationId},
       {"inferenceEpoch", std::to_string(turn.attempt)},
       {"contextEpoch", std::to_string(turn.successorContextEpoch)}});
  }
  catch (...) {
    // Observation failure must not fail or roll back a conversation commit.
  }
}

void commitConversationTurn(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation)
{
  NativeConversationTurn turn;
  NativePlannedRequest planned;
  std::vector<std::int64_t> accepted;
  std::string generationId;
  std::string tokenizerDigest;
  std::string chatTemplateDigest;
  std::string applicationMessages;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (!operation->conversationTurn || !operation->conversations ||
        !operation->planned || operation->cancelled->load())
      throw NativeDiError("NATIVE_CONVERSATION_TURN_UNAVAILABLE", "conversation", "commit",
        "conversation turn is unavailable for completion", operation->requestId, operation->attempt);
    turn = *operation->conversationTurn;
    planned = *operation->planned;
    accepted = operation->acceptedTokenIds;
    generationId = operation->generationId;
    if (!operation->runtime ||
        operation->runtime->contract.tokenizerDigest.empty() ||
        !operation->options.generation ||
        operation->options.generation->tokenizerDigest !=
          operation->runtime->contract.tokenizerDigest) {
      throw NativeDiError(
        "TOKENIZER_DIGEST_MISMATCH", "conversation", "commit",
        "conversation tokenizer digest is not bound to the operator runtime contract",
        operation->requestId, operation->attempt);
    }
    // The operator-pinned runtime contract is the sole tokenizer authority.
    // Model semantics identify graph/chat behavior and must never substitute
    // for tokenizer identity in a persisted conversation transcript.
    tokenizerDigest = operation->runtime->contract.tokenizerDigest;
    applicationMessages.assign(operation->input.payload.begin(), operation->input.payload.end());
    operation->conversationTransactionActive = true;
  }
  ConversationTransactionGuard transactionGuard{operation};
  chatTemplateDigest = operation->model.semanticsDigest;
  try {
    const auto options = nativeParseJson(std::string(operation->input.options.begin(), operation->input.options.end()));
    if (options.is_object()) {
      chatTemplateDigest = options.value("chatTemplateDigest",
        options.value("chat_template_digest", chatTemplateDigest));
    }
  }
  catch (...) {
    // The request envelope already authenticated options bytes; missing JSON
    // metadata simply uses the model's pinned semantic digest.
  }
  logConversationCheckpointPhase(operation->requestId, turn, "conversationReceiptsBegin");
  const auto receipts = collectConversationReceipts(operation, turn, planned);
  logConversationCheckpointPhase(operation->requestId, turn, "conversationReceiptsEnd");
  const auto committedCheckpointDigest = std::make_shared<std::string>();
  NativeCompletedAttempt completed;
  completed.requestId = turn.executionRequestId;
  completed.attempt = turn.attempt;
  completed.tokenIds = turn.parent.canonicalTokenIds;
  completed.tokenIds.insert(completed.tokenIds.end(), accepted.begin(), accepted.end());
  completed.complete = true;
  completed.generationId = generationId;
  completed.modelContractDigest = operation->model.intentDigest();
  completed.tokenizerDigest = tokenizerDigest;
  completed.chatTemplateDigest = chatTemplateDigest;
  completed.applicationMessages = std::move(applicationMessages);
  for (const auto& receipt : receipts) {
    completed.authenticatedReceipts.push_back(nativeParseJson(receipt.toJson()));
  }
  completed.commitProviderState = [operation, turn, receipts, planned, committedCheckpointDigest](const std::string& checkpointDigest) {
    *committedCheckpointDigest = checkpointDigest;
    const auto expiresAt = std::min_element(receipts.begin(), receipts.end(),
      [](const auto& left, const auto& right) { return left.expiresAtMs < right.expiresAtMs; })->expiresAtMs;
    logConversationCheckpointPhase(operation->requestId, turn, "conversationCommitPublishBegin");
    publishConversationControls(operation, turn, receipts, "COMMIT", checkpointDigest, expiresAt);
    logConversationCheckpointPhase(operation->requestId, turn, "conversationCommitPublishEnd");
    logConversationCheckpointPhase(operation->requestId, turn, "conversationCommitAcksBegin");
    waitConversationCommitAcks(operation, turn, receipts, planned, checkpointDigest);
    logConversationCheckpointPhase(operation->requestId, turn, "conversationCommitAcksEnd");
  };
  completed.rollbackProviderState = [operation, turn, receipts, committedCheckpointDigest] {
    try {
      if (committedCheckpointDigest->empty()) return;
      const auto expiresAt = std::min_element(receipts.begin(), receipts.end(),
        [](const auto& left, const auto& right) { return left.expiresAtMs < right.expiresAtMs; })->expiresAtMs;
      publishConversationControls(operation, turn, receipts, "ROLLBACK", *committedCheckpointDigest, expiresAt);
    }
    catch (...) {}
  };
  completed.durableCommitGate = [operation, turn](const std::function<void()>& publish) {
    {
      std::lock_guard<std::mutex> lock(operation->mutex);
      if (operation->cancelled->load() ||
          std::chrono::steady_clock::now() >= operation->deadline)
        throw std::runtime_error("conversation durable commit fenced by terminal request");
      publish();
      operation->conversationCommitted = true;
    }
    logRuntimePhase(
      "di-cli", "checkpointCommitted", operation->requestId,
      std::to_string(turn.attempt),
      {{"executionRole", "requester"},
       {"conversationId", turn.parent.conversationId},
       {"inferenceEpoch", std::to_string(turn.attempt)},
       {"contextEpoch", std::to_string(turn.successorContextEpoch)}});
  };
  completed.finalizeProviderState = [operation, turn, receipts, committedCheckpointDigest] {
    try {
      if (committedCheckpointDigest->empty()) return;
      const auto expiresAt = std::min_element(receipts.begin(), receipts.end(),
        [](const auto& left, const auto& right) { return left.expiresAtMs < right.expiresAtMs; })->expiresAtMs;
      const std::vector<std::pair<std::string, std::string>> timingFields = {
        {"executionRole", "requester-completion"},
        {"conversationId", turn.parent.conversationId},
        {"inferenceEpoch", std::to_string(turn.attempt)},
        {"contextEpoch", std::to_string(turn.successorContextEpoch)}};
      logRuntimePhase("di-cli", "conversationFinalizePublishBegin", operation->requestId,
        std::to_string(turn.attempt), timingFields);
      publishConversationControls(operation, turn, receipts, "FINALIZE", *committedCheckpointDigest, expiresAt);
      logRuntimePhase("di-cli", "conversationFinalizePublishEnd", operation->requestId,
        std::to_string(turn.attempt), timingFields);
    }
    catch (const NativeDiError& error) {
      logRuntimeError(
        "NDNSF_DI_CONVERSATION_CONTROL event=finalize_error requestId=" + operation->requestId +
        " attemptEpoch=" + std::to_string(turn.attempt) +
        " conversationId=" + turn.parent.conversationId +
        " code=" + error.code());
    }
    catch (const std::exception&) {
      logRuntimeError(
        "NDNSF_DI_CONVERSATION_CONTROL event=finalize_error requestId=" + operation->requestId +
        " attemptEpoch=" + std::to_string(turn.attempt) +
        " conversationId=" + turn.parent.conversationId +
        " code=std_exception");
    }
    catch (...) {
      logRuntimeError(
        "NDNSF_DI_CONVERSATION_CONTROL event=finalize_error requestId=" + operation->requestId +
        " attemptEpoch=" + std::to_string(turn.attempt) +
        " conversationId=" + turn.parent.conversationId +
        " code=unknown_exception");
    }
  };
  logConversationCheckpointPhase(operation->requestId, turn, "conversationPrepareCheckpointBegin");
  const auto checkpoint = operation->conversations->prepareCheckpoint(turn, completed);
  logConversationCheckpointPhase(operation->requestId, turn, "conversationPrepareCheckpointEnd");
  logConversationCheckpointPhase(operation->requestId, turn, "conversationCommitTurnBegin");
  const auto record = operation->conversations->commitTurn(turn, checkpoint);
  logConversationCheckpointPhase(operation->requestId, turn, "conversationCommitTurnEnd");
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    operation->conversationCheckpointWire = record.checkpoint.wire;
  }
}

void beginCoreRequest(const std::shared_ptr<NativeInferenceHandle::Operation>& operation);

bool beginReplacement(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                      std::uint64_t sourceAttempt,
                      const ndn_service_framework::StreamedInvocationError& error)
{
  using Code = ndn_service_framework::StreamedInvocationErrorCode;
  if (error.code != Code::EventTimeout && error.code != Code::EventOutsideRetention &&
      error.code != Code::ProviderFailure) return false;
  NativeGenerationRecovery recovery;
  NativeApplicationInput input;
  std::optional<NativeAutomaticShapeSeed> automaticShapeSeed;
  std::vector<std::string> oldScopes;
  std::string oldRequest;
  RecoveryExpectations oldRecovery;
  std::function<void()> cancelOldRecovery;
  std::function<void()> cancelOldRefresh;
  std::optional<NativeConversationTurn> oldConversationTurn;
  std::optional<NativeConversationTurn> replacementConversationTurn;
  std::shared_ptr<NativeConversationCoordinator> conversations;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (operation->cancelled->load() || sourceAttempt != 1 ||
        operation->attempt != sourceAttempt || operation->replacementStarted ||
        operation->acceptedTerminalHint != "NONE" || !operation->options.generation ||
        !operation->options.stream || !operation->options.stream->allowReplacement ||
        operation->options.stream->maxReplacements != 1 || !operation->planned ||
        !operation->preparedInput || !operation->encodedRequest || error.providerName.empty() ||
        error.requestId != ndn::Name(operation->coreRequestId) ||
        !operation->planned->sealed.core.offerDigestByProvider.count(error.providerName.toUri()) ||
        std::chrono::steady_clock::now() + std::chrono::milliseconds(operation->options.ackTimeoutMs) >= operation->deadline)
      return false;
    auto excluded = error.providerName.toUri();
    if (error.message.rfind(detail::PIPELINE_INPUT_TIMEOUT, 0) == 0) {
      if (error.code != Code::ProviderFailure || operation->acceptedTokenIds.empty() ||
          operation->planned->terminalProvider != excluded) {
        return false;
      }
      const auto source = detail::missingActivationProvider(
        operation->planned->sealed, excluded, error.message);
      if (!source) {
        return false;
      }
      excluded = *source;
    }
    oldRequest = operation->coreRequestId;
    oldConversationTurn = operation->conversationTurn;
    conversations = operation->conversations;
    recovery = {operation->generationId, oldRequest,
      operation->requestId + "/recovery/" + std::to_string(NEXT_REQUEST_ID.fetch_add(1)),
      operation->encodedRequest->inputManifestDigest, operation->planned->sealed.planDigest,
      excluded, operation->acceptedTokenIds};
    input = operation->input;
    input.payload = operation->preparedInput->payload;
    input.taskName = operation->preparedInput->taskName;
    automaticShapeSeed = operation->preparedInput->automaticShapeSeed;
    for (const auto& scope : operation->planned->corePlan.keyScopes) oldScopes.push_back(scope.name);
  }
  const auto providers = candidateProviderUris(operation->options.providerNames);
  const auto inventory = candidateArtifactInventoryFor(
    operation->runtime.get(), operation->splitterIdentity);
  const auto probeAllowlist = candidateProbeAllowlistFor(
    operation->runtime.get(), operation->splitterIdentity,
    operation->options.providerNames);
  auto encoded = detail::encodeNativeRequestEnvelopeForRuntime(operation->model, input, *operation->requestContract,
    recovery.recoveryRequestId, 2, operation->wireDeadlineMs, recovery,
    providers, inventory, probeAllowlist,
    operation->runtime ? operation->runtime->requesterIdentity : std::string{},
    operation->runtime ? operation->runtime->optionsTransport : std::string("INLINE"),
    operation->options.workStatistics, automaticShapeSeed);
  const auto replacementRequest = recovery.recoveryRequestId;
  const auto excludedProvider = recovery.failedProvider;
  const auto acceptedPrefixSize = recovery.committedTokenIds.size();
  if (oldConversationTurn && conversations) {
    try {
      replacementConversationTurn = conversations->replaceAttempt(
        *oldConversationTurn, recovery.recoveryRequestId, encoded.requestContractDigest);
    }
    catch (const std::exception&) {
      throw NativeDiError("NATIVE_CONVERSATION_REPLACEMENT_FAILED", "conversation", "replacement",
        "conversation turn replacement was rejected", operation->requestId, sourceAttempt);
    }
  }
  bool installedReplacement = false;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (!operation->cancelled->load() && operation->attempt == sourceAttempt &&
        !operation->replacementStarted) {
      operation->options.generation->committedPrefixTokenIds = recovery.committedTokenIds;
      operation->coreRequestId = recovery.recoveryRequestId;
      operation->recovery = std::move(recovery);
      operation->encodedRequest = std::move(encoded);
      operation->replacementStarted = true;
      operation->attempt = 2;
      if (replacementConversationTurn) {
        operation->conversationTurn = std::move(replacementConversationTurn);
      }
      operation->phase = DiRequestPhase::New;
      oldRecovery = operation->recoveryExpectations;
      cancelOldRecovery = std::move(operation->cancelRecoveryRetry);
      cancelOldRefresh = std::move(operation->cancelProbeRefresh);
      operation->recoveryExpectations.reset();
      operation->recoveryReadyByRole.clear();
      operation->recoveryPending = false;
      operation->recoveryActivated = false;
      operation->planned.reset();
      operation->coreActive = false;
      operation->options.stream->attemptEpoch = operation->options.stream->streamEpoch = 2;
      operation->options.stream->allowReplacement = false;
      operation->options.stream->maxReplacements = 0;
      installedReplacement = true;
    }
  }
  if (!installedReplacement) {
    if (replacementConversationTurn && conversations) {
      const NativeDiError stale(
        "NATIVE_CONVERSATION_REPLACEMENT_CANCELLED", "conversation", "replacement",
        "conversation replacement became terminal before installation", operation->requestId,
        sourceAttempt);
      conversations->abortTurn(*replacementConversationTurn, stale);
    }
    return false;
  }
  logRuntimeEvidence("NDNSF_DI_NATIVE_REQUEST_REPLACEMENT requestId=" + operation->requestId +
    " previousCoreRequestId=" + oldRequest + " replacementCoreRequestId=" + replacementRequest +
    " excludedProvider=" + excludedProvider +
    " acceptedPrefixTokens=" + std::to_string(acceptedPrefixSize));
  const auto user = operation->user;
  if (cancelOldRecovery) cancelOldRecovery();
  if (cancelOldRefresh) cancelOldRefresh();
  user->postToIo([user, owner = operation->ownerLease, oldRequest, oldRecovery,
                  oldScopes = std::move(oldScopes)] {
    const ndn::Name id(oldRequest);
    publishRecoveryCancellation(user, oldRecovery);
    user->CancelCollaboration(id);
    for (const auto& scope : oldScopes) user->clearVerifiedCollaborationData(id, scope);
  });
  beginCoreRequest(operation);
  return true;
}

void
awaitCoreRequestBootstrap(
  const std::shared_ptr<NativeInferenceHandle::Operation>& operation, std::uint64_t sourceAttempt,
  std::function<void()> ready, bool queryMissingStatus = true)
{
  operation->user->postToIo([operation, sourceAttempt,
                             ready = std::move(ready), queryMissingStatus] () mutable {
    try {
      {
        std::lock_guard<std::mutex> lock(operation->mutex);
        if (operation->cancelled->load() || operation->phase == DiRequestPhase::Terminal ||
            operation->attempt != sourceAttempt)
          return;
      }
      // ServiceUser starts NAC-ABE and Controller permission discovery
      // asynchronously. Do not invoke BeginCollaboration until the
      // protected requester can pass its admission checks. Retry
      // through the operation owner rather than sleeping or blocking the Face
      // I/O thread. The original request deadline remains the only budget.
      using BootstrapState = ndn_service_framework::ServiceUser::RequestBootstrapState;
      const auto bootstrap = operation->runtime ? operation->user->checkRequestBootstrap(
        ndn::Name(operation->runtime->contract.serviceName), operation->options.providerNames,
        queryMissingStatus, false) : BootstrapState::READY;
      if (bootstrap == BootstrapState::REVOKED)
        throw NativeDiError("NATIVE_REQUEST_AUTHORITY_WITHDRAWN", "authorization", "bootstrap",
          "Controller withdrew Requester authority for " + operation->runtime->contract.serviceName,
          operation->requestId, sourceAttempt);
      if (bootstrap == BootstrapState::WAITING) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= operation->deadline)
          throw NativeDiError("NATIVE_REQUEST_BOOTSTRAP_TIMEOUT", "authorization",
            "bootstrap", "Core authorization bootstrap did not become ready before the request deadline",
            operation->requestId, sourceAttempt);
        auto ticket = operation->operationRuntime->acquire();
        auto cancelRetry = operation->operationRuntime->scheduleAt(
          ticket, std::min(operation->deadline, now + std::chrono::milliseconds(20)),
          [operation, sourceAttempt, ready = std::move(ready)] () mutable {
            {
              std::lock_guard<std::mutex> lock(operation->mutex);
              // The timer has fired and is no longer cancellable. Clear the
              // stale cancellation closure before posting the next probe.
              operation->cancelBootstrapRetry = {};
              if (operation->cancelled->load() || operation->phase == DiRequestPhase::Terminal ||
                  operation->attempt != sourceAttempt)
                return;
            }
            awaitCoreRequestBootstrap(operation, sourceAttempt,
                                      std::move(ready), false);
          });
        bool retainRetry = false;
        {
          std::lock_guard<std::mutex> lock(operation->mutex);
          if (!operation->cancelled->load() && operation->phase != DiRequestPhase::Terminal &&
              operation->attempt == sourceAttempt) {
            operation->cancelBootstrapRetry = cancelRetry;
            retainRetry = true;
          }
        }
        if (!retainRetry)
          cancelRetry();
        return;
      }
      ready();
    }
    catch (const NativeDiError& error) { failOperation(operation, error, sourceAttempt); }
    catch (const std::exception& error) { failOperation(operation, NativeDiError(
      "NATIVE_REQUEST_BEGIN_FAILED", "runtime", "bootstrap",
      std::string("Core bootstrap wait failed: ") + error.what(),
      operation->requestId, sourceAttempt), sourceAttempt); }
    catch (...) { failOperation(operation, NativeDiError(
      "NATIVE_REQUEST_BEGIN_FAILED", "runtime", "bootstrap", "Core bootstrap wait failed",
      operation->requestId, sourceAttempt), sourceAttempt); }
  });
}

void
beginCoreRequest(const std::shared_ptr<NativeInferenceHandle::Operation>& operation)
{
  const auto sourceAttempt = operation->attempt;
  const auto coreRequestId = operation->coreRequestId;
  awaitCoreRequestBootstrap(operation, sourceAttempt,
    [operation, sourceAttempt, coreRequestId] {
    try {
      {
        std::lock_guard<std::mutex> lock(operation->mutex);
        if (operation->cancelled->load() || operation->attempt != sourceAttempt) return;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          operation->deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= static_cast<std::int64_t>(operation->options.ackTimeoutMs))
          throw NativeDiError("NATIVE_REQUEST_TIMEOUT", "local", "begin",
            "request budget cannot accommodate the ACK window", operation->requestId, operation->attempt);
        // A missing peer must leave time to send Selection to the entire ACK set.
        operation->selectionProbeDeadline = std::chrono::steady_clock::now() +
          ndn_service_framework::detail::ExclusiveAck::MAX_WAIT - std::chrono::milliseconds(500);
        operation->coreOptions = operation->options;
        operation->coreOptions.timeoutMs = static_cast<std::uint64_t>(remaining);
        logRuntimeEvidence("NDNSF_DI_NATIVE_CORE_TIMER requestId=" + operation->requestId +
          " attempt=" + std::to_string(operation->attempt) + " timeout_ms=" +
          std::to_string(operation->coreOptions.timeoutMs) + " ack_timeout_ms=" +
          std::to_string(operation->coreOptions.ackTimeoutMs) + " budget_remaining_ms=" +
          std::to_string(remaining));
        operation->phase = DiRequestPhase::Requesting;
        operation->coreActive = true;
      }
      ndn_service_framework::CollaborationAckCoverageHandler ackCoverage;
      if (!operation->options.providerNames.empty()) {
        const auto expectedProviders = operation->options.providerNames;
        ackCoverage = [expectedProviders] (
            const std::vector<ndn_service_framework::AckSelectionCandidate>& candidates) {
          // An explicit Provider list is the native request's fixed candidate
          // set.  Close only after every candidate has produced an already
          // authenticated successful ACK.  This is an early-close hint only;
          // Core still freezes the immutable ACK_CLOSED snapshot and the DI
          // planner still performs Selection and role validation afterwards.
          return std::all_of(expectedProviders.begin(), expectedProviders.end(),
            [&candidates] (const ndn::Name& expectedProvider) {
              return std::any_of(candidates.begin(), candidates.end(),
                [&expectedProvider] (const auto& candidate) {
                  return candidate.providerName == expectedProvider &&
                         candidate.ack.getStatus();
                });
            });
        };
      }
      const auto ackClosed = [operation, sourceAttempt, coreRequestId](const ndn_service_framework::CollaborationAckClosure& closure) {
        const auto decodeCache = std::make_shared<NativeOfferDecodeCache>();
        using Resume = std::function<void(std::shared_ptr<NativePlacementProbeRoundV1>,
                                          std::shared_ptr<NativePlannedRequest>)>;
        auto resume = std::make_shared<Resume>();
        const std::weak_ptr<Resume> weakResume = resume;
        struct OfferFetchState
        {
          std::mutex mutex;
          std::size_t pending = 0;
          bool launching = true;
          bool resumed = false;
          std::map<std::string, std::string> objects;
        };
        auto offerFetches = std::make_shared<OfferFetchState>();
        *resume = [operation, sourceAttempt, coreRequestId, closure, weakResume, decodeCache,
                   offerFetches](
            std::shared_ptr<NativePlacementProbeRoundV1> probeRound,
            std::shared_ptr<NativePlannedRequest> frozen) {
          const auto continuation = weakResume.lock();
          if (!continuation) return;
          enqueueOperation(operation, [operation, sourceAttempt, coreRequestId,
                                       closure, probeRound, frozen, continuation, decodeCache,
                                       offerFetches] {
          std::shared_ptr<const NativeRequestRuntime> runtime;
          NativeRequestOptions coreOptions;
          std::shared_ptr<const NativeInspectedModel> inspected;
          std::shared_ptr<const CooperativeModelSplitStrategy> cooperativeSplitter;
          std::shared_ptr<const CooperativePlacementStrategy> cooperativePlacement;
          std::shared_ptr<NativeRequestPreparation> preparation;
          std::shared_ptr<const NativeOfferAdmission> admission;
          std::shared_ptr<NativeConversationCoordinator> conversations;
          std::optional<NativeConversationTurn> conversationTurn;
          bool firstPlanningEntry = false;
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            if (operation->cancelled->load() || operation->attempt != sourceAttempt)
              return;
            if (operation->phase == DiRequestPhase::Requesting) {
              operation->phase = DiRequestPhase::Planning;
              firstPlanningEntry = true;
            }
            else if (operation->phase != DiRequestPhase::Planning) {
              return;
            }
            runtime = operation->runtime;
            coreOptions = operation->coreOptions;
            inspected = operation->inspected;
            cooperativeSplitter = operation->cooperativeSplitter;
            cooperativePlacement = operation->cooperativePlacement;
            preparation = operation->preparation;
            admission = operation->admission;
            conversations = operation->conversations;
            conversationTurn = operation->conversationTurn;
          }
          if (firstPlanningEntry) {
            std::ostringstream record;
            record << "NDNSF_DI_NATIVE_ACK_CLOSED"
                   << " requestId=" << operation->requestId
                   << " attemptEpoch=" << sourceAttempt
                   << " epochMs=" << std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count()
                   << " ackDigest=" << closure.digest
                   << " coreRequestId=" << coreRequestId;
            logRuntimeEvidence(record.str());
          }
          NativeRequestControl control{coreRequestId, sourceAttempt, operation->deadline,
            [flag = operation->cancelled] { return flag->load(); },
            operation->options.workStatistics, operation->publicRequestId};
          if (!runtime || !inspected || !cooperativeSplitter || !cooperativePlacement ||
              !preparation || !admission)
            throw NativeDiError("NATIVE_REQUEST_PLANNING_INPUT_MISSING", "planning", "ACK_CLOSED",
              "native planning inputs were not published before ACK closure", operation->requestId,
              sourceAttempt);
          const auto phaseConversationId = conversationTurn ?
            conversationTurn->parent.conversationId : std::string("none");
          const auto phaseContextEpoch = conversationTurn ?
            std::to_string(conversationTurn->parent.parentContextEpoch) : std::string("none");
          const std::vector<std::pair<std::string, std::string>> planPhaseFields = {
            {"executionRole", "requester"},
            {"conversationId", phaseConversationId},
            {"contextEpoch", phaseContextEpoch},
            {"inferenceEpoch", std::to_string(sourceAttempt)}};
          if (!frozen) {
            logRuntimePhase("di-cli", "planBegin", operation->requestId,
                            std::to_string(sourceAttempt), planPhaseFields);
          }
          const auto encoded = [&] {
            std::lock_guard<std::mutex> lock(operation->mutex);
            if (operation->cancelled->load() || operation->attempt != sourceAttempt ||
                operation->phase != DiRequestPhase::Planning || !operation->encodedRequest)
              throw NativeDiError("NATIVE_REQUEST_STALE", "planning", "ACK_CLOSED",
                "native planning callback became stale before request snapshot", operation->requestId,
                sourceAttempt);
            return *operation->encodedRequest;
          }();
          std::optional<NativeRequestRuntime> planningRuntime;
          if (!operation->chatCacheHint.empty()) {
            planningRuntime.emplace(*runtime);
            planningRuntime->queryChatCacheHint = [user = operation->user, runtime,
                token = operation->chatCacheHint](const auto& offers, const auto& role,
                                                   const auto& requestControl) {
              return queryLlamaChatCacheHint(user, *runtime, token, offers, role, requestControl);
            };
          }
          if (operation->advice) {
            if (!planningRuntime) planningRuntime.emplace(*runtime);
            planningRuntime->advice = operation->advice;
          }
          {
            std::lock_guard<std::mutex> lock(offerFetches->mutex);
            if (!offerFetches->objects.empty()) {
              if (!planningRuntime) planningRuntime.emplace(*runtime);
              planningRuntime->placementOfferObjects = offerFetches->objects;
            }
          }
          auto planned = frozen ? std::move(*frozen) : planNativeRequestCooperative(
            planningRuntime ? *planningRuntime : *runtime,
            coreOptions, *inspected, encoded,
            *cooperativeSplitter, *cooperativePlacement, *preparation, *admission,
            closure, control, operation->wireDeadlineMs, operation->cancelled,
            conversationTurn ? &*conversationTurn : nullptr, probeRound.get(), decodeCache.get());
          if (!frozen) {
            logRuntimePhase("di-cli", "planEnd", operation->requestId,
                            std::to_string(sourceAttempt), planPhaseFields);
          }
          if (planned.placementProbeIntent) {
            const std::uint32_t nextRound = !planned.placementProbeIntent->repoSource.empty()
              ? 0 : probeRound ? probeRound->roundCount + 1 : 1;
            if (nextRound > 2)
              throw NativeDiError("NATIVE_PLACEMENT_PROBE_REPEATED", "planning",
                "targeted-probe", "placement requested more than two probe rounds",
                operation->requestId, sourceAttempt);
            const bool hasDeadline =
              planned.placementDeadline != std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();
            const auto remainingPolicy = (hasDeadline && planned.placementDeadline > now)
              ? (planned.placementDeadline - now)
              : std::chrono::steady_clock::duration::zero();
            dispatchPlacementProbeIntent(operation, *planned.placementProbeIntent,
              std::move(planned.placementProbeCacheContext),
              [continuation, hasDeadline, remainingPolicy,
               previous = probeRound, nextRound](NativePlacementProbeRoundV1 round) {
                round.placementDeadline = hasDeadline
                  ? (std::chrono::steady_clock::now() + remainingPolicy)
                  : std::chrono::steady_clock::time_point{};
                round.previousRound = previous;
                round.roundCount = nextRound;
                (*continuation)(std::make_shared<NativePlacementProbeRoundV1>(
                  std::move(round)), nullptr);
              });
            return;
          }
          if (planned.followUp) {
            using namespace std::chrono;
            auto& follow = *planned.followUp;
            const auto now = steady_clock::now();
            const auto timestamp = static_cast<std::uint64_t>(duration_cast<milliseconds>(
              system_clock::now().time_since_epoch()).count());
            if (!frozen && !follow.intent.observers.empty()) {
              // Use the existing ACK deadline. A slow peer must not hold Selection open.
              const auto end = [&] {
                std::lock_guard<std::mutex> lock(operation->mutex);
                return operation->selectionProbeDeadline;
              }();
              const auto deadline = std::min(end, now + milliseconds(250));
              if (now < deadline) {
                follow.evidence["started_at_ms"] = timestamp;
                auto saved = std::make_shared<NativePlannedRequest>(std::move(planned));
                dispatchPlacementProbeIntentOnce(operation, saved->followUp->intent,
                  saved->placementProbeCacheContext, deadline, sourceAttempt, true,
                  [continuation, saved](NativePlacementProbeRoundV1 measured) {
                    (*continuation)(std::make_shared<NativePlacementProbeRoundV1>(
                      std::move(measured)), saved);
                  });
                return;
              }
              follow.evidence["status"] = "DEADLINE";
            }
            else if (frozen) {
              const auto& ctx = *planned.placementProbeCacheContext;
              const auto& snapshot = ctx.placementObservationSnapshot;
              NativePlacementObservationSnapshotV4 separate;
              separate.value = {{"provider_offers", snapshot.at("provider_offers")},
                                {"eligible_link_observations", NativeJson::array()}};
              separate.expiresAtMs = snapshot.at("expires_at_ms").get<std::uint64_t>();
              if (separate.expiresAtMs <= timestamp) {
                follow.evidence["status"] = "EXPIRED";
              }
              else {
                try {
                  const auto admitted = mergeNativePlacementProbeRoundV1(
                    separate, *probeRound, ctx, timestamp);
                  follow.evidence["observations"] = admitted.value.at("eligible_link_observations");
                  follow.evidence["status"] = probeRound->responseByObserver.empty()
                    ? "NO_RESPONSE" : "RETURNED";
                }
                catch (const std::invalid_argument&) {
                  // No samples from an invalid round enter either snapshot.
                  follow.evidence["status"] = "REJECTED";
                }
              }
            }
            else {
              follow.evidence["status"] = "NOT_REQUESTED";
            }
            follow.evidence["finished_at_ms"] = timestamp;
            logRuntimeEvidence("NDNSF_DI_SAMPLING_FOLLOWUP requestId=" + control.requestId +
              " evidenceJson=" + nativeCanonicalJson(follow.evidence));
            planned.followUp.reset();
            planned.placementProbeCacheContext.reset();
          }
          std::shared_ptr<NativeExecutionLeaseTransaction> executionLeases;
          if (!planned.executionLeaseBootByProvider.empty() || runtime->conflictAdmission) {
            executionLeases = std::make_shared<NativeExecutionLeaseTransaction>(
              operation->user, runtime->conflictAdmission);
            executionLeases->acquire(planned, closure, control);
          }
          std::optional<NativeConversationTurn> plannedConversationTurn = conversationTurn;
          if (plannedConversationTurn && conversations) {
            if (plannedConversationTurn->attempt == 2) {
              plannedConversationTurn = conversations->bindAttemptPlanRoleMap(
                *plannedConversationTurn, planned.sealed.core.assignment.providerByRole);
            }
            else if (plannedConversationTurn->protectedKvReferences) {
              plannedConversationTurn = conversations->bindRecoveryPlanRoleMap(
                *plannedConversationTurn, planned.sealed.core.assignment.providerByRole);
            }
            else if (plannedConversationTurn->parent.planRoleMapDigest.empty()) {
              plannedConversationTurn = conversations->bindInitialPlanRoleMap(
                *plannedConversationTurn, planned.sealed.core.assignment.providerByRole);
            }
            if (planned.grantLease) {
              plannedConversationTurn->grantLease = planned.grantLease;
              // The coordinator owns the process-local lease. It is bound
              // before the Core commit so a stale operation cannot publish a
              // plan that has no matching local authorization state.
              conversations->bindGrantLease(*plannedConversationTurn, *planned.grantLease);
            }
          }
          const auto expectedRecovery = planned.recoveryExpectations.empty() ? nullptr :
            std::make_shared<const std::map<std::string, NativeConversationRecoveryExpectationV1>>(
              planned.recoveryExpectations);
          const auto corePlan = planned.corePlan;
          const auto sealedPlanDigest = planned.sealed.planDigest;
          const auto manifestDigest = planned.sealed.core.artifacts.manifestDigest;
          const auto manifestJson = planned.sealed.core.artifacts.canonicalManifestJson;
          // Only a committed plan can attest which roles should have executed.
          // Capture the immutable contracts before moving the plan to the operation.
          std::string selectedRoles;
          if (operation->options.workStatistics && isRuntimeEvidenceEnabled()) {
            const auto& core = planned.sealed.core;
            auto rows = NativeJson::array();
            for (const auto& [key, role] : core.roleContracts()) {
              const auto& provider = core.assignment.providerByRole.at(key);
              const auto boot = planned.executionLeaseBootByProvider.find(provider);
              rows.push_back({{"role", key}, {"rank", role.rank}, {"provider", provider},
                {"tensorRank", role.tensorParallelRank}, {"tensorDegree", role.tensorParallelDegree},
                {"boot", boot != planned.executionLeaseBootByProvider.end() ? boot->second : ""},
                {"begin", role.layerBegin}, {"end", role.layerEnd},
                {"artifact", role.artifactDigest}, {"manifest", role.modelManifestDigest},
                {"graph", role.graphDigest}});
            }
            selectedRoles = nativeCanonicalJson(rows);
          }
          bool published = false;
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            const bool sameTurn = (!conversationTurn && !operation->conversationTurn) ||
              (conversationTurn && operation->conversationTurn &&
               conversationTurn->ticket == operation->conversationTurn->ticket &&
               conversationTurn->attempt == operation->conversationTurn->attempt &&
               conversationTurn->requestId == operation->conversationTurn->requestId);
            if (!operation->cancelled->load() && operation->attempt == sourceAttempt &&
                operation->phase == DiRequestPhase::Planning && sameTurn) {
              operation->planned = std::move(planned);
              operation->recoveryExpectations = expectedRecovery;
              operation->recoveryReadyByRole.clear();
              operation->recoveryPending = bool(expectedRecovery);
              operation->recoveryActivated = false;
              if (plannedConversationTurn)
                operation->conversationTurn = std::move(plannedConversationTurn);
              published = true;
            }
          }
          if (!published) {
            if (plannedConversationTurn && conversations) {
              const NativeDiError stale(
                "NATIVE_CONVERSATION_PLAN_CANCELLED", "conversation", "planning",
                "conversation turn became terminal before plan publication", operation->requestId,
                sourceAttempt);
              conversations->abortTurn(*plannedConversationTurn, stale);
            }
            return;
          }
          operation->user->postToIo([operation, sourceAttempt, coreRequestId,
                                    digest = closure.digest, plan = corePlan,
                                    sealedPlanDigest, manifestDigest, manifestJson,
                                    selectedRoles = std::move(selectedRoles),
                                    confirmDrain = runtime->requireResourceEvidence ||
                                                   bool(runtime->conflictAdmission),
                                    executionLeases = std::move(executionLeases)] {
            try {
              {
                std::lock_guard<std::mutex> lock(operation->mutex);
                if (operation->cancelled->load() || operation->attempt != sourceAttempt) return;
              }
              if (std::chrono::steady_clock::now() >= operation->deadline)
                throw NativeDiError("NATIVE_REQUEST_TIMEOUT", "local", "commit",
                  "request expired before commit", operation->requestId, operation->attempt);
              if (!operation->user->CommitCollaborationPlan(ndn::Name(coreRequestId), digest, plan))
                throw std::runtime_error("Core rejected the sealed plan");
              if (executionLeases) executionLeases->submitted();
              {
                std::ostringstream record;
                record << "NDNSF_DI_NATIVE_SELECTION_COMMITTED"
                       << " requestId=" << operation->requestId
                       << " attemptEpoch=" << sourceAttempt
                       << " epochMs=" << std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch()).count()
                       << " planDigest=" << sealedPlanDigest
                       << " ackDigest=" << digest
                       << " coreRequestId=" << coreRequestId;
                if (!selectedRoles.empty())
                  record << " selectedRolesJson=" << selectedRoles;
                if (!manifestJson.empty())
                  record << " manifestDigest=" << manifestDigest
                         << " manifestJson=" << manifestJson;
                logRuntimeEvidence(record.str());
              }
              bool recover = false;
              std::shared_ptr<ExactRetentionSettlement> exactRetention;
              {
                std::lock_guard<std::mutex> lock(operation->mutex);
                if (!operation->cancelled->load() && operation->attempt == sourceAttempt) {
                  operation->phase = DiRequestPhase::Committed;
                  if (confirmDrain)
                    operation->completionLeaseTransaction = executionLeases;
                  recover = operation->recoveryPending;
                  if (std::any_of(plan.keyScopes.begin(), plan.keyScopes.end(), [](const auto& key) {
                        return key.name == detail::NATIVE_EXACT_RETENTION_SCOPE;
                      })) {
                    exactRetention = std::make_shared<ExactRetentionSettlement>();
                    for (const auto& role : plan.roles) {
                      if (role.terminalResponseOwner) exactRetention->terminalRole = role.role;
                      const auto& producer =
                        operation->planned->sealed.core.assignment.providerByRole.at(role.role);
                      exactRetention->targets.emplace(role.role, std::make_pair(ndn::Name(producer),
                        detail::NativeCancellationBinding{coreRequestId, sourceAttempt, role.role,
                                                          sealedPlanDigest}));
                    }
                    if (exactRetention->targets.size() < 2 || exactRetention->terminalRole.empty())
                      throw std::runtime_error("DI_EXACT_RETENTION_PARTICIPANTS_INVALID");
                  }
                }
              }
              scheduleProbeRefresh(operation, sourceAttempt);
              scheduleTrainingProgressRefresh(operation, sourceAttempt);
              if (recover) enqueueOperation(operation, [operation, sourceAttempt] {
                pollConversationRecovery(operation, sourceAttempt);
              }, "recovery-ready");
              if (exactRetention)
                enqueueOperation(operation, [operation, exactRetention, sourceAttempt] {
                  pollExactRetention(operation, exactRetention, sourceAttempt);
                }, "exact-retention");
            }
            catch (const NativeDiError& error) { failOperation(operation, error, sourceAttempt); }
            catch (const std::exception& error) {
              // Keep the first Core boundary visible instead of replacing
              // all validation/publication errors with one opaque message.
              auto detail = std::string(error.what()).substr(0, 1024);
              std::replace(detail.begin(), detail.end(), '\n', ' ');
              std::replace(detail.begin(), detail.end(), '\r', ' ');
              failOperation(operation, NativeDiError(
                "NATIVE_REQUEST_COMMIT_FAILED", "runtime", "commit",
                "Core plan commit failed: " + detail,
                operation->requestId, sourceAttempt), sourceAttempt);
            }
            catch (...) { failOperation(operation, NativeDiError(
              "NATIVE_REQUEST_COMMIT_FAILED", "runtime", "commit", "Core plan commit failed",
              operation->requestId, sourceAttempt), sourceAttempt); }
          });
          }, "ACK_CLOSED", sourceAttempt, operation->adviceWorker);
        };
        auto maybeResume = [offerFetches, resume] {
          bool start = false;
          {
            std::lock_guard<std::mutex> lock(offerFetches->mutex);
            if (!offerFetches->resumed && !offerFetches->launching &&
                offerFetches->pending == 0) {
              offerFetches->resumed = true;
              start = true;
            }
          }
          if (start)
            (*resume)(nullptr, nullptr);
        };
        for (const auto& candidate : closure.candidates) {
          if (!candidate.ack.hasProviderCapabilityOffer())
            continue;
          const auto& capabilities = candidate.ack.getProviderCapabilityOffer();
          if (capabilities.hasField(NATIVE_PROVIDER_OFFER_V4_FIELD) ||
              !capabilities.hasField(NATIVE_PROVIDER_OFFER_V4_REF_FIELD))
            continue;
          const auto ref = parseNativeProviderOfferV4Reference(
            capabilities.getField(NATIVE_PROVIDER_OFFER_V4_REF_FIELD));
          if (!ref)
            continue;
          {
            std::lock_guard<std::mutex> lock(offerFetches->mutex);
            if (!offerFetches->objects.emplace(ref->digest, std::string{}).second)
              continue;
            // The offer object is a single NDN Data object; one lost Interest
            // must not erase the resource evidence needed by placement.  Send
            // a bounded set of concurrent fetch attempts and let any one fill
            // the immutable object entry before planning resumes.
            offerFetches->pending += 3;
          }
          const auto digest = ref->digest;
          const auto refName = ndn::Name(ref->name);
          const auto expectedSigner = candidate.providerName;
          const auto finish = [offerFetches, digest, maybeResume] {
            {
              std::lock_guard<std::mutex> lock(offerFetches->mutex);
              --offerFetches->pending;
            }
            maybeResume();
          };
          for (int attempt = 0; attempt < 3; ++attempt) {
            try {
              operation->user->fetchSignedAppData(
                refName, expectedSigner, 2000,
                [offerFetches, digest, finish] (const ndn::Data& data) {
                  const auto& content = data.getContent();
                  const std::string wire(reinterpret_cast<const char*>(content.value()),
                                         content.value_size());
                  {
                    std::lock_guard<std::mutex> lock(offerFetches->mutex);
                    if (!wire.empty() && nativePlanningDigest(wire) == digest)
                      offerFetches->objects[digest] = wire;
                  }
                  finish();
                },
                [finish] (const ndn::Name&, const std::string&) {
                  finish();
                });
            }
            catch (const std::exception&) {
              finish();
            }
          }
        }
        {
          std::lock_guard<std::mutex> lock(offerFetches->mutex);
          offerFetches->launching = false;
        }
        maybeResume();
      };
      const auto response = [operation, sourceAttempt](
        const ndn_service_framework::ResponseMessage& message) {
        // Core's stream completion callback owns final acceptance; an ordinary
        // Response must never bypass the accepted token/text transcript gate.
        if (operation->options.stream) return;
        enqueueOperation(operation, [operation, sourceAttempt, message] {
          std::string terminalProvider;
          std::string planDigest;
          std::string modelDigest;
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            if (operation->cancelled->load() || operation->attempt != sourceAttempt) return;
            if (operation->phase != DiRequestPhase::Committed || !operation->planned)
              throw std::runtime_error("response preceded plan commit");
            if (message.getStatus() &&
                operation->exactReleaseAuthorizedAttempt != operation->attempt &&
                std::any_of(operation->planned->corePlan.keyScopes.begin(),
                            operation->planned->corePlan.keyScopes.end(), [](const auto& key) {
                  return key.name == detail::NATIVE_EXACT_RETENTION_SCOPE;
                }))
              throw std::runtime_error("DI_EXACT_RETENTION_RESPONSE_BEFORE_RELEASE");
            terminalProvider = operation->planned->terminalProvider;
            planDigest = operation->planned->sealed.planDigest;
            modelDigest = operation->encodedRequest->modelIntentDigest;
          }
          if (std::chrono::steady_clock::now() >= operation->deadline)
            throw NativeDiError("NATIVE_REQUEST_TIMEOUT", "local", "response",
              "request expired before result decoding", operation->requestId, sourceAttempt);
          if (!message.getStatus()) {
            const auto& detail = message.getErrorInfo();
            throw NativeDiError("NATIVE_PROVIDER_FAILED", "provider", "response",
              detail.empty() ? "selected Provider returned a failure" :
                "selected Provider returned a failure: " + detail,
              operation->requestId, sourceAttempt);
          }
          if (message.getDataName().empty() || message.getSignerCertificate().empty() ||
              message.getWireDigest().empty() || !ndn::Name(terminalProvider).isPrefixOf(
                ndn::Name(message.getDataName())))
            throw NativeDiError("NATIVE_RESPONSE_BINDING_REJECTED", "provider", "response",
              "response lacks the terminal Provider transport binding", operation->requestId, sourceAttempt);
          auto adapter = operation->adapters->find(operation->model.adapterId);
          NativeInferenceResult result;
          if (operation->options.training) {
            // The Provider returns the encoded training result through the
            // terminal response path; the requester stores it verbatim.
            const auto payload = message.getPayload();
            result.payload.assign(payload.begin(), payload.end());
          }
          else {
            result.payload = adapter->decodeResult(message.getPayload());
          }
          if (operation->options.generation &&
              !operation->validateGenerationFinal(sourceAttempt, result.payload))
            return;
          result.modelDigest = std::move(modelDigest);
          result.planDigest = std::move(planDigest);
          settleExecutionLeases(operation, sourceAttempt);
          markTerminal(operation, NativeRequestStatus::Succeeded, nullptr, &result, sourceAttempt);
        }, "response", sourceAttempt);
      };
      const auto timeout = [operation, sourceAttempt](const ndn::Name&) {
        enqueueOperation(operation, [operation, sourceAttempt] {
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            if (operation->cancelled->load() || operation->attempt != sourceAttempt) return;
          }
          logRuntimeEvidence("NDNSF_DI_NATIVE_CORE_TIMEOUT requestId=" + operation->requestId +
            " attempt=" + std::to_string(sourceAttempt));
          throw NativeDiError("NATIVE_REQUEST_TIMEOUT", "local", "Core",
            "Core request deadline expired", operation->requestId, sourceAttempt);
        }, "Core-timeout", sourceAttempt);
      };
      ndn_service_framework::RequestCapabilities capabilities;
      capabilities.setField("NDNSF_DATA_V1", "required");
      if (operation->user->usesInvocationV3()) {
        capabilities.setField(ndn_service_framework::RequestCapabilities::EXCLUSIVE_ACK_FIELD,
                              "required");
      }
      else {
        // Offline V2 transports require an explicit scope for the discovery summary.
        capabilities.setField("RequestScopedConfidentialityV1", "required");
      }
      if (operation->options.requireTensorSegmentManifests) {
        capabilities.setField(
          ndn_service_framework::RequestCapabilities::INPUT_MANIFEST_V1_FIELD, "required");
        capabilities.setField(
          ndn_service_framework::RequestCapabilities::RESPONSE_MANIFEST_V1_FIELD, "required");
      }
      const bool generation = operation->options.generation && operation->options.generation->enabled;
      if (operation->user->usesInvocationV3())
        capabilities.setField(NATIVE_TENSOR_RECIPIENT_V1, "optional");
      else
        capabilities.setField("RequestScopedConfidentialityV1", "required");
      capabilities.setField(NATIVE_PROVIDER_TENSOR_TRANSPORT_V1_FIELD, "optional");
      capabilities.setField(NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_FIELD,
                            generation ? NATIVE_GENERATION_SEGMENT_MANIFEST_REQUEST : "optional");
      capabilities.setField(ndn_service_framework::RequestCapabilities::PUBLIC_REQUEST_ID_FIELD,
                            operation->publicRequestId);
      if (!operation->encodedRequest || !operation->encodedRequest->discoveryPayload)
        throw NativeDiError("NATIVE_REQUEST_CONTRACT_INVALID", "planning", "discovery",
                            "native offer summary is missing", operation->requestId, sourceAttempt);
      if (!operation->options.providerNames.empty() &&
          operation->options.providerNames.size() <= 16 &&
          !operation->encodedRequest->candidateArtifacts.empty() &&
          !operation->encodedRequest->candidateArtifactSetDigest.empty() &&
          !operation->encodedRequest->recovery) {
        capabilities.setField("DI_PLACEMENT_V4", "optional");
        capabilities.setField(NATIVE_COMPUTE_BENCHMARK_V1, "optional");
        operation->encodedRequest->computeBenchmarkRequested = true;
        const auto& acquisition = operation->runtime->storedAcquisition;
        if (acquisition && !acquisition->repoProvider.empty())
          capabilities.setField(NATIVE_REPO_PROBE_V1, ndn::Name(acquisition->repoProvider).toUri());
      }
      const auto streamEvent = [operation, sourceAttempt](const ndn::Buffer& bytes) {
        bool overflow = false;
        {
          std::lock_guard<std::mutex> lock(operation->mutex);
          if (operation->cancelled->load() || operation->attempt != sourceAttempt) {
            ++operation->staleCallbacks;
            return;
          }
          const auto capacity = operation->options.stream->callbackQueueCapacity;
          overflow = operation->queuedStreamEvents >= capacity || bytes.size() > (1U << 20);
          if (!overflow) ++operation->queuedStreamEvents;
        }
        if (overflow) {
          failOperation(operation, NativeDiError("StreamDeliveryOverflow", "local", "stream-accept",
            "stream callback queue capacity exceeded", operation->requestId, sourceAttempt));
          return;
        }
        enqueueOperation(operation, [operation, sourceAttempt, payload = std::vector<std::uint8_t>(bytes.begin(), bytes.end())] {
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            --operation->queuedStreamEvents;
          }
          if (operation->options.generation && !operation->acceptGenerationEvent(sourceAttempt, payload)) return;
          if (operation->options.generation) {
            bool terminalGeneration = false;
            {
              std::lock_guard<std::mutex> lock(operation->mutex);
              terminalGeneration = operation->conversationTurn.has_value() &&
                !operation->conversationCommitted &&
                operation->acceptedTerminalHint != "NONE";
            }
            if (terminalGeneration) {
              // Provider conversation promotion is intentionally gated before
              // the terminal response.  The accepted terminal token event is
              // therefore the first requester boundary with a complete
              // generation prefix from which the checkpoint can be built.
              commitConversationTurn(operation);
            }
          }
          if (operation->cancelled->load()) return;
          NativeInferenceEvent observed;
          observed.requestId = operation->requestId;
          observed.payload = payload;
          observed.terminal = false;
          publishEvent(operation, std::move(observed), true);
          if (operation->options.outputMode == FULL_WITH_PROGRESS)
            return;
          std::string conversationId = "none";
          std::string contextEpoch = "none";
          std::size_t tokenIndex = 0;
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            if (operation->conversationTurn) {
              conversationId = operation->conversationTurn->parent.conversationId;
              contextEpoch = std::to_string(
                operation->conversationTurn->parent.parentContextEpoch);
            }
            tokenIndex = operation->acceptedTokenIds.size();
          }
          logRuntimePhase(
            "di-cli", "tokenDelivered", operation->requestId,
            std::to_string(sourceAttempt),
            {{"executionRole", "requester"},
             {"conversationId", conversationId},
             {"contextEpoch", contextEpoch},
             {"inferenceEpoch", std::to_string(sourceAttempt)},
             {"tokenIndex", std::to_string(tokenIndex)}});
          try {
            if (operation->options.onGenerationEvent) operation->options.onGenerationEvent(payload);
          }
          catch (...) {
            throw NativeDiError("StreamCallbackFailed", "local", "stream-callback",
              "application stream callback failed", operation->requestId, sourceAttempt);
          }
        }, "stream-event");
      };
      const auto streamComplete = [operation, sourceAttempt](const ndn::Buffer& bytes) {
        logRuntimePhase("di-cli", "finalResponseReceived", operation->requestId,
          std::to_string(sourceAttempt), {{"executionRole", "requester-completion"}});
        enqueueOperation(operation, [operation, sourceAttempt, payload = std::vector<std::uint8_t>(bytes.begin(), bytes.end())] {
          logRuntimePhase("di-cli", "finalResponseProcessingBegin", operation->requestId,
            std::to_string(sourceAttempt), {{"executionRole", "requester-completion"}});
          if (operation->options.generation && !operation->validateGenerationFinal(sourceAttempt, payload)) return;
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            if (operation->cancelled->load() || operation->attempt != sourceAttempt) return;
            if (!operation->planned) throw std::runtime_error("stream final preceded sealed plan");
          }
          NativeInferenceResult result;
          result.payload = operation->adapters->find(operation->model.adapterId)->decodeResult(payload);
          result.modelDigest = operation->encodedRequest->modelIntentDigest;
          result.planDigest = operation->planned->sealed.planDigest;
          if (std::chrono::steady_clock::now() >= operation->deadline)
            throw NativeDiError("NATIVE_REQUEST_TIMEOUT", "local", "stream-final",
              "request expired during stream result decoding", operation->requestId, sourceAttempt);
          logRuntimePhase("di-cli", "finalResponseProcessingEnd", operation->requestId,
            std::to_string(sourceAttempt), {{"executionRole", "requester-completion"}});
          bool needsConversationCommit = false;
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            needsConversationCommit = operation->conversationTurn.has_value() &&
              !operation->conversationCommitted;
          }
          if (needsConversationCommit) {
            commitConversationTurn(operation);
          }
          settleExecutionLeases(operation, sourceAttempt);
          markTerminal(operation, NativeRequestStatus::Succeeded, nullptr, &result);
        }, "stream-final");
      };
      const auto streamError = [operation, sourceAttempt](const ndn_service_framework::StreamedInvocationError& error) {
        enqueueOperation(operation, [operation, sourceAttempt, error] {
          {
            std::lock_guard<std::mutex> lock(operation->mutex);
            if (operation->cancelled->load() || operation->attempt != sourceAttempt) {
              ++operation->staleCallbacks;
              return;
            }
          }
          if (beginReplacement(operation, sourceAttempt, error)) return;
          throw NativeDiError("NATIVE_STREAM_FAILED", "provider", "stream",
            std::string("Core stream failed: ") + error.message,
            operation->requestId, sourceAttempt);
        }, "stream-error");
      };
      const auto& summary = *operation->encodedRequest->discoveryPayload;
      ndn::Buffer discoveryPayload(summary.begin(), summary.end());
      operation->user->BeginCollaborationWithProviders(ndn::Name(operation->runtime->contract.serviceName),
        ndn::Buffer(operation->encodedRequest->wire.begin(), operation->encodedRequest->wire.end()),
        static_cast<int>(operation->coreOptions.ackTimeoutMs),
        static_cast<int>(operation->coreOptions.timeoutMs), ackClosed, response, timeout,
        ndn::Name(coreRequestId), std::move(ackCoverage), capabilities, operation->options.stream,
        streamEvent, streamComplete, streamError, operation->options.providerNames,
        operation->controlStatistics, discoveryPayload, operation->forceExternalInput);
    }
    catch (const NativeDiError& error) { failOperation(operation, error, sourceAttempt); }
    catch (const std::exception& error) { failOperation(operation, NativeDiError(
      "NATIVE_REQUEST_BEGIN_FAILED", "runtime", "begin",
      std::string("Core request start failed: ") + error.what(),
      operation->requestId, sourceAttempt), sourceAttempt); }
    catch (...) { failOperation(operation, NativeDiError(
      "NATIVE_REQUEST_BEGIN_FAILED", "runtime", "begin", "Core request start failed",
      operation->requestId, sourceAttempt), sourceAttempt); }
  });
}

// Serial dispatch driver, run on the executor worker or the unit-test pump.
// The absolute per-request deadline is checked before any stage work: work
// that can no longer finish inside the request budget is refused and the
// operation fails once with NATIVE_REQUEST_TIMEOUT.  Orchestration stages
// (CD-013 preparation, Core BeginCollaboration, planning, commit) link into
// this driver when a complete NativeRequestRuntime is configured.  The
// constructor used by compatibility/component tests has no runtime and keeps
// the structured not-ready failure instead of claiming a synthetic success.
bool
requiresExternalInvocationInput(const NativeInferenceHandle::Operation& operation,
                               const NativePreparedInput& input)
{
  const auto limit = operation.options.maxInlineInputBytes;
  if (!limit) return false;
  if (*limit == 0 ||
      (operation.options.stream && operation.options.outputMode != FULL_WITH_PROGRESS) ||
      operation.options.generation || operation.options.conversation || !operation.runtime ||
      operation.runtime->automaticShapeSeedFactory || !input.repositoryReference.empty())
    throw std::invalid_argument("protected input offload requires an ordinary inline request");
  return input.payload.size() > *limit;
}

void
dispatchOperation(const std::shared_ptr<NativeInferenceHandle::Operation>& operation,
                  const std::function<std::chrono::steady_clock::time_point()>& now)
{
  bool expired = false;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (operation->cancelled->load() || operation->phase != DiRequestPhase::New) {
      // cancel/close won the race: consume the late dispatch, do not resurrect.
      ++operation->staleCallbacks;
      return;
    }
    operation->phase = DiRequestPhase::PreparingInput;
    expired = now() >= operation->deadline;
  }
  if (expired) {
    failOperation(operation, NativeDiError(
      "NATIVE_REQUEST_TIMEOUT", "local", "request",
      "native request budget expired before dispatch", operation->requestId,
      operation->attempt));
    return;
  }
  if (operation->preparation) {
    NativePreparedInput prepared;
    bool forceExternal = false;
    try {
      const auto& input = operation->input;
      const auto& options = operation->options;
      if ((input.transportMode == NativeInputTransportMode::Inline &&
           !input.repositoryReference.empty()) ||
          (input.transportMode == NativeInputTransportMode::RepositoryReference &&
           input.repositoryReference.empty()))
        throw std::invalid_argument("native input transport and reference disagree");
      if (input.transportMode != NativeInputTransportMode::Inline &&
          input.transportMode != NativeInputTransportMode::RepositoryReference)
        throw std::invalid_argument("native input transport is invalid");
      if (!options.taskName.empty() && !input.taskName.empty() &&
          options.taskName != input.taskName)
        throw std::invalid_argument("request task names disagree");
      prepared = operation->preparation->prepareInput(
        operation->model, options.taskName.empty() ? input.taskName : options.taskName,
        input.inputSchemaDigest, input.optionsSchemaDigest, input.payload,
        input.repositoryReference, operation->deadline);
      if (operation->runtime && operation->runtime->chatCacheHints &&
          prepared.repositoryReference.empty()) {
        auto tensors = decodeTensorBundle(prepared.payload, options.workStatistics);
        if (tensors.size() != 1 || tensors.front().name != "chat_request" ||
            tensors.front().elementType != TensorElementType::UInt8 ||
            tensors.front().shape.size() != 1 || tensors.front().payload.size() > (1U << 20))
          throw std::invalid_argument("LLAMA_CHAT_CACHE_HINT_INPUT_INVALID");
        auto& tensor = tensors.front();
        auto chat = nativeParseJson(std::string(tensor.payload.begin(), tensor.payload.end()), 32);
        if (!chat.is_object() || chat.contains(LLAMA_CACHE_HINT_INPUT_FIELD))
          throw std::invalid_argument("LLAMA_CHAT_CACHE_HINT_INPUT_INVALID");
        auto normalized = chat;
        const auto& runtime = *operation->runtime;
        if (runtime.chatCacheHints->normalize(normalized)) {
          const auto scope = NativeJson::array({runtime.requesterIdentity,
                                                runtime.contract.serviceName});
          operation->chatCacheHint = runtime.chatCacheHints->fingerprint(scope, normalized);
          chat[LLAMA_CACHE_HINT_INPUT_FIELD] = operation->chatCacheHint;
          const auto wire = nativeCanonicalJson(chat);
          tensor.payload.assign(wire.begin(), wire.end());
          tensor.shape.front() = static_cast<std::int64_t>(wire.size());
          prepared.payload = encodeTensorBundle(tensors, options.workStatistics);
        }
      }
      forceExternal = requiresExternalInvocationInput(*operation, prepared);
      if (operation->runtime && operation->runtime->automaticShapeSeedFactory) {
        if (!prepared.repositoryReference.empty())
          throw std::invalid_argument("automatic request has no shape binder or inline input");
        const auto cancelled = operation->cancelled;
        NativeRequestControl control{operation->coreRequestId, operation->attempt,
          operation->deadline, [cancelled] { return cancelled->load(); },
          operation->options.workStatistics};
        control.requireActive();
        prepared.automaticShapeSeed = operation->runtime->automaticShapeSeedFactory(
          prepared, options.generation, control);
        (void)nativeAutomaticShapeSeedToJson(*prepared.automaticShapeSeed);
        control.requireActive();
      }
    }
    catch (const NativeDiError&) { throw; }
    catch (const std::exception& error) {
      if (now() >= operation->deadline) {
        failOperation(operation, NativeDiError(
          "NATIVE_REQUEST_TIMEOUT", "local", "request",
          "native request budget expired during preparation", operation->requestId,
          operation->attempt));
        return;
      }
      failOperation(operation, NativeDiError(
        "NATIVE_INPUT_PREPARATION_FAILED", "planning", "prepareInput",
        std::string("native request input preparation failed: ") + error.what(),
        operation->requestId, operation->attempt));
      return;
    }
    // Encoding can invoke application adapters while close/cancel/deadline
    // runs concurrently. Only the pending operation may retain its output.
    {
      std::lock_guard<std::mutex> lock(operation->mutex);
      if (operation->cancelled->load()) {
        ++operation->staleCallbacks;
        return;
      }
      expired = now() >= operation->deadline;
      if (!expired) {
        operation->forceExternalInput = forceExternal;
        if (!operation->options.generation)
          std::vector<std::uint8_t>().swap(operation->input.payload);
        operation->preparedInput = std::move(prepared);
      }
    }
    if (expired) {
      failOperation(operation, NativeDiError(
        "NATIVE_REQUEST_TIMEOUT", "local", "request",
        "native request budget expired during preparation", operation->requestId,
        operation->attempt));
      return;
    }
  }
  if (operation->requestContract && operation->preparedInput) {
    auto input = operation->input;
    input.payload = operation->preparedInput->payload;
    input.taskName = operation->preparedInput->taskName;
    input.repositoryReference = operation->preparedInput->repositoryReference;
    if (!input.repositoryReference.empty())
      input.transportMode = NativeInputTransportMode::RepositoryReference;
    NativeEncodedRequest encoded;
    try {
      encoded = detail::encodeNativeRequestEnvelopeForRuntime(operation->model, input,
        *operation->requestContract, operation->coreRequestId, operation->attempt,
        operation->wireDeadlineMs, operation->recovery,
        candidateProviderUris(operation->options.providerNames),
        candidateArtifactInventoryFor(operation->runtime.get(),
                                      operation->splitterIdentity),
        candidateProbeAllowlistFor(operation->runtime.get(),
                                   operation->splitterIdentity,
                                   operation->options.providerNames),
        operation->runtime ? operation->runtime->requesterIdentity : std::string{},
    operation->runtime ? operation->runtime->optionsTransport : std::string("INLINE"),
    operation->options.workStatistics, operation->preparedInput->automaticShapeSeed,
    operation->options.training
      ? std::optional<NativeTrainingRequestBinding>(*operation->options.training)
      : std::nullopt,
    operation->options.trainingProgramMaterial);
    }
    catch (const std::exception& error) {
      std::string detail = "native request contract encoding failed";
      if (error.what() != nullptr && *error.what() != '\0')
        detail += ": " + std::string(error.what());
      failOperation(operation, NativeDiError(
        "NATIVE_REQUEST_CONTRACT_INVALID", "planning", "requestWire",
        detail, operation->requestId, operation->attempt));
      return;
    }
    {
      std::lock_guard<std::mutex> lock(operation->mutex);
      if (operation->cancelled->load()) {
        ++operation->staleCallbacks;
        return;
      }
      expired = now() >= operation->deadline;
      if (!expired) operation->encodedRequest = std::move(encoded);
    }
    if (expired) {
      failOperation(operation, NativeDiError(
        "NATIVE_REQUEST_TIMEOUT", "local", "request",
        "native request budget expired during encoding", operation->requestId, operation->attempt));
      return;
    }
  }
  if (operation->options.conversation) {
    if (!operation->runtime || !operation->conversations || !operation->options.generation ||
        !operation->options.stream) {
      failOperation(operation, NativeDiError(
        "INVALID_CONVERSATION_OPTIONS", "conversation", "request",
        "conversation requests require a native runtime, coordinator and authenticated streaming",
        operation->requestId, operation->attempt));
      return;
    }
    try {
      auto continuation = *operation->options.conversation;
      // The request-contract digest covers the complete envelope, including
      // the request ID allocated by this native owner. Callers cannot know
      // that ID before submission; an empty value is therefore filled from
      // the encoded envelope at this ownership boundary. A supplied value is
      // retained and remains subject to the normal coordinator/planner
      // equality checks.
      if (continuation.requestContractDigest.empty()) {
        if (!operation->encodedRequest || operation->encodedRequest->requestContractDigest.empty()) {
          failOperation(operation, NativeDiError(
            "NATIVE_CONVERSATION_CONTRACT_UNAVAILABLE", "conversation", "begin",
            "encoded request contract digest is unavailable", operation->requestId,
            operation->attempt));
          return;
        }
        continuation.requestContractDigest = operation->encodedRequest->requestContractDigest;
      }
      auto turn = operation->conversations->beginTurn(
        continuation, operation->coreRequestId, operation->attempt);
      bool installed = false;
      {
        std::lock_guard<std::mutex> lock(operation->mutex);
      if (!operation->cancelled->load()) {
          operation->conversationTurn = turn;
          if (turn.protectedKvReferences) {
            // Durable explicit placement supersedes the old model's discovery
            // pins. An empty next map deliberately performs fresh discovery.
            std::set<ndn::Name> targets;
            for (const auto& item : turn.providersByRole)
              targets.emplace(item.second);
            operation->options.providerNames.assign(targets.begin(), targets.end());
          }
          installed = true;
        }
      }
      if (!installed) {
        const NativeDiError stale(
          "NATIVE_CONVERSATION_BEGIN_CANCELLED", "conversation", "begin",
          "conversation turn became terminal before installation", operation->requestId,
          operation->attempt);
        operation->conversations->abortTurn(turn, stale);
        return;
      }
    }
    catch (const NativeDiError&) { throw; }
    catch (const std::exception& exc) {
      std::string detail = exc.what();
      if (detail.empty()) detail = "unknown native conversation error";
      failOperation(operation, NativeDiError(
        "NATIVE_CONVERSATION_BEGIN_FAILED", "conversation", "begin",
        "native conversation turn could not be opened: " + detail, operation->requestId,
        operation->attempt));
      return;
    }
  }
  if (operation->runtime && operation->preparedInput && operation->encodedRequest) {
    auto inspected = operation->preparation->inspectModelShared(*operation->preparedInput);
    {
      std::lock_guard<std::mutex> lock(operation->mutex);
      if (operation->cancelled->load()) return;
      operation->inspected = std::move(inspected);
    }
    beginCoreRequest(operation);
    return;
  }
  failOperation(operation, NativeDiError(
    "NATIVE_REQUEST_PIPELINE_NOT_READY", "planning", "request",
    "native request orchestration is not linked in this build",
    operation->requestId, operation->attempt));
}

} // namespace

NativeDiError::NativeDiError(std::string code, std::string domain,
                             std::string boundary, std::string message,
                             std::string requestId, std::uint64_t attempt)
  : std::runtime_error(std::move(message))
  , m_code(std::move(code))
  , m_domain(std::move(domain))
  , m_boundary(std::move(boundary))
  , m_requestId(std::move(requestId))
  , m_attempt(attempt)
{
  if (m_code.empty() || m_domain.empty() || m_boundary.empty()) {
    throw std::invalid_argument("native DI error identity is incomplete");
  }
}

NativeInferenceHandle::NativeInferenceHandle(std::shared_ptr<Operation> operation)
  : m_operation(std::move(operation))
{
}

std::string NativeInferenceHandle::requestId() const
{
  if (!m_operation) return {};
  std::lock_guard<std::mutex> lock(m_operation->mutex);
  return m_operation->requestId;
}

std::string NativeInferenceHandle::applicationRequestId() const
{
  if (!m_operation) return {};
  std::lock_guard<std::mutex> lock(m_operation->mutex);
  return m_operation->applicationRequestId;
}

std::chrono::steady_clock::time_point NativeInferenceHandle::deadline() const
{
  if (!m_operation)
    throw NativeDiError("INVALID_HANDLE", "local", "handle",
                        "native inference handle is empty");
  std::lock_guard<std::mutex> lock(m_operation->mutex);
  return m_operation->deadline;
}

std::optional<std::string> NativeInferenceHandle::conversationCheckpoint() const
{
  if (!m_operation) return std::nullopt;
  if (!m_operation->coreState || !m_operation->coreState->succeeded())
    return std::nullopt;
  std::lock_guard<std::mutex> lock(m_operation->mutex);
  return m_operation->conversationCheckpointWire;
}

NativeRequestStatus NativeInferenceHandle::status() const
{
  if (!m_operation) throw NativeDiError("INVALID_HANDLE", "local", "handle",
                                         "native inference handle is empty");
  if (!m_operation->coreState || m_operation->coreState->isPending())
    return NativeRequestStatus::Pending;
  if (m_operation->coreState->succeeded())
    return NativeRequestStatus::Succeeded;
  if (const auto failure = m_operation->coreState->failure()) {
    try {
      std::rethrow_exception(failure);
    }
    catch (const NativeDiError& error) {
      if (error.code() == "CANCELLED")
        return NativeRequestStatus::Cancelled;
    }
    catch (...) {}
  }
  return NativeRequestStatus::Failed;
}

RequestProgress
NativeInferenceHandle::progress() const
{
  if (!m_operation)
    throw NativeDiError("INVALID_HANDLE", "local", "handle", "native inference handle is empty");
  auto snapshot = lifecycleProgress(m_operation);
  // A training request adds its validated, monotone Provider progress to the
  // unchanged request lifecycle snapshot.
  applyTrainingProgress(m_operation, snapshot);
  return snapshot;
}

namespace {

RequestProgress
lifecycleProgress(const std::shared_ptr<NativeInferenceHandle::Operation>& operation)
{
  RequestProgress snapshot;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    if (operation->maxGenerationTokens != 0) {
      if (operation->options.stream || !operation->acceptedTokenIds.empty())
        snapshot.completed = operation->acceptedTokenIds.size();
      snapshot.total = operation->maxGenerationTokens;
    }
    switch (operation->phase) {
      case DiRequestPhase::New:
        return snapshot;
      case DiRequestPhase::PreparingInput:
        snapshot.phase = RequestPhase::PREPARING_INPUT;
        return snapshot;
      case DiRequestPhase::Requesting:
        snapshot.phase = RequestPhase::DISCOVERING;
        return snapshot;
      case DiRequestPhase::Planning:
        snapshot.phase = RequestPhase::PLANNING;
        return snapshot;
      case DiRequestPhase::Committed:
        snapshot.phase = RequestPhase::AWAITING_EXECUTION;
        if (operation->acceptedTerminalHint != "NONE")
          snapshot.phase = RequestPhase::FINALIZING;
        else if (!operation->acceptedTokenIds.empty())
          snapshot.phase = RequestPhase::EXECUTING;
        return snapshot;
      case DiRequestPhase::Terminal:
        break;
    }
  }

  // The internal terminal phase fences callbacks. Core publishes the result after rollback.
  // Read Core outside the request mutex, since Core's event gate takes both in the other order.
  if (operation->coreState->isPending()) {
    snapshot.phase = RequestPhase::FINALIZING;
    return snapshot;
  }
  if (operation->coreState->succeeded()) {
    snapshot.phase = RequestPhase::SUCCEEDED;
    return snapshot;
  }
  snapshot.phase = RequestPhase::FAILED;
  snapshot.failureCode = "NATIVE_REQUEST_FAILED";
  snapshot.failureBoundary = "request";
  if (const auto failure = operation->coreState->failure()) {
    try {
      std::rethrow_exception(failure);
    }
    catch (const NativeDiError& error) {
      if (error.code() == "CANCELLED") snapshot.phase = RequestPhase::CANCELLED;
      snapshot.failureCode = error.code();
      snapshot.failureBoundary = error.boundary();
    }
    catch (...) {}
  }
  return snapshot;
}
} // namespace

NativeInferenceDiagnostics NativeInferenceHandle::diagnostics() const
{
  if (!m_operation)
    throw NativeDiError("INVALID_HANDLE", "local", "diagnostics",
                        "native inference handle is empty");
  NativeInferenceDiagnostics snapshot;
  std::shared_ptr<ndn_service_framework::OperationState<NativeInferenceResult,
                                                        NativeInferenceEvent>> coreState;
  {
    std::lock_guard<std::mutex> lock(m_operation->mutex);
    snapshot = m_operation->cancellationReceipt;
    coreState = m_operation->coreState;
  }
  snapshot.observationDropped = coreState ? coreState->observationDropped() : 0;
  return snapshot;
}

NativeInferenceResult
NativeInferenceHandle::result(std::chrono::milliseconds waitTimeout) const
{
  if (!m_operation) throw NativeDiError("INVALID_HANDLE", "local", "handle",
                                         "native inference handle is empty");
  if (waitTimeout.count() < 0) {
    throw NativeDiError("INVALID_WAIT_TIMEOUT", "local", "wait",
                        "native result wait duration must be nonnegative");
  }
  // Work on a local copy of the operation: the wait must keep the operation
  // alive even if the last user reference to this handle is released from
  // another thread while the wait is parked.
  const auto operation = m_operation;
  std::string requestId;
  std::uint64_t attempt = 0;
  {
    std::lock_guard<std::mutex> lock(operation->mutex);
    requestId = operation->requestId;
    attempt = operation->attempt;
  }
  if (waitTimeout.count() > 0 && operation->user->isOnIoThread()) {
    throw NativeDiError("CORE_IO_WAIT_FORBIDDEN", "local", "wait",
                        "native result cannot block the Core I/O thread",
                        requestId, attempt);
  }
  try {
    return operation->coreState->result(waitTimeout);
  }
  catch (const ndn_service_framework::OperationError& error) {
    if (error.code() == ndn_service_framework::OperationErrorCode::Timeout)
      throw NativeDiError("LOCAL_WAIT_TIMEOUT", "local", "wait",
                          "native result wait timed out", requestId, attempt);
    if (error.code() == ndn_service_framework::OperationErrorCode::WouldDeadlock)
      throw NativeDiError("CORE_WORKER_WAIT_FORBIDDEN", "local", "wait",
                          "native result cannot block its Core worker", requestId, attempt);
    if (error.code() == ndn_service_framework::OperationErrorCode::Cancelled)
      throw NativeDiError("CANCELLED", "local", "request",
                          "native request was cancelled", requestId, attempt);
    throw NativeDiError("NATIVE_REQUEST_FAILED", "runtime", "result",
                        error.what(), requestId, attempt);
  }
}

void NativeInferenceHandle::cancel()
{
  if (!m_operation) return;
  cancelOperation(m_operation);
}

bool
NativeInferenceHandle::waitForCleanup(std::chrono::milliseconds timeout) const
{
  if (!m_operation)
    return true;
  std::unique_lock lock(m_operation->mutex);
  return m_operation->cleanupChanged.wait_for(lock, timeout, [&] {
    return !m_operation->cleanupPending;
  });
}

void NativeInferenceHandle::retain(std::shared_ptr<void> owner)
{
  if (!m_operation)
    return;
  std::lock_guard<std::mutex> lock(m_operation->mutex);
  if (m_operation->phase != DiRequestPhase::Terminal)
    m_operation->packageLease = std::move(owner);
}

void
NativeInferenceClient::retainOwner(std::shared_ptr<void> owner,
                                  std::function<std::shared_ptr<void>()> acquireCleanup)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_ioCleanupState->acquireCleanup = std::move(acquireCleanup);
  m_ownerLease = std::move(owner);
}

void NativeInferenceHandle::observe(
  std::function<void(const NativeInferenceEvent&)> observer)
{
  auto subscription = observeSubscription(std::move(observer));
  std::lock_guard<std::mutex> lock(m_operation->mutex);
  m_operation->observerSubscriptions.push_back(std::move(subscription));
}

NativeOperationSubscription NativeInferenceHandle::observeSubscription(
  std::function<void(const NativeInferenceEvent&)> observer)
{
  if (!m_operation || !observer) {
    throw NativeDiError("INVALID_OBSERVER", "local", "observer",
                        "native observer is empty");
  }
  try {
    return m_operation->coreState->observe(std::move(observer));
  }
  catch (const ndn_service_framework::OperationError& error) {
    const auto code = error.code() == ndn_service_framework::OperationErrorCode::Capacity
      ? "SUBSCRIPTION_LIMIT" :
      error.code() == ndn_service_framework::OperationErrorCode::Closed
        ? "RUNTIME_CLOSED" : "NATIVE_OBSERVER_FAILED";
    throw NativeDiError(code, "local", "observer", error.what(),
                        m_operation->requestId, m_operation->attempt);
  }
}

NativeOperationSubscription NativeInferenceHandle::onCompletion(
  std::function<void(std::exception_ptr, std::optional<NativeInferenceResult>)> callback)
{
  if (!m_operation || !callback)
    throw NativeDiError("INVALID_COMPLETION", "local", "completion",
                        "native completion callback is empty");
  try {
    return m_operation->coreState->onCompletion([operation = m_operation,
                                                  callback = std::move(callback)] {
      std::optional<NativeInferenceResult> result;
      std::exception_ptr error;
      try {
        result = operation->coreState->result(std::chrono::milliseconds(0));
      }
      catch (...) {
        error = std::current_exception();
      }
      try { callback(std::move(error), std::move(result)); }
      catch (...) {}
    });
  }
  catch (const ndn_service_framework::OperationError& error) {
    const auto code = error.code() == ndn_service_framework::OperationErrorCode::Capacity
      ? "SUBSCRIPTION_LIMIT" :
      error.code() == ndn_service_framework::OperationErrorCode::Closed
        ? "RUNTIME_CLOSED" : "NATIVE_COMPLETION_FAILED";
    throw NativeDiError(code, "local", "completion", error.what(),
                        m_operation->requestId, m_operation->attempt);
  }
}

NativeOperationSubscription NativeInferenceHandle::resultAsync(
  std::chrono::milliseconds timeout,
  std::function<void(std::optional<NativeInferenceResult>, std::exception_ptr)> callback)
{
  if (!m_operation || !callback)
    throw NativeDiError("INVALID_COMPLETION", "local", "completion",
                        "native result callback is empty");
  if (timeout.count() < 0)
    throw NativeDiError("INVALID_WAIT_TIMEOUT", "local", "wait",
                        "native result timeout is negative", m_operation->requestId,
                        m_operation->attempt);
  try {
    return m_operation->coreState->resultAsync(timeout, std::move(callback));
  }
  catch (const ndn_service_framework::OperationError& error) {
    const auto code = error.code() == ndn_service_framework::OperationErrorCode::Capacity
      ? "SUBSCRIPTION_LIMIT" :
      error.code() == ndn_service_framework::OperationErrorCode::Closed
        ? "RUNTIME_CLOSED" : "NATIVE_COMPLETION_FAILED";
    throw NativeDiError(code, "local", "completion", error.what(),
                        m_operation->requestId, m_operation->attempt);
  }
}

NativeEventReader NativeInferenceHandle::events() const
{
  if (!m_operation || !m_operation->coreState)
    throw NativeDiError("INVALID_HANDLE", "local", "events", "native inference handle is empty");
  {
    std::lock_guard<std::mutex> lock(m_operation->mutex);
    if (!m_operation->options.stream)
      throw NativeDiError("UNSUPPORTED_CAPABILITY", "local", "events",
                          "reliable event reading requires an enabled stream",
                          m_operation->requestId, m_operation->attempt);
  }
  try {
    return m_operation->coreState->openReader();
  }
  catch (const ndn_service_framework::OperationError& error) {
    const auto code = error.code() == ndn_service_framework::OperationErrorCode::Capacity
      ? "READ_IN_PROGRESS" :
      error.code() == ndn_service_framework::OperationErrorCode::Closed
        ? "READER_CLOSED" :
      error.code() == ndn_service_framework::OperationErrorCode::EventGap
        ? "STREAM_GAP" : "NATIVE_EVENT_READER_FAILED";
    throw NativeDiError(code, "local", "events", error.what(),
                        m_operation->requestId, m_operation->attempt);
  }
}

NativeInferenceClient::NativeInferenceClient(
  std::shared_ptr<ndn_service_framework::ServiceUser> user,
  std::shared_ptr<const NativeAdapterRegistry> adapters,
  std::shared_ptr<NativeGrantClient> grants,
  std::shared_ptr<NativeConversationCoordinator> conversations,
  std::shared_ptr<NativeRequestPreparation> preparation,
  std::shared_ptr<const NativeOfferAdmission> admission)
  : NativeInferenceClient(TestPort{},
                          std::move(user), std::move(adapters),
                          std::move(grants), std::move(conversations),
                          std::move(preparation), std::move(admission))
{
}

NativeInferenceClient::NativeInferenceClient(
  std::shared_ptr<ndn_service_framework::ServiceUser> user,
  std::shared_ptr<const NativeAdapterRegistry> adapters,
  const NativeRequestContract& contract,
  std::shared_ptr<NativeRequestPreparation> preparation,
  std::shared_ptr<const NativeOfferAdmission> admission)
  : NativeInferenceClient(std::move(user), std::move(adapters), nullptr, nullptr,
                          std::move(preparation), std::move(admission))
{
  if (!m_preparation || !m_admission || contract.serviceName.empty() ||
      contract.serviceName.front() != '/' || contract.taskName.empty() ||
      !isSupportedNativeGenerationMode(contract.generationMode))
    throw NativeDiError("INVALID_CLIENT_CONFIGURATION", "local", "constructor",
                        "native requester contract has unsupported generation mode or missing service/task/owners");
  m_requestContract = std::make_shared<const NativeRequestContract>(contract);
}

NativeInferenceClient::NativeInferenceClient(
  std::shared_ptr<ndn_service_framework::ServiceUser> user,
  std::shared_ptr<const NativeAdapterRegistry> adapters,
  const NativeRequestRuntime& runtime,
  std::shared_ptr<NativeRequestPreparation> preparation,
  std::shared_ptr<const NativeOfferAdmission> admission)
  : NativeInferenceClient(std::move(user), std::move(adapters), runtime, nullptr,
                          std::move(preparation), std::move(admission))
{
}

NativeInferenceClient::NativeInferenceClient(
  std::shared_ptr<ndn_service_framework::ServiceUser> user,
  std::shared_ptr<const NativeAdapterRegistry> adapters,
  const NativeRequestRuntime& runtime,
  std::shared_ptr<NativeConversationCoordinator> conversations,
  std::shared_ptr<NativeRequestPreparation> preparation,
  std::shared_ptr<const NativeOfferAdmission> admission)
  : NativeInferenceClient(std::move(user), std::move(adapters), runtime.contract,
                          std::move(preparation), std::move(admission))
{
  runtime.budget.validate();
  if (!runtime.grants || !runtime.security.requireProtectedArtifacts || runtime.requesterIdentity.empty() ||
      runtime.protectionEpoch.empty() || runtime.protectionEpoch == "plaintext-v1" ||
      !runtime.maxSegments || !runtime.noProgressMs ||
      runtime.requesterIdentity != runtime.grants->requesterIdentity() ||
      runtime.protectionEpoch != runtime.grants->protectionEpoch())
    throw NativeDiError("INVALID_CLIENT_CONFIGURATION", "local", "constructor",
      "native requester requires protected runtime policy and grant owner");
  auto configured = runtime;
  // Source serving ownership belongs to this Client/User lifetime, not to a
  // shared operator configuration reused by another ServiceUser instance.
  configured.fixedRoleAssignments = std::make_shared<NativeFixedRoleAssignmentCache>();
  configured.fixedRoleSourcePublisher = [user = m_user, service = runtime.contract.serviceName](
    const NativeSelectionProjectionV3& projection, const NativeFixedRoleAssignmentV1& fixed,
    const NativeRequestControl& control) {
    control.requireActive();
    NativeWorkScope encodingWork(control.workStatistics, "fixed-source-encode", NativeWorkKind::LOCAL);
    const auto wire = nativeFixedRoleAssignmentV1ToWire(fixed);
    ndn_service_framework::PreparedServiceRequest context;
    context.serviceName = ndn::Name(service);
    context.requestId = ndn::Name(projection.requestId);
    ndn_service_framework::LargeDataPublishOptions publication;
    NativeWorkScope storeCapabilities(control.workStatistics, "fixed-source-store-capabilities",
                                      NativeWorkKind::UNCLASSIFIED);
    const bool durable = user->supportsDurableEncryptedLargeData();
    storeCapabilities.finish();
    publication.retention = durable
      ? ndn_service_framework::EncryptedLargeDataRetention::Durable
      : ndn_service_framework::EncryptedLargeDataRetention::Transient;
    publication.publicationIdentity = nativePlanningDigest(wire);
    publication.contentName = nativeFixedRoleSourceContentName(projection, fixed);
    const std::vector<std::uint8_t> payload(wire.begin(), wire.end());
    encodingWork.finish();
    if (control.workStatistics)
      control.workStatistics->addCount("fixedSource.publicationAttempts", 1);
    const auto published = user->publishEncryptedLargeDataFromWorker(
      context, payload,
      "di-fixed-role-" + fixed.digest().substr(7), ndn::DEFAULT_FRESHNESS_PERIOD,
      publication,
      [control] { control.requireActive(); });
    if (control.workStatistics && published.success) {
      control.workStatistics->addCount("fixedSource.publishedPlaintextBytes", wire.size());
      control.workStatistics->addCount("fixedSource.publishedObjects", 1);
    }
    control.requireActive();
    if (!published.success || !published.servingLease)
      throw std::runtime_error("fixed role source publication failed: " + published.errorMessage);
    return NativeFixedRoleSourceV1{published.encryptedDataName.toUri(),
      nativePlanningDigest(wire), wire.size(), published.servingLease};
  };
  if (!configured.modelObjectKeyPublisher) {
    configured.modelObjectKeyPublisher = [user = m_user, service = runtime.contract.serviceName](
      const NativeArtifactBinding& artifacts, const NativeSelectionProjectionV3& projection,
      const NativeFixedRoleAssignmentV1& fixed, const NativeRecipientKeyMaterialV1& recipient,
      const std::string& boot, std::uint64_t expires, const NativeRequestControl& control) {
      return nativePublishModelObjectKeys(user, service, artifacts, projection, fixed,
                                          recipient, boot, expires, control);
    };
  }
  if (configured.advisor == NativePlacementAdvisorMode::Online) {
    m_adviceWorker = ndn_service_framework::OperationRuntime::create();
    m_adviceWorker->deferJoinOnDestroy();
  }
  m_runtime = std::make_shared<const NativeRequestRuntime>(std::move(configured));
  m_conversations = std::move(conversations);
}

NativeInferenceClient::NativeInferenceClient(
  const TestPort& testPort,
  std::shared_ptr<ndn_service_framework::ServiceUser> user,
  std::shared_ptr<const NativeAdapterRegistry> adapters,
  std::shared_ptr<NativeGrantClient> grants,
  std::shared_ptr<NativeConversationCoordinator> conversations,
  std::shared_ptr<NativeRequestPreparation> preparation,
  std::shared_ptr<const NativeOfferAdmission> admission)
  : m_user(std::move(user))
  , m_adapters(std::move(adapters))
  , m_grants(std::move(grants))
  , m_conversations(std::move(conversations))
  , m_preparation(std::move(preparation))
  , m_admission(std::move(admission))
  , m_operationRuntime(ndn_service_framework::OperationRuntime::create(testPort.submitHook))
  , m_handoffWorkerGate(std::make_shared<HandoffWorkerClientGate>())
  , m_requestOwnerScope(testPort.submitHook ? std::string{} : processRequestOwnerScope())
  , m_now(testPort.now ? testPort.now : defaultClock())
  , m_operationRegistry(std::make_shared<NativeOperationRegistry>())
  , m_schedule(testPort.scheduleHook)
{
  m_handoffWorkerGate->client = this;
  m_ioCleanupState = std::make_shared<NativeIoCleanupState>();
  if (!m_user || !m_adapters) {
    throw NativeDiError("INVALID_CLIENT_CONFIGURATION", "local", "constructor",
                        "native client requires a ServiceUser and adapter registry");
  }
}

NativeInferenceClient::~NativeInferenceClient() noexcept
{
  {
    std::lock_guard<std::mutex> lock(m_handoffWorkerGate->mutex);
    m_handoffWorkerGate->client = nullptr;
  }
  m_operationRuntime->deferJoinOnDestroy();
  close();
}

NativeInferenceHandle
NativeInferenceClient::requestCooperative(
  const NativeModelRef& model,
  const NativeApplicationInput& input,
  std::shared_ptr<const CooperativeModelSplitStrategy> cooperativeSplitter,
  std::shared_ptr<const CooperativePlacementStrategy> cooperativePlacement,
  const NativeRequestOptions& options)
{
  if (!cooperativeSplitter || !cooperativePlacement)
    throw NativeDiError("INVALID_REQUEST", "local", "request",
                        "cooperative request strategies are required");
  // A training request is planned by the bounded full-replica strategy from a
  // request-owned runtime copy. The shared client runtime stays unchanged, so
  // every ordinary inference request keeps its exact meaning.
  NativeRequestOptions requestOptions = options;
  std::shared_ptr<const CooperativeModelSplitStrategy> requestSplitter = cooperativeSplitter;
  std::shared_ptr<const NativeRequestRuntime> requestRuntime = m_runtime;
  if (options.training) {
    if (!m_runtime)
      throw NativeDiError("INVALID_CLIENT_CONFIGURATION", "local", "request",
                          "training requests require native request planning");
    if (options.stream || options.generation || options.conversation)
      throw NativeDiError("DI_TRAINING_OPTIONS_CONFLICT", "local", "request",
                          "training requests reject generation, conversation and streaming");
    if (m_runtime->trainingSealerCertificateName.empty() ||
        m_runtime->trainingSealerKeyChain == nullptr)
      throw NativeDiError("DI_TRAINING_SEALER_REQUIRED", "local", "request",
                          "training requires this requester's ECDSA sealer certificate and key chain");
    const auto& spec = options.training->spec;
    if ((!spec.restoreReference.empty() && !spec.restore) ||
        (spec.restore &&
         spec.restore->originalAttemptEpoch == std::numeric_limits<std::uint64_t>::max()))
      throw NativeDiError("DI_TRAINING_RESTORE_INVALID", "local", "request",
                          "restore requires a protected reference and a fresh attempt epoch");
    auto binding = *options.training;
    binding.requesterIdentity = m_runtime->requesterIdentity;
    try {
      binding.validate();
    }
    catch (const std::exception& error) {
      throw NativeDiError("DI_TRAINING_REQUEST_BINDING_INVALID", "local", "request", error.what());
    }
    if (!m_runtime->planningCache || m_runtime->planningCache->candidates.size() != 1 ||
        m_runtime->planningCache->candidates.front().roles.size() != 1)
      throw NativeDiError("DI_TRAINING_TEMPLATE_UNAVAILABLE", "local", "request",
                          "prepared planning cache has no single FULL source candidate");
    try {
      requestSplitter = std::make_shared<const TrainingReplicaStrategy>(
        binding, m_runtime->planningCache->candidates.front().candidate);
    }
    catch (const std::exception& error) {
      throw NativeDiError("DI_TRAINING_SPLITTER_REQUIRED", "local", "request", error.what());
    }
    auto bound = std::make_shared<const NativeTrainingRequestBinding>(std::move(binding));
    auto configured = *m_runtime;
    configured.training = bound;
    requestRuntime = std::make_shared<const NativeRequestRuntime>(std::move(configured));
    requestOptions.training = bound;
    requestOptions.enableRemoteCancellation = true;
  }
  // Ask all eligible Providers about the last successful cut as well as
  // the catalog's whole model. Freeze this inventory through probe re-entry.
  // Only this request's authenticated offers can establish actual residency.
  if (!options.training && !options.conversation && m_runtime && m_runtime->adaptiveSplitter &&
      m_runtime->planningCache && m_runtime->planningCache->candidates.size() == 1 &&
      m_runtime->budget.maxCandidates > 1) {
    const auto previous = std::atomic_load(&m_operationRegistry->lastLayout);
    const auto& base = m_runtime->planningCache->candidates.front();
    if (previous && previous->candidate.graphDigest == base.candidate.graphDigest &&
        previous->candidate.candidateDigest != base.candidate.candidateDigest &&
        previous->roles.size() + base.roles.size() <= MAX_NATIVE_PLACEMENT_CANDIDATE_ARTIFACTS) {
      auto configured = *m_runtime;
      configured.includePreviousLayout(*previous);
      requestRuntime = std::make_shared<const NativeRequestRuntime>(std::move(configured));
    }
  }
  auto splitterIdentity = requestSplitter->identity();
  validateNativePlacementRoster(options, cooperativePlacement->identity());
  std::shared_ptr<NativeInferenceHandle::Operation> operation;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_closed) {
      throw NativeDiError("CLIENT_CLOSED", "local", "request",
                          "native inference client is closed");
    }
    if (options.timeoutMs == 0 ||
        options.ackTimeoutMs == 0 || options.ackTimeoutMs >= options.timeoutMs ||
        options.timeoutMs > static_cast<std::uint64_t>(std::numeric_limits<int>::max()) ||
        options.applicationRequestId.size() > 256 ||
        options.applicationRequestId.find('\0') != std::string::npos ||
        (input.payload.empty() && input.repositoryReference.empty()) ||
        (input.transportMode == NativeInputTransportMode::Inline &&
         (!input.repositoryReference.empty() || input.payload.empty())) ||
        (input.transportMode == NativeInputTransportMode::RepositoryReference &&
         (!input.payload.empty() || input.repositoryReference.empty()))) {
      throw NativeDiError("INVALID_REQUEST", "local", "request",
                          "native request arguments are invalid");
    }
    if (m_user->usesInvocationV3() &&
        (options.stream || options.conversation || !input.repositoryReference.empty() ||
         (m_runtime && m_runtime->requiresStoredModelParts)))
      throw NativeDiError("UNSUPPORTED_FEATURE", "local", "request",
                          "stream, KV, external input or multipart stored models require another contract");
    const NativeRequestContract* requestContract =
      m_runtime ? &m_runtime->contract : m_requestContract.get();
    if (options.requireTensorSegmentManifests && !m_runtime)
      throw NativeDiError("INVALID_CLIENT_CONFIGURATION", "local", "request",
                          "signed tensor segment manifests require native request planning");
    const bool finalOnly = requestContract && requestContract->generationMode == "TOKEN_FINAL";
    if (finalOnly && (!m_user->usesInvocationV3() || options.stream || options.conversation ||
                      options.outputMode != "FULL" || requestContract->tokenizerDigest.empty()))
      throw NativeDiError("INVALID_GENERATION_OPTIONS", "local", "request",
                          "TOKEN_FINAL requires a v3 full response and a pinned tokenizer");
    if (requestContract) {
      const auto& contract = *requestContract;
      if (!contract.tokenizerDigest.empty() &&
          !decode_state_identity_detail::isSha256Digest(contract.tokenizerDigest))
        throw NativeDiError("INVALID_CLIENT_CONFIGURATION", "local", "request",
                            "native requester tokenizer digest is not canonical");
      if (contract.generationMode == "TOKEN_STREAMING" &&
          (contract.tokenizerDigest.empty() || !options.stream))
        throw NativeDiError("INVALID_STREAM_OPTIONS", "local", "request",
                            "TOKEN_STREAMING runtime requires pinned tokenizer digest and stream options");
      if (!finalOnly && contract.generationMode != "TOKEN_STREAMING" && options.generation)
        throw NativeDiError("INVALID_GENERATION_OPTIONS", "local", "request",
                            "generation options require a token generation contract");
    }
    if (options.outputMode == FULL_WITH_PROGRESS &&
        (!options.stream || options.stream->allowReplacement || options.stream->maxReplacements ||
         options.generation || options.conversation ||
         (requestContract && requestContract->generationMode == "TOKEN_STREAMING")))
      throw NativeDiError("INVALID_STREAM_OPTIONS", "local", "request",
                          "full-result progress requires a non-token stream without replacement");
    if (options.generation && !options.stream && !finalOnly)
      throw NativeDiError("INVALID_GENERATION_OPTIONS", "local", "request",
                          "generation options require stream options");
    model.validate();
    if (!m_adapters->find(model.adapterId)) {
      throw NativeDiError("ADAPTER_NOT_REGISTERED", "planning", "request",
                          "native model adapter is not registered");
    }
    operation = std::make_shared<NativeInferenceHandle::Operation>();
    operation->user = m_user;
    operation->ownerLease = m_ownerLease;
    operation->model = model;
    operation->input = input;
    operation->options = requestOptions;
    if (options.workStatistics) {
      try {
        operation->controlStatistics =
          std::make_shared<ndn_service_framework::ControlByteStatistics>();
      }
      catch (...) {
        options.workStatistics->addCount("core.controlInventoryComplete", 0);
      }
    }
    operation->splitterIdentity = std::move(splitterIdentity);
    operation->cooperativeSplitter = std::move(requestSplitter);
    operation->cooperativePlacement = std::move(cooperativePlacement);
    operation->preparation = m_preparation;
    operation->requestContract = m_requestContract;
    operation->runtime = requestRuntime;
    operation->admission = m_admission;
    operation->adapters = m_adapters;
    operation->ioCleanupState = m_ioCleanupState;
    operation->conversations = m_conversations;
    operation->operationRuntime = m_operationRuntime;
    if (m_runtime && m_runtime->advisor != NativePlacementAdvisorMode::Off) {
      operation->adviceWorker = m_adviceWorker;
      operation->advice = std::make_shared<NativePlacementAdviceState>();
    }
    operation->coreState = std::make_shared<ndn_service_framework::OperationState<
      NativeInferenceResult, NativeInferenceEvent>>(
        m_operationRuntime, ndn_service_framework::OperationState<
          NativeInferenceResult, NativeInferenceEvent>::CancelFunction{},
        [] (const NativeInferenceEvent& event) {
          return event.payload.size() + event.requestId.size() + 1;
        });
    operation->registry = m_operationRegistry;
    operation->applicationRequestId = options.applicationRequestId;
    // The requestId comes from a unique native owner allocated at submission
    // (runtime-boundaries: Core allocation or unique native owner); the
    // operation then binds ACK/plan/grant/result to this stable URI.
    // Keep the owner scope and monotonic counter in one final Name component.
    // Core/Provider V2 names historically treat the request identity as a
    // suffix; introducing another path component breaks legacy filters and
    // compact-selection parsing even though the identity itself is unique.
    operation->publicRequestId =
      (m_requestOwnerScope.empty() ? std::string{} : m_requestOwnerScope + "-") +
      std::to_string(NEXT_REQUEST_ID.fetch_add(1));
    operation->requestId = ndn::Name("/NDNSF/DI/REQUEST").append(operation->publicRequestId).toUri();
    operation->coreRequestId = operation->requestId;
    operation->attempt = options.training && options.training->spec.restore
      ? options.training->spec.restore->originalAttemptEpoch + 1 : 1;
    // Compute both deadlines at submission. Waits and cancels never re-arm them.
    const auto submittedAt = m_now();
    // Freeze the wire wall-clock expiry at the same submission boundary.
    // Dispatch/ACK latency must not grant a new relative request budget.
    const auto epochMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
    if (epochMs <= 0) throw NativeDiError("INVALID_REQUEST_CLOCK", "local", "request",
                                        "request wall clock precedes the epoch");
    const auto submittedEpochMs = static_cast<std::uint64_t>(epochMs);
    if (options.conversation) {
      const auto retentionDeadline = options.conversation->retentionDeadlineMs;
      if (retentionDeadline <= submittedEpochMs)
        throw NativeDiError("CONVERSATION_RETENTION_EXPIRED", "conversation", "request",
                            "conversation retention deadline has expired");
      // The request must expire strictly before its conversation grant.
      const auto remainingMs = retentionDeadline - submittedEpochMs - 1;
      operation->options.timeoutMs = std::min(options.timeoutMs, remainingMs);
      if (operation->options.timeoutMs <= options.ackTimeoutMs)
        throw NativeDiError("CONVERSATION_RETENTION_SHORTER_THAN_ACK", "conversation", "request",
                            "conversation retention cannot cover the ACK window");
    }
    operation->deadline = submittedAt + std::chrono::milliseconds(operation->options.timeoutMs);
    operation->wireDeadlineMs = submittedEpochMs + operation->options.timeoutMs;
    if (operation->options.stream || finalOnly) {
      auto& stream = operation->options.stream;
      ndn_service_framework::StreamGenerationId finalIdentity{};
      auto& identity = stream ? stream->generationId : finalIdentity;
      const bool generationRequested = finalOnly || operation->options.generation.has_value() ||
        (operation->requestContract && operation->requestContract->generationMode == "TOKEN_STREAMING");
      if (stream && (stream->mode != ndn_service_framework::InvocationMode::Normal ||
                     stream->attemptEpoch != 1))
        throw NativeDiError("INVALID_STREAM_OPTIONS", "local", "request",
                            "stream collaboration must start in Normal attempt 1");
      std::string requestedGenerationId = operation->options.generation ? operation->options.generation->generationId : "";
      if (generationRequested && requestedGenerationId.empty()) {
        const auto application = nativeParseJson(std::string(input.options.begin(), input.options.end()));
        requestedGenerationId = application.value("generationId", application.value("generation_id", std::string{}));
      }
      if (!requestedGenerationId.empty() &&
          (requestedGenerationId.size() != identity.size() * 2 ||
           requestedGenerationId.find_first_not_of("0123456789abcdef") != std::string::npos))
        throw NativeDiError("INVALID_GENERATION_OPTIONS", "local", "request",
                            "generation identity must be lowercase 16-byte hex");
      if (identity == ndn_service_framework::StreamGenerationId{} && !requestedGenerationId.empty()) {
        for (std::size_t i = 0; i < identity.size(); ++i)
          identity[i] = static_cast<std::uint8_t>(
            std::stoul(requestedGenerationId.substr(i * 2, 2), nullptr, 16));
      }
      if (identity == ndn_service_framework::StreamGenerationId{} &&
          RAND_bytes(identity.data(), identity.size()) != 1)
        throw NativeDiError("STREAM_ID_ALLOCATION_FAILED", "local", "request",
                            "cannot allocate generation identity");
      static constexpr char hex[] = "0123456789abcdef";
      for (const auto byte : identity) {
        operation->generationId += hex[byte >> 4];
        operation->generationId += hex[byte & 15];
      }
      if (!requestedGenerationId.empty() && requestedGenerationId != operation->generationId)
        throw NativeDiError("INVALID_GENERATION_OPTIONS", "local", "request",
                            "generation identity mismatch");
      if (stream) {
        stream->streamEpoch = 1;
        stream->deadlineEpochMs = operation->wireDeadlineMs;
      }
      if (generationRequested) {
        const bool preparedStatePorts = model.modelFormat == "gguf" &&
          (model.adapterId == "deepseek-v41" || model.adapterId == GGUF_FOLDER_ADAPTER);
        auto derived = nativeGenerationFromOptions(input.options, operation->generationId,
                                                   preparedStatePorts);
        if (derived.mode != (finalOnly ? "TOKEN_FINAL" : "TOKEN_STREAMING"))
          throw NativeDiError("INVALID_GENERATION_OPTIONS", "local", "request",
                              "generation options differ from the runtime mode");
        if (finalOnly) {
          auto application = nativeParseJson(std::string(input.options.begin(), input.options.end()));
          application["generationId"] = operation->generationId;
          const auto bound = nativeCanonicalJson(application);
          operation->input.options.assign(bound.begin(), bound.end());
        }
        if (requestContract && !requestContract->tokenizerDigest.empty() &&
            derived.tokenizerDigest != requestContract->tokenizerDigest)
          throw NativeDiError("TOKENIZER_DIGEST_MISMATCH", "local", "request",
                              "generation tokenizer digest disagrees with operator-pinned runtime digest");
        if (operation->options.generation) {
          auto requested = *operation->options.generation;
          requested.generationId = operation->generationId;
          requested.streamingOperationStride = 0; // Placement, not the caller, assigns operation indices.
          if (!requested.enabled || nativeGenerationJson(requested) != nativeGenerationJson(derived))
            throw NativeDiError("INVALID_GENERATION_OPTIONS", "local", "request",
                                "explicit generation differs from bound application options");
        }
        operation->options.generation = std::move(derived);
        auto& generation = *operation->options.generation;
        if (!generation.enabled || !generation.maxGeneratedTokens ||
            generation.maxGeneratedTokens > MAX_NATIVE_GENERATED_TOKENS ||
            (!generation.generationId.empty() && generation.generationId != operation->generationId))
          throw NativeDiError("INVALID_GENERATION_OPTIONS", "local", "request",
                              "generation contract disagrees with stream identity or budget");
        generation.generationId = operation->generationId;
        operation->samplingDigest = generation.samplingDigest;
        operation->maxGenerationTokens = generation.maxGeneratedTokens;
        if (stream) {
          const auto requiredStreamEvents = nativeStreamEventBudgetForGeneration(
            generation.maxGeneratedTokens);
          // StreamRequestOptions::maxEvents includes the terminal event and is
          // independently bounded by the Core stream protocol. Derive the
          // minimum from the authenticated generation contract so a caller
          // cannot request 1025 tokens with the generic 512-event default.
          if (requiredStreamEvents > 4096) {
            throw NativeDiError(
              "INVALID_GENERATION_OPTIONS", "local", "request",
              "generation budget exceeds the native stream event bound");
          }
          stream->maxEvents = std::max<std::uint32_t>(
            stream->maxEvents,
            static_cast<std::uint32_t>(requiredStreamEvents));
        }
      }
    }
    // Keep a weak diagnostic index for the existing tests and a separate
    // strong registry entry for every pending operation.  The registry is
    // removed by markTerminal, so completed fire-and-forget requests do not
    // remain owned by the client while close() still reaches dropped handles.
    m_operations.erase(
      std::remove_if(m_operations.begin(), m_operations.end(),
                     [] (const auto& weak) { return weak.expired(); }),
      m_operations.end());
    m_operations.push_back(operation);
    {
      std::lock_guard<std::mutex> registryLock(m_operationRegistry->mutex);
      m_operationRegistry->pending.emplace(operation.get(), operation);
    }
  }
  // Submission returns a Pending handle; the dispatch runs on the
  // client-owned serial executor, never on the caller or the Core I/O thread.
  // The dispatch task captures only the operation and the clock and may
  // safely outlive this client.
  auto now = m_now;
  try {
    if (m_schedule) {
      std::lock_guard<std::mutex> lock(operation->mutex);
      if (!operation->cancelled->load()) {
        operation->cancelDeadline = m_schedule(operation->deadline,
          [weak = std::weak_ptr<NativeInferenceHandle::Operation>(operation)] {
            if (auto pending = weak.lock()) {
              failOperation(pending, NativeDiError(
                "NATIVE_REQUEST_TIMEOUT", "local", "request",
                "native request budget expired", pending->requestId, pending->attempt));
            }
          });
      }
    }
    else {
      auto deadlineSubscription = operation->coreState->resultAsync(
        std::chrono::milliseconds(operation->options.timeoutMs),
        [weak = std::weak_ptr<NativeInferenceHandle::Operation>(operation)]
        (std::optional<NativeInferenceResult>, std::exception_ptr error) {
          if (!error) return;
          if (auto pending = weak.lock()) {
            failOperation(pending, NativeDiError(
              "NATIVE_REQUEST_TIMEOUT", "local", "request",
              "native request budget expired", pending->requestId, pending->attempt));
          }
        });
      operation->deadlineSubscription = std::move(deadlineSubscription);
    }
    auto ticket = m_operationRuntime->acquire();
    m_operationRuntime->post(ticket, [operation, now] {
      try {
        dispatchOperation(operation, now);
      } catch (const NativeDiError& error) {
        failOperation(operation, error);
      } catch (...) {
        failOperation(operation, NativeDiError(
          "NATIVE_REQUEST_DISPATCH_FAILED", "local", "request",
          "native request dispatch failed", operation->requestId, operation->attempt));
      }
    });
  } catch (...) {
    failOperation(operation, NativeDiError(
      "NATIVE_REQUEST_DISPATCH_FAILED", "local", "request",
      "native request dispatch failed", operation->requestId, operation->attempt));
  }
  return NativeInferenceHandle(std::move(operation));
}

NativeWithdrawalQueryReplyV1 NativeInferenceClient::queryProviderWithdrawalIntent(
  const std::string& conversationId,
  const std::string& expectedCheckpointDigest,
  const std::string& providerIdentity,
  std::chrono::steady_clock::time_point deadline)
{
  if (!m_user || !m_conversations || !m_requestContract ||
      m_requestContract->serviceName.empty())
    throw NativeDiError("WITHDRAWAL_QUERY_CONFIGURATION_INVALID", "local", "withdrawal",
                        "authenticated Owner, service and Producer trust are required");
  if (m_user->isOnIoThread())
    throw NativeDiError("WITHDRAWAL_QUERY_FACE_THREAD", "local", "withdrawal",
                        "Owner query must run away from the User Face thread");
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_closed)
      throw NativeDiError("RUNTIME_CLOSED", "local", "withdrawal",
                          "native inference client is closed");
  }
  if (deadline <= std::chrono::steady_clock::now() ||
      deadline - std::chrono::steady_clock::now() > std::chrono::minutes(10) ||
      !isCanonicalHandoffDigest(expectedCheckpointDigest))
    throw NativeDiError("WITHDRAWAL_QUERY_BINDING_INVALID", "conversation", "withdrawal",
                        "query deadline and checkpoint must be current and bounded");
  const ndn::Name provider(providerIdentity);
  const ndn::Name service(m_requestContract->serviceName);
  if (provider.empty() || service.empty() ||
      provider.toUri(ndn::name::UriFormat::ALTERNATE) != providerIdentity ||
      service.toUri(ndn::name::UriFormat::ALTERNATE) != m_requestContract->serviceName)
    throw NativeDiError("WITHDRAWAL_QUERY_TARGET_INVALID", "local", "withdrawal",
                        "query Provider and service must have canonical names");
  const auto current = m_conversations->find(conversationId);
  if (!current || current->serviceName != m_requestContract->serviceName ||
      current->checkpoint.conversationId != conversationId ||
      current->checkpoint.checkpointDigest != expectedCheckpointDigest ||
      current->checkpoint.providersByRole.empty())
    throw NativeDiError("WITHDRAWAL_QUERY_CHECKPOINT_CHANGED", "conversation", "withdrawal",
                        "query must bind the current committed conversation");
  const auto owner = m_user->getName().toUri(ndn::name::UriFormat::ALTERNATE);
  if (!m_runtime || owner != m_runtime->requesterIdentity)
    throw NativeDiError("WITHDRAWAL_QUERY_OWNER_MISMATCH", "authorization", "withdrawal",
                        "query Owner must match the committed conversation");
  NativeJson sourceBinding = NativeJson::array();
  std::vector<std::string> localRoles;
  for (const auto& [role, source] : current->checkpoint.providersByRole) {
    sourceBinding.push_back(NativeJson::array({role, source}));
    if (source == providerIdentity)
      localRoles.push_back(role);
  }
  if (localRoles.empty() || localRoles.size() > 64 ||
      current->checkpoint.providersByRole.size() > 64)
    throw NativeDiError("WITHDRAWAL_QUERY_SOURCE_MISMATCH", "conversation", "withdrawal",
                        "query Provider is not in the committed source role map");
  NativeWithdrawalQueryV1 query;
  query.conversationId = conversationId;
  query.checkpointDigest = expectedCheckpointDigest;
  query.deadlineMs = handoffDeadlineUnixMs(deadline);
  const auto wire = nativeCanonicalJson(nativeWithdrawalQueryV1ToJson(query));
  auto pending = dispatchHandoffWire(m_user, provider, service, wire,
                                     "NativeConversationHandoffV2", deadline);
  auto reply = nativeWithdrawalQueryReplyV1FromJson(
    awaitHandoffResponse(pending, deadline));
  if (reply.query.conversationId != query.conversationId ||
      reply.query.checkpointDigest != query.checkpointDigest ||
      reply.query.deadlineMs != query.deadlineMs)
    throw NativeDiError("WITHDRAWAL_QUERY_REPLY_MISMATCH", "conversation", "withdrawal",
                        "Provider reply changed the authenticated query binding");
  if (reply.status != NativeWithdrawalQueryStatusV1::Intent)
    return reply;
  const auto& intent = *reply.intent;
  if (intent.ownerIdentity != owner ||
      intent.serviceName != m_requestContract->serviceName ||
      intent.conversationId != conversationId ||
      intent.checkpointDigest != expectedCheckpointDigest ||
      intent.sourceRoleMapDigest != nativePlanningDigest(nativeCanonicalJson(sourceBinding)) ||
      intent.localRoles != localRoles || intent.deadlineMs < query.deadlineMs)
    throw NativeDiError("WITHDRAWAL_INTENT_BINDING_MISMATCH", "authorization", "withdrawal",
                        "Provider intent does not match the Owner's committed source state");
  nativeValidateWithdrawalIntentProofV1(reply.originalProofWire, provider, intent,
    static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()),
    [user = m_user, &provider, deadline](const ndn::Data& data,
                                       const ndn::Name& expected) {
      const auto& wire = data.wireEncode();
      return expected == provider && user->validateProducerPacketWireUntil(
        std::vector<std::uint8_t>(wire.begin(), wire.end()), expected, deadline);
    });
  const auto latest = m_conversations->find(conversationId);
  if (!latest || latest->checkpoint.checkpointDigest != expectedCheckpointDigest ||
      latest->checkpoint.providersByRole != current->checkpoint.providersByRole)
    throw NativeDiError("WITHDRAWAL_QUERY_CHECKPOINT_CHANGED", "conversation", "withdrawal",
                        "committed source state changed while awaiting withdrawal intent");
  return reply;
}

ConversationHandoffHandle NativeInferenceClient::switchConversationProviders(
  const std::string& conversationId,
  const std::string& expectedCheckpointDigest,
  const std::map<std::string, std::string>& sourceProvidersByRole,
  const std::map<std::string, std::string>& destinationProvidersByRole,
  const std::map<std::string, NativeRemoteProtectedKvRoleTrustPolicyV1>& trustedSourcePolicyByRole,
  std::chrono::steady_clock::time_point deadline)
{
  return startConversationSave(conversationId, expectedCheckpointDigest,
    sourceProvidersByRole, destinationProvidersByRole,
    trustedSourcePolicyByRole, std::nullopt, deadline);
}

ConversationHandoffHandle NativeInferenceClient::saveConversationForWithdrawal(
  const std::string& conversationId,
  const std::string& expectedCheckpointDigest,
  const std::map<std::string, std::string>& sourceProvidersByRole,
  const std::map<std::string, NativeRemoteProtectedKvRoleTrustPolicyV1>& trustedSourcePolicyByRole,
  const std::string& withdrawingProviderIdentity,
  const NativeWithdrawalQueryReplyV1& intentReply,
  std::chrono::steady_clock::time_point deadline)
{
  HandoffRegistration::WithdrawalBinding binding;
  binding.providerIdentity = withdrawingProviderIdentity;
  binding.reply = intentReply;
  return startConversationSave(conversationId, expectedCheckpointDigest,
    sourceProvidersByRole, {}, trustedSourcePolicyByRole,
    std::move(binding), deadline);
}

ConversationHandoffHandle NativeInferenceClient::startConversationSave(
  const std::string& conversationId,
  const std::string& expectedCheckpointDigest,
  const std::map<std::string, std::string>& sourceProvidersByRole,
  const std::map<std::string, std::string>& destinationProvidersByRole,
  const std::map<std::string, NativeRemoteProtectedKvRoleTrustPolicyV1>& trustedSourcePolicyByRole,
  std::optional<HandoffRegistration::WithdrawalBinding> withdrawal,
  std::chrono::steady_clock::time_point deadline)
{
  if (!m_user || !m_conversations || !m_requestContract ||
      !m_runtime || !m_ownerLease || !m_runtime->kvOwnerKeys ||
      !m_runtime->kvOwnerKeys->unwrap || m_conversations->journalRoot().empty() ||
      m_requestContract->serviceName.empty())
    throw NativeDiError("INVALID_CLIENT_CONFIGURATION", "local", "handoff",
                        "Provider switching requires the authenticated Owner, service, and conversation coordinator");
  if (deadline <= std::chrono::steady_clock::now() ||
      deadline - std::chrono::steady_clock::now() > std::chrono::minutes(10))
    throw NativeDiError("INVALID_HANDOFF_DEADLINE", "conversation", "handoff",
                        "Provider-switch deadline must be in the future and within ten minutes");

  const auto current = m_conversations->find(conversationId);
  if (!current || current->checkpoint.checkpointDigest != expectedCheckpointDigest ||
      current->checkpoint.providersByRole != sourceProvidersByRole)
    throw NativeDiError("CONVERSATION_HANDOFF_CONFLICT", "conversation", "handoff",
                        "source role map or checkpoint changed before Provider switching began");
  if (!isCanonicalHandoffDigest(expectedCheckpointDigest))
    throw NativeDiError("INVALID_HANDOFF_CHECKPOINT", "conversation", "handoff",
                        "conversation handoff requires a canonical SHA-256 checkpoint digest");
  const auto ownerIdentity = m_user->getName().toUri(ndn::name::UriFormat::ALTERNATE);
  if (ownerIdentity != m_runtime->requesterIdentity ||
      current->serviceName != m_requestContract->serviceName)
    throw NativeDiError("HANDOFF_OWNER_MISMATCH", "authorization", "handoff",
                        "authenticated Owner and service do not match the conversation binding");
  const auto& checkpoint = current->checkpoint;
  std::set<std::string> expectedRoles(checkpoint.expectedRoles.begin(),
                                      checkpoint.expectedRoles.end());
  if (conversationId.size() < 16 || conversationId.size() > 256 ||
      conversationId.find_first_of("/\\") != std::string::npos ||
      expectedCheckpointDigest.empty() || expectedRoles.empty() || expectedRoles.size() > 64 ||
      expectedRoles.size() != checkpoint.expectedRoles.size() ||
      sourceProvidersByRole.size() != expectedRoles.size() ||
      destinationProvidersByRole.size() != (withdrawal ? 0U : expectedRoles.size()) ||
      trustedSourcePolicyByRole.size() != expectedRoles.size())
    throw NativeDiError("INVALID_HANDOFF_ROLE_MAP", "conversation", "handoff",
                        "handoff maps must exactly cover the committed checkpoint roles");

  std::set<std::string> sourceProviders;
  std::set<std::string> destinationProviders;
  for (const auto& role : expectedRoles) {
    const auto source = sourceProvidersByRole.find(role);
    const auto destination = destinationProvidersByRole.find(role);
    const auto policy = trustedSourcePolicyByRole.find(role);
    if (source == sourceProvidersByRole.end() ||
        (!withdrawal && destination == destinationProvidersByRole.end()) ||
        policy == trustedSourcePolicyByRole.end() || source->second.empty() ||
        (!withdrawal && destination->second.empty()) || source->second.size() > 4096 ||
        (!withdrawal && destination->second.size() > 4096) ||
        ndn::Name(source->second).toUri(ndn::name::UriFormat::ALTERNATE) != source->second ||
        (!withdrawal && ndn::Name(destination->second).toUri(ndn::name::UriFormat::ALTERNATE) !=
                          destination->second))
      throw NativeDiError("INVALID_HANDOFF_ROLE_MAP", "conversation", "handoff",
                          "handoff role map contains a noncanonical Provider name or missing role");
    sourceProviders.insert(source->second);
    if (!withdrawal)
      destinationProviders.insert(destination->second);
    const auto& trusted = policy->second;
    if (trusted.target.repoNode.empty() || trusted.target.providerIdentity.empty() ||
        trusted.target.servicePrefix.empty() || trusted.target.repoNode.size() > 4096 ||
        trusted.target.providerIdentity.size() > 4096 || trusted.target.servicePrefix.size() > 4096 ||
        ndn::Name(trusted.target.repoNode).toUri(ndn::name::UriFormat::ALTERNATE) != trusted.target.repoNode ||
        ndn::Name(trusted.target.providerIdentity).toUri(ndn::name::UriFormat::ALTERNATE) != trusted.target.providerIdentity ||
        ndn::Name(trusted.target.servicePrefix).toUri(ndn::name::UriFormat::ALTERNATE) !=
          trusted.target.servicePrefix)
      throw NativeDiError("INVALID_HANDOFF_TRUST_POLICY", "conversation", "handoff",
                          "each source role requires a complete pinned Repo and Producer trust policy");
  }
  if ((!withdrawal && destinationProviders.empty()) || destinationProviders.size() > 16 ||
      sourceProviders.empty() || sourceProviders.size() > 16 ||
      (!withdrawal && destinationProvidersByRole == sourceProvidersByRole))
    throw NativeDiError("INVALID_HANDOFF_DESTINATION", "conversation", "handoff",
                        "destination Providers must differ from the source roster and stay within bounds");

  const ndn::Name serviceName(m_requestContract->serviceName);
  if (serviceName.empty() ||
      serviceName.toUri(ndn::name::UriFormat::ALTERNATE) != m_requestContract->serviceName)
    throw NativeDiError("INVALID_HANDOFF_SERVICE", "local", "handoff",
                        "the configured service name is not canonical");

  NativeJson sourceBinding = NativeJson::array();
  NativeJson destinationBinding = NativeJson::array();
  NativeJson trustBinding = NativeJson::array();
  for (const auto& [role, provider] : sourceProvidersByRole)
    sourceBinding.push_back(NativeJson::array({role, provider}));
  for (const auto& [role, provider] : destinationProvidersByRole)
    destinationBinding.push_back(NativeJson::array({role, provider}));
  for (const auto& [role, policy] : trustedSourcePolicyByRole) {
    trustBinding.push_back(NativeJson::array({role, policy.target.repoNode,
      policy.target.providerIdentity, policy.target.servicePrefix}));
  }
  NativeJson withdrawalBinding = nullptr;
  if (withdrawal) {
    const auto& reply = withdrawal->reply;
    const ndn::Name withdrawingProvider(withdrawal->providerIdentity);
    if (reply.status != NativeWithdrawalQueryStatusV1::Intent || !reply.intent ||
        withdrawingProvider.empty() ||
        withdrawingProvider.toUri(ndn::name::UriFormat::ALTERNATE) !=
          withdrawal->providerIdentity ||
        reply.query.conversationId != conversationId ||
        reply.query.checkpointDigest != expectedCheckpointDigest)
      throw NativeDiError("WITHDRAWAL_INTENT_INVALID", "authorization", "withdrawal",
                          "save requires an authenticated current Provider intent");
    const auto& intent = *reply.intent;
    std::vector<std::string> localRoles;
    for (const auto& [role, source] : sourceProvidersByRole)
      if (source == withdrawal->providerIdentity)
        localRoles.push_back(role);
    if (localRoles.empty() || intent.ownerIdentity != ownerIdentity ||
        intent.serviceName != m_requestContract->serviceName ||
        intent.conversationId != conversationId ||
        intent.checkpointDigest != expectedCheckpointDigest ||
        intent.sourceRoleMapDigest != nativeRoleMapDigest(sourceProvidersByRole) ||
        intent.localRoles != localRoles ||
        intent.deadlineMs < handoffDeadlineUnixMs(deadline))
      throw NativeDiError("WITHDRAWAL_INTENT_BINDING_MISMATCH", "authorization", "withdrawal",
                          "intent must bind the complete current source roster and deadline");
    withdrawalBinding = NativeJson{
      {"provider", withdrawal->providerIdentity},
      {"intent", nativeWithdrawalIntentV1ToJson(intent)},
      {"proofDigest", nativePlanningDigest(std::string(
        reply.originalProofWire.begin(), reply.originalProofWire.end()))}};
  }
  const auto bindingDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"conversationId", conversationId}, {"checkpointDigest", expectedCheckpointDigest},
    {"source", sourceBinding}, {"destination", destinationBinding},
    {"trust", trustBinding}, {"withdrawal", withdrawalBinding},
    {"deadlineTicks", std::to_string(deadline.time_since_epoch().count())}}));

  auto registration = std::make_shared<HandoffRegistration>();
  registration->bindingDigest = bindingDigest;
  registration->checkpointDigest = expectedCheckpointDigest;
  registration->sourceProvidersByRole = sourceProvidersByRole;
  registration->destinationProvidersByRole = destinationProvidersByRole;
  registration->trustedSourcePolicyByRole = trustedSourcePolicyByRole;
  registration->withdrawal = std::move(withdrawal);
  registration->deadline = deadline;
  auto handle = ConversationHandoffHandle::create(newHandoffOperationId());
  registration->handle = std::make_shared<ConversationHandoffHandle>(handle);
  handle.setCoreIoThreadProbe([user = m_user] { return user->isOnIoThread(); });
  const std::weak_ptr<HandoffRegistration> weakRegistration = registration;
  handle.setCancel([weakRegistration] {
    const auto currentRegistration = weakRegistration.lock();
    if (!currentRegistration) return false;
    std::lock_guard<std::mutex> lock(currentRegistration->mutex);
    if (currentRegistration->settled || currentRegistration->commitReleased)
      return false;
    currentRegistration->cancellationRequested = true;
    return true;
  });
  auto boundaryGate = std::make_shared<NativeConversationHandoffBoundaryGateV1>(
    std::vector<std::string>(sourceProviders.begin(), sourceProviders.end()), deadline);
  const auto operationId = handle.operationId();
  const auto sourceRoleMapDigest = nativeRoleMapDigest(sourceProvidersByRole);
  const auto destinationRoleMapDigest = nativeRoleMapDigest(destinationProvidersByRole);
  const auto deadlineMs = handoffDeadlineUnixMs(deadline);
  const auto user = m_user;
  const auto coreOwner = m_ownerLease;
  const auto ownerKeys = m_runtime->kvOwnerKeys;
  const auto coordinator = m_conversations;
  const auto service = serviceName;

  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_closed)
      throw NativeDiError("RUNTIME_CLOSED", "local", "handoff",
                          "native inference client is closed");
    const auto existing = m_handoffRegistrations.find(conversationId);
    if (existing != m_handoffRegistrations.end()) {
      const auto& prior = existing->second;
      if (prior->bindingDigest != bindingDigest)
        throw NativeDiError("CONVERSATION_HANDOFF_CONFLICT", "conversation", "handoff",
                            "a different Provider switch is already active for this conversation");
      return *prior->handle;
    }
    m_handoffRegistrations.emplace(conversationId, registration);
  }
  std::shared_ptr<ndn_service_framework::OperationRuntime::WorkTicket> ticket;
  try {
    ticket = std::make_shared<ndn_service_framework::OperationRuntime::WorkTicket>(
      m_operationRuntime->acquire());
    m_operationRuntime->post(*ticket,
      [workerGate = m_handoffWorkerGate, ticket, registration, boundaryGate,
       user, coreOwner, ownerKeys, coordinator, service,
       conversationId, operationId, sourceRoleMapDigest, destinationRoleMapDigest,
       deadlineMs, ownerIdentity, sourceProviders] {
        const auto isCancelled = [registration] {
          std::lock_guard<std::mutex> lock(registration->mutex);
          return registration->cancellationRequested;
        };
        auto makeControl = [&](NativeConversationHandoffActionV1 action,
                               std::optional<NativeDurableStorageGrantSubmissionV1> submission = std::nullopt) {
          NativeConversationHandoffControlV1 control;
          control.action = action;
          control.operationId = operationId;
          control.conversationId = conversationId;
          control.checkpointDigest = registration->checkpointDigest;
          control.sourceRoleMapDigest = sourceRoleMapDigest;
          control.destinationRoleMapDigest = destinationRoleMapDigest;
          control.deadlineMs = deadlineMs;
          control.grantSubmission = std::move(submission);
          return control;
        };
        auto dispatch = [&](const std::string& provider,
                            NativeConversationHandoffActionV1 action,
                            std::optional<NativeDurableStorageGrantSubmissionV1> submission = std::nullopt) {
          auto control = makeControl(action, std::move(submission));
          std::shared_ptr<NativeHandoffPendingResponse> pending;
          if (registration->withdrawal) {
            NativeConversationHandoffControlV2 event;
            event.control = control;
            event.sourceProvidersByRole = registration->sourceProvidersByRole;
            event.trigger = NativeConversationSaveTriggerV2::WithdrawalSave;
            event.withdrawingProviderIdentity =
              registration->withdrawal->providerIdentity;
            event.withdrawalIntent = registration->withdrawal->reply.intent;
            event.withdrawalProofWire =
              registration->withdrawal->reply.originalProofWire;
            pending = dispatchHandoffWire(user, ndn::Name(provider), service,
              nativeCanonicalJson(nativeConversationHandoffControlV2ToJson(event)),
              "NativeConversationHandoffV2", registration->deadline);
          }
          else {
            pending = dispatchHandoffControl(user, ndn::Name(provider), service,
              control, registration->deadline);
          }
          return std::make_pair(std::move(control), std::move(pending));
        };
        auto receive = [&](const std::pair<NativeConversationHandoffControlV1,
                                            std::shared_ptr<NativeHandoffPendingResponse>>& request,
                           bool observeCancellation = true) {
          const auto wire = awaitHandoffResponse(request.second, registration->deadline,
            observeCancellation ? std::function<bool()>(isCancelled) : std::function<bool()>{});
          auto reply = nativeConversationHandoffReplyV1FromJson(wire);
          nativeValidateConversationHandoffReplyBindingV1(request.first, reply);
          return reply;
        };
        auto sendAndReceive = [&](const std::string& provider,
                                  NativeConversationHandoffActionV1 action,
                                  std::optional<NativeDurableStorageGrantSubmissionV1> submission = std::nullopt,
                                  bool observeCancellation = true) {
          const auto request = dispatch(provider, action, std::move(submission));
          return receive(request, observeCancellation);
        };
        auto settleCancellation = [&] {
          bool allCancelled = true;
          for (const auto& provider : sourceProviders) {
            try {
              const auto reply = sendAndReceive(provider, NativeConversationHandoffActionV1::Cancel,
                                                std::nullopt, false);
              allCancelled = allCancelled &&
                reply.state == NativeConversationHandoffStateV1::Cancelled;
            }
            catch (...) {
              allCancelled = false;
            }
          }
          return allCancelled;
        };
        auto eraseRegistration = [&] {
          std::lock_guard<std::mutex> gateLock(workerGate->mutex);
          auto* client = workerGate->client;
          if (!client)
            return;
          std::lock_guard<std::mutex> lock(client->m_mutex);
          const auto found = client->m_handoffRegistrations.find(conversationId);
          if (found != client->m_handoffRegistrations.end() && found->second == registration)
            client->m_handoffRegistrations.erase(found);
        };

        bool boundaryReleased = false;
        try {
          if (registration->withdrawal) {
            const auto& departure = *registration->withdrawal;
            const auto provider = ndn::Name(departure.providerIdentity);
            const auto now = static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
            nativeValidateWithdrawalIntentProofV1(departure.reply.originalProofWire,
              provider, *departure.reply.intent, now,
              [user, deadline = registration->deadline](const ndn::Data& data,
                                                      const ndn::Name& expected) {
                const auto& wire = data.wireEncode();
                return user->validateProducerPacketWireUntil(
                  std::vector<std::uint8_t>(wire.begin(), wire.end()), expected, deadline);
              });
          }
          std::map<std::string,
            std::pair<NativeConversationHandoffControlV1,
                      std::shared_ptr<NativeHandoffPendingResponse>>> begins;
          for (const auto& provider : sourceProviders)
            begins.emplace(provider, dispatch(provider, NativeConversationHandoffActionV1::Begin));

          std::map<std::string, NativeConversationHandoffReplyV1> states;
          for (const auto& [provider, request] : begins)
            states.emplace(provider, receive(request));

          std::map<std::string, NativeDurableStorageGrantSubmissionV1> grantsByProvider;
          auto satisfyGrantChallenge = [&](const std::string& provider,
                                           const NativeDurableStorageGrantChallengeV1& challenge) {
            if (challenge.operationId != operationId ||
                challenge.checkpointDigest != registration->checkpointDigest ||
                challenge.roleMapDigest != sourceRoleMapDigest || challenge.roles.empty())
              throw NativeDiError("HANDOFF_GRANT_CHALLENGE_MISMATCH", "provider", "grant",
                "Provider grant challenge does not match the immutable handoff event");
            std::set<std::string> expectedRoles;
            for (const auto& [role, selected] : registration->sourceProvidersByRole)
              if (selected == provider) expectedRoles.insert(role);
            if (challenge.roles.size() != expectedRoles.size())
              throw NativeDiError("HANDOFF_GRANT_ROLE_SET_MISMATCH", "provider", "grant",
                "Provider challenge does not cover exactly its source roles");
            for (const auto& role : challenge.roles) {
              const auto policy = registration->trustedSourcePolicyByRole.find(role.roleName);
              if (expectedRoles.erase(role.roleName) != 1 ||
                  policy == registration->trustedSourcePolicyByRole.end() ||
                  policy->second.target.repoNode != role.repoTarget.repoNode ||
                  policy->second.target.providerIdentity != role.repoTarget.providerIdentity ||
                  policy->second.target.servicePrefix != role.repoTarget.servicePrefix ||
                  role.writerIdentity != provider || role.manifestName.empty())
                throw NativeDiError("HANDOFF_GRANT_TARGET_MISMATCH", "provider", "grant",
                  "Source challenge differs from the pinned role and Repo target");
            }
            if (!expectedRoles.empty())
              throw NativeDiError("HANDOFF_GRANT_ROLE_SET_MISMATCH", "provider", "grant",
                "Provider challenge omitted a source role");
            NativeDurableStorageGrantSubmissionV1 submission;
            submission.operationId = operationId;
            submission.checkpointDigest = registration->checkpointDigest;
            submission.snapshotDigest = challenge.snapshotDigest;
            submission.roleMapDigest = challenge.roleMapDigest;
            for (const auto& role : challenge.roles) {
              if (isCancelled())
                throw NativeDiError("CANCELLED", "conversation", "grant",
                  "handoff cancelled before the complete grant set");
              submission.grants.push_back(nativeGrantKvRoleStorage(user, operationId, role,
                deadlineMs, registration->deadline));
            }
            nativeValidateDurableStorageGrantSubmissionV1(challenge, submission, ownerIdentity);
            return submission;
          };

          std::set<std::string> boundaryReadyProviders;
          auto observeReply = [&](const std::string& provider,
                                  NativeConversationHandoffReplyV1 reply) {
            if (reply.state == NativeConversationHandoffStateV1::GrantRequired) {
              if (!reply.grantChallenge)
                throw NativeDiError("HANDOFF_GRANT_CHALLENGE_MISSING", "provider", "grant",
                                    "Provider requested a grant without a typed challenge");
              auto existingGrant = grantsByProvider.find(provider);
              auto submission = existingGrant == grantsByProvider.end()
                ? satisfyGrantChallenge(provider, *reply.grantChallenge)
                : existingGrant->second;
              const auto grantReply = sendAndReceive(provider,
                NativeConversationHandoffActionV1::Grant, submission);
              grantsByProvider[provider] = std::move(submission);
              states[provider] = grantReply;
              return;
            }
            if (reply.state == NativeConversationHandoffStateV1::BoundaryReady) {
              if (!grantsByProvider.count(provider))
                throw NativeDiError("HANDOFF_BOUNDARY_BEFORE_GRANT", "provider", "handoff",
                                    "Provider reached its packet boundary before exact Repo grants were submitted");
              if (!boundaryGate->reportBoundaryReady(provider))
                throw NativeDiError("CANCELLED", "conversation", "handoff",
                                    "handoff was cancelled before the all-Provider boundary");
              boundaryReadyProviders.insert(provider);
            }
            else if (reply.state == NativeConversationHandoffStateV1::Cancelled)
              throw NativeDiError("CANCELLED", "provider", "handoff",
                                  "a source Provider cancelled the handoff before COMMIT");
            else if (reply.state == NativeConversationHandoffStateV1::Saved ||
                     reply.state == NativeConversationHandoffStateV1::CancelClosed)
              throw NativeDiError("HANDOFF_INVALID_PROVIDER_STATE", "provider", "handoff",
                                  "Provider returned a state that is invalid before global COMMIT");
            states[provider] = std::move(reply);
          };

          for (auto& [provider, reply] : states)
            observeReply(provider, std::move(reply));
          while (boundaryReadyProviders.size() != sourceProviders.size()) {
            if (isCancelled())
              throw NativeDiError("CANCELLED", "conversation", "handoff",
                                  "conversation handoff was cancelled before the all-Provider boundary");
            for (const auto& provider : sourceProviders) {
              if (boundaryReadyProviders.count(provider)) continue;
              const auto reply = sendAndReceive(provider, NativeConversationHandoffActionV1::Poll);
              observeReply(provider, reply);
            }
            if (boundaryReadyProviders.size() != sourceProviders.size())
              std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }

          {
            std::lock_guard<std::mutex> lock(registration->mutex);
            if (registration->cancellationRequested || !boundaryGate->releaseCommit()) {
              (void)boundaryGate->cancel();
              throw NativeDiError("CANCELLED", "conversation", "handoff",
                                  "handoff cancellation won before the global COMMIT barrier");
            }
            registration->commitReleased = true;
            boundaryReleased = true;
          }

          std::map<std::string,
            std::pair<NativeConversationHandoffControlV1,
                      std::shared_ptr<NativeHandoffPendingResponse>>> commits;
          for (const auto& provider : sourceProviders)
            commits.emplace(provider, dispatch(provider, NativeConversationHandoffActionV1::Commit));
          std::map<std::string, bool> saved;
          std::map<std::string, NativeJson> referencesByRole;
          auto acceptSaved = [&](const std::string& provider,
                                 const NativeConversationHandoffReplyV1& reply) {
            if (reply.state != NativeConversationHandoffStateV1::Saved) return false;
            std::set<std::string> expectedProviderRoles;
            for (const auto& [role, selectedProvider] : registration->sourceProvidersByRole)
              if (selectedProvider == provider) expectedProviderRoles.insert(role);
            if (reply.ownerReferencesByRole.size() != expectedProviderRoles.size())
              throw NativeDiError("HANDOFF_SAVED_ROLE_SET_MISMATCH", "provider", "handoff",
                                  "Provider saved reply does not cover exactly its source roles");
            for (const auto& [role, reference] : reply.ownerReferencesByRole) {
              if (expectedProviderRoles.erase(role) != 1 || !reference.is_object() ||
                  !referencesByRole.emplace(role, reference).second)
                throw NativeDiError("HANDOFF_SAVED_ROLE_SET_MISMATCH", "provider", "handoff",
                                    "Provider saved reply contains a duplicate, foreign, or malformed role reference");
            }
            if (!expectedProviderRoles.empty())
              throw NativeDiError("HANDOFF_SAVED_ROLE_SET_MISMATCH", "provider", "handoff",
                                  "Provider saved reply omitted a source role reference");
            saved[provider] = true;
            return true;
          };
          for (const auto& [provider, request] : commits) {
            const auto reply = receive(request, false);
            saved[provider] = false;
            (void)acceptSaved(provider, reply);
            if (reply.state != NativeConversationHandoffStateV1::Saved &&
                reply.state != NativeConversationHandoffStateV1::Pending &&
                reply.state != NativeConversationHandoffStateV1::CancelClosed &&
                reply.state != NativeConversationHandoffStateV1::BoundaryReady)
              throw NativeDiError("HANDOFF_INVALID_PROVIDER_STATE", "provider", "handoff",
                                  "Provider returned an invalid state after COMMIT");
          }
          while (std::any_of(saved.begin(), saved.end(),
                             [](const auto& entry) { return !entry.second; })) {
            for (const auto& provider : sourceProviders) {
              if (saved[provider]) continue;
              const auto reply = sendAndReceive(provider, NativeConversationHandoffActionV1::Poll,
                                                std::nullopt, false);
              if (!acceptSaved(provider, reply) &&
                  reply.state != NativeConversationHandoffStateV1::Pending &&
                  reply.state != NativeConversationHandoffStateV1::CancelClosed &&
                  reply.state != NativeConversationHandoffStateV1::BoundaryReady)
                throw NativeDiError("HANDOFF_INVALID_PROVIDER_STATE", "provider", "handoff",
                                    "Provider returned an invalid post-COMMIT state");
            }
            if (std::any_of(saved.begin(), saved.end(),
                            [](const auto& entry) { return !entry.second; }))
              std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }

          const auto promoted = NativeKvHandoffOwner::verifyAndPromote(user, coreOwner,
            registration, coordinator, ownerKeys, operationId, conversationId,
            registration->checkpointDigest, NativeJson(referencesByRole),
            registration->destinationProvidersByRole, registration->trustedSourcePolicyByRole,
            registration->deadline, [isCancelled] {
              if (isCancelled())
                throw NativeDiError("CANCELLED", "conversation", "promotion",
                  "handoff was cancelled before durable promotion");
            });
          if (registration->withdrawal) {
            if (!promoted.protectedKvReferences ||
                promoted.protectedKvReferences->size() !=
                  registration->sourceProvidersByRole.size())
              throw NativeDiError("WITHDRAWAL_ROLE_SET_INCOMPLETE", "conversation", "withdrawal",
                                  "Owner cannot confirm an incomplete durable role set");
            const auto& intent = *registration->withdrawal->reply.intent;
            NativeJson journalBody{{"checkpoint",
              nativeConversationBase64Encode(promoted.checkpoint.wire)},
              {"references", *promoted.protectedKvReferences}};
            journalBody["nextTurnProvidersByRole"] = promoted.nextTurnProvidersByRole;
            NativeWithdrawalConfirmV1 confirm;
            confirm.withdrawalId = intent.withdrawalId;
            confirm.registrationGeneration = intent.registrationGeneration;
            confirm.conversationId = conversationId;
            confirm.checkpointDigest = registration->checkpointDigest;
            confirm.operationId = operationId;
            confirm.completeRoleSetDigest = nativePlanningDigest(
              nativeCanonicalJson(*promoted.protectedKvReferences));
            // The journal appends the same canonical payload only after its
            // encrypted transaction is durable. Bind confirmation to it.
            confirm.journalDigest = nativePlanningDigest(
              nativeConversationCanonicalJson(journalBody));
            confirm.deadlineMs = intent.deadlineMs;
            const auto confirmWire = nativeConversationCanonicalJson(
              nativeWithdrawalConfirmV1ToJson(confirm));
            for (;;) {
              const auto attemptDeadline = std::min(registration->deadline,
                std::chrono::steady_clock::now() + std::chrono::seconds(2));
              try {
                auto pendingConfirm = dispatchHandoffWire(user,
                  ndn::Name(registration->withdrawal->providerIdentity), service,
                  confirmWire, "NativeConversationHandoffV2", attemptDeadline);
                const auto confirmReply = nativeWithdrawalConfirmReplyV1FromJson(
                  awaitHandoffResponse(pendingConfirm, attemptDeadline));
                if (nativeWithdrawalConfirmV1ToJson(confirmReply.confirm) !=
                    nativeWithdrawalConfirmV1ToJson(confirm))
                  throw NativeDiError("WITHDRAWAL_CONFIRM_REPLY_MISMATCH", "provider", "withdrawal",
                                      "Provider confirmation reply changed the durable binding");
                break;
              }
              catch (const NativeDiError& error) {
                if ((error.code() != "HANDOFF_PROVIDER_TIMEOUT" &&
                     error.code() != "HANDOFF_DEADLINE_EXPIRED") ||
                    std::chrono::steady_clock::now() >= registration->deadline)
                  throw;
              }
            }
          }
          {
            std::lock_guard<std::mutex> lock(registration->mutex);
            registration->settled = true;
          }
          eraseRegistration();
          if (registration->withdrawal)
            registration->handle->setSavedWithoutPlacement();
          else
            registration->handle->setPromoted();
        }
        catch (...) {
          const auto failure = std::current_exception();
          bool cancellationRequested = false;
          {
            std::lock_guard<std::mutex> lock(registration->mutex);
            cancellationRequested = registration->cancellationRequested;
            if (!registration->commitReleased)
              (void)boundaryGate->cancel();
            registration->settled = true;
          }
          const bool cancellationSettled = !boundaryReleased && settleCancellation();
          eraseRegistration();
          if (cancellationRequested && cancellationSettled)
            registration->handle->setCancelled();
          else
            registration->handle->setFailed(failure);
        }
      });
  }
  catch (...) {
    {
      std::lock_guard<std::mutex> lock(registration->mutex);
      registration->settled = true;
    }
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      const auto found = m_handoffRegistrations.find(conversationId);
      if (found != m_handoffRegistrations.end() && found->second == registration)
        m_handoffRegistrations.erase(found);
    }
    handle.setFailed(std::current_exception());
    throw;
  }
  return handle;
}

void NativeInferenceClient::registerDepartureWatchLifecycle(
  std::weak_ptr<void> owner, std::function<void()> cancel,
  std::function<bool(std::chrono::milliseconds)> drain,
  std::function<bool()> isQuiescent,
  std::function<void(std::function<void()>)> setNotifier)
{
  if (owner.expired() || !cancel || !drain || !isQuiescent || !setNotifier)
    throw NativeDiError("INVALID_DEPARTURE_WATCH", "local", "watch",
                        "departure watch lifecycle is incomplete");
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_closed)
    throw NativeDiError("RUNTIME_CLOSED", "local", "watch",
                        "native inference client is closed");
  m_departureWatches.erase(std::remove_if(m_departureWatches.begin(),
    m_departureWatches.end(), [](const auto& entry) { return entry.owner.expired(); }),
    m_departureWatches.end());
  setNotifier(m_drainNotifier);
  m_departureWatches.push_back({std::move(owner), std::move(cancel), std::move(drain),
                                std::move(isQuiescent), std::move(setNotifier)});
}

bool NativeInferenceClient::isCoreIoThread() const noexcept
{
  return m_user && m_user->isOnIoThread();
}

void NativeInferenceClient::close() noexcept
{
  std::vector<std::shared_ptr<NativeInferenceHandle::Operation>> operations;
  std::vector<std::shared_ptr<HandoffRegistration>> handoffs;
  std::vector<DepartureWatchLifecycle> watches;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_closed) return;
    m_closed = true;
    {
      std::lock_guard<std::mutex> registryLock(m_operationRegistry->mutex);
      for (auto& entry : m_operationRegistry->pending)
        operations.push_back(std::move(entry.second));
      m_operationRegistry->pending.clear();
    }
    for (const auto& weak : m_operations) {
      if (const auto operation = weak.lock(); operation &&
          std::none_of(operations.begin(), operations.end(),
                       [&operation](const auto& existing) {
                         return existing.get() == operation.get();
                       })) {
        operations.push_back(operation);
      }
    }
    for (const auto& entry : m_handoffRegistrations)
      handoffs.push_back(entry.second);
    watches = m_departureWatches;
    m_closedOperations = operations;
    m_operations.clear();
  }
  for (const auto& operation : operations)
    logClientLifecyclePhase(operation, "closeBegin");
  for (const auto& operation : operations) {
    cancelOperation(operation);
  }
  for (const auto& handoff : handoffs) {
    if (handoff && handoff->handle)
      (void)handoff->handle->cancel();
  }
  for (const auto& watch : watches)
    if (watch.cancel) watch.cancel();
  // The Core runtime owns the request worker, timers, and notification
  // deliveries.  Closing it rejects new work and lets existing callbacks
  // converge through its join/drain barrier.
  if (m_adviceWorker)
    m_adviceWorker->close();
  m_operationRuntime->close();
}

void NativeInferenceClient::failIo(const std::string& reason) noexcept
{
  std::vector<std::shared_ptr<NativeInferenceHandle::Operation>> operations;
  std::vector<std::shared_ptr<HandoffRegistration>> handoffs;
  std::vector<DepartureWatchLifecycle> watches;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_closed)
      return;
    m_closed = true;
    {
      std::lock_guard<std::mutex> registryLock(m_operationRegistry->mutex);
      for (auto& entry : m_operationRegistry->pending)
        operations.push_back(std::move(entry.second));
      m_operationRegistry->pending.clear();
    }
    for (const auto& weak : m_operations) {
      if (const auto operation = weak.lock(); operation &&
          std::none_of(operations.begin(), operations.end(),
                       [&operation](const auto& existing) {
                         return existing.get() == operation.get();
                       })) {
        operations.push_back(operation);
      }
    }
    for (const auto& entry : m_handoffRegistrations)
      handoffs.push_back(entry.second);
    watches = m_departureWatches;
    m_closedOperations = operations;
    m_operations.clear();
  }
  for (const auto& handoff : handoffs) {
    if (handoff && handoff->handle)
      (void)handoff->handle->cancel();
  }
  for (const auto& watch : watches)
    if (watch.cancel) watch.cancel();
  for (const auto& operation : operations)
    logClientLifecyclePhase(operation, "closeBegin");
  for (const auto& operation : operations) {
    try {
      auto error = std::make_shared<NativeDiError>(
        "NATIVE_REQUEST_FAILED", "runtime", "transport",
        reason.empty() ? "Core Face I/O failed" : "Core Face I/O failed: " + reason,
        operation->requestId, operation->attempt);
      markTerminal(operation, NativeRequestStatus::Failed, std::move(error), nullptr, 0, true);
    }
    catch (...) {
      // Preserve the original Face failure even if one request's terminal
      // delivery or synchronous cleanup is itself unavailable.
    }
  }
  if (m_adviceWorker)
    m_adviceWorker->close();
  m_operationRuntime->close();
}

bool NativeInferenceClient::drain(std::chrono::milliseconds timeout)
{
  if (timeout.count() < 0)
    throw NativeDiError("INVALID_ARGUMENT", "local", "lifecycle",
                        "native client drain timeout must not be negative");
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  try {
    const auto now = std::chrono::steady_clock::now();
    const auto remaining = now >= deadline ? std::chrono::milliseconds(0) :
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    if (!m_operationRuntime || !m_operationRuntime->drain(remaining))
      return false;
    if (m_adviceWorker) {
      const auto left = [&] {
        return std::max(std::chrono::milliseconds(0),
          std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()));
      };
      if (!m_adviceWorker->drain(left()) || !m_adviceWorker->joinAfterDrain(left()))
        return false;
    }
    std::vector<DepartureWatchLifecycle> watches;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      watches = m_departureWatches;
    }
    for (const auto& watch : watches) {
      if (watch.owner.expired()) continue;
      const auto now = std::chrono::steady_clock::now();
      const auto watchRemaining = now >= deadline ? std::chrono::milliseconds(0) :
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      if (!watch.drain || !watch.drain(watchRemaining)) return false;
    }
    if (m_ioCleanupState) {
      std::unique_lock<std::mutex> lock(m_ioCleanupState->mutex);
      if (!m_ioCleanupState->condition.wait_until(lock, deadline, [this] {
        return !m_ioCleanupState ||
               m_ioCleanupState->pending.load(std::memory_order_acquire) == 0;
      })) {
        return false;
      }
    }
    {
      const auto now = std::chrono::steady_clock::now();
      const auto remaining = now >= deadline ? std::chrono::milliseconds(0) :
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      if (!m_user->waitForCollaborationPublishIdle(remaining)) {
        return false;
      }
    }
    std::vector<std::shared_ptr<NativeInferenceHandle::Operation>> drained;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      drained.swap(m_closedOperations);
    }
    for (const auto& operation : drained)
      logClientLifecyclePhase(operation, "drainEnd");
    {
      const auto now = std::chrono::steady_clock::now();
      const auto remaining = now >= deadline ? std::chrono::milliseconds(0) :
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      if (!m_operationRuntime->joinAfterDrain(remaining))
        return false;
    }
    return true;
  }
  catch (const ndn_service_framework::OperationError& error) {
    if (error.code() == ndn_service_framework::OperationErrorCode::WouldDeadlock)
      throw NativeDiError("WOULD_DEADLOCK", "local", "lifecycle", error.what());
    throw NativeDiError("CLIENT_CLOSED", "local", "lifecycle", error.what());
  }
}

void NativeInferenceClient::setDrainNotifier(std::function<void()> notifier)
{
  std::vector<DepartureWatchLifecycle> watches;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_drainNotifier = notifier;
    watches = m_departureWatches;
  }
  for (const auto& watch : watches)
    if (!watch.owner.expired()) watch.setNotifier(notifier);
  if (m_ioCleanupState) {
    std::lock_guard<std::mutex> lock(m_ioCleanupState->mutex);
    m_ioCleanupState->notifyOwner = notifier;
  }
  if (m_adviceWorker)
    m_adviceWorker->setNotifyCallback(notifier);
  m_operationRuntime->setNotifyCallback(std::move(notifier));
}

bool NativeInferenceClient::isQuiescent() const noexcept
{
  if ((m_operationRuntime && !m_operationRuntime->isQuiescent()) ||
      (m_adviceWorker && !m_adviceWorker->isQuiescent()) ||
      (m_ioCleanupState &&
       m_ioCleanupState->pending.load(std::memory_order_acquire) != 0))
    return false;
  try {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& watch : m_departureWatches)
      if (!watch.owner.expired() && !watch.isQuiescent()) return false;
    return true;
  }
  catch (...) { return false; }
}

bool NativeInferenceClient::isWorkerThread() const noexcept
{
  return (m_operationRuntime && m_operationRuntime->isWorkerThread()) ||
         (m_adviceWorker && m_adviceWorker->isWorkerThread());
}

std::shared_ptr<NativeConversationCoordinator>
NativeInferenceClient::conversationCoordinator() const noexcept
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_conversations;
}

} // namespace ndnsf::di
