#include "tests/fixtures/test-resource-paths.hpp"
#include "tests/boost-test.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProtectedRuntime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedArtifactStore.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderRuntime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderRunnerReuseCache.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactPolicyAuthority.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanProjectionBuilder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include <ndn-cxx/name.hpp>

#include <boost/property_tree/json_parser.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <thread>
#include <chrono>
#include <openssl/evp.h>

namespace ndnsf::di::test {
namespace {
std::string unhex(const std::string& text)
{
  std::string result;
  for (std::size_t i = 0; i < text.size(); i += 2) {
    result.push_back(static_cast<char>(std::stoul(text.substr(i, 2), nullptr, 16)));
  }
  return result;
}

std::shared_ptr<EVP_PKEY> edKey(char seed)
{
  const std::string bytes(32, seed);
  return {EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
    reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()), EVP_PKEY_free};
}

std::string publicBytes(const std::shared_ptr<EVP_PKEY>& key)
{
  std::string bytes(32, '\0');
  std::size_t size = bytes.size();
  if (!key || EVP_PKEY_get_raw_public_key(key.get(),
        reinterpret_cast<unsigned char*>(bytes.data()), &size) != 1 || size != bytes.size())
    throw std::runtime_error("protected runtime test key extraction failed");
  return bytes;
}

std::shared_ptr<EVP_PKEY> publicKey(const std::shared_ptr<EVP_PKEY>& key)
{
  const auto bytes = publicBytes(key);
  return {EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr,
    reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()), EVP_PKEY_free};
}

struct BoundGrantFixture
{
  ProtectedRuntimeBindingV1 binding;
  NativeProtectedGrantConfig config;
  std::string wire;
  std::string expectedKey;
  std::string expectedKeyId;
  std::uint64_t now = 0;
  int fetchCount = 0;

  BoundGrantFixture()
  {
    boost::property_tree::ptree vectors;
    boost::property_tree::read_json(ndnsf::test::testFixturePath("spec181/grant-vectors-v1.json").string(), vectors);
    const auto& positive = vectors.get_child("cases").front().second;
    wire = positive.get<std::string>("wire");
    boost::property_tree::ptree grant;
    std::istringstream input(wire);
    boost::property_tree::read_json(input, grant);
    expectedKey = unhex(positive.get<std::string>("expected.contentKey"));
    expectedKeyId = grant.get<std::string>("keyId");
    now = vectors.get<std::uint64_t>("nowMs");
    binding.provider = vectors.get<std::string>("providerIdentity");
    binding.role = "stage0";
    binding.requestId = vectors.get<std::string>("requestId");
    binding.attempt = vectors.get<std::uint64_t>("attempt");
    binding.planCoreDigest = vectors.get<std::string>("planCoreDigest");
    binding.planDigest = "sha256:" + std::string(64, 'a');
    binding.securityPolicySnapshotDigest = "sha256:" + std::string(64, 'b');
    binding.protectionEpoch = vectors.get<std::string>("protectionEpoch");
    binding.grantDigest = grant.get<std::string>("grantDigest");
    binding.providerBootId = "boot-1";
    binding.fencingToken = "fence-1";
    binding.expiresAtMs = grant.get<std::uint64_t>("expiresAtMs") + 1000;
    config.publicationIdentity = "/requester";
    config.authorityIdentity = grant.get<std::string>("policyAuthority");
    config.modelManifestDigest = vectors.get<std::string>("modelManifestDigest");
    config.authorityPublicKeyRaw = unhex(vectors.get<std::string>("authorityPublicKeyRaw"));
    config.recipientKey.material = unhex(vectors.get<std::string>("recipientSeed"));
    binding.grantName = canonicalNativeGrantName(
      "/requester", binding.provider, binding.requestId, binding.attempt,
      binding.planCoreDigest, config.modelManifestDigest,
      binding.protectionEpoch, binding.grantDigest);
    config.fetchGrant = [this] (const std::string& name) {
      BOOST_CHECK_EQUAL(name, binding.grantName);
      ++fetchCount;
      return wire;
    };
  }
};

ProtectedResidentIdentityV1
residentIdentity(const ProtectedRuntimeBindingV1& binding,
                 const std::string& modelManifestDigest)
{
  ProtectedResidentIdentityV1 identity;
  identity.provider = binding.provider;
  identity.providerBootId = binding.providerBootId;
  identity.role = binding.role;
  identity.modelManifestDigest = modelManifestDigest;
  identity.graphDigest = "sha256:" + std::string(64, '1');
  identity.initializerDigest = "sha256:" + std::string(64, '2');
  identity.artifactDigest = "sha256:" + std::string(64, '3');
  identity.recipeDigest = "sha256:" + std::string(64, '4');
  identity.backend = "onnxruntime";
  identity.backendAbi = "sha256:" + std::string(64, '5');
  identity.protectionEpoch = binding.protectionEpoch;
  identity.planCoreDigest = binding.planCoreDigest;
  identity.planDigest = binding.planDigest;
  identity.securityPolicySnapshotDigest =
    binding.securityPolicySnapshotDigest;
  identity.grantDigest = binding.grantDigest;
  identity.fencingToken = binding.fencingToken;
  identity.revocationSequence = binding.revocationSequence;
  return identity;
}

NativeSelectionProjectionV3
reuseProjection(const ProtectedRuntimeBindingV1& binding,
                const ProtectedResidentIdentityV1& identity)
{
  NativeSelectionProjectionV3 projection;
  projection.provider = binding.provider;
  projection.requestId = binding.requestId;
  projection.attempt = binding.attempt;
  projection.planCoreDigest = binding.planCoreDigest;
  projection.planDigest = binding.planDigest;
  projection.securityPolicySnapshotDigest = binding.securityPolicySnapshotDigest;
  projection.grantDigest = binding.grantDigest;
  projection.canonicalArtifactName = "/model/resident-cache-test";
  projection.executionRole.roleId = binding.role;
  auto& role = projection.assembly;
  role.role = role.selectedRole = binding.role;
  role.modelManifestDigest = identity.modelManifestDigest;
  role.graphDigest = identity.graphDigest;
  role.canonicalInitializerDigest = identity.initializerDigest;
  role.artifactDigest = identity.artifactDigest;
  role.recipeDigest = identity.recipeDigest;
  role.backend = identity.backend;
  role.backendAbi = identity.backendAbi;
  role.protectionEpoch = binding.protectionEpoch;
  projection.selectedRole = role;
  projection.dataflow.role = binding.role;
  projection.dataflow.requestId = binding.requestId;
  projection.dataflow.attempt = binding.attempt;
  projection.dataflow.planDigest = binding.planDigest;
  return projection;
}

class NoDependencyIo final : public DependencyIo
{
public:
  std::future<TensorBundle> prefetchInput(const std::string&, const DependencyEdge&) override
  { throw std::logic_error("unexpected dependency fetch"); }
  void publishOutput(const std::string&, const DependencyEdge&, const TensorBundle&) override
  { throw std::logic_error("unexpected dependency publication"); }
};

void checkWorkerFence(BoundGrantFixture& fixture, bool duringRun, bool cancelRequest)
{
  bool cancelled = false;
  bool cleared = false;
  fixture.config.shouldCancel = [&] { return cancelled; };
  ProtectedRuntime runtime(fixture.binding, fixture.config);
  runtime.verifyGrant(fixture.binding, fixture.now);
  runtime.registerHostPlaintextLease("model", [&] { cleared = true; });
  int preparations = 0;
  int executions = 0;
  const auto invalidate = [&] {
    if (cancelRequest) cancelled = true;
    else fixture.now = fixture.binding.expiresAtMs;
  };
  ProviderRoleWorker worker(1);
  RoleSpec role{"stage0", {}, {}};
  auto future = worker.executePreparedAsync("protected-worker", role,
    std::make_shared<NoDependencyIo>(), [&] {
      runtime.withContentKey(fixture.now, [] (const auto&) {});
      ++preparations;
      auto runner = makeNativeModelRunner([&] (const RoleExecutionContext&) {
        ++executions;
        if (duringRun) invalidate();
        return std::map<std::string, TensorBundle>{};
      });
      if (!duringRun) invalidate();
      return runner;
    }, {}, {}, [&] { runtime.withContentKey(fixture.now, [] (const auto&) {}); });
  BOOST_REQUIRE(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  BOOST_CHECK_EXCEPTION(future.get(), std::runtime_error, [&] (const std::runtime_error& error) {
    const auto expected = cancelRequest ? "reason=REQUEST_CANCELLED" : "reason=GRANT_EXPIRED";
    return std::string(error.what()).find("DI_PROTECTED_GRANT_REJECTED") != std::string::npos &&
           std::string(error.what()).find(expected) != std::string::npos;
  });
  BOOST_CHECK_EQUAL(preparations, 1);
  BOOST_CHECK_EQUAL(executions, duringRun ? 1 : 0);
  BOOST_CHECK(cleared);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::Zeroized);
}

