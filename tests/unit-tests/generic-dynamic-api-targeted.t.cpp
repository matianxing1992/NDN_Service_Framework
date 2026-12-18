#include "tests/unit-tests/generic-dynamic-api-fixture.hpp"
#include "ndn-service-framework/PolicyStatus.hpp"
#include "ndn-service-framework/detail/ProtectedTargetedRequest.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ndn-cxx/util/io.hpp>
#include <sstream>
#include <thread>
#include <unistd.h>

namespace ndn_service_framework::test {

namespace {

std::string
fixedTrustSchemaForTest(ndn::security::KeyChain& keyChain)
{
  struct Files {
    ~Files()
    {
      for (const auto& path : paths) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
      }
    }
    std::vector<std::filesystem::path> paths;
  };
  static Files files;
  auto pattern = (std::filesystem::temp_directory_path() /
                  "ndnsf-targeted-trust-XXXXXX").string();
  std::vector<char> path(pattern.begin(), pattern.end());
  path.push_back('\0');
  const int fd = ::mkstemp(path.data());
  if (fd < 0) {
    throw std::runtime_error("cannot create targeted fixture trust schema");
  }
  ::close(fd);
  std::ofstream schema(path.data());
  schema << "rule { id fixture for data checker { type customized sig-type rsa-sha256 "
            "key-locator { type name hyper-relation { "
            "k-regex \"^(<>*)<KEY|8=KEY><>{1,3}$\" k-expand \"\\\\1\" "
            "h-relation is-prefix-of p-regex \"^(<>*)$\" p-expand \"\\\\1\" } } } }\n";
  for (const auto& identity : keyChain.getPib().getIdentities()) {
    std::ostringstream encoded;
    ndn::io::save(identity.getDefaultKey().getDefaultCertificate(), encoded);
    auto base64 = encoded.str();
    base64.erase(std::remove(base64.begin(), base64.end(), '\n'), base64.end());
    schema << "trust-anchor { type base64 base64-string \""
           << base64 << "\" }\n";
  }
  schema.close();
  if (!schema) {
    std::filesystem::remove(path.data());
    throw std::runtime_error("cannot write targeted fixture trust schema");
  }
  files.paths.emplace_back(path.data());
  return path.data();
}

ProviderTokenBatch
makeBatch(size_t count)
{
  ProviderTokenBatch batch;
  batch.expiresAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count() + 55000;
  for (size_t i = 0; i < count; ++i)
    batch.providerTokens.push_back(makeOneTimeToken());
  return batch;
}

} // namespace

BOOST_AUTO_TEST_SUITE(GenericDynamicApi)
BOOST_AUTO_TEST_SUITE(TargetedInvocation)

BOOST_AUTO_TEST_CASE(SelectionGatedInputFailsBeforeTargetedPublication)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-gated",
                                   "tpm-memory:targeted-gated");
  ndn::DummyClientFace face(keyChain);
  auto userCert = makeRsaIdentity(keyChain, ndn::Name("/user/a"));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/aa"));
  LocalServiceUser user(face, ndn::Name("/group"), userCert, aaCert,
                        fixedTrustSchemaForTest(keyChain));
  RequestCapabilities capabilities;
  capabilities.setField("SelectionGatedInputV1", "required");
  RequestMessage request;
  request.setRequestCapabilities(capabilities);
  const auto requestId = user.RequestServiceTargeted(
    ndn::Name("/provider/a"), ndn::Name("/service/a"), request, 100,
    [](const ndn::Name&) {}, [](const ResponseMessage&) {});
  BOOST_CHECK(requestId.empty());
  BOOST_CHECK(face.sentData.empty());
}

BOOST_AUTO_TEST_CASE(TargetedRequestFieldsRoundTrip)
{
  RequestMessage request;
  request.setUserToken("user-token");
  request.setRequestMode(tlv::TargetedRequest);
  request.setTargetProvider(ndn::Name("/test/provider/drone-a"));
  request.setProviderToken("provider-token");

  RequestMessage decoded;
  BOOST_REQUIRE(decoded.WireDecode(request.WireEncode()));
  BOOST_CHECK_EQUAL(decoded.getRequestMode(), tlv::TargetedRequest);
  BOOST_CHECK_EQUAL(decoded.getTargetProvider(), ndn::Name("/test/provider/drone-a"));
  BOOST_CHECK_EQUAL(decoded.getUserToken(), "user-token");
  BOOST_CHECK_EQUAL(decoded.getProviderToken(), "provider-token");
}

BOOST_AUTO_TEST_CASE(RequestServiceTargetedBootstrapsBeforeFastPath)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-user",
                                   "tpm-memory:targeted-user");
  ndn::DummyClientFace face(keyChain);
  auto userCert = makeRsaIdentity(keyChain, ndn::Name("/test/user/gs"));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));

  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name serviceName("/UAV/MAVLink/Execute");
  user.applyPermissionResponse(
    makePermissionResponse(ndn::Name("/test/user/gs"),
                           tlv::UserPermission,
                           providerName,
                           serviceName));
  bool published = false;
  ndn::Name publishedRequestId;
  std::string initialToken;

  user.setRequestPublisher(
    [&](const ndn::Name& requestId,
        const ndn::Name&,
        const std::vector<ndn::Name>& providers,
        const ndn::Name& publishedServiceName,
        const RequestMessage& requestMessage,
        size_t strategy) {
      published = true;
      publishedRequestId = requestId;
      initialToken = requestMessage.getUserToken();
      BOOST_REQUIRE_EQUAL(providers.size(), 1);
      BOOST_CHECK_EQUAL(providers.front(), providerName);
      BOOST_CHECK_EQUAL(publishedServiceName, serviceName);
      BOOST_CHECK_EQUAL(strategy, tlv::FirstResponding);
      BOOST_CHECK_EQUAL(requestMessage.getRequestMode(), tlv::TargetedBootstrapRequest);
      BOOST_CHECK_EQUAL(requestMessage.getTargetProvider(), providerName);
      BOOST_CHECK(!requestMessage.getUserToken().empty());
      BOOST_CHECK(requestMessage.getProviderToken().empty());
    });

  RequestMessage request;
  const auto requestId = user.RequestServiceTargeted(
    providerName,
    serviceName,
    std::move(request),
    1000,
    [] (const ndn::Name&) {
      BOOST_FAIL("targeted request should not time out during publish test");
    },
    [] (const ResponseMessage& result) {
      BOOST_CHECK_EQUAL(result.getValidatedBatchCount(), 1);
      BOOST_CHECK(!result.getProviderTokenBatch());
    });

  BOOST_CHECK(!requestId.empty());
  BOOST_CHECK(published);
  BOOST_CHECK_EQUAL(requestId, publishedRequestId);
  BOOST_CHECK(user.hasPendingCall(requestId));
  BOOST_CHECK(namesContain(user.getExpectedResponseProviders(requestId), providerName));

  ResponseMessage bootstrapResponse;
  bootstrapResponse.setStatus(true);
  bootstrapResponse.setUserToken(initialToken);
  bootstrapResponse.setIssuer(123, 1);
  const auto batch = makeBatch(1);
  bootstrapResponse.setProviderTokenBatch(batch);
  BOOST_REQUIRE(user.handleDecryptedResponse(requestId, providerName, bootstrapResponse));
  BOOST_CHECK_EQUAL(user.getTargetedTokenPoolSizeForTest(providerName, serviceName), 1);

  bool fastPathPublished = false;
  ndn::Name fastPathRequestId;
  user.setRequestPublisher(
    [&](const ndn::Name& requestId,
        const ndn::Name&,
        const std::vector<ndn::Name>&,
        const ndn::Name&,
        const RequestMessage& requestMessage,
        size_t) {
      BOOST_CHECK_EQUAL(requestMessage.getRequestMode(), tlv::TargetedRequest);
      fastPathPublished = true;
      fastPathRequestId = requestId;
      BOOST_CHECK_EQUAL(requestMessage.getTargetProvider(), providerName);
      BOOST_CHECK_EQUAL(requestMessage.getProviderToken(), batch.providerTokens.front());
      BOOST_CHECK_NE(requestMessage.getUserToken(), initialToken);
      BOOST_CHECK_EQUAL(requestMessage.getUserToken().size(), 32);
    });
  RequestMessage secondRequest;
  const auto fastRequestId = user.RequestServiceTargeted(
    providerName,
    serviceName,
    std::move(secondRequest),
    1000,
    [] (const ndn::Name&) {},
    [] (const ResponseMessage&) {});
  BOOST_CHECK(!fastRequestId.empty());
  BOOST_CHECK(fastPathPublished);
  BOOST_CHECK_EQUAL(fastRequestId, fastPathRequestId);
  BOOST_CHECK_EQUAL(user.getTargetedTokenPoolSizeForTest(providerName, serviceName), 0);
}

