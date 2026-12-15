#include "tests/boost-test.hpp"
#include "tests/fixtures/test-resource-paths.hpp"
#include "ndn-service-framework/common.hpp"

#include <boost/asio/post.hpp>
#include <boost/asio/local/stream_protocol.hpp>

#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/security/validity-period.hpp>
#include <ndn-cxx/util/dummy-client-face.hpp>
#include <ndn-cxx/util/io.hpp>
#include <ndn-cxx/util/scope.hpp>
#include <ndn-cxx/util/sha256.hpp>
#include <ndn-cxx/util/time-custom-clock.hpp>
#include <ndn-cxx/util/time-unit-test-clock.hpp>

#include <chrono>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace ndn_service_framework::test {
namespace {

class IsolatedPib
{
public:
  IsolatedPib()
  {
    if (const char* old = std::getenv("NDN_CLIENT_PIB")) m_previousPib = old;
    if (const char* old = std::getenv("NDN_CLIENT_TPM")) m_previousTpm = old;
    auto pattern = (std::filesystem::temp_directory_path() /
                    "ndnsf-message-trust-XXXXXX").string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    const char* directory = ::mkdtemp(buffer.data());
    if (directory == nullptr) throw std::runtime_error("cannot make trust test directory");
    m_directory = directory;
    const auto pib = "pib-sqlite3:" + (m_directory / "pib").string();
    const auto tpm = "tpm-file:" + (m_directory / "tpm").string();
    if (::setenv("NDN_CLIENT_PIB", pib.c_str(), 1) != 0 ||
        ::setenv("NDN_CLIENT_TPM", tpm.c_str(), 1) != 0) {
      restore();
      std::filesystem::remove_all(m_directory);
      throw std::runtime_error("cannot isolate trust test keychain");
    }
  }

  ~IsolatedPib()
  {
    restore();
    std::error_code ignored;
    std::filesystem::remove_all(m_directory, ignored);
  }

  const std::filesystem::path& directory() const { return m_directory; }

private:
  void restore() const
  {
    if (m_previousPib) ::setenv("NDN_CLIENT_PIB", m_previousPib->c_str(), 1);
    else ::unsetenv("NDN_CLIENT_PIB");
    if (m_previousTpm) ::setenv("NDN_CLIENT_TPM", m_previousTpm->c_str(), 1);
    else ::unsetenv("NDN_CLIENT_TPM");
  }

  std::filesystem::path m_directory;
  std::optional<std::string> m_previousPib;
  std::optional<std::string> m_previousTpm;
};

struct Chain
{
  ndn::security::Certificate root;
  ndn::security::Certificate ca;
  ndn::security::Certificate actor;
};

class ScopedSystemClock
{
public:
  ScopedSystemClock()
    : clock(std::make_shared<ndn::time::UnitTestSystemClock>())
  {
    const auto now = ndn::time::system_clock::now().time_since_epoch();
    clock->setNow(ndn::time::duration_cast<ndn::time::nanoseconds>(now));
    ndn::time::setCustomClocks(nullptr, clock);
  }

  ~ScopedSystemClock() { ndn::time::setCustomClocks(); }

  std::shared_ptr<ndn::time::UnitTestSystemClock> clock;
};

constexpr const char* ROOT = "/trust-fixture";
constexpr const char* CA = "/trust-fixture/ca";
constexpr const char* ACTOR = "/trust-fixture/ca/actor";

Chain
makeChain(ndn::KeyChain& keys,
          const std::optional<ndn::security::ValidityPeriod>& actorValidity = std::nullopt,
          const std::optional<ndn::security::ValidityPeriod>& caValidity = std::nullopt,
          const std::optional<ndn::security::ValidityPeriod>& rootValidity = std::nullopt)
{
  const auto root = keys.createIdentity(ndn::Name(ROOT), ndn::RsaKeyParams(2048));
  const auto ca = keys.createIdentity(ndn::Name(CA), ndn::RsaKeyParams(2048));
  const auto actor = keys.createIdentity(ndn::Name(ACTOR), ndn::RsaKeyParams(2048));
  auto rootCert = root.getDefaultKey().getDefaultCertificate();
  if (rootValidity) {
    ndn::security::MakeCertificateOptions rootOptions;
    rootOptions.validity = rootValidity;
    rootOptions.issuerId = ndn::name::Component("pinned");
    rootCert = keys.makeCertificate(root.getDefaultKey(),
      ndn::security::signingByIdentity(root.getName()), rootOptions);
    keys.addCertificate(root.getDefaultKey(), rootCert);
    keys.setDefaultCertificate(root.getDefaultKey(), rootCert);
  }
  ndn::security::MakeCertificateOptions caOptions;
  caOptions.validity = caValidity;
  caOptions.issuerId = ndn::name::Component("root-issued");
  const auto caCert = keys.makeCertificate(ca.getDefaultKey(),
    ndn::security::signingByCertificate(rootCert), caOptions);
  keys.addCertificate(ca.getDefaultKey(), caCert);
  keys.setDefaultCertificate(ca.getDefaultKey(), caCert);
  ndn::security::MakeCertificateOptions options;
  options.validity = actorValidity;
  options.issuerId = ndn::name::Component("ca-issued");
  const auto actorCert = keys.makeCertificate(actor.getDefaultKey(),
    ndn::security::signingByCertificate(caCert), options);
  keys.addCertificate(actor.getDefaultKey(), actorCert);
  keys.setDefaultCertificate(actor.getDefaultKey(), actorCert);
  return {rootCert, caCert, actorCert};
}

std::filesystem::path
writeSchema(const IsolatedPib& isolation, const ndn::security::Certificate& root)
{
  const auto rootPath = isolation.directory() / "root.cert";
  const auto schemaPath = isolation.directory() / "trust.conf";
  ndn::io::save(root, rootPath.string());
  std::ofstream schema(schemaPath);
  schema << R"SCHEMA(rule
{
  id "certificate chain"
  for data
  filter { type name regex ^<>+<KEY|8=KEY><><><>$ }
  checker
  {
    type customized
    sig-type rsa-sha256
    key-locator
    {
      type name
      hyper-relation
      {
        k-regex ^(<>*)<KEY|8=KEY><>{1,3}$
        k-expand \\1
        h-relation is-prefix-of
        p-regex ^(<>*)$
        p-expand \\1
      }
    }
  }
}
rule
{
  id "application data"
  for data
  filter { type name
    regex ^<trust-fixture|8=trust-fixture><ca|8=ca><actor|8=actor><NDNSF|8=NDNSF><>*$ }
  checker
  {
    type customized
    sig-type rsa-sha256
    key-locator
    {
      type name
      regex "^<trust-fixture|8=trust-fixture><ca|8=ca><actor|8=actor><KEY|8=KEY><>{1,3}$"
    }
  }
}
trust-anchor { type file file-name ")SCHEMA" << rootPath.string() << R"SCHEMA(" }
)SCHEMA";
  schema.close();
  if (!schema) throw std::runtime_error("cannot write trust test schema");
  return schemaPath;
}

ndn::Data
makeData(ndn::KeyChain& keys, const ndn::security::Certificate& actor,
         const ndn::Name& name = ndn::Name(ACTOR).append("NDNSF").append("STATUS"))
{
  ndn::Data data(name);
  data.setContent("trust-chain-payload");
  keys.sign(data, ndn::security::signingByCertificate(actor));
  return data;
}

struct ValidationResult
{
  size_t success = 0;
  size_t failure = 0;
  size_t certificateInterests = 0;
};

template<typename Validator>
ValidationResult
validate(ndn::DummyClientFace& face, Validator& validator, const ndn::Data& data,
         const std::vector<ndn::security::Certificate>& certificates)
{
  ValidationResult result;
  size_t offered = face.sentInterests.size();
  validator.validate(data,
    [&](const ndn::Data&) { ++result.success; },
    [&](const ndn::Data&, const ndn::security::ValidationError& error) {
      ++result.failure;
      BOOST_TEST_MESSAGE("Validation rejected: " << error);
    });
  for (int attempt = 0; attempt < 250 && result.success + result.failure == 0; ++attempt) {
    face.processEvents(ndn::time::milliseconds(2));
    while (offered < face.sentInterests.size()) {
      const auto interest = face.sentInterests[offered++];
      for (const auto& cert : certificates) {
        if (interest.matchesData(cert)) {
          ++result.certificateInterests;
          face.receive(cert);
          break;
        }
      }
    }
  }
  BOOST_REQUIRE_MESSAGE(result.success + result.failure == 1,
                        "ordinary Data validation did not terminate");
  return result;
}