std::vector<std::uint8_t> readBinaryFile(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(input), {});
}

}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeWorkObserversPreserveGrantAndWaitBoundaries, BoundGrantFixture)
{
  const auto endpointDigest = "sha256:" + std::string(64, 'e');
  binding.mayPublishEndpointDigests = {endpointDigest};
  binding.mayPublishConsumerByEndpoint = {{endpointDigest, "stage1"}};
  for (const bool observed : {false, true}) {
    NativeWorkClock clock{0, 0};
    auto statistics = observed ? std::make_shared<NativeWorkStatistics>([&] { return clock; })
                               : std::shared_ptr<NativeWorkStatistics>{};
    const std::weak_ptr<NativeWorkStatistics> weak = statistics;
    int fetched = 0, cancellationChecks = 0;
    bool cancelled = false, cleaned = false;
    auto observedConfig = config;
    observedConfig.fetchGrant = [&] (const std::string& name) {
      BOOST_CHECK_EQUAL(name, binding.grantName);
      ++fetched;
      clock.wallNs += 5000;
      clock.threadCpuNs += 100;
      return wire;
    };
    observedConfig.shouldCancel = [&] {
      ++cancellationChecks;
      clock.wallNs += 700;
      clock.threadCpuNs += 70;
      return cancelled;
    };
    ProtectedRuntime runtime(binding, std::move(observedConfig));
    runtime.verifyGrant(binding, now, statistics);
    runtime.authorizeDataflow(ProtectedDataflowDirection::Publish, endpointDigest,
      binding.role, "stage1", now, std::nullopt, statistics);
    runtime.registerHostPlaintextLease("observed-buffer", [&] {
      cleaned = true;
      clock.wallNs += 2500;
      clock.threadCpuNs += 500;
    });
    cancelled = true;
    BOOST_CHECK_EXCEPTION(runtime.authorizeDataflow(ProtectedDataflowDirection::Publish,
      endpointDigest, binding.role, "stage1", now, std::nullopt, statistics),
      std::runtime_error, [](const std::runtime_error& error) {
        return std::string(error.what()) ==
          "protected dataflow is not authorized for this role/endpoint";
      });
    BOOST_CHECK_EQUAL(fetched, 1);
    BOOST_CHECK_EQUAL(cancellationChecks, 4);
    BOOST_CHECK(cleaned);
    BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
    if (statistics) {
      const auto work = statistics->snapshot();
      BOOST_REQUIRE(work.complete);
      BOOST_CHECK_EQUAL(work.activeSpans, 0U);
      const auto& fetch = work.phases.at("protected-grant-fetch");
      BOOST_CHECK(fetch.kind == NativeWorkKind::WAIT);
      BOOST_CHECK_EQUAL(fetch.exclusiveWallNs, 5000U);
      BOOST_REQUIRE(fetch.exclusiveThreadCpuNs);
      BOOST_CHECK_EQUAL(*fetch.exclusiveThreadCpuNs, 100U);
      BOOST_CHECK_EQUAL(work.counts.at("grant.successfulFetchReturns"), 1U);
      BOOST_CHECK_EQUAL(work.counts.at("grant.returnedRepresentationBytes"), wire.size());
      BOOST_CHECK_EQUAL(work.phases.at("protected-cancel-check").exclusiveWallNs, 2800U);
      BOOST_CHECK_EQUAL(work.phases.at("protected-dataflow-failure").exclusiveWallNs, 2500U);
      BOOST_CHECK_EQUAL(work.phases.at("protected-grant-admission").exclusiveWallNs, 0U);
      BOOST_CHECK_EQUAL(work.phases.at("protected-dataflow-admission").exclusiveWallNs, 0U);
    }
    statistics.reset();
    BOOST_CHECK(weak.expired());
  }
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeWorkObserversCloseOnGrantFailures, BoundGrantFixture)
{
  for (int scenario = 0; scenario < 5; ++scenario) {
    std::string originalReason;
    for (const bool observed : {false, true}) {
      auto statistics = observed ? makeNativeWorkStatistics() : nullptr;
      BOOST_REQUIRE(!observed || statistics);
      const std::weak_ptr<NativeWorkStatistics> weak = statistics;
      int fetched = 0;
      auto failingConfig = config;
      failingConfig.shouldCancel = [scenario] { return scenario == 2; };
      failingConfig.fetchGrant = [&] (const std::string&) {
        ++fetched;
        if (scenario == 3) throw std::runtime_error("fixture grant transport failed");
        return scenario == 4 ? wire + "invalid suffix" : wire;
      };
      ProtectedRuntime runtime(binding, std::move(failingConfig));
      auto observedBinding = binding;
      if (scenario == 0) observedBinding.requestId += "/foreign";
      std::string reason;
      try {
        runtime.verifyGrant(observedBinding, scenario == 1 ? binding.expiresAtMs : now,
                            statistics);
      }
      catch (const std::exception& error) {
        reason = error.what();
      }
      BOOST_REQUIRE(!reason.empty());
      if (observed) BOOST_CHECK_EQUAL(reason, originalReason);
      else originalReason = reason;
      BOOST_CHECK_EQUAL(runtime.terminalReason(), reason);
      BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
      BOOST_CHECK_EQUAL(fetched, scenario >= 3 ? 1 : 0);
      if (statistics) {
        const auto work = statistics->snapshot();
        BOOST_CHECK(work.complete);
        BOOST_CHECK_EQUAL(work.activeSpans, 0U);
        BOOST_CHECK_EQUAL(work.phases.at("protected-grant-failure").calls, 1U);
        BOOST_CHECK(work.phases.at("protected-grant-failure").kind ==
                    NativeWorkKind::UNCLASSIFIED);
        if (scenario == 4) {
          BOOST_CHECK_EQUAL(work.counts.at("grant.successfulFetchReturns"), 1U);
          BOOST_CHECK_EQUAL(work.counts.at("grant.returnedRepresentationBytes"),
                            wire.size() + std::string("invalid suffix").size());
        }
        else {
          BOOST_CHECK(work.counts.empty());
        }
      }
      statistics.reset();
      BOOST_CHECK(weak.expired());
    }
  }
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeWorkerRejectsExpiryAfterPreparation, BoundGrantFixture)
{ checkWorkerFence(*this, false, false); }

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeAcceptsConversationGrantLease, BoundGrantFixture)
{
  const auto authorityKey = edKey('a');
  const auto requesterKey = edKey('b');
  const auto providerKey = edKey('c');
  const auto manifest = config.modelManifestDigest;
  NativeGrantIssuerConfig policy;
  policy.authorityIdentity = "/authority";
  policy.requesterIdentity = "/requester";
  policy.protectionEpoch = binding.protectionEpoch;
  policy.keyId = "lease-key";
  policy.authorityPrivateKey = authorityKey;
  policy.requesterPublicKey = publicKey(requesterKey);
  policy.allowedModelManifests = {manifest};
  policy.recipientPublicKeys = {{binding.provider, publicKey(providerKey)}};
  policy.contentKey = [] (const auto&, const auto&) {
    return std::vector<std::uint8_t>(32, 7);
  };
  NativeArtifactGrantIssuer issuer(policy);

  NativeSignedGrantRequest request;
  request.providerIdentity = binding.provider;
  request.requesterIdentity = policy.requesterIdentity;
  request.requestId = "/NDNSF-DI/CONVERSATION/lease-test/GRANT-LEASE";
  request.attempt = 1;
  request.planCoreDigest = "sha256:" + std::string(64, 'c');
  request.grantViewDigest = "sha256:" + std::string(64, 'd');
  request.modelManifestDigest = manifest;
  request.protectionEpoch = binding.protectionEpoch;
  request.issuedAtMs = 1000;
  const auto signedRequest = request.sign(*requesterKey);
  const auto grant = issuer.issue(signedRequest, 1000, 5000);

  binding.requestId = "/NDNSF-DI/REQUEST/turn-1";
  binding.attempt = 1;
  binding.planCoreDigest = "sha256:" + std::string(64, 'e');
  binding.planDigest = "sha256:" + std::string(64, 'f');
  binding.securityPolicySnapshotDigest = "sha256:" + std::string(64, '1');
  binding.grantRequestId = request.requestId;
  binding.grantAttempt = request.attempt;
  binding.grantPlanCoreDigest = request.planCoreDigest;
  binding.grantExpiresAtMs = 5000;
  binding.grantName = grant.grantName;
  binding.grantDigest = grant.grantDigest;
  binding.expiresAtMs = 4000;
  config.authorityIdentity = policy.authorityIdentity;
  config.authorityPublicKeyRaw = publicBytes(authorityKey);
  config.recipientKey.material = std::string(32, 'c');
  wire = grant.wireJson;
  now = 1001;

  ProtectedRuntime runtime(binding, config);
  BOOST_CHECK_NO_THROW(runtime.verifyGrant(binding, now));
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::GrantVerified);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeWorkerRejectsCancellationAfterPreparation, BoundGrantFixture)
{ checkWorkerFence(*this, false, true); }

