#include <ndn-cxx/name.hpp>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeAuthenticatedGrantClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactPolicyAuthority.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/control-byte-inventory.hpp"
#include "ndn-service-framework/ServiceUser.hpp"
#include <openssl/evp.h>
#include <boost/scope_exit.hpp>
#include <algorithm>
#include <condition_variable>
#include <mutex>

namespace ndnsf::di {
namespace {
std::uint64_t nowMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
}
// ndn-cxx's DEFAULT_FRESHNESS_PERIOD is zero, while the Core APP-data
// primitive requires a positive cache lifetime. Grants are issued with a
// bounded lifetime by the authority, so keep the publication cache window
// at the one-minute native grant default.
constexpr auto kGrantFreshness = ndn::time::milliseconds(60000);
NativeAuthenticatedGrantClient::Publish corePublisher(
  std::shared_ptr<ndn_service_framework::ServiceUser> user)
{
  if (!user) throw std::invalid_argument("grant Core owner is missing");
  return [user = std::move(user)](const std::string& name, const std::string& wire,
                                 const NativeGrantControl& control) {
    control.check();
    if (user->isOnIoThread()) throw std::logic_error("grant acquisition cannot wait on Core I/O thread");
    struct Pending {
      std::mutex mutex;
      std::condition_variable changed;
      std::atomic<bool> abandoned{false};
      bool done = false;
      std::string name;
      std::exception_ptr error;
    };
    auto pending = std::make_shared<Pending>();
    struct Abandon {
      std::shared_ptr<Pending> state;
      ~Abandon() { state->abandoned.store(true); }
    } abandon{pending};
    user->postToIo([user, pending, name, wire, control] {
      if (pending->abandoned.load()) return;
      std::string published;
      std::exception_ptr error;
      try {
        control.check();
        published = user->publishSignedAppData(ndn::Name(name),
          ndn::Buffer(wire.begin(), wire.end()), kGrantFreshness).toUri();
        if (control.workStatistics) {
          control.workStatistics->addCount("grant.corePublishedBytes", wire.size());
          control.workStatistics->addCount("grant.corePublishedObjects", 1);
        }
      } catch (...) { error = std::current_exception(); }
      std::lock_guard<std::mutex> lock(pending->mutex);
      if (pending->abandoned.load()) return;
      pending->name = std::move(published); pending->error = error; pending->done = true;
      pending->changed.notify_all();
    });
    std::unique_lock<std::mutex> lock(pending->mutex);
    while (!pending->done) {
      control.check();
      pending->changed.wait_until(lock, std::min(control.deadline,
        std::chrono::system_clock::now() + std::chrono::milliseconds(10)));
    }
    control.check();
    if (pending->error) std::rethrow_exception(pending->error);
    return pending->name;
  };
}

NativeAuthenticatedGrantClient::Issue coreIssue(
  std::shared_ptr<ndn_service_framework::ServiceUser> user,
  std::string authorityIdentity,
  std::string authorityService)
{
  if (!user || authorityIdentity.empty() || authorityService.empty()) {
    throw std::invalid_argument("grant authority Core transport configuration is incomplete");
  }
  return [user = std::move(user), authorityIdentity = std::move(authorityIdentity),
          authorityService = std::move(authorityService)](
           const NativeSignedGrantRequest& request,
           const std::string& publishedManifestJson,
           std::uint64_t expiresAtMs,
           const NativeGrantControl& control) {
    control.check();
    if (user->isOnIoThread()) {
      throw std::logic_error("grant authority acquisition cannot wait on Core I/O thread");
    }
    struct Pending {
      std::mutex mutex;
      std::condition_variable changed;
      std::atomic<bool> abandoned{false};
      bool done = false;
      std::exception_ptr error;
      ndn_service_framework::ResponseMessage response;
      bool responseObserved = false;
    };
    auto pending = std::make_shared<Pending>();
    struct Abandon {
      std::shared_ptr<Pending> state;
      ~Abandon() { state->abandoned.store(true); }
    } abandon{pending};

    const auto coreStatistics = control.workStatistics
      ? std::make_shared<ndn_service_framework::ControlByteStatistics>(true) : nullptr;
    if (control.workStatistics)
      control.workStatistics->addCount("grant.authorityCoreCalls", 1);
    BOOST_SCOPE_EXIT_ALL(&) {
      if (coreStatistics) {
        bool responseObserved = false;
        try {
          std::lock_guard<std::mutex> lock(pending->mutex);
          responseObserved = pending->responseObserved;
        }
        catch (...) {
          coreStatistics->invalidate();
        }
        control.workStatistics->addCount("grant.authorityResponseObservedCalls",
                                         responseObserved ? 1 : 0);
        (void)detail::mergeControlByteInventory(*control.workStatistics, coreStatistics->seal(),
                                               detail::ControlInventoryScope::GRANT_AUTHORITY);
      }
    };

    NativeGrantAuthorityRequest authorityRequest{request, expiresAtMs, publishedManifestJson};
    const auto wire = nativeGrantAuthorityRequestJson(authorityRequest);
    if (control.workStatistics) {
      control.workStatistics->addCount("grant.authorityRequestJsonBytes", wire.size());
      control.workStatistics->addCount("grant.authorityRequestJsonObjects", 1);
    }
    ndn_service_framework::RequestMessage message;
    ndn::Buffer payload(reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size());
    message.setPayload(payload, payload.size());
    // A grant is infrequent. Ask Core for one token when it refills the scoped pool.
    message.setTokens({{"targeted.scoped_batch_hint", "1"}});
    const auto now = std::chrono::system_clock::now();
    if (now >= control.deadline) {
      control.check();
      throw std::runtime_error("DI_PROTECTED_GRANT_REJECTED: authority request deadline expired");
    }
    const auto boundedDeadline = std::min(control.deadline,
      now + std::chrono::milliseconds(60000));
    const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      boundedDeadline - now).count();
    const auto timeoutMs = static_cast<int>(std::max<std::int64_t>(1, remainingMs));
    const auto completeWithError = [](const std::shared_ptr<Pending>& state,
                                      std::exception_ptr error) {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->abandoned.load() || state->done) return;
      state->error = std::move(error);
      state->done = true;
      state->changed.notify_all();
    };
    const auto timeoutHandler = [pending, completeWithError](const ndn::Name&) {
      completeWithError(pending, std::make_exception_ptr(std::runtime_error(
        "DI_PROTECTED_GRANT_REJECTED: authority request timed out")));
    };
    const auto responseHandler = [pending](const ndn_service_framework::ResponseMessage& response) {
      std::lock_guard<std::mutex> lock(pending->mutex);
      if (pending->abandoned.load() || pending->done) return;
      pending->response = response;
      pending->responseObserved = true;
      pending->done = true;
      pending->changed.notify_all();
    };