BOOST_AUTO_TEST_CASE(RevokedUserCannotConsumeTargetedTokenOrStartRefill)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-revoked-user",
                                   "tpm-memory:targeted-revoked-user");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name userName("/test/user/targeted-revoked");
  const ndn::Name providerName("/test/provider/targeted-revoked");
  const ndn::Name serviceName("/UAV/Targeted/Revocation");
  auto userCert = makeRsaIdentity(keyChain, userName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa/targeted-revoked"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group/targeted-revoked"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));
  user.applyPermissionResponse(
    makePermissionResponse(userName, tlv::UserPermission, providerName, serviceName));

  const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  PolicyStatusData current;
  current.setServiceName(serviceName);
  current.setControllerVersion(ControllerVersion{now, 1});
  current.setValidity(now - 1000, now + 60000);
  current.setPolicyDigest("sha256:" + std::string(64, '0'));
  current.setControllerCertificate(ndn::Name("/controller/targeted-revoked"));
  BOOST_REQUIRE(user.installControllerStatus(current));

  user.addTargetedTokenPairForTest(providerName, serviceName,
                                   "provider-token", "user-token");
  BOOST_CHECK_EQUAL(user.getTargetedTokenPoolSizeForTest(providerName, serviceName), 1);

  auto revoked = current;
  auto revokedVersion = current.getControllerVersion();
  ++revokedVersion.controllerEpoch;
  revoked.setControllerVersion(revokedVersion);
  RevocationTarget target;
  target.kind = RevocationKind::IDENTITY;
  target.targetIdentity = userName;
  revoked.addRevocation(target);
  BOOST_REQUIRE(user.installControllerStatus(revoked));

  size_t publicationCount = 0;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage&, size_t) {
      ++publicationCount;
    });

  const auto requestId = user.RequestServiceTargeted(
      providerName, serviceName, RequestMessage(), 1000,
      [] (const ndn::Name&) {}, [] (const ResponseMessage&) {});
  BOOST_CHECK(requestId.empty());
  BOOST_CHECK_EQUAL(publicationCount, 0U);
  // The authorization gate runs before token consumption and before any
  // adaptive refill/bootstrap scheduling.  The accepted newer status has
  // already evicted the obsolete service-scoped pool, so the revoked token
  // cannot remain usable after withdrawal.
  BOOST_CHECK_EQUAL(user.getTargetedTokenPoolSizeForTest(providerName, serviceName), 0);
}

BOOST_AUTO_TEST_CASE(ControllerVersionChangeEvictsOnlyAffectedUserTargetedPool)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-version-user",
                                   "tpm-memory:targeted-version-user");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name userName("/test/user/targeted-version");
  const ndn::Name providerName("/test/provider/targeted-version");
  const ndn::Name serviceName("/UAV/Targeted/Versioned");
  const ndn::Name unaffectedService("/UAV/Targeted/Unaffected");
  auto userCert = makeRsaIdentity(keyChain, userName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa/targeted-version"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group/targeted-version"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));
  PermissionResponse permissions;
  permissions.setTargetIdentity(userName.toUri());
  permissions.setPermissionKind(tlv::UserPermission);
  permissions.setPolicyEpoch(1);
  PermissionEntry affectedEntry;
  affectedEntry.setProviderName(providerName.toUri());
  affectedEntry.setServiceName(serviceName.toUri());
  affectedEntry.setVersion(1);
  permissions.addEntry(affectedEntry);
  PermissionEntry unaffectedEntry;
  unaffectedEntry.setProviderName(providerName.toUri());
  unaffectedEntry.setServiceName(unaffectedService.toUri());
  unaffectedEntry.setVersion(1);
  permissions.addEntry(unaffectedEntry);
  user.applyPermissionResponse(permissions);

  const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  PolicyStatusData current;
  current.setServiceName(serviceName);
  current.setControllerVersion(ControllerVersion{now, 1});
  current.setValidity(now - 1000, now + 60000);
  current.setPolicyDigest("sha256:" + std::string(64, '0'));
  current.setControllerCertificate(ndn::Name("/controller/targeted-version"));
  BOOST_REQUIRE(user.installControllerStatus(current));

  PolicyStatusData unaffectedStatus = current;
  unaffectedStatus.setServiceName(unaffectedService);
  BOOST_REQUIRE(user.installControllerStatus(unaffectedStatus));

  user.addTargetedTokenPairForTest(providerName, serviceName,
                                   "provider-token-a", "user-token-a");
  user.addTargetedTokenPairForTest(providerName, unaffectedService,
                                   "provider-token-b", "user-token-b");
  BOOST_CHECK_EQUAL(user.getTargetedTokenPoolSizeForTest(providerName, serviceName), 1);
  BOOST_CHECK_EQUAL(user.getTargetedTokenPoolSizeForTest(providerName, unaffectedService), 1);

  auto newer = current;
  newer.setControllerVersion(ControllerVersion{now, 2});
  BOOST_REQUIRE(user.installControllerStatus(newer));

  BOOST_CHECK_EQUAL(user.getTargetedTokenPoolSizeForTest(providerName, serviceName), 0);
  BOOST_CHECK_EQUAL(user.getTargetedTokenPoolSizeForTest(providerName, unaffectedService), 1);

  std::map<ndn::Name, size_t> publishedModes;
  user.setRequestPublisher(
    [&publishedModes] (const ndn::Name&,
                       const ndn::Name&,
                       const std::vector<ndn::Name>&,
                       const ndn::Name& publishedService,
                       const RequestMessage& request,
                       size_t) {
      publishedModes[publishedService] = request.getRequestMode();
    });
  BOOST_REQUIRE(!user.RequestServiceTargeted(
    providerName, serviceName, RequestMessage(), 1000,
    [] (const ndn::Name&) {}, [] (const ResponseMessage&) {}).empty());
  BOOST_REQUIRE(!user.RequestServiceTargeted(
    providerName, unaffectedService, RequestMessage(), 1000,
    [] (const ndn::Name&) {}, [] (const ResponseMessage&) {}).empty());
  BOOST_CHECK_EQUAL(publishedModes[serviceName], tlv::TargetedBootstrapRequest);
  BOOST_CHECK_EQUAL(publishedModes[unaffectedService], tlv::TargetedRequest);
}