BOOST_FIXTURE_TEST_CASE(IndependentAuthorityAdmitsRegisteredRequesters, BoundGrantFixture)
{
  const auto authorityKey = edKey('a');
  const auto userB = edKey('b');
  const auto userC = edKey('c');
  const auto providerKey = edKey('d');
  NativeGrantIssuerConfig policy;
  policy.authorityIdentity = "/authority";
  policy.protectionEpoch = binding.protectionEpoch;
  policy.keyId = "registry-model-key";
  policy.authorityPrivateKey = authorityKey;
  policy.requesterPublicKeys = {{"/user/b", publicKey(userB)}, {"/user/c", publicKey(userC)}};
  policy.allowedModelManifests = {config.modelManifestDigest};
  policy.recipientPublicKeys = {{binding.provider, publicKey(providerKey)}};
  std::size_t keyReads = 0;
  policy.contentKey = [&](const auto&, const auto&) {
    ++keyReads;
    return std::vector<std::uint8_t>(32, 7);
  };
  NativeSignedGrantRequest request;
  request.providerIdentity = binding.provider;
  request.requestId = "/NDNSF-DI/REQUEST/registry-test";
  request.attempt = 1;
  request.planCoreDigest = "sha256:" + std::string(64, 'c');
  request.grantViewDigest = "sha256:" + std::string(64, 'd');
  request.modelManifestDigest = config.modelManifestDigest;
  request.protectionEpoch = binding.protectionEpoch;
  request.issuedAtMs = 1000;
  NativeArtifactGrantIssuer issuer(policy);
  for (const auto& [name, key] : policy.requesterPublicKeys) {
    BOOST_CHECK(issuer.isRequesterAuthorized(name));
    request.requesterIdentity = name;
    const auto privateKey = name == "/user/b" ? userB : userC;
    const auto signedRequest = request.sign(*privateKey);
    const auto grant = issuer.issue(signedRequest, 1000, 5000);
    BOOST_CHECK_NO_THROW(detail::verifyNativeIssuedGrant(grant, signedRequest,
      policy.authorityIdentity, publicBytes(authorityKey), 1000, 5000));
  }
  BOOST_CHECK_EQUAL(keyReads, 2U);
  request.requesterIdentity = "/8=user/8=c";
  BOOST_CHECK(issuer.isRequesterAuthorized(request.requesterIdentity));
  BOOST_CHECK_NO_THROW(issuer.issue(request.sign(*userC), 1000, 5000));
  request.requesterIdentity = "/user/c";
  BOOST_CHECK_THROW(issuer.issue(request.sign(*userB), 1000, 5000), std::runtime_error);
  request.requesterIdentity = "/unregistered";
  BOOST_CHECK(!issuer.isRequesterAuthorized(request.requesterIdentity));
  BOOST_CHECK_THROW(issuer.issue(request.sign(*userB), 1000, 5000), std::runtime_error);
  BOOST_CHECK(!issuer.isRequesterAuthorized("/"));
  BOOST_CHECK_EQUAL(keyReads, 3U);

  // Current operator policy can remove B without changing the model or its key.
  policy.requesterPublicKeys.erase("/user/b");
  NativeArtifactGrantIssuer afterRevocation(policy);
  request.requesterIdentity = "/user/b";
  BOOST_CHECK_THROW(afterRevocation.issue(request.sign(*userB), 1000, 5000), std::runtime_error);
  request.requesterIdentity = "/user/c";
  BOOST_CHECK_NO_THROW(afterRevocation.issue(request.sign(*userC), 1000, 5000));
  BOOST_CHECK_EQUAL(keyReads, 4U);

  auto invalid = policy;
  invalid.requesterPublicKeys.emplace("/8=user/8=c", publicKey(userC));
  BOOST_CHECK_THROW(NativeArtifactGrantIssuer{invalid}, std::runtime_error);
  invalid = policy;
  invalid.requesterIdentity = "/legacy";
  invalid.requesterPublicKey = publicKey(userB);
  BOOST_CHECK_THROW(NativeArtifactGrantIssuer{invalid}, std::runtime_error);
  invalid = policy;
  invalid.requesterPublicKeys = {{"/user/c", publicKey(authorityKey)}};
  BOOST_CHECK_THROW(NativeArtifactGrantIssuer{invalid}, std::runtime_error);
  invalid.requesterPublicKeys.clear();
  BOOST_CHECK_THROW(NativeArtifactGrantIssuer{invalid}, std::runtime_error);
  invalid.requesterPublicKeys = {{"relative-user", publicKey(userB)}};
  BOOST_CHECK_THROW(NativeArtifactGrantIssuer{invalid}, std::runtime_error);
  invalid.requesterPublicKeys = {{"/", publicKey(userB)}};
  BOOST_CHECK_THROW(NativeArtifactGrantIssuer{invalid}, std::runtime_error);
  invalid.requesterPublicKeys.clear();
  for (std::size_t i = 0; i < 4097; ++i)
    invalid.requesterPublicKeys.emplace("/user/" + std::to_string(i), publicKey(userB));
  BOOST_CHECK_THROW(NativeArtifactGrantIssuer{invalid}, std::runtime_error);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeWorkerRejectsExpiryDuringCompute, BoundGrantFixture)
{ checkWorkerFence(*this, true, false); }

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeWorkerRejectsCancellationDuringCompute, BoundGrantFixture)
{ checkWorkerFence(*this, true, true); }