    // RequestServiceTargeted mutates ServiceUser's pending-call maps and must
    // run on the Face's existing IO context.  The native planner remains the
    // blocking worker: it waits on Pending while the Core owns admission,
    // publication, timeout and callback state.  Abandoning the wait before
    // dispatch makes the queued closure a no-op; abandoning after dispatch
    // leaves Core's own bounded timeout to erase its pending call, while late
    // callbacks are ignored by the shared state.
    auto queueStarted = detail::nativePhaseStarted();
    std::string traceRequestId, traceProvider, traceGrantViewDigest;
    if (queueStarted.enabled) {
      try {
        traceRequestId = request.requestId;
        traceProvider = request.providerIdentity;
        traceGrantViewDigest = request.grantViewDigest;
      }
      catch (...) {
        queueStarted.enabled = false;
        traceRequestId.clear();
        traceProvider.clear();
        traceGrantViewDigest.clear();
      }
    }
    // This interval crosses workers: only the same-process steady clock is valid.
    queueStarted.threadCpuNs = -1;
    if (queueStarted.enabled) queueStarted.wall = std::chrono::steady_clock::now();
    const ndn::Name authority(authorityIdentity);
    user->postToIo([user, pending, authorityIdentity = std::move(authorityIdentity),
                    authorityService = std::move(authorityService), message = std::move(message),
                    timeoutMs, control, coreStatistics, timeoutHandler, responseHandler,
                    completeWithError, queueStarted,
                    traceRequestId = std::move(traceRequestId),
                     traceProvider = std::move(traceProvider),
                     traceGrantViewDigest = std::move(traceGrantViewDigest),
                    attempt = request.attempt] () mutable {
      if (pending->abandoned.load()) return;
      detail::logNativeWorkPhase(traceRequestId, "grant_authority_io_queue",
                                 queueStarted, traceProvider, attempt);
      const auto admissionStarted = queueStarted.enabled
        ? detail::nativePhaseStarted() : detail::NativePhaseTiming{};
      bool admissionFinished = false;
      try {
        control.check();
        const auto requestId = user->RequestServiceTargeted(
          ndn::Name(authorityIdentity), ndn::Name(authorityService), std::move(message),
          timeoutMs, timeoutHandler, responseHandler, coreStatistics);
        admissionFinished = true;
        detail::logNativeWorkPhase(traceRequestId, "grant_authority_io_admission",
                                   admissionStarted, traceProvider, attempt);
        if (queueStarted.enabled && !requestId.empty()) {
          try {
            // API return is a child-identity join, not the request's send time.
            // Diagnostic failures must not turn an admitted call into an error.
            logRuntimePhase("di-grant", "authorityDispatched", traceRequestId,
              std::to_string(attempt), {{"coreRequestId", requestId.toUri()},
              {"authorityIdentity", authorityIdentity}, {"targetProvider", traceProvider},
              {"grantViewDigest", traceGrantViewDigest}});
          }
          catch (...) {
          }
        }
        if (requestId.empty()) {
          completeWithError(pending, std::make_exception_ptr(std::runtime_error(
            "DI_PROTECTED_GRANT_REJECTED: authority request was not admitted")));
          return;
        }
        std::lock_guard<std::mutex> lock(pending->mutex);
        if (pending->abandoned.load() || pending->done) return;
      }
      catch (...) {
        if (!admissionFinished)
          detail::logNativeWorkPhase(traceRequestId, "grant_authority_io_admission",
                                     admissionStarted, traceProvider, attempt);
        completeWithError(pending, std::current_exception());
      }
    });

