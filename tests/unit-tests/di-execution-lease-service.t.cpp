#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactPolicyAuthority.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeObservedOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderResourceProbe.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/conflict-permit-authority.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/conflict-permit.hpp"

#include <array>
#include <future>

namespace ndnsf::di::test {

BOOST_AUTO_TEST_SUITE(DiExecutionLeaseService)

BOOST_AUTO_TEST_CASE(OfferAccountsForSharedLeaseCommitmentsWithoutWrapping)
{
  ProviderResourceSnapshot measured;
  measured.hostAvailableMemoryBytes = 800;
  measured.stagingAvailableBytes = 300;
  measured.limits = {2000, 600, 400, 500, ProviderDiskMedia::Ssd};
  measured.networkInterface.emplace();
  measured.networkInterface->linkBytesPerSecond = 350;
  auto available = measured;
  const NativeLeaseResourceCharge first{400, 200, {{"cuda:0", 250}}, 1000, 300};
  NativeDeviceResourceObservationV3 device;
  device.device = "cuda:1";
  device.freeMemoryMb = 251;
  first.deductFrom(device);
  BOOST_CHECK_EQUAL(device.freeMemoryMb, 251);
  device.device = "cuda:0";
  first.deductFrom(device);
  BOOST_CHECK_EQUAL(device.freeMemoryMb, 1);
  first.deductFrom(device);
  BOOST_CHECK_EQUAL(device.freeMemoryMb, 0);
  first.deductFrom(available);
  BOOST_CHECK_EQUAL(available.hostAvailableMemoryBytes, 200);
  BOOST_CHECK_EQUAL(available.stagingAvailableBytes.value(), 100);
  BOOST_CHECK_EQUAL(available.limits.cpuMillicores, 1000);
  BOOST_CHECK_EQUAL(available.limits.nicBytesPerSecond, 50);
  first.deductFrom(available);
  BOOST_CHECK_EQUAL(available.hostAvailableMemoryBytes, 0);
  BOOST_CHECK_EQUAL(available.stagingAvailableBytes.value(), 0);
  BOOST_CHECK_EQUAL(available.limits.cpuMillicores, 0);
  BOOST_CHECK_EQUAL(available.limits.nicBytesPerSecond, 0);
  BOOST_CHECK(!available.networkInterface);
  BOOST_CHECK_EQUAL(measured.hostAvailableMemoryBytes, 800);
  BOOST_CHECK_EQUAL(measured.stagingAvailableBytes.value(), 300);
  BOOST_CHECK_EQUAL(measured.limits.cpuMillicores, 2000);
}

BOOST_AUTO_TEST_CASE(PythonFixtureRoundTripsByteForByte)
{
  const std::string pythonRequest =
    "{\"expiresAtMs\":5000,\"idempotencyKey\":\"prepare-1\",\"leaseId\":\"\","
    "\"operation\":\"PREPARE\",\"planDigest\":\"plan-1\",\"providerEpoch\":\"\","
    "\"requestId\":\"request-1\",\"resourceBindingProof\":\"AGJpbmRpbmf/\","
    "\"resourceBindingSchema\":\"ndnsf-di-binding-v1\",\"roles\":[\"/Backbone\"],"
    "\"schema\":\"ndnsf-di-execution-lease-operation-v1\","
    "\"targetServiceName\":\"/Inference/NativeTracer\"}";
  const auto decodedRequest = decodeLeaseOperationRequest(pythonRequest);
  const std::string compactPythonRequest =
    "{\"expiresAtMs\":5000,\"idempotencyKey\":\"prepare-1\","
    "\"operation\":\"PREPARE\",\"planDigest\":\"plan-1\","
    "\"requestId\":\"request-1\",\"resourceBindingProof\":\"AGJpbmRpbmf/\","
    "\"roles\":[\"/Backbone\"],"
    "\"schema\":\"ndnsf-di-execution-lease-operation-v1\","
    "\"targetServiceName\":\"/Inference/NativeTracer\"}";
  BOOST_CHECK_EQUAL(encodeLeaseOperationRequest(decodedRequest), compactPythonRequest);

  const std::string pythonResponse =
    "{\"conflictKeys\":[],\"executionDeadlineMs\":0,\"expiresAtMs\":0,"
    "\"leaseId\":\"lease-1\",\"operation\":\"COMMIT\",\"providerEpoch\":\"epoch-old\","
    "\"reasonCode\":\"LEASE_STALE_EPOCH\",\"retryAfterMs\":0,"
    "\"schema\":\"ndnsf-di-execution-lease-operation-v1\",\"state\":\"PREPARED\","
    "\"status\":false}";
  const auto decodedResponse = decodeLeaseOperationResponse(pythonResponse);
  BOOST_CHECK_EQUAL(encodeLeaseOperationResponse(decodedResponse), pythonResponse);
}

BOOST_AUTO_TEST_CASE(AuthenticatedContextAndTrustedConflictKeysDriveCoreTable)
{
  ExecutionLeaseService service(
    "/provider/A",
    "/Inference/NativeTracer",
    [] (const LeaseOperationRequest&, const ExecutionLeaseRequestContext&) {
      return std::vector<std::string>{"compute-slot:0"};
    },
    "epoch-A");
  ExecutionLeaseRequestContext context{
    "/user/A", "/provider/A", EXECUTION_LEASE_SERVICE_NAME, "request-1"};
  LeaseOperationRequest prepare;
  prepare.operation = LeaseOperation::Prepare;
  prepare.requestId = "request-1";
  prepare.planDigest = "plan-1";
  prepare.idempotencyKey = "prepare-1";
  prepare.targetServiceName = "/Inference/NativeTracer";
  prepare.resourceBindingProof = ndn::Buffer{1, 2, 3};
  prepare.roles = {"/Backbone"};
  prepare.expiresAtMs = 5000;

  const auto prepared = decodeLeaseOperationResponse(
    service.handle(context, encodeLeaseOperationRequest(prepare), 1000));
  BOOST_REQUIRE(prepared.status);
  BOOST_CHECK_EQUAL(prepared.providerEpoch, "epoch-A");
  BOOST_REQUIRE_EQUAL(prepared.conflictKeys.size(), 1);
  BOOST_CHECK_EQUAL(prepared.conflictKeys.front(), "compute-slot:0");

  auto forgedContext = context;
  forgedContext.requesterIdentity.clear();
  const auto forged = decodeLeaseOperationResponse(
    service.handle(forgedContext, encodeLeaseOperationRequest(prepare), 1100));
  BOOST_CHECK(!forged.status);
  BOOST_CHECK_EQUAL(forged.reasonCode, "LEASE_BINDING_MISMATCH");
}

BOOST_AUTO_TEST_CASE(SharedProviderSerializesCompetingServicesAndReclaimsExpiredCapacity)
{
  const auto shared = std::make_shared<SharedExecutionLeaseState>("epoch-A");
  const auto reserve = [&](unsigned index, std::uint64_t now, const std::string& attempt) {
    const auto name = "/model/" + std::to_string(index);
    ExecutionLeaseService service("/provider", name, [](const auto&, const auto&) {
      return std::vector<std::string>{"shared-host:0"};
    }, shared);
    LeaseOperationRequest prepare;
    prepare.requestId = "request-" + std::to_string(index);
    prepare.planDigest = "plan-" + std::to_string(index);
    prepare.idempotencyKey = attempt + std::to_string(index);
    prepare.targetServiceName = name;
    prepare.resourceBindingProof = ndn::Buffer{1, 2, 3};
    prepare.roles = {"/stage"};
    prepare.providerEpoch = "epoch-A";
    prepare.expiresAtMs = now + 500;
    const ExecutionLeaseRequestContext context{
      "/user", "/provider", EXECUTION_LEASE_SERVICE_NAME, prepare.requestId};
    return decodeLeaseOperationResponse(service.handle(context,
      encodeLeaseOperationRequest(prepare), now));
  };
  std::promise<void> release;
  const auto start = release.get_future().share();
  auto first = std::async(std::launch::async, [&] {
    start.wait();
    return reserve(0, 1000, "prepare");
  });
  release.set_value();
  const auto b = reserve(1, 1000, "prepare");
  const auto a = first.get();
  BOOST_REQUIRE_NE(a.status, b.status);
  BOOST_CHECK_EQUAL((a.status ? b : a).reasonCode, "LEASE_CAPACITY_REJECTED");
  const auto replay = reserve(a.status ? 0 : 1, 1000, "prepare");
  BOOST_REQUIRE(replay.status);
  BOOST_CHECK_EQUAL(replay.leaseId, (a.status ? a : b).leaseId);
  BOOST_CHECK_EQUAL(shared->table.counters(1000).activePrepared, 1U);
  BOOST_CHECK_EQUAL(shared->table.counters(1501).activePrepared, 0U);
  BOOST_REQUIRE(reserve(a.status ? 1 : 0, 1501, "retry").status);
  BOOST_CHECK_EQUAL(shared->table.counters(2002).activePrepared, 0U);
}

BOOST_AUTO_TEST_CASE(MalformedAndUnknownVersionFailClosed)
{
  BOOST_CHECK_THROW(decodeLeaseOperationRequest("not-json"), std::invalid_argument);
  BOOST_CHECK_THROW(
    decodeLeaseOperationRequest("{\"schema\":\"future-v2\"}"),
    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(CenterPermitBindsPrepareToOneAuthorizedLease)
{
  const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> keys(
    EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr), EVP_PKEY_CTX_free);
  BOOST_REQUIRE(keys);
  BOOST_REQUIRE_EQUAL(EVP_PKEY_keygen_init(keys.get()), 1);
  EVP_PKEY* rawPrivate = nullptr;
  BOOST_REQUIRE_EQUAL(EVP_PKEY_keygen(keys.get(), &rawPrivate), 1);
  const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> privateKey(rawPrivate, EVP_PKEY_free);
  std::array<unsigned char, 32> publicBytes{};
  std::size_t publicSize = publicBytes.size();
  BOOST_REQUIRE_EQUAL(EVP_PKEY_get_raw_public_key(privateKey.get(), publicBytes.data(),
                                                &publicSize), 1);
  const std::shared_ptr<EVP_PKEY> publicKey(EVP_PKEY_new_raw_public_key(
    EVP_PKEY_ED25519, nullptr, publicBytes.data(), publicSize), EVP_PKEY_free);
  BOOST_REQUIRE(publicKey);
  const NativeJson authority{{"scope", "/conflicts"}, {"authority_identity", "/authority"},
                             {"epoch", 2}, {"boot_epoch", "authority-boot"}};
  const auto policy = std::make_shared<const detail::ConflictLeasePolicy>(
    detail::ConflictLeasePolicy{authority, publicKey, "slot/A", 1});
  const auto state = std::make_shared<SharedExecutionLeaseState>("epoch-A");
  auto resolverCalls = 0;
  ExecutionLeaseService service("/provider/A", "/inference",
    [&] (const auto&, const auto&) {
      ++resolverCalls;
      return std::vector<std::string>{"compute-slot:0"};
    }, state, policy);
  const ExecutionLeaseRequestContext context{
    "/user/A", "/provider/A", EXECUTION_LEASE_SERVICE_NAME, "/control/prepare"};
  LeaseOperationRequest prepare;
  prepare.requestId = "request-1";
  prepare.planDigest = "sha256:" + std::string(64, 'a');
  prepare.idempotencyKey = "client-prepare";
  prepare.targetServiceName = "/inference";
  prepare.providerEpoch = "epoch-A";
  prepare.resourceBindingProof = ndn::Buffer{1, 2, 3};
  prepare.roles = {"/role"};
  prepare.expiresAtMs = 5000;
  prepare.attempt = 1;

  const NativeJson body{{"schema", detail::NATIVE_CONFLICT_PERMIT_SCHEMA}, {"authority", authority},
                        {"permitId", "permit-1"}, {"requesterIdentity", context.requesterIdentity},
                        {"requestId", prepare.requestId}, {"attempt", prepare.attempt},
                        {"planDigest", prepare.planDigest}, {"issuedAt", 900}, {"expiresAt", 1800},
                        {"claims", NativeJson::array({{{"resource", "slot/A"}, {"quantity", 1},
                          {"providerIdentity", "/provider/A"}, {"providerBootEpoch", "epoch-A"}}})}};
  auto sign = [&] (NativeJson value) {
    value["signature"] = detail::signNativeConflictPermit(value, *privateKey);
    return nativeCanonicalJson(value);
  };
  const auto send = [&] (const LeaseOperationRequest& request, const auto& actor, uint64_t now) {
    return decodeLeaseOperationResponse(service.handle(actor, encodeLeaseOperationRequest(request),
                                                        now));
  };
  const auto reject = [&] (const auto& value, const auto& actor, uint64_t now) {
    const auto response = send(value, actor, now);
    BOOST_CHECK(!response.status);
    BOOST_CHECK_EQUAL(response.reasonCode, "DI_CONFLICT_PERMIT_REJECTED");
  };
  reject(prepare, context, 1000);
  for (const auto* field : {"providerBootEpoch", "resource", "quantity"}) {
    auto wrong = body;
    wrong["claims"][0][field] = std::string_view(field) == "quantity" ?
      NativeJson(2) : NativeJson("wrong");
    prepare.conflictPermit = sign(std::move(wrong));
    reject(prepare, context, 1000);
  }
  auto oldAuthority = body;
  oldAuthority["authority"]["epoch"] = 1;
  prepare.conflictPermit = sign(std::move(oldAuthority));
  reject(prepare, context, 1000);
  prepare.conflictPermit = sign(body);
  auto other = context;
  other.requesterIdentity = "/user/B";
  reject(prepare, other, 1000);
  auto different = prepare;
  different.planDigest.back() = 'b';
  reject(different, context, 1000);
  different = prepare;
  different.attempt = 2;
  reject(different, context, 1000);
  reject(prepare, context, 1800);
  BOOST_CHECK_EQUAL(resolverCalls, 0);
  BOOST_CHECK_EQUAL(state->table.counters(1000).prepared, 0);

  const auto admitted = send(prepare, context, 1000);
  BOOST_REQUIRE(admitted.status);
  BOOST_CHECK_EQUAL(admitted.expiresAtMs, 1800);
  prepare.idempotencyKey = "client-retry";
  const auto retry = send(prepare, context, 1001);
  BOOST_REQUIRE(retry.status);
  BOOST_CHECK_EQUAL(retry.leaseId, admitted.leaseId);
  BOOST_CHECK_EQUAL(resolverCalls, 1);

  prepare.conflictPermit.clear();
  prepare.leaseId = admitted.leaseId;
  prepare.operation = LeaseOperation::Inspect;
  BOOST_CHECK_EQUAL(send(prepare, other, 1050).reasonCode, "LEASE_BINDING_MISMATCH");
  const auto inspected = send(prepare, context, 1050);
  BOOST_REQUIRE(inspected.status);
  BOOST_CHECK_EQUAL(inspected.state, "PREPARED");
  auto wrongPlan = prepare;
  wrongPlan.planDigest.back() = 'b';
  BOOST_CHECK_EQUAL(send(wrongPlan, context, 1050).reasonCode, "LEASE_BINDING_MISMATCH");
  prepare.operation = LeaseOperation::Commit;
  BOOST_REQUIRE(send(prepare, context, 1100).status);
  prepare.operation = LeaseOperation::Renew;
  BOOST_CHECK_EQUAL(send(prepare, context, 1200).reasonCode, "LEASE_EXPIRED");
  const ndn_service_framework::ExecutionLeaseBinding binding{
    context.requesterIdentity, prepare.requestId, prepare.targetServiceName, prepare.planDigest,
    prepare.resourceBindingSchema, prepare.resourceBindingProof};
  const auto executing = state->table.validateAndActivate(admitted.leaseId, "epoch-A", binding,
                                                          "activate", 1300, 4000);
  BOOST_REQUIRE(executing.status);
  BOOST_CHECK_EQUAL(executing.lease.executionDeadlineMs, 1800);
  BOOST_CHECK_EQUAL(state->table.cleanupExpired(1800), 1);
}

BOOST_AUTO_TEST_CASE(SignedResourceProofFencesPreviousProviderBoot)
{
  const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> keys(
    EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr), EVP_PKEY_CTX_free);
  BOOST_REQUIRE(keys);
  BOOST_REQUIRE_EQUAL(EVP_PKEY_keygen_init(keys.get()), 1);
  EVP_PKEY* rawKey = nullptr;
  BOOST_REQUIRE_EQUAL(EVP_PKEY_keygen(keys.get(), &rawKey), 1);
  const std::shared_ptr<EVP_PKEY> privateKey(rawKey, EVP_PKEY_free);
  std::array<unsigned char, 32> bytes{};
  auto size = bytes.size();
  BOOST_REQUIRE_EQUAL(EVP_PKEY_get_raw_public_key(privateKey.get(), bytes.data(), &size), 1);
  const std::shared_ptr<EVP_PKEY> publicKey(
    EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, bytes.data(), size), EVP_PKEY_free);
  BOOST_REQUIRE(publicKey);