static void
checkRegisteredRunnerFence(BoundGrantFixture& fixture, bool cancelRequest, bool cached)
{
  bool cancelled = false;
  bool cleared = false;
  fixture.config.shouldCancel = [&] { return cancelled; };
  ProtectedRuntime authority(fixture.binding, fixture.config);
  authority.verifyGrant(fixture.binding, fixture.now);
  authority.registerHostPlaintextLease("model", [&] { cleared = true; });
  const auto invalidate = [&] {
    if (cancelRequest) cancelled = true;
    else fixture.now = fixture.binding.expiresAtMs;
  };
  int executions = 0;
  NativeProviderRuntime runtime(1);
  runtime.registerRunner("stage0", [&] (const RoleExecutionContext&) {
    ++executions;
    if (!cached) invalidate();
    TensorBundle output;
    output.payload = {1, 2, 3};
    return std::map<std::string, TensorBundle>{{"result", output}};
  });
  const auto execute = [&] {
    return runtime.executeRoleAsync("registered-worker", RoleSpec{"stage0", {}, {}},
      std::make_shared<NoDependencyIo>(), {}, {},
      [&] { authority.withContentKey(fixture.now, [] (const auto&) {}); });
  };
  if (cached) {
    for (int attempt = 0; attempt < 2; ++attempt) {
      const auto result = execute().get();
      BOOST_CHECK_EQUAL(result.exactForwardCacheHit, attempt == 1);
      BOOST_CHECK(!cleared);
    }
    invalidate();
  }
  BOOST_CHECK_EXCEPTION(execute().get(), std::runtime_error, [] (const auto& error) {
    return std::string(error.what()).find("DI_PROTECTED_GRANT_REJECTED") != std::string::npos;
  });
  BOOST_CHECK_EQUAL(executions, 1);
  BOOST_CHECK(cleared);
  BOOST_CHECK(authority.state() == ProtectedRuntimeState::Zeroized);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeRegisteredRunnerRejectsExpiryDuringCompute, BoundGrantFixture)
{ checkRegisteredRunnerFence(*this, false, false); }

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeRegisteredRunnerRejectsCancellationDuringCompute, BoundGrantFixture)
{ checkRegisteredRunnerFence(*this, true, false); }

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeRegisteredRunnerRejectsExpiredCachedResult, BoundGrantFixture)
{ checkRegisteredRunnerFence(*this, false, true); }

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeRegisteredRunnerRejectsCancelledCachedResult, BoundGrantFixture)
{ checkRegisteredRunnerFence(*this, true, true); }

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeWorkerAcceptsValidRequestAndCachedResult, BoundGrantFixture)
{
  bool cleared = false;
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  runtime.registerHostPlaintextLease("model", [&] { cleared = true; });
  int executions = 0;
  TensorBundle output;
  output.payload = {1, 2, 3};
  auto runner = makeNativeModelRunner([&] (const RoleExecutionContext&) {
    ++executions;
    return std::map<std::string, TensorBundle>{{"result", output}};
  });
  ProviderRoleWorker worker(1);
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto future = worker.executePreparedAsync("protected-worker", RoleSpec{"stage0", {}, {}},
      std::make_shared<NoDependencyIo>(), [&] { return runner; }, {}, {},
      [&] { runtime.withContentKey(now, [] (const auto&) {}); });
    BOOST_REQUIRE(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    const auto result = future.get();
    BOOST_CHECK(result.outputsByScope.at("result").payload == output.payload);
    BOOST_CHECK_EQUAL(result.exactForwardCacheHit, attempt == 1);
    BOOST_CHECK(!cleared);
  }
  BOOST_CHECK_EQUAL(executions, 1);
  runtime.complete();
  BOOST_CHECK(cleared);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::Zeroized);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeWorkerRejectsStreamEventAfterCancellation, BoundGrantFixture)
{
  bool cancelled = false;
  bool cleared = false;
  config.shouldCancel = [&] { return cancelled; };
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  runtime.registerHostPlaintextLease("model", [&] { cleared = true; });
  int events = 0;
  ProviderRoleWorker worker(1);
  auto future = worker.executePreparedAsync("protected-stream", RoleSpec{"stage0", {}, {}},
    std::make_shared<NoDependencyIo>(), [&] {
      return makeNativeModelRunner([&] (const RoleExecutionContext& context) {
        cancelled = true;
        context.streamEventSink({1});
        return std::map<std::string, TensorBundle>{};
      });
    }, {}, [&] (const auto&) { ++events; return true; },
    [&] { runtime.withContentKey(now, [] (const auto&) {}); });
  BOOST_REQUIRE(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  BOOST_CHECK_EXCEPTION(future.get(), std::runtime_error, [] (const std::runtime_error& error) {
    return std::string(error.what()).find("DI_PROTECTED_GRANT_REJECTED") != std::string::npos;
  });
  BOOST_CHECK_EQUAL(events, 0);
  BOOST_CHECK(cleared);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::Zeroized);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeAcceptsExistingGroupWireDigests, BoundGrantFixture)
{
  // ProviderGroupCoordinator hashes both fields as raw lowercase SHA-256 hex.
  binding.groupId = "group-1";
  binding.groupEpoch = 1;
  binding.capabilityDigest = std::string(64, 'e');
  binding.epochKeyId = std::string(64, 'f');
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::GrantVerified);
  auto substituted = binding;
  substituted.epochKeyId[0] = 'a';
  BOOST_CHECK_THROW(runtime.verifyGrant(substituted, now), std::runtime_error);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeRejectsMalformedGroupWireDigests, BoundGrantFixture)
{
  binding.groupId = "group-1";
  binding.groupEpoch = 1;
  binding.capabilityDigest = std::string(64, 'e');
  binding.epochKeyId = std::string(64, 'f');
  for (const auto& invalid : {std::string(), std::string(63, 'a'),
                             std::string(65, 'a'), std::string(64, 'A'),
                             std::string(64, 'g'), "sha256:" + std::string(64, 'a')}) {
    auto candidate = binding;
    candidate.capabilityDigest = invalid;
    BOOST_CHECK_THROW(candidate.validate(), std::invalid_argument);
    candidate = binding;
    candidate.epochKeyId = invalid;
    BOOST_CHECK_THROW(candidate.validate(), std::invalid_argument);
  }
  auto candidate = binding;
  candidate.planCoreDigest = std::string(64, 'a');
  BOOST_CHECK_THROW(candidate.validate(), std::invalid_argument);
  candidate = binding;
  candidate.groupEpoch = 0;
  BOOST_CHECK_THROW(candidate.validate(), std::invalid_argument);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeRealGrantBoundsDataflowAndDrains, BoundGrantFixture)
{
  const auto publishEndpoint = "sha256:" + std::string(64, '1');
  const auto fetchEndpoint = "sha256:" + std::string(64, '2');
  binding.mayPublishEndpointDigests = {publishEndpoint};
  binding.mustFetchEndpointDigests = {fetchEndpoint};
  binding.mayPublishConsumerByEndpoint = {{publishEndpoint, "stage1"}};
  binding.mustFetchProducerByEndpoint = {{fetchEndpoint, "stage-prev"}};
  for (const auto direction : {ProtectedDataflowDirection::Publish,
                               ProtectedDataflowDirection::Fetch}) {
    for (int mutation = 0; mutation < 4; ++mutation) {
      // Leased buffers must outlive runtime cleanup even on test failure.
      std::string host = "host plaintext";
      std::string device = "device plaintext";
      ProtectedRuntime runtime(binding, config);
      runtime.verifyGrant(binding, now);
      BOOST_REQUIRE(runtime.state() == ProtectedRuntimeState::GrantVerified);
      runtime.registerHostPlaintextLease("host", [&] {
        std::fill(host.begin(), host.end(), 0);
      });
      runtime.registerDevicePlaintextLease("device", [&] {
        std::fill(device.begin(), device.end(), 0);
      });
      auto endpoint = direction == ProtectedDataflowDirection::Publish
        ? publishEndpoint : fetchEndpoint;
      auto producer = direction == ProtectedDataflowDirection::Publish
        ? binding.role : std::string("stage-prev");
      auto consumer = direction == ProtectedDataflowDirection::Publish
        ? std::string("stage1") : binding.role;
      BOOST_CHECK_NO_THROW(runtime.authorizeDataflow(
        direction, endpoint, producer, consumer, now));
      if (mutation == 0) {
        runtime.cancel("request cancelled");
        BOOST_CHECK(runtime.state() == ProtectedRuntimeState::Zeroized);
      }
      else {
        if (mutation == 1) endpoint = "sha256:" + std::string(64, '9');
        if (mutation == 2) producer = "wrong-producer";
        if (mutation == 3) consumer = "wrong-consumer";
        BOOST_CHECK_EXCEPTION(runtime.authorizeDataflow(
          direction, endpoint, producer, consumer, now), std::runtime_error,
          [] (const std::runtime_error& error) {
            return std::string(error.what()).find("protected dataflow is not authorized")
              != std::string::npos;
          });
        BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
      }
      BOOST_CHECK(std::all_of(host.begin(), host.end(), [] (char c) { return c == 0; }));
      BOOST_CHECK(std::all_of(device.begin(), device.end(), [] (char c) { return c == 0; }));
      BOOST_CHECK_THROW(runtime.withContentKey(now, [] (const auto&) {}), std::runtime_error);
    }
  }
  BOOST_CHECK_EQUAL(fetchCount, 8);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeCompactGenerationAuthorizesOnlySealedCurrentEndpoints,
                        BoundGrantFixture)
{
  const auto endpoint = [&](bool publish) {
    NativeTensorEndpointV3 value;
    value.producerNamespace = publish ? binding.provider : "/provider/previous";
    value.requester = "/requester";
    value.requestId = binding.requestId;
    value.attempt = binding.attempt;
    value.planDigest = binding.planDigest;
    value.groupId = "generation-group";
    value.groupEpoch = "1";
    value.operation = publish ? "PIPELINE" : "TOKEN_FEEDBACK";
    value.round = publish ? 0 : 1;
    value.sourceKind = "ROLE";
    value.producerRole = publish ? binding.role : "stage-prev";
    value.consumerRole = publish ? "stage1" : binding.role;
    value.consumerRoles = {value.consumerRole};
    value.tensorId = publish ? "activation" : "feedback";
    value.tensorDigest = nativePlanningDigest(value.tensorId);
    value.layoutDigest = value.targetLayoutDigest = nativePlanningDigest("layout");
    value.segmentCount = 64;
    value.securityProfile = "protected-native-v1";
    value.noProgressDeadlineMs = 1000;
    value.hardDeadlineMs = binding.expiresAtMs;
    value.namingOperationStride = 4;
    NativePlanProjectionBuilder::certifyEndpoint(value);
    return value;
  };
  NativeRoleDataflowContractV3 flow;
  flow.requestId = binding.requestId;
  flow.attempt = binding.attempt;
  flow.planDigest = binding.planDigest;
  flow.role = binding.role;
  flow.endpointRange = NativeGenerationEndpointRangeV1{3, 4};
  flow.mayPublish = {endpoint(true)};
  flow.mustFetch = {endpoint(false)};
  const auto certifyFlow = [](NativeRoleDataflowContractV3& value) {
    for (auto* endpoints : {&value.mayPublish, &value.mustFetch})
      for (auto& item : *endpoints) NativePlanProjectionBuilder::certifyEndpoint(item);
    auto json = nativeDataflowJson(value);
    json.erase("dataflow_digest");
    value.dataflowDigest = nativePlanningDigest(nativeCanonicalJson(json));
  };
  certifyFlow(flow);
  binding.mayPublishEndpointDigests = {flow.mayPublish.front().endpointDigest};
  binding.mustFetchEndpointDigests = {flow.mustFetch.front().endpointDigest};
  binding.mayPublishConsumerByEndpoint = {{flow.mayPublish.front().endpointDigest, "stage1"}};
  binding.mustFetchProducerByEndpoint = {{flow.mustFetch.front().endpointDigest, "stage-prev"}};
  binding.compactDataflow = flow;
  binding.validate();
  // Independent expected endpoints: adjust the round explicitly and certify,
  // rather than using the derivation function exercised by authorization.
  const auto at = [](NativeTensorEndpointV3 value, std::uint64_t sequence) {
    value.round += sequence * 4;
    NativePlanProjectionBuilder::certifyEndpoint(value);
    return value;
  };
  const auto cacheInput = [&] (const NativeTensorEndpointV3& current,
                               ProtectedDataflowDirection direction) {
    RoleSpec role;
    role.role = binding.role;
    auto& edge = (direction == ProtectedDataflowDirection::Publish
      ? role.outputs : role.inputs).emplace_back();
    edge.useNdnsfDataV1 = true;
    edge.declaredByV3 = true;
    edge.endpointDigest = current.endpointDigest;
    edge.producerRole = current.producerRole;
    edge.consumerRole = current.consumerRole;
    edge.round = current.round;
    return role;
  };
  {
    const auto statistics = makeNativeWorkStatistics();
    BOOST_REQUIRE(statistics);
    ProtectedRuntime runtime(binding, config);
    runtime.verifyGrant(binding, now, statistics);
    for (const auto& base : {flow.mayPublish.front(), flow.mustFetch.front()}) {
      const auto direction = base.producerRole == binding.role
        ? ProtectedDataflowDirection::Publish : ProtectedDataflowDirection::Fetch;
      for (std::uint64_t sequence = 0; sequence < 3; ++sequence) {
        const auto current = at(base, sequence);
        runtime.prepareCompactDataflow(cacheInput(current, direction));
        BOOST_CHECK_NO_THROW(runtime.authorizeDataflow(direction, current.endpointDigest,
          current.producerRole, current.consumerRole, now, current.round, statistics));
      }
    }
    auto publish = at(flow.mayPublish.front(), 1);
    auto fetch = at(flow.mustFetch.front(), 2);
    auto first = std::async(std::launch::async, [&] {
      runtime.authorizeDataflow(ProtectedDataflowDirection::Publish, publish.endpointDigest,
        publish.producerRole, publish.consumerRole, now, publish.round, statistics);
    });
    auto second = std::async(std::launch::async, [&] {
      runtime.authorizeDataflow(ProtectedDataflowDirection::Fetch, fetch.endpointDigest,
        fetch.producerRole, fetch.consumerRole, now, fetch.round, statistics);
    });
    BOOST_CHECK_NO_THROW(first.get());
    BOOST_CHECK_NO_THROW(second.get());
    BOOST_CHECK_EQUAL(runtime.binding().mayPublishEndpointDigests.size(), 1U);
    BOOST_CHECK_EQUAL(runtime.binding().mustFetchEndpointDigests.size(), 1U);
    BOOST_CHECK_EQUAL(runtime.binding().compactDataflow->dataflowDigest, flow.dataflowDigest);
    const auto work = statistics->snapshot();
    BOOST_CHECK(work.complete);
    BOOST_CHECK_EQUAL(work.activeSpans, 0U);
    BOOST_CHECK_EQUAL(work.phases.at("protected-dataflow-admission").calls, 8U);
  }
  for (const auto direction : {ProtectedDataflowDirection::Publish, ProtectedDataflowDirection::Fetch}) {
    for (int mutation = 0; mutation < 9; ++mutation) {
      bool cleaned = false;
      const auto statistics = makeNativeWorkStatistics();
      BOOST_REQUIRE(statistics);
      ProtectedRuntime runtime(binding, config);
      runtime.verifyGrant(binding, now, statistics);
      runtime.registerHostPlaintextLease("buffer", [&] { cleaned = true; });
      auto current = at(direction == ProtectedDataflowDirection::Publish
        ? flow.mayPublish.front() : flow.mustFetch.front(), 1);
      runtime.prepareCompactDataflow(cacheInput(current, direction));
      std::optional<std::uint64_t> round = current.round;
      if (mutation == 0) round.reset();
      if (mutation == 1) ++*round;
      if (mutation == 2) *round += 8;
      if (mutation == 3) current.endpointDigest = nativePlanningDigest("foreign");
      if (mutation == 4) current.producerRole = "foreign";
      if (mutation == 5) current.consumerRole = "foreign";
      if (mutation == 7) runtime.cancel("request cancelled");
      if (mutation == 8) round = std::numeric_limits<std::uint64_t>::max();
      const auto checkedAt = mutation == 6 ? binding.expiresAtMs : now;
      BOOST_CHECK_THROW(runtime.authorizeDataflow(direction, current.endpointDigest,
        current.producerRole, current.consumerRole, checkedAt, round, statistics), std::runtime_error);
      BOOST_CHECK(statistics->snapshot().complete);
      BOOST_CHECK_EQUAL(statistics->snapshot().activeSpans, 0U);
      BOOST_CHECK(cleaned);
      BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
      BOOST_CHECK_EXCEPTION(runtime.withContentKey(now, [](const auto&) {}), std::runtime_error,
        [](const std::runtime_error& error) {
          return std::string(error.what()) == "protected dataflow is not authorized for this role/endpoint";
        });
    }
  }
  for (int mutation = 0; mutation < 6; ++mutation) {
    auto changed = binding;
    auto& value = *changed.compactDataflow;
    if (mutation == 0) value.endpointRange->epochCount = 0;
    if (mutation == 1) value.endpointRange->operationStride = 0;
    if (mutation == 2) {
      value.requestId += "/foreign";
      for (auto* endpoints : {&value.mayPublish, &value.mustFetch})
        for (auto& item : *endpoints) item.requestId = value.requestId;
    }
    if (mutation == 3) ++value.attempt;
    if (mutation == 4) value.role = "foreign";
    if (mutation == 5) changed.mayPublishConsumerByEndpoint.clear();
    certifyFlow(value);
    BOOST_CHECK_THROW(changed.validate(), std::invalid_argument);
  }

  auto slicedBinding = binding;
  auto& slicedFlow = *slicedBinding.compactDataflow;
  auto& base = slicedFlow.mayPublish.front();
  base.prefillTokenCount = 2 * NATIVE_PREFILL_CHUNK_TOKENS_V1 + 64;
  base.segmentManifest = TensorSegmentManifestGeometry{16, 4096};
  base.prefillTailSegmentManifest = TensorSegmentManifestGeometry{3, 4096};
  certifyFlow(slicedFlow);
  slicedBinding.mayPublishEndpointDigests = {base.endpointDigest};
  slicedBinding.mayPublishConsumerByEndpoint = {{base.endpointDigest, base.consumerRole}};
  slicedBinding.validate();

  // Build the expected last slice directly from the signed coordinates.
  auto tail = base;
  tail.microbatch = 2;
  tail.segmentManifest = base.prefillTailSegmentManifest;
  NativePlanProjectionBuilder::certifyEndpoint(tail);
  BOOST_CHECK_EQUAL(NativePlanProjectionBuilder::derivePrefillChunkEndpoint(base, 2)
                      .endpointDigest, tail.endpointDigest);
  BOOST_CHECK_NE(makeTensorObjectName(base), makeTensorObjectName(tail));
  BOOST_CHECK_THROW(NativePlanProjectionBuilder::derivePrefillChunkEndpoint(base, 3),
                    std::invalid_argument);
  auto shiftedBase = base;
  shiftedBase.microbatch = 1;
  BOOST_CHECK_THROW(NativePlanProjectionBuilder::derivePrefillChunkEndpoint(shiftedBase, 0),
                    std::invalid_argument);
  auto forgedBinding = slicedBinding;
  auto& forgedBase = forgedBinding.compactDataflow->mayPublish.front();
  forgedBase.endpointDigest = nativePlanningDigest("foreign prefill base");
  const auto recertified = NativePlanProjectionBuilder::deriveGenerationEndpoint(
    forgedBase, *forgedBinding.compactDataflow->endpointRange, 0);
  BOOST_CHECK_EQUAL(recertified.endpointDigest, base.endpointDigest);
  auto forgedFlowJson = nativeDataflowJson(*forgedBinding.compactDataflow);
  forgedFlowJson.erase("dataflow_digest");
  forgedBinding.compactDataflow->dataflowDigest =
    nativePlanningDigest(nativeCanonicalJson(forgedFlowJson));
  forgedBinding.mayPublishEndpointDigests = {forgedBase.endpointDigest};
  forgedBinding.mayPublishConsumerByEndpoint = {{forgedBase.endpointDigest, forgedBase.consumerRole}};
  BOOST_CHECK_THROW(forgedBinding.validate(), std::invalid_argument);
  const auto publish = ProtectedDataflowDirection::Publish;
  ProtectedRuntime sliced(slicedBinding, config);
  sliced.verifyGrant(slicedBinding, now);
  auto role = cacheInput(tail, publish);
  role.prefillOutputs.push_back(std::move(role.outputs.front()));
  role.outputs.clear();
  sliced.prepareCompactDataflow(role);
  BOOST_CHECK_NO_THROW(sliced.authorizeDataflow(publish, tail.endpointDigest,
    tail.producerRole, tail.consumerRole, now, tail.round));

  ProtectedRuntime wrongRound(slicedBinding, config);
  wrongRound.verifyGrant(slicedBinding, now);
  wrongRound.prepareCompactDataflow(role);
  BOOST_CHECK_THROW(wrongRound.authorizeDataflow(publish, tail.endpointDigest,
    tail.producerRole, tail.consumerRole, now, tail.round + 4), std::runtime_error);
  BOOST_CHECK(wrongRound.state() == ProtectedRuntimeState::FailedClosed);

  auto outside = tail;
  outside.microbatch = 3;
  NativePlanProjectionBuilder::certifyEndpoint(outside);
  BOOST_CHECK_THROW(makeTensorObjectName(outside), std::invalid_argument);
  BOOST_CHECK_THROW(sliced.authorizeDataflow(publish, outside.endpointDigest,
    outside.producerRole, outside.consumerRole, now, outside.round), std::runtime_error);
  BOOST_CHECK(sliced.state() == ProtectedRuntimeState::FailedClosed);
}