    std::unique_lock<std::mutex> lock(pending->mutex);
    while (!pending->done) {
      control.check();
      pending->changed.wait_until(lock, std::min(control.deadline,
        std::chrono::system_clock::now() + std::chrono::milliseconds(10)));
    }
    control.check();
    if (pending->error) std::rethrow_exception(pending->error);
    if (user->usesInvocationV3() &&
        (pending->response.getProviderIdentity().empty() ||
         ndn::Name(pending->response.getProviderIdentity()) != authority))
      throw std::runtime_error("DI_PROTECTED_GRANT_REJECTED: authority identity mismatch");
    if (!pending->response.getStatus()) {
      throw std::runtime_error("DI_PROTECTED_GRANT_REJECTED: authority rejected request: " +
                               pending->response.getErrorInfo());
    }
    const auto decodeStarted = detail::nativePhaseStarted();
    const auto responsePayload = pending->response.getPayload();
    if (responsePayload.empty()) {
      throw std::runtime_error("DI_PROTECTED_GRANT_REJECTED: authority returned an empty grant");
    }
    auto grant = nativeKeyGrantFromJson(std::string(
      reinterpret_cast<const char*>(responsePayload.data()), responsePayload.size()));
    detail::logNativeWorkPhase(request.requestId, "grant_authority_response_decode",
                               decodeStarted, request.providerIdentity, request.attempt);
    return grant;
  };
}
}

NativeAuthenticatedGrantClient::Publish NativeAuthenticatedGrantClient::publishThroughCore(
  std::shared_ptr<ndn_service_framework::ServiceUser> user)
{
  return corePublisher(std::move(user));
}

void NativeGrantControl::check() const
{
  if ((cancelled && cancelled->load()) || std::chrono::system_clock::now() >= deadline)
    throw std::runtime_error("DI_PROTECTED_GRANT_REJECTED: grant cancelled or deadline expired");
}

NativeAuthenticatedGrantClient::NativeAuthenticatedGrantClient(std::string requester,
  std::shared_ptr<EVP_PKEY> requesterKey, std::string authority, std::string authorityPublicKeyRaw,
  std::shared_ptr<const NativeArtifactGrantIssuer> issuer,
  std::shared_ptr<ndn_service_framework::ServiceUser> user)
  : NativeAuthenticatedGrantClient(std::move(requester), std::move(requesterKey),
      std::move(authority), std::move(authorityPublicKeyRaw), std::move(issuer), corePublisher(std::move(user)))
{}

NativeAuthenticatedGrantClient::NativeAuthenticatedGrantClient(std::string requester,
  std::shared_ptr<EVP_PKEY> requesterKey, std::string authority, std::string authorityPublicKeyRaw,
  std::shared_ptr<const NativeArtifactGrantIssuer> issuer, Publish publish, Clock clock)
  : m_requester(std::move(requester)), m_authority(std::move(authority)),
    m_authorityPublicKey(std::move(authorityPublicKeyRaw)), m_requesterKey(std::move(requesterKey)),
    m_protectionEpoch(issuer ? issuer->protectionEpoch() : std::string{}),
    m_issue([issuer = std::move(issuer), issueClock = clock ? clock : Clock(nowMs)](
                                          const NativeSignedGrantRequest& request,
                                          const std::string& manifest,
                                          std::uint64_t expiresAtMs,
                                          const NativeGrantControl& control) {
      control.check();
      if (!issuer) throw std::runtime_error("DI_PROTECTED_GRANT_REJECTED: local issuer is missing");
      auto result = issuer->issue(request, issueClock(), expiresAtMs, manifest);
      control.check();
      return result;
    }),
    m_publish(std::move(publish)), m_clock(clock ? std::move(clock) : Clock(nowMs))
{
  if (m_requester.empty() || m_authority.empty() || m_requester == m_authority ||
      !m_requesterKey || EVP_PKEY_id(m_requesterKey.get()) != EVP_PKEY_ED25519 ||
      m_authorityPublicKey.size() != 32 || m_protectionEpoch.empty() || !m_issue || !m_publish)
    throw std::invalid_argument("authenticated grant client configuration is incomplete");
  detail::signNativeGrantBytes(*m_requesterKey, "requester-key-preflight");
}