  const NativeJson identity{{"scope", "/toy"}, {"authority_identity", "/authority"},
                            {"epoch", 1}, {"boot_epoch", "authority-boot"}};
  const NativeJson config{{"scope", "/toy"}, {"epoch", 1U}, {"boot_epoch", "authority-boot"},
    {"max_permit_ms", 600U}, {"resources", {{"A", {
      {"provider", "/provider"}, {"service", "/model"}, {"capacity", 1U},
      {"exclusive", true}}}}}};
  detail::ConflictPermitAuthority authority(config, "/authority", privateKey, {{"A", publicKey}});
  const auto request = [&] (const std::string& id, const std::string& boot) {
    NativeJson proof{{"schema", detail::CONFLICT_RESOURCE_PROOF}, {"authority", identity},
      {"provider", "/provider"}, {"service", "/model"}, {"provider_boot", boot},
      {"requester", "/user"}, {"request_id", id}, {"attempt", 1U},
      {"resource", "A"}, {"quantity", 1U}, {"issued_at_ms", 900U}, {"expires_at_ms", 2500U}};
    proof["signature"] = detail::signNativeGrantBytes(*privateKey, nativeCanonicalJson(proof));
    return NativeJson{{"operation", "ACQUIRE"}, {"requesterIdentity", "/user"}, {"requestId", id},
      {"attempt", 1U}, {"planDigest", "sha256:" + std::string(64, 'a')},
      {"absoluteDeadline", 2300U}, {"permitMs", 600U},
      {"claims", NativeJson::array({{{"resource", "A"}, {"quantity", 1U}, {"exclusive", true}}})},
      {"resourceProofs", {{"A", proof}}}};
  };
  const auto first = request("/first", "700000");
  auto missing = first;
  missing.erase("resourceProofs");
  BOOST_CHECK_THROW(authority.process("/user", missing, 1000), std::invalid_argument);
  auto tampered = first;
  tampered["resourceProofs"]["A"]["provider_boot"] = "850000";
  BOOST_CHECK_THROW(authority.process("/user", tampered, 1000), std::invalid_argument);
  auto other = first;
  other["requesterIdentity"] = "/other";
  BOOST_CHECK_THROW(authority.process("/other", other, 1000), std::invalid_argument);