BOOST_FIXTURE_TEST_CASE(SignedOpaqueRequestGrantDecryptsWithProducerUriAlias, BoundGrantFixture)
{
  const auto alias = ndn::Name(binding.provider).toUri(ndn::name::UriFormat::CANONICAL);
  const auto verify = [&] (const std::string& provider, const std::string& request) {
    return verifyAndUnwrapNativeGrant(wire, config.authorityPublicKeyRaw, config.recipientKey,
      provider, request, binding.attempt, binding.planCoreDigest, config.modelManifestDigest,
      binding.protectionEpoch, now, config.authorityIdentity, binding.grantDigest);
  };
  BOOST_REQUIRE(!binding.requestId.empty() && binding.requestId.front() != '/');
  const auto accepted = verify(alias, binding.requestId);
  BOOST_REQUIRE_MESSAGE(accepted.verified, accepted.reason);
  BOOST_CHECK_EQUAL(std::string(accepted.contentKey.begin(), accepted.contentKey.end()), expectedKey);
  for (const auto& wrong : {binding.requestId + "-changed", "/" + binding.requestId}) {
    const auto rejected = verify(alias, wrong);
    BOOST_CHECK(!rejected.verified);
    BOOST_CHECK(rejected.contentKey.empty());
    BOOST_CHECK(rejected.reason.find("DI_PROTECTED_RUNTIME_BINDING_MISMATCH") != std::string::npos);
  }
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeRealGrantOwnsKeyAndDrains, BoundGrantFixture)
{
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  BOOST_CHECK_EQUAL(fetchCount, 1);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::GrantVerified);
  runtime.withContentKey(now, [&] (const auto& key) {
    BOOST_CHECK_EQUAL(std::string(key.begin(), key.end()), expectedKey);
  });
  std::string plaintext = "host plaintext";
  runtime.registerHostPlaintextLease("model", [&] {
    std::fill(plaintext.begin(), plaintext.end(), 0);
  });
  runtime.complete();
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::Zeroized);
  BOOST_CHECK(std::all_of(plaintext.begin(), plaintext.end(), [] (char c) { return c == 0; }));
  BOOST_CHECK_THROW(runtime.withContentKey(now, [] (const auto&) {}), std::runtime_error);
}