BOOST_AUTO_TEST_CASE(RevokedProviderCannotConsumeTargetedTokenOrExecuteHandler)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-revoked-provider",
                                   "tpm-memory:targeted-revoked-provider");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/targeted-revoked");
  const ndn::Name requesterName("/test/user/targeted-revoked");
  const ndn::Name serviceName("/UAV/Targeted/ProviderRevocation");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa/targeted-provider"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group/targeted-provider"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName, tlv::ProviderPermission,
                           providerName, serviceName));

  const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  PolicyStatusData current;
  current.setServiceName(serviceName);
  current.setControllerVersion(ControllerVersion{now, 1});
  current.setValidity(now - 1000, now + 60000);
  current.setPolicyDigest("sha256:" + std::string(64, '0'));
  current.setControllerCertificate(ndn::Name("/controller/targeted-provider"));
  BOOST_REQUIRE(provider.installControllerStatus(current));

  size_t handlerCalls = 0;
  provider.addTargetedService(
    serviceName,
    [&] (const RequestMessage&) {
      ++handlerCalls;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });
  provider.seedProtectedTargetedTokenForTest(requesterName, serviceName, "provider-token",
                                              {}, UINT64_MAX, current.getControllerVersion());

  auto invoke = [&] (const ndn::Name& requestId, const ControllerVersion& version) {
    auto request = makeRequestMessageWithUserToken("payload", "user-token");
    request.setRequestMode(tlv::TargetedRequest);
    request.setTargetProvider(providerName);
    request.setProviderToken("provider-token");
    request.setControllerVersion(version);
    return provider.handleDecryptedRequestByName(
      makeRequestNameV2(requesterName, serviceName, requestId), request);
  };

  const auto accepted = invoke(ndn::Name("/targeted-before-revoke"),
                               current.getControllerVersion());
  BOOST_REQUIRE(accepted.getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 1U);

  auto revoked = current;
  auto revokedVersion = current.getControllerVersion();
  ++revokedVersion.controllerEpoch;
  revoked.setControllerVersion(revokedVersion);
  RevocationTarget target;
  target.kind = RevocationKind::IDENTITY;
  target.targetIdentity = providerName;
  revoked.addRevocation(target);
  BOOST_REQUIRE(provider.installControllerStatus(revoked));

  const auto denied = invoke(ndn::Name("/targeted-after-revoke"), revokedVersion);
  BOOST_CHECK(!denied.getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 1U);

  // Reauthorization advances the ControllerVersion, but it must not erase
  // the Provider-side replay tombstone for the already consumed token.  A
  // fresh request carrying the old pair remains rejected and cannot execute
  // the handler a second time.
  auto reauthorized = current;
  auto reauthorizedVersion = current.getControllerVersion();
  reauthorizedVersion.controllerEpoch += 2;
  reauthorized.setControllerVersion(reauthorizedVersion);
  BOOST_REQUIRE(provider.installControllerStatus(reauthorized));
  const auto replayAfterReauthorization = invoke(
      ndn::Name("/targeted-after-reauthorize"), reauthorizedVersion);
  BOOST_CHECK(!replayAfterReauthorization.getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 1U);
}

BOOST_AUTO_TEST_CASE(ControllerVersionChangeEvictsOnlyAffectedProviderTargetedTokens)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-version-provider",
                                   "tpm-memory:targeted-version-provider");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/targeted-version");
  const ndn::Name requesterName("/test/user/targeted-version");
  const ndn::Name serviceName("/UAV/Targeted/ProviderVersioned");
  const ndn::Name unaffectedService("/UAV/Targeted/ProviderUnaffected");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa/targeted-version-provider"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group/targeted-version-provider"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  PermissionResponse permissions;
  permissions.setTargetIdentity(providerName.toUri());
  permissions.setPermissionKind(tlv::ProviderPermission);
  permissions.setPolicyEpoch(1);
  PermissionEntry affectedEntry;
  affectedEntry.setProviderName(providerName.toUri());
  affectedEntry.setServiceName(serviceName.toUri());
  affectedEntry.setVersion(1);
  permissions.addEntry(affectedEntry);
  PermissionEntry unaffectedEntry;
  unaffectedEntry.setProviderName(providerName.toUri());
  unaffectedEntry.setServiceName(unaffectedService.toUri());
  unaffectedEntry.setVersion(1);
  permissions.addEntry(unaffectedEntry);
  provider.applyPermissionResponse(permissions);

  const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  PolicyStatusData current;
  current.setServiceName(serviceName);
  current.setControllerVersion(ControllerVersion{now, 1});
  current.setValidity(now - 1000, now + 60000);
  current.setPolicyDigest("sha256:" + std::string(64, '0'));
  current.setControllerCertificate(ndn::Name("/controller/targeted-version-provider"));
  BOOST_REQUIRE(provider.installControllerStatus(current));

  PolicyStatusData unaffectedStatus = current;
  unaffectedStatus.setServiceName(unaffectedService);
  BOOST_REQUIRE(provider.installControllerStatus(unaffectedStatus));

  provider.addTargetedProviderTokenForTest(requesterName, serviceName,
                                           "provider-token-a", "user-token-a");
  provider.addTargetedProviderTokenForTest(requesterName, unaffectedService,
                                           "provider-token-b", "user-token-b");
  BOOST_CHECK(provider.hasTargetedProviderTokenForTest(
    requesterName, serviceName, "provider-token-a"));
  BOOST_CHECK(provider.hasTargetedProviderTokenForTest(
    requesterName, unaffectedService, "provider-token-b"));

  auto newer = current;
  newer.setControllerVersion(ControllerVersion{now, 2});
  BOOST_REQUIRE(provider.installControllerStatus(newer));

  BOOST_CHECK(!provider.hasTargetedProviderTokenForTest(
    requesterName, serviceName, "provider-token-a"));
  BOOST_CHECK(provider.hasTargetedProviderTokenForTest(
    requesterName, unaffectedService, "provider-token-b"));
}

BOOST_AUTO_TEST_CASE(TargetedPoolRefillsOnlyFromAdmittedCalls)
{
  // This case explicitly exercises the opt-in adaptive controller.  The
  // production default is fixed-size refill (256); keep the adaptive
  // contract isolated from the default-path tests below.
  ::setenv("NDNSF_TARGETED_TOKEN_ADAPTIVE", "1", 1);
  ::setenv("NDNSF_TARGETED_TOKEN_BATCH_SIZE", "16", 1);
  struct RestoreEnv {
    ~RestoreEnv()
    {
      ::unsetenv("NDNSF_TARGETED_TOKEN_ADAPTIVE");
      ::unsetenv("NDNSF_TARGETED_TOKEN_BATCH_SIZE");
    }
  } restoreEnv;

  ndn::security::KeyChain keyChain("pib-memory:targeted-user-refill",
                                   "tpm-memory:targeted-user-refill");
  ndn::DummyClientFace face(keyChain);
  auto userCert = makeRsaIdentity(keyChain, ndn::Name("/test/user/refill"));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa/refill"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group/refill"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));
  const ndn::Name providerName("/test/provider/refill");
  const ndn::Name serviceName("/Repo/Adaptive");
  user.applyPermissionResponse(
    makePermissionResponse(ndn::Name("/test/user/refill"),
                           tlv::UserPermission,
                           providerName,
                           serviceName));

  std::vector<RequestMessage> sent;
  user.setRequestPublisher([&] (const ndn::Name&, const ndn::Name&,
                                const std::vector<ndn::Name>&, const ndn::Name&,
                                const RequestMessage& message, size_t) { sent.push_back(message); });
  std::set<std::string> userTokens;
  std::set<std::string> spent;
  for (size_t i = 0; i <= 16; ++i) {
    const auto id = user.RequestServiceTargeted(providerName, serviceName, {}, 5000,
      [] (const ndn::Name&) {}, [] (const ResponseMessage&) {});
    BOOST_REQUIRE(!id.empty());
    BOOST_REQUIRE_EQUAL(sent.size(), i + 1);
    const auto& request = sent.back();
    BOOST_CHECK_EQUAL(request.getRequestMode(), i ? tlv::TargetedRequest :
                                                    tlv::TargetedBootstrapRequest);
    BOOST_CHECK(userTokens.insert(request.getUserToken()).second);
    BOOST_CHECK_EQUAL(request.getRequestCapabilities().getField("targeted.batch_hint"),
                      i ? "1" : "16");
    if (i) BOOST_CHECK(spent.insert(request.getProviderToken()).second);
    ResponseMessage response;
    response.setStatus(i == 0);
    response.setUserToken(request.getUserToken());
    response.setIssuer(123, 1);
    if (i == 0 || i == 16)
      response.setProviderTokenBatch(makeBatch(i ? 1 : 16));
    BOOST_REQUIRE(user.handleDecryptedResponse(id, providerName, response));
    BOOST_CHECK_EQUAL(user.getTargetedTokenPoolSizeForTest(providerName, serviceName),
                      i == 16 ? 1 : 16 - i);
  }
  BOOST_CHECK_EQUAL(sent.size(), 17);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0);
}