struct Fixture
{
  static IsolatedPib&
  getIsolation()
  {
    // ndn-cxx pins the default PIB/TPM locators on their first use in a process.
    static IsolatedPib isolation;
    return isolation;
  }

  Fixture()
  {
    clearIdentities();
  }

  ~Fixture()
  {
    clearIdentities();
  }

  void
  clearIdentities()
  {
    for (const auto* name : {ACTOR, CA, ROOT}) {
      try {
        keys.deleteIdentity(keys.getPib().getIdentity(ndn::Name(name)));
      }
      catch (const ndn::security::pib::Pib::Error&) {
        // The first fixture has no identities to remove.
      }
    }
  }

  IsolatedPib& isolation = getIsolation();
  ndn::KeyChain keys;
  boost::asio::io_context io;
  ndn::DummyClientFace face{io, keys};
};

} // namespace

BOOST_AUTO_TEST_SUITE(MessageValidatorFixedRoot)

BOOST_AUTO_TEST_CASE(ResourceInspectionSharesFixedAnchorPathsAndOptionalSignerPolicy)
{
  Fixture fixture;
  const auto chain = makeChain(fixture.keys);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  std::ofstream(schema, std::ios::app) <<
    "trust-anchor { type file file-name root.cert }\n";
  const auto resources = enumerateTrustSchemaResources(schema.string());
  BOOST_REQUIRE_EQUAL(resources.size(), 3U);
  BOOST_CHECK_EQUAL(resources[0].path, schema.string());
  BOOST_CHECK(resources[0].required);
  BOOST_CHECK_EQUAL(resources[1].path, (schema.parent_path() / "root.cert").string());
  BOOST_CHECK(resources[1].required);
  BOOST_CHECK_EQUAL(resources[2].path, schema.string() + ".producer-signers");
  BOOST_CHECK(!resources[2].required);
  BOOST_CHECK(!std::filesystem::exists(resources[2].path));
  BOOST_CHECK_NO_THROW(MessageValidator(schema.string(), std::nullopt, &fixture.face));
  std::ofstream(resources[2].path) <<
    "producer-signer { producer /delegated signer /trust-fixture/ca/actor }\n";
  const auto withPolicy = enumerateTrustSchemaResources(schema.string());
  BOOST_REQUIRE_EQUAL(withPolicy.size(), resources.size());
  BOOST_CHECK_EQUAL(withPolicy[2].path, resources[2].path);
  BOOST_CHECK(!withPolicy[2].required);
  BOOST_CHECK_NO_THROW(MessageValidator(schema.string(), std::nullopt, &fixture.face));
  std::filesystem::remove(resources[1].path);
  BOOST_CHECK_EQUAL(enumerateTrustSchemaResources(schema.string()).size(), 3U);
  BOOST_CHECK_THROW(MessageValidator(schema.string(), std::nullopt, &fixture.face),
                    std::exception);
}

BOOST_AUTO_TEST_CASE(ResourceInspectionRejectsUnsupportedMalformedAndOversizedSchemas)
{
  Fixture fixture;
  const auto schema = fixture.isolation.directory() / "inspection.conf";
  BOOST_CHECK_THROW(enumerateTrustSchemaResources(schema.string()), std::exception);
  for (const auto* input : {"trust-anchor {", "rule { id no-anchor }",
       "trust-anchor { type any }", "trust-anchor { type dir dir ./ }",
       "trust-anchor { type file }",
       "trust-anchor { type file file-name root.cert refresh 1s }",
       "trust-anchor { type base64 }"}) {
    std::ofstream(schema, std::ios::trunc) << input;
    BOOST_CHECK_THROW(enumerateTrustSchemaResources(schema.string()), std::exception);
  }
  std::ofstream(schema, std::ios::trunc) << "trust-anchor { type base64 base64-string AA== }";
  BOOST_CHECK_EQUAL(enumerateTrustSchemaResources(schema.string()).size(), 2U);
  std::ofstream(schema, std::ios::trunc) <<
    std::string(MAX_TRUST_SCHEMA_INSPECTION_BYTES + 1, ' ');
  BOOST_CHECK_THROW(enumerateTrustSchemaResources(schema.string()), std::exception);
  {
    std::ofstream output(schema, std::ios::trunc);
    for (size_t i = 0; i < MAX_TRUST_SCHEMA_RESOURCES; ++i)
      output << "trust-anchor { type file file-name cert-" << i << " }\n";
  }
  BOOST_CHECK_THROW(enumerateTrustSchemaResources(schema.string()), std::exception);
}

BOOST_AUTO_TEST_CASE(SvsGroupAcceptsRootSignedActorsButRejectsOtherRoles)
{
  Fixture fixture;
  auto& keys = fixture.keys;
  const auto root = keys.createIdentity(ndn::Name("/example/hello"), ndn::RsaKeyParams(2048));
  const auto user = keys.createIdentity(ndn::Name("/example/hello/user"), ndn::RsaKeyParams(2048));
  const auto provider = keys.createIdentity(ndn::Name("/example/hello/provider/A"),
                                            ndn::RsaKeyParams(2048));
  const auto other = keys.createIdentity(ndn::Name("/example/hello/other"),
                                         ndn::RsaKeyParams(2048));
  const auto rootCert = root.getDefaultKey().getDefaultCertificate();
  const auto signActor = [&](const ndn::security::pib::Identity& identity) {
    auto cert = keys.makeCertificate(identity.getDefaultKey(),
                                    ndn::security::signingByCertificate(rootCert));
    keys.addCertificate(identity.getDefaultKey(), cert);
    keys.setDefaultCertificate(identity.getDefaultKey(), cert);
    return cert;
  };
  const auto userCert = signActor(user);
  const auto providerCert = signActor(provider);
  const auto otherCert = signActor(other);

  const auto schema = fixture.isolation.directory() / "svs-trust.conf";
  // The tracked fixture is byte-identical to the example schema, so the case reads its input from the
  // fixture root (which an installed run also delivers) instead of from the source tree.
  std::filesystem::copy_file(
    ndnsf::test::testFixturePath("native-process-trust-schema.conf"), schema);
  ndn::io::save(rootCert, (fixture.isolation.directory() / "root.cert").string());
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  const auto makeGroupData = [&](const ndn::security::Certificate& cert) {
    ndn::Data data("/example/hello/group/v=3");
    data.setContent("sync");
    keys.sign(data, ndn::security::signingByCertificate(cert));
    return data;
  };
  BOOST_CHECK_EQUAL(validate(fixture.face, *validator, makeGroupData(userCert),
                             {userCert, rootCert}).success, 1U);
  BOOST_CHECK_EQUAL(validate(fixture.face, *validator, makeGroupData(providerCert),
                             {providerCert, rootCert}).success, 1U);
  const auto rejected = validate(fixture.face, *validator, makeGroupData(otherCert),
                                 {otherCert, rootCert});
  BOOST_CHECK_EQUAL(rejected.success, 0U);
  BOOST_CHECK_EQUAL(rejected.failure, 1U);

  // A group signer cannot sign another actor's Input or use a group component
  // to escape the producer check on NDNSF runtime Data.
  for (const auto* name : {"/example/hello/provider/A/NDNSF-DI/input/request",
                           "/example/hello/provider/A/NDNSF/group",
                           "/example/hello/group/NDNSF/RESPONSE"}) {
    BOOST_CHECK_EQUAL(validate(fixture.face, *validator, makeData(keys, userCert, ndn::Name(name)),
                               {userCert, rootCert}).failure, 1U);
  }
  const auto input = makeData(keys, userCert,
                              ndn::Name("/example/hello/user/NDNSF-DI/input/request"));
  BOOST_CHECK_EQUAL(validate(fixture.face, *validator, input, {userCert, rootCert}).success, 1U);
}

BOOST_AUTO_TEST_CASE(ValidChainAndRepeatedDataUseTheConfiguredRoot)
{
  Fixture fixture;
  const auto chain = makeChain(fixture.keys);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  const auto packet = makeData(fixture.keys, chain.actor);
  for (int i = 0; i < 2; ++i) {
    const auto result = validate(fixture.face, *validator, packet,
                                 {chain.actor, chain.ca, chain.root});
    BOOST_CHECK_EQUAL(result.success, 1U);
    BOOST_CHECK_EQUAL(result.failure, 0U);
  }
}