BOOST_FIXTURE_TEST_CASE(AssemblyFailureDrainsBeforeReportingOriginalCause, BoundGrantFixture)
{
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  unsigned wiped = 0;
  runtime.registerHostPlaintextLease("model", [&] { ++wiped; });
  runtime.fail("DI_NATIVE_ONNX_MATERIAL_LIMIT");
  BOOST_CHECK_EQUAL(wiped, 1U);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
  bool used = false;
  for (int i = 0; i < 2; ++i) {
    BOOST_CHECK_EXCEPTION(runtime.withContentKey(now, [&](const auto&) { used = true; }),
      std::runtime_error, [](const auto& error) {
        return std::string(error.what()) == "DI_NATIVE_ONNX_MATERIAL_LIMIT";
      });
  }
  BOOST_CHECK(!used);
  runtime.cancel("cleanup");
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::Zeroized);
  BOOST_CHECK_EQUAL(wiped, 1U);
}

BOOST_FIXTURE_TEST_CASE(AssemblyFailureDrainsAfterLeaseRegistrationFailure, BoundGrantFixture)
{
  bool wiped = false;
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  runtime.registerHostPlaintextLease("duplicate", [&] { wiped = true; });
  BOOST_CHECK_THROW(runtime.registerHostPlaintextLease("duplicate", [] {}), std::runtime_error);
  runtime.fail("assembly failed");
  BOOST_CHECK(wiped);
  BOOST_CHECK_EQUAL(runtime.terminalReason(), "protected plaintext lease registration failed");
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeRejectsSealedGrantSubstitution, BoundGrantFixture)
{
  binding.grantDigest = "sha256:" + std::string(64, 'f');
  binding.grantName = canonicalNativeGrantName(
    "/requester", binding.provider, binding.requestId, binding.attempt,
    binding.planCoreDigest, config.modelManifestDigest,
    binding.protectionEpoch, binding.grantDigest);
  ProtectedRuntime runtime(binding, config);
  BOOST_CHECK_THROW(runtime.verifyGrant(binding, now), std::runtime_error);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
  BOOST_CHECK_EQUAL(fetchCount, 1);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeRejectsConfiguredIssuerMismatch, BoundGrantFixture)
{
  config.authorityIdentity = "different-policy-authority";
  ProtectedRuntime runtime(binding, config);
  BOOST_CHECK_THROW(runtime.verifyGrant(binding, now), std::runtime_error);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeRejectsNoncanonicalNameBeforeFetch, BoundGrantFixture)
{
  binding.grantName += "/extra";
  ProtectedRuntime runtime(binding, config);
  BOOST_CHECK_THROW(runtime.verifyGrant(binding, now), std::runtime_error);
  BOOST_CHECK_EQUAL(fetchCount, 0);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeUsesGrantExpiryBeforeRequestDeadline, BoundGrantFixture)
{
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  BOOST_CHECK_THROW(runtime.withContentKey(binding.expiresAtMs - 999,
                                          [] (const auto&) {}), std::runtime_error);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::Zeroized);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeCleanupFailureRetainsRetryAndDrainsOthers, BoundGrantFixture)
{
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  bool fail = true;
  bool otherCleaned = false;
  runtime.registerHostPlaintextLease("retry", [&] {
    if (fail) throw std::runtime_error("cleanup unavailable");
  });
  runtime.registerDevicePlaintextLease("other", [&] { otherCleaned = true; });
  BOOST_CHECK_THROW(runtime.cancel("cancelled"), std::runtime_error);
  BOOST_CHECK(otherCleaned);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
  fail = false;
  BOOST_CHECK_NO_THROW(runtime.cancel("retry cleanup"));
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::Zeroized);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeDestructorDrainsAfterRegistrationFailure, BoundGrantFixture)
{
  bool cleaned = false;
  {
    ProtectedRuntime runtime(binding, config);
    runtime.verifyGrant(binding, now);
    runtime.registerHostPlaintextLease("duplicate", [&] { cleaned = true; });
    BOOST_CHECK_THROW(runtime.registerHostPlaintextLease("duplicate", [] {}), std::runtime_error);
  }
  BOOST_CHECK(cleaned);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeConsumerFailureClosesAuthority, BoundGrantFixture)
{
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  BOOST_CHECK_THROW(runtime.withContentKey(now, [] (const auto&) {
    throw std::runtime_error("AEAD consumer failed");
  }), std::runtime_error);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
  BOOST_CHECK_THROW(runtime.withContentKey(now, [] (const auto&) {}), std::runtime_error);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeFetchCannotOutliveRequestDeadline, BoundGrantFixture)
{
  binding.expiresAtMs = now + 1;
  config.fetchGrant = [&] (const auto&) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return wire;
  };
  ProtectedRuntime runtime(binding, config);
  BOOST_CHECK_THROW(runtime.verifyGrant(binding, now), std::runtime_error);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeCancellationDuringFetchNeverAuthorizes, BoundGrantFixture)
{
  bool cancelled = false;
  config.shouldCancel = [&] { return cancelled; };
  config.fetchGrant = [&] (const auto&) { cancelled = true; return wire; };
  ProtectedRuntime runtime(binding, config);
  BOOST_CHECK_THROW(runtime.verifyGrant(binding, now), std::runtime_error);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::FailedClosed);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeCancellationBeforeConsumptionDrains, BoundGrantFixture)
{
  bool cancelled = false;
  bool cleaned = false;
  config.shouldCancel = [&] { return cancelled; };
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  runtime.registerHostPlaintextLease("model", [&] { cleaned = true; });
  cancelled = true;
  BOOST_CHECK_EXCEPTION(runtime.withContentKey(now, [] (const auto&) {}), std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()).find("reason=REQUEST_CANCELLED") != std::string::npos;
    });
  BOOST_CHECK(cleaned);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::Zeroized);
}

BOOST_FIXTURE_TEST_CASE(ProtectedRuntimeLeaseFailuresRemainSpecificWithoutLogs, BoundGrantFixture)
{
  for (const auto& reason : {"UNAUTHORIZED_STATE", "GRANT_EXPIRED", "MISSING_CONSUMER"}) {
    ProtectedRuntime runtime(binding, config);
    runtime.verifyGrant(binding, now);
    bool cleaned = false;
    runtime.registerHostPlaintextLease("model", [&] { cleaned = true; });
    if (std::string(reason) == "UNAUTHORIZED_STATE")
      runtime.complete();
    const auto at = std::string(reason) == "GRANT_EXPIRED" ? binding.expiresAtMs : now;
    const std::function<void(const std::vector<std::uint8_t>&)> consume =
      std::string(reason) == "MISSING_CONSUMER" ?
        std::function<void(const std::vector<std::uint8_t>&)>{} :
        [] (const auto&) { BOOST_FAIL("rejected lease exposed its key"); };
    BOOST_CHECK_EXCEPTION(runtime.withContentKey(at, consume), std::runtime_error,
      [&] (const std::runtime_error& error) {
        return std::string(error.what()).find(std::string("reason=") + reason) != std::string::npos;
      });
    BOOST_CHECK(cleaned);
    BOOST_CHECK(runtime.state() == ProtectedRuntimeState::Zeroized);
  }
}

