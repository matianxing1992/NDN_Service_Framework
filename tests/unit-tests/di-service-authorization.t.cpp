// Spec 259 T001, service permission versus DI assignment.
//
// The defect this covers: DI encoded its layout into Controller policy by
// registering every collaboration role under a synthetic `service/ROLE/<role>`
// grant. A deployment that changed which stage or rank a Provider executes
// therefore had to re-issue policy, and a provider holding only the TP role was
// refused `/Stage/All` even though it was authorized for the service.
//
// The fix adds an explicit registration-time mode. `ControllerRole` keeps the
// historical behaviour; `BaseService` authorizes on the plain service grant so
// the signed assignment decides the layout. Both modes appear here, because a
// probe that only exercised the new one could not show that the old contract
// still holds for non-DI collaborations.

#include "tests/unit-tests/generic-dynamic-api-fixture.hpp"

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <chrono>
#include <string>
#include <vector>

namespace ndn_service_framework::test {

BOOST_AUTO_TEST_SUITE(Spec259Authorization)

namespace {

// The fixture header does not provide an accepting ACK strategy; the DI host
// fixture defines one privately, so this probe carries its own.
ServiceProvider::AckStrategyHandler
makeAcceptingAckStrategy()
{
  return ServiceProvider::AckStrategyHandler(
    [] (const RequestMessage&) {
      ServiceProvider::AckDecision decision;
      decision.status = true;
      decision.message = "accept";
      return decision;
    });
}

// Collaboration dispatch is protected; a subclass exposes one controlled entry
// so the probe drives the real dispatch path rather than a reimplementation.
class AuthorizationProbeProvider : public LocalServiceProvider
{
public:
  using LocalServiceProvider::LocalServiceProvider;

  void dispatchForTest(const ndn::Name& requesterName,
                       const ndn::Name& requestId,
                       const ndn::Name& serviceName,
                       const std::string& role,
                       const std::string& selectionDigest)
  {
    auto request = makeRequestMessageWithUserToken(
      ndn::Name("/payload/" + role).toUri());
    ServiceProvider::CollaborationAssignment assignment;
    assignment.role = role;
    assignment.service = serviceName;
    dispatchCollaborationExecutionAsync(
      requesterName, identity, serviceName, requestId, request,
      std::move(assignment), selectionDigest);
  }

  /** Queue a sentinel on the handler worker; completing it proves earlier work is done. */
  bool postHandlerForTest(std::function<void()> task)
  {
    return m_handlerPool.post(std::move(task));
  }

  std::string statusOf(const std::string& selectionDigest)
  {
    const auto status = getSelectionExecutionStatus(selectionDigest);
    return status ? std::string("present") : std::string("absent");
  }
};

struct Probe
{
  ndn::security::KeyChain keyChain;
  ndn::DummyClientFace face;
  ndn::Name requesterName{"/spec259/user/requester"};
  ndn::Name providerName{"/spec259/provider/host"};
  ndn::Name serviceName{"/Spec259/Inference"};
  ndn::security::Certificate providerCert;
  ndn::security::Certificate aaCert;
  std::unique_ptr<AuthorizationProbeProvider> provider;

  explicit Probe(const std::string& tag)
    : keyChain("pib-memory:spec259-" + tag, "tpm-memory:spec259-" + tag)
    , face(keyChain)
  {
    providerCert = makeRsaIdentity(keyChain, providerName);
    aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec259/aa"));
    provider = std::make_unique<AuthorizationProbeProvider>(
      face, ndn::Name("/spec259/group"), providerCert, aaCert);
    provider->setHandlerThreads(1);
  }