BOOST_AUTO_TEST_CASE(ManifestProofBindsOriginalPacketsAndCurrentTrust)
{
  ScopedSystemClock testClock;
  Fixture fixture;
  const auto now = ndn::time::system_clock::now();
  const ndn::security::ValidityPeriod caPeriod(now - ndn::time::hours(1),
                                              now + ndn::time::hours(1));
  const auto chain = makeChain(fixture.keys, std::nullopt, caPeriod);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt, &fixture.face);
  const SegmentManifestScope baseScope{
    ndn::Name(ACTOR), ndn::Name(ACTOR).append("NDNSF").append("TP").appendVersion(1)};
  const ndn::Buffer app{9, 8, 7};
  const auto signer = ndn::security::signingByCertificate(chain.actor);

  auto validateRoot = [&] (const ndn::Data& packet, const SegmentManifestScope& expected) {
    using Result = std::optional<ValidatedManifestRoot>;
    auto result = std::make_shared<std::optional<Result>>();
    validator->validateManifestRoot(packet, expected,
      [result] (Result root) { result->emplace(std::move(root)); });
    for (int i = 0; i < 100 && !result->has_value(); ++i) {
      fixture.face.processEvents(ndn::time::milliseconds(2));
    }
    BOOST_REQUIRE_MESSAGE(result->has_value(), "manifest validation did not terminate");
    return std::move(result->value());
  };

  std::vector<SegmentManifestVerifier> proofs;
  for (const uint32_t count : {2U, 128U, 129U}) {
    auto scope = baseScope;
    scope.objectPrefix.appendNumber(count);
    const SegmentManifestLimits limits{4096, 1024 * 1024, count};
    std::vector<ndn::ConstBufferPtr> sources;
    sources.push_back(std::make_shared<const ndn::Buffer>(ndn::Buffer(8400)));
    for (uint32_t i = 1; i < count; ++i) {
      sources.push_back(std::make_shared<const ndn::Buffer>(ndn::Buffer{static_cast<uint8_t>(i)}));
    }
    const auto publication = ManifestPublication::prepare(
      fixture.keys, signer, scope, limits, sources, app, ndn::time::milliseconds(4000));
    const auto& packets = publication.packets();
    for (const auto& packet : packets) {
      const auto& wire = packet.wireEncode();
      BOOST_CHECK_LE(wire.getBuffer()->capacity(), 2 * wire.size());
    }
    const auto root = validateRoot(packets.front(), scope);
    BOOST_REQUIRE(root);
    auto wrongProducer = scope;
    wrongProducer.producer.append("NDNSF");
    BOOST_CHECK(!validateRoot(packets.front(), wrongProducer));
    auto differentBinding = scope;
    differentBinding.bindingDigest[0] = 1;
    BOOST_CHECK_THROW(SegmentManifestVerifier(*root, differentBinding, limits),
                      std::invalid_argument);
    auto extraByte = packets.front();
    const auto originalContent = extraByte.getContent().value_bytes();
    ndn::Buffer modified(originalContent.begin(), originalContent.end());
    modified.push_back(0);
    extraByte.setContent(modified);
    fixture.keys.sign(extraByte, signer);
    const auto malformed = validateRoot(extraByte, scope);
    BOOST_REQUIRE(malformed);
    BOOST_CHECK_THROW(SegmentManifestVerifier(*malformed, scope, limits), std::invalid_argument);

    auto& proof = proofs.emplace_back(*root, scope, limits);
    BOOST_CHECK_EQUAL(proof.sourceCount(), count);
    BOOST_CHECK_EQUAL(proof.pageCount(), count <= 128 ? 0U : 2U);
    BOOST_CHECK_EQUAL_COLLECTIONS(proof.applicationManifest().begin(),
                                  proof.applicationManifest().end(), app.begin(), app.end());
    const auto& first = packets[1 + proof.pageCount()];
    ndn::Data original(scope.sourceName(0));
    original.setFinalBlock(ndn::name::Component::fromSegment(count - 1));
    original.setFreshnessPeriod(ndn::time::milliseconds(4000)).setContent(sources.front());
    fixture.keys.sign(original, ndn::security::signingWithSha256());
    BOOST_CHECK(original.wireEncode() == first.wireEncode());
    BOOST_CHECK(original.getFullName() == first.getFullName());
    if (proof.pageCount() != 0) {
      BOOST_CHECK(!proof.matchesSource(0, first));
      proof.acceptPage(1, packets[2]);
      BOOST_CHECK(!proof.matchesSource(0, first));
      BOOST_CHECK(proof.matchesSource(count - 1, packets.back()));
      BOOST_CHECK_THROW(proof.acceptPage(0, packets[2]), std::invalid_argument);
      proof.acceptPage(0, packets[1]);
      BOOST_CHECK_THROW(proof.acceptPage(0, packets[1]), std::invalid_argument);
    }
    for (uint32_t i = 0; i < count; ++i) {
      const auto& packet = packets[1 + proof.pageCount() + i];
      const auto digest = ndn::util::Sha256::computeDigest(
        ndn::span<const uint8_t>(packet.wireEncode().begin(), packet.wireEncode().size()));
      const auto explicitName = ndn::Name(scope.sourceName(i)).appendImplicitSha256Digest(digest);
      BOOST_CHECK(proof.sourceFullName(i) == explicitName);
      BOOST_CHECK(proof.matchesSource(i, packet));
    }
    auto changed = first;
    changed.setFreshnessPeriod(ndn::time::milliseconds(4001));
    fixture.keys.sign(changed, ndn::security::signingWithSha256());
    BOOST_CHECK(!proof.matchesSource(0, changed));
    auto digestRoot = packets.front();
    fixture.keys.sign(digestRoot, ndn::security::signingWithSha256());
    BOOST_CHECK(!validateRoot(digestRoot, scope));
    const SegmentManifestLimits tooSmall{4096, 2, count};
    BOOST_CHECK_THROW(SegmentManifestVerifier(*root, scope, tooSmall), std::invalid_argument);
  }

  validator->getConfiguredValidatorForSegmentFetcher().load(schema.string());
  BOOST_CHECK(!proofs.front().isCurrent());
  const SegmentManifestLimits limits{4096, 8192, 2};
  const std::vector<ndn::ConstBufferPtr> sources(2, std::make_shared<const ndn::Buffer>(ndn::Buffer{0}));
  const auto publication = ManifestPublication::prepare(
    fixture.keys, signer, baseScope, limits, sources, app, ndn::time::milliseconds(4000));
  const auto& wireBlock = publication.packets().front().wireEncode();
  const std::vector<uint8_t> wire(wireBlock.begin(), wireBlock.end());
  auto waiting = std::async(std::launch::async, [&] {
    return validator->validateManifestRootUntil(wire, baseScope,
      std::chrono::steady_clock::now() + std::chrono::seconds(1));
  });
  for (int attempt = 0; attempt < 250 &&
       waiting.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready; ++attempt) {
    fixture.face.processEvents(ndn::time::milliseconds(2));
  }
  auto refreshed = waiting.get();
  BOOST_REQUIRE(refreshed);
  auto trailing = wire;
  trailing.push_back(0);
  BOOST_CHECK(!validator->validateManifestRootUntil(trailing, baseScope,
    std::chrono::steady_clock::now() + std::chrono::seconds(1)));
  SegmentManifestVerifier proof(*refreshed, baseScope, limits);
  BOOST_CHECK(proof.matchesSource(0, publication.packets()[1]));
  testClock.clock->setNow(ndn::time::duration_cast<ndn::time::nanoseconds>(
    (now + ndn::time::hours(2)).time_since_epoch()));
  BOOST_CHECK(!proof.isCurrent());
  BOOST_CHECK(!proof.matchesSource(0, publication.packets()[1]));
}