BOOST_AUTO_TEST_CASE(TargetedEmptyPoolAlwaysUsesIndependentBootstrap)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-user-coalesce",
                                   "tpm-memory:targeted-user-coalesce");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name userName("/test/user/coalesce");
  const ndn::Name providerName("/test/provider/coalesce");
  const ndn::Name serviceName("/Repo/Coalesce");
  auto userCert = makeRsaIdentity(keyChain, userName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa/coalesce"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group/coalesce"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));
  user.applyPermissionResponse(
    makePermissionResponse(userName,
                           tlv::UserPermission,
                           providerName,
                           serviceName));

  std::vector<size_t> publishedModes;
  user.setRequestPublisher(
    [&publishedModes] (const ndn::Name&,
                       const ndn::Name&,
                       const std::vector<ndn::Name>&,
                       const ndn::Name&,
                       const RequestMessage& requestMessage,
                       size_t) {
      publishedModes.push_back(requestMessage.getRequestMode());
    });

  const auto first = user.RequestServiceTargeted(
    providerName, serviceName, RequestMessage(), 5000,
    [] (const ndn::Name&) {}, [] (const ResponseMessage&) {});
  const auto second = user.RequestServiceTargeted(
    providerName, serviceName, RequestMessage(), 5000,
    [] (const ndn::Name&) {}, [] (const ResponseMessage&) {});
  BOOST_REQUIRE(!first.empty());
  BOOST_REQUIRE(!second.empty());
  BOOST_REQUIRE_EQUAL(publishedModes.size(), 2);
  BOOST_CHECK_EQUAL(publishedModes[0], tlv::TargetedBootstrapRequest);
  BOOST_CHECK_EQUAL(publishedModes[1], tlv::TargetedBootstrapRequest);
}

BOOST_AUTO_TEST_CASE(RequestServiceTargetedRequiresUserPermission)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-user-permission",
                                   "tpm-memory:targeted-user-permission");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name serviceName("/UAV/MAVLink/Execute");
  auto userCert = makeRsaIdentity(keyChain, requesterName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));

  bool published = false;
  user.setRequestPublisher(
    [&] (const ndn::Name&,
         const ndn::Name&,
         const std::vector<ndn::Name>&,
         const ndn::Name&,
         const RequestMessage&,
         size_t) {
      published = true;
    });

  RequestMessage request;
  auto requestId = user.RequestServiceTargeted(
    providerName,
    serviceName,
    request,
    1000,
    ServiceUser::TimeoutHandler([] (const ndn::Name&) {}),
    ServiceUser::ResponseHandler([] (const ResponseMessage&) {}));
  BOOST_CHECK(requestId.empty());
  BOOST_CHECK(!published);

  user.applyPermissionResponse(
    makePermissionResponse(requesterName,
                           tlv::UserPermission,
                           providerName,
                           serviceName));

  requestId = user.RequestServiceTargeted(
    providerName,
    serviceName,
    std::move(request),
    1000,
    ServiceUser::TimeoutHandler([] (const ndn::Name&) {}),
    ServiceUser::ResponseHandler([] (const ResponseMessage&) {}));
  BOOST_CHECK(!requestId.empty());
  BOOST_CHECK(published);
}

BOOST_AUTO_TEST_CASE(TargetedBootstrapCannotExecuteOrMintBeforeSelection)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-provider",
                                   "tpm-memory:targeted-provider");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name serviceName("/UAV/MAVLink/Execute");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  size_t handlerCalls = 0;
  provider.addTargetedService(
    serviceName,
    [&](const RequestMessage&) {
      ++handlerCalls;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });

  auto request = makeRequestMessageWithUserToken("arm", "user-token");
  request.setRequestMode(tlv::TargetedBootstrapRequest);
  request.setTargetProvider(providerName);

  const ndn::Name requestId("/targeted-bootstrap-1");
  const auto requestName = makeRequestNameV2(requesterName, serviceName, requestId);
  const auto response = provider.handleDecryptedRequestByName(requestName, request);
  BOOST_CHECK(!response.getStatus());
  BOOST_CHECK_NE(response.getErrorInfo().find("Selection"), std::string::npos);
  BOOST_CHECK_EQUAL(handlerCalls, 0);
  BOOST_CHECK(!response.getProviderTokenBatch());
  const auto staged = provider.stageBatchForTest(requesterName, serviceName, 256);
  BOOST_REQUIRE(staged.getProviderTokenBatch());
  BOOST_REQUIRE_EQUAL(staged.getProviderTokenBatch()->providerTokens.size(), 256);
  for (const auto& token : staged.getProviderTokenBatch()->providerTokens)
    BOOST_CHECK(!provider.hasTargetedProviderTokenForTest(requesterName, serviceName, token));
}

BOOST_AUTO_TEST_CASE(TargetedBootstrapUsesConfiguredBoundedTokenBatch)
{
  ::setenv("NDNSF_TARGETED_TOKEN_BATCH_SIZE", "3", 1);
  struct RestoreEnv {
    ~RestoreEnv()
    {
      ::unsetenv("NDNSF_TARGETED_TOKEN_BATCH_SIZE");
    }
  } restoreEnv;

  ndn::security::KeyChain keyChain("pib-memory:targeted-provider-config",
                                   "tpm-memory:targeted-provider-config");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/configured");
  const ndn::Name requesterName("/test/user/configured");
  const ndn::Name serviceName("/Repo/ObjectStore");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa-configured"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group-configured"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));
  provider.addTargetedService(
    serviceName,
    [](const RequestMessage&) {
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });

  {
    const auto staged = provider.stageBatchForTest(requesterName, serviceName, 256);
    BOOST_REQUIRE(staged.getProviderTokenBatch());
    BOOST_CHECK_EQUAL(staged.getProviderTokenBatch()->providerTokens.size(), 3);
    BOOST_CHECK(staged.getTokens().empty());
  }
}

BOOST_AUTO_TEST_CASE(TargetedBootstrapHonorsAdaptiveBatchHintWithinProviderBound)
{
  ::setenv("NDNSF_TARGETED_TOKEN_BATCH_SIZE", "32", 1);
  struct RestoreEnv {
    ~RestoreEnv()
    {
      ::unsetenv("NDNSF_TARGETED_TOKEN_BATCH_SIZE");
    }
  } restoreEnv;

  ndn::security::KeyChain keyChain("pib-memory:targeted-provider-hint",
                                   "tpm-memory:targeted-provider-hint");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/hint");
  const ndn::Name requesterName("/test/user/hint");
  const ndn::Name serviceName("/Repo/Adaptive");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa-hint"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group-hint"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));
  provider.addTargetedService(
    serviceName,
    [](const RequestMessage&) {
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });

  {
    const auto staged = provider.stageBatchForTest(requesterName, serviceName, 12);
    BOOST_REQUIRE(staged.getProviderTokenBatch());
    BOOST_CHECK_EQUAL(staged.getProviderTokenBatch()->providerTokens.size(), 12);
    BOOST_CHECK(staged.getTokens().empty());
  }
  {
    const auto staged = provider.stageBatchForTest(requesterName, serviceName, 9999);
    BOOST_REQUIRE(staged.getProviderTokenBatch());
    BOOST_CHECK_EQUAL(staged.getProviderTokenBatch()->providerTokens.size(), 32);
    BOOST_CHECK(staged.getTokens().empty());
  }
}