  /** Grant the plain service permission only; no `service/ROLE/...` entry. */
  void grantServicePermission()
  {
    provider->applyPermissionResponse(
      makePermissionResponse(providerName, tlv::ProviderPermission,
                             providerName, serviceName));
  }
};

bool
waitForCount(std::atomic<int>& counter, int expected)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    if (counter.load() >= expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return counter.load() >= expected;
}

/**
 * Assert the handler never ran, without guessing how long "never" is.
 *
 * A rejection happens before the handler is queued, so a fixed sleep cannot tell
 * "refused" apart from "not scheduled yet". Posting a sentinel to the same
 * handler worker and waiting for it proves every earlier task has finished, so
 * the counter read afterwards is final.
 */
void
expectNoHandlerRun(Probe& probe, std::atomic<int>& calls)
{
  auto drained = std::make_shared<std::promise<void>>();
  const auto ready = drained->get_future();
  BOOST_REQUIRE(probe.provider->postHandlerForTest(
    [drained] { drained->set_value(); }));
  BOOST_REQUIRE(ready.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  BOOST_CHECK_EQUAL(calls.load(), 0);
}

/** Register the same handler under one authorization mode and role set. */
ServiceProvider::ServiceRegistration
registerWith(AuthorizationProbeProvider& provider, const ndn::Name& service,
             AuthorizationProbeProvider::CollaborationAuthorization authorization,
             std::atomic<int>& calls,
             std::vector<CollaborationRole> roles = {"All"})
{
  return provider.addScopedCollaborationHandler(
    service, std::move(roles),
    makeAcceptingAckStrategy(),
    ServiceProvider::AsyncAckStrategyHandler{},
    ServiceProvider::CollaborationHandler(
      [&calls](ServiceProvider::CollaborationContext&, const RequestMessage&) {
        ++calls;
      }),
    ServiceProvider::AsyncTargetedRequestHandler{},
    authorization);
}

} // namespace

// The regression this Spec exists to remove: with the plain service grant and no
// synthetic role permission, `ControllerRole` still refuses the assignment.
BOOST_AUTO_TEST_CASE(Spec259ControllerRoleStillRequiresTheSyntheticRoleGrant)
{
  Probe probe("controller-role");
  probe.grantServicePermission();
  std::atomic<int> calls{0};
  auto registration = registerWith(
    *probe.provider, probe.serviceName,
    ServiceProvider::CollaborationAuthorization::ControllerRole, calls);

  probe.provider->dispatchForTest(probe.requesterName, ndn::Name("/request/c1"),
                                  probe.serviceName, "All", "sel-c1");
  // The rejection happens before the handler is queued, so a sentinel posted to
  // the same worker and awaited proves nothing later can still run it; a bare
  // sleep could not distinguish "rejected" from "not yet scheduled".
  expectNoHandlerRun(probe, calls);
  BOOST_CHECK_EQUAL(probe.provider->statusOf("sel-c1"), "present");
}

// Same service grant, same role, no synthetic role permission: `BaseService`
// admits it, so a layout change no longer needs a new Controller policy.
BOOST_AUTO_TEST_CASE(Spec259BaseServiceAdmitsOnTheServiceGrantAlone)
{
  Probe probe("base-service");
  probe.grantServicePermission();
  std::atomic<int> calls{0};
  auto registration = registerWith(
    *probe.provider, probe.serviceName,
    ServiceProvider::CollaborationAuthorization::BaseService, calls);

  probe.provider->dispatchForTest(probe.requesterName, ndn::Name("/request/b1"),
                                  probe.serviceName, "All", "sel-b1");
  BOOST_CHECK(waitForCount(calls, 1));
}

// The mode must not become a bypass: without the service permission the
// assignment is still refused, and the handler never runs.
BOOST_AUTO_TEST_CASE(Spec259BaseServiceStillRequiresTheServicePermission)
{
  Probe probe("base-service-denied");
  // Deliberately no grantServicePermission().
  std::atomic<int> calls{0};
  auto registration = registerWith(
    *probe.provider, probe.serviceName,
    ServiceProvider::CollaborationAuthorization::BaseService, calls);

  probe.provider->dispatchForTest(probe.requesterName, ndn::Name("/request/d1"),
                                  probe.serviceName, "All", "sel-d1");
  expectNoHandlerRun(probe, calls);
}

// A role outside the local registration list is refused in both modes: the mode
// changes which Controller permission is consulted, not whether the registration
// binds its own role set.
BOOST_AUTO_TEST_CASE(Spec259LayoutSwitchKeepsTheServiceGrantAndReplacesRoles)
{
  Probe probe("layout-switch");
  probe.grantServicePermission();

  using Authorization = ServiceProvider::CollaborationAuthorization;
  std::atomic<int> originalCalls{0};
  auto original = registerWith(*probe.provider, probe.serviceName,
                               Authorization::BaseService, originalCalls, {"Old"});
  probe.provider->dispatchForTest(probe.requesterName, ndn::Name("/request/old"),
                                  probe.serviceName, "Old", "sel-old");
  BOOST_REQUIRE(waitForCount(originalCalls, 1));
  original.close();

  std::atomic<int> replacementCalls{0};
  auto replacement = registerWith(*probe.provider, probe.serviceName,
                                  Authorization::BaseService, replacementCalls, {"New"});
  probe.provider->dispatchForTest(probe.requesterName, ndn::Name("/request/stale"),
                                  probe.serviceName, "Old", "sel-stale");
  expectNoHandlerRun(probe, replacementCalls);
  probe.provider->dispatchForTest(probe.requesterName, ndn::Name("/request/new"),
                                  probe.serviceName, "New", "sel-new");
  BOOST_REQUIRE(waitForCount(replacementCalls, 1));
  BOOST_CHECK_EQUAL(originalCalls.load(), 1);
}

BOOST_AUTO_TEST_CASE(Spec259UnregisteredRoleIsRefusedInBothModes)
{
  for (const auto mode : {ServiceProvider::CollaborationAuthorization::ControllerRole,
                          ServiceProvider::CollaborationAuthorization::BaseService}) {
    Probe probe(mode == ServiceProvider::CollaborationAuthorization::ControllerRole
                  ? "unregistered-controller" : "unregistered-base");
    probe.grantServicePermission();
    std::atomic<int> calls{0};
    auto registration = registerWith(*probe.provider, probe.serviceName, mode, calls);

    probe.provider->dispatchForTest(probe.requesterName, ndn::Name("/request/u1"),
                                    probe.serviceName, "NotRegistered", "sel-u1");
    expectNoHandlerRun(probe, calls);
  }
}

// An empty local role list must not become a way past the service grant. The
// dispatch branch keys on the authorization mode alone; keying it on the role
// list instead let an empty list skip both checks.
BOOST_AUTO_TEST_CASE(Spec259BaseServiceWithEmptyRolesStillRequiresTheServiceGrant)
{
  Probe denied("base-service-empty-denied");
  // Deliberately no grantServicePermission().
  std::atomic<int> deniedCalls{0};
  auto deniedRegistration = registerWith(
    *denied.provider, denied.serviceName,
    ServiceProvider::CollaborationAuthorization::BaseService, deniedCalls, {});
  denied.provider->dispatchForTest(denied.requesterName, ndn::Name("/request/e1"),
                                   denied.serviceName, "All", "sel-e1");
  expectNoHandlerRun(denied, deniedCalls);

  Probe allowed("base-service-empty-allowed");
  allowed.grantServicePermission();
  std::atomic<int> allowedCalls{0};
  auto allowedRegistration = registerWith(
    *allowed.provider, allowed.serviceName,
    ServiceProvider::CollaborationAuthorization::BaseService, allowedCalls, {});
  allowed.provider->dispatchForTest(allowed.requesterName, ndn::Name("/request/e2"),
                                    allowed.serviceName, "All", "sel-e2");
  BOOST_CHECK(waitForCount(allowedCalls, 1));
}

// ControllerRole with an empty role list keeps its pre-existing behaviour, which
// is *not* "the service grant decides": the historical branch only ever consulted
// the synthetic role permission and skips it when the list is empty, so neither
// check runs. Both directions are asserted so the asymmetry with BaseService is
// pinned rather than left to be rediscovered.
BOOST_AUTO_TEST_CASE(Spec259ControllerRoleWithEmptyRolesSkipsBothChecks)
{
  Probe granted("controller-role-empty-granted");
  granted.grantServicePermission();
  std::atomic<int> grantedCalls{0};
  auto grantedRegistration = registerWith(
    *granted.provider, granted.serviceName,
    ServiceProvider::CollaborationAuthorization::ControllerRole, grantedCalls, {});
  granted.provider->dispatchForTest(granted.requesterName, ndn::Name("/request/h1"),
                                    granted.serviceName, "All", "sel-h1");
  BOOST_CHECK(waitForCount(grantedCalls, 1));

  // The limitation: without the service grant this combination is still admitted.
  // Asserting it keeps the recorded behaviour honest; BaseService is the mode a
  // deployment that wants the service check should register with.
  Probe denied("controller-role-empty-denied");
  std::atomic<int> deniedCalls{0};
  auto deniedRegistration = registerWith(
    *denied.provider, denied.serviceName,
    ServiceProvider::CollaborationAuthorization::ControllerRole, deniedCalls, {});
  denied.provider->dispatchForTest(denied.requesterName, ndn::Name("/request/h2"),
                                   denied.serviceName, "All", "sel-h2");
  BOOST_CHECK(waitForCount(deniedCalls, 1));
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::test