NativeAuthenticatedGrantClient::NativeAuthenticatedGrantClient(
  std::string requester, std::shared_ptr<EVP_PKEY> requesterKey,
  std::string authority, std::string authorityPublicKeyRaw,
  std::string protectionEpoch, Issue issue, Publish publish, Clock clock)
  : m_requester(std::move(requester)), m_authority(std::move(authority)),
    m_authorityPublicKey(std::move(authorityPublicKeyRaw)),
    m_protectionEpoch(std::move(protectionEpoch)), m_requesterKey(std::move(requesterKey)),
    m_issue(std::move(issue)), m_publish(std::move(publish)),
    m_clock(clock ? std::move(clock) : Clock(nowMs))
{
  if (m_requester.empty() || m_authority.empty() || m_requester == m_authority ||
      !m_requesterKey || EVP_PKEY_id(m_requesterKey.get()) != EVP_PKEY_ED25519 ||
      m_authorityPublicKey.size() != 32 || m_protectionEpoch.empty() || !m_issue || !m_publish)
    throw std::invalid_argument("authenticated grant authority client configuration is incomplete");
  detail::signNativeGrantBytes(*m_requesterKey, "requester-key-preflight");
}

NativeAuthenticatedGrantClient::Issue
NativeAuthenticatedGrantClient::issueThroughCore(
  std::shared_ptr<ndn_service_framework::ServiceUser> user,
  std::string authorityIdentity,
  std::string authorityService)
{
  return coreIssue(std::move(user), std::move(authorityIdentity), std::move(authorityService));
}

NativeGrantBinding NativeAuthenticatedGrantClient::acquire(
  const NativePlacementPlanCore& core, const NativeAdmittedOfferV3& offer,
  const NativeSecurityPolicySnapshot& security, const NativeGrantControl& control,
  const std::string& role) const
{
  return acquireWithScope(core, offer, security, control, role, nullptr);
}

NativeGrantBinding NativeAuthenticatedGrantClient::acquire(
  const NativePlacementPlanCore& core, const NativeAdmittedOfferV3& offer,
  const NativeSecurityPolicySnapshot& security, const NativeGrantControl& control,
  const std::string& role, const NativeGrantLeaseScope& leaseScope) const
{
  return acquireWithScope(core, offer, security, control, role, &leaseScope);
}