  auto full = first;
  full["requireFullDeadline"] = true;
  full["permitMs"] = 1300U;
  BOOST_CHECK_EQUAL(authority.process("/user", full, 1000).at("state"), "PERMIT_TOO_SHORT");
  // Refusal must leave both the immutable attempt ID and its capacity available.
  const auto held = authority.process("/user", first, 1000);
  BOOST_REQUIRE(held.at("admitted").get<bool>());
  const auto oldQueue = request("/old-queue", "700000");
  BOOST_CHECK_EQUAL(authority.process("/user", oldQueue, 1010).at("state"), "QUEUED");
  const auto newQueue = request("/new-queue", "800000");
  BOOST_CHECK_EQUAL(authority.process("/user", newQueue, 1020).at("state"), "QUEUED");
  BOOST_CHECK_EQUAL(authority.process("/user", oldQueue, 1030).at("state"), "STALE_PROVIDER_BOOT");
  BOOST_CHECK_EQUAL(authority.process("/user", first, 1040).at("state"), "STALE_PROVIDER_BOOT");
  BOOST_CHECK_EQUAL(authority.process("/user", newQueue, 1100).at("state"), "QUEUED");
  const auto next = authority.process("/user", newQueue, 1600);
  BOOST_REQUIRE(next.at("admitted").get<bool>());
  BOOST_CHECK_EQUAL(next.at("permit").at("claims").at(0).at("providerBootEpoch"), "800000");
  BOOST_CHECK_EQUAL(authority.process("/user", oldQueue, 1601).at("state"), "STALE_PROVIDER_BOOT");
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