BOOST_AUTO_TEST_CASE(TargetedUserStoresFullAdvertised256TokenBatch)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-user-256",
                                   "tpm-memory:targeted-user-256");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name userName("/test/user/256");
  const ndn::Name providerName("/test/provider/256");
  const ndn::Name serviceName("/Repo/Batch256");
  auto userCert = makeRsaIdentity(keyChain, userName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa/256"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group/256"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));
  user.applyPermissionResponse(
    makePermissionResponse(userName,
                           tlv::UserPermission,
                           providerName,
                           serviceName));

  ResponseMessage response;
  response.setStatus(true);
  response.setUserToken("user-token-256");
  response.setIssuer(123, 1);
  response.setProviderTokenBatch(makeBatch(256));
  user.addTargetedPendingCallForTokenTest(ndn::Name("/bootstrap-256"),
                                          serviceName,
                                          providerName,
                                          "user-token-256");
  BOOST_REQUIRE(user.handleDecryptedResponse(ndn::Name("/bootstrap-256"),
                                             providerName,
                                             response));
  BOOST_CHECK_EQUAL(user.getTargetedTokenPoolSizeForTest(providerName, serviceName), 256);
}

BOOST_AUTO_TEST_CASE(TargetedServiceConsumesCachedTokenForFastPath)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-provider",
                                   "tpm-memory:targeted-provider");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name serviceName("/UAV/MAVLink/Execute");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  size_t handlerCalls = 0;
  provider.addTargetedService(
    serviceName,
    [&](const RequestMessage&) {
      ++handlerCalls;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });
  provider.seedProtectedTargetedTokenForTest(requesterName, serviceName, "provider-token",
                                              {}, UINT64_MAX, ControllerVersion{123456, 1});

  auto request = makeRequestMessageWithUserToken("arm", "user-token");
  request.setRequestMode(tlv::TargetedRequest);
  request.setTargetProvider(providerName);
  request.setControllerVersion(ControllerVersion{123456, 1});
  request.setProviderToken("provider-token");

  const ndn::Name requestId("/targeted-1");
  const auto requestName = makeRequestNameV2(requesterName, serviceName, requestId);
  const auto response = provider.handleDecryptedRequestByName(requestName, request);
  BOOST_CHECK(response.getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 1);
  BOOST_CHECK_EQUAL(response.getUserToken(), "user-token");

  const auto replayResponse =
    provider.handleDecryptedRequestByName(
      makeRequestNameV2(requesterName, serviceName, ndn::Name("/targeted-replay-token")),
      request);
  BOOST_CHECK(!replayResponse.getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 1);
}

BOOST_AUTO_TEST_CASE(NormalAndTargetedRegistrationsCoexistForSameService)
{
  auto setResponsePayload = [] (ResponseMessage& response, const std::string& value) {
    ndn::Buffer payload(reinterpret_cast<const uint8_t*>(value.data()), value.size());
    response.setPayload(payload, payload.size());
  };
  auto responsePayloadToString = [] (const ResponseMessage& response) {
    const auto payload = response.getPayload();
    return std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
  };

  ndn::security::KeyChain keyChain("pib-memory:targeted-provider-coexist",
                                   "tpm-memory:targeted-provider-coexist");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name serviceName("/Targeted/Telemetry/GetStatus");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  size_t normalCalls = 0;
  size_t targetedCalls = 0;
  provider.addService(
    serviceName,
    ServiceProvider::AckStrategyHandler{},
    [&](const RequestMessage&) {
      ++normalCalls;
      ResponseMessage response;
      response.setStatus(true);
      setResponsePayload(response, "normal");
      return response;
    });
  provider.addTargetedService(
    serviceName,
    [&](const RequestMessage&) {
      ++targetedCalls;
      ResponseMessage response;
      response.setStatus(true);
      setResponsePayload(response, "targeted");
      return response;
    });

  auto normalRequest = makeRequestMessageWithUserToken("get", "normal-user-token");
  const auto normalResponse = provider.handleDecryptedRequestByName(
    makeRequestNameV2(requesterName, serviceName, ndn::Name("/normal-coexist")),
    normalRequest);
  BOOST_REQUIRE(normalResponse.getStatus());
  BOOST_CHECK_EQUAL(normalCalls, 1);
  BOOST_CHECK_EQUAL(targetedCalls, 0);
  BOOST_CHECK_EQUAL(responsePayloadToString(normalResponse), "normal");

  auto bootstrapRequest = makeRequestMessageWithUserToken("get", "bootstrap-user-token");
  bootstrapRequest.setRequestMode(tlv::TargetedBootstrapRequest);
  bootstrapRequest.setTargetProvider(providerName);
  const auto bootstrapResponse = provider.handleDecryptedRequestByName(
    makeRequestNameV2(requesterName, serviceName, ndn::Name("/bootstrap-coexist")),
    bootstrapRequest);
  BOOST_CHECK(!bootstrapResponse.getStatus());
  BOOST_CHECK(!bootstrapResponse.getProviderTokenBatch());

  auto targetedRequest = makeRequestMessageWithUserToken("get", "fast-user-token");
  targetedRequest.setRequestMode(tlv::TargetedRequest);
  targetedRequest.setTargetProvider(providerName);
  targetedRequest.setControllerVersion(ControllerVersion{123456, 1});
  targetedRequest.setProviderToken("provider-token");
  provider.seedProtectedTargetedTokenForTest(requesterName, serviceName, "provider-token",
                                              {}, UINT64_MAX, ControllerVersion{123456, 1});
  const auto targetedResponse = provider.handleDecryptedRequestByName(
    makeRequestNameV2(requesterName, serviceName, ndn::Name("/targeted-coexist")),
    targetedRequest);
  BOOST_REQUIRE(targetedResponse.getStatus());
  BOOST_CHECK_EQUAL(normalCalls, 1);
  BOOST_CHECK_EQUAL(targetedCalls, 1);
  BOOST_CHECK_EQUAL(responsePayloadToString(targetedResponse), "targeted");
}

BOOST_AUTO_TEST_CASE(ExplicitNormalAndTargetedInvocationModeRegistersBothPaths)
{
  auto setResponsePayload = [] (ResponseMessage& response, const std::string& value) {
    ndn::Buffer payload(reinterpret_cast<const uint8_t*>(value.data()), value.size());
    response.setPayload(payload, payload.size());
  };
  auto responsePayloadToString = [] (const ResponseMessage& response) {
    const auto payload = response.getPayload();
    return std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
  };

  ndn::security::KeyChain keyChain("pib-memory:targeted-provider-explicit-mode",
                                   "tpm-memory:targeted-provider-explicit-mode");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name serviceName("/UAV/Telemetry/GetStatus");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  size_t calls = 0;
  provider.addService(
    serviceName,
    ServiceProvider::AckStrategyHandler{},
    ServiceProvider::SimpleRequestHandler(
      [&](const RequestMessage&) {
        ++calls;
        ResponseMessage response;
        response.setStatus(true);
        setResponsePayload(response, "telemetry");
        return response;
      }),
    ServiceProvider::ServiceInvocationMode::NormalAndTargeted);

  auto normalRequest = makeRequestMessageWithUserToken("get", "normal-user-token");
  const auto normalResponse = provider.handleDecryptedRequestByName(
    makeRequestNameV2(requesterName, serviceName, ndn::Name("/normal-explicit-mode")),
    normalRequest);
  BOOST_REQUIRE(normalResponse.getStatus());
  BOOST_CHECK_EQUAL(responsePayloadToString(normalResponse), "telemetry");
  BOOST_CHECK_EQUAL(calls, 1);

  auto bootstrapRequest = makeRequestMessageWithUserToken("get", "bootstrap-user-token");
  bootstrapRequest.setRequestMode(tlv::TargetedBootstrapRequest);
  bootstrapRequest.setTargetProvider(providerName);
  const auto bootstrapResponse = provider.handleDecryptedRequestByName(
    makeRequestNameV2(requesterName, serviceName, ndn::Name("/bootstrap-explicit-mode")),
    bootstrapRequest);
  BOOST_CHECK(!bootstrapResponse.getStatus());
  BOOST_CHECK(!bootstrapResponse.getProviderTokenBatch());

  auto targetedRequest = makeRequestMessageWithUserToken("get", "fast-user-token");
  targetedRequest.setRequestMode(tlv::TargetedRequest);
  targetedRequest.setTargetProvider(providerName);
  targetedRequest.setControllerVersion(ControllerVersion{123456, 1});
  targetedRequest.setProviderToken("provider-token");
  provider.seedProtectedTargetedTokenForTest(requesterName, serviceName, "provider-token",
                                              {}, UINT64_MAX, ControllerVersion{123456, 1});
  const auto targetedResponse = provider.handleDecryptedRequestByName(
    makeRequestNameV2(requesterName, serviceName, ndn::Name("/targeted-explicit-mode")),
    targetedRequest);
  BOOST_REQUIRE(targetedResponse.getStatus());
  BOOST_CHECK_EQUAL(responsePayloadToString(targetedResponse), "telemetry");
  BOOST_CHECK_EQUAL(calls, 2);
}