NativeGrantBinding NativeAuthenticatedGrantClient::acquireWithScope(
  const NativePlacementPlanCore& core, const NativeAdmittedOfferV3& offer,
  const NativeSecurityPolicySnapshot& security, const NativeGrantControl& control,
  const std::string& role, const NativeGrantLeaseScope* leaseScope) const
{
  control.check();
  NativeWorkScope grantWork(control.workStatistics, "grant-acquire", NativeWorkKind::LOCAL);
  if (control.workStatistics) control.workStatistics->addCount("grant.acquireCalls", 1);
  const auto grantNow = [&] {
    NativeWorkScope clockWork(control.workStatistics, "grant-clock", NativeWorkKind::UNCLASSIFIED);
    return m_clock();
  };
  auto phaseStarted = detail::nativePhaseStarted();
  const auto view = NativePlanSealer::grantView(core, offer, security, role);
  detail::logNativeWorkPhase(core.requestId, "grant_view", phaseStarted, role, core.attempt);
  phaseStarted = detail::nativePhaseStarted();
  if (view.requesterIdentity != m_requester || view.protectionEpoch == "plaintext-v1" ||
      !security.requireProtectedArtifacts || view.modelManifestDigest.empty())
    throw std::invalid_argument("authenticated grant view does not match requester or protection policy");
  if (leaseScope) {
    const auto assignedProvider = leaseScope->providerByRole.find(view.role);
    if (leaseScope->requestId.empty() || leaseScope->attempt == 0 ||
        leaseScope->planCoreDigest.empty() || leaseScope->expiresAtMs == 0 ||
        leaseScope->expiresAtMs < view.expiresAtMs ||
        leaseScope->securityPolicySnapshotDigest != view.policyDigest ||
        leaseScope->protectionEpoch != view.protectionEpoch ||
        assignedProvider == leaseScope->providerByRole.end() ||
        assignedProvider->second != view.provider) {
      throw std::invalid_argument("authenticated grant lease scope is not bound to the selected role");
    }
  }
  const auto requestId = leaseScope ? leaseScope->requestId : view.requestId;
  const auto attempt = leaseScope ? leaseScope->attempt : view.attempt;
  const auto planCoreDigest = leaseScope ? leaseScope->planCoreDigest : view.planCoreDigest;
  const auto expiresAtMs = leaseScope ? leaseScope->expiresAtMs : view.expiresAtMs;
  NativeSignedGrantRequest request;
  request.requesterIdentity = m_requester; request.providerIdentity = view.provider;
  request.requestId = requestId; request.attempt = attempt;
  request.planCoreDigest = planCoreDigest; request.modelManifestDigest = view.modelManifestDigest;
  request.protectionEpoch = view.protectionEpoch; request.issuedAtMs = grantNow();
  const auto roleDigest = core.fixedCoreOwner ? core.fixedCoreOwner->roleDigest(view.role)
    : nativePlanningDigest(nativeCanonicalJson(nativeAssemblyJson(core.roleContracts().at(view.role))));
  request.grantViewDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"provider", view.provider}, {"request_id", requestId}, {"attempt", attempt},
    {"plan_core_digest", planCoreDigest}, {"offer_digest", core.offerDigestByProvider.at(view.provider)},
    {"role_digests", NativeJson::array({roleDigest})}, {"security_policy_snapshot_digest", view.policyDigest},
    {"model_manifest_digest", view.modelManifestDigest}, {"protection_epoch", view.protectionEpoch},
    {"lease_scope_digest", leaseScope ? leaseScope->scopeDigest : std::string{}}}));
  request = request.sign(*m_requesterKey);
  control.check();
  detail::logNativeWorkPhase(core.requestId, "grant_request_prepare", phaseStarted, role, core.attempt);
  phaseStarted = detail::nativePhaseStarted();
  if (phaseStarted.enabled) {
    try {
      // Conversation grants use a lease ID on the signed wire. Preserve its
      // exact association to this planner without changing that wire binding.
      logRuntimePhase("di-grant", "authorityPrepared", core.requestId,
        std::to_string(core.attempt), {{"signedGrantRequestId", request.requestId},
        {"signedGrantAttempt", std::to_string(request.attempt)},
        {"targetProvider", request.providerIdentity}, {"grantViewDigest", request.grantViewDigest}});
    }
    catch (...) {
    }
  }
  if (control.workStatistics) control.workStatistics->addCount("grant.issueAttemptCalls", 1);
  const auto grant = [&] {
    NativeWorkScope issueWork(control.workStatistics, "grant-issue", NativeWorkKind::UNCLASSIFIED);
    return m_issue(request, core.artifacts.canonicalManifestJson, expiresAtMs, control);
  }();
  control.check();
  detail::logNativeWorkPhase(core.requestId, "grant_authority_issue_wait", phaseStarted, role, core.attempt);
  phaseStarted = detail::nativePhaseStarted();
  detail::verifyNativeIssuedGrant(grant, request, m_authority, m_authorityPublicKey,
    grantNow(), expiresAtMs);
  control.check();
  detail::logNativeWorkPhase(core.requestId, "grant_verify", phaseStarted, role, core.attempt);
  phaseStarted = detail::nativePhaseStarted();
  if (control.workStatistics) {
    control.workStatistics->addCount("grant.publishAttemptBytes", grant.wireJson.size());
    control.workStatistics->addCount("grant.publishAttemptCalls", 1);
  }
  const auto name = [&] {
    NativeWorkScope publishWork(control.workStatistics, "grant-publish",
                                NativeWorkKind::UNCLASSIFIED);
    return m_publish(grant.grantName, grant.wireJson, control);
  }();
  control.check();
  detail::logNativeWorkPhase(core.requestId, "grant_publish_wait", phaseStarted, role, core.attempt);
  if (ndn::Name(name) != ndn::Name(grant.grantName))
    throw std::runtime_error("DI_PROTECTED_GRANT_REJECTED: publication name mismatch");
  return {view.provider, view.role, name, grant.grantDigest, grant.recipient, grant.wireJson, grant.expiresAtMs};
}
} // namespace ndnsf::di