BOOST_AUTO_TEST_CASE(PreservedManifestKeepsProducerPacketsUnchanged)
{
  ScopedSystemClock testClock;
  Fixture fixture;
  const auto now = ndn::time::system_clock::now();
  const ndn::security::ValidityPeriod caPeriod(now - ndn::time::hours(1),
                                              now + ndn::time::hours(1));
  const auto chain = makeChain(fixture.keys, std::nullopt, caPeriod);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt, &fixture.face);
  const SegmentManifestScope scope{
    ndn::Name(ACTOR), ndn::Name(ACTOR).append("NDNSF").append("model").append("canonical")};
  const ndn::Buffer app{4, 5, 6};
  const auto signer = ndn::security::signingByCertificate(chain.actor);
  const auto validateRoot = [&] (const ndn::Data& packet) {
    using Result = std::optional<ValidatedManifestRoot>;
    auto result = std::make_shared<std::optional<Result>>();
    validator->validateManifestRoot(packet, scope,
      [result] (Result root) { result->emplace(std::move(root)); });
    for (int i = 0; i < 100 && !result->has_value(); ++i)
      fixture.face.processEvents(ndn::time::milliseconds(2));
    BOOST_REQUIRE_MESSAGE(result->has_value(), "preserved manifest root did not validate");
    BOOST_REQUIRE(result->value().has_value());
    return std::move(*result->value());
  };

  // Two Producer packets with their own semantic names and certificate signatures.
  // A preserved manifest must not rename them, re-sign them or change their bytes.
  std::vector<ndn::Data> sources;
  for (std::uint32_t index = 0; index < 3; ++index) {
    ndn::Data packet(ndn::Name(scope.objectPrefix).append("part").appendNumber(index));
    packet.setFreshnessPeriod(ndn::time::milliseconds(4000))
      .setContent(ndn::Buffer{static_cast<uint8_t>(index), 0x5a});
    fixture.keys.sign(packet, signer);
    sources.push_back(packet);
  }
  const SegmentManifestLimits limits{4096, 1024 * 1024, 3};
  const auto publication = ManifestPublication::preserve(fixture.keys, signer, scope, limits,
    sources, app, ndn::time::milliseconds(4000));
  BOOST_CHECK(publication.preservesOriginalPackets());
  const auto& packets = publication.packets();
  // root, no pages (3 <= 128), then the three unchanged producer packets.
  BOOST_REQUIRE_EQUAL(packets.size(), 4U);
  for (std::size_t index = 0; index < sources.size(); ++index) {
    BOOST_CHECK(packets[1 + index].wireEncode() == sources[index].wireEncode());
    BOOST_CHECK(packets[1 + index].getName() == sources[index].getName());
    // Still the Producer's certificate signature, not a replacement digest.
    BOOST_CHECK(packets[1 + index].getSignatureType() != ndn::tlv::DigestSha256);
  }

  const auto root = validateRoot(packets.front());
  SegmentManifestVerifier proof(root, scope, limits);
  BOOST_CHECK(proof.preservesOriginalPackets());
  BOOST_CHECK_EQUAL(proof.sourceCount(), sources.size());
  BOOST_CHECK_EQUAL(proof.pageCount(), 0U);
  BOOST_CHECK_EQUAL_COLLECTIONS(proof.applicationManifest().begin(),
                                proof.applicationManifest().end(), app.begin(), app.end());
  for (std::uint32_t index = 0; index < sources.size(); ++index) {
    BOOST_CHECK(proof.matchesSource(index, packets[1 + index]));
    // The recorded full name is the Producer's name plus the wire digest.
    BOOST_CHECK(proof.sourceFullName(index) == packets[1 + index].getFullName());
    BOOST_CHECK_EQUAL(proof.sourceWireSize(index), packets[1 + index].wireEncode().size());
    // A packet the Producer did not publish under that name is not accepted.
    auto renamed = packets[1 + index];
    renamed.setName(ndn::Name(scope.objectPrefix).append("part").appendNumber(index + 10));
    BOOST_CHECK(!proof.matchesSource(index, renamed));
  }
  // Content changed under the same name is rejected by the digest.
  auto tampered = packets[1];
  tampered.setContent(ndn::Buffer{0xff});
  BOOST_CHECK(!proof.matchesSource(0, tampered));
  // A paged V2 root indexes pages rather than including the sources' names.
  const auto pagedCount = SegmentManifestVerifier::SOURCE_PACKETS_PER_PAGE + 1;
  std::vector<ndn::Data> pagedSources;
  for (uint32_t i = 0; i < pagedCount; ++i) {
    ndn::Data source(ndn::Name(scope.producer).appendNumber(i));
    source.setContent(ndn::Buffer{0x5a});
    fixture.keys.sign(source, signer);
    pagedSources.push_back(std::move(source));
  }
  const SegmentManifestLimits pagedLimits{4096, 1024 * 1024, pagedCount};
  const auto paged = ManifestPublication::preserve(fixture.keys, signer, scope,
    pagedLimits, pagedSources, app, ndn::time::milliseconds(4000));
  SegmentManifestVerifier pagedProof(validateRoot(paged.packets().front()), scope, pagedLimits);
  BOOST_REQUIRE_EQUAL(pagedProof.pageCount(), 3U);
  for (uint32_t page = 0; page < pagedProof.pageCount(); ++page)
    pagedProof.acceptPage(page, paged.packets()[1 + page]);
  for (uint32_t i = 0; i < pagedCount; ++i) {
    BOOST_CHECK(pagedProof.matchesSource(i, pagedSources[i]));
    BOOST_CHECK(pagedProof.sourceFullName(i) == pagedSources[i].getFullName());
  }

  // A preserved manifest is still a version-distinct wire: a version 1 verifier must
  // not accept its root.
  const SegmentManifestScope otherScope{ndn::Name(ACTOR),
    ndn::Name(ACTOR).append("NDNSF").append("model").append("canonical").appendNumber(2)};
  BOOST_CHECK_THROW(SegmentManifestVerifier(root, otherScope, limits), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(FaceOwnedCachedValidationRetainsSecurityAndGeneralDeferral)
{
  Fixture fixture;
  const auto chain = makeChain(fixture.keys);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  auto valid = makeData(fixture.keys, chain.actor);
  const auto warmed = validate(fixture.face, *validator, valid,
                               {chain.actor, chain.ca, chain.root});
  BOOST_REQUIRE_EQUAL(warmed.success, 1U);
  const auto interestsBefore = fixture.face.sentInterests.size();
  auto tampered = valid;
  tampered.setContent("changed-after-signing");
  auto wrongNamespace = makeData(fixture.keys, chain.actor, ndn::Name("/foreign/NDNSF/STATUS"));
  auto packets = std::make_shared<std::vector<ndn::Data>>(
    std::initializer_list<ndn::Data>{valid, tampered, wrongNamespace});
  struct ProbeState
  {
    std::size_t success = 0;
    std::size_t failure = 0;
    std::size_t inlineCallbacks = 0;
    std::size_t generalSuccess = 0;
    std::size_t generalFailure = 0;
    bool faceOwned = false;
    bool generalDeferred = false;
    bool returned = false;
  };
  auto state = std::make_shared<ProbeState>();
  boost::asio::post(fixture.io,
    [state, validator, packets, executor = fixture.io.get_executor()] {
      state->faceOwned = executor.running_in_this_thread();
      for (const auto& packet : *packets) {
        const auto before = state->success + state->failure;
        validator->validateDataOnFace(packet,
          [state] (const ndn::Data&) { ++state->success; },
          [state] (const ndn::Data&, const ndn::security::ValidationError&) {
            ++state->failure;
          });
        state->inlineCallbacks += state->success + state->failure - before;
      }
      validator->validate(packets->front(),
        [state] (const ndn::Data&) { ++state->generalSuccess; },
        [state] (const ndn::Data&, const ndn::security::ValidationError&) {
          ++state->generalFailure;
        });
      state->generalDeferred = state->generalSuccess + state->generalFailure == 0;
      state->returned = true;
    });
  for (int attempt = 0; attempt < 250 &&
       (!state->returned || state->generalSuccess + state->generalFailure == 0); ++attempt) {
    fixture.face.processEvents(ndn::time::milliseconds(2));
  }
  BOOST_REQUIRE(state->returned);
  BOOST_CHECK(state->faceOwned);
  BOOST_CHECK_EQUAL(state->inlineCallbacks, 3U);
  BOOST_CHECK_EQUAL(state->success, 1U);
  BOOST_CHECK_EQUAL(state->failure, 2U);
  BOOST_CHECK(state->generalDeferred);
  BOOST_CHECK_EQUAL(state->generalSuccess, 1U);
  BOOST_CHECK_EQUAL(state->generalFailure, 0U);
  BOOST_CHECK_EQUAL(fixture.face.sentInterests.size(), interestsBefore);
}

BOOST_AUTO_TEST_CASE(CertificateHierarchyRejectsSigningAnAncestor)
{
  Fixture fixture;
  const auto chain = makeChain(fixture.keys);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  const auto ca = fixture.keys.getPib().getIdentity(ndn::Name(CA));
  ndn::security::MakeCertificateOptions options;
  options.issuerId = ndn::name::Component("child-issued");
  const auto invalidCa = fixture.keys.makeCertificate(ca.getDefaultKey(),
    ndn::security::signingByCertificate(chain.actor), options);
  const auto result = validate(fixture.face, *validator, invalidCa,
                               {chain.actor, chain.ca, chain.root});
  BOOST_CHECK_EQUAL(result.success, 0U);
  BOOST_CHECK_EQUAL(result.failure, 1U);
}

BOOST_AUTO_TEST_CASE(UnknownRootInLocalPibIsRejected)
{
  Fixture fixture;
  ndn::KeyChain pinned("pib-memory:pinned-trust-root", "tpm-memory:pinned-trust-root");
  const auto trusted = makeChain(pinned);
  const auto foreign = makeChain(fixture.keys);
  const auto schema = writeSchema(fixture.isolation, trusted.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  const auto result = validate(fixture.face, *validator,
                               makeData(fixture.keys, foreign.actor),
                               {foreign.actor, foreign.ca, foreign.root});
  BOOST_CHECK_EQUAL(result.success, 0U);
  BOOST_CHECK_EQUAL(result.failure, 1U);
}

BOOST_AUTO_TEST_CASE(ExpiredAndFutureActorCertificatesInLocalPibAreRejected)
{
  for (bool future : {false, true}) {
    Fixture fixture;
    const auto now = ndn::time::system_clock::now();
    const auto period = future
      ? ndn::security::ValidityPeriod(now + ndn::time::hours(1),
                                      now + ndn::time::hours(2))
      : ndn::security::ValidityPeriod(now - ndn::time::hours(2),
                                      now - ndn::time::hours(1));
    const auto chain = makeChain(fixture.keys, period);
    const auto schema = writeSchema(fixture.isolation, chain.root);
    auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                       &fixture.face);
    const auto result = validate(fixture.face, *validator,
                                 makeData(fixture.keys, chain.actor),
                                 {chain.actor, chain.ca, chain.root});
    BOOST_CHECK_EQUAL(result.success, 0U);
    BOOST_CHECK_EQUAL(result.failure, 1U);
  }
}

BOOST_AUTO_TEST_CASE(ExpiredIntermediateCertificateInLocalPibIsRejected)
{
  Fixture fixture;
  const auto now = ndn::time::system_clock::now();
  const ndn::security::ValidityPeriod expired(now - ndn::time::hours(2),
                                               now - ndn::time::hours(1));
  const auto chain = makeChain(fixture.keys, std::nullopt, expired);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  const auto result = validate(fixture.face, *validator,
                               makeData(fixture.keys, chain.actor),
                               {chain.actor, chain.ca, chain.root});
  BOOST_CHECK_EQUAL(result.success, 0U);
  BOOST_CHECK_EQUAL(result.failure, 1U);
}

BOOST_AUTO_TEST_CASE(CachedDataStopsValidatingAfterIntermediateExpires)
{
  ScopedSystemClock testClock;
  Fixture fixture;
  const auto now = ndn::time::system_clock::now();
  const ndn::security::ValidityPeriod caPeriod(now - ndn::time::hours(1),
                                                now + ndn::time::hours(1));
  const auto chain = makeChain(fixture.keys, std::nullopt, caPeriod);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  const auto packet = makeData(fixture.keys, chain.actor);
  const std::vector<ndn::security::Certificate> certificates{
    chain.actor, chain.ca, chain.root};
  const auto first = validate(fixture.face, *validator, packet, certificates);
  BOOST_CHECK_EQUAL(first.success, 1U);
  BOOST_CHECK_EQUAL(first.failure, 0U);

  testClock.clock->setNow(ndn::time::duration_cast<ndn::time::nanoseconds>(
    (now + ndn::time::hours(2)).time_since_epoch()));
  BOOST_CHECK(chain.actor.getValidityPeriod().isValid());
  BOOST_CHECK(!chain.ca.getValidityPeriod().isValid());
  const auto afterExpiry = validate(fixture.face, *validator, packet, certificates);
  BOOST_CHECK_EQUAL(afterExpiry.success, 0U);
  BOOST_CHECK_EQUAL(afterExpiry.failure, 1U);
}

BOOST_AUTO_TEST_CASE(CachedDataStopsValidatingAfterRootExpires)
{
  ScopedSystemClock testClock;
  Fixture fixture;
  const auto now = ndn::time::system_clock::now();
  const ndn::security::ValidityPeriod rootPeriod(now - ndn::time::hours(1),
                                                  now + ndn::time::hours(1));
  const auto chain = makeChain(fixture.keys, std::nullopt, std::nullopt, rootPeriod);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  const auto packet = makeData(fixture.keys, chain.actor);
  const std::vector<ndn::security::Certificate> certificates{
    chain.actor, chain.ca, chain.root};
  const auto first = validate(fixture.face, *validator, packet, certificates);
  BOOST_CHECK_EQUAL(first.success, 1U);
  BOOST_CHECK_EQUAL(first.failure, 0U);

  testClock.clock->setNow(ndn::time::duration_cast<ndn::time::nanoseconds>(
    (now + ndn::time::hours(2)).time_since_epoch()));
  BOOST_CHECK(chain.actor.getValidityPeriod().isValid());
  BOOST_CHECK(chain.ca.getValidityPeriod().isValid());
  BOOST_CHECK(!chain.root.getValidityPeriod().isValid());
  const auto afterExpiry = validate(fixture.face, *validator, packet, certificates);
  BOOST_CHECK_EQUAL(afterExpiry.success, 0U);
  BOOST_CHECK_EQUAL(afterExpiry.failure, 1U);
}

BOOST_AUTO_TEST_CASE(PinnedRootValidityStillRejectsClockRollback)
{
  ScopedSystemClock testClock;
  Fixture fixture;
  const auto now = ndn::time::system_clock::now();
  const ndn::security::ValidityPeriod broad(now - ndn::time::hours(24),
                                           now + ndn::time::hours(24));
  const ndn::security::ValidityPeriod narrow(now - ndn::time::hours(1),
                                            now + ndn::time::hours(1));
  const auto chain = makeChain(fixture.keys, broad, broad, narrow);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  const auto packet = makeData(fixture.keys, chain.actor);
  const std::vector<ndn::security::Certificate> certificates{chain.actor, chain.ca, chain.root};
  BOOST_CHECK_EQUAL(validate(fixture.face, *validator, packet, certificates).success, 1U);
  testClock.clock->setNow(ndn::time::duration_cast<ndn::time::nanoseconds>(
    (now - ndn::time::hours(2)).time_since_epoch()));
  BOOST_REQUIRE(chain.actor.isValid());
  BOOST_REQUIRE(chain.ca.isValid());
  BOOST_REQUIRE(!chain.root.isValid());
  const auto rejected = validate(fixture.face, *validator, packet, certificates);
  BOOST_CHECK_EQUAL(rejected.success, 0U);
  BOOST_CHECK_EQUAL(rejected.failure, 1U);
}

BOOST_AUTO_TEST_CASE(ExplicitReloadReplacesPinnedRootValidity)
{
  ScopedSystemClock testClock;
  Fixture fixture;
  const auto now = ndn::time::system_clock::now();
  const ndn::security::ValidityPeriod broad(now - ndn::time::hours(24),
                                           now + ndn::time::hours(24));
  const auto chain = makeChain(fixture.keys, broad, broad,
    ndn::security::ValidityPeriod(now - ndn::time::hours(1), now + ndn::time::hours(1)));
  const auto schema = writeSchema(fixture.isolation, chain.root);
  TrustSchemaValidator validator(fixture.face);
  validator.load(schema.string());
  const auto packet = makeData(fixture.keys, chain.actor);
  const std::vector<ndn::security::Certificate> certificates{chain.actor, chain.ca, chain.root};
  BOOST_CHECK_EQUAL(validate(fixture.face, validator, packet, certificates).success, 1U);
  testClock.clock->setNow(ndn::time::duration_cast<ndn::time::nanoseconds>(
    (now + ndn::time::hours(2)).time_since_epoch()));
  const auto replacement = makeChain(fixture.keys, broad, broad, broad);
  writeSchema(fixture.isolation, replacement.root);
  const auto renewedPacket = makeData(fixture.keys, replacement.actor);
  const std::vector<ndn::security::Certificate> renewedCertificates{
    replacement.actor, replacement.ca, replacement.root};
  // Replacing the file cannot silently replace the already pinned anchor.
  BOOST_CHECK_EQUAL(validate(fixture.face, validator, packet, certificates).failure, 1U);
  validator.load(schema.string());
  const auto accepted = validate(fixture.face, validator, renewedPacket, renewedCertificates);
  BOOST_CHECK_EQUAL(accepted.success, 1U);
  BOOST_CHECK_EQUAL(accepted.failure, 0U);
}

BOOST_AUTO_TEST_CASE(WrongApplicationNamespaceAndAlteredSignatureAreRejected)
{
  Fixture fixture;
  const auto chain = makeChain(fixture.keys);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  const auto wrongName = makeData(fixture.keys, chain.actor,
                                  ndn::Name(ACTOR).append("private").append("STATUS"));
  auto result = validate(fixture.face, *validator, wrongName,
                         {chain.actor, chain.ca, chain.root});
  BOOST_CHECK_EQUAL(result.success, 0U);
  BOOST_CHECK_EQUAL(result.failure, 1U);

  auto altered = makeData(fixture.keys, chain.actor);
  const auto signature = altered.getSignatureValue();
  ndn::Buffer bytes(signature.value(), signature.value() + signature.value_size());
  BOOST_REQUIRE(!bytes.empty());
  bytes[0] ^= 1;
  altered.setSignatureValue(ndn::span<const uint8_t>(bytes.data(), bytes.size()));
  result = validate(fixture.face, *validator, altered,
                    {chain.actor, chain.ca, chain.root});
  BOOST_CHECK_EQUAL(result.success, 0U);
  BOOST_CHECK_EQUAL(result.failure, 1U);
}

BOOST_AUTO_TEST_CASE(NetworkCertificateRetrievalCompletesTheChain)
{
  Fixture fixture;
  ndn::KeyChain remote("pib-memory:remote-trust-chain", "tpm-memory:remote-trust-chain");
  const auto chain = makeChain(remote);
  const auto schema = writeSchema(fixture.isolation, chain.root);
  auto validator = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                     &fixture.face);
  const auto result = validate(fixture.face, *validator, makeData(remote, chain.actor),
                               {chain.actor, chain.ca, chain.root});
  BOOST_CHECK_EQUAL(result.success, 1U);
  BOOST_CHECK_EQUAL(result.failure, 0U);
  BOOST_CHECK_GE(result.certificateInterests, 2U);
}