BOOST_FIXTURE_TEST_CASE(NativeProtectedStoreSealsAndAuthenticatesAllEntryKinds, BoundGrantFixture)
{
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  const auto keyReference = runtime.keyReference();
  BOOST_REQUIRE(keyReference);
  BOOST_CHECK_EQUAL(keyReference->authorityIdentity, config.authorityIdentity);
  BOOST_CHECK_EQUAL(keyReference->providerIdentity, binding.provider);
  BOOST_CHECK_EQUAL(keyReference->modelManifestDigest, config.modelManifestDigest);
  BOOST_CHECK_EQUAL(keyReference->protectionEpoch, binding.protectionEpoch);
  BOOST_CHECK_EQUAL(keyReference->keyId, expectedKeyId);
  for (const auto& kind : {"MODEL_PROTO", "EXTERNAL_DATA"}) {
    const NativeAssembledEntryContext context{
      config.modelManifestDigest, binding.planDigest, binding.securityPolicySnapshotDigest,
      kind, keyReference->digest()};
    const std::vector<std::uint8_t> plain{'m', 'o', 'd', 'e', 'l'};
    runtime.withContentKey(now, [&] (const auto& key) {
      auto wire = sealNativeAssembledEntry(key, plain, context);
      BOOST_CHECK(openNativeAssembledEntry(key, wire, context, plain.size()) == plain);
      auto wrongKey = key;
      wrongKey.front() ^= 1;
      BOOST_CHECK_THROW(openNativeAssembledEntry(wrongKey, wire, context, plain.size()), std::runtime_error);
      BOOST_CHECK_THROW(openNativeAssembledEntry(key, wire, context, plain.size() - 1), std::runtime_error);
      wire.back() ^= 1;
      BOOST_CHECK_THROW(openNativeAssembledEntry(key, wire, context, plain.size()), std::runtime_error);
    });
  }
}

BOOST_FIXTURE_TEST_CASE(NativeProtectedStoreRejectsWrongKeyReferenceContext, BoundGrantFixture)
{
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  const auto keyReference = runtime.keyReference();
  BOOST_REQUIRE(keyReference);
  const NativeAssembledEntryContext context{
    config.modelManifestDigest, binding.planDigest, binding.securityPolicySnapshotDigest,
    "MODEL_PROTO", keyReference->digest()};
  const std::vector<std::uint8_t> plain{'p', 'r', 'o', 't', 'e', 'c', 't', 'e', 'd'};
  runtime.withContentKey(now, [&] (const auto& key) {
    const auto wire = sealNativeAssembledEntry(key, plain, context);
    auto wrong = context;
    wrong.keyReferenceDigest = "sha256:" + std::string(64, 'c');
    BOOST_CHECK_THROW(openNativeAssembledEntry(key, wire, wrong, plain.size()), std::runtime_error);
  });
}

BOOST_FIXTURE_TEST_CASE(NativeProtectedStoreStreamsFileBackedSealAndOpen, BoundGrantFixture)
{
  char pattern[] = "/tmp/spec181-native-stream-XXXXXX";
  const auto root = std::filesystem::path(::mkdtemp(pattern));
  const auto wirePath = root / "model.onnx.cipher";
  const auto plaintextPath = root / "staging" / "model.onnx";
  const auto rejectedWirePath = root / "rejected.onnx.cipher";
  const auto rejectedPlaintextPath = root / "rejected" / "model.onnx";
  std::vector<std::uint8_t> plain(3 * 1024 * 1024 + 17);
  std::generate(plain.begin(), plain.end(), [value = std::uint8_t{0}] () mutable {
    return value++;
  });
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  const auto keyReference = runtime.keyReference();
  BOOST_REQUIRE(keyReference);
  const NativeAssembledEntryContext context{
    config.modelManifestDigest, binding.planDigest, binding.securityPolicySnapshotDigest,
    "MODEL_PROTO", keyReference->digest()};
  runtime.withContentKey(now, [&] (const auto& key) {
    const auto wireDigest = sealNativeAssembledEntryToFile(
      key, plain, wirePath, context);
    BOOST_CHECK(!wireDigest.empty());
    BOOST_CHECK_EQUAL(openNativeAssembledEntryToFile(
      key, wirePath, plaintextPath, context, plain.size(), wireDigest), wireDigest);
    BOOST_CHECK(readBinaryFile(plaintextPath) == plain);

    std::filesystem::copy_file(wirePath, rejectedWirePath);
    std::fstream tampered(rejectedWirePath, std::ios::in | std::ios::out | std::ios::binary);
    tampered.seekg(-1, std::ios::end);
    char byte = 0;
    tampered.read(&byte, 1);
    tampered.seekp(-1, std::ios::end);
    byte ^= 1;
    tampered.write(&byte, 1);
    tampered.close();
    BOOST_CHECK_THROW(openNativeAssembledEntryToFile(
      key, rejectedWirePath, rejectedPlaintextPath, context, plain.size(), wireDigest),
      std::runtime_error);
    BOOST_CHECK(!std::filesystem::exists(rejectedPlaintextPath));
  });
  std::filesystem::remove_all(root);
}

BOOST_FIXTURE_TEST_CASE(NativeProtectedDirectoryCleansOriginalAndPreservesReplacement, BoundGrantFixture)
{
  char pattern[] = "/tmp/spec181-native-lease-XXXXXX";
  const auto root = std::filesystem::path(::mkdtemp(pattern));
  const auto staging = root / "staging";
  std::filesystem::create_directory(staging);
  std::filesystem::permissions(staging, std::filesystem::perms::owner_all);
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  registerNativePlaintextDirectory(runtime, staging, "assembly");
  std::ofstream(root / "canonical") << "shared model";
  std::ofstream(staging / "model.onnx") << "owned plaintext";
  std::filesystem::create_symlink(root / "canonical", staging / "source-link");
  std::filesystem::rename(staging, root / "moved");
  std::filesystem::create_directory(staging);
  std::ofstream(staging / "replacement") << "keep";
  BOOST_CHECK_THROW(runtime.cancel("cancelled"), std::runtime_error);
  BOOST_CHECK(!std::filesystem::exists(root / "moved/model.onnx"));
  BOOST_CHECK(std::filesystem::exists(staging / "replacement"));
  BOOST_CHECK_EQUAL(std::filesystem::file_size(root / "canonical"), 12);
  std::filesystem::remove_all(root);
}

BOOST_FIXTURE_TEST_CASE(ProtectedResidentAuthorityRetiresAndDrains, BoundGrantFixture)
{
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  const auto identity = residentIdentity(binding, config.modelManifestDigest);
  ProtectedResidentAuthority authority;
  std::string evicted;
  authority.setRetireCallback([&] (const std::string& key) { evicted = key; });

  auto use = authority.acquire(identity, runtime, now);
  BOOST_REQUIRE(use);
  BOOST_CHECK_EQUAL(use.identity(), identity.cacheKey());
  BOOST_CHECK_EQUAL(authority.counters().activeUses, 1U);
  BOOST_CHECK_EQUAL(authority.counters().residentEntries, 1U);

  authority.retire(identity);
  BOOST_CHECK_EQUAL(evicted, identity.cacheKey());
  BOOST_CHECK_EQUAL(authority.counters().activeUses, 1U);
  BOOST_CHECK_THROW(authority.acquire(identity, runtime, now), std::runtime_error);
  BOOST_CHECK(!authority.drain(std::chrono::milliseconds(1)));

  use = {};
  BOOST_CHECK(authority.drain(std::chrono::milliseconds(100)));
  BOOST_CHECK_EQUAL(authority.counters().activeUses, 0U);
  BOOST_CHECK_EQUAL(authority.counters().residentEntries, 0U);
}

BOOST_FIXTURE_TEST_CASE(ProtectedResidentCacheKeyExcludesRequestLocalGrantDigests,
                        BoundGrantFixture)
{
  const auto identity = residentIdentity(binding, config.modelManifestDigest);
  auto nextTurn = identity;
  nextTurn.planCoreDigest = "sha256:" + std::string(64, '6');
  nextTurn.planDigest = "sha256:" + std::string(64, '7');
  nextTurn.grantDigest = "sha256:" + std::string(64, '8');
  nextTurn.fencingToken = "fence-next-turn";
  BOOST_CHECK_NE(identity.canonical(), nextTurn.canonical());
  BOOST_CHECK_EQUAL(identity.cacheKey(), nextTurn.cacheKey());
  BOOST_CHECK_EQUAL(identity.cacheScopeKey(), nextTurn.cacheScopeKey());
}

BOOST_FIXTURE_TEST_CASE(ProtectedResidentFileSetIdentityRetainsLogicalRevocationScope,
                        BoundGrantFixture)
{
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  auto first = residentIdentity(binding, config.modelManifestDigest);
  auto second = first;
  first.assembledFileSetDigest = "sha256:" + std::string(64, 'a');
  second.assembledFileSetDigest = "sha256:" + std::string(64, 'b');
  BOOST_CHECK_NE(first.canonical(), second.canonical());
  BOOST_CHECK_NE(first.cacheKey(), second.cacheKey());
  BOOST_CHECK_EQUAL(first.cacheScopeKey(), second.cacheScopeKey());
  ProtectedResidentAuthority authority;
  auto firstUse = authority.acquire(first, runtime, now);
  auto secondUse = authority.acquire(second, runtime, now);
  BOOST_CHECK_NE(firstUse.identity(), secondUse.identity());
  BOOST_CHECK_EQUAL(authority.counters().residentEntries, 2U);
  authority.retire(first);
  BOOST_CHECK_THROW(authority.acquire(second, runtime, now), std::runtime_error);
  BOOST_CHECK(!authority.drain(std::chrono::milliseconds(1)));
  firstUse = {};
  secondUse = {};
  BOOST_CHECK(authority.drain(std::chrono::milliseconds(100)));
  auto invalid = first;
  invalid.assembledFileSetDigest = "not-a-digest";
  BOOST_CHECK_THROW(invalid.validate(), std::invalid_argument);
}