BOOST_AUTO_TEST_CASE(TargetedProviderRequiresPermissionAndUserToken)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-provider-permission",
                                   "tpm-memory:targeted-provider-permission");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name serviceName("/UAV/MAVLink/Execute");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));

  size_t handlerCalls = 0;
  provider.addTargetedService(
    serviceName,
    [&](const RequestMessage&) {
      ++handlerCalls;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });

  auto request = makeRequestMessageWithUserToken("arm", "user-token");
  request.setRequestMode(tlv::TargetedRequest);
  request.setTargetProvider(providerName);
  request.setProviderToken("provider-token");
  const auto requestName =
    makeRequestNameV2(requesterName, serviceName, ndn::Name("/targeted-no-provider-permission"));

  auto response = provider.handleDecryptedRequestByName(requestName, request);
  BOOST_CHECK(!response.getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 0);

  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  auto tokenlessRequest = makeRequestMessageWithUserToken("arm", "");
  tokenlessRequest.setRequestMode(tlv::TargetedRequest);
  tokenlessRequest.setTargetProvider(providerName);
  response = provider.handleDecryptedRequestByName(requestName, tokenlessRequest);
  BOOST_CHECK(!response.getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 0);

  auto missingProviderTokenRequest =
    makeRequestMessageWithUserToken("arm", "user-token");
  missingProviderTokenRequest.setRequestMode(tlv::TargetedRequest);
  missingProviderTokenRequest.setTargetProvider(providerName);
  response = provider.handleDecryptedRequestByName(requestName,
                                                   missingProviderTokenRequest);
  BOOST_CHECK(!response.getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 0);
}

BOOST_AUTO_TEST_CASE(TargetedUserAcceptsOnlyExpectedProviderAndUserToken)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-user-response",
                                   "tpm-memory:targeted-user-response");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name otherProviderName("/test/provider/drone-b");
  const ndn::Name serviceName("/UAV/MAVLink/Execute");
  const ndn::Name requestId("/targeted-user-response");
  auto userCert = makeRsaIdentity(keyChain, requesterName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));
  user.applyPermissionResponse(
    makePermissionResponse(requesterName,
                           tlv::UserPermission,
                           providerName,
                           serviceName));
  user.addTargetedPendingCallForTokenTest(requestId,
                                          serviceName,
                                          providerName,
                                          "user-token");

  ResponseMessage wrongTokenResponse;
  wrongTokenResponse.setStatus(true);
  wrongTokenResponse.setUserToken("wrong-user-token");
  BOOST_CHECK(!user.handleDecryptedResponse(requestId, providerName, wrongTokenResponse));

  ResponseMessage wrongProviderResponse;
  wrongProviderResponse.setStatus(true);
  wrongProviderResponse.setUserToken("user-token");
  BOOST_CHECK(!user.handleDecryptedResponse(requestId, otherProviderName, wrongProviderResponse));

  bool callbackCalled = false;
  user.setPendingResponseHandlerForTest(
    requestId,
    [&](const ResponseMessage& response) {
      callbackCalled = true;
      BOOST_CHECK(response.getStatus());
      BOOST_CHECK_EQUAL(response.getUserToken(), "user-token");
    });

  ResponseMessage goodResponse;
  goodResponse.setStatus(true);
  goodResponse.setUserToken("user-token");
  BOOST_CHECK(user.handleDecryptedResponse(requestId, providerName, goodResponse));
  BOOST_CHECK(callbackCalled);
}

BOOST_AUTO_TEST_CASE(TargetedRequestRequiresTargetedProviderService)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-reject-normal-service",
                                   "tpm-memory:targeted-reject-normal-service");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name serviceName("/UAV/MAVLink/Execute");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  bool handlerCalled = false;
  provider.addService(
    serviceName,
    ServiceProvider::AckStrategyHandler{},
    [&](const RequestMessage&) {
      handlerCalled = true;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });

  auto request = makeRequestMessageWithUserToken("arm", "user-token");
  request.setRequestMode(tlv::TargetedRequest);
  request.setTargetProvider(providerName);
  request.setProviderToken("provider-token");

  const auto response = provider.handleDecryptedRequestByName(
    makeRequestNameV2(requesterName, serviceName, ndn::Name("/targeted-normal-service")),
    request);
  BOOST_CHECK(!response.getStatus());
  BOOST_CHECK(!handlerCalled);
}

BOOST_AUTO_TEST_CASE(NormalRequestDoesNotExecuteTargetedOnlyService)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-reject-normal-request",
                                   "tpm-memory:targeted-reject-normal-request");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name serviceName("/UAV/MAVLink/Execute");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  bool handlerCalled = false;
  provider.addTargetedService(
    serviceName,
    [&](const RequestMessage&) {
      handlerCalled = true;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });

  const auto request = makeRequestMessageWithUserToken("arm", "user-token");
  const auto response = provider.handleDecryptedRequestByName(
    makeRequestNameV2(requesterName, serviceName, ndn::Name("/normal-targeted-service")),
    request);
  BOOST_CHECK(!response.getStatus());
  BOOST_CHECK(!handlerCalled);
}

BOOST_AUTO_TEST_CASE(TargetedRequestForOtherProviderDoesNotExecute)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-wrong-provider",
                                   "tpm-memory:targeted-wrong-provider");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name serviceName("/UAV/MAVLink/Execute");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  bool handlerCalled = false;
  provider.addTargetedService(
    serviceName,
    [&](const RequestMessage&) {
      handlerCalled = true;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });

  auto request = makeRequestMessageWithUserToken("arm", "user-token");
  request.setRequestMode(tlv::TargetedRequest);
  request.setTargetProvider(ndn::Name("/test/provider/drone-b"));
  request.setProviderToken("provider-token");

  const auto response = provider.handleDecryptedRequestByName(
    makeRequestNameV2(requesterName, serviceName, ndn::Name("/wrong-provider")),
    request);
  BOOST_CHECK(!response.getStatus());
  BOOST_CHECK(!handlerCalled);
}