BOOST_AUTO_TEST_CASE(PermissiveAnchorAndExpiredRootFailAtStartup)
{
  Fixture fixture;
  const auto anyPath = fixture.isolation.directory() / "any.conf";
  {
    std::ofstream any(anyPath);
    any << "rule { id all for data checker { type hierarchical sig-type rsa-sha256 } }\n"
           "trust-anchor { type any }\n";
  }
  BOOST_CHECK_THROW(std::make_shared<MessageValidator>(anyPath.string(), std::nullopt,
                                                       &fixture.face), std::exception);

  const auto root = fixture.keys.createIdentity(ndn::Name(ROOT), ndn::RsaKeyParams(2048));
  ndn::security::MakeCertificateOptions options;
  const auto now = ndn::time::system_clock::now();
  options.validity = ndn::security::ValidityPeriod(now - ndn::time::hours(2),
                                                   now - ndn::time::hours(1));
  const auto expired = fixture.keys.makeCertificate(root.getDefaultKey(),
    ndn::security::signingByIdentity(root.getName()), options);
  const auto schema = writeSchema(fixture.isolation, expired);
  BOOST_CHECK_THROW(std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                       &fixture.face), std::exception);
}

BOOST_AUTO_TEST_CASE(CompiledTrustSchemaFastPathPreservesAllSecurityChecks)
{
  ScopedSystemClock testClock;
  Fixture fixture;
  const auto now = ndn::time::system_clock::now();
  ndn::security::MakeCertificateOptions opts;
  opts.validity = ndn::security::ValidityPeriod(now - ndn::time::hours(1),
                                                now + ndn::time::hours(1));
  const auto p0 = fixture.keys.createIdentity(ndn::Name("/ndnsf/fast/provider-0"),
                                              ndn::EcKeyParams());
  const auto p0Cert = fixture.keys.makeCertificate(
    p0.getDefaultKey(), ndn::security::signingByIdentity(p0.getName()), opts);
  const auto other = fixture.keys.createIdentity(ndn::Name("/ndnsf/fast/provider-1"),
                                                 ndn::EcKeyParams());
  const auto otherCert = fixture.keys.makeCertificate(
    other.getDefaultKey(), ndn::security::signingByIdentity(other.getName()), opts);

  const auto writeFastSchema = [&](const ndn::security::Certificate& anchorCert,
                                   const std::string& name) {
    const auto certPath = fixture.isolation.directory() / (name + ".cert");
    ndn::io::save(anchorCert, certPath.string());
    const auto confPath = fixture.isolation.directory() / (name + ".conf");
    std::ofstream out(confPath);
    out << "rule { id \"anchored SVS v3 state\" for data "
           "filter { type name regex \"^<ndnsf|8=ndnsf><fast|8=fast><group|8=group><v=3|54=%03>$\" } "
           "checker { type customized sig-type ecdsa-sha256 "
           "key-locator { type name regex \"^<ndnsf|8=ndnsf><fast|8=fast>[^<KEY|8=KEY>]*<KEY|8=KEY><>{1,3}$\" } } }\n"
           "rule { id \"anchored experiment data\" for data "
           "checker { type customized sig-type rsa-sha256 "
           "key-locator { type name hyper-relation { k-regex \"^(<>*)<KEY|8=KEY><>{1,3}$\" "
           "k-expand \"\\\\1\" h-relation is-prefix-of p-regex \"^(<>*)$\" p-expand \"\\\\1\" } } } "
           "checker { type customized sig-type ecdsa-sha256 "
           "key-locator { type name hyper-relation { k-regex \"^(<>*)<KEY|8=KEY><>{1,3}$\" "
           "k-expand \"\\\\1\" h-relation is-prefix-of p-regex \"^(<>*)$\" p-expand \"\\\\1\" } } } }\n"
           "trust-anchor { type file file-name \"" << certPath.string() << "\" }\n";
    return confPath;
  };

  const auto schemaPath = writeFastSchema(p0Cert, "fast-p0");
  TrustSchemaValidator validator(fixture.face);
  validator.load(schemaPath.string());

  const auto signWith = [&](const ndn::Name& dataName,
                            const ndn::security::Certificate& cert) {
    ndn::Data packet(dataName);
    const std::string body = "tensor-payload";
    packet.setContent(ndn::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(body.data()), body.size()));
    fixture.keys.sign(packet, ndn::security::signingByCertificate(cert));
    packet.wireEncode();
    return packet;
  };

  // 1. Valid pinned ECDSA Data takes compiled fast path and succeeds.
  const auto validData = signWith(
    ndn::Name("/ndnsf/fast/provider-0/NDNSF-DI/tensor/request/r1/MANIFEST"), p0Cert);
  ndn::security::ValidationError err(ndn::security::ValidationError::NO_ERROR);
  BOOST_CHECK(validator.tryFastValidateData(validData, err) ==
              TrustSchemaValidator::FastValidateOutcome::Accepted);

  // 2. Tampered signature is rejected with INVALID_SIGNATURE.
  auto tampered = validData;
  const auto sig = tampered.getSignatureValue();
  ndn::Buffer sigBytes(sig.value(), sig.value() + sig.value_size());
  BOOST_REQUIRE(!sigBytes.empty());
  sigBytes[0] ^= 0xFF;
  tampered.setSignatureValue(ndn::span<const uint8_t>(sigBytes.data(), sigBytes.size()));
  BOOST_CHECK(validator.tryFastValidateData(tampered, err) ==
              TrustSchemaValidator::FastValidateOutcome::Rejected);
  BOOST_CHECK_EQUAL(err.getCode(), ndn::security::ValidationError::INVALID_SIGNATURE);

  // 3. Cross-namespace forgery (p0 signing under provider-1 prefix) is rejected with POLICY_ERROR.
  const auto wrongPrefix = signWith(
    ndn::Name("/ndnsf/fast/provider-1/NDNSF-DI/tensor/request/r1/MANIFEST"), p0Cert);
  BOOST_CHECK(validator.tryFastValidateData(wrongPrefix, err) ==
              TrustSchemaValidator::FastValidateOutcome::Rejected);
  BOOST_CHECK_EQUAL(err.getCode(), ndn::security::ValidationError::POLICY_ERROR);

  // 4. Unknown signer falls back to ValidationPolicyConfig (which then fails closed).
  const auto unknownSigner = signWith(
    ndn::Name("/ndnsf/fast/provider-1/NDNSF-DI/tensor/request/r1/MANIFEST"), otherCert);
  BOOST_CHECK(validator.tryFastValidateData(unknownSigner, err) ==
              TrustSchemaValidator::FastValidateOutcome::Fallback);

  // 5. Rule 1 SVS exact-match Data falls back to full regex checker.
  const auto svsData = signWith(ndn::Name("/ndnsf/fast/group/v=3"), p0Cert);
  BOOST_CHECK(validator.tryFastValidateData(svsData, err) ==
              TrustSchemaValidator::FastValidateOutcome::Fallback);

  // 6. Expired pinned anchor falls back and is rejected by standard validator.
  testClock.clock->setNow(ndn::time::duration_cast<ndn::time::nanoseconds>(
    (now + ndn::time::hours(2)).time_since_epoch()));
  BOOST_CHECK(validator.tryFastValidateData(validData, err) ==
              TrustSchemaValidator::FastValidateOutcome::Fallback);
  BOOST_CHECK_EQUAL(validate(fixture.face, validator, validData, {p0Cert}).failure, 1U);

  // 7. Reloading with a new valid anchor invalidates old pinned keys and accepts the new anchor.
  opts.validity = ndn::security::ValidityPeriod(now + ndn::time::hours(1),
                                                now + ndn::time::hours(5));
  const auto renewedOtherCert = fixture.keys.makeCertificate(
    other.getDefaultKey(), ndn::security::signingByIdentity(other.getName()), opts);
  const auto reloadedSchema = writeFastSchema(renewedOtherCert, "fast-p1");
  validator.load(reloadedSchema.string());
  BOOST_CHECK(validator.tryFastValidateData(validData, err) ==
              TrustSchemaValidator::FastValidateOutcome::Fallback);
  const auto validOther = signWith(
    ndn::Name("/ndnsf/fast/provider-1/NDNSF-DI/tensor/request/r2/MANIFEST"), renewedOtherCert);
  BOOST_CHECK(validator.tryFastValidateData(validOther, err) ==
              TrustSchemaValidator::FastValidateOutcome::Accepted);

  // 8. Verified 1-hop child ECDSA cert signed by a pinned RSA anchor populates fast key cache
  //    only after full chain validation, and respects child cert expiry.
  const auto rsaAnchorId = fixture.keys.createIdentity(
    ndn::Name("/ndnsf/fast/provider-2"), ndn::RsaKeyParams(2048));
  opts.validity = ndn::security::ValidityPeriod(now + ndn::time::hours(1),
                                                now + ndn::time::hours(10));
  const auto rsaAnchorCert = fixture.keys.makeCertificate(
    rsaAnchorId.getDefaultKey(), ndn::security::signingByIdentity(rsaAnchorId.getName()), opts);
  const auto ecdsaChildKey = fixture.keys.createKey(rsaAnchorId, ndn::EcKeyParams());
  ndn::security::MakeCertificateOptions childOpts;
  childOpts.validity = ndn::security::ValidityPeriod(now + ndn::time::hours(1),
                                                     now + ndn::time::hours(3));
  const auto ecdsaChildCert = fixture.keys.makeCertificate(
    ecdsaChildKey, ndn::security::signingByCertificate(rsaAnchorCert), childOpts);

  const auto rsaSchemaPath = writeFastSchema(rsaAnchorCert, "fast-p2-rsa");
  validator.load(rsaSchemaPath.string());
  const auto childPacket = signWith(
    ndn::Name("/ndnsf/fast/provider-2/NDNSF-DI/tensor/request/r3/MANIFEST"), ecdsaChildCert);
  // Before chain validation: child ECDSA cert is unknown -> Fallback.
  BOOST_CHECK(validator.tryFastValidateData(childPacket, err) ==
              TrustSchemaValidator::FastValidateOutcome::Fallback);
  // Full chain validation against pinned RSA anchor succeeds and caches the verified ECDSA key.
  BOOST_CHECK_EQUAL(
    validate(fixture.face, validator, childPacket, {ecdsaChildCert, rsaAnchorCert}).success, 1U);
  // Subsequent packet signed by verified child ECDSA cert hits fast path directly.
  const auto childPacket2 = signWith(
    ndn::Name("/ndnsf/fast/provider-2/NDNSF-DI/tensor/request/r4/MANIFEST"), ecdsaChildCert);
  BOOST_CHECK(validator.tryFastValidateData(childPacket2, err) ==
              TrustSchemaValidator::FastValidateOutcome::Accepted);
  // Tampered packet signed by cached child ECDSA cert is rejected.
  auto tamperedChild = childPacket2;
  const auto childSig = tamperedChild.getSignatureValue();
  ndn::Buffer childSigBytes(childSig.value(), childSig.value() + childSig.value_size());
  childSigBytes[0] ^= 0x5A;
  tamperedChild.setSignatureValue(
    ndn::span<const uint8_t>(childSigBytes.data(), childSigBytes.size()));
  BOOST_CHECK(validator.tryFastValidateData(tamperedChild, err) ==
              TrustSchemaValidator::FastValidateOutcome::Rejected);
  BOOST_CHECK_EQUAL(err.getCode(), ndn::security::ValidationError::INVALID_SIGNATURE);
  // Advance clock past child ECDSA cert expiry (RSA anchor still valid): fast path falls back
  // and standard validator rejects.
  testClock.clock->setNow(ndn::time::duration_cast<ndn::time::nanoseconds>(
    (now + ndn::time::hours(4)).time_since_epoch()));
  BOOST_CHECK(validator.tryFastValidateData(childPacket2, err) ==
              TrustSchemaValidator::FastValidateOutcome::Fallback);
  BOOST_CHECK_EQUAL(
    validate(fixture.face, validator, childPacket2, {ecdsaChildCert, rsaAnchorCert}).failure, 1U);
}