BOOST_FIXTURE_TEST_CASE(ProtectedResidentAuthorityRejectsExpiredOrSubstitutedBinding,
                        BoundGrantFixture)
{
  ProtectedRuntime runtime(binding, config);
  runtime.verifyGrant(binding, now);
  const auto identity = residentIdentity(binding, config.modelManifestDigest);
  ProtectedResidentAuthority authority;

  auto expired = identity;
  BOOST_CHECK_THROW(authority.acquire(expired, runtime, binding.expiresAtMs),
                    std::runtime_error);

  auto substituted = identity;
  substituted.fencingToken = "fence-substituted";
  BOOST_CHECK_THROW(authority.acquire(substituted, runtime, now),
                    std::runtime_error);
  BOOST_CHECK_EQUAL(authority.counters().activeUses, 0U);
  BOOST_CHECK_EQUAL(authority.counters().residentEntries, 0U);
}

BOOST_FIXTURE_TEST_CASE(BoundRunnerPublisherChecksCurrentAuthorityBeforeCacheHit,
                        BoundGrantFixture)
{
  const auto authorityKey = edKey('a');
  const auto requesterKey = edKey('b');
  const auto providerKey = edKey('c');
  NativeGrantIssuerConfig policy;
  policy.authorityIdentity = "/authority";
  policy.requesterIdentity = "/requester";
  policy.protectionEpoch = binding.protectionEpoch;
  policy.keyId = "reuse-test-key";
  policy.authorityPrivateKey = authorityKey;
  policy.requesterPublicKey = publicKey(requesterKey);
  policy.allowedModelManifests = {config.modelManifestDigest};
  policy.recipientPublicKeys = {{binding.provider, publicKey(providerKey)}};
  policy.contentKey = [] (const auto&, const auto&) {
    return std::vector<std::uint8_t>(32, 7);
  };
  NativeArtifactGrantIssuer issuer(policy);
  now = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  NativeSignedGrantRequest request;
  request.providerIdentity = binding.provider;
  request.requesterIdentity = policy.requesterIdentity;
  request.requestId = binding.requestId;
  request.attempt = binding.attempt;
  request.planCoreDigest = binding.planCoreDigest;
  request.grantViewDigest = "sha256:" + std::string(64, 'd');
  request.modelManifestDigest = config.modelManifestDigest;
  request.protectionEpoch = binding.protectionEpoch;
  request.issuedAtMs = now;
  const auto grant = issuer.issue(request.sign(*requesterKey), now, now + 60000);
  binding.grantName = grant.grantName;
  binding.grantDigest = grant.grantDigest;
  binding.expiresAtMs = now + 50000;
  config.authorityIdentity = policy.authorityIdentity;
  config.authorityPublicKeyRaw = publicBytes(authorityKey);
  config.recipientKey.material = std::string(32, 'c');
  wire = grant.wireJson;

  auto runtime = std::make_shared<ProtectedRuntime>(binding, config);
  runtime->verifyGrant(binding, now);
  const auto identity = residentIdentity(binding, config.modelManifestDigest);
  const auto projection = reuseProjection(binding, identity);
  auto authority = std::make_shared<ProtectedResidentAuthority>();
  NativeProviderRunnerReuseCache cache(1);
  cache.setAuthority(authority);
  auto publish = cache.bindPublisher(projection, binding.provider, binding.providerBootId, runtime);
  class AdmissionRunner final : public NativeModelRunner
  {
  public:
    std::map<std::string, TensorBundle>
    run(const RoleExecutionContext&) override { return {}; }

    std::shared_ptr<const AutomaticOnnxRequestBinding>
    validateAutomaticRequestBinding(const NativeSelectionProjectionV3& current,
                                    const NativeRequestControl& control) const override
    {
      control.requireActive();
      BOOST_CHECK_EQUAL(current.requestId, control.requestId);
      ++admissions;
      return {};
    }

    mutable std::size_t admissions = 0;
    mutable std::size_t feedbackCalls = 0;

    std::vector<NamedTensor>
    makeStateFeedback(const std::vector<NamedTensorView>& raw,
                      const std::vector<std::string>& inputNames,
                      const std::vector<std::string>& outputNames,
                      const RoleExecutionContext& context) const override
    {
      ++feedbackCalls;
      return NativeModelRunner::makeStateFeedback(raw, inputNames, outputNames, context);
    }
  };
  auto runner = std::make_shared<AdmissionRunner>();
  publish(runner);
  publish(runner);
  BOOST_CHECK_EQUAL(authority->counters().activeUses, 1U);
  auto leased = cache.lookup(projection, binding.provider, binding.providerBootId, runtime);
  BOOST_REQUIRE(leased);
  BOOST_CHECK(leased.get() != runner.get());
  NativeRequestControl admissionControl;
  admissionControl.requestId = projection.requestId;
  admissionControl.attempt = projection.attempt;
  admissionControl.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  leased->validateAutomaticRequestBinding(projection, admissionControl);
  BOOST_CHECK_EQUAL(runner->admissions, 1U);
  const std::vector<NamedTensor> rawState{
    {"present", TensorElementType::Float32, {1}, {0, 0, 128, 63}}};
  const std::map<std::string, TensorBundle> outputs{
    {"output", makeEncodedTensorBundle("output", rawState)}};
  RoleExecutionContext feedbackContext;
  const auto feedback = decodeTensorBundle(makeNativeProviderDecodeState(leased.get(), outputs,
    {"past"}, {"present"}, feedbackContext).payload);
  BOOST_CHECK_EQUAL(runner->feedbackCalls, 1U);
  BOOST_REQUIRE_EQUAL(feedback.size(), 1U);
  BOOST_CHECK_EQUAL(feedback[0].name, "past");
  BOOST_CHECK(feedback[0].payload == rawState[0].payload);
  feedbackContext.executionGuard = [] { throw std::runtime_error("lease feedback cancelled"); };
  BOOST_CHECK_THROW(makeNativeProviderDecodeState(leased.get(), outputs,
    {"past"}, {"present"}, feedbackContext), std::runtime_error);
  BOOST_CHECK_EQUAL(runner->feedbackCalls, 1U);
  admissionControl.cancelled = [] { return true; };
  BOOST_CHECK_THROW(leased->validateAutomaticRequestBinding(projection, admissionControl),
                    std::runtime_error);
  BOOST_CHECK_EQUAL(runner->admissions, 1U);
  leased.reset();
  authority->retire(identity);
  BOOST_CHECK_EXCEPTION(publish(runner), std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()).find("identity is retired") != std::string::npos;
    });
  cache.clear();
  BOOST_CHECK(authority->drain(std::chrono::milliseconds(100)));
  const std::weak_ptr<ProtectedRuntime> requestRuntime = runtime;
  runtime.reset();
  BOOST_CHECK(!requestRuntime.expired());
  publish = {};
  BOOST_CHECK(requestRuntime.expired());

  auto expiringBinding = binding;
  const auto currentTime = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  expiringBinding.expiresAtMs = currentTime + 1000;
  auto expiringRuntime = std::make_shared<ProtectedRuntime>(expiringBinding, config);
  expiringRuntime->verifyGrant(expiringBinding, currentTime);
  auto expiryAuthority = std::make_shared<ProtectedResidentAuthority>();
  NativeProviderRunnerReuseCache expiryCache(1);
  expiryCache.setAuthority(expiryAuthority);
  auto expires = expiryCache.bindPublisher(reuseProjection(expiringBinding, identity),
    binding.provider, binding.providerBootId, expiringRuntime);
  expires(runner);
  BOOST_CHECK_EQUAL(expiryAuthority->counters().activeUses, 1U);
  std::this_thread::sleep_until(std::chrono::system_clock::time_point(
    std::chrono::milliseconds(expiringBinding.expiresAtMs)));
  BOOST_CHECK_THROW(expires(runner), std::runtime_error);
  expiryCache.clear();
  BOOST_CHECK(expiryAuthority->drain(std::chrono::milliseconds(100)));
}

BOOST_FIXTURE_TEST_CASE(BoundRunnerPublisherRejectsExpiredGrantAfterBinding,
                        BoundGrantFixture)
{
  auto runtime = std::make_shared<ProtectedRuntime>(binding, config);
  runtime->verifyGrant(binding, now);
  const auto identity = residentIdentity(binding, config.modelManifestDigest);
  auto authority = std::make_shared<ProtectedResidentAuthority>();
  NativeProviderRunnerReuseCache cache(1);
  cache.setAuthority(authority);
  auto publish = cache.bindPublisher(reuseProjection(binding, identity),
                                    binding.provider, binding.providerBootId, runtime);
  auto runner = makeNativeModelRunner([] (const RoleExecutionContext&) {
    return std::map<std::string, TensorBundle>{};
  });
  BOOST_CHECK_THROW(publish(runner), std::runtime_error);
  BOOST_CHECK_EQUAL(authority->counters().residentEntries, 0U);
  BOOST_CHECK_EQUAL(authority->counters().activeUses, 0U);
}
}