BOOST_AUTO_TEST_CASE(ReplayedTargetedRuntimeRequestExecutesOnce)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-replay",
                                   "tpm-memory:targeted-replay");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/drone-a");
  const ndn::Name requesterName("/test/user/gs");
  const ndn::Name serviceName("/UAV/MAVLink/Execute");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  size_t handlerCalls = 0;
  provider.addTargetedService(
    serviceName,
    [&](const RequestMessage&) {
      ++handlerCalls;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });

  auto request = makeRequestMessageWithUserToken("arm", "replay-user-token");
  request.setRequestMode(tlv::TargetedRequest);
  request.setTargetProvider(providerName);
  request.setControllerVersion(ControllerVersion{123456, 1});
  request.setProviderToken("provider-token");
  provider.seedProtectedTargetedTokenForTest(requesterName, serviceName, "provider-token",
                                              {}, UINT64_MAX, ControllerVersion{123456, 1});
  const auto block = request.WireEncode();
  const ndn::Buffer encoded(block.data(), block.size());
  const ndn::Name requestId("/targeted-replay");

  provider.deliverDecodedRequestForTest(requesterName,
                                                serviceName,
                                                requestId,
                                                encoded);
  provider.deliverDecodedRequestForTest(requesterName,
                                                serviceName,
                                                requestId,
                                                encoded);

  face.processEvents(ndn::time::milliseconds(10));
  BOOST_CHECK_EQUAL(handlerCalls, 1);
}

BOOST_AUTO_TEST_CASE(TargetedTokenFailuresNeverInvokeRegisteredHandler)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-token-negative",
                                   "tpm-memory:targeted-token-negative");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/test/provider/token-negative");
  const ndn::Name requesterName("/test/user/token-negative");
  const ndn::Name serviceName("/Token/Negative");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa-token-negative"));
  LocalServiceProvider provider(face,
                                ndn::Name("/test/group-token-negative"),
                                providerCert,
                                aaCert,
                                fixedTrustSchemaForTest(keyChain));
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  size_t handlerCalls = 0;
  provider.addService(
    serviceName,
    ServiceProvider::AckStrategyHandler{},
    ServiceProvider::SimpleRequestHandler([&](const RequestMessage&) {
      ++handlerCalls;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    }),
    ServiceProvider::ServiceInvocationMode::NormalAndTargeted);

  auto invoke = [&](const std::string& requestSuffix,
                    const std::string& userToken,
                    const std::string& providerToken) {
    auto request = makeRequestMessageWithUserToken("payload", userToken);
    request.setRequestMode(tlv::TargetedRequest);
    request.setTargetProvider(providerName);
    request.setControllerVersion(ControllerVersion{123456, 1});
    request.setProviderToken(providerToken);
    return provider.handleDecryptedRequestByName(
      makeRequestNameV2(requesterName, serviceName, ndn::Name(requestSuffix)), request);
  };

  BOOST_CHECK(!invoke("/missing-user", "", "provider-token").getStatus());
  BOOST_CHECK(!invoke("/missing-provider", "user-token", "").getStatus());
  BOOST_CHECK(!invoke("/unknown-provider", "user-token", "unknown-token").getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 0);

  provider.seedProtectedTargetedTokenForTest(requesterName, serviceName, "provider-token",
                                              {}, UINT64_MAX, ControllerVersion{123456, 1});
  BOOST_CHECK(!invoke("/empty-user", "", "provider-token").getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 0);

  // The synchronous compatibility entry must not bypass protected input
  // handling merely because a valid token is present. Rejection
  // must leave that token available for the ordinary invocation below.
  for (unsigned variant = 0; variant < 3; ++variant) {
    auto protectedRequest = makeRequestMessageWithUserToken("payload", "expected-user-token");
    protectedRequest.setRequestMode(tlv::TargetedRequest);
    protectedRequest.setTargetProvider(providerName);
    protectedRequest.setProviderToken("provider-token");
    protectedRequest.setControllerVersion({123456, 1});
    RequestCapabilities caps;
    if (variant != 1) caps.setField("RequestScopedConfidentialityV1", "required");
    if (variant != 0) caps.setField(detail::TARGETED_KEY_ENVELOPE_FIELD, "00");
    protectedRequest.setRequestCapabilities(caps);
    const auto rejected = provider.handleDecryptedRequestByName(
      makeRequestNameV2(requesterName, serviceName,
        ndn::Name("/protected-compat-reject").appendNumber(variant)), protectedRequest);
    BOOST_CHECK(!rejected.getStatus());
    BOOST_CHECK_EQUAL(handlerCalls, 0);
    BOOST_CHECK(provider.hasTargetedProviderTokenForTest(requesterName, serviceName, "provider-token"));
  }

  const auto accepted = invoke("/accepted", "expected-user-token", "provider-token");
  BOOST_CHECK(accepted.getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 1);
  BOOST_CHECK(!invoke("/consumed-replay", "expected-user-token", "provider-token").getStatus());
  BOOST_CHECK_EQUAL(handlerCalls, 1);
}

BOOST_AUTO_TEST_CASE(ProtectedTargetedTokenConsumptionChecksLifetimeAndRegistration)
{
  ndn::security::KeyChain keyChain("pib-memory:protected-token", "tpm-memory:protected-token");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/provider/protected"), requester("/user/protected"), service("/probe");
  auto certificate = makeRsaIdentity(keyChain, providerName);
  auto aa = makeRsaIdentity(keyChain, ndn::Name("/aa/protected"));
  LocalServiceProvider provider(face, ndn::Name("/group/protected"), certificate, aa,
                                fixedTrustSchemaForTest(keyChain));
  auto handler = [] (const ndn::Name&, const ndn::Name&, const ndn::Name&,
                    const ndn::Name&, const RequestMessage&, ServiceProvider::AsyncTargetedCompletion) {};
  auto registration = provider.addScopedTargetedService(service, handler);
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count());
  const ControllerVersion version{123456, 1};
  RequestMessage request;
  request.setRequestMode(tlv::TargetedRequest);
  request.setTargetProvider(providerName);
  request.setUserToken("user-token");
  request.setControllerVersion(version);
  RequestCapabilities caps;
  caps.setField("RequestScopedConfidentialityV1", "required");
  caps.setField(detail::TARGETED_KEY_ENVELOPE_FIELD, "00");
  request.setRequestCapabilities(caps);
  auto seed = [&] (const std::string& token, uint64_t expiry) {
    provider.seedProtectedTargetedTokenForTest(requester, service, token, "user-token", expiry, version);
    request.setProviderToken(token);
  };
  auto consume = [&] { return provider.consumeProtectedTargetedTokenForTest(requester, service, request); };
  // Isolate the production consume primitive. The eligible ledger is seeded;
  // real mint/crypto/dispatch are covered by the production-ingress fixture.
  seed("expired", now - 1);
  BOOST_CHECK(!consume());
  BOOST_CHECK(provider.hasTargetedProviderTokenForTest(requester, service, "expired"));
  seed("live", now + 60000);
  request.setControllerVersion(ControllerVersion{123456, 2});
  BOOST_CHECK(!consume());
  request.setControllerVersion(version);
  request.setUserToken("");
  BOOST_CHECK(!consume());
  request.setUserToken(makeOneTimeToken());
  BOOST_CHECK(!provider.consumeProtectedTargetedTokenForTest(requester, service, request, false));
  provider.setUseTokens(false);
  BOOST_CHECK(!consume());
  provider.setUseTokens(true);
  BOOST_CHECK(consume());
  BOOST_CHECK(!consume());
  provider.addTargetedProviderTokenForTest(requester, service, "legacy", "user-token");
  request.setProviderToken("legacy");
  BOOST_CHECK(!consume());
  BOOST_CHECK(provider.hasTargetedProviderTokenForTest(requester, service, "legacy"));
  seed("concurrent", now + 60000);
  std::atomic<unsigned> winners{0};
  std::vector<std::thread> contenders;
  for (int i = 0; i < 8; ++i) {
    contenders.emplace_back([&] {
      if (consume()) ++winners;
    });
  }
  for (auto& thread : contenders)
    thread.join();
  BOOST_CHECK_EQUAL(winners.load(), 1U);
  seed("old-registration", now + 60000);
  registration.close();
  auto successor = provider.addScopedTargetedService(service, handler);
  BOOST_CHECK(!consume());
}