BOOST_AUTO_TEST_CASE(SvsSignersRetainAnIndependentMemoryKeyChain)
{
  std::optional<ndn::svs::SecurityOptions> options;
  ndn::security::Certificate certificate;
  {
    ndn::KeyChain applicationKeys("pib-memory:", "tpm-memory:");
    certificate = applicationKeys.createIdentity("/private-svs-signer").getDefaultKey()
                    .getDefaultCertificate();
    options = makeSvsSigningOptions(applicationKeys, certificate);
  }
  ndn::Interest interest(ndn::Name("/private-svs-signer/command"));
  interest.setApplicationParameters("command input");
  options->interestSigner->sign(interest);
  BOOST_CHECK(ndn::security::verifySignature(interest, certificate));
  // Releasing the application handle must neither invalidate SDK signing nor
  // change the certificate identity used by any of its three signers.
  for (const auto& signer : {options->interestSigner, options->dataSigner, options->pubSigner}) {
    ndn::Data data(ndn::Name("/private-svs-signer/data"));
    data.setContent("same signing identity");
    signer->sign(data);
    BOOST_CHECK(ndn::security::verifySignature(data, certificate));
  }
}

BOOST_AUTO_TEST_CASE(IndependentSvsLanesKeepConfiguredTrustAndRejectBadSignatures)
{
  std::map<std::string, std::optional<std::string>> previous;
  for (const auto* name : {"NDNSF_SVS_ISOLATED_TRANSPORT", "NDNSF_SVS_ISOLATED_VALIDATION",
                           "NDNSF_SVS_VALIDATION_LANES", "NDN_CLIENT_TRANSPORT"}) {
    if (const char* value = std::getenv(name)) previous[name] = value;
    else previous[name] = std::nullopt;
  }
  auto restore = ndn::make_scope_exit([&] {
    for (const auto& [name, value] : previous) {
      if (value) ::setenv(name.c_str(), value->c_str(), 1);
      else ::unsetenv(name.c_str());
    }
  });
  ::setenv("NDNSF_SVS_ISOLATED_TRANSPORT", "1", 1);
  ::setenv("NDNSF_SVS_ISOLATED_VALIDATION", "1", 1);

  Fixture fixture;
  ndn::KeyChain remoteKeys("pib-memory:", "tpm-memory:");
  const auto remoteChain = makeChain(remoteKeys);
  const auto remoteName = remoteChain.actor.getKeyName().wireEncode();
  const std::vector<uint8_t> expectedKey(remoteName.value_begin(), remoteName.value_end());
  std::atomic_bool certificateRequested{false};
  // Only hold the lane Faces' Unix connections. No certificate or application
  // packet is supplied by this endpoint; the fixture tests warm local trust.
  boost::asio::io_context transportIo;
  using Socket = boost::asio::local::stream_protocol::socket;
  const auto socketPath = (fixture.isolation.directory() / "validation.sock").string();
  boost::asio::local::stream_protocol::acceptor acceptor(
    transportIo, boost::asio::local::stream_protocol::endpoint(socketPath));
  std::vector<std::shared_ptr<Socket>> sockets;
  std::function<void(std::shared_ptr<Socket>, std::shared_ptr<std::vector<uint8_t>>)> read;
  read = [&](auto socket, auto bytes) {
    auto buffer = std::make_shared<std::array<uint8_t, 1024>>();
    socket->async_read_some(boost::asio::buffer(*buffer),
      [&, socket, bytes, buffer](const auto& error, size_t size) {
        if (!error && bytes->size() + size <= ndn::MAX_NDN_PACKET_SIZE) {
          bytes->insert(bytes->end(), buffer->begin(), buffer->begin() + size);
          if (std::search(bytes->begin(), bytes->end(), expectedKey.begin(), expectedKey.end())
                != bytes->end()) certificateRequested.store(true);
          read(socket, bytes);
        }
      });
  };
  std::function<void()> accept;
  accept = [&] {
    auto socket = std::make_shared<Socket>(transportIo);
    acceptor.async_accept(*socket, [&, socket](const auto& error) {
      if (!error) {
        sockets.push_back(socket);
        read(socket, std::make_shared<std::vector<uint8_t>>());
        accept();
      }
    });
  };
  accept();
  std::thread transport([&] { transportIo.run(); });
  auto stopTransport = ndn::make_scope_exit([&] { transportIo.stop(); transport.join(); });
  ::setenv("NDN_CLIENT_TRANSPORT", ("unix://" + socketPath).c_str(), 1);
  const auto chain = makeChain(fixture.keys);
  // This fixture explicitly trusts the actor certificate: warm validation needs
  // no network or host NFD, while the configured name/signature rules still apply.
  const auto schema = writeSchema(fixture.isolation, chain.actor);
  auto application = std::make_shared<MessageValidator>(schema.string(), std::nullopt,
                                                        &fixture.face);
  const auto valid = makeData(fixture.keys, chain.actor);
  auto tampered = valid;
  tampered.setContent("tampered after signing");
  const auto wrongName = makeData(fixture.keys, chain.actor, ndn::Name("/untrusted/data"));

  for (const auto* count : {"1", "2", "4"}) {
    ::setenv("NDNSF_SVS_VALIDATION_LANES", count, 1);
#if defined(NDNSF_SVS_HAS_PARALLEL_INLINE_VALIDATION) && defined(NDNSF_SVS_HAS_ISOLATED_TRANSPORT)
    ndn::svs::SVSPubSubOptions pubsub;
    configureSvsPubSubOptionsFromEnvironment(pubsub);
    BOOST_CHECK_EQUAL(pubsub.parallelInlineValidation, count[0] != '1');
    pubsub.syncProtocol.version = ndn::svs::SvsProtocolVersion::V2;
    configureSvsPubSubOptionsFromEnvironment(pubsub);
    BOOST_CHECK(!pubsub.parallelInlineValidation);
#endif
    ndn::svs::SecurityOptions options(fixture.keys);
    configureSvsValidation(options, fixture.face, schema.string(), application);
    std::mutex mutex;
    std::set<std::thread::id> threads;
    const ndn::Data* packets[] = {&valid, &tampered, &wrongName};
    for (const auto* packet : packets) {
      std::vector<std::future<uint32_t>> results;
      for (int i = 0; i < 16; ++i) {
        auto result = std::make_shared<std::promise<uint32_t>>();
        results.push_back(result->get_future());
        options.validator->validate(*packet,
          [&, result](const ndn::Data&) {
            std::lock_guard lock(mutex);
            threads.insert(std::this_thread::get_id());
            result->set_value(0);
          },
          [result](const ndn::Data&, const ndn::security::ValidationError& error) {
            result->set_value(error.getCode());
          });
      }
      for (auto& result : results) {
        BOOST_REQUIRE(result.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        const auto code = result.get();
        if (packet == &valid) BOOST_CHECK_EQUAL(code, 0);
        else if (packet == &tampered) {
          BOOST_CHECK_EQUAL(code, ndn::security::ValidationError::INVALID_SIGNATURE);
        }
        else BOOST_CHECK_EQUAL(code, ndn::security::ValidationError::POLICY_ERROR);
      }
    }
    BOOST_CHECK_EQUAL(threads.size(), static_cast<size_t>(std::atoi(count)));
    if (std::string(count) == "1") {
      // Hold a real completion on the lane so a later valid packet expires in
      // its queue. It must never be delivered successfully after that deadline.
      auto entered = std::make_shared<std::promise<void>>();
      auto waiting = entered->get_future();
      auto release = std::make_shared<std::promise<void>>();
      auto gate = release->get_future().share();
      auto unblock = ndn::make_scope_exit([&] {
        try { release->set_value(); } catch (const std::future_error&) {}
      });
      options.validator->validate(valid,
        [entered, gate](const ndn::Data&) { entered->set_value(); gate.wait(); },
        [entered](const ndn::Data&, const auto&) {
          entered->set_exception(std::make_exception_ptr(std::runtime_error("warm trust failed")));
        });
      BOOST_REQUIRE(waiting.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
      waiting.get();
      auto expired = std::make_shared<std::promise<std::string>>();
      auto rejection = expired->get_future();
      options.validator->validate(valid,
        [expired](const ndn::Data&) { expired->set_value("unexpected success"); },
        [expired](const ndn::Data&, const auto& error) { expired->set_value(error.getInfo()); });
      std::this_thread::sleep_for(std::chrono::milliseconds(5100));
      release->set_value();
      BOOST_REQUIRE(rejection.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
      BOOST_CHECK_EQUAL(rejection.get(), "SVS validation deadline expired");

      // A blocked completion also makes the total admission bound deterministic.
      // Closing drains that active callback and suppresses every queued result.
      auto closingEntered = std::make_shared<std::promise<void>>();
      auto closingWaiting = closingEntered->get_future();
      auto closingRelease = std::make_shared<std::promise<void>>();
      auto closingGate = closingRelease->get_future().share();
      auto closingUnblock = ndn::make_scope_exit([&] {
        try { closingRelease->set_value(); } catch (const std::future_error&) {}
      });
      options.validator->validate(valid,
        [closingEntered, closingGate](const ndn::Data&) {
          closingEntered->set_value(); closingGate.wait();
        },
        [closingEntered](const ndn::Data&, const auto&) {
          closingEntered->set_exception(std::make_exception_ptr(std::runtime_error("warm trust failed")));
        });
      BOOST_REQUIRE(closingWaiting.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
      closingWaiting.get();
      auto delivered = std::make_shared<std::atomic_size_t>(0);
      auto capacity = std::make_shared<std::promise<std::string>>();
      auto capacityResult = capacity->get_future();
      for (size_t i = 0; i < 1023; ++i) {
        options.validator->validate(valid,
          [delivered](const ndn::Data&) { ++*delivered; },
          [delivered](const ndn::Data&, const auto&) { ++*delivered; });
      }
      options.validator->validate(valid,
        [capacity](const ndn::Data&) { capacity->set_value("unexpected success"); },
        [capacity](const ndn::Data&, const auto& error) { capacity->set_value(error.getInfo()); });
      BOOST_REQUIRE(capacityResult.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
      BOOST_CHECK_EQUAL(capacityResult.get(), "SVS validation capacity exhausted");
      auto closing = std::async(std::launch::async, [&] {
        options.validator.reset();
        options.encapsulatedDataValidator.reset();
      });
      const auto closeStatus = closing.wait_for(std::chrono::milliseconds(20));
      closingRelease->set_value();
      closing.get();
      BOOST_CHECK(closeStatus == std::future_status::timeout);
      BOOST_CHECK_EQUAL(delivered->load(), 0);
    }
  }
  ::setenv("NDNSF_SVS_VALIDATION_LANES", "2", 1);
  ndn::svs::SecurityOptions pendingNetwork(fixture.keys);
  configureSvsValidation(pendingNetwork, fixture.face, schema.string(), application);
  const auto unknown = makeData(remoteKeys, remoteChain.actor,
    ndn::Name(ACTOR).append("NDNSF").append("STATUS").appendVersion(2));
  auto networkCallbacks = std::make_shared<std::atomic_size_t>(0);
  pendingNetwork.validator->validate(unknown,
    [networkCallbacks](const ndn::Data&) { ++*networkCallbacks; },
    [networkCallbacks](const ndn::Data&, const auto&) { ++*networkCallbacks; });
  for (int i = 0; i < 200 && !certificateRequested.load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  BOOST_REQUIRE_MESSAGE(certificateRequested.load(), "lane never requested the unknown certificate");
  BOOST_CHECK_EQUAL(networkCallbacks->load(), 0);
  pendingNetwork.validator.reset();
  pendingNetwork.encapsulatedDataValidator.reset();
  BOOST_CHECK_EQUAL(networkCallbacks->load(), 0);
  ::setenv("NDNSF_SVS_VALIDATION_LANES", "3", 1);
  ndn::svs::SecurityOptions invalid(fixture.keys);
  BOOST_CHECK_THROW(configureSvsValidation(invalid, fixture.face, schema.string(), application),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::test