BOOST_AUTO_TEST_CASE(TargetedDeadlineStartsBeforePublicationReturns)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-deadline-publish",
                                   "tpm-memory:targeted-deadline-publish");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/test/user/deadline-publish");
  const ndn::Name providerName("/test/provider/deadline-publish");
  const ndn::Name serviceName("/Inference/TargetedDeadline");
  auto userCert = makeRsaIdentity(keyChain, requesterName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa-deadline-publish"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group-deadline-publish"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));
  user.applyPermissionResponse(
    makePermissionResponse(requesterName,
                           tlv::UserPermission,
                           providerName,
                           serviceName));
  user.addTargetedTokenPairForTest(providerName,
                                   serviceName,
                                   "provider-token-deadline",
                                   "user-token-deadline");

  user.setRequestPublisher(
    [] (const ndn::Name&,
        const ndn::Name&,
        const std::vector<ndn::Name>&,
        const ndn::Name&,
        const RequestMessage&,
        size_t) {
      throw std::runtime_error("injected targeted publication failure");
    });

  size_t timeoutCallbacks = 0;
  size_t responseCallbacks = 0;
  RequestMessage request;
  BOOST_CHECK_THROW(
    user.RequestServiceTargeted(
      providerName,
      serviceName,
      std::move(request),
      20,
      [&] (const ndn::Name&) { ++timeoutCallbacks; },
      [&] (const ResponseMessage&) { ++responseCallbacks; }),
    std::runtime_error);

  face.processEvents(ndn::time::milliseconds(40));
  BOOST_CHECK_EQUAL(timeoutCallbacks, 1);
  BOOST_CHECK_EQUAL(responseCallbacks, 0);
}

BOOST_AUTO_TEST_CASE(TargetedDeadlineIncludesAdmissionQueueDelay)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-deadline-admission",
                                   "tpm-memory:targeted-deadline-admission");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/test/user/deadline-admission");
  const ndn::Name providerName("/test/provider/deadline-admission");
  const ndn::Name serviceName("/Inference/TargetedAdmissionDeadline");
  auto userCert = makeRsaIdentity(keyChain, requesterName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa-deadline-admission"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group-deadline-admission"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));
  user.applyPermissionResponse(
    makePermissionResponse(requesterName,
                           tlv::UserPermission,
                           providerName,
                           serviceName));

  ServiceUser::AdaptiveAdmissionOptions options;
  options.enabled = true;
  options.minWindow = 1;
  options.maxWindow = 1;
  options.initialWindow = 1;
  options.hardInflightLimit = 1;
  options.softQueueLimit = 2;
  options.hardQueueLimit = 2;
  user.setAdaptiveAdmissionControl(options);

  size_t published = 0;
  user.setRequestPublisher(
    [&] (const ndn::Name&,
         const ndn::Name&,
         const std::vector<ndn::Name>&,
         const ndn::Name&,
         const RequestMessage&,
         size_t) {
      ++published;
    });

  user.addTargetedTokenPairForTest(providerName, serviceName,
                                   "provider-token-admission-1",
                                   "user-token-admission-1");
  user.addTargetedTokenPairForTest(providerName, serviceName,
                                   "provider-token-admission-2",
                                   "user-token-admission-2");
  size_t firstTimeouts = 0;
  size_t queuedTimeouts = 0;
  const auto first = user.RequestServiceTargeted(
    providerName, serviceName, RequestMessage(), 1000,
    [&] (const ndn::Name&) { ++firstTimeouts; },
    [] (const ResponseMessage&) {});
  const auto queued = user.RequestServiceTargeted(
    providerName, serviceName, RequestMessage(), 20,
    [&] (const ndn::Name&) { ++queuedTimeouts; },
    [] (const ResponseMessage&) {});

  BOOST_REQUIRE(!first.empty());
  BOOST_REQUIRE(!queued.empty());
  BOOST_CHECK_EQUAL(published, 1);
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionQueueDepth(), 1);
  face.processEvents(ndn::time::milliseconds(40));
  BOOST_CHECK_EQUAL(queuedTimeouts, 1);
  BOOST_CHECK_EQUAL(firstTimeouts, 0);
  BOOST_CHECK(!user.hasPendingCall(queued));
  BOOST_CHECK(user.hasPendingCall(first));
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionQueueDepth(), 0);
  BOOST_CHECK_EQUAL(published, 1);
}

BOOST_AUTO_TEST_CASE(TargetedResponseAndTimeoutHaveExactlyOneTerminalCallback)
{
  ndn::security::KeyChain keyChain("pib-memory:targeted-deadline-race",
                                   "tpm-memory:targeted-deadline-race");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/test/user/deadline-race");
  const ndn::Name providerName("/test/provider/deadline-race");
  const ndn::Name serviceName("/Inference/TargetedRace");
  auto userCert = makeRsaIdentity(keyChain, requesterName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/test/aa-deadline-race"));
  LocalServiceUser user(face,
                        ndn::Name("/test/group-deadline-race"),
                        userCert,
                        aaCert,
                        fixedTrustSchemaForTest(keyChain));
  user.applyPermissionResponse(
    makePermissionResponse(requesterName,
                           tlv::UserPermission,
                           providerName,
                           serviceName));
  std::string sentToken;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&, const ndn::Name&,
         const RequestMessage& request, size_t) { sentToken = request.getUserToken(); });

  size_t timeoutCallbacks = 0;
  size_t responseCallbacks = 0;
  user.addTargetedTokenPairForTest(providerName,
                                   serviceName,
                                   "provider-token-response-first",
                                   "user-token-response-first");
  const auto responseFirstId = user.RequestServiceTargeted(
    providerName,
    serviceName,
    RequestMessage(),
    30,
    [&] (const ndn::Name&) { ++timeoutCallbacks; },
    [&] (const ResponseMessage&) { ++responseCallbacks; });
  BOOST_REQUIRE(!responseFirstId.empty());

  ResponseMessage responseFirst;
  responseFirst.setStatus(true);
  responseFirst.setUserToken(sentToken);
  BOOST_CHECK(user.handleDecryptedResponse(responseFirstId,
                                           providerName,
                                           responseFirst));
  BOOST_CHECK(!user.handleDecryptedResponse(responseFirstId,
                                            providerName,
                                            responseFirst));
  face.processEvents(ndn::time::milliseconds(50));
  BOOST_CHECK_EQUAL(responseCallbacks, 1);
  BOOST_CHECK_EQUAL(timeoutCallbacks, 0);
  BOOST_CHECK(!user.hasPendingCall(responseFirstId));

  user.addTargetedTokenPairForTest(providerName,
                                   serviceName,
                                   "provider-token-timeout-first",
                                   "user-token-timeout-first");
  const auto timeoutFirstId = user.RequestServiceTargeted(
    providerName,
    serviceName,
    RequestMessage(),
    20,
    [&] (const ndn::Name&) { ++timeoutCallbacks; },
    [&] (const ResponseMessage&) { ++responseCallbacks; });
  BOOST_REQUIRE(!timeoutFirstId.empty());
  face.processEvents(ndn::time::milliseconds(40));
  BOOST_CHECK_EQUAL(timeoutCallbacks, 1);
  BOOST_CHECK_EQUAL(responseCallbacks, 1);
  BOOST_CHECK(!user.hasPendingCall(timeoutFirstId));

  ResponseMessage timeoutFirst;
  timeoutFirst.setStatus(true);
  timeoutFirst.setUserToken(sentToken);
  BOOST_CHECK(!user.handleDecryptedResponse(timeoutFirstId,
                                            providerName,
                                            timeoutFirst));
  BOOST_CHECK_EQUAL(timeoutCallbacks, 1);
  BOOST_CHECK_EQUAL(responseCallbacks, 1);
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::test
