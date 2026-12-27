#include "tests/boost-test.hpp"
#include "tests/fixtures/service-provider-test-access.hpp"
#include "tests/fixtures/syscall-fault.hpp"
#include "tests/unit-tests/native-protected-kv-fixture.hpp"
#include "ndnsf-integration-fixture.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/protected-kv-packets.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-kv-publication.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-repository-publication.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-multi-publication.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-repository.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include "ndnsf-distributed-repo/ArtifactRepositoryApi.hpp"
#include "ndnsf-distributed-repo/FilesystemArtifactStore.hpp"
#include "ndnsf-distributed-repo/FilesystemRepoStoreBackend.hpp"
#include "ndnsf-distributed-repo/RepoClient.hpp"
#include "ndnsf-distributed-repo/repo-client-compat.hpp"
#include "ndnsf-distributed-repo/RepoNode.hpp"
#include "ndnsf-distributed-repo/RepoProtocol.hpp"
#include "ndnsf-distributed-repo/RepoEncryptedLargeDataStore.hpp"
#include "NDNSF-DistributedRepo/src/face-data-reference-fetcher.hpp"
#include "ndn-service-framework/NDNSFMessages.hpp"
#include "ndn-service-framework/utils.hpp"

#include <boost/asio/post.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/util/signal/scoped-connection.hpp>
#include <ndn-cxx/util/scope.hpp>
#include <ndn-svs/security-options.hpp>
#include <ndn-svs/svspubsub.hpp>

#include <openssl/sha.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <exception>
#include <future>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

namespace ndn_service_framework::test {
namespace {

namespace fs = std::filesystem;
namespace repo = ndnsf_distributed_repo;
namespace di = ndnsf::di;
using namespace std::chrono_literals;

class TempRoot
{
public:
  TempRoot()
  {
    static std::atomic<uint64_t> sequence{0};
    m_path = fs::temp_directory_path() /
      ("spec192-persistent-api-" + std::to_string(getpid()) + "-" +
       std::to_string(sequence.fetch_add(1)));
    fs::create_directories(m_path);
  }
  ~TempRoot()
  {
    std::error_code error;
    fs::remove_all(m_path, error);
  }
  const fs::path& path() const noexcept { return m_path; }

private:
  fs::path m_path;
};

class ScopedRequestPublisher
{
public:
  ScopedRequestPublisher(
    ndn_service_framework::ServiceUser& user,
    ndn_service_framework::ServiceUser::RequestPublisher publisher)
    : m_user(user)
  {
    m_user.setRequestPublisher(std::move(publisher));
  }

  ~ScopedRequestPublisher()
  {
    m_user.setRequestPublisher({});
  }

private:
  ndn_service_framework::ServiceUser& m_user;
};

class ProducerSubscriptionGuard
{
public:
  ProducerSubscriptionGuard(ndn::svs::SVSPubSub& pubSub, uint32_t handle)
    : m_pubSub(pubSub)
    , m_handle(handle)
  {
  }

  ProducerSubscriptionGuard(const ProducerSubscriptionGuard&) = delete;
  ProducerSubscriptionGuard& operator=(const ProducerSubscriptionGuard&) = delete;

  ~ProducerSubscriptionGuard() noexcept
  {
    reset();
  }

  void reset() noexcept
  {
    if (!m_active) {
      return;
    }
    try {
      m_pubSub.unsubscribe(m_handle);
    }
    catch (...) {
      std::terminate();
    }
    m_active = false;
  }

private:
  ndn::svs::SVSPubSub& m_pubSub;
  uint32_t m_handle;
  bool m_active = true;
};

class ScopedThreadJoin
{
public:
  explicit ScopedThreadJoin(std::thread& thread)
    : m_thread(thread)
  {
  }

  ~ScopedThreadJoin()
  {
    if (m_thread.joinable()) m_thread.join();
  }

private:
  std::thread& m_thread;
};

void
queueSyntheticResponse(NdnsfIntegrationEnvironment& environment,
                       size_t signerIndex,
                       const ndn::Name& providerInResponseName,
                       const ndn::Name& serviceName,
                       const ndn::Name& requestId,
                       const ndn_service_framework::ResponseMessage& response)
{
  const auto responseName = ndn_service_framework::makeResponseNameV2(
    providerInResponseName, environment.user().getName(), serviceName, requestId);
  const auto responseWire = response.WireEncode();
  ndn::Buffer content(responseWire.data(),
                      responseWire.data() + responseWire.size());
  auto* pubSub = &environment.providerPubSub(signerIndex);
  boost::asio::post(environment.providerFace(signerIndex).getIoContext(),
    [pubSub, responseName, content = std::move(content)] {
      pubSub->publish(responseName,
        ndn::span<const uint8_t>(content.data(), content.size()));
    });
}

void
queueAuthenticatedResponseForApiTest(
    NdnsfIntegrationEnvironment& environment,
    size_t signerIndex,
    const ndn::Name& providerIdentity,
    const ndn::Name& serviceName,
    const ndn::Name& requestId,
    ndn_service_framework::ResponseMessage response)
{
  // This is the post-authentication/decryption callback boundary consumed by
  // ArtifactRepositoryApi. The production Data name/KeyLocator gate is tested
  // separately; a raw Response TLV cannot stand in for a request-scoped AEAD
  // response when a Controller is configured.
  const auto responseName = ndn_service_framework::makeResponseNameV2(
    providerIdentity, environment.user().getName(), serviceName, requestId);
  response.setAuthenticatedTransportEvidence(
    responseName.toUri(ndn::name::UriFormat::ALTERNATE),
    environment.provider(signerIndex).getSigningCertificateName().toUri(ndn::name::UriFormat::ALTERNATE),
    "spec192-api-callback-fixture", providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE));
  auto* user = &environment.user();
  boost::asio::post(environment.userFace().getIoContext(),
    [user, providerIdentity, requestId, response = std::move(response)] {
      user->handleResponse(requestId, providerIdentity, response);
    });
}

ndn_service_framework::ResponseMessage
makeSyntheticResponse(ndn::Buffer payload)
{
  ndn_service_framework::ResponseMessage response;
  response.setStatus(true);
  response.setPayload(payload, payload.size());
  return response;
}

std::string
sha256(const std::vector<uint8_t>& bytes)
{
  unsigned char digest[SHA256_DIGEST_LENGTH]{};
  SHA256(bytes.data(), bytes.size(), digest);
  static constexpr char HEX[] = "0123456789abcdef";
  std::string result;
  result.reserve(SHA256_DIGEST_LENGTH * 2);
  for (const auto value : digest) {
    result.push_back(HEX[value >> 4]);
    result.push_back(HEX[value & 0x0f]);
  }
  return result;
}

repo::ArtifactReference
makeReference(const std::string& name, const std::vector<uint8_t>& bytes,
              const ndn::Name& producer = ndn::Name("/test/user/spec170"))
{
  repo::ArtifactReference reference;
  reference.logicalName = ndn::Name(producer).append("model").append(name).toUri(ndn::name::UriFormat::ALTERNATE);
  reference.contentDigest = sha256(bytes);
  reference.sizeBytes = bytes.size();
  reference.rootManifestName = ndn::Name(producer).append("manifest").append(name).toUri(ndn::name::UriFormat::ALTERNATE);
  reference.publisherIdentity = producer.toUri(ndn::name::UriFormat::ALTERNATE);
  reference.policyEpoch = "repo-policy-v1";
  return reference.canonicalized();
}

ndn_service_framework::ResponseMessage
dispatchRepoRequest(ndn_service_framework::ServiceProvider& provider,
                    const ndn::Name& requesterIdentity,
                    const ndn::Name& serviceName,
                    const std::vector<uint8_t>& payload,
                    const std::string& requestId)
{
  ndn_service_framework::RequestMessage request;
  ndn::Buffer buffer;
  if (!payload.empty()) buffer = ndn::Buffer(payload.data(), payload.size());
  request.setPayload(buffer, buffer.size());
  return provider.dispatchRequest(
    requesterIdentity, provider.getName(), serviceName,
    ndn::Name("/spec192/request").append(requestId), request);
}

void
releaseRepoNodeServiceHandlersForRestart(
  ndn_service_framework::ServiceProvider& provider,
  const ndn::Name& servicePrefix, repo::RepoNode& node)
{
  node.stopOriginalPacketOperations();
  const auto unavailableAck = [] (const ndn_service_framework::RequestMessage&) {
    ndn_service_framework::ServiceProvider::AckDecision decision;
    decision.status = false;
    decision.message = "repo-owner-restarting";
    return decision;
  };
  const auto unavailableRequest = [] (
    const ndn::Name&, const ndn::Name&, const ndn::Name&, const ndn::Name&,
    const ndn_service_framework::RequestMessage&) {
      ndn_service_framework::ResponseMessage response;
      response.setStatus(false);
      response.setErrorInfo("repo-owner-restarting");
      return response;
    };
  const std::vector<std::string> operations{
    "STORE", "STORE_RANGE", "COMMIT_RANGES", "ABORT_RANGES", "INSERT",
    "STORE_MANIFEST", "FETCH", "FETCH_RANGE", "MANIFEST", "INVENTORY",
    "CAPABILITY", "CACHE_STATUS", "STATUS", "CATALOG_STATUS",
    "CATALOG_SNAPSHOT", "CATALOG_DELTA", "CATALOG_LOOKUP", "DELETE",
    "DATA_RECEIPT", "DATA_LOCATION",
    // The node registers these too, and each handler holds a strong self-reference,
    // so leaving them in place keeps the node (and its backend lease) alive.
    // USER_STORAGE_LIST uses the Repo-owned scoped registration.
    "USER_STORAGE_GRANT", "USER_STORAGE_DELETE", "USER_STORAGE_USAGE",
  };
  for (const auto& operation : operations) {
    provider.addService(repo::makeRepoServiceName(servicePrefix, operation),
                        unavailableAck, unavailableRequest);
  }
}

std::vector<uint8_t>
responseBytes(const ndn_service_framework::ResponseMessage& response)
{
  const auto payload = response.getPayload();
  return {payload.begin(), payload.end()};
}

void
writeFile(const fs::path& path, const std::vector<uint8_t>& bytes)
{
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) throw std::runtime_error("could not create Persistent API source fixture");
  output.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
  if (!output) throw std::runtime_error("could not write Persistent API source fixture");
}

std::vector<uint8_t>
readFile(const fs::path& path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input) throw std::runtime_error("could not open Persistent API oracle file");
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

fs::path
committedPayloadPath(const fs::path& repoRoot,
                     const repo::ArtifactReference& reference)
{
  return repoRoot / "payloads" / reference.digestAlgorithm /
         reference.contentDigest.substr(0, 2) / reference.contentDigest;
}

size_t
repoManifestCount(const fs::path& repoRoot)
{
  const auto directory = repoRoot / "manifests";
  if (!fs::exists(directory)) return 0;
  return static_cast<size_t>(std::distance(
    fs::directory_iterator(directory), fs::directory_iterator{}));
}

int64_t
persistentReceiptRows(const fs::path& databasePath, const std::string& repoNode,
                      const std::string& providerIdentity,
                      const repo::ArtifactReference& reference)
{
  sqlite3* rawDatabase = nullptr;
  if (sqlite3_open_v2(databasePath.c_str(), &rawDatabase,
                      SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    const std::string error = rawDatabase ? sqlite3_errmsg(rawDatabase) : "open failed";
    if (rawDatabase) sqlite3_close(rawDatabase);
    throw std::runtime_error("receipt oracle database open failed: " + error);
  }
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(rawDatabase, sqlite3_close);
  const char* sql =
    "SELECT COUNT(*) FROM artifact_persistent_receipts WHERE repo_node=? AND "
    "provider_identity=? AND logical_name=? AND digest_algorithm=? AND "
    "content_digest=? AND size_bytes=? AND format_version=? AND "
    "root_manifest_name=? AND publisher_identity=? AND policy_epoch=? AND "
    "state='COMMITTED'";
  sqlite3_stmt* rawStatement = nullptr;
  if (sqlite3_prepare_v2(database.get(), sql, -1, &rawStatement, nullptr) != SQLITE_OK) {
    throw std::runtime_error("receipt oracle query could not be prepared");
  }
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(
    rawStatement, sqlite3_finalize);
  const auto bindText = [&] (int index, const std::string& value) {
    if (sqlite3_bind_text(statement.get(), index, value.c_str(), -1,
                          SQLITE_TRANSIENT) != SQLITE_OK) {
      throw std::runtime_error("receipt oracle text binding failed");
    }
  };
  bindText(1, repoNode);
  bindText(2, providerIdentity);
  bindText(3, reference.logicalName);
  bindText(4, reference.digestAlgorithm);
  bindText(5, reference.contentDigest);
  if (sqlite3_bind_int64(statement.get(), 6, reference.sizeBytes) != SQLITE_OK) {
    throw std::runtime_error("receipt oracle size binding failed");
  }
  bindText(7, reference.formatVersion);
  bindText(8, reference.rootManifestName);
  bindText(9, reference.publisherIdentity);
  bindText(10, reference.policyEpoch);
  if (sqlite3_step(statement.get()) != SQLITE_ROW) {
    throw std::runtime_error("receipt oracle query returned no count");
  }
  return sqlite3_column_int64(statement.get(), 0);
}

template<typename Work>
auto
runWithFacePump(NdnsfIntegrationEnvironment& environment, Work&& work)
  -> decltype(work())
{
  auto pending = std::async(std::launch::async, std::forward<Work>(work));
  const auto deadline = std::chrono::steady_clock::now() + 120s;
  while (pending.wait_for(0ms) != std::future_status::ready) {
    if (std::chrono::steady_clock::now() >= deadline) {
      throw std::runtime_error(
        "Spec192 persistent API call did not finish while pumping Faces");
    }
    // Each fixture pump is a bounded batch. Continue pumping because the first
    // request for a service may need a lazy DKEY fetch and more than one batch.
    environment.pumpUntilWithAttributeAuthority(
      [&] { return pending.wait_for(0ms) == std::future_status::ready; });
  }
  return pending.get();
}

repo::PublishOperationStatus
waitForTerminalPublish(NdnsfIntegrationEnvironment& environment,
                       const repo::ArtifactRepositoryApi& persistent,
                       const repo::PublishOperationHandle& handle,
                       int statusTimeoutMs = 12000)
{
  const auto deadline = std::chrono::steady_clock::now() + 60s;
  size_t queryNumber = 0;
  const auto queryStatus = [&] {
    const auto currentQuery = ++queryNumber;
    std::fprintf(stderr,
                 "Spec192 status poll worker: entering getPublishStatus #%zu\n",
                 currentQuery);
    std::fflush(stderr);
    auto result = persistent.getPublishStatus(handle, statusTimeoutMs);
    std::fprintf(stderr,
                 "Spec192 status poll worker: returned from getPublishStatus #%zu state=%s\n",
                 currentQuery, result.state.c_str());
    std::fflush(stderr);
    return result;
  };
  BOOST_TEST_MESSAGE("Spec192 status poll: issuing first request");
  auto status = runWithFacePump(environment, queryStatus);
  BOOST_TEST_MESSAGE("Spec192 status poll: first response state=" << status.state);
  while (status.state != "COMMITTED" && status.state != "PARTIAL" &&
         status.state != "FAILED") {
    if (std::chrono::steady_clock::now() >= deadline) {
      throw std::runtime_error("Spec192 publish operation did not become terminal");
    }
    std::this_thread::sleep_for(20ms);
    BOOST_TEST_MESSAGE("Spec192 status poll: issuing another request");
    status = runWithFacePump(environment, queryStatus);
    BOOST_TEST_MESSAGE("Spec192 status poll: response state=" << status.state);
  }
  return status;
}

uint64_t
currentLocationVersion(const fs::path& databasePath,
                       const repo::ArtifactReference& reference,
                       const std::string& repoNode,
                       const std::string& providerIdentity)
{
  repo::SqliteArtifactMetadataStore catalog(databasePath.string(), false, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
  const auto location = catalog.lookupPersistentLocation(
    reference, repoNode, providerIdentity, 0);
  if (!location) {
    throw std::runtime_error("Persistent API location oracle found no current row");
  }
  return location->locationVersion;
}

repo::ArtifactLocationRecord
currentLocationRecord(const fs::path& databasePath,
                      const repo::ArtifactReference& reference,
                      const std::string& repoNode,
                      const std::string& providerIdentity)
{
  repo::SqliteArtifactMetadataStore catalog(databasePath.string(), false, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
  const auto location = catalog.lookupPersistentLocation(
    reference, repoNode, providerIdentity, 0);
  if (!location) {
    throw std::runtime_error("Persistent API location oracle found no current row");
  }
  return *location;
}

template<typename BindValue>
void
mutateCurrentLocation(const fs::path& databasePath,
                      const repo::ArtifactReference& reference,
                      const std::string& repoNode,
                      const std::string& providerIdentity,
                      const char* sql, BindValue bindValue)
{
  sqlite3* rawDatabase = nullptr;
  if (sqlite3_open_v2(databasePath.c_str(), &rawDatabase,
                      SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
    const std::string error = rawDatabase ? sqlite3_errmsg(rawDatabase) : "open failed";
    if (rawDatabase) sqlite3_close(rawDatabase);
    throw std::runtime_error("Persistent API mutation database open failed: " + error);
  }
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(rawDatabase, sqlite3_close);
  sqlite3_stmt* rawStatement = nullptr;
  if (sqlite3_prepare_v2(database.get(), sql, -1, &rawStatement, nullptr) != SQLITE_OK) {
    throw std::runtime_error("Persistent API location mutation could not be prepared");
  }
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(
    rawStatement, sqlite3_finalize);
  if (bindValue(statement.get(), 1) != SQLITE_OK) {
    throw std::runtime_error("Persistent API location mutation value binding failed");
  }
  const auto bindText = [&] (int index, const std::string& value) {
    if (sqlite3_bind_text(statement.get(), index, value.c_str(), -1,
                          SQLITE_TRANSIENT) != SQLITE_OK) {
      throw std::runtime_error("Persistent API location key binding failed");
    }
  };
  bindText(2, repoNode);
  bindText(3, providerIdentity);
  bindText(4, reference.logicalName);
  bindText(5, reference.digestAlgorithm);
  bindText(6, reference.contentDigest);
  if (sqlite3_bind_int64(statement.get(), 7,
                         static_cast<sqlite3_int64>(reference.sizeBytes)) != SQLITE_OK) {
    throw std::runtime_error("Persistent API location size binding failed");
  }
  bindText(8, reference.formatVersion);
  bindText(9, reference.rootManifestName);
  bindText(10, reference.publisherIdentity);
  bindText(11, reference.policyEpoch);
  if (sqlite3_step(statement.get()) != SQLITE_DONE ||
      sqlite3_changes(database.get()) != 1) {
    throw std::runtime_error("Persistent API location mutation did not update one row");
  }
}

ndn::Name
repoService(const ndn::Name& prefix, const std::string& operation)
{
  auto service = prefix;
  service.append(operation);
  return service;
}

std::string
consistencyName(repo::RepoWriteConsistency consistency)
{
  switch (consistency) {
    case repo::RepoWriteConsistency::One: return "ONE";
    case repo::RepoWriteConsistency::Quorum: return "QUORUM";
    case repo::RepoWriteConsistency::All: return "ALL";
  }
  throw std::logic_error("unknown Repo write consistency");
}

std::shared_ptr<ndn_service_framework::ServiceUser>
makeRepoPublisherUser(NdnsfIntegrationEnvironment& environment, size_t index,
                      const ndn::Name& servicePrefix,
                      const std::vector<std::string>& operations,
                      bool faceOwnedValidation = false)
{
  class RepoPublisherUser final : public ServiceUser
  {
  public:
    RepoPublisherUser(ndn::Face& face, const ndn::Name& group,
                      const ndn::security::Certificate& certificate,
                      const ndn::security::Certificate& authority,
                      const std::string& trustSchema, bool faceOwnedValidation)
      : ServiceUser(LocalMockTag{}, face, group, certificate, authority, trustSchema)
    {
      if (faceOwnedValidation) {
        // Commit workers share this validator with the requester. Keep its
        // stateful schema matcher on the pumped Face, as in production.
        validator = std::make_shared<MessageValidator>(trustSchema, group, &face);
      }
    }
  };
  auto& keyChain = environment.keyChain();
  const auto providerIdentity = environment.provider(index).getName();
  const auto providerCert = keyChain.getPib().getIdentity(providerIdentity)
    .getDefaultKey().getDefaultCertificate();
  const auto authorityCert = keyChain.getPib().getIdentity(
    environment.profile().attributeAuthority)
    .getDefaultKey().getDefaultCertificate();
  auto publisherUser = std::make_shared<RepoPublisherUser>(
    environment.providerFace(index), environment.profile().groupPrefix,
    providerCert, authorityCert, environment.profile().trustSchemaPath, faceOwnedValidation);
  publisherUser->useSigningKeyChainForTest(keyChain);

  ndn::svs::SecurityOptions security(keyChain);
  security.interestSigner = std::make_shared<ndn::svs::BaseSigner>();
  security.dataSigner->signingInfo =
    ndn::security::signingByCertificate(providerCert);
  security.pubSigner->signingInfo =
    ndn::security::signingByCertificate(providerCert);
  security.validator = std::make_shared<ndn::svs::BaseValidator>();
  security.encapsulatedDataValidator = std::make_shared<ndn::svs::BaseValidator>();
  ndn::svs::SVSPubSubOptions pubSubOptions;
  pubSubOptions.useTimestamp = false;
  // A Provider acting as User has the actual actor prefix and a distinct role/session.
  auto producerNode = ndn::Name(providerIdentity).append("user").append("1");
  auto pubSub = std::make_shared<ndn::svs::SVSPubSub>(
    environment.profile().syncPrefix, producerNode,
    environment.providerFace(index),
    [] (const std::vector<ndn::svs::MissingDataInfo>&) {},
    pubSubOptions, security);
  publisherUser->attachLocalMockPubSubForTest(std::move(pubSub));

  ndn_service_framework::PermissionResponse permissions;
  permissions.setTargetIdentity(providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE));
  permissions.setPermissionKind(ndn_service_framework::tlv::UserPermission);
  permissions.setPolicyEpoch(1);
  for (size_t targetIndex = 0; targetIndex < environment.providerCount(); ++targetIndex) {
    const auto targetProvider = environment.provider(targetIndex).getName();
    for (const auto& operation : operations) {
      ndn_service_framework::PermissionEntry entry;
      entry.setProviderName(targetProvider.toUri(ndn::name::UriFormat::ALTERNATE));
      entry.setServiceName(repoService(servicePrefix, operation).toUri(ndn::name::UriFormat::ALTERNATE));
      entry.setToken("");
      entry.setTtl(0);
      entry.setVersion(1);
      permissions.addEntry(entry);
    }
  }
  publisherUser->applyPermissionResponse(permissions);
  publisherUser->init();
  publisherUser->refreshNacProducerForTest();
  environment.pumpUntilWithAttributeAuthority([&] {
    return publisherUser->isNacConsumerReadyForTest() &&
           publisherUser->isNacProducerReadyForTest();
  });
  return publisherUser;
}

} // namespace

BOOST_AUTO_TEST_SUITE(DistributedRepoPersistentArtifactApi)

BOOST_AUTO_TEST_CASE(ReplicaOwnerProbeRetainsAckAndResponseBudgets)
{
  TempRoot temporary;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  const std::vector<std::string> operations{"STATUS", "STORE"};
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec202/owner-budget/group";
  profile.syncPrefix = "/ndnsf/spec202/owner-budget/sync";
  profile.userIdentity = "/test/user/spec202/owner-budget";
  profile.providerIdentity = "/test/provider/spec202/owner-budget";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec202/owner-budget";
  profile.providerCount = 2;
  profile.providerCanActAsUser = true;
  profile.serviceName = repoService(servicePrefix, "STATUS");
  profile.additionalServices.push_back(repoService(servicePrefix, "STORE"));
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  auto publisher = makeRepoPublisherUser(environment, 1, servicePrefix, operations);
  const repo::RepoArtifactTarget owner{
    "/logical/spec202/owner-budget-seed", environment.provider(0).getName().toUri(ndn::name::UriFormat::ALTERNATE),
    servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  const repo::RepoArtifactTarget target{
    "/logical/spec202/owner-budget-target", environment.provider(1).getName().toUri(ndn::name::UriFormat::ALTERNATE),
    servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  auto objects = temporary.path() / "objects";
  auto database = temporary.path() / "artifact-v2.sqlite";
  repo::StorageCapability capability;
  capability.repoNode = target.repoNode;
  capability.repoMode = "persistent";
  capability.freeBytes = 1024 * 1024;
  auto node = std::make_shared<repo::RepoNode>(
    servicePrefix, capability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      objects.string(), 1024 * 1024, 4096, "spec202-owner-budget"),
    target.repoNode, target.providerIdentity, database.string());
  node->registerServices(environment.provider(1), publisher, 5000, 10000);
  const auto seedDatabase = temporary.path() / "seed.sqlite";
  auto seedCapability = capability;
  seedCapability.repoNode = owner.repoNode;
  auto seedNode = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      (temporary.path() / "seed-objects").string(), 1024 * 1024, 4096,
      "spec202-owner-budget-seed"),
    owner.repoNode, owner.providerIdentity, seedDatabase.string());
  seedNode->registerServices(environment.provider(0));
  struct OwnerState {
    std::mutex mutex;
    repo::PublishOperationStatus status;
    std::atomic<unsigned> calls{0};
    std::atomic<unsigned> completed{0};
  };
  auto ownerState = std::make_shared<OwnerState>();
  repo::PublishOperationStatus status;
  const auto readyAck = [] (const ndn_service_framework::RequestMessage&) {
    ndn_service_framework::ServiceProvider::AckDecision ack;
    ack.status = true;
    ack.pendingStateTtlMs = 10000;
    return ack;
  };
  // A controlled owner supplies selected-target STATUS over the real encrypted,
  // authenticated transport. Delay execution, never the ACK or Face pump.
  environment.provider(0).addService(repoService(servicePrefix, "STATUS"), readyAck,
    [ownerState, target] (const ndn::Name& requester, const ndn::Name&, const ndn::Name&,
         const ndn::Name&, const ndn_service_framework::RequestMessage& request) {
      ownerState->calls.fetch_add(1);
      repo::PublishOperationStatus snapshot;
      {
        std::lock_guard<std::mutex> guard(ownerState->mutex);
        snapshot = ownerState->status;
      }
      const auto payload = request.getPayload();
      const auto query = repo::PublishOperationStatusRequest::fromJson(
        std::string(payload.begin(), payload.end()));
      if (requester.toUri(ndn::name::UriFormat::ALTERNATE) != target.providerIdentity ||
          query.operationId != snapshot.operationId || !query.target ||
          !(*query.target == target)) {
        ndn_service_framework::ResponseMessage denied;
        denied.setStatus(false);
        denied.setErrorInfo("spec202-owner-budget-binding-denied");
        ownerState->completed.fetch_add(1);
        return denied;
      }
      std::this_thread::sleep_for(2100ms);
      const auto wire = snapshot.toJson();
      ownerState->completed.fetch_add(1);
      return makeSyntheticResponse(ndn::Buffer(
        reinterpret_cast<const uint8_t*>(wire.data()), wire.size()));
    });
  environment.enableProductionIngressForTest();
  const std::vector<uint8_t> bytes{0x62, 0x75, 0x64, 0x67};
  const auto attempt = [&] (const std::string& suffix) {
    repo::ArtifactStoreRequest write;
    write.reference = makeReference("owner-budget-" + suffix, bytes, profile.userIdentity);
    write.operationId = repo::makePublishOperationId(
      environment.user().getName().toUri(ndn::name::UriFormat::ALTERNATE), owner,
      repo::digestPublishIdempotencyKey("owner-budget-" + suffix));
    write.generation = 1;
    write.bytes = bytes;
    repo::PublishOperationIntent intent;
    intent.idempotencyKeyDigest = repo::digestPublishIdempotencyKey("owner-budget-" + suffix);
    intent.reference = write.reference;
    intent.generation = 1;
    intent.seed = owner;
    intent.consistency = "ALL";
    intent.targets = {owner, target};
    intent.requestDigest = repo::makePublishRequestDigest(
      intent.reference, 1, owner, "ALL", intent.targets);
    auto accepted = dispatchRepoRequest(environment.provider(0), environment.user().getName(),
      repoService(servicePrefix, "STORE"), repo::toBytes(intent.toJson()), "owner-intent-" + suffix);
    BOOST_REQUIRE_MESSAGE(accepted.getStatus(), accepted.getErrorInfo());
    auto committedSeed = dispatchRepoRequest(environment.provider(0), environment.user().getName(),
      repoService(servicePrefix, "STORE"), write.toWire(), "owner-seed-store-" + suffix);
    BOOST_REQUIRE_MESSAGE(committedSeed.getStatus(), committedSeed.getErrorInfo());
    repo::SqliteArtifactMetadataStore seedCatalog(seedDatabase.string(), true, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
    seedCatalog.updatePublishOperationTarget(write.operationId,
      {target, "IN_FLIGHT", 1, 1, std::nullopt, {}}, 1);
    auto acceptedOperation = seedCatalog.lookupPublishOperation(
      write.operationId, environment.user().getName().toUri(ndn::name::UriFormat::ALTERNATE));
    BOOST_REQUIRE(acceptedOperation);
    status = acceptedOperation->status;
    status.validate();
    {
      std::lock_guard<std::mutex> guard(ownerState->mutex);
      ownerState->status = status;
    }
    write.operationOwner = owner;
    auto response = runWithFacePump(environment, [&] {
      return dispatchRepoRequest(environment.provider(1), ndn::Name(owner.providerIdentity),
        repoService(servicePrefix, "STORE"), write.toWire(), "owner-budget-" + suffix);
    });
    return std::make_pair(write, response);
  };
  const auto successful = attempt("delayed-response");
  BOOST_REQUIRE_MESSAGE(successful.second.getStatus(), successful.second.getErrorInfo());
  BOOST_CHECK_GE(ownerState->calls.load(), 2U); // Admission and final receipt revalidation.
  BOOST_CHECK(node->core().has(repo::artifactStorageObjectName(successful.first.reference)));
  BOOST_CHECK_EQUAL(persistentReceiptRows(database, target.repoNode,
    target.providerIdentity, successful.first.reference), 1);
  releaseRepoNodeServiceHandlersForRestart(environment.provider(1), servicePrefix, *node);
  // Same contract as the final teardown, and the same correction: pump the full window, because a
  // predicate that is already true runs no iteration at all.
  environment.pumpUntil([&] { return false; });
  node.reset();
  objects = temporary.path() / "timeout-objects";
  database = temporary.path() / "timeout-artifact-v2.sqlite";
  node = std::make_shared<repo::RepoNode>(
    servicePrefix, capability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      objects.string(), 1024 * 1024, 4096, "spec202-owner-budget-timeout"),
    target.repoNode, target.providerIdentity, database.string());
  node->registerServices(environment.provider(1), publisher, 1500, 1800);
  const auto timedOut = attempt("configured-ceiling");
  BOOST_CHECK_MESSAGE(!timedOut.second.getStatus(), "late owner response accepted");
  BOOST_CHECK(!node->core().has(repo::artifactStorageObjectName(timedOut.first.reference)));
  BOOST_CHECK_EQUAL(persistentReceiptRows(database, target.repoNode,
    target.providerIdentity, timedOut.first.reference), 0);
  // The timed-out proof must not authorize a retry from the binding cache.
  environment.pumpUntilWithAttributeAuthority([&] {
    return ownerState->completed.load() == ownerState->calls.load();
  });
  BOOST_REQUIRE_EQUAL(ownerState->completed.load(), ownerState->calls.load());
  const auto beforeRetry = ownerState->calls.load();
  auto retry = runWithFacePump(environment, [&] {
    return dispatchRepoRequest(environment.provider(1), ndn::Name(owner.providerIdentity),
      repoService(servicePrefix, "STORE"), timedOut.first.toWire(), "owner-budget-retry");
  });
  BOOST_CHECK(!retry.getStatus());
  BOOST_CHECK_GT(ownerState->calls.load(), beforeRetry);
  BOOST_CHECK(!node->core().has(repo::artifactStorageObjectName(timedOut.first.reference)));
  BOOST_CHECK_EQUAL(persistentReceiptRows(database, target.repoNode,
    target.providerIdentity, timedOut.first.reference), 0);
  environment.pumpUntilWithAttributeAuthority([&] {
    return ownerState->completed.load() == ownerState->calls.load();
  });
  BOOST_REQUIRE_EQUAL(ownerState->completed.load(), ownerState->calls.load());
  releaseRepoNodeServiceHandlersForRestart(environment.provider(1), servicePrefix, *node);
  // Replacing the handlers does not drain the Face event loop, and the queued completions of the
  // requests that just ran still reference the node. Pump for the full window: `pumpFaces` loops
  // `while (i < 200 && !done())`, so a predicate that is already true runs **no** iteration - the
  // first version of this drain did exactly that and drained nothing.
  environment.pumpUntil([&] { return false; });
  node.reset();
}

BOOST_AUTO_TEST_CASE(OperationOwnedArtifactWithoutReceiptStoreIsHidden)
{
  TempRoot temporary;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  repo::ArtifactLimits artifactLimits;
  const std::string repoNodeName = "/logical/spec192/no-receipt-store";
  repo::StorageCapability capability;
  capability.repoNode = repoNodeName;
  capability.repoMode = "persistent";
  capability.freeBytes = 1024 * 1024;
  const auto objects = temporary.path() / "no-receipt-objects";
  repo::RepoNode node(
    servicePrefix, capability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      objects.string(), 1024 * 1024, 4096, "spec192-no-receipt-store"),
    repoNodeName, "/test/provider/spec192/no-receipt-store", {}, artifactLimits);

  const std::vector<uint8_t> bytes{0x4e, 0x6f, 0x52, 0x65};
  const auto makeManifest = [&] (const std::string& name,
                                 const std::string& operationId) {
    const auto reference = makeReference(name, bytes);
    repo::RepoObjectManifest manifest;
    manifest.objectName = repo::artifactStorageObjectName(reference);
    manifest.objectType = "artifact-v2-bytes";
    manifest.sha256 = reference.contentDigest;
    manifest.size = reference.sizeBytes;
    manifest.segmentCount = 1;
    manifest.replicationFactor = 1;
    manifest.policyEpoch = reference.policyEpoch;
    manifest.generation = 1;
    manifest.writeConsistency = "ONE";
    manifest.requiredWriteAcks = 1;
    manifest.operationId = operationId;
    manifest.lifecycleState = "COMMITTED";
    return manifest;
  };
  const auto commitCoreObject = [&] (const repo::RepoObjectManifest& manifest) {
    node.core().putRange(
      manifest, repo::RepoByteRange{0, bytes.size()}, bytes);
    node.core().commitRanges(manifest);
  };

  const auto operationOwned = makeManifest(
    "no-receipt-store-operation-owned", "operation-no-receipt-store");
  commitCoreObject(operationOwned);
  BOOST_CHECK(node.core().get(operationOwned.objectName) == bytes);
  BOOST_CHECK_EXCEPTION(
    node.get(operationOwned.objectName), std::out_of_range,
    [] (const std::out_of_range& error) {
      return std::string(error.what()).find("repo-artifact-not-accepted:") == 0;
    });
  const auto visible = node.list();
  BOOST_CHECK(std::none_of(visible.begin(), visible.end(), [&] (const auto& manifest) {
    return manifest.objectName == operationOwned.objectName;
  }));

  const auto legacy = makeManifest("no-receipt-store-legacy", "");
  commitCoreObject(legacy);
  BOOST_CHECK(node.get(legacy.objectName) == bytes);
}

BOOST_AUTO_TEST_CASE(RecoveredSeedFailurePreservesPendingAttemptFacts)
{
  TempRoot temporary;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec202/early-seed/group";
  profile.syncPrefix = "/ndnsf/spec202/early-seed/sync";
  profile.userIdentity = "/test/user/spec202/early-seed";
  profile.providerIdentity = "/test/provider/spec202/early-seed";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec202/early-seed";
  profile.providerCount = 3;
  profile.providerCanActAsUser = true;
  const std::vector<std::string> operations{"STORE", "STATUS"};
  profile.serviceName = repoService(servicePrefix, "STORE");
  profile.additionalServices.push_back(repoService(servicePrefix, "STATUS"));
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  auto publisher = makeRepoPublisherUser(environment, 0, servicePrefix, operations);
  const std::vector<repo::RepoArtifactTarget> targets{
    {"/logical/early-seed", environment.provider(0).getName().toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)},
    {"/logical/early-B", environment.provider(1).getName().toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)},
    {"/logical/early-C", environment.provider(2).getName().toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)}};
  const auto storeService = repoService(servicePrefix, "STORE");
  auto stores = std::make_shared<std::atomic<unsigned>>(0);
  for (size_t index = 1; index < targets.size(); ++index) {
    environment.provider(index).addService(storeService,
      [] (const ndn_service_framework::RequestMessage&) {
        ndn_service_framework::ServiceProvider::AckDecision decision;
        decision.status = true;
        decision.message = "repo-ready";
        return decision;
      },
      [stores] (const ndn::Name&, const ndn::Name&, const ndn::Name&, const ndn::Name&,
                const ndn_service_framework::RequestMessage&) {
        stores->fetch_add(1);
        ndn_service_framework::ResponseMessage response;
        response.setStatus(false);
        response.setErrorInfo("unexpected STORE after seed failure");
        return response;
      });
  }
  repo::ArtifactLimits limits;
  repo::StorageCapability capability;
  capability.repoNode = targets[0].repoNode;
  capability.repoMode = "persistent";
  capability.freeBytes = 8 * 1024 * 1024;
  environment.enableProductionIngressForTest();
  const auto principal = environment.user().getName().toUri(ndn::name::UriFormat::ALTERNATE);
  for (const bool corrupt : {false, true}) {
    const auto label = corrupt ? "corrupt-seed" : "missing-seed";
    const auto root = temporary.path() / label;
    const auto objects = root / "objects";
    const auto database = root / "artifact-v2.sqlite";
    auto openNode = [&] {
      return std::make_shared<repo::RepoNode>(servicePrefix, capability,
        std::make_shared<repo::FilesystemRepoStoreBackend>(
          objects.string(), 1024 * 1024, 4096, label),
        targets[0].repoNode, targets[0].providerIdentity, database.string(), limits);
    };
    auto node = openNode();
    node->registerServices(environment.provider(0));
    const std::vector<uint8_t> bytes{0x73, 0x65, 0x65, 0x64};
    const auto reference = makeReference(label, bytes, profile.userIdentity);
    repo::PublishOperationIntent intent;
    intent.idempotencyKeyDigest = repo::digestPublishIdempotencyKey(label);
    intent.reference = reference;
    intent.generation = 1;
    intent.seed = targets[0];
    intent.consistency = "ALL";
    intent.targets = targets;
    intent.requestDigest = repo::makePublishRequestDigest(
      reference, intent.generation, intent.seed, intent.consistency, targets);
    const auto operationId = repo::makePublishOperationId(
      principal, intent.seed, intent.idempotencyKeyDigest);
    const auto intentJson = intent.toJson();
    const auto accepted = dispatchRepoRequest(environment.provider(0), environment.user().getName(),
      storeService, std::vector<uint8_t>(intentJson.begin(), intentJson.end()), label);
    BOOST_REQUIRE_MESSAGE(accepted.getStatus(), accepted.getErrorInfo());
    repo::ArtifactStoreRequest write;
    write.operationId = operationId;
    write.generation = 1;
    write.reference = reference;
    write.bytes = bytes;
    const auto committed = dispatchRepoRequest(environment.provider(0), environment.user().getName(),
      storeService, write.toWire(limits), std::string(label) + "-store");
    BOOST_REQUIRE_MESSAGE(committed.getStatus(), committed.getErrorInfo());
    const auto receiptWire = responseBytes(committed);
    const auto seedReceipt = repo::RepoArtifactCommitReceipt::fromJson(
      std::string(receiptWire.begin(), receiptWire.end()), limits).toJson();
    {
      repo::SqliteArtifactMetadataStore catalog(database.string(), true, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
      const auto operation = catalog.lookupPublishOperation(operationId, principal);
      BOOST_REQUIRE(operation);
      const auto interruptedAt = static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
      for (auto target : operation->status.targets) {
        if (target.target == targets[0]) continue;
        target.state = target.target == targets[1] ? "IN_FLIGHT" : "QUEUED";
        target.attemptCount = target.target == targets[1] ? 1 : 0;
        catalog.updatePublishOperationTarget(operationId, target, interruptedAt);
      }
    }
    releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *node);
    node.reset();
    const auto payload = committedPayloadPath(objects, reference);
    if (corrupt) writeFile(payload, {0x62, 0x61, 0x64, 0x21});
    else BOOST_REQUIRE(fs::remove(payload));
    node = openNode();
    node->registerServices(environment.provider(0), publisher, 5000, 20000);
    repo::SqliteArtifactMetadataStore catalog(database.string(), false, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
    environment.pumpUntilWithAttributeAuthority([&] {
      const auto operation = catalog.lookupPublishOperation(operationId, principal);
      return operation && operation->status.state == "FAILED";
    });
    const auto terminal = catalog.lookupPublishOperation(operationId, principal);
    BOOST_REQUIRE(terminal);
    BOOST_CHECK_EQUAL(terminal->status.state, "FAILED");
    for (const auto& target : terminal->status.targets) {
      if (target.target == targets[0]) {
        BOOST_CHECK_EQUAL(target.state, "COMMITTED");
        BOOST_REQUIRE(target.receipt);
        BOOST_CHECK_EQUAL(target.receipt->toJson(), seedReceipt);
      }
      else if (target.target == targets[1]) {
        BOOST_CHECK_EQUAL(target.state, "UNKNOWN");
        BOOST_CHECK_EQUAL(target.attemptCount, 1U);
        BOOST_CHECK_EQUAL(target.failureCode, "repo-target-outcome-unknown");
        BOOST_CHECK(!target.receipt);
      }
      else {
        BOOST_CHECK_EQUAL(target.state, "NOT_ATTEMPTED");
        BOOST_CHECK_EQUAL(target.attemptCount, 0U);
        BOOST_CHECK(target.failureCode.empty());
        BOOST_CHECK(!target.receipt);
      }
    }
    const auto aggregateJson = catalog.lookupAggregateReceipt(terminal->status.receiptId);
    BOOST_REQUIRE(aggregateJson);
    const auto aggregate = repo::ArtifactCommitReceipt::fromJson(*aggregateJson);
    BOOST_CHECK_EQUAL(aggregate.achievedReplicas, 1U);
    BOOST_REQUIRE_EQUAL(aggregate.replicaCommits.size(), targets.size());
    for (const auto& replica : aggregate.replicaCommits) {
      if (replica.repoNode == targets[1].repoNode) {
        BOOST_CHECK_EQUAL(replica.state, "FAILED");
        BOOST_CHECK_EQUAL(replica.failureReason, "repo-target-outcome-unknown");
      }
      if (replica.repoNode == targets[2].repoNode) {
        BOOST_CHECK_EQUAL(replica.state, "SKIPPED");
        BOOST_CHECK(replica.failureReason.empty());
      }
    }
    BOOST_CHECK_EQUAL(stores->load(), 0U);
    std::this_thread::sleep_for(50ms);
    const auto reread = catalog.lookupPublishOperation(operationId, principal);
    BOOST_REQUIRE(reread);
    BOOST_CHECK_EQUAL(reread->status.toJson(), terminal->status.toJson());
    const auto rereadAggregate = catalog.lookupAggregateReceipt(terminal->status.receiptId);
    BOOST_REQUIRE(rereadAggregate);
    BOOST_CHECK_EQUAL(*rereadAggregate, *aggregateJson);
    releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *node);
    node.reset();
  }
}

BOOST_AUTO_TEST_CASE(IsolatedSourceLossAfterReplicaStorePreservesLedger)
{
  TempRoot temporary;
  constexpr int recoveryAckMs = 8000;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  repo::ArtifactLimits artifactLimits;
  artifactLimits.maxChunkBytes = 4;
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec202/source-loss-isolated/group";
  profile.syncPrefix = "/ndnsf/spec202/source-loss-isolated/sync";
  profile.userIdentity = "/test/user/spec202/source-loss-isolated";
  profile.providerIdentity = "/test/provider/spec202/source-loss-isolated";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec202/source-loss-isolated";
  profile.providerCount = 3;
  profile.providerCanActAsUser = true;
  const std::vector<std::string> operations{
    "CAPABILITY", "STATUS", "STORE", "STORE_RANGE", "COMMIT_RANGES",
    "ABORT_RANGES", "STORE_MANIFEST", "INSERT", "DELETE", "FETCH", "FETCH_RANGE",
    "MANIFEST", "INVENTORY", "CATALOG_STATUS", "CATALOG_SNAPSHOT",
    "CATALOG_DELTA", "CATALOG_LOOKUP",
  };
  profile.serviceName = repoService(servicePrefix, operations.front());
  for (size_t index = 1; index < operations.size(); ++index) {
    profile.additionalServices.push_back(repoService(servicePrefix, operations[index]));
  }

  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  std::vector<std::shared_ptr<ndn_service_framework::ServiceUser>> publisherUsers;
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    publisherUsers.push_back(makeRepoPublisherUser(
      environment, index, servicePrefix, operations));
  }

  const std::string seedRepo = "/logical/spec202/source-loss-isolated-seed";
  const std::string replicaRepo = "/logical/spec202/source-loss-isolated-replica";
  const std::string unselectedRepo = "/logical/spec202/source-loss-isolated-unselected";
  const auto seedProvider = environment.provider(0).getName();
  const auto replicaProvider = environment.provider(1).getName();
  const auto unselectedProvider = environment.provider(2).getName();
  const repo::RepoArtifactTarget seed{
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  const repo::RepoArtifactTarget replica{
    replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  const repo::RepoArtifactTarget unselected{
    unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  const auto seedRoot = temporary.path() / "seed";
  const auto seedObjects = seedRoot / "objects";
  const auto seedDatabase = seedRoot / "artifact-v2.sqlite";
  const auto replicaRoot = temporary.path() / "replica";
  const auto replicaObjects = replicaRoot / "objects";
  const auto replicaDatabase = replicaRoot / "artifact-v2.sqlite";
  const auto unselectedRoot = temporary.path() / "unselected";
  const auto unselectedObjects = unselectedRoot / "objects";
  const auto unselectedDatabase = unselectedRoot / "artifact-v2.sqlite";
  repo::StorageCapability seedCapability;
  seedCapability.repoNode = seedRepo;
  seedCapability.repoMode = "persistent";
  seedCapability.freeBytes = 8 * 1024 * 1024;
  repo::StorageCapability replicaCapability = seedCapability;
  replicaCapability.repoNode = replicaRepo;

  auto replicaNode = std::make_shared<repo::RepoNode>(
    servicePrefix, replicaCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      replicaObjects.string(), 1024 * 1024, 4096, "spec192-recovery-replica"),
    replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), replicaDatabase.string(), artifactLimits);
  replicaNode->registerServices(environment.provider(1), publisherUsers[1], 1500, 8000);
  repo::StorageCapability unselectedCapability = seedCapability;
  unselectedCapability.repoNode = unselectedRepo;
  auto unselectedNode = std::make_shared<repo::RepoNode>(
    servicePrefix, unselectedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      unselectedObjects.string(), 1024 * 1024, 4096, "spec192-recovery-unselected"),
    unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE), unselectedDatabase.string(), artifactLimits);
  unselectedNode->registerServices(
    environment.provider(2), publisherUsers[2], 1500, 8000);
  BOOST_REQUIRE(unselectedNode);
  const auto storeService = repoService(servicePrefix, "STORE");
  repo::PersistentRepoClientConfig config;
  config.servicePrefix = servicePrefix;
  config.ackCollectionTimeMs = recoveryAckMs;
  config.requestTimeoutMs = 20000;
  config.limits = artifactLimits;
  auto recoveryStatusApi = repo::ArtifactRepositoryApi::makePersistent(environment.user(), config);
  auto sourceLossSeed = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      seedObjects.string(), 1024 * 1024, 4096, "spec202-source-loss-seed"),
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), seedDatabase.string(), artifactLimits);
  sourceLossSeed->registerServices(environment.provider(0));
  environment.enableProductionIngressForTest();
  environment.pumpUntilWithAttributeAuthority([&] {
    return std::all_of(publisherUsers.begin(), publisherUsers.end(), [] (const auto& user) {
      return user->isNacConsumerReadyForTest() && user->isNacProducerReadyForTest();
    });
  });
  const std::vector<uint8_t> lossBytes{0x6c, 0x6f, 0x73};
  const auto lossReference = makeReference("spec202-source-loss", lossBytes, profile.userIdentity);
  const auto lossSource = temporary.path() / "source-loss.bin";
  writeFile(lossSource, lossBytes);
  repo::SelectedRepoSet lossPlacement;
  lossPlacement.targets = {{seedRepo, seedProvider, servicePrefix},
                           {replicaRepo, replicaProvider, servicePrefix},
                           {unselectedRepo, unselectedProvider, servicePrefix}};
  lossPlacement.seedRepoId = seedRepo;
  lossPlacement.consistency = repo::RepoWriteConsistency::All;
  const auto lossHandle = runWithFacePump(environment, [&] {
    return recoveryStatusApi.beginPublishFile(lossSource.string(), lossReference,
      lossPlacement, "spec202-source-loss-key", 120000);
  });
  BOOST_REQUIRE_EQUAL(persistentReceiptRows(
    seedDatabase, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), lossReference), 1);
  const auto lossAccepted = runWithFacePump(environment, [&] {
    return recoveryStatusApi.getPublishStatus(lossHandle, 12000);
  });
  const auto acceptedSeed = std::find_if(lossAccepted.targets.begin(), lossAccepted.targets.end(),
    [&seed] (const auto& target) { return target.target == seed; });
  BOOST_REQUIRE(acceptedSeed != lossAccepted.targets.end());
  BOOST_REQUIRE(acceptedSeed->receipt);
  const auto acceptedSeedReceipt = acceptedSeed->receipt->toJson();

  struct HeldResponse
  {
    std::mutex mutex;
    std::condition_variable wake;
    bool entered = false;
    bool released = false;
    bool done = false;
    ndn::Name requestId;
  };
  auto held = std::make_shared<HeldResponse>();
  struct ReleaseAndDrain
  {
    std::shared_ptr<HeldResponse> state;
    std::function<void()> stopWorker;
    ~ReleaseAndDrain()
    {
      std::unique_lock<std::mutex> lock(state->mutex);
      state->released = true;
      state->wake.notify_all();
      state->wake.wait_for(lock, 12s, [&] { return !state->entered || state->done; });
      lock.unlock();
      try { stopWorker(); }
      catch (...) { BOOST_ERROR("source-loss seed cleanup failed while pumping Faces"); }
    }
  } releaseAndDrain{held, [&] {
    if (!sourceLossSeed)
      return;
    releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *sourceLossSeed);
    runWithFacePump(environment, [&] { sourceLossSeed.reset(); return true; });
  }};
  auto bStoreCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto cStoreCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto sourceRemoved = std::make_shared<std::atomic<bool>>(false);
  const auto lossPayload = committedPayloadPath(seedObjects, lossReference);
  const auto lossAck = [] (const ndn_service_framework::RequestMessage&) {
    ndn_service_framework::ServiceProvider::AckDecision decision;
    decision.status = true;
    decision.message = "repo-ready";
    return decision;
  };
  environment.provider(1).addService(storeService, lossAck,
    [held, bStoreCalls, sourceRemoved, lossPayload] (
      const ndn::Name&, const ndn::Name& provider, const ndn::Name& service,
      const ndn::Name& requestId,
      const ndn_service_framework::RequestMessage&) {
      bStoreCalls->fetch_add(1);
      std::error_code error;
      sourceRemoved->store(fs::remove(lossPayload, error) && !error);
      {
        std::unique_lock<std::mutex> lock(held->mutex);
        held->requestId = requestId;
        held->entered = true;
        held->wake.notify_all();
        held->wake.wait_for(lock, 10s, [&] { return held->released; });
        held->done = true;
        held->wake.notify_all();
      }
      ndn_service_framework::ResponseMessage response;
      response.setStatus(false);
      response.setErrorInfo("spec202-delayed-B-store-response");
      return response;
    });
  auto lateBObserved = std::make_shared<std::atomic<unsigned>>(0);
  auto& lossObserver = environment.userPubSub();
  const auto lossSubscription = lossObserver.subscribeToProducer(
    ndn::Name(replicaProvider).append("provider"),
    [held, lateBObserved, replicaProvider, storeService,
     requester = publisherUsers[0]->getName()] (
      const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      const auto response = ndn_service_framework::parseResponseNameV2(publication.name);
      std::lock_guard<std::mutex> lock(held->mutex);
      if (response && response->providerName == replicaProvider &&
          response->requesterName == requester && response->serviceName == storeService &&
          response->requestId == held->requestId) lateBObserved->fetch_add(1);
    }, false);
  ProducerSubscriptionGuard lossSubscriptionGuard(lossObserver, lossSubscription);
  environment.provider(2).addService(storeService, lossAck,
    [cStoreCalls] (const ndn::Name&, const ndn::Name& provider, const ndn::Name& service,
                  const ndn::Name& requestId, const ndn_service_framework::RequestMessage&) {
      cStoreCalls->fetch_add(1);
      ndn_service_framework::ResponseMessage response;
      response.setStatus(false);
      response.setErrorInfo("spec202-C-store-must-not-be-emitted");
      return response;
    });
  releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *sourceLossSeed);
  sourceLossSeed.reset();
  sourceLossSeed = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      seedObjects.string(), 1024 * 1024, 4096, "spec202-source-loss-recovered"),
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), seedDatabase.string(), artifactLimits);
  sourceLossSeed->registerServices(environment.provider(0), publisherUsers[0], 1500, 8000);
  const auto lossStatus = waitForTerminalPublish(
    environment, recoveryStatusApi, lossHandle);
  BOOST_CHECK_EQUAL(lossStatus.state, "FAILED");
  BOOST_CHECK(sourceRemoved->load());
  BOOST_CHECK_EQUAL(bStoreCalls->load(), 1U);
  BOOST_CHECK_EQUAL(cStoreCalls->load(), 0U);
  for (const auto& target : lossStatus.targets) {
    if (target.target == seed) {
      BOOST_CHECK_EQUAL(target.state, "COMMITTED");
      BOOST_REQUIRE(target.receipt);
      BOOST_CHECK_EQUAL(target.receipt->toJson(), acceptedSeedReceipt);
    }
    else if (target.target == replica) {
      BOOST_CHECK_EQUAL(target.state, "UNKNOWN");
      BOOST_CHECK_EQUAL(target.failureCode, "repo-target-outcome-unknown");
      BOOST_CHECK_EQUAL(target.attemptCount, 1U);
      BOOST_CHECK(!target.receipt);
    }
    else {
      BOOST_CHECK(target.target == unselected);
      BOOST_CHECK_EQUAL(target.state, "FAILED");
      BOOST_CHECK_EQUAL(target.failureCode, "repo-seed-source-invalid");
      BOOST_CHECK_EQUAL(target.attemptCount, 1U);
      BOOST_CHECK(!target.receipt);
    }
  }
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    replicaDatabase, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), lossReference), 0);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    unselectedDatabase, unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE), lossReference), 0);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    seedDatabase, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), lossReference), 1);
  repo::SqliteArtifactMetadataStore lossCatalog(seedDatabase.string(), false, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
  const auto lossAggregate = lossCatalog.lookupAggregateReceipt(lossStatus.receiptId);
  BOOST_REQUIRE(lossAggregate);
  const auto aggregate = repo::ArtifactCommitReceipt::fromJson(*lossAggregate);
  const auto failedB = std::find_if(aggregate.replicaCommits.begin(), aggregate.replicaCommits.end(),
    [&replicaRepo] (const auto& target) { return target.repoNode == replicaRepo; });
  BOOST_REQUIRE(failedB != aggregate.replicaCommits.end());
  BOOST_CHECK_EQUAL(failedB->state, "FAILED");
  BOOST_CHECK_EQUAL(failedB->failureReason, "repo-target-outcome-unknown");
  {
    std::lock_guard<std::mutex> lock(held->mutex);
    held->released = true;
    held->wake.notify_all();
  }
  environment.pumpUntilWithAttributeAuthority([&] {
    return lateBObserved->load() != 0;
  });
  BOOST_CHECK_EQUAL(lateBObserved->load(), 1U);
  const auto lossReread = runWithFacePump(environment, [&] {
    return recoveryStatusApi.getPublishStatus(lossHandle, 12000);
  });
  BOOST_CHECK_EQUAL(lossReread.toJson(), lossStatus.toJson());
  BOOST_CHECK(lossCatalog.lookupAggregateReceipt(lossStatus.receiptId) == lossAggregate);
}


BOOST_AUTO_TEST_CASE(RecoveredPendingPublishTargetGetsOneDurableReceipt)
{
  TempRoot temporary;
  constexpr int recoveryAckMs = 8000;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  repo::ArtifactLimits artifactLimits;
  artifactLimits.maxChunkBytes = 4;
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec192/recovery/group";
  profile.syncPrefix = "/ndnsf/spec192/recovery/sync";
  profile.userIdentity = "/test/user/spec192/recovery";
  profile.providerIdentity = "/test/provider/spec192/recovery";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec192/recovery";
  profile.providerCount = 3;
  profile.providerCanActAsUser = true;
  const std::vector<std::string> operations{
    "CAPABILITY", "STATUS", "STORE", "STORE_RANGE", "COMMIT_RANGES",
    "ABORT_RANGES", "STORE_MANIFEST", "INSERT", "DELETE", "FETCH", "FETCH_RANGE",
    "MANIFEST", "INVENTORY", "CATALOG_STATUS", "CATALOG_SNAPSHOT",
    "CATALOG_DELTA", "CATALOG_LOOKUP",
  };
  profile.serviceName = repoService(servicePrefix, operations.front());
  for (size_t index = 1; index < operations.size(); ++index) {
    profile.additionalServices.push_back(repoService(servicePrefix, operations[index]));
  }

  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  std::vector<std::shared_ptr<ndn_service_framework::ServiceUser>> publisherUsers;
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    publisherUsers.push_back(makeRepoPublisherUser(
      environment, index, servicePrefix, operations));
  }

  const std::string seedRepo = "/logical/spec192/recovery-seed";
  const std::string replicaRepo = "/logical/spec192/recovery-replica";
  const std::string unselectedRepo = "/logical/spec192/recovery-unselected";
  const auto seedProvider = environment.provider(0).getName();
  const auto replicaProvider = environment.provider(1).getName();
  const auto unselectedProvider = environment.provider(2).getName();
  const repo::RepoArtifactTarget seed{
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  const repo::RepoArtifactTarget replica{
    replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  const repo::RepoArtifactTarget unselected{
    unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  const auto seedRoot = temporary.path() / "seed";
  const auto seedObjects = seedRoot / "objects";
  const auto seedDatabase = seedRoot / "artifact-v2.sqlite";
  const auto replicaRoot = temporary.path() / "replica";
  const auto replicaObjects = replicaRoot / "objects";
  const auto replicaDatabase = replicaRoot / "artifact-v2.sqlite";
  const auto unselectedRoot = temporary.path() / "unselected";
  const auto unselectedObjects = unselectedRoot / "objects";
  const auto unselectedDatabase = unselectedRoot / "artifact-v2.sqlite";
  repo::StorageCapability seedCapability;
  seedCapability.repoNode = seedRepo;
  seedCapability.repoMode = "persistent";
  seedCapability.freeBytes = 8 * 1024 * 1024;
  repo::StorageCapability replicaCapability = seedCapability;
  replicaCapability.repoNode = replicaRepo;

  auto replicaNode = std::make_shared<repo::RepoNode>(
    servicePrefix, replicaCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      replicaObjects.string(), 1024 * 1024, 4096, "spec192-recovery-replica"),
    replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), replicaDatabase.string(), artifactLimits);
  replicaNode->registerServices(environment.provider(1), publisherUsers[1], recoveryAckMs, 20000);
  repo::StorageCapability unselectedCapability = seedCapability;
  unselectedCapability.repoNode = unselectedRepo;
  auto unselectedNode = std::make_shared<repo::RepoNode>(
    servicePrefix, unselectedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      unselectedObjects.string(), 1024 * 1024, 4096, "spec192-recovery-unselected"),
    unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE), unselectedDatabase.string(), artifactLimits);
  unselectedNode->registerServices(
    environment.provider(2), publisherUsers[2], recoveryAckMs, 20000);
  BOOST_REQUIRE(unselectedNode);
  auto seedNode = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      seedObjects.string(), 1024 * 1024, 4096, "spec192-recovery-seed"),
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), seedDatabase.string(), artifactLimits);
  seedNode->registerServices(environment.provider(0));

  environment.enableProductionIngressForTest();
  environment.pumpUntilWithAttributeAuthority([&] {
    return std::all_of(publisherUsers.begin(), publisherUsers.end(), [] (const auto& user) {
      return user->isNacConsumerReadyForTest() && user->isNacProducerReadyForTest();
    });
  });

  const std::vector<uint8_t> bytes{0x53, 0x70, 0x65, 0x63};
  auto reference = makeReference("restart-pending-target", bytes, profile.userIdentity);
  const auto canonicalDigest = reference.contentDigest;
  std::transform(reference.contentDigest.begin(), reference.contentDigest.end(),
                 reference.contentDigest.begin(), [] (char value) {
    return value >= 'a' && value <= 'f' ? static_cast<char>(value - 'a' + 'A') : value;
  });
  BOOST_REQUIRE(reference.contentDigest != canonicalDigest);
  const std::string idempotencyKey = "spec192-recovery-pending-target-key";
  repo::PublishOperationIntent intent;
  intent.idempotencyKeyDigest = repo::digestPublishIdempotencyKey(idempotencyKey);
  intent.reference = reference;
  intent.generation = 1;
  intent.seed = seed;
  intent.consistency = "ALL";
  intent.targets = {seed, replica};
  BOOST_CHECK(std::find(intent.targets.begin(), intent.targets.end(), unselected) ==
              intent.targets.end());
  intent.requestDigest = repo::makePublishRequestDigest(
    reference, intent.generation, seed, intent.consistency, intent.targets);
  const auto submittingPrincipal = environment.user().getName().toUri(ndn::name::UriFormat::ALTERNATE);
  const auto operationId = repo::makePublishOperationId(
    submittingPrincipal, seed, intent.idempotencyKeyDigest);

  const auto intentJson = intent.toJson();
  const std::vector<uint8_t> intentWire(intentJson.begin(), intentJson.end());
  const auto storeService = repoService(servicePrefix, "STORE");
  const auto storeRangeService = repoService(servicePrefix, "STORE_RANGE");
  const auto commitRangesService = repoService(servicePrefix, "COMMIT_RANGES");
  const auto abortRangesService = repoService(servicePrefix, "ABORT_RANGES");
  const auto fetchService = repoService(servicePrefix, "FETCH");
  const auto fetchRangeService = repoService(servicePrefix, "FETCH_RANGE");
  const auto manifestService = repoService(servicePrefix, "MANIFEST");
  const auto inventoryService = repoService(servicePrefix, "INVENTORY");
  const auto catalogSnapshotService = repoService(servicePrefix, "CATALOG_SNAPSHOT");
  const auto catalogDeltaService = repoService(servicePrefix, "CATALOG_DELTA");
  const auto catalogLookupService = repoService(servicePrefix, "CATALOG_LOOKUP");
  const auto catalogStatusService = repoService(servicePrefix, "CATALOG_STATUS");
  const auto storeManifestService = repoService(servicePrefix, "STORE_MANIFEST");
  const auto insertService = repoService(servicePrefix, "INSERT");
  const auto deleteService = repoService(servicePrefix, "DELETE");
  const std::vector<uint8_t> unacceptedBytes{0x75, 0x6e, 0x61, 0x75};
  const auto unacceptedReference = makeReference(
    "matching-owner-without-journal", unacceptedBytes, profile.userIdentity);
  const auto verifyUnacceptedSeedState = [&] {
    const auto objectName = repo::artifactStorageObjectName(unacceptedReference);
    BOOST_CHECK(!seedNode->core().has(objectName));
    BOOST_CHECK(!fs::exists(committedPayloadPath(seedObjects, unacceptedReference)));
    BOOST_CHECK_EQUAL(repoManifestCount(seedObjects), 0U);
    BOOST_CHECK_EQUAL(persistentReceiptRows(
      seedDatabase, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), unacceptedReference), 0);
    repo::SqliteArtifactMetadataStore catalog(seedDatabase.string(), false, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
    BOOST_CHECK(!catalog.lookupPersistentLocation(
      unacceptedReference, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), 0));
  };
  repo::ArtifactStoreRequest unacceptedStore;
  unacceptedStore.operationId = repo::makePublishOperationId(
    submittingPrincipal, seed,
    repo::digestPublishIdempotencyKey("spec192-unaccepted-owner-key"));
  unacceptedStore.generation = 1;
  unacceptedStore.reference = unacceptedReference;
  unacceptedStore.bytes = unacceptedBytes;
  const auto makeArtifactManifestForWrite = [] (
      const repo::ArtifactReference& reference, const std::string& operationId,
      uint64_t generation) {
    repo::RepoObjectManifest manifest;
    manifest.objectName = repo::artifactStorageObjectName(reference);
    manifest.objectType = "artifact-v2-bytes";
    manifest.sha256 = reference.contentDigest;
    std::transform(manifest.sha256.begin(), manifest.sha256.end(),
                   manifest.sha256.begin(), [] (char value) {
      return value >= 'A' && value <= 'F' ? static_cast<char>(value - 'A' + 'a') : value;
    });
    manifest.size = reference.sizeBytes;
    manifest.segmentCount = 1;
    manifest.replicationFactor = 1;
    manifest.policyEpoch = reference.policyEpoch;
    manifest.generation = generation;
    manifest.writeConsistency = "ONE";
    manifest.requiredWriteAcks = 1;
    manifest.operationId = operationId;
    manifest.lifecycleState = "COMMITTED";
    return manifest;
  };
  const auto unacceptedManifest = makeArtifactManifestForWrite(
    unacceptedReference, unacceptedStore.operationId, unacceptedStore.generation);
  const auto dispatchUnaccepted = [&] (const ndn::Name& service,
                                       const std::vector<uint8_t>& wire,
                                       const std::string& requestId) {
    return runWithFacePump(environment, [&] {
      return dispatchRepoRequest(environment.provider(0), environment.user().getName(),
                                 service, wire, requestId);
    });
  };
  size_t readProbeSequence = 0;
  const auto assertArtifactVisibility = [&] (
      repo::RepoNode& node, size_t providerIndex,
      const repo::RepoObjectManifest& manifest,
      const std::vector<uint8_t>& expectedBytes, bool visible,
      const std::string& label) {
    const auto objectName = manifest.objectName;
    const auto objectNameWire = repo::toBytes(objectName);
    const auto request = [&] (const ndn::Name& service,
                              const std::vector<uint8_t>& payload,
                              const std::string& suffix) {
      return dispatchRepoRequest(
        environment.provider(providerIndex), environment.user().getName(), service,
        payload, label + "-" + suffix + "-" + std::to_string(readProbeSequence++));
    };
    const auto checkRead = [&] (const ndn_service_framework::ResponseMessage& response,
                                const std::vector<uint8_t>& expected,
                                const std::string& suffix) {
      if (visible) {
        BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
        BOOST_CHECK(responseBytes(response) == expected);
      }
      else {
        BOOST_CHECK_MESSAGE(!response.getStatus(), suffix + ": " + response.getErrorInfo());
      }
    };
    const auto checkListed = [&] (const ndn_service_framework::ResponseMessage& response,
                                  const std::string& suffix) {
      BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
      const auto payload = responseBytes(response);
      const std::string json(payload.begin(), payload.end());
      BOOST_CHECK_MESSAGE((json.find(objectName) != std::string::npos) == visible,
                          suffix + " visibility differs");
    };
    const auto rejectNotAccepted = [] (const std::exception& error) {
      return std::string(error.what()).find("repo-artifact-not-accepted:") !=
             std::string::npos;
    };

    // The RepoCore object is deliberately present at this crash boundary;
    // public Persistent Repo reads must wait for its local durable receipt.
    BOOST_CHECK(node.core().get(objectName) == expectedBytes);
    if (visible) {
      BOOST_CHECK(node.get(objectName) == expectedBytes);
      BOOST_CHECK(node.getRange(objectName, {0, expectedBytes.size()}) == expectedBytes);
      BOOST_CHECK_EQUAL(node.getManifest(objectName).objectName, objectName);
    }
    else {
      BOOST_CHECK_EXCEPTION(node.get(objectName), std::out_of_range, rejectNotAccepted);
      BOOST_CHECK_EXCEPTION((node.getRange(objectName, {0, expectedBytes.size()})),
                            std::out_of_range, rejectNotAccepted);
      BOOST_CHECK_EXCEPTION(node.getManifest(objectName),
                            std::out_of_range, rejectNotAccepted);
    }
    const auto localManifests = node.list();
    const auto localEntry = std::find_if(localManifests.begin(), localManifests.end(),
      [&objectName] (const auto& item) { return item.objectName == objectName; });
    BOOST_CHECK_EQUAL(localEntry != localManifests.end(), visible);

    checkRead(request(fetchService, objectNameWire, "fetch"), expectedBytes, "fetch");
    checkRead(request(fetchRangeService,
                      repo::encodeRangeReadRequest(objectName, {0, expectedBytes.size()}),
                      "fetch-range"), expectedBytes, "fetch-range");
    const auto manifestResponse = request(manifestService, objectNameWire, "manifest");
    if (visible) {
      BOOST_REQUIRE_MESSAGE(manifestResponse.getStatus(), manifestResponse.getErrorInfo());
      const auto payload = responseBytes(manifestResponse);
      const std::string json(payload.begin(), payload.end());
      BOOST_CHECK(json.find(objectName) != std::string::npos);
    }
    else {
      BOOST_CHECK_MESSAGE(!manifestResponse.getStatus(), manifestResponse.getErrorInfo());
    }
    checkListed(request(inventoryService, {}, "inventory"), "inventory");
    checkListed(request(catalogSnapshotService, {}, "catalog-snapshot"),
                "catalog-snapshot");
    checkListed(request(catalogDeltaService, repo::toBytes("0"), "catalog-delta"),
                "catalog-delta");
    const auto lookupResponse = request(catalogLookupService, objectNameWire,
                                        "catalog-lookup");
    if (visible) {
      BOOST_REQUIRE_MESSAGE(lookupResponse.getStatus(), lookupResponse.getErrorInfo());
      const auto payload = responseBytes(lookupResponse);
      const std::string json(payload.begin(), payload.end());
      BOOST_CHECK(json.find(objectName) != std::string::npos);
    }
    else {
      BOOST_CHECK_MESSAGE(!lookupResponse.getStatus(), lookupResponse.getErrorInfo());
    }
    const auto catalogStatusResponse = request(
      catalogStatusService, {}, "catalog-status");
    BOOST_REQUIRE_MESSAGE(catalogStatusResponse.getStatus(),
                          catalogStatusResponse.getErrorInfo());
    const auto catalogStatusPayload = responseBytes(catalogStatusResponse);
    const std::string catalogStatusJson(
      catalogStatusPayload.begin(), catalogStatusPayload.end());
    const auto expectedVisibleCount = "\"objectCount\":" +
      std::to_string(node.list().size());
    BOOST_CHECK_MESSAGE(catalogStatusJson.find(expectedVisibleCount) != std::string::npos,
                        "catalog status count differs from the visible local listing");
  };
  auto denied = dispatchUnaccepted(
    storeService, unacceptedStore.toWire(artifactLimits), "unaccepted-owner-store");
  BOOST_CHECK_MESSAGE(!denied.getStatus(), denied.getErrorInfo());
  verifyUnacceptedSeedState();
  const auto seedStagingDirectory = seedObjects / "staging";
  if (fs::exists(seedStagingDirectory)) {
    BOOST_CHECK(fs::is_empty(seedStagingDirectory));
  }
  const std::vector<uint8_t> firstHalf(
    unacceptedBytes.begin(), unacceptedBytes.begin() + 2);
  const std::vector<uint8_t> secondHalf(
    unacceptedBytes.begin() + 2, unacceptedBytes.end());
  seedNode->core().putRange(
    unacceptedManifest, repo::RepoByteRange{0, firstHalf.size()}, firstHalf);
  repo::FilesystemArtifactPayloadStore seedPayloadStore(seedObjects.string());
  const repo::ArtifactByteRange fullUnacceptedRange{0, unacceptedBytes.size()};
  const auto stagedBytesBefore = seedPayloadStore.readRange(
    unacceptedReference, unacceptedStore.generation, fullUnacceptedRange);
  const auto stagedRangesBefore = seedPayloadStore.verifiedRanges(
    unacceptedReference, unacceptedStore.generation);
  BOOST_REQUIRE_EQUAL(stagedRangesBefore.size(), 1U);
  BOOST_CHECK_EQUAL(stagedRangesBefore.front().offsetBytes, 0U);
  BOOST_CHECK_EQUAL(stagedRangesBefore.front().lengthBytes, firstHalf.size());
  BOOST_CHECK(stagedBytesBefore == std::vector<uint8_t>(
    {firstHalf[0], firstHalf[1], 0, 0}));
  repo::ArtifactRangeWriteRequest unacceptedRange;
  unacceptedRange.operationId = unacceptedStore.operationId;
  unacceptedRange.generation = unacceptedStore.generation;
  unacceptedRange.reference = unacceptedReference;
  unacceptedRange.offsetBytes = firstHalf.size();
  unacceptedRange.lengthBytes = secondHalf.size();
  unacceptedRange.bytes = secondHalf;
  denied = dispatchUnaccepted(
    storeRangeService, unacceptedRange.toWire(artifactLimits), "unaccepted-owner-range");
  BOOST_CHECK_MESSAGE(!denied.getStatus(), denied.getErrorInfo());
  verifyUnacceptedSeedState();
  const auto stagedBytesAfter = seedPayloadStore.readRange(
    unacceptedReference, unacceptedStore.generation, fullUnacceptedRange);
  const auto stagedRangesAfter = seedPayloadStore.verifiedRanges(
    unacceptedReference, unacceptedStore.generation);
  BOOST_CHECK(stagedBytesAfter == stagedBytesBefore);
  BOOST_REQUIRE_EQUAL(stagedRangesAfter.size(), stagedRangesBefore.size());
  BOOST_CHECK_EQUAL(stagedRangesAfter.front().offsetBytes,
                    stagedRangesBefore.front().offsetBytes);
  BOOST_CHECK_EQUAL(stagedRangesAfter.front().lengthBytes,
                    stagedRangesBefore.front().lengthBytes);
  seedNode->core().abortRanges(unacceptedManifest.objectName);
  seedNode->core().putRange(
    unacceptedManifest, repo::RepoByteRange{0, unacceptedBytes.size()}, unacceptedBytes);
  const auto unacceptedFullBytesBefore = seedPayloadStore.readRange(
    unacceptedReference, unacceptedStore.generation, fullUnacceptedRange);
  const auto unacceptedFullRangesBefore = seedPayloadStore.verifiedRanges(
    unacceptedReference, unacceptedStore.generation);
  BOOST_REQUIRE_EQUAL(unacceptedFullRangesBefore.size(), 1U);
  BOOST_CHECK_EQUAL(unacceptedFullRangesBefore.front().offsetBytes, 0U);
  BOOST_CHECK_EQUAL(unacceptedFullRangesBefore.front().lengthBytes, unacceptedBytes.size());
  repo::ArtifactRangeCommitRequest unacceptedCommit;
  unacceptedCommit.operationId = unacceptedStore.operationId;
  unacceptedCommit.generation = unacceptedStore.generation;
  unacceptedCommit.reference = unacceptedReference;
  denied = dispatchUnaccepted(
    commitRangesService, unacceptedCommit.toWire(artifactLimits), "unaccepted-owner-commit");
  BOOST_CHECK_MESSAGE(!denied.getStatus(), denied.getErrorInfo());
  verifyUnacceptedSeedState();
  const auto unacceptedFullBytesAfter = seedPayloadStore.readRange(
    unacceptedReference, unacceptedStore.generation, fullUnacceptedRange);
  const auto unacceptedFullRangesAfter = seedPayloadStore.verifiedRanges(
    unacceptedReference, unacceptedStore.generation);
  BOOST_CHECK(unacceptedFullBytesAfter == unacceptedFullBytesBefore);
  BOOST_REQUIRE_EQUAL(unacceptedFullRangesAfter.size(), unacceptedFullRangesBefore.size());
  BOOST_CHECK_EQUAL(unacceptedFullRangesAfter.front().offsetBytes,
                    unacceptedFullRangesBefore.front().offsetBytes);
  BOOST_CHECK_EQUAL(unacceptedFullRangesAfter.front().lengthBytes,
                    unacceptedFullRangesBefore.front().lengthBytes);
  seedNode->core().abortRanges(unacceptedManifest.objectName);

  const auto makeLegacyManifest = [] (const repo::ArtifactReference& reference,
                                      const std::string& operationId) {
    repo::RepoObjectManifest manifest;
    manifest.objectName = repo::artifactStorageObjectName(reference);
    manifest.objectType = "artifact-v2-bytes";
    manifest.sha256 = reference.contentDigest;
    manifest.size = reference.sizeBytes;
    manifest.generation = 1;
    manifest.operationId = operationId;
    manifest.policyEpoch = reference.policyEpoch;
    return manifest;
  };
  const auto dispatchLegacyMutation = [&] (const ndn::Name& service,
                                            const std::vector<uint8_t>& wire,
                                            const std::string& requestId) {
    return dispatchRepoRequest(environment.provider(2), environment.user().getName(),
                               service, wire, requestId);
  };

  // Persistent artifact bytes are writable only through the journal-bound
  // artifact envelopes. Exercise each exposed generic Repo mutation against
  // the production handlers, using the exact object names the artifact API
  // derives so a legacy request cannot bypass receipt ownership.
  const auto legacyStoreReference = makeReference("legacy-generic-store", unacceptedBytes, profile.userIdentity);
  const auto legacyStoreManifest = makeLegacyManifest(
    legacyStoreReference, "spec192-legacy-store");
  denied = dispatchLegacyMutation(
    storeService, repo::encodeStoreRequest(legacyStoreManifest, unacceptedBytes),
    "legacy-generic-store");
  BOOST_CHECK_MESSAGE(!denied.getStatus(), denied.getErrorInfo());
  BOOST_CHECK(!unselectedNode->core().has(legacyStoreManifest.objectName));

  const auto legacyRangeReference = makeReference("legacy-generic-range", unacceptedBytes, profile.userIdentity);
  const auto legacyRangeManifest = makeLegacyManifest(
    legacyRangeReference, "spec192-legacy-range");
  const std::vector<uint8_t> rangeFirstHalf(
    unacceptedBytes.begin(), unacceptedBytes.begin() + 2);
  const std::vector<uint8_t> rangeSecondHalf(
    unacceptedBytes.begin() + 2, unacceptedBytes.end());
  unselectedNode->core().putRange(
    legacyRangeManifest, repo::RepoByteRange{0, rangeFirstHalf.size()}, rangeFirstHalf);
  denied = dispatchLegacyMutation(
    storeRangeService,
    repo::encodeRangeWriteRequest(
      legacyRangeManifest,
      repo::RepoByteRange{rangeFirstHalf.size(), rangeSecondHalf.size()}, rangeSecondHalf),
    "legacy-generic-range");
  BOOST_CHECK_MESSAGE(!denied.getStatus(), denied.getErrorInfo());
  BOOST_CHECK_THROW(unselectedNode->core().getRange(
    legacyRangeManifest.objectName, repo::RepoByteRange{0, unacceptedBytes.size()}),
    std::exception);
  unselectedNode->core().abortRanges(legacyRangeManifest.objectName);

  const auto legacyCommitReference = makeReference("legacy-generic-commit", unacceptedBytes, profile.userIdentity);
  const auto legacyCommitManifest = makeLegacyManifest(
    legacyCommitReference, "spec192-legacy-commit");
  repo::FilesystemArtifactPayloadStore legacyCommitPayloadStore(
    unselectedObjects.string());
  const repo::ArtifactByteRange legacyCommitRange{
    0, legacyCommitReference.sizeBytes};
  unselectedNode->core().putRange(
    legacyCommitManifest, repo::RepoByteRange{0, unacceptedBytes.size()}, unacceptedBytes);
  const auto legacyStagedBytesBefore = legacyCommitPayloadStore.readRange(
    legacyCommitReference, legacyCommitManifest.generation, legacyCommitRange);
  const auto legacyStagedRangesBefore = legacyCommitPayloadStore.verifiedRanges(
    legacyCommitReference, legacyCommitManifest.generation);
  BOOST_REQUIRE(legacyStagedBytesBefore == unacceptedBytes);
  BOOST_REQUIRE_EQUAL(legacyStagedRangesBefore.size(), 1U);
  BOOST_REQUIRE_EQUAL(legacyStagedRangesBefore.front().offsetBytes, 0U);
  BOOST_REQUIRE_EQUAL(legacyStagedRangesBefore.front().lengthBytes,
                      legacyCommitReference.sizeBytes);
  denied = dispatchLegacyMutation(
    commitRangesService, repo::encodeManifestRequest(legacyCommitManifest),
    "legacy-generic-commit");
  BOOST_CHECK_MESSAGE(!denied.getStatus(), denied.getErrorInfo());
  BOOST_CHECK(!unselectedNode->core().has(legacyCommitManifest.objectName));
  const auto legacyStagedBytesAfter = legacyCommitPayloadStore.readRange(
    legacyCommitReference, legacyCommitManifest.generation, legacyCommitRange);
  const auto legacyStagedRangesAfter = legacyCommitPayloadStore.verifiedRanges(
    legacyCommitReference, legacyCommitManifest.generation);
  BOOST_CHECK(legacyStagedBytesAfter == legacyStagedBytesBefore);
  BOOST_REQUIRE_EQUAL(legacyStagedRangesAfter.size(), legacyStagedRangesBefore.size());
  BOOST_CHECK_EQUAL(legacyStagedRangesAfter.front().offsetBytes,
                    legacyStagedRangesBefore.front().offsetBytes);
  BOOST_CHECK_EQUAL(legacyStagedRangesAfter.front().lengthBytes,
                    legacyStagedRangesBefore.front().lengthBytes);
  unselectedNode->core().abortRanges(legacyCommitManifest.objectName);

  const auto legacyAbortReference = makeReference("legacy-generic-abort", unacceptedBytes, profile.userIdentity);
  const auto legacyAbortManifest = makeLegacyManifest(
    legacyAbortReference, "spec192-legacy-abort");
  repo::FilesystemArtifactPayloadStore legacyAbortPayloadStore(
    unselectedObjects.string());
  const repo::ArtifactByteRange legacyAbortRange{
    0, legacyAbortReference.sizeBytes};
  unselectedNode->core().putRange(
    legacyAbortManifest, repo::RepoByteRange{0, unacceptedBytes.size()}, unacceptedBytes);
  const auto legacyAbortStagedBytesBefore = legacyAbortPayloadStore.readRange(
    legacyAbortReference, legacyAbortManifest.generation, legacyAbortRange);
  const auto legacyAbortStagedRangesBefore = legacyAbortPayloadStore.verifiedRanges(
    legacyAbortReference, legacyAbortManifest.generation);
  BOOST_REQUIRE(legacyAbortStagedBytesBefore == unacceptedBytes);
  BOOST_REQUIRE_EQUAL(legacyAbortStagedRangesBefore.size(), 1U);
  BOOST_REQUIRE_EQUAL(legacyAbortStagedRangesBefore.front().offsetBytes, 0U);
  BOOST_REQUIRE_EQUAL(legacyAbortStagedRangesBefore.front().lengthBytes,
                      legacyAbortReference.sizeBytes);
  denied = dispatchLegacyMutation(
    abortRangesService, repo::encodeRangeAbortRequest(legacyAbortManifest.objectName),
    "legacy-generic-abort");
  BOOST_CHECK_MESSAGE(!denied.getStatus(), denied.getErrorInfo());
  const auto legacyAbortStagedBytesAfter = legacyAbortPayloadStore.readRange(
    legacyAbortReference, legacyAbortManifest.generation, legacyAbortRange);
  const auto legacyAbortStagedRangesAfter = legacyAbortPayloadStore.verifiedRanges(
    legacyAbortReference, legacyAbortManifest.generation);
  BOOST_CHECK(legacyAbortStagedBytesAfter == legacyAbortStagedBytesBefore);
  BOOST_REQUIRE_EQUAL(legacyAbortStagedRangesAfter.size(),
                      legacyAbortStagedRangesBefore.size());
  BOOST_CHECK_EQUAL(legacyAbortStagedRangesAfter.front().offsetBytes,
                    legacyAbortStagedRangesBefore.front().offsetBytes);
  BOOST_CHECK_EQUAL(legacyAbortStagedRangesAfter.front().lengthBytes,
                    legacyAbortStagedRangesBefore.front().lengthBytes);
  unselectedNode->core().abortRanges(legacyAbortManifest.objectName);

  const auto legacyManifestReference = makeReference(
    "legacy-generic-manifest", unacceptedBytes, profile.userIdentity);
  auto legacyManifest = makeLegacyManifest(
    legacyManifestReference, "spec192-legacy-manifest");
  // If the persistent network guard is missing, this valid metadata-only
  // manifest must be accepted by the backing store, making the no-write
  // oracle exercise the guard rather than payload validation.
  legacyManifest.segmentCount = 2;
  const auto manifestsBeforeLegacyManifest = repoManifestCount(unselectedObjects);
  BOOST_CHECK(!unselectedNode->core().has(legacyManifest.objectName));
  denied = dispatchLegacyMutation(
    storeManifestService, repo::encodeManifestRequest(legacyManifest),
    "legacy-generic-manifest");
  BOOST_CHECK_MESSAGE(!denied.getStatus(), denied.getErrorInfo());
  BOOST_CHECK(!unselectedNode->core().has(legacyManifest.objectName));
  BOOST_CHECK_EQUAL(repoManifestCount(unselectedObjects), manifestsBeforeLegacyManifest);

  const auto legacyInsertReference = makeReference("legacy-generic-insert", unacceptedBytes, profile.userIdentity);
  repo::RepoDataReference dataReference;
  dataReference.objectName = repo::artifactStorageObjectName(legacyInsertReference);
  dataReference.dataPrefix = "/spec192/legacy-source";
  dataReference.firstSegment = 0;
  dataReference.finalSegment = 0;
  dataReference.hasFinalSegment = true;
  denied = dispatchLegacyMutation(
    insertService, repo::encodeDataReferenceRequest(dataReference),
    "legacy-generic-insert");
  BOOST_CHECK_MESSAGE(!denied.getStatus(), denied.getErrorInfo());

  const auto legacyDeleteReference = makeReference("legacy-generic-delete", unacceptedBytes, profile.userIdentity);
  const auto legacyDeleteName = repo::artifactStorageObjectName(legacyDeleteReference);
  unselectedNode->core().put(legacyDeleteName, unacceptedBytes,
                             "artifact-v2-bytes", 1, legacyDeleteReference.policyEpoch);
  denied = dispatchLegacyMutation(
    deleteService, repo::toBytes(legacyDeleteName), "legacy-generic-delete");
  BOOST_CHECK_MESSAGE(!denied.getStatus(), denied.getErrorInfo());
  BOOST_CHECK(unselectedNode->core().has(legacyDeleteName));
  (void)unselectedNode->core().handleDelete(repo::toBytes(legacyDeleteName));

  BOOST_CHECK_EQUAL(persistentReceiptRows(
    unselectedDatabase, unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    legacyStoreReference), 0);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    unselectedDatabase, unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    legacyRangeReference), 0);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    unselectedDatabase, unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    legacyCommitReference), 0);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    unselectedDatabase, unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    legacyAbortReference), 0);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    unselectedDatabase, unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    legacyManifestReference), 0);
  BOOST_CHECK(!fs::exists(committedPayloadPath(unselectedObjects, legacyStoreReference)));
  BOOST_CHECK(!fs::exists(committedPayloadPath(unselectedObjects, legacyRangeReference)));
  BOOST_CHECK(!fs::exists(committedPayloadPath(unselectedObjects, legacyCommitReference)));
  BOOST_CHECK(!fs::exists(committedPayloadPath(unselectedObjects, legacyAbortReference)));
  const auto stagingDirectory = unselectedObjects / "staging";
  if (fs::exists(stagingDirectory)) {
    BOOST_CHECK(fs::is_empty(stagingDirectory));
  }
  const auto acceptedResponse = dispatchRepoRequest(
    environment.provider(0), environment.user().getName(), storeService,
    intentWire, "recovery-publish-intent");
  BOOST_REQUIRE_MESSAGE(acceptedResponse.getStatus(), acceptedResponse.getErrorInfo());
  const auto acceptedPayload = responseBytes(acceptedResponse);
  BOOST_CHECK_EQUAL(std::string(acceptedPayload.begin(), acceptedPayload.end()), operationId);

  const auto seedManifest = makeArtifactManifestForWrite(reference, operationId,
                                                         intent.generation);
  seedNode->core().putRange(seedManifest, {0, bytes.size()}, bytes);
  (void)seedNode->core().commitRanges(seedManifest);
  assertArtifactVisibility(*seedNode, 0, seedManifest, bytes, false,
                           "seed-core-commit-before-receipt");

  repo::ArtifactStoreRequest store;
  store.operationId = operationId;
  store.generation = intent.generation;
  store.reference = reference;
  store.bytes = bytes;
  const auto seedStoreResponse = dispatchRepoRequest(
    environment.provider(0), environment.user().getName(), storeService,
    store.toWire(artifactLimits), "recovery-seed-store");
  BOOST_REQUIRE_MESSAGE(seedStoreResponse.getStatus(), seedStoreResponse.getErrorInfo());
  const auto seedReceiptWire = responseBytes(seedStoreResponse);
  const auto seedReceipt = repo::RepoArtifactCommitReceipt::fromJson(
    std::string(seedReceiptWire.begin(), seedReceiptWire.end()), artifactLimits);
  BOOST_CHECK_EQUAL(seedReceipt.operationId, operationId);
  assertArtifactVisibility(*seedNode, 0, seedManifest, bytes, true,
                           "seed-receipt-committed");

  {
    repo::SqliteArtifactMetadataStore seedCatalog(seedDatabase.string(), true, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
    const auto accepted = seedCatalog.lookupPublishOperation(
      operationId, submittingPrincipal);
    BOOST_REQUIRE(accepted);
    BOOST_CHECK(accepted->status.state == "ACCEPTED" ||
                accepted->status.state == "IN_PROGRESS");
    const auto pendingReplica = std::find_if(
      accepted->status.targets.begin(), accepted->status.targets.end(), [&replica] (const auto& item) {
        return item.target == replica;
      });
    BOOST_REQUIRE(pendingReplica != accepted->status.targets.end());
    BOOST_CHECK(pendingReplica->state == "PENDING" || pendingReplica->state == "QUEUED");
    auto interruptedReplica = *pendingReplica;
    interruptedReplica.state = "IN_FLIGHT";
    interruptedReplica.attemptCount = 1;
    const auto interruptedAt = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    seedCatalog.updatePublishOperationTarget(
      operationId, interruptedReplica, interruptedAt);
    const auto committedSeed = std::find_if(
      accepted->status.targets.begin(), accepted->status.targets.end(), [&seed] (const auto& item) {
        return item.target == seed;
      });
    BOOST_REQUIRE(committedSeed != accepted->status.targets.end());
    BOOST_REQUIRE(committedSeed->receipt);
    BOOST_CHECK_EQUAL(committedSeed->receipt->receiptId, seedReceipt.receiptId);
  }

  store.operationOwner = seed;
  const auto unselectedStoreResponse = runWithFacePump(environment, [&] {
    return dispatchRepoRequest(
      environment.provider(2), seedProvider, storeService,
      store.toWire(artifactLimits), "unselected-matching-owner-store");
  });
  const auto checkUnselectedOwnerDenied = [] (const auto& response) {
    BOOST_CHECK_MESSAGE(!response.getStatus(), response.getErrorInfo());
    BOOST_CHECK_MESSAGE(
      response.getErrorInfo().find("repo-publish-operation-unauthorized: target is not an attempted selected Repo") !=
          std::string::npos ||
      response.getErrorInfo().find("repo-publish-replica-owner-unverified: seed did not select and attempt this exact target") !=
          std::string::npos,
      response.getErrorInfo());
  };
  checkUnselectedOwnerDenied(unselectedStoreResponse);
  repo::ArtifactRangeWriteRequest unselectedRange;
  unselectedRange.operationId = operationId;
  unselectedRange.generation = intent.generation;
  unselectedRange.reference = reference;
  unselectedRange.operationOwner = seed;
  unselectedRange.lengthBytes = bytes.size();
  unselectedRange.bytes = bytes;
  const auto unselectedRangeResponse = runWithFacePump(environment, [&] {
    return dispatchRepoRequest(
      environment.provider(2), seedProvider, storeRangeService,
      unselectedRange.toWire(artifactLimits), "unselected-matching-owner-range");
  });
  checkUnselectedOwnerDenied(unselectedRangeResponse);
  repo::ArtifactRangeCommitRequest unselectedCommit;
  unselectedCommit.operationId = operationId;
  unselectedCommit.generation = intent.generation;
  unselectedCommit.reference = reference;
  unselectedCommit.operationOwner = seed;
  const auto unselectedCommitResponse = runWithFacePump(environment, [&] {
    return dispatchRepoRequest(
      environment.provider(2), seedProvider, commitRangesService,
      unselectedCommit.toWire(artifactLimits), "unselected-matching-owner-commit");
  });
  checkUnselectedOwnerDenied(unselectedCommitResponse);
  BOOST_CHECK(!fs::exists(committedPayloadPath(unselectedObjects, reference)));
  BOOST_CHECK_EQUAL(repoManifestCount(unselectedObjects), 0U);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    unselectedDatabase, unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE), reference), 0);
  {
    repo::SqliteArtifactMetadataStore catalog(unselectedDatabase.string(), false, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
    BOOST_CHECK(!catalog.lookupPersistentLocation(
      reference, unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE), 0));
  }
  const auto replicaManifest = makeArtifactManifestForWrite(reference, operationId,
                                                            intent.generation);
  replicaNode->core().putRange(replicaManifest, {0, bytes.size()}, bytes);
  (void)replicaNode->core().commitRanges(replicaManifest);
  assertArtifactVisibility(*replicaNode, 1, replicaManifest, bytes, false,
                           "replica-core-commit-before-receipt");
  const auto replicaStoreResponse = runWithFacePump(environment, [&] {
    return dispatchRepoRequest(
      environment.provider(1), seedProvider, storeService,
      store.toWire(artifactLimits), "recovery-replica-commit-before-owner-restart");
  });
  BOOST_REQUIRE_MESSAGE(replicaStoreResponse.getStatus(),
                        replicaStoreResponse.getErrorInfo());
  const auto replicaReceiptPayload = responseBytes(replicaStoreResponse);
  const auto replicaReceipt = repo::RepoArtifactCommitReceipt::fromJson(
    std::string(replicaReceiptPayload.begin(), replicaReceiptPayload.end()),
    artifactLimits);
  BOOST_CHECK_EQUAL(replicaReceipt.operationId, operationId);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    replicaDatabase, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), reference), 1);
  BOOST_CHECK_EQUAL(currentLocationVersion(
    replicaDatabase, reference, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE)), 1U);
  assertArtifactVisibility(*replicaNode, 1, replicaManifest, bytes, true,
                           "replica-receipt-committed");

  // A proof cached while the selected target is IN_FLIGHT must not authorize
  // a durable receipt after the owner records that target as UNKNOWN.
  const std::vector<uint8_t> lateCommitBytes{0x6c, 0x61, 0x74, 0x65};
  const auto lateCommitReference = makeReference("stale-owner-proof", lateCommitBytes, profile.userIdentity);
  auto lateCommitIntent = intent;
  lateCommitIntent.idempotencyKeyDigest = repo::digestPublishIdempotencyKey(
    "spec192-stale-owner-proof-key");
  lateCommitIntent.reference = lateCommitReference;
  // Keep a third queued target so the fixture can durably set UNKNOWN while
  // the operation remains mutable. The seed receipt meets ONE consistency if
  // the recovery worker later reopens this isolated setup operation.
  lateCommitIntent.consistency = "ONE";
  lateCommitIntent.targets = {seed, replica, unselected};
  lateCommitIntent.requestDigest = repo::makePublishRequestDigest(
    lateCommitReference, lateCommitIntent.generation, seed,
    lateCommitIntent.consistency, lateCommitIntent.targets);
  const auto lateCommitOperationId = repo::makePublishOperationId(
    submittingPrincipal, seed, lateCommitIntent.idempotencyKeyDigest);
  const auto lateCommitIntentJson = lateCommitIntent.toJson();
  const std::vector<uint8_t> lateCommitIntentWire(
    lateCommitIntentJson.begin(), lateCommitIntentJson.end());
  const auto lateCommitIntentResponse = dispatchRepoRequest(
    environment.provider(0), environment.user().getName(), storeService,
    lateCommitIntentWire,
    "recovery-stale-owner-proof-intent");
  BOOST_REQUIRE_MESSAGE(lateCommitIntentResponse.getStatus(),
                        lateCommitIntentResponse.getErrorInfo());
  const auto lateCommitAcceptedPayload = responseBytes(lateCommitIntentResponse);
  BOOST_CHECK_EQUAL(std::string(lateCommitAcceptedPayload.begin(),
                                lateCommitAcceptedPayload.end()),
                    lateCommitOperationId);
  repo::ArtifactStoreRequest lateCommitSeedStore;
  lateCommitSeedStore.operationId = lateCommitOperationId;
  lateCommitSeedStore.generation = lateCommitIntent.generation;
  lateCommitSeedStore.reference = lateCommitReference;
  lateCommitSeedStore.bytes = lateCommitBytes;
  const auto lateCommitSeedStoreResponse = dispatchRepoRequest(
    environment.provider(0), environment.user().getName(), storeService,
    lateCommitSeedStore.toWire(artifactLimits), "recovery-stale-owner-proof-seed-store");
  BOOST_REQUIRE_MESSAGE(lateCommitSeedStoreResponse.getStatus(),
                        lateCommitSeedStoreResponse.getErrorInfo());
  repo::PublishOperationTargetStatus lateCommitInFlight;
  {
    repo::SqliteArtifactMetadataStore seedCatalog(seedDatabase.string(), true, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
    const auto accepted = seedCatalog.lookupPublishOperation(
      lateCommitOperationId, submittingPrincipal);
    BOOST_REQUIRE(accepted);
    const auto target = std::find_if(
      accepted->status.targets.begin(), accepted->status.targets.end(), [&replica] (const auto& item) {
        return item.target == replica;
      });
    BOOST_REQUIRE(target != accepted->status.targets.end());
    lateCommitInFlight = *target;
    lateCommitInFlight.state = "IN_FLIGHT";
    lateCommitInFlight.attemptCount = 1;
    lateCommitInFlight.failureCode.clear();
    lateCommitInFlight.updatedAtMs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    seedCatalog.updatePublishOperationTarget(
      lateCommitOperationId, lateCommitInFlight, lateCommitInFlight.updatedAtMs);
  }
  repo::ArtifactRangeWriteRequest lateCommitRange;
  lateCommitRange.operationId = lateCommitOperationId;
  lateCommitRange.generation = lateCommitIntent.generation;
  lateCommitRange.reference = lateCommitReference;
  lateCommitRange.operationOwner = seed;
  lateCommitRange.offsetBytes = 0;
  lateCommitRange.lengthBytes = lateCommitBytes.size();
  lateCommitRange.bytes = lateCommitBytes;
  const auto stagedLateCommitRange = runWithFacePump(environment, [&] {
    return dispatchRepoRequest(
      environment.provider(1), seedProvider, storeRangeService,
      lateCommitRange.toWire(artifactLimits), "recovery-stale-owner-proof-range");
  });
  BOOST_REQUIRE_MESSAGE(stagedLateCommitRange.getStatus(),
                        stagedLateCommitRange.getErrorInfo());
  lateCommitInFlight.state = "UNKNOWN";
  lateCommitInFlight.failureCode = "repo-target-outcome-unknown";
  lateCommitInFlight.updatedAtMs = static_cast<uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  {
    repo::SqliteArtifactMetadataStore seedCatalog(seedDatabase.string(), true, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
    seedCatalog.updatePublishOperationTarget(
      lateCommitOperationId, lateCommitInFlight, lateCommitInFlight.updatedAtMs);
  }
  repo::ArtifactRangeCommitRequest lateCommit;
  lateCommit.operationId = lateCommitOperationId;
  lateCommit.generation = lateCommitIntent.generation;
  lateCommit.reference = lateCommitReference;
  lateCommit.operationOwner = seed;
  const auto lateCommitResponse = runWithFacePump(environment, [&] {
    return dispatchRepoRequest(
      environment.provider(1), seedProvider, commitRangesService,
      lateCommit.toWire(artifactLimits), "recovery-stale-owner-proof-commit");
  });
  BOOST_CHECK_MESSAGE(!lateCommitResponse.getStatus(), lateCommitResponse.getErrorInfo());
  BOOST_CHECK_MESSAGE(
    lateCommitResponse.getErrorInfo().find(
      "repo-publish-replica-owner-unverified: seed did not select and attempt this exact target") !=
        std::string::npos,
    lateCommitResponse.getErrorInfo());
  const auto lateCommitManifest = makeArtifactManifestForWrite(
    lateCommitReference, lateCommitOperationId, lateCommitIntent.generation);
  BOOST_CHECK(replicaNode->core().has(lateCommitManifest.objectName));
  BOOST_CHECK(fs::exists(committedPayloadPath(replicaObjects, lateCommitReference)));
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    replicaDatabase, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), lateCommitReference), 0);
  assertArtifactVisibility(*replicaNode, 1, lateCommitManifest, lateCommitBytes,
                           false, "replica-stale-owner-proof-denied");
  releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *seedNode);
  const auto seedStopped = runWithFacePump(environment, [&] {
    seedNode.reset();
    return true;
  });
  BOOST_REQUIRE_MESSAGE(seedStopped,
                        "seed RepoNode worker did not stop during Face pumping");

  BOOST_TEST_MESSAGE("Spec192 recovery: constructing replacement seed RepoNode");
  auto recoveredSeedNode = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      seedObjects.string(), 1024 * 1024, 4096, "spec192-recovery-seed"),
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), seedDatabase.string(), artifactLimits);
  BOOST_TEST_MESSAGE("Spec192 recovery: registering replacement seed RepoNode");
  recoveredSeedNode->registerServices(
    environment.provider(0), publisherUsers[0], recoveryAckMs, 20000);
  BOOST_TEST_MESSAGE("Spec192 recovery: replacement seed RepoNode registered");

  repo::PersistentRepoClientConfig clientConfig;
  clientConfig.servicePrefix = servicePrefix;
  clientConfig.ackCollectionTimeMs = 1000;
  clientConfig.requestTimeoutMs = 20000;
  clientConfig.limits = artifactLimits;
  auto persistent = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), clientConfig);
  // Instrumented transport gets a bounded admission/status window. The timeout
  // case retains its separate 500 ms post-accept wait and original server budgets.
  auto recoveryStatusConfig = clientConfig;
  recoveryStatusConfig.ackCollectionTimeMs = recoveryAckMs;
  auto recoveryStatusApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), recoveryStatusConfig);
  repo::PublishOperationHandle handle;
  handle.operationId = operationId;
  handle.seed = seed;
  BOOST_TEST_MESSAGE("Spec192 recovery: querying terminal publish status");
  const auto recovered = [&] {
    try {
      return waitForTerminalPublish(environment, recoveryStatusApi, handle);
    }
    catch (...) {
      // Stop the replacement seed while continuing to service pending Face
      // callbacks, so a failed status request remains visible in the test
      // report instead of hanging in RepoNode worker destruction.
      try {
        releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *recoveredSeedNode);
        (void)runWithFacePump(environment, [&] {
          recoveredSeedNode.reset();
          return true;
        });
      }
      catch (...) {
        BOOST_ERROR("replacement seed cleanup failed while pumping Faces");
      }
      throw;
    }
  }();
  BOOST_TEST_MESSAGE("Spec192 recovery: terminal publish status returned " <<
                     recovered.state);
  BOOST_CHECK_EQUAL(recovered.state, "COMMITTED");
  BOOST_REQUIRE(!recovered.receiptId.empty());
  const auto recoveredSeed = std::find_if(
    recovered.targets.begin(), recovered.targets.end(), [&seed] (const auto& item) {
      return item.target == seed;
    });
  const auto recoveredReplica = std::find_if(
    recovered.targets.begin(), recovered.targets.end(), [&replica] (const auto& item) {
      return item.target == replica;
    });
  BOOST_REQUIRE(recoveredSeed != recovered.targets.end());
  BOOST_REQUIRE(recoveredSeed->receipt);
  BOOST_CHECK_EQUAL(recoveredSeed->receipt->receiptId, seedReceipt.receiptId);
  BOOST_REQUIRE(recoveredReplica != recovered.targets.end());
  BOOST_CHECK_EQUAL(recoveredReplica->state, "COMMITTED");
  BOOST_REQUIRE(recoveredReplica->receipt);
  BOOST_CHECK_EQUAL(recoveredReplica->receipt->operationId, operationId);
  BOOST_CHECK_EQUAL(recoveredReplica->receipt->receiptId, replicaReceipt.receiptId);
  BOOST_CHECK_EQUAL(recoveredReplica->attemptCount, 2U);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    seedDatabase, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), reference), 1);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    replicaDatabase, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), reference), 1);
  BOOST_CHECK_EQUAL(currentLocationVersion(
    seedDatabase, reference, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE)), 1U);
  BOOST_CHECK_EQUAL(currentLocationVersion(
    replicaDatabase, reference, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE)), 1U);

  // Count 2 is durable before its STORE can be emitted. A later owner restart
  // must replay that same operation ID once in the new worker pass; the target
  // commits one local receipt and the owner records that exact result.
  releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *recoveredSeedNode);
  recoveredSeedNode.reset();
  const std::vector<uint8_t> exhaustedReplayBytes{0x72, 0x65, 0x70};
  const auto exhaustedReplayReference = makeReference(
    "restart-exhausted-replay", exhaustedReplayBytes, profile.userIdentity);
  const std::string exhaustedReplayKey =
    "spec192-recovery-exhausted-replay-key";
  repo::PublishOperationIntent exhaustedReplayIntent;
  exhaustedReplayIntent.idempotencyKeyDigest =
    repo::digestPublishIdempotencyKey(exhaustedReplayKey);
  exhaustedReplayIntent.reference = exhaustedReplayReference;
  exhaustedReplayIntent.generation = 1;
  exhaustedReplayIntent.seed = seed;
  exhaustedReplayIntent.consistency = "ALL";
  exhaustedReplayIntent.targets = {seed, replica};
  exhaustedReplayIntent.requestDigest = repo::makePublishRequestDigest(
    exhaustedReplayReference, exhaustedReplayIntent.generation, seed,
    exhaustedReplayIntent.consistency, exhaustedReplayIntent.targets);
  const auto exhaustedReplayOperationId = repo::makePublishOperationId(
    submittingPrincipal, seed,
    exhaustedReplayIntent.idempotencyKeyDigest);
  auto exhaustedSeedNode = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      seedObjects.string(), 1024 * 1024, 4096, "spec192-recovery-seed"),
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), seedDatabase.string(), artifactLimits);
  exhaustedSeedNode->registerServices(environment.provider(0));
  const auto exhaustedIntentJson = exhaustedReplayIntent.toJson();
  const std::vector<uint8_t> exhaustedIntentWire(
    exhaustedIntentJson.begin(), exhaustedIntentJson.end());
  const auto exhaustedIntentResponse = dispatchRepoRequest(
    environment.provider(0), environment.user().getName(), storeService,
    exhaustedIntentWire, "recovery-exhausted-replay-intent");
  BOOST_REQUIRE_MESSAGE(exhaustedIntentResponse.getStatus(),
                        exhaustedIntentResponse.getErrorInfo());
  repo::ArtifactStoreRequest exhaustedSeedStore;
  exhaustedSeedStore.operationId = exhaustedReplayOperationId;
  exhaustedSeedStore.generation = exhaustedReplayIntent.generation;
  exhaustedSeedStore.reference = exhaustedReplayReference;
  exhaustedSeedStore.bytes = exhaustedReplayBytes;
  const auto exhaustedSeedStoreResponse = dispatchRepoRequest(
    environment.provider(0), environment.user().getName(), storeService,
    exhaustedSeedStore.toWire(artifactLimits),
    "recovery-exhausted-replay-seed-store");
  BOOST_REQUIRE_MESSAGE(exhaustedSeedStoreResponse.getStatus(),
                        exhaustedSeedStoreResponse.getErrorInfo());
  {
    repo::SqliteArtifactMetadataStore seedCatalog(seedDatabase.string(), true, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
    const auto accepted = seedCatalog.lookupPublishOperation(
      exhaustedReplayOperationId, submittingPrincipal);
    BOOST_REQUIRE(accepted);
    const auto pending = std::find_if(
      accepted->status.targets.begin(), accepted->status.targets.end(),
      [&replica] (const auto& item) { return item.target == replica; });
    BOOST_REQUIRE(pending != accepted->status.targets.end());
    auto exhausted = *pending;
    exhausted.state = "IN_FLIGHT";
    exhausted.attemptCount = 2;
    const auto exhaustedAt = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    seedCatalog.updatePublishOperationTarget(
      exhaustedReplayOperationId, exhausted, exhaustedAt);
  }
  releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *exhaustedSeedNode);
  exhaustedSeedNode.reset();
  auto exhaustedReplayStoreCalls = std::make_shared<std::atomic<unsigned>>(0);
  ndn_service_framework::ServiceProvider::AckStrategyHandler exhaustedReplayAck =
    [] (const ndn_service_framework::RequestMessage&) {
      ndn_service_framework::ServiceProvider::AckDecision decision;
      decision.status = true;
      decision.message = "repo-ready";
      return decision;
    };
  // Wrap the real replica STORE callback on its own Provider.
  auto replicaStore = ndn_service_framework::ServiceProviderTestAccess::copyLegacyServiceHandlers(
    environment.provider(1), storeService).second;
  ndn_service_framework::ServiceProvider::RequestHandler exhaustedReplayStore =
    [handler = replicaStore, exhaustedReplayStoreCalls] (
      const ndn::Name& requesterIdentity, const ndn::Name& provider, const ndn::Name& service,
      const ndn::Name& requestId, const ndn_service_framework::RequestMessage& request) {
        exhaustedReplayStoreCalls->fetch_add(1);
        return handler(requesterIdentity, provider, service, requestId, request);
      };
  environment.provider(1).addService(
    storeService, exhaustedReplayAck, std::move(exhaustedReplayStore));
  recoveredSeedNode = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      seedObjects.string(), 1024 * 1024, 4096, "spec192-recovery-seed"),
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), seedDatabase.string(), artifactLimits);
  recoveredSeedNode->registerServices(
    environment.provider(0), publisherUsers[0], recoveryAckMs, 20000);
  repo::PublishOperationHandle exhaustedReplayHandle;
  exhaustedReplayHandle.operationId = exhaustedReplayOperationId;
  exhaustedReplayHandle.seed = seed;
  const auto exhaustedReplayStatus = waitForTerminalPublish(
    environment, recoveryStatusApi, exhaustedReplayHandle);
  BOOST_CHECK_EQUAL(exhaustedReplayStatus.state, "COMMITTED");
  const auto exhaustedTarget = std::find_if(
    exhaustedReplayStatus.targets.begin(), exhaustedReplayStatus.targets.end(),
    [&replica] (const auto& item) { return item.target == replica; });
  BOOST_REQUIRE(exhaustedTarget != exhaustedReplayStatus.targets.end());
  BOOST_CHECK_EQUAL(exhaustedTarget->state, "COMMITTED");
  BOOST_CHECK_EQUAL(exhaustedTarget->attemptCount, 3U);
  BOOST_REQUIRE(exhaustedTarget->receipt);
  BOOST_CHECK_EQUAL(exhaustedTarget->receipt->operationId,
                    exhaustedReplayOperationId);
  BOOST_CHECK_EQUAL(exhaustedReplayStoreCalls->load(), 1U);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    replicaDatabase, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    exhaustedReplayReference), 1);

  releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *recoveredSeedNode);
  recoveredSeedNode.reset();
  auto recoverySeedNode = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      seedObjects.string(), 1024 * 1024, 4096, "spec192-recovery-seed"),
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), seedDatabase.string(), artifactLimits);
  recoverySeedNode->registerServices(
    environment.provider(0), publisherUsers[0], recoveryAckMs, 20000);

  auto delayedStoreCalls = std::make_shared<std::atomic<unsigned>>(0);
  ndn_service_framework::ServiceProvider::RequestHandler delayedStore =
    [delayedStoreCalls] (const ndn::Name&, const ndn::Name& provider,
                         const ndn::Name& service, const ndn::Name& requestId,
                         const ndn_service_framework::RequestMessage&) {
      delayedStoreCalls->fetch_add(1);
      std::this_thread::sleep_for(2s);
      ndn_service_framework::ResponseMessage response;
      response.setStatus(false);
      response.setErrorInfo("spec192-injected-late-store-response");
      return response;
    };
  ndn_service_framework::ServiceProvider::AckStrategyHandler readyAck =
    [] (const ndn_service_framework::RequestMessage&) {
      ndn_service_framework::ServiceProvider::AckDecision decision;
      decision.status = true;
      decision.message = "repo-ready";
      return decision;
    };
  auto commitThenErrorCalls = std::make_shared<std::atomic<unsigned>>(0);
  ndn_service_framework::ServiceProvider::RequestHandler commitThenError =
    [handler = std::move(replicaStore), commitThenErrorCalls] (
      const ndn::Name& requesterIdentity, const ndn::Name& provider, const ndn::Name& service,
      const ndn::Name& requestId,
      const ndn_service_framework::RequestMessage& request) {
        const auto committed = handler(requesterIdentity, provider, service, requestId, request);
        if (!committed.getStatus()) {
          return committed;
        }
        ndn_service_framework::ResponseMessage response;
        if (commitThenErrorCalls->fetch_add(1) == 0) {
          response.setStatus(false);
          response.setErrorInfo("spec192-committed-store-error-response");
        }
        else {
          response.setStatus(true);
          const auto committedBytes = responseBytes(committed);
          ndn::Buffer responsePayload;
          if (!committedBytes.empty()) {
            responsePayload = ndn::Buffer(
              committedBytes.data(), committedBytes.size());
          }
          response.setPayload(responsePayload, responsePayload.size());
        }
        return response;
      };
  environment.provider(1).addService(
    storeService, readyAck, std::move(commitThenError));

  const std::vector<uint8_t> reconciliationBytes{0x72, 0x65, 0x63};
  const auto reconciliationReference = makeReference(
    "target-reconciliation", reconciliationBytes, profile.userIdentity);
  const auto reconciliationSource = temporary.path() / "target-reconciliation.bin";
  writeFile(reconciliationSource, reconciliationBytes);
  repo::SelectedRepoSet reconciliationPlacement;
  reconciliationPlacement.targets = {
    {seedRepo, seedProvider, servicePrefix},
    {replicaRepo, replicaProvider, servicePrefix},
  };
  reconciliationPlacement.seedRepoId = seedRepo;
  reconciliationPlacement.consistency = repo::RepoWriteConsistency::All;
  const auto reconciliationHandle = runWithFacePump(environment, [&] {
    return recoveryStatusApi.beginPublishFile(
      reconciliationSource.string(), reconciliationReference,
      reconciliationPlacement, "spec192-committed-store-error-key", 120000);
  });
  const auto reconciled = waitForTerminalPublish(
    environment, recoveryStatusApi, reconciliationHandle);
  BOOST_CHECK_EQUAL(reconciled.state, "COMMITTED");
  const auto reconciledTarget = std::find_if(
    reconciled.targets.begin(), reconciled.targets.end(), [&replica] (const auto& item) {
      return item.target == replica;
    });
  BOOST_REQUIRE(reconciledTarget != reconciled.targets.end());
  BOOST_CHECK_MESSAGE(
    reconciledTarget->state == "COMMITTED",
    "reconciliation target state=" << reconciledTarget->state
      << ", failureCode=" << reconciledTarget->failureCode
      << ", attempts=" << reconciledTarget->attemptCount
      << ", STORE calls=" << commitThenErrorCalls->load());
  BOOST_REQUIRE(reconciledTarget->receipt);
  BOOST_CHECK_EQUAL(reconciledTarget->attemptCount, 2U);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    replicaDatabase, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    reconciliationReference), 1);
  BOOST_CHECK_EQUAL(currentLocationVersion(
    replicaDatabase, reconciliationReference, replicaRepo,
    replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE)), 1U);
  BOOST_CHECK_EQUAL(commitThenErrorCalls->load(), 2U);
  BOOST_CHECK(fs::exists(committedPayloadPath(
    replicaObjects, reconciliationReference)));

  // Reopen all owners with the original budgets before timeout/source-loss.
  const auto replicaLocationBeforeReopen = currentLocationRecord(
    replicaDatabase, reference, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE));
  const auto replayLocationBeforeReopen = currentLocationRecord(
    replicaDatabase, exhaustedReplayReference, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE));
  const auto seedLocationBeforeReopen = currentLocationRecord(
    seedDatabase, reference, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE));
  std::weak_ptr<repo::RepoNode> previousSeed = recoverySeedNode;
  std::weak_ptr<repo::RepoNode> previousReplica = replicaNode;
  std::weak_ptr<repo::RepoNode> previousUnselected = unselectedNode;
  releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *recoverySeedNode);
  releaseRepoNodeServiceHandlersForRestart(environment.provider(1), servicePrefix, *replicaNode);
  releaseRepoNodeServiceHandlersForRestart(environment.provider(2), servicePrefix, *unselectedNode);
  BOOST_REQUIRE(runWithFacePump(environment, [&] {
    recoverySeedNode.reset();
    replicaNode.reset();
    unselectedNode.reset();
    return true;
  }));
  environment.pumpUntilWithAttributeAuthority([&] {
    return previousSeed.expired() && previousReplica.expired() && previousUnselected.expired();
  });
  BOOST_REQUIRE(previousSeed.expired());
  BOOST_REQUIRE(previousReplica.expired());
  BOOST_REQUIRE(previousUnselected.expired());
  replicaNode = std::make_shared<repo::RepoNode>(
    servicePrefix, replicaCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      replicaObjects.string(), 1024 * 1024, 4096, "spec192-recovery-replica"),
    replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), replicaDatabase.string(), artifactLimits);
  replicaNode->registerServices(environment.provider(1), publisherUsers[1], 1500, 8000);
  unselectedNode = std::make_shared<repo::RepoNode>(
    servicePrefix, unselectedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      unselectedObjects.string(), 1024 * 1024, 4096, "spec192-recovery-unselected"),
    unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE), unselectedDatabase.string(), artifactLimits);
  recoverySeedNode = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      seedObjects.string(), 1024 * 1024, 4096, "spec192-recovery-seed"),
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), seedDatabase.string(), artifactLimits);
  recoverySeedNode->registerServices(
    environment.provider(0), publisherUsers[0], 1500, 8000);
  const auto seedLocationAfterReopen = currentLocationRecord(
    seedDatabase, reference, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE));
  BOOST_CHECK_EQUAL(seedLocationAfterReopen.receiptId, seedLocationBeforeReopen.receiptId);
  BOOST_CHECK_EQUAL(seedLocationAfterReopen.locationVersion, seedLocationBeforeReopen.locationVersion);
  const auto replicaLocationAfterReopen = currentLocationRecord(
    replicaDatabase, reference, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE));
  const auto replayLocationAfterReopen = currentLocationRecord(
    replicaDatabase, exhaustedReplayReference, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE));
  BOOST_CHECK_EQUAL(replicaLocationAfterReopen.receiptId, replicaLocationBeforeReopen.receiptId);
  BOOST_CHECK_EQUAL(replicaLocationAfterReopen.locationVersion, replicaLocationBeforeReopen.locationVersion);
  BOOST_CHECK_EQUAL(replayLocationAfterReopen.receiptId, replayLocationBeforeReopen.receiptId);
  BOOST_CHECK_EQUAL(replayLocationAfterReopen.locationVersion, replayLocationBeforeReopen.locationVersion);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    replicaDatabase, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), reference), 1);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    replicaDatabase, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), exhaustedReplayReference), 1);

  auto reopenedStore = ndn_service_framework::ServiceProviderTestAccess::copyLegacyServiceHandlers(
    environment.provider(1), storeService);
  environment.provider(1).addService(
    storeService, std::move(readyAck),
    std::move(delayedStore));

  // Keep this within maxChunkBytes so the selected request uses STORE, the
  // exact operation covered by delayedStore above.
  const std::vector<uint8_t> timeoutBytes{0x74, 0x69, 0x6d};
  const auto timeoutReference = makeReference("target-timeout", timeoutBytes, profile.userIdentity);
  const auto timeoutSource = temporary.path() / "target-timeout.bin";
  writeFile(timeoutSource, timeoutBytes);
  repo::SelectedRepoSet timeoutPlacement;
  timeoutPlacement.targets = {
    {seedRepo, seedProvider, servicePrefix},
    {replicaRepo, replicaProvider, servicePrefix},
  };
  timeoutPlacement.seedRepoId = seedRepo;
  timeoutPlacement.consistency = repo::RepoWriteConsistency::All;
  const auto timeoutStart = std::chrono::steady_clock::now();
  const auto timeoutResult = runWithFacePump(environment, [&] {
    return recoveryStatusApi.publishFile(
      timeoutSource.string(), timeoutReference, timeoutPlacement, 500);
  });
  BOOST_REQUIRE(timeoutResult.operationHandle);
  BOOST_REQUIRE(timeoutResult.operationStatus);
  BOOST_CHECK(timeoutResult.operationStatus->state == "ACCEPTED" ||
              timeoutResult.operationStatus->state == "IN_PROGRESS");
  BOOST_CHECK(!timeoutResult.handle);
  BOOST_CHECK(!timeoutResult.receipt);
  const auto timeoutHandle = *timeoutResult.operationHandle;
  const auto reconnectedTimeoutStatus = runWithFacePump(environment, [&] {
    return recoveryStatusApi.getPublishStatus(timeoutHandle, 12000);
  });
  BOOST_CHECK_EQUAL(reconnectedTimeoutStatus.operationId,
                    timeoutHandle.operationId);
  const auto timeoutStatus = waitForTerminalPublish(
    environment, recoveryStatusApi, timeoutHandle);
  BOOST_CHECK(std::chrono::steady_clock::now() - timeoutStart < 60s);
  BOOST_CHECK_EQUAL(timeoutStatus.state, "PARTIAL");
  const auto unknownTarget = std::find_if(
    timeoutStatus.targets.begin(), timeoutStatus.targets.end(), [&replica] (const auto& item) {
      return item.target.repoNode == replica.repoNode &&
             item.target.providerIdentity == replica.providerIdentity;
    });
  BOOST_REQUIRE(unknownTarget != timeoutStatus.targets.end());
  BOOST_CHECK_EQUAL(unknownTarget->state, "UNKNOWN");
  BOOST_CHECK_EQUAL(unknownTarget->failureCode, "repo-target-outcome-unknown");
  BOOST_CHECK_EQUAL(unknownTarget->attemptCount, 2U);
  BOOST_CHECK(!unknownTarget->receipt);
  BOOST_CHECK_EQUAL(delayedStoreCalls->load(), 2U);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    seedDatabase, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), timeoutReference), 1);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    replicaDatabase, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), timeoutReference), 0);
  BOOST_CHECK(!fs::exists(committedPayloadPath(replicaObjects, timeoutReference)));

  const auto lateResponseDrainDeadline = std::chrono::steady_clock::now() + 2s;
  environment.pumpUntilWithAttributeAuthority([&] {
    return std::chrono::steady_clock::now() >= lateResponseDrainDeadline;
  });
  environment.provider(1).addService(
    storeService, std::move(reopenedStore.first), std::move(reopenedStore.second));

  // Recover a real accepted operation; B has emitted STORE before C loses its source.
  releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *recoverySeedNode);
  runWithFacePump(environment, [&] { recoverySeedNode.reset(); return true; });
  auto sourceLossSeed = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      seedObjects.string(), 1024 * 1024, 4096, "spec202-source-loss-seed"),
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), seedDatabase.string(), artifactLimits);
  sourceLossSeed->registerServices(environment.provider(0));
  unselectedNode->registerServices(environment.provider(2), publisherUsers[2], 1500, 8000);
  const std::vector<uint8_t> lossBytes{0x6c, 0x6f, 0x73};
  const auto lossReference = makeReference("spec202-source-loss", lossBytes, profile.userIdentity);
  const auto lossSource = temporary.path() / "source-loss.bin";
  writeFile(lossSource, lossBytes);
  repo::SelectedRepoSet lossPlacement;
  lossPlacement.targets = {{seedRepo, seedProvider, servicePrefix},
                           {replicaRepo, replicaProvider, servicePrefix},
                           {unselectedRepo, unselectedProvider, servicePrefix}};
  lossPlacement.seedRepoId = seedRepo;
  lossPlacement.consistency = repo::RepoWriteConsistency::All;
  const auto lossHandle = runWithFacePump(environment, [&] {
    return recoveryStatusApi.beginPublishFile(lossSource.string(), lossReference,
      lossPlacement, "spec202-source-loss-key", 120000);
  });
  BOOST_REQUIRE_EQUAL(persistentReceiptRows(
    seedDatabase, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), lossReference), 1);
  const auto lossAccepted = runWithFacePump(environment, [&] {
    return recoveryStatusApi.getPublishStatus(lossHandle, 12000);
  });
  const auto acceptedSeed = std::find_if(lossAccepted.targets.begin(), lossAccepted.targets.end(),
    [&seed] (const auto& target) { return target.target == seed; });
  BOOST_REQUIRE(acceptedSeed != lossAccepted.targets.end());
  BOOST_REQUIRE(acceptedSeed->receipt);
  const auto acceptedSeedReceipt = acceptedSeed->receipt->toJson();

  struct HeldResponse
  {
    std::mutex mutex;
    std::condition_variable wake;
    bool entered = false;
    bool released = false;
    bool done = false;
    ndn::Name requestId;
  };
  auto held = std::make_shared<HeldResponse>();
  struct ReleaseAndDrain
  {
    std::shared_ptr<HeldResponse> state;
    std::function<void()> stopWorker;
    ~ReleaseAndDrain()
    {
      std::unique_lock<std::mutex> lock(state->mutex);
      state->released = true;
      state->wake.notify_all();
      state->wake.wait_for(lock, 12s, [&] { return !state->entered || state->done; });
      lock.unlock();
      try { stopWorker(); }
      catch (...) { BOOST_ERROR("source-loss seed cleanup failed while pumping Faces"); }
    }
  } releaseAndDrain{held, [&] {
    if (!sourceLossSeed)
      return;
    releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *sourceLossSeed);
    runWithFacePump(environment, [&] { sourceLossSeed.reset(); return true; });
  }};
  auto bStoreCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto cStoreCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto sourceRemoved = std::make_shared<std::atomic<bool>>(false);
  const auto lossPayload = committedPayloadPath(seedObjects, lossReference);
  const auto lossAck = [] (const ndn_service_framework::RequestMessage&) {
    ndn_service_framework::ServiceProvider::AckDecision decision;
    decision.status = true;
    decision.message = "repo-ready";
    return decision;
  };
  environment.provider(1).addService(storeService, lossAck,
    [held, bStoreCalls, sourceRemoved, lossPayload] (
      const ndn::Name&, const ndn::Name& provider, const ndn::Name& service,
      const ndn::Name& requestId,
      const ndn_service_framework::RequestMessage&) {
      bStoreCalls->fetch_add(1);
      std::error_code error;
      sourceRemoved->store(fs::remove(lossPayload, error) && !error);
      {
        std::unique_lock<std::mutex> lock(held->mutex);
        held->requestId = requestId;
        held->entered = true;
        held->wake.notify_all();
        held->wake.wait_for(lock, 10s, [&] { return held->released; });
        held->done = true;
        held->wake.notify_all();
      }
      ndn_service_framework::ResponseMessage response;
      response.setStatus(false);
      response.setErrorInfo("spec202-delayed-B-store-response");
      return response;
    });
  auto lateBObserved = std::make_shared<std::atomic<unsigned>>(0);
  auto& lossObserver = environment.userPubSub();
  const auto lossSubscription = lossObserver.subscribeToProducer(
    ndn::Name(replicaProvider).append("provider"),
    [held, lateBObserved, replicaProvider, storeService,
     requester = publisherUsers[0]->getName()] (
      const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      const auto response = ndn_service_framework::parseResponseNameV2(publication.name);
      std::lock_guard<std::mutex> lock(held->mutex);
      if (response && response->providerName == replicaProvider &&
          response->requesterName == requester && response->serviceName == storeService &&
          response->requestId == held->requestId) lateBObserved->fetch_add(1);
    }, false);
  ProducerSubscriptionGuard lossSubscriptionGuard(lossObserver, lossSubscription);
  environment.provider(2).addService(storeService, lossAck,
    [cStoreCalls] (const ndn::Name&, const ndn::Name& provider, const ndn::Name& service,
                  const ndn::Name& requestId, const ndn_service_framework::RequestMessage&) {
      cStoreCalls->fetch_add(1);
      ndn_service_framework::ResponseMessage response;
      response.setStatus(false);
      response.setErrorInfo("spec202-C-store-must-not-be-emitted");
      return response;
    });
  releaseRepoNodeServiceHandlersForRestart(environment.provider(0), servicePrefix, *sourceLossSeed);
  sourceLossSeed.reset();
  sourceLossSeed = std::make_shared<repo::RepoNode>(
    servicePrefix, seedCapability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      seedObjects.string(), 1024 * 1024, 4096, "spec202-source-loss-recovered"),
    seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), seedDatabase.string(), artifactLimits);
  sourceLossSeed->registerServices(environment.provider(0), publisherUsers[0], 1500, 8000);
  const auto lossStatus = waitForTerminalPublish(
    environment, recoveryStatusApi, lossHandle);
  BOOST_CHECK_EQUAL(lossStatus.state, "FAILED");
  BOOST_CHECK(sourceRemoved->load());
  BOOST_CHECK_EQUAL(bStoreCalls->load(), 1U);
  BOOST_CHECK_EQUAL(cStoreCalls->load(), 0U);
  for (const auto& target : lossStatus.targets) {
    if (target.target == seed) {
      BOOST_CHECK_EQUAL(target.state, "COMMITTED");
      BOOST_REQUIRE(target.receipt);
      BOOST_CHECK_EQUAL(target.receipt->toJson(), acceptedSeedReceipt);
    }
    else if (target.target == replica) {
      BOOST_CHECK_EQUAL(target.state, "UNKNOWN");
      BOOST_CHECK_EQUAL(target.failureCode, "repo-target-outcome-unknown");
      BOOST_CHECK_EQUAL(target.attemptCount, 1U);
      BOOST_CHECK(!target.receipt);
    }
    else {
      BOOST_CHECK(target.target == unselected);
      BOOST_CHECK_EQUAL(target.state, "FAILED");
      BOOST_CHECK_EQUAL(target.failureCode, "repo-seed-source-invalid");
      BOOST_CHECK_EQUAL(target.attemptCount, 1U);
      BOOST_CHECK(!target.receipt);
    }
  }
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    replicaDatabase, replicaRepo, replicaProvider.toUri(ndn::name::UriFormat::ALTERNATE), lossReference), 0);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    unselectedDatabase, unselectedRepo, unselectedProvider.toUri(ndn::name::UriFormat::ALTERNATE), lossReference), 0);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    seedDatabase, seedRepo, seedProvider.toUri(ndn::name::UriFormat::ALTERNATE), lossReference), 1);
  repo::SqliteArtifactMetadataStore lossCatalog(seedDatabase.string(), false, repo::REPO_ARTIFACT_SCHEMA_GENERATION);
  const auto lossAggregate = lossCatalog.lookupAggregateReceipt(lossStatus.receiptId);
  BOOST_REQUIRE(lossAggregate);
  const auto aggregate = repo::ArtifactCommitReceipt::fromJson(*lossAggregate);
  const auto failedB = std::find_if(aggregate.replicaCommits.begin(), aggregate.replicaCommits.end(),
    [&replicaRepo] (const auto& target) { return target.repoNode == replicaRepo; });
  BOOST_REQUIRE(failedB != aggregate.replicaCommits.end());
  BOOST_CHECK_EQUAL(failedB->state, "FAILED");
  BOOST_CHECK_EQUAL(failedB->failureReason, "repo-target-outcome-unknown");
  {
    std::lock_guard<std::mutex> lock(held->mutex);
    held->released = true;
    held->wake.notify_all();
  }
  environment.pumpUntilWithAttributeAuthority([&] {
    return lateBObserved->load() != 0;
  });
  BOOST_CHECK_EQUAL(lateBObserved->load(), 1U);
  const auto lossReread = runWithFacePump(environment, [&] {
    return recoveryStatusApi.getPublishStatus(lossHandle, 12000);
  });
  BOOST_CHECK_EQUAL(lossReread.toJson(), lossStatus.toJson());
  BOOST_CHECK(lossCatalog.lookupAggregateReceipt(lossStatus.receiptId) == lossAggregate);
}

struct MultiPartRepoExpectation
{
  di::NativeStoredModelHandle metaHandle;
  di::NativeStoredModelManifest manifest;
  std::vector<di::NativeStoredModelPublication> parts;
  /** partId:objectId -> plaintext bytes as read before the restart. */
  std::map<std::string, std::vector<uint8_t>> plaintextByObject;
};

struct OwnerClientRestartExpectation
{
  repo::StorageCapability capability;
  std::string name;
  std::vector<uint8_t> wire;
  std::optional<MultiPartRepoExpectation> multiPart;
};

OwnerClientRestartExpectation
runOwnerClientOriginalPacketRoundTrip(const TempRoot& temporary,
                                     std::size_t additionalCommits = 0,
                                     bool withMultiPart = false)
{
  constexpr int ACK_COLLECTION_MS = 3000;
  std::vector<std::pair<const char*, std::optional<std::string>>> previousEnvironment;
  auto restoreEnvironment = ndn::make_scope_exit([&] {
    for (const auto& [name, value] : previousEnvironment) {
      if (value) ::setenv(name, value->c_str(), 1);
      else ::unsetenv(name);
    }
  });
  for (const auto& [name, directory] : std::vector<std::pair<const char*, const char*>>{
         {"NDNSF_DURABLE_KEY_REFERENCE_DIR", "model-owner-keys"},
         {"NDNSF_REQUEST_LARGE_DATA_DIR", "model-staging"}}) {
    const char* previous = std::getenv(name);
    previousEnvironment.emplace_back(name, previous ? std::optional<std::string>(previous) :
                                                     std::nullopt);
    BOOST_REQUIRE_EQUAL(::setenv(name, (temporary.path() / directory).c_str(), 1), 0);
  }
  const ndn::Name servicePrefix("/NDNSF/Repo/owner-client");
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec221/client/group";
  profile.syncPrefix = "/ndnsf/spec221/client/sync";
  profile.userIdentity = "/test/user/spec221/client";
  profile.providerIdentity = "/test/provider/spec221/client";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec221/client";
  profile.providerCount = 3;
  profile.providerCanActAsUser = true;
  profile.validateSvsPackets = true;
  const std::vector<std::string> operations{
    "USER_STORAGE_GRANT", "USER_STORAGE_LIST", "USER_STORAGE_USAGE", "USER_STORAGE_DELETE",
    "INSERT", "MANIFEST"};
  profile.serviceName = repoService(servicePrefix, operations.front());
  for (size_t i = 1; i < operations.size(); ++i) {
    profile.additionalServices.push_back(repoService(servicePrefix, operations[i]));
  }
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  auto sourceWriter = makeRepoPublisherUser(environment, 0, servicePrefix, operations, true);
  auto secondOwner = makeRepoPublisherUser(environment, 2, servicePrefix, operations, true);
  environment.provider(1).setHandlerThreads(2);
  // The full packet index requires Core's protected segmented response path.
  // Model the configured Controller state through maintained admission APIs;
  // never raise the inline threshold or synthesize an authenticated response.
  const auto controller = profile.attributeAuthority;
  environment.user().fetchPermissionsFromController(controller);
  sourceWriter->fetchPermissionsFromController(controller);
  secondOwner->fetchPermissionsFromController(controller);
  const auto statusNow = static_cast<uint64_t>(std::chrono::duration_cast<
    std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  const auto controllerCertificate = environment.keyChain().getPib().getIdentity(controller)
    .getDefaultKey().getDefaultCertificate();
  for (const auto& operation : operations) {
    PolicyStatusData status;
    status.setServiceName(repoService(servicePrefix, operation));
    status.setControllerVersion(ControllerVersion{statusNow, 1});
    status.setValidity(statusNow - 1000, statusNow + 120000);
    status.setPolicyDigest("sha256:" + std::string(64, '0'));
    status.setControllerCertificate(controllerCertificate.getName());
    status.setAbePublicParametersName(environment.attributeAuthorityPublicParametersName());
    status.setAbePublicParametersDigest(environment.attributeAuthorityPublicParametersDigest());
    BOOST_REQUIRE(environment.user().installControllerStatus(status));
    BOOST_REQUIRE(sourceWriter->installControllerStatus(status));
    BOOST_REQUIRE(secondOwner->installControllerStatus(status));
    for (size_t i = 0; i < environment.providerCount(); ++i)
      BOOST_REQUIRE(environment.provider(i).installControllerStatus(status));
  }
  environment.pumpUntilWithAttributeAuthority([] { return false; });
  BOOST_REQUIRE(environment.user().hasRequestScopedDefault());
  BOOST_REQUIRE(sourceWriter->hasRequestScopedDefault());
  BOOST_REQUIRE(secondOwner->hasRequestScopedDefault());
  const auto sourceIdentity = environment.provider(0).getName();
  const auto producer = environment.keyChain().getPib().getIdentity(sourceIdentity)
    .getDefaultKey().getDefaultCertificate();
  const auto owner = profile.userIdentity.toUri(ndn::name::UriFormat::ALTERNATE);
  const repo::RepoArtifactTarget target{"/logical/spec221/client",
    environment.provider(1).getName().toUri(ndn::name::UriFormat::ALTERNATE),
    servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  repo::StorageCapability capability;
  capability.repoNode = target.repoNode;
  capability.repoMode = "persistent";
  capability.freeBytes = 4 * 1024 * 1024;
  const auto originalInsertFetches = std::make_shared<std::atomic<unsigned>>(0);
  std::atomic<unsigned> manifestInsertFetches{0};
  const auto sourceWindow = std::make_shared<repo::detail::ManifestSourceWindow>(16);
  std::function<void(std::chrono::steady_clock::time_point)> afterManifestFetch;
  const auto openRepo = [&] {
    auto node = std::make_shared<repo::RepoNode>(servicePrefix, capability,
      std::make_shared<repo::FilesystemRepoStoreBackend>(
        (temporary.path() / "objects").string(), 4 * 1024 * 1024, 1024, "owner-client",
        repo::FilesystemRecoveryPolicy::KEEP_UNCONFIRMED),
      target.repoNode, target.providerIdentity, (temporary.path() / "metadata.sqlite3").string());
    node->registerServices(environment.provider(1));
    node->registerOriginalDataServing(environment.providerFace(1));
    node->setDataReferenceSpoolFetcher(
      [&environment, originalInsertFetches](const repo::RepoDataReference& value) {
        ++*originalInsertFetches;
        const repo::detail::FaceDataReferenceFetcher fetch(environment.providerFace(1), 1s, 10s);
        return fetch(value);
      });
    node->setManifestPacketFetcher(
      [&environment, &afterManifestFetch, &manifestInsertFetches,
       sourceWindow](const repo::RepoDataReference& reference,
        const ndn_service_framework::SegmentManifestScope& scope,
        std::chrono::steady_clock::time_point deadline, std::function<void()> requireCurrent) {
        ++manifestInsertFetches;
        auto& actor = environment.provider(1);
        const repo::detail::FaceDataReferenceFetcher fetch(
          environment.providerFace(1), 1s, 10s);
        auto admitted = fetch.fetchManifest(reference, scope, deadline,
          [&actor](const auto& wire, const auto& expected, auto expires) {
            return actor.validateManifestRootUntil(wire, expected, expires);
          }, std::move(requireCurrent), repo::detail::MAX_NAMED_PACKET_COUNT, sourceWindow);
        if (afterManifestFetch) {
          afterManifestFetch(deadline);
        }
        return admitted;
      });
    return node;
  };
  auto node = openRepo();
  auto& repoProvider = environment.provider(1);
  const auto manifestService = repoService(servicePrefix, "MANIFEST");
  BOOST_CHECK_THROW(repoProvider.reserveUnaryHandler(repoService(servicePrefix, "UNKNOWN")),
                    std::invalid_argument);
  repoProvider.reserveUnaryHandler(manifestService);
  BOOST_CHECK_THROW(repoProvider.reserveUnaryHandler(manifestService), std::invalid_argument);
  environment.enableProductionIngressForTest();
  environment.pumpUntilWithAttributeAuthority([&] {
    return node->isOriginalDataServingReady();
  });

  // Exercise the same signed encrypted-KV representation that the DI caller
  // projects into Repo's transport-neutral original-packet transaction.
  auto state = di::test::protectedKv::sample();
  state.originIdentity.providerIdentity = sourceIdentity.toUri();
  state.originIdentity.requestId = ndn::Name(profile.userIdentity).append("request").append("9")
    .toUri();
  const auto plain = temporary.path() / "portable-kv";
  const auto cipher = temporary.path() / "protected-kv";
  const auto restored = temporary.path() / "restored-kv";
  const di::NativePortableKvCheckpointLimitsV1 portableLimits{{400000, 450000, {}},
    8192, 500000};
  const di::NativeProtectedKvCheckpointLimitsV1 protectedLimits{500000, 600000, {}};
  di::nativeExportPrivatePortableKvCheckpoint(plain, state, portableLimits);
  const auto expectedPlain = di::test::protectedKv::read(plain);
  const auto ownerCertificate = environment.keyChain().getPib()
    .getIdentity(profile.userIdentity).getDefaultKey().getDefaultCertificate();
  const auto protectedReference = di::nativeProtectPortableKvCheckpoint(plain, cipher,
    ownerCertificate, sourceIdentity, di::test::protectedKv::hash("repo-checkpoint"),
    protectedLimits);
  const auto expectedCipher = di::test::protectedKv::read(cipher);
  const di::NativeProtectedKvPacketLimits packetLimits{protectedLimits, 1000000, 128};
  di::ProviderConversationStateReceiptV1 exportReceipt;
  exportReceipt.conversationId = "owner-checkpoint-conversation";
  exportReceipt.successorContextEpoch = 2;
  exportReceipt.roleName = state.originIdentity.roleName;
  exportReceipt.layoutDigest = state.originIdentity.layoutDigest;
  const auto naming = di::nativeKvPacketNamingContext(exportReceipt);
  // Direct Context construction is a fixture boundary, not model admission.
  // Actual signing still uses the production owner-thread/current-work bridge.
  ServiceProvider::CollaborationAssignment sourceAssignment;
  sourceAssignment.role = state.originIdentity.roleName;
  sourceAssignment.service = repoService(servicePrefix, "INSERT");
  sourceAssignment.workDeadline = std::chrono::steady_clock::now() + 30s;
  sourceAssignment.workCurrent = [&] {
    return environment.provider(0).hasProviderPermissionForService(
      repoService(servicePrefix, "INSERT"));
  };
  ServiceProvider::CollaborationContext sourceContext(environment.provider(0),
    profile.userIdentity, ndn::Name(state.originIdentity.requestId), {}, sourceAssignment);
  const auto packets = runWithFacePump(environment, [&] {
    return di::nativePrepareProtectedKvPackets(cipher, protectedReference,
      producer, packetLimits, [&](ndn::Data& data) {
        if (!sourceContext.signProducerPacketCurrent(data, sourceAssignment.workDeadline))
          throw std::runtime_error("current Source signing failed");
      }, [&] {
        if (!sourceAssignment.workCurrent() || !sourceContext.hasCurrentWorkAuthority() ||
            std::chrono::steady_clock::now() >= sourceAssignment.workDeadline)
          throw std::runtime_error("Source publication authority expired");
      }, naming);
  });
  const auto checkpointPrefix = ndn::Name(sourceIdentity).append("NDNSF-DI").append("checkpoint")
    .append("conversation").append("owner-checkpoint-conversation").append("epoch").append("2")
    .append("role").append("decoder").append("state").append(state.originIdentity.layoutDigest.substr(7))
    .append("rep");
  BOOST_CHECK(checkpointPrefix.isPrefixOf(packets.rootName));
  BOOST_REQUIRE_EQUAL(packets.rootName.size(), checkpointPrefix.size() + 2);
  BOOST_CHECK_EQUAL(packets.rootName[-2].value_size(), 32);
  BOOST_CHECK(packets.rootName[-1] == ndn::name::Component("MANIFEST"));

  repo::RepoUserStorageInsertRequest insert;
  insert.operationId = "client-original";
  insert.generation = 1;
  insert.reference = di::nativeKvPacketReference(packets, sourceIdentity);
  const auto& reference = insert.reference;
  std::vector<std::vector<uint8_t>> expectedWires;
  for (const auto& wire : packets.packetWires)
    expectedWires.emplace_back(wire.begin(), wire.end());
  std::vector<uint8_t> aggregate;
  for (const auto& wire : expectedWires) {
    aggregate.insert(aggregate.end(), wire.begin(), wire.end());
  }
  BOOST_CHECK_EQUAL(reference.expectedSize, aggregate.size());
  BOOST_CHECK_EQUAL(reference.expectedSha256, sha256(aggregate));
  BOOST_CHECK_EQUAL(aggregate.size(), packets.wireBytes);
  BOOST_CHECK_EQUAL("sha256:" + reference.expectedSha256, packets.wireDigest);

  const auto submitOwnerCall = [](ServiceUser& caller, auto start) {
    auto result = std::make_shared<std::promise<ResponseMessage>>();
    auto ready = result->get_future();
    caller.postToIo([start, result] {
      try {
        const auto requestId = start([result](const ndn::Name&) {
          result->set_exception(std::make_exception_ptr(std::runtime_error("owner-call-timeout")));
        }, [result](const ResponseMessage& response) { result->set_value(response); });
        if (requestId.empty()) throw std::runtime_error("owner-call-not-admitted");
      }
      catch (...) { result->set_exception(std::current_exception()); }
    });
    return ready;
  };
  const auto ownerCall = [&](ServiceUser& caller, auto start) {
    auto ready = submitOwnerCall(caller, std::move(start));
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    return runWithFacePump(environment, [&] {
      if (ready.wait_until(deadline) != std::future_status::ready)
        throw std::runtime_error("owner-call-callback-deadline");
      return ready.get();
    });
  };
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  const repo::RepoUserStorageGrantRequest grant{1, "client-grant", reference.dataPrefix,
    reference.objectName, static_cast<uint64_t>(now) + 120000};
  const auto responseString = [](const ResponseMessage& reply) {
    const auto payload = reply.getPayload();
    return std::string(payload.begin(), payload.end());
  };
  auto response = ownerCall(environment.user(), [&](auto timeout, auto complete) {
    return repo::RepoClientCompat::requestUserStorageGrant(environment.user(), target, grant, 15000,
      std::move(timeout), std::move(complete));
  });
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  const auto granted = repo::RepoUserStorageGrantReply::fromJson(responseString(response));
  BOOST_CHECK_EQUAL(granted.grant.ownerIdentity, owner);
  auto wrongTarget = target;
  wrongTarget.repoNode += "/wrong";
  response = ownerCall(environment.user(), [&](auto timeout, auto complete) {
    return repo::RepoClientCompat::requestUserStorageGrant(environment.user(), wrongTarget,
      grant, 15000, std::move(timeout), std::move(complete));
  });
  BOOST_CHECK(!response.getStatus());
  insert.storageBinding = {1, owner, grant.grantId, granted.grant.ownerEpoch};
  const auto verify = [producer](const ndn::Data& data) {
    return ndn::security::verifySignature(data, producer);
  };
  BOOST_CHECK_THROW(runWithFacePump(environment, [&] {
    return repo::RepoClientCompat::commitUserStorageOriginalPackets(*sourceWriter, target, insert,
      [] { return std::optional<std::vector<uint8_t>>{}; }, verify, ACK_COLLECTION_MS, 15000);
  }), std::invalid_argument);
  BOOST_CHECK(node->list().empty());
  size_t position = 0;
  const auto nextPacket = [&]() -> std::optional<std::vector<uint8_t>> {
    if (position == expectedWires.size()) return std::nullopt;
    return expectedWires[position++];
  };
  const auto inserted = runWithFacePump(environment, [&] {
    return repo::RepoClientCompat::commitUserStorageOriginalPackets(*sourceWriter, target, insert,
      nextPacket, verify, ACK_COLLECTION_MS, 15000);
  });
  BOOST_REQUIRE_EQUAL(inserted.lifecycleState, "COMMITTED");
  for (std::size_t attempt = 0; attempt < additionalCommits; ++attempt) {
    position = 0;
    const auto repeated = runWithFacePump(environment, [&] {
      return repo::RepoClientCompat::commitUserStorageOriginalPackets(*sourceWriter, target, insert,
        nextPacket, verify, ACK_COLLECTION_MS, 15000);
    });
    BOOST_REQUIRE_EQUAL(repeated.lifecycleState, "COMMITTED");
    BOOST_CHECK_EQUAL(repeated.operationId, inserted.operationId);
    BOOST_CHECK_EQUAL(repeated.generation, inserted.generation);
    BOOST_CHECK_EQUAL(repeated.sha256, inserted.sha256);
    BOOST_CHECK(repeated.packetNames == inserted.packetNames);
    BOOST_CHECK(repeated.packetOffsets == inserted.packetOffsets);
    BOOST_CHECK_EQUAL(position, expectedWires.size());
  }
  // commitUserStorageOriginalPackets has stopped its Source filter.
  // Remove the original files before the independent Owner retrieval.
  BOOST_REQUIRE(fs::remove(plain));
  BOOST_REQUIRE(fs::remove(cipher));
  const auto sourceSpoolReads = originalInsertFetches->load();
  const std::weak_ptr<repo::RepoNode> originalRepo = node;
  releaseRepoNodeServiceHandlersForRestart(environment.provider(1), servicePrefix, *node);
  runWithFacePump(environment, [&] { node.reset(); return true; });
  BOOST_REQUIRE(originalRepo.expired());
  node = openRepo();
  environment.pumpUntilWithAttributeAuthority([&] {
    return node->isOriginalDataServingReady();
  });
  BOOST_REQUIRE(node->isOriginalDataServingReady());
  // Owner is permitted to invoke MANIFEST, but is not the delegated Source writer.
  BOOST_CHECK_THROW(runWithFacePump(environment, [&] {
    return repo::RepoClientCompat::requestSelectedService(environment.user(),
      environment.provider(1).getName(), repoService(servicePrefix, "MANIFEST"),
      repo::encodeUserStorageInsertRequest(insert), ACK_COLLECTION_MS, 15000);
  }), std::runtime_error);
  response = ownerCall(environment.user(), [&](auto timeout, auto complete) {
    return repo::RepoClientCompat::requestUserStorageUsage(environment.user(), target, {}, 15000,
      std::move(timeout), std::move(complete));
  });
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  BOOST_CHECK(repo::RepoUserStorageUsageReply::fromJson(responseString(response))
    .usage.committedBytes > aggregate.size());
  response = ownerCall(environment.user(), [&](auto timeout, auto complete) {
    return repo::RepoClientCompat::requestUserStorageList(environment.user(), target, {}, 15000,
      std::move(timeout), std::move(complete));
  });
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  BOOST_REQUIRE_EQUAL(repo::RepoUserStorageListReply::fromJson(responseString(response))
    .objects.size(), 1U);
  // Exercise authenticated ACK readiness beyond the former 200ms profile.
  // The declared maximum is not a sleep: Core still closes on first trusted coverage.
  repo::RepoUserStoragePacketSetFetchLimits handoffLimits;
  handoffLimits.ackCollectionTimeMs = 1000;
  environment.provider(1).setAckThreads(1);
  environment.provider(1).setAckStrategyHandler(repoService(servicePrefix, "USER_STORAGE_LIST"),
    ServiceProvider::AckStrategyHandler([](const RequestMessage&) {
      std::this_thread::sleep_for(250ms);
      ServiceProvider::AckDecision ready;
      ready.status = true;
      ready.message = "delayed authenticated Repo ready";
      return ready;
    }));
  const auto readClaim = [&](ServiceUser& reader, uint32_t maxPackets) {
    repo::PersistentRepoClientConfig config;
    config.dataOnly = true;
    auto client = repo::RepoClient::makePersistent(
      std::shared_ptr<ServiceUser>(&reader, [](auto*) {}), config);
    repo::RepoDataFetch request;
    auto& claim = request.ownerClaim.emplace();
    claim.target = {target.repoNode, target.providerIdentity, target.servicePrefix};
    claim.objectName = reference.objectName;
    claim.maxPacketCount = maxPackets;
    claim.maxPacketWireBytes = handoffLimits.maxPacketWireBytes;
    claim.ackCollectionTimeMs = handoffLimits.ackCollectionTimeMs;
    request.verifyWire = std::make_shared<const std::function<bool(const std::vector<uint8_t>&)>>(
      [verify](const auto& wire) { return verify(ndn::Data(ndn::Block(wire))); });
    return runWithFacePump(environment, [&] {
      repo::RepoOperationOptions options;
      options.deadline = std::chrono::steady_clock::now() + 15s;
      return client.fetchData(request, options);
    });
  };
  auto ownerRead = readClaim(environment.user(), handoffLimits.maxPacketCount);
  BOOST_REQUIRE(ownerRead.ownerPacketSet);
  BOOST_CHECK(ownerRead.packets.empty());
  const auto& verified = *ownerRead.ownerPacketSet;
  BOOST_CHECK(&ownerRead.packetWires() == &verified.packetWires());
  BOOST_CHECK_EQUAL(originalInsertFetches->load(), sourceSpoolReads);
  BOOST_CHECK(verified.packetWires() == expectedWires);
  BOOST_CHECK_EQUAL(verified.claim().object.wireSha256, reference.expectedSha256);
  BOOST_CHECK_EQUAL(verified.manifest().size, aggregate.size());
  BOOST_CHECK_EQUAL(ownerRead.wireBytes, aggregate.size());
  std::vector<ndn::Buffer> recoveredWires;
  for (const auto& wire : verified.packetWires())
    recoveredWires.emplace_back(wire.begin(), wire.end());
  const auto materialize = [&](const auto& expectedNaming) {
    return runWithFacePump(environment, [&] {
      di::nativeMaterializeProtectedKvPackets(recoveredWires, protectedReference,
        packets.rootName, cipher, packetLimits,
        [&](const ndn::Buffer& wire, const ndn::Name& producerIdentity) {
          return environment.provider(2).validateProducerPacketWireUntil(wire, producerIdentity,
            std::chrono::steady_clock::now() + 5s);
        }, [] {}, {}, expectedNaming);
      return true;
    });
  };
  auto staleNaming = naming;
  --staleNaming.epoch;
  BOOST_CHECK_THROW(materialize(staleNaming), std::exception);
  BOOST_CHECK(!fs::exists(cipher));
  materialize(naming);
  BOOST_CHECK_EQUAL(di::test::protectedKv::read(cipher), expectedCipher);
  const auto recipient = environment.keyChain().getPib().getIdentity(
    environment.provider(2).getName()).getDefaultKey().getDefaultCertificate();
  BOOST_CHECK(recipient.getIdentity() != producer.getIdentity());
  BOOST_CHECK(recipient.getIdentity() != ownerCertificate.getIdentity());
  const auto recipientKey = recipient.getPublicKey();
  di::NativeProtectedKvRecipientBindingV1 binding;
  binding.requesterIdentity = ownerCertificate.getIdentity();
  binding.recipientIdentity = recipient.getIdentity();
  binding.recipientCertificateName = recipient.getName();
  binding.recipientPublicKeyDigest = "sha256:" + sha256(
    std::vector<uint8_t>(recipientKey.begin(), recipientKey.end()));
  binding.serviceName = sourceAssignment.service;
  binding.requestId = ndn::Name(profile.userIdentity).append("restore").append("10");
  binding.authorizationBinding = "owner-checkpoint-target-lease";
  binding.planDigest = di::nativePlanningDigest("authenticated restore plan");
  binding.roleName = state.originIdentity.roleName;
  binding.expiresAtMs = static_cast<uint64_t>(now) + 120000;
  binding.packetRoot = packets.rootName;
  const auto restoreDeadline = std::chrono::steady_clock::now() + 15s;
  auto recipientAssignment = sourceAssignment;
  recipientAssignment.workDeadline = restoreDeadline;
  recipientAssignment.workCurrent = [&] {
    return environment.provider(2).hasProviderPermissionForService(binding.serviceName);
  };
  ServiceProvider::CollaborationContext recipientContext(environment.provider(2),
    binding.requesterIdentity, binding.requestId, {}, recipientAssignment);
  const auto requireRestoreCurrent = [&] {
    if (std::chrono::steady_clock::now() >= restoreDeadline ||
        !recipientContext.hasCurrentWorkAuthority())
      throw std::runtime_error("test restore attempt expired");
  };
  const auto capsule = di::nativeWrapProtectedKvKeyForRecipient(
    protectedReference, ownerCertificate, environment.keyChain(), recipientKey, binding,
    requireRestoreCurrent);
  const auto recover = [&](const auto& targetCertificate, const auto& expectedBinding,
                           const auto& requireCurrent) {
    di::nativeRecoverProtectedPortableKvCheckpointForRecipient(cipher, restored,
      protectedReference, capsule, targetCertificate, environment.keyChain(), expectedBinding,
      protectedLimits, requireCurrent);
  };
  BOOST_CHECK_THROW(recover(producer, binding, requireRestoreCurrent), std::exception);
  auto wrongRoot = binding;
  wrongRoot.packetRoot = ndn::Name(binding.packetRoot.getPrefix(-2))
    .append(std::string(32, 'x')).append("MANIFEST");
  BOOST_CHECK_THROW(recover(recipient, wrongRoot, requireRestoreCurrent), std::exception);
  BOOST_CHECK_THROW(recover(recipient, binding, [] {
    throw std::runtime_error("restore cancelled");
  }), std::runtime_error);
  BOOST_CHECK(!fs::exists(restored));
  runWithFacePump(environment, [&] {
    di::nativeRecoverProtectedPortableKvCheckpointForRecipient(cipher, restored,
      protectedReference, capsule, binding, protectedLimits,
      [&](const auto& wrapped, const auto& certificate, const auto& keyDigest,
          const auto& aad, const auto& consume) {
        return recipientContext.consumeRecipientAssignmentCurrent(wrapped, certificate, keyDigest,
          aad, restoreDeadline, consume);
      }, requireRestoreCurrent);
    return true;
  });
  BOOST_CHECK_EQUAL(di::test::protectedKv::read(restored), expectedPlain);
  const auto recovered = di::nativeReadPrivatePortableKvCheckpoint(restored, portableLimits);
  BOOST_REQUIRE_EQUAL(recovered.components.size(), state.components.size());
  BOOST_CHECK(recovered.components.front().tensorWire == state.components.front().tensorWire);
  auto renewal = grant;
  renewal.grantId = "renewed-source-grant";
  response = ownerCall(environment.user(), [&](auto timeout, auto complete) {
    return repo::RepoClientCompat::requestUserStorageGrant(environment.user(), target, renewal, 15000,
      std::move(timeout), std::move(complete));
  });
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  const auto renewedGrant = repo::RepoUserStorageGrantReply::fromJson(responseString(response));
  auto renewedInsert = insert;
  renewedInsert.operationId = "renewed-source-operation";
  renewedInsert.storageBinding.grantId = renewal.grantId;
  renewedInsert.storageBinding.ownerEpoch = renewedGrant.grant.ownerEpoch;
  position = 0;
  const auto renewed = runWithFacePump(environment, [&] {
    return repo::RepoClientCompat::commitUserStorageOriginalPackets(*sourceWriter, target, renewedInsert,
      nextPacket, verify, ACK_COLLECTION_MS, 15000);
  });
  BOOST_CHECK_EQUAL(renewed.operationId, inserted.operationId);
  auto otherGrant = grant;
  otherGrant.grantId = "second-owner-grant";
  response = ownerCall(*secondOwner, [&](auto timeout, auto complete) {
    return repo::RepoClientCompat::requestUserStorageGrant(*secondOwner, target, otherGrant, 15000,
      std::move(timeout), std::move(complete));
  });
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  const auto otherGranted = repo::RepoUserStorageGrantReply::fromJson(responseString(response));
  auto sharedInsert = insert;
  sharedInsert.operationId = "second-owner-original";
  sharedInsert.storageBinding = {1,
    secondOwner->getName().toUri(ndn::name::UriFormat::ALTERNATE), otherGrant.grantId,
    otherGranted.grant.ownerEpoch};
  position = 0;
  const auto shared = runWithFacePump(environment, [&] {
    return repo::RepoClientCompat::commitUserStorageOriginalPackets(*sourceWriter, target, sharedInsert,
      nextPacket, verify, ACK_COLLECTION_MS, 15000);
  });
  BOOST_CHECK_EQUAL(shared.operationId, inserted.operationId);
  BOOST_CHECK_NE(shared.operationId, sharedInsert.operationId);
  BOOST_CHECK_EQUAL(node->core().list().size(), 1U);
  auto otherVerified = readClaim(*secondOwner, handoffLimits.maxPacketCount);
  BOOST_REQUIRE(otherVerified.ownerPacketSet);
  BOOST_CHECK(otherVerified.packetWires() == expectedWires);
  auto changed = verified.claim();
  ++changed.object.generation;
  BOOST_CHECK_THROW(runWithFacePump(environment, [&] {
    return repo::RepoClientCompat::revalidateCurrentUserStorageClaim(
      environment.user(), target, changed, 15000, handoffLimits);
  }), std::runtime_error);
  BOOST_CHECK_THROW(readClaim(environment.user(), 1), std::runtime_error);
  const repo::RepoUserStorageDeleteRequest cleanup{1, "client-cleanup", reference.objectName,
    granted.grant.ownerEpoch};
  response = ownerCall(environment.user(), [&](auto timeout, auto complete) {
    return repo::RepoClientCompat::requestUserStorageDelete(environment.user(), target, cleanup, 15000,
      std::move(timeout), std::move(complete));
  });
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  BOOST_CHECK_EQUAL(repo::RepoUserStorageDeleteReply::fromJson(responseString(response)).state,
    "DELETED");
  BOOST_CHECK_THROW(runWithFacePump(environment, [&] {
    return repo::RepoClientCompat::revalidateCurrentUserStorageClaim(
      environment.user(), target, verified.claim(), 15000, handoffLimits);
  }), std::runtime_error);
  BOOST_CHECK(node->core().has(reference.objectName));
  response = ownerCall(*secondOwner, [&](auto timeout, auto complete) {
    auto otherCleanup = cleanup;
    otherCleanup.cleanupId = "second-owner-cleanup";
    otherCleanup.ownerEpoch = otherGranted.grant.ownerEpoch;
    return repo::RepoClientCompat::requestUserStorageDelete(*secondOwner, target, otherCleanup, 15000,
      std::move(timeout), std::move(complete));
  });
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  BOOST_CHECK_EQUAL(repo::RepoUserStorageDeleteReply::fromJson(responseString(response)).state,
    "DELETED");
  BOOST_CHECK(node->core().list().empty());
  // Qualify the v3 writer filter, Repo proof path, persistent originals and
  // the real Owner read after re-opening the store.
  SegmentManifestScope manifestScope{sourceIdentity, ndn::Name(sourceIdentity)
    .append("NDNSF").append("REPO_TEST").append(std::string(40, 'x')).appendVersion(1)};
  manifestScope.bindingDigest[0] = 0x81;
  constexpr uint32_t manifestSources = 3840;
  std::vector<ndn::ConstBufferPtr> contents;
  for (uint32_t i = 0; i < manifestSources; ++i) {
    contents.push_back(std::make_shared<const ndn::Buffer>(
      ndn::Buffer{static_cast<uint8_t>(i), 0x71}));
  }
  const auto manifestPublication = ManifestPublication::prepare(environment.keyChain(),
    ndn::security::signingByCertificate(producer), manifestScope,
    {manifestSources, 1024U * 1024U, manifestSources}, contents, ndn::Buffer{1, 2},
    ndn::time::milliseconds(10000));
  const auto manifestObject = manifestScope.rootName().toUri(ndn::name::UriFormat::ALTERNATE);
  const auto clientConfig = [&] {
    repo::PersistentRepoClientConfig config;
    config.servicePrefix = servicePrefix;
    config.providerScope = {ndn::Name(target.providerIdentity)};
    config.dataOnly = true;
    return config;
  };
  auto ownerHandle = std::shared_ptr<ServiceUser>(&environment.user(), [](ServiceUser*) {});
  auto manifestReader = repo::RepoClient::makePersistent(ownerHandle, clientConfig());
  const repo::RepoTarget manifestTarget{target.repoNode, target.providerIdentity,
                                        target.servicePrefix};
  const repo::RepoWriteAuthorization manifestGrant{manifestTarget,
    sourceIdentity.toUri(ndn::name::UriFormat::ALTERNATE), manifestObject,
    "client-segment-manifest", static_cast<uint64_t>(now) + 120000};
  const auto manifestGrantReply = [&] {
    std::atomic<unsigned> grantStarts{0};
    std::atomic<unsigned> offFaceStarts{0};
    environment.user().setRequestLifecycleCallback(
      [&](const ServiceUser::RequestLifecycleStatus& status) {
        if (status.serviceName != repoService(servicePrefix, "USER_STORAGE_GRANT") ||
            status.state != ServiceUser::RequestLifecycleState::QUEUED_LOCAL) {
          return;
        }
        ++grantStarts;
        if (!environment.user().isOnIoThread())
          ++offFaceStarts;
      });
    const auto clearCallback = ndn::make_scope_exit([&] {
      environment.user().setRequestLifecycleCallback({});
    });
    const auto grant = runWithFacePump(environment, [&] {
      return manifestReader.authorizeWrite(manifestGrant,
        {std::chrono::steady_clock::now() + 15s, {}, {}});
    });
    BOOST_CHECK_EXCEPTION(runWithFacePump(environment, [&] {
      return manifestReader.authorizeWrite(manifestGrant,
        {std::chrono::steady_clock::now() + 15s,
         [] { throw std::runtime_error("test-grant-cancelled"); }, {}});
    }), std::runtime_error, [](const auto& error) {
      return std::string_view(error.what()) == "test-grant-cancelled";
    });
    BOOST_CHECK_EQUAL(grantStarts.load(), 1U);
    BOOST_CHECK_EQUAL(offFaceStarts.load(), 0U);
    BOOST_CHECK_EQUAL(grant.ownerIdentity, owner);
    return grant;
  }();
  auto manifestInsert = repo::makeManifestInsertRequest(manifestPublication, sourceIdentity,
    "client-manifest-original", 1, {1, owner, manifestGrant.grantId,
      manifestGrantReply.ownerEpoch});
  manifestInsert.schemaVersion = 4;
  std::vector<std::vector<uint8_t>> manifestWires;
  std::size_t manifestWireBytes = 0;
  std::size_t ordinaryNameBytes = 0;
  std::size_t sourceFullNameBytes = 0;
  for (const auto& packet : manifestPublication.packets()) {
    const auto& wire = packet.wireEncode();
    manifestWires.emplace_back(wire.begin(), wire.end());
    manifestWireBytes += wire.size();
    ordinaryNameBytes += packet.getName().toUri(ndn::name::UriFormat::CANONICAL).size();
    if (packet.getName()[-1].isSegment()) {
      sourceFullNameBytes += packet.getFullName().toUri(ndn::name::UriFormat::CANONICAL).size();
    }
  }
  BOOST_REQUIRE_LE(ordinaryNameBytes, 512U << 10);
  BOOST_REQUIRE_GT(sourceFullNameBytes, 512U << 10);
  const repo::RepoPreparedManifest preparedManifest{ManifestPublication(manifestPublication)};
  BOOST_REQUIRE_EQUAL(preparedManifest.wireSha256(), manifestInsert.reference.expectedSha256);
  auto manifestWriter = repo::RepoClient::makePersistent(sourceWriter, clientConfig());
  const auto publishManifest = [&](const repo::RepoUserStorageInsertRequest& request,
                                   bool prepared = false) {
    const auto& indexManifest = *request.reference.packetSetMetadata;
    std::size_t index = 0;
    repo::RepoDataPublication input;
    input.packets.emplace();
    input.packets->packetNames = indexManifest.packetNames;
    input.packets->packetOffsets = indexManifest.packetOffsets;
    input.packets->expectedWireBytes = request.reference.expectedSize;
    input.packets->expectedDigest = "sha256:" + request.reference.expectedSha256;
    if (!prepared) {
      input.packets->next = [&](auto& wire) {
        if (index == manifestWires.size()) return false;
        wire = manifestWires[index++];
        return true;
      };
    }
    input.target = manifestTarget;
    input.producerIdentity = sourceIdentity.toUri();
    input.ownerIdentity = request.storageBinding.ownerIdentity;
    input.grantId = request.storageBinding.grantId;
    input.ownerEpoch = request.storageBinding.ownerEpoch;
    input.generation = request.generation;
    input.idempotencyKey = request.operationId;
    auto scope = manifestScope;
    scope.bindingDigest = *request.segmentManifestBinding;
    input.segmentManifest = std::make_shared<const SegmentManifestScope>(std::move(scope));
    input.compactSegmentManifestInsert = request.schemaVersion == 4;
    repo::RepoOperationOptions options;
    options.deadline = std::chrono::steady_clock::now() + 15s;
    if (!prepared)
      return manifestWriter.publishData(input, options);
    // Keep the independently indexed original wires for comparison after restart.
    return manifestWriter.publishPreparedManifest(input,
      repo::RepoPreparedManifest{ManifestPublication(manifestPublication)}, options);
  };
  const auto commitManifest = [&](const repo::RepoUserStorageInsertRequest& request,
                                  bool prepared = false) {
    return runWithFacePump(environment, [&] { return publishManifest(request, prepared); });
  };
  const auto originalLast = manifestWires.back();
  const auto fetchesBeforeMalformed = manifestInsertFetches.load();
  for (const bool trailing : {false, true}) {
    BOOST_TEST_CONTEXT("malformed original, trailing bytes: " << trailing) {
      if (trailing) {
        manifestWires.back().push_back(0);
      }
      else {
        manifestWires.back().pop_back();
      }
      BOOST_CHECK_EXCEPTION(commitManifest(manifestInsert), std::invalid_argument,
        [](const auto& error) {
          return std::string_view(error.what()) == "repo-original-publication-packet-invalid";
        });
      manifestWires.back() = originalLast;
      BOOST_CHECK_EQUAL(manifestInsertFetches.load(), fetchesBeforeMalformed);
      BOOST_CHECK(node->core().list().empty());
    }
  }
  auto wrongManifest = manifestInsert;
  wrongManifest.segmentManifestBinding->front() ^= 1;
  const auto wrongBinding = [](const auto& error) {
    return std::string(error.what()) == "segment-manifest-binding";
  };
  BOOST_CHECK_EXCEPTION(commitManifest(wrongManifest), std::invalid_argument, wrongBinding);
  BOOST_CHECK_EXCEPTION(commitManifest(wrongManifest, true), std::invalid_argument,
    [](const auto& error) {
      return std::string_view(error.what()) ==
             "repo-original-publication-prepared-scope-or-count-mismatch";
    });
  auto wrongOffsets = manifestInsert;
  ++wrongOffsets.reference.packetSetMetadata->packetOffsets.at(1);
  BOOST_CHECK_EXCEPTION(commitManifest(wrongOffsets), std::invalid_argument, [](const auto& error) {
    return std::string_view(error.what()) == "repo-original-publication-packet-offsets-mismatch";
  });
  BOOST_CHECK_EXCEPTION(commitManifest(wrongOffsets, true), std::invalid_argument,
    [](const auto& error) {
      return std::string_view(error.what()) == "repo-original-publication-packet-offsets-mismatch";
    });
  auto wrongPreparedDigest = manifestInsert;
  auto& digestPrefix = wrongPreparedDigest.reference.expectedSha256.front();
  digestPrefix = digestPrefix == '0' ? '1' : '0';
  BOOST_CHECK_EXCEPTION(commitManifest(wrongPreparedDigest, true), std::invalid_argument,
    [](const auto& error) {
      return std::string_view(error.what()) == "repo-original-publication-digest-or-size-mismatch";
    });
  BOOST_CHECK_EQUAL(manifestInsertFetches.load(), fetchesBeforeMalformed);
  BOOST_CHECK(node->core().list().empty());
  auto wrongGrant = manifestInsert;
  wrongGrant.storageBinding.grantId += "-unknown";
  BOOST_CHECK_EXCEPTION(commitManifest(wrongGrant, true), std::runtime_error, [](const auto& error) {
    return std::string(error.what()) ==
           "repo-original-publication-insert-not-confirmed: repo-user-storage-unauthorized";
  });
  BOOST_CHECK_EXCEPTION(node->insertWirePackets(manifestInsert, manifestWires,
    sourceIdentity.toUri(ndn::name::UriFormat::ALTERNATE)), std::invalid_argument,
    [](const auto& error) {
      return std::string(error.what()) == "repo-manifest-insert-requires-network-proof";
    });
  const std::vector<std::pair<std::string, ndn::Name>> missingPackets{
    {"root", manifestScope.rootName()}, {"page", manifestScope.pageName(0)},
    {"source", manifestScope.sourceName(128)}};
  for (const auto& [kind, missing] : missingPackets) {
    BOOST_TEST_CONTEXT("missing manifest " << kind) {
      FaultProfile faults;
      faults.dropDataPredicate = [missing](const auto& data) { return data.getName() == missing; };
      auto attempt = environment.beginRequest("repo-manifest-missing-" + kind, std::move(faults));
      environment.markRequestPublished(attempt);
      BOOST_CHECK_EXCEPTION(commitManifest(manifestInsert), std::runtime_error,
        [](const auto& error) {
          const std::string message(error.what());
          return message == "repo-original-publication-insert-not-confirmed: "
                            "repo-original-packet-timeout" ||
                 message == "repo-original-publication-insert-not-confirmed: "
                            "repo-original-packet-fetch-deadline";
        });
      BOOST_CHECK_GT(environment.bridgeStats().droppedPackets, 0U);
      BOOST_CHECK(node->core().list().empty());
      environment.resetRequest(attempt);
    }
  }
  BOOST_CHECK(node->core().list().empty());
  const auto fetchesBeforeAdmitted = manifestInsertFetches.load();
  const auto admittedManifest = [&] {
    const auto& source = manifestPublication.packets().back();
    const auto fullName = source.getFullName();
    std::vector<ndn::time::milliseconds> lifetimes;
    ndn::signal::ScopedConnection observed = environment.providerFace(1).onSendInterest.connect(
      [&](const ndn::Interest& interest) {
        if (interest.getName() == fullName)
          lifetimes.push_back(interest.getInterestLifetime());
      });
    FaultProfile faults;
    faults.dropDataPredicate = [&](const auto& data) {
      return data.getName() == source.getName() && lifetimes.size() < 4;
    };
    auto attempt = environment.beginRequest("repo-manifest-source-recovery", std::move(faults));
    const auto reset = ndn::make_scope_exit([&] { environment.resetRequest(attempt); });
    std::atomic<unsigned> fetchedAttempts{0};
    afterManifestFetch = [&](auto deadline) {
      if (++fetchedAttempts == 1)
        std::this_thread::sleep_until(deadline);
    };
    const auto resetFetch = ndn::make_scope_exit([&] { afterManifestFetch = {}; });
    environment.markRequestPublished(attempt);
    auto result = commitManifest(manifestInsert, true);
    BOOST_REQUIRE_GE(lifetimes.size(), 4U);
    BOOST_CHECK(std::is_sorted(lifetimes.begin(), lifetimes.begin() + 4));
    BOOST_CHECK(lifetimes[3] <= ndn::time::seconds(1));
    BOOST_CHECK_EQUAL(fetchedAttempts.load(), 2U);
    return result;
  }();
  BOOST_CHECK_EQUAL(manifestInsertFetches.load(), fetchesBeforeAdmitted + 2);
  BOOST_CHECK_EQUAL(sourceWindow->peak(), 16U);
  BOOST_REQUIRE(admittedManifest.packetSet);
  BOOST_REQUIRE_EQUAL(admittedManifest.packetSet->lifecycleState, "COMMITTED");
  BOOST_CHECK_EQUAL(admittedManifest.packetSet->packetNames.size(), manifestWires.size());
  auto indexedRetry = manifestInsert;
  indexedRetry.schemaVersion = 3;
  auto& indexedSourceName = indexedRetry.reference.packetSetMetadata->packetNames.back();
  const auto alternateName = ndn::Name(indexedSourceName).toUri(ndn::name::UriFormat::ALTERNATE);
  BOOST_REQUIRE_NE(alternateName, indexedSourceName);
  indexedSourceName = alternateName;
  const auto retry = commitManifest(indexedRetry);
  BOOST_REQUIRE(retry.packetSet);
  BOOST_CHECK_EQUAL(retry.packetSet->wireDigest, admittedManifest.packetSet->wireDigest);
  BOOST_CHECK_EQUAL(retry.packetSet->operationId, admittedManifest.packetSet->operationId);
  repo::ArtifactReference storedReference;
  storedReference.digestAlgorithm = "sha256";
  storedReference.contentDigest = node->core().getManifest(manifestObject).sha256;
  const auto storedPayload = committedPayloadPath(temporary.path() / "objects", storedReference);
  const auto originalPayload = readFile(storedPayload);
  BOOST_REQUIRE(!originalPayload.empty());
  auto corruptedPayload = originalPayload;
  corruptedPayload.back() ^= 0xff;
  writeFile(storedPayload, corruptedPayload);
  BOOST_CHECK_EXCEPTION(commitManifest(indexedRetry), std::runtime_error, [](const auto& error) {
    return std::string(error.what()) ==
           "repo-original-publication-insert-not-confirmed: repo-data-wire-conflict";
  });
  BOOST_CHECK(readFile(storedPayload) == corruptedPayload);
  writeFile(storedPayload, originalPayload);
  auto renewedManifestGrant = manifestGrant;
  renewedManifestGrant.grantId += "-renewed";
  const auto renewedManifestGrantReply = runWithFacePump(environment, [&] {
    return manifestReader.authorizeWrite(renewedManifestGrant,
      {std::chrono::steady_clock::now() + 15s, {}, {}});
  });
  auto reusedManifest = manifestInsert;
  reusedManifest.operationId += "-reuse";
  reusedManifest.storageBinding.grantId = renewedManifestGrantReply.grantId;
  reusedManifest.storageBinding.ownerEpoch = renewedManifestGrantReply.ownerEpoch;
  const auto reuse = commitManifest(reusedManifest);
  BOOST_REQUIRE(reuse.packetSet);
  BOOST_CHECK_EQUAL(reuse.packetSet->operationId, admittedManifest.packetSet->operationId);
  BOOST_CHECK_EQUAL(reuse.packetSet->wireDigest, admittedManifest.packetSet->wireDigest);
  BOOST_CHECK(reuse.packetSet->packetNames == admittedManifest.packetSet->packetNames);
  auto conflictingRetry = manifestInsert;
  ++conflictingRetry.generation;
  BOOST_CHECK_EXCEPTION(commitManifest(conflictingRetry), std::runtime_error, [](const auto& error) {
    return std::string(error.what()).find("repo-user-storage-operation-conflict") !=
           std::string::npos;
  });
  // Keep the authenticated transport and production MANIFEST handler. Inject a
  // lost INSERT receipt after the real commit, then try the same hint with no
  // commit for the requested operation and with a different operation ID.
  auto wrongReceiptOperation = std::make_shared<std::atomic<bool>>(false);
  environment.provider(1).addService(repoService(servicePrefix, "INSERT"),
    [](const RequestMessage&) {
      ServiceProvider::AckDecision ack;
      ack.status = true;
      ack.message = "repo-ready";
      return ack;
    },
    [wrongReceiptOperation](const ndn::Name&, const ndn::Name&, const ndn::Name&,
                            const ndn::Name&, const RequestMessage& request) {
      const auto payload = request.getPayload();
      const auto insert = repo::decodeUserStorageInsertRequest({payload.begin(), payload.end()});
      repo::RepoOperationStatus status;
      status.operationId = insert.operationId;
      status.objectName = insert.reference.objectName;
      status.operation = "INSERT";
      if (wrongReceiptOperation->load())
        status.operationId += "-different";
      status.state = "UNKNOWN";
      status.message = "repo-user-storage-commit-receipt-no-longer-current";
      const auto output = status.toJson();
      return makeSyntheticResponse(ndn::Buffer(output.data(), output.size()));
    });
  const auto recoveredReceipt = commitManifest(manifestInsert);
  BOOST_REQUIRE(recoveredReceipt.packetSet);
  BOOST_CHECK_EQUAL(recoveredReceipt.packetSet->operationId, admittedManifest.packetSet->operationId);
  BOOST_CHECK_EQUAL(recoveredReceipt.packetSet->wireDigest, admittedManifest.packetSet->wireDigest);
  BOOST_CHECK(recoveredReceipt.packetSet->packetNames == admittedManifest.packetSet->packetNames);
  auto absentCommit = manifestInsert;
  absentCommit.operationId += "-no-commit";
  BOOST_CHECK_EXCEPTION(commitManifest(absentCommit), std::runtime_error, [](const auto& error) {
    return std::string_view(error.what()).find("repo-owned-manifest-claim-mismatch") !=
           std::string_view::npos;
  });
  wrongReceiptOperation->store(true);
  BOOST_CHECK_EXCEPTION(commitManifest(manifestInsert), std::runtime_error, [](const auto& error) {
    return std::string_view(error.what()) == "repo-original-publication-insert-not-confirmed: "
                                            "repo-user-storage-commit-receipt-no-longer-current";
  });
  const std::weak_ptr<repo::RepoNode> previousManifestRepo = node;
  releaseRepoNodeServiceHandlersForRestart(environment.provider(1), servicePrefix, *node);
  runWithFacePump(environment, [&] { node.reset(); return true; });
  BOOST_REQUIRE(previousManifestRepo.expired());
  node = openRepo();
  environment.pumpUntilWithAttributeAuthority([&] {
    return node->isOriginalDataServingReady();
  });
  BOOST_REQUIRE(node->isOriginalDataServingReady());
  const auto readManifest = [&](const SegmentManifestScope& scope, uint32_t window = 8,
                                bool targeted = false) {
    repo::RepoDataFetch input;
    input.ownerClaim.emplace();
    input.ownerClaim->objectName = manifestObject;
    input.ownerClaim->target = manifestTarget;
    input.ownerClaim->manifestFetchWindow = window;
    input.ownerClaim->targetedExactOwnerClaims = targeted;
    input.ownerClaim->segmentManifest = std::make_shared<const SegmentManifestScope>(scope);
    return runWithFacePump(environment, [&] {
      repo::RepoOperationOptions options;
      options.deadline = std::chrono::steady_clock::now() + 15s;
      return manifestReader.fetchData(input, options);
    });
  };
  auto wrongScope = manifestScope;
  wrongScope.bindingDigest.front() ^= 1;
  BOOST_CHECK_EXCEPTION(readManifest(wrongScope), std::invalid_argument, wrongBinding);
  BOOST_CHECK_EXCEPTION(readManifest(manifestScope, 4097), std::invalid_argument,
    [](const auto& error) {
      return std::string_view(error.what()) == "repo-user-storage-packet-set-request-invalid";
    });
  const auto reopened = readManifest(manifestScope);
  BOOST_REQUIRE(reopened.ownerPacketSet);
  BOOST_CHECK(reopened.ownerPacketSet->packetWires() == manifestWires);
  BOOST_CHECK_EQUAL(reopened.wireBytes, manifestWireBytes);
  BOOST_CHECK_EQUAL(reopened.ownerPacketSet->manifest().toJson(),
                    node->core().getManifest(manifestObject).toJson());
  const auto targetedRead = readManifest(manifestScope, 0, true);
  BOOST_REQUIRE(targetedRead.ownerPacketSet);
  BOOST_CHECK(targetedRead.packetWires() == manifestWires);
  BOOST_CHECK_EQUAL(targetedRead.wireBytes, manifestWireBytes);

  // The ordinary read entry, not the Owner claim: the caller holds the committed
  // manifest and asks for exactly its packets. With the Producer scope attached the
  // client must check the root, pages and segments itself, so no per-packet verifier
  // is supplied. Without a scope this historical shape still needs one.
  const auto committedManifest = node->core().getManifest(manifestObject);
  const auto manifestBoundFetch = [&](const SegmentManifestScope& scope, bool attachScope) {
    repo::RepoDataFetch input;
    input.manifestBound.emplace();
    input.manifestBound->manifest =
      std::make_shared<const repo::RepoObjectManifest>(committedManifest);
    input.manifestBound->objectName = committedManifest.objectName;
    input.manifestBound->dataPrefix = committedManifest.dataPrefix;
    input.manifestBound->expectedSha256 = committedManifest.sha256;
    input.manifestBound->expectedWireBytes = committedManifest.size;
    input.manifestBound->producerIdentity = sourceIdentity.toUri();
    input.target = manifestTarget;
    if (attachScope)
      input.manifestBound->segmentManifest =
        std::make_shared<const SegmentManifestScope>(scope);
    return runWithFacePump(environment, [&] {
      repo::RepoOperationOptions options;
      options.deadline = std::chrono::steady_clock::now() + 15s;
      return manifestReader.fetchData(input, options);
    });
  };
  repo::RepoDataFetch ambiguous;
  ambiguous.manifestBound.emplace();
  ambiguous.packetNames.push_back(manifestObject);
  repo::RepoOperationOptions bounded;
  bounded.deadline = std::chrono::steady_clock::now() + 1s;
  BOOST_CHECK_EXCEPTION(manifestReader.fetchData(ambiguous, bounded), std::invalid_argument,
    [] (const auto& error) {
      return std::string_view(error.what()) == "fetchData requires exactly one packet source";
    });
  const auto scopedBound = manifestBoundFetch(manifestScope, true);
  BOOST_CHECK(scopedBound.packets == manifestWires);
  BOOST_CHECK(scopedBound.digestVerified);
  BOOST_CHECK_EQUAL(scopedBound.wireDigest,
                    repo::canonicalSha256Digest("sha256:" + manifestInsert.reference.expectedSha256));
  BOOST_CHECK(!scopedBound.ownerPacketSet);
  // A scope that does not belong to the committed manifest is refused before any
  // fetch, and never re-reads through the historical path.
  auto foreignBoundScope = manifestScope;
  foreignBoundScope.objectPrefix = ndn::Name(sourceIdentity).append("NDNSF").append("OTHER");
  BOOST_CHECK_EXCEPTION(manifestBoundFetch(foreignBoundScope, true), std::invalid_argument,
    [](const auto& error) {
      return std::string_view(error.what()) ==
             "manifestBound received a scope that does not match the committed manifest";
    });
  // The unscoped historical shape keeps its verifier requirement.
  BOOST_CHECK_EXCEPTION(manifestBoundFetch(manifestScope, false), repo::RepoClientError,
    [](const auto& error) {
      return error.code() == "VERIFIER_REQUIRED" && error.phase() == "fetchData";
    });

  const repo::RepoUserStorageDeleteRequest manifestCleanup{1, "client-manifest-cleanup",
    manifestObject, manifestGrantReply.ownerEpoch};
  // Advance the Owner's deletion fence after the original packets have passed
  // manifest validation, while the fresh operation still has to commit.
  std::promise<void> fetched;
  std::promise<void> release;
  auto fetchReady = fetched.get_future();
  const auto releaseReady = release.get_future().share();
  afterManifestFetch = [&](auto deadline) {
    fetched.set_value();
    if (releaseReady.wait_until(deadline) != std::future_status::ready) {
      throw std::runtime_error("manifest fixture commit barrier timed out");
    }
  };
  auto racingInsert = manifestInsert;
  racingInsert.operationId += "-in-flight-at-delete";
  const auto overlapped = runWithFacePump(environment, [&] {
    auto pendingWrite = std::async(std::launch::async, [&]() -> std::string {
      try {
        (void)publishManifest(racingInsert);
        return {};
      }
      catch (const std::runtime_error& error) {
        return error.what();
      }
    });
    auto releaseGuard = ndn::make_scope_exit([&] { release.set_value(); });
    if (fetchReady.wait_for(8s) != std::future_status::ready) {
      throw std::runtime_error("manifest fixture did not reach the commit barrier");
    }
    auto pendingDelete = submitOwnerCall(environment.user(), [&](auto timeout, auto complete) {
      return repo::RepoClientCompat::requestUserStorageDelete(environment.user(), target,
        manifestCleanup, 4000, std::move(timeout), std::move(complete));
    });
    if (pendingDelete.wait_for(4s) != std::future_status::ready) {
      throw std::runtime_error("manifest fixture Owner deletion did not complete");
    }
    auto deleted = pendingDelete.get();
    release.set_value();
    releaseGuard.release();
    return std::make_pair(std::move(deleted), pendingWrite.get());
  });
  afterManifestFetch = {};
  response = overlapped.first;
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  BOOST_CHECK_EQUAL(repo::RepoUserStorageDeleteReply::fromJson(responseString(response)).state,
    "DELETED");
  BOOST_CHECK_EQUAL(overlapped.second,
    "repo-original-publication-insert-not-confirmed: repo-user-storage-deleted");
  BOOST_CHECK_THROW(readManifest(manifestScope), std::runtime_error);
  BOOST_CHECK(node->core().list().empty());

  // The DI helper consumes the existing protected owner receipt and the same
  // authenticated RepoClient path; it does not prepare or re-sign model Data.
  repo::StorageCapability sourceCapability;
  sourceCapability.repoNode = "/logical/model-source";
  sourceCapability.freeBytes = 4U << 20;
  auto sourceRepo = std::make_shared<repo::RepoCore>(sourceCapability,
    repo::makeFilesystemRepoStore((temporary.path() / "model-source").string(),
                                 1U << 20, 1U << 20));
  auto sourceStore = std::make_shared<repo::RepoEncryptedLargeDataStore>(sourceRepo);
  sourceWriter->setEncryptedLargeDataRangeStore(sourceStore);
  const auto modelDeadline = std::chrono::steady_clock::now() + 90s;
  const auto request = runWithFacePump(environment, [&] {
    auto completion = std::make_shared<std::promise<PreparedServiceRequest>>();
    auto result = completion->get_future();
    sourceWriter->postToIo([&, completion] {
      try { completion->set_value(sourceWriter->prepareServiceRequest(
        repoService(servicePrefix, "INSERT").toUri())); }
      catch (...) { completion->set_exception(std::current_exception()); }
    });
    return result.get();
  });
  const auto publishModelObject = [&](const std::string& label, const std::string& payload) {
    LargeDataPublishOptions options;
    options.retention = EncryptedLargeDataRetention::Durable;
    options.publicationIdentity = di::nativePlanningDigest(label);
    auto result = runWithFacePump(environment, [&] {
      return sourceWriter->publishOwnerRecoverableLargeDataFromWorker(request,
        std::vector<std::uint8_t>(payload.begin(), payload.end()), label,
        ndn::time::milliseconds(1000),
        options, modelDeadline);
    });
    BOOST_REQUIRE_MESSAGE(result.success, result.errorMessage);
    return result;
  };
  const auto sourceObject = publishModelObject("model-body", std::string(16000, 'w'));
  const std::string metadataJson = "{\"schema\":\"ndnsf-di-prepared-metadata-v1\"}";
  const auto metadataObject = publishModelObject("model-metadata", metadataJson);
  const std::string rootJson = "{\"model\":\"fixture\"}";
  const auto rootObject = publishModelObject("model-root", rootJson);
  di::NativePreparedCanonicalPublication publication;
  publication.sourceDataName = sourceObject.manifestName.toUri(ndn::name::UriFormat::CANONICAL);
  publication.rootDataName = rootObject.manifestName.toUri(ndn::name::UriFormat::CANONICAL);
  publication.canonicalManifestJson = rootJson;
  publication.manifestDigest = rootObject.contentDigest;
  publication.preparedMetadataJson = metadataJson;
  publication.preparedMetadataDataName = metadataObject.manifestName.toUri(
    ndn::name::UriFormat::CANONICAL);
  publication.preparedMetadataDigest = metadataObject.contentDigest;
  publication.preparedMetadataBytes = metadataJson.size();
  publication.ownerRecoverableObjects = std::make_shared<const std::vector<LargeDataPublishResult>>(
    std::vector<LargeDataPublishResult>{rootObject, sourceObject, metadataObject});
  const auto storeModel = [&](const auto& value, const auto& current) {
    return runWithFacePump(environment, [&] {
      return di::nativeStorePreparedModelPublication(*sourceWriter, producer, *sourceStore,
        value, target, modelDeadline, current);
    });
  };
  const std::function<void()> active = [] {};
  auto incomplete = publication;
  incomplete.ownerRecoverableObjects = std::make_shared<const std::vector<LargeDataPublishResult>>(
    std::vector<LargeDataPublishResult>{rootObject, metadataObject});
  BOOST_CHECK_THROW(storeModel(incomplete, active), std::runtime_error);
  BOOST_CHECK(node->core().list().empty());
  BOOST_CHECK_THROW(storeModel(publication, std::function<void()>([] {
    throw std::runtime_error("cancelled model storage");
  })), std::runtime_error);
  BOOST_CHECK(node->core().list().empty());
  BOOST_CHECK_THROW(storeModel(publication, std::function<void()>([&] {
    // Sibling commits may complete in either order. Cancel at the same
    // dependency barrier as the original serial fixture, before the root.
    if (node->core().has(sourceObject.manifestName.toUri(ndn::name::UriFormat::CANONICAL)) &&
        node->core().has(metadataObject.manifestName.toUri(ndn::name::UriFormat::CANONICAL)))
      throw std::runtime_error("cancelled before model root");
  })), std::runtime_error);
  BOOST_CHECK(node->core().has(sourceObject.manifestName.toUri(ndn::name::UriFormat::CANONICAL)));
  BOOST_CHECK(!node->core().has(rootObject.manifestName.toUri(ndn::name::UriFormat::CANONICAL)));
  const auto storedModel = storeModel(publication, active);
  BOOST_CHECK(storedModel.rootName == rootObject.manifestName);
  BOOST_CHECK_EQUAL(storedModel.protectedObjects, 3U);
  BOOST_CHECK_EQUAL(storedModel.packetGroups, 4U);
  BOOST_CHECK_GT(storedModel.wireBytes, 16000U);
  BOOST_CHECK_EQUAL(node->core().list().size(), 4U);
  const repo::RepoArtifactTarget canonicalTarget{
    ndn::Name(target.repoNode).toUri(ndn::name::UriFormat::CANONICAL),
    ndn::Name(target.providerIdentity).toUri(ndn::name::UriFormat::CANONICAL),
    ndn::Name(target.servicePrefix).toUri(ndn::name::UriFormat::CANONICAL)};
  const auto repeatedModel = runWithFacePump(environment, [&] {
    return di::nativeStorePreparedModelPublication(*sourceWriter, producer, *sourceStore,
      publication, canonicalTarget, modelDeadline, active);
  });
  BOOST_CHECK_EQUAL(repeatedModel.wireBytes, storedModel.wireBytes);
  BOOST_CHECK_EQUAL(node->core().list().size(), 4U);
  for (const auto& object : *publication.ownerRecoverableObjects) {
    const auto original = sourceStore->lookupDurableObject(object.publicationIdentity,
                                                           object.manifestName);
    BOOST_REQUIRE(original);
    BOOST_CHECK(node->core().getDataPacket(
      object.manifestName.toUri(ndn::name::UriFormat::CANONICAL)) ==
      original->source->readOriginalDataPacket(object.manifestName));
  }
  // Exercise the actual DI packet port, not an in-memory substitute for Repo.
  ndn::KeyChain digestKeys("pib-memory:stored-model", "tpm-memory:stored-model");
  const auto storedDeadline = std::chrono::steady_clock::now() + 90s;
  const auto rejectNativePackets = [&](const std::string& label, bool invalidSignature,
                                        const std::string& suppliedDigest) {
    const auto name = ndn::Name(sourceIdentity).append("native-rejected").append(label)
      .appendSegment(0);
    ndn::Data packet(name);
    const std::vector<uint8_t> content{1, 2, 3};
    packet.setContent(ndn::span<const uint8_t>(content));
    digestKeys.sign(packet, ndn::security::signingWithSha256());
    const auto& encoded = packet.wireEncode();
    std::vector<uint8_t> wire(encoded.begin(), encoded.end());
    if (invalidSignature) wire.back() ^= 1;
    const auto expected = suppliedDigest.empty() ? "sha256:" + sha256(wire) : suppliedDigest;
    const auto fetches = originalInsertFetches->load();
    const auto objects = node->core().list().size();
    const auto cancelled = std::make_shared<std::atomic<bool>>(false);
    const std::string error = label == "syntax" ? "MODEL_REPO_STORE_DIGEST_INVALID" :
      label == "cancel" ? "native-factory-cancelled" : invalidSignature ?
      "repo-original-publication-packet-invalid" :
      "repo-original-publication-digest-or-size-mismatch";
    BOOST_CHECK_EXCEPTION(runWithFacePump(environment, [&] {
      const auto transport = di::nativeStoredModelRepositoryIo(sourceWriter, target,
        storedDeadline, [active, cancelled] {
          active();
          if (cancelled->load()) throw std::runtime_error("native-factory-cancelled");
        }, true);
      if (label == "cancel") cancelled->store(true);
      transport.commit({wire}, expected);
      return true;
    }), std::exception, [&](const std::exception& failure) { return failure.what() == error; });
    BOOST_CHECK_EQUAL(originalInsertFetches->load(), fetches);
    BOOST_CHECK_EQUAL(node->core().list().size(), objects);
    BOOST_CHECK(!node->core().has(name.toUri(ndn::name::UriFormat::ALTERNATE)));
    // Read-only SQLite is independent of the writer's in-memory admission state.
    sqlite3* raw = nullptr;
    BOOST_REQUIRE_EQUAL(sqlite3_open_v2((temporary.path() / "metadata.sqlite3").c_str(),
      &raw, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw, sqlite3_close);
    sqlite3_stmt* statementRaw = nullptr;
    BOOST_REQUIRE_EQUAL(sqlite3_prepare_v2(database.get(),
      "SELECT (SELECT COUNT(*) FROM repo_user_storage_grants WHERE object_name=?1),"
      "(SELECT COUNT(*) FROM repo_user_storage_writes WHERE object_name=?1),"
      "(SELECT COUNT(*) FROM repo_user_storage_claims WHERE object_name=?1)",
      -1, &statementRaw, nullptr), SQLITE_OK);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(
      statementRaw, sqlite3_finalize);
    const auto text = name.toUri(ndn::name::UriFormat::ALTERNATE);
    BOOST_REQUIRE_EQUAL(sqlite3_bind_text(statement.get(), 1, text.c_str(), -1,
      SQLITE_TRANSIENT), SQLITE_OK);
    BOOST_REQUIRE_EQUAL(sqlite3_step(statement.get()), SQLITE_ROW);
    BOOST_CHECK_EQUAL(sqlite3_column_int64(statement.get(), 1), 0);
    BOOST_CHECK_EQUAL(sqlite3_column_int64(statement.get(), 2), 0);
    if (label == "syntax" || label == "cancel")
      BOOST_CHECK_EQUAL(sqlite3_column_int64(statement.get(), 0), 0);
  };
  rejectNativePackets("syntax", false, "sha256:invalid");
  rejectNativePackets("digest", false, "sha256:" + std::string(64, '0'));
  rejectNativePackets("signature", true, {});
  rejectNativePackets("cancel", false, {});
  const auto modelPrefix = ndn::Name(sourceIdentity).append("stored-model").appendVersion(1);
  const std::vector<uint8_t> expectedLayer(9000, 0x5a);
  std::vector<di::NativeStoredModelInput> modelInputs{
    {"catalog", {1, 2, 3}}, {"manifest", {4, 5, 6}}, {"layer", expectedLayer}};
  std::size_t modelPosition = 0;
  std::size_t sourceReads = 0;
  const auto storedPublication = runWithFacePump(environment, [&] {
    auto transport = di::nativeStoredModelRepositoryIo(sourceWriter, target,
      storedDeadline, active, true);
    transport.signProducerProof = [&](const ndn::Name& name, const std::vector<uint8_t>& content) {
      auto sign = std::make_shared<std::packaged_task<std::vector<uint8_t>()>>(
        [&, name, content] {
          ndn::Data proof(name);
          proof.setContent(ndn::span<const uint8_t>(content));
          environment.keyChain().sign(proof, ndn::security::signingByCertificate(producer));
          const auto& wire = proof.wireEncode();
          return std::vector<uint8_t>(wire.begin(), wire.end());
        });
      auto result = sign->get_future();
      const auto lease = sourceWriter->postToIoWithFace([sign](ndn::Face&) { (*sign)(); });
      return result.get();
    };
    return di::nativePublishStoredModel(digestKeys, sourceIdentity,
      ndn::Name(target.providerIdentity), modelPrefix, di::nativePlanningDigest("stored-model"),
      "catalog", "manifest", [&]() -> std::optional<di::NativeStoredModelInput> {
        if (modelPosition == modelInputs.size()) return std::nullopt;
        ++sourceReads;
        return std::move(modelInputs[modelPosition++]);
      }, transport);
  });
  BOOST_CHECK_EQUAL(sourceReads, 3U);
  BOOST_CHECK_EQUAL(storedPublication.objectCount, 3U);
  const auto storedRootWire = node->core().getDataPacket(
    storedPublication.handle.rootName.toUri(ndn::name::UriFormat::CANONICAL));
  const auto proofName = di::nativeStoredModelProducerProofName(storedPublication.handle);
  const auto storedProofWire = node->core().getDataPacket(
    proofName.toUri(ndn::name::UriFormat::CANONICAL));
  const ndn::Data storedProof{ndn::Block(ndn::span<const uint8_t>(storedProofWire))};
  BOOST_REQUIRE(storedProof.getName() == proofName);
  BOOST_REQUIRE(ndn::security::verifySignature(storedProof, producer));
  runWithFacePump(environment, [&] {
    const auto transport = di::nativeStoredModelRepositoryIo(sourceWriter, target,
      storedDeadline, active, true);
    BOOST_REQUIRE(transport.requireCommitted);
    transport.requireCommitted(storedPublication.handle.rootName,
      storedPublication.handle.rootWireDigest, storedRootWire.size());
    BOOST_CHECK_THROW(transport.requireCommitted(storedPublication.handle.rootName,
      "sha256:" + std::string(64, '0'), storedRootWire.size()), std::runtime_error);
    BOOST_CHECK_THROW(transport.requireCommitted(storedPublication.handle.rootName,
      storedPublication.handle.rootWireDigest, storedRootWire.size() + 1), std::runtime_error);
    BOOST_CHECK_THROW(transport.requireCommitted(ndn::Name("/unrelated/root"),
      storedPublication.handle.rootWireDigest, storedRootWire.size()), std::runtime_error);
    return true;
  });
  modelInputs.clear();
  const auto objectCount = node->core().list().size();
  std::size_t sourceModelReplies = 0;
  ndn::signal::ScopedConnection originalSourceObserver(environment.providerFace(0).onSendData.connect(
    [&](const ndn::Data& data) {
      if (modelPrefix.isPrefixOf(data.getName())) ++sourceModelReplies;
    }));
  BOOST_CHECK(secondOwner->getName() != storedPublication.handle.producer);
  runWithFacePump(environment, [&] {
    const auto transport = di::nativeStoredModelRepositoryIo(secondOwner, target,
      storedDeadline, active);
    BOOST_CHECK(!transport.commit);
    BOOST_CHECK(!transport.requireCommitted);
    BOOST_REQUIRE(transport.fetchProducerProof);
    BOOST_CHECK(transport.fetchProducerProof(proofName, sourceIdentity) == storedProofWire);
    BOOST_CHECK_EXCEPTION(transport.fetchProducerProof(proofName, secondOwner->getName()),
      std::runtime_error, [](const auto& error) {
        return std::string(error.what()) == "repo-original-packet-verification-failed";
      });
    const auto catalog = di::nativeLoadStoredModelCatalog(storedPublication.handle, transport);
    BOOST_CHECK(di::nativeReadStoredModelObject(storedPublication.handle, catalog, "layer",
                                               transport) == expectedLayer);
    auto wrongKey = storedPublication.handle;
    wrongKey.masterKey.front() ^= 1;
    BOOST_CHECK_THROW(di::nativeReadStoredModelObject(wrongKey, catalog, "layer", transport),
                      std::runtime_error);
    return true;
  });
  BOOST_CHECK_EQUAL(sourceReads, 3U);
  BOOST_CHECK_EQUAL(sourceModelReplies, 0U);
  BOOST_CHECK_EQUAL(node->core().list().size(), objectCount);
  std::optional<MultiPartRepoExpectation> multiPart;
  if (withMultiPart) {
    std::map<ndn::Name, std::vector<uint8_t>> originalPartWires;
    runWithFacePump(environment, [&] {
    di::NativeStoredModelManifest manifest;
    manifest.modelDigest = di::nativePlanningDigest("spec273/multipart/model");
    manifest.canonicalGraphDigest = di::nativePlanningDigest("spec273/multipart/graph");
    manifest.initializerDigest = di::nativePlanningDigest("spec273/multipart/initializers");
    manifest.producer = sourceIdentity;
    manifest.sourceRevision = "spec273-multipart";
    const std::vector<std::vector<di::NativeStoredModelInput>> partInputs = {
      {{"catalog", {1, 2, 3}}, {"manifest", {4, 5, 6}}},
      {{"catalog", {7, 8, 9}}, {"manifest", {10, 11, 12}}},
    };
    const std::vector<std::string> coverRoles = {
      "/deepseek/spec273/pipeline/stage/0", "/deepseek/spec273/pipeline/stage/1"};
    for (std::size_t index = 0; index < partInputs.size(); ++index) {
      di::NativeStoredModelPart part;
      part.partId = std::to_string(index + 1);
      part.root = ndn::Name(sourceIdentity).append("model").append("part-" + part.partId);
      part.manifest = part.root;
      part.rootWireDigest = "sha256:" + std::string(64, '0');
      part.catalogDigest = part.rootWireDigest;
      part.materialBytes = 4096;
      part.objectCount = partInputs.at(index).size();
      part.bundleBytes = 64 * 1024;
      part.covers.push_back(coverRoles.at(index));
      manifest.parts.push_back(std::move(part));
    }
    const auto journalPath = temporary.path() / "multipart-journal.json";
    const auto metaPrefix = ndn::Name(sourceIdentity).append("model").append("meta");
    const auto signProof = [&] (const ndn::Name& name, const std::vector<uint8_t>& content) {
      auto sign = std::make_shared<std::packaged_task<std::vector<uint8_t>()>>(
        [&, name, content] {
          ndn::Data proof(name);
          proof.setContent(ndn::span<const uint8_t>(content));
          environment.keyChain().sign(proof, ndn::security::signingByCertificate(producer));
          const auto& wire = proof.wireEncode();
          return std::vector<uint8_t>(wire.begin(), wire.end());
        });
      auto result = sign->get_future();
      const auto lease = sourceWriter->postToIoWithFace([sign](ndn::Face&) { (*sign)(); });
      return result.get();
    };
    std::vector<di::NativeStoredModelPublication> partPublications;
    const auto publishPart = [&] (const di::NativeStoredModelPart& part) {
      const auto index = static_cast<std::size_t>(std::stoull(part.partId)) - 1;
      const auto& inputs = partInputs.at(index);
      std::size_t position = 0;
      auto transport = di::nativeStoredModelRepositoryIo(sourceWriter, target, modelDeadline,
                                                          active, true);
      transport.signProducerProof = signProof;
      const auto publication = di::nativePublishStoredModel(digestKeys, sourceIdentity,
        ndn::Name(target.providerIdentity),
        ndn::Name(sourceIdentity).append("model").append("part-" + part.partId),
        manifest.modelDigest,
        "catalog", "manifest", [&]() -> std::optional<di::NativeStoredModelInput> {
          if (position == inputs.size()) return std::nullopt;
          return inputs[position++];
        }, transport);
      partPublications.push_back(publication);
      return publication;
    };
    auto metaTransport = di::nativeStoredModelRepositoryIo(sourceWriter, target, modelDeadline,
                                                            active, true);
    metaTransport.signProducerProof = signProof;
    const auto published = di::nativePublishStoredModelMultiPart(digestKeys, sourceIdentity,
      ndn::Name(target.providerIdentity), metaPrefix, manifest, journalPath, publishPart,
      metaTransport);
    // Capture the plaintext of every part object so the restarted Repo can be
    // compared byte for byte.
    di::NativeStoredModelPacketIo readIo = di::nativeStoredModelRepositoryIo(
      sourceWriter, target, modelDeadline, active, false);
    const auto fetch = readIo.fetch;
    readIo.fetch = [&](const std::vector<ndn::Name>& names) {
      auto wires = fetch(names);
      BOOST_REQUIRE_EQUAL(wires.size(), names.size());
      for (size_t i = 0; i < names.size(); ++i)
        originalPartWires.emplace(names.at(i), wires.at(i));
      return wires;
    };
    const auto metadata = di::nativeOpenStoredModelMetadata(published.handle, readIo);
    BOOST_CHECK_EQUAL(metadata.manifestDigest, published.manifestDigest);
    std::map<std::string, std::vector<uint8_t>> plaintext;
    for (const auto& publication : partPublications) {
      const auto catalog = di::nativeLoadStoredModelCatalog(publication.handle, readIo);
      for (const auto& object : catalog.objects()) {
        plaintext[publication.handle.rootName.toUri() + ":" + object.first] =
          di::nativeReadStoredModelObject(publication.handle, catalog, object.first, readIo);
      }
    }
    multiPart = MultiPartRepoExpectation{published.handle, published.manifest,
                                         std::move(partPublications), std::move(plaintext)};
    BOOST_CHECK_EQUAL(multiPart->manifest.parts.size(), 2u);
    BOOST_CHECK_EQUAL(multiPart->plaintextByObject.size(), 4u);
    return true;
    });

    // Recreate the actual serving node and make all reads through the Repo transport.
    const std::weak_ptr<repo::RepoNode> previousRepo = node;
    releaseRepoNodeServiceHandlersForRestart(environment.provider(1), servicePrefix, *node);
    runWithFacePump(environment, [&] { node.reset(); return true; });
    BOOST_REQUIRE(previousRepo.expired());
    node = openRepo();
    environment.pumpUntilWithAttributeAuthority([&] { return node->isOriginalDataServingReady(); });
    BOOST_REQUIRE(node->isOriginalDataServingReady());

    runWithFacePump(environment, [&] {
      const auto deadline = std::chrono::steady_clock::now() + 60s;
      auto readIo = di::nativeStoredModelRepositoryIo(secondOwner, target, deadline, active);
      const auto& handle = multiPart->metaHandle;
      const auto selectedPrefix = ndn::Name(sourceIdentity).append("model").append("part-1");
      const auto unselectedPrefix = ndn::Name(sourceIdentity).append("model").append("part-2");
      BOOST_REQUIRE(secondOwner->getName() != handle.producer);
      BOOST_REQUIRE(readIo.fetchProducerProof);
      const auto fetch = readIo.fetch;
      std::set<ndn::Name> fetched;
      readIo.fetch = [&](const std::vector<ndn::Name>& names) {
        auto wires = fetch(names);
        BOOST_REQUIRE_EQUAL(wires.size(), names.size());
        for (size_t i = 0; i < names.size(); ++i) {
          const auto& name = names.at(i);
          fetched.insert(name);
          BOOST_REQUIRE(originalPartWires.count(name) == 1);
          BOOST_CHECK(wires.at(i) == originalPartWires.at(name));
          BOOST_CHECK(!unselectedPrefix.isPrefixOf(name));
        }
        return wires;
      };
      const auto metadata = di::nativeOpenStoredModelMetadata(handle, readIo);
      BOOST_CHECK_EQUAL(metadata.manifestDigest,
                        di::nativeStoredModelManifestDigest(multiPart->manifest));
      BOOST_CHECK(fetched.count(handle.rootName) == 1);
      for (const auto& name : fetched)
        BOOST_CHECK(!selectedPrefix.isPrefixOf(name));

      const auto selectedIds = di::nativeSelectedPartIdsForRoles(metadata.manifest,
        {"/deepseek/spec273/pipeline/stage/0"});
      const auto selected = di::nativeExpandSelectedModelParts(handle, readIo, selectedIds);
      BOOST_REQUIRE_EQUAL(selected.size(), 1U);
      const auto& part = selected.front();
      BOOST_CHECK_EQUAL(part.partId, "1");
      BOOST_CHECK(fetched.count(part.handle.rootName) == 1);
      for (const auto& [id, indexed] : part.catalog.objects()) {
        const auto key = part.handle.rootName.toUri() + ":" + id;
        const auto& expected = multiPart->plaintextByObject.at(key);
        BOOST_CHECK(di::nativeReadSelectedModelObject(selected, indexed.object.name, readIo) ==
                    expected);
      }
      return true;
    });
  }
  node->stopOriginalPacketOperations();
  return {capability,
    storedPublication.handle.rootName.toUri(ndn::name::UriFormat::CANONICAL), storedRootWire,
    std::move(multiPart)};
}

BOOST_AUTO_TEST_CASE(InlineIndexOrderComesFromAuthenticatedRoot)
{
  BootstrapProfile profile;
  profile.providerCount = 2;
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  const auto owner = environment.provider(0).getName();
  const auto certificate = environment.keyChain().getPib().getIdentity(owner)
    .getDefaultKey().getDefaultCertificate();
  const auto signer = ndn::security::signingByCertificate(certificate);
  auto& face = environment.providerFace(1);
  const repo::detail::FaceDataReferenceFetcher fetch(face, 1s, 10s);
  const SegmentManifestLimits limits{2, 65536, 2};
  for (const bool preserve : {false, true}) {
    SegmentManifestScope scope{owner, ndn::Name(owner).append("NDNSF").append("REPO_TEST")
      .append(preserve ? "saved" : "generated").appendVersion(1)};
    scope.bindingDigest[0] = 0x41;
    const auto publication = [&] {
      const ndn::Buffer app{1};
      if (preserve) {
        std::vector<ndn::Data> sources;
        for (uint8_t i : {1, 0}) {
          auto& packet = sources.emplace_back(scope.sourceName(i));
          packet.setContent(ndn::Buffer{i});
          environment.keyChain().sign(packet, signer);
        }
        return ManifestPublication::preserve(environment.keyChain(), signer, scope, limits,
                                             sources, app, ndn::time::milliseconds(10000));
      }
      std::vector<ndn::ConstBufferPtr> contents;
      for (uint8_t i : {0, 1})
        contents.push_back(std::make_shared<const ndn::Buffer>(ndn::Buffer{i}));
      return ManifestPublication::prepare(environment.keyChain(), signer, scope, limits,
                                          contents, app, ndn::time::milliseconds(10000));
    }();
    auto request = repo::makeManifestInsertRequest(publication, owner, "inline-order", 1,
      {1, owner.toUri(), "grant", 1});
    auto& names = request.reference.packetSetMetadata->packetNames;
    BOOST_REQUIRE_EQUAL(names.size(), 3U);
    if (!preserve) std::swap(names[1], names[2]);
    const auto decoded = repo::decodeUserStorageInsertRequest(
      repo::encodeUserStorageInsertRequest(request));
    size_t sourcesRequested = 0;
    ndn::signal::ScopedConnection reply = face.onSendInterest.connect(
      [&](const ndn::Interest& interest) {
        for (const auto& packet : publication.packets()) {
          if (interest.matchesData(packet)) {
            if (packet.getName() != scope.rootName()) ++sourcesRequested;
            face.receive(packet);
            return;
          }
        }
      });
    const auto receive = [&] {
      return runWithFacePump(environment, [&] {
        return fetch.fetchManifest(decoded.reference, scope, std::chrono::steady_clock::now() + 10s,
          [&](const auto& wire, const auto& expected, auto deadline) {
            return environment.provider(1).validateManifestRootUntil(wire, expected, deadline);
          });
      });
    };
    if (!preserve) {
      BOOST_CHECK_EXCEPTION(receive(), std::invalid_argument, [](const auto& error) {
        return std::string_view(error.what()) == "repo-manifest-source-name-mismatch";
      });
      BOOST_CHECK_EQUAL(sourcesRequested, 0U);
      continue;
    }
    const auto admitted = receive();
    BOOST_REQUIRE(admitted.proof->preservesOriginalPackets());
    BOOST_REQUIRE_EQUAL(admitted.packets->packetCount(), 3U);
    for (size_t i = 0; i < 3; ++i) {
      const auto& wire = publication.packets()[i].wireEncode();
      BOOST_CHECK(admitted.packets->readPacket(i) ==
                  std::vector<uint8_t>(wire.begin(), wire.end()));
    }
  }
}

BOOST_AUTO_TEST_CASE(OwnerClientCommitsAndReadsOriginalPacketsThroughAuthenticatedRepoServices)
{
  TempRoot temporary;
  const auto expected = runOwnerClientOriginalPacketRoundTrip(temporary);
  // All writer/Provider instances and the filesystem owner are gone before reopen.
  auto store = std::make_shared<repo::FilesystemRepoStoreBackend>(
    (temporary.path() / "objects").string(), 4 * 1024 * 1024, 1024, "owner-client",
    repo::FilesystemRecoveryPolicy::KEEP_UNCONFIRMED);
  repo::RepoCore restarted(expected.capability, std::move(store));
  BOOST_CHECK(restarted.getDataPacket(expected.name) == expected.wire);
}

BOOST_AUTO_TEST_CASE(RepeatedOriginalPacketCommitsKeepLargeManifestRepliesAlive)
{
  TempRoot temporary;
  const auto expected = runOwnerClientOriginalPacketRoundTrip(temporary, 7);
  auto store = std::make_shared<repo::FilesystemRepoStoreBackend>(
    (temporary.path() / "objects").string(), 4 * 1024 * 1024, 1024, "owner-client",
    repo::FilesystemRecoveryPolicy::KEEP_UNCONFIRMED);
  repo::RepoCore restarted(expected.capability, std::move(store));
  BOOST_CHECK(restarted.getDataPacket(expected.name) == expected.wire);
}

BOOST_AUTO_TEST_CASE(MultiPartPublicationSurvivesARealRepoRestart)
{
  TempRoot temporary;
  const auto expected = runOwnerClientOriginalPacketRoundTrip(temporary, 0, true);
  BOOST_REQUIRE(expected.multiPart.has_value());
  auto store = std::make_shared<repo::FilesystemRepoStoreBackend>(
    (temporary.path() / "objects").string(), 4 * 1024 * 1024, 1024, "owner-client",
    repo::FilesystemRecoveryPolicy::KEEP_UNCONFIRMED);
  repo::RepoCore restarted(expected.capability, std::move(store));
  di::NativeStoredModelPacketIo io;
  io.requireCurrent = [] {};
  std::vector<std::string> fetchedUris;
  io.fetch = [&restarted, &fetchedUris] (const std::vector<ndn::Name>& names) {
    di::NativeStoredModelPacketIo::PacketWires wires;
    for (const auto& name : names) {
      const auto uri = name.toUri(ndn::name::UriFormat::CANONICAL);
      fetchedUris.push_back(uri);
      auto wire = restarted.getDataPacket(uri);
      if (wire.empty())
        throw std::runtime_error("restarted Repo is missing " + uri);
      wires.push_back(std::move(wire));
    }
    return wires;
  };
  const auto& multi = *expected.multiPart;
  const auto manifest = di::nativeLoadStoredModelManifest(multi.metaHandle, io);
  BOOST_CHECK_EQUAL(manifest.parts.size(), 2u);
  BOOST_CHECK_EQUAL(manifest.modelDigest, multi.manifest.modelDigest);
  BOOST_CHECK_EQUAL(manifest.parts.at(0).partId, "1");
  BOOST_CHECK_EQUAL(manifest.parts.at(1).partId, "2");
  // The meta handle alone (v2 parts table) must be enough to open every part.
  BOOST_REQUIRE_EQUAL(multi.metaHandle.parts.size(), 2u);
  // Build the Provider-side object index / V2 table from the real Repo read and
  // authorize exactly one role's part through an assignment-bound lease.
  const auto objectIndex = di::NativeStoredModelMultiObjectIndex::build(multi.metaHandle, io);
  const auto keyIndex = di::nativeBuildModelObjectKeyIndexV2(objectIndex, manifest);
  di::NativeStoredModelObjectKeyLease lease(
    static_cast<const di::NativeStoredModelReference&>(multi.metaHandle), ndn::Name("/forwarder"));
  lease.bindAssignment(keyIndex, manifest, {"/deepseek/spec273/pipeline/stage/0"});
  std::vector<ndn::Name> stage0Objects;
  for (const auto& entry : objectIndex.entries())
    if (entry.part->partId == "1")
      stage0Objects.push_back(entry.part->catalog.objects().at(entry.objectId).object.name);
  BOOST_REQUIRE(!stage0Objects.empty());
  const auto selection = di::nativeResolveModelIndexSelectionForRoles(
    objectIndex, stage0Objects, manifest, {"/deepseek/spec273/pipeline/stage/0"});
  di::nativeAddIndexSelectionToLease(objectIndex, selection, lease);
  lease.finalize();
  for (const auto& name : stage0Objects) {
    BOOST_CHECK(lease.contains(name));
    const auto& entry = objectIndex.lookup(name);
    const auto plaintext = objectIndex.read(name, io);
    const auto expectedPlaintext = multi.plaintextByObject.at(
      entry.part->handle.rootName.toUri() + ":" + entry.objectId);
    BOOST_REQUIRE_EQUAL(plaintext.size(), expectedPlaintext.size());
    BOOST_CHECK(std::equal(plaintext.begin(), plaintext.end(), expectedPlaintext.begin()));
  }
  const auto partReferences = multi.metaHandle.partReferences();
  BOOST_REQUIRE_EQUAL(partReferences.size(), 2u);
  // The selected role's objects never trigger a read of the unselected part.
  fetchedUris.clear();
  for (const auto& name : stage0Objects) (void)objectIndex.read(name, io);
  for (const auto& uri : fetchedUris)
    BOOST_CHECK_MESSAGE(uri.find("/part-2/") == std::string::npos,
                        "unselected part was fetched: " << uri);
  BOOST_CHECK(!fetchedUris.empty());
  for (const auto& reference : partReferences) {
    di::NativeStoredModelHandle partHandle;
    static_cast<di::NativeStoredModelReference&>(partHandle) = reference.publication;
    partHandle.masterKey = reference.masterKey;
    const auto catalog = di::nativeLoadStoredModelCatalog(partHandle, io);
    for (const auto& object : catalog.objects()) {
      const auto key = reference.publication.rootName.toUri() + ":" + object.first;
      const auto plaintext = di::nativeReadStoredModelObject(
        partHandle, catalog, object.first, io);
      const auto& original = multi.plaintextByObject.at(key);
      BOOST_REQUIRE_EQUAL(plaintext.size(), original.size());
      BOOST_CHECK_MESSAGE(std::equal(plaintext.begin(), plaintext.end(), original.begin()),
                          "object=" << key << " size=" << plaintext.size());
      // A part key that does not match the sealed object must never decrypt.
      auto wrongKey = partHandle;
      wrongKey.masterKey.front() ^= 1;
      BOOST_CHECK_THROW(di::nativeReadStoredModelObject(wrongKey, catalog, object.first, io),
                        std::runtime_error);
    }
  }
}

BOOST_AUTO_TEST_CASE(MissingPartPacketFailsWithoutWriting)
{
  TempRoot temporary;
  const auto expected = runOwnerClientOriginalPacketRoundTrip(temporary, 0, true);
  BOOST_REQUIRE(expected.multiPart.has_value());
  const auto objectsPath = temporary.path() / "objects";
  const auto makeIo = [&] (repo::RepoCore& core) {
    di::NativeStoredModelPacketIo io;
    io.requireCurrent = [] {};
    io.fetch = [&core] (const std::vector<ndn::Name>& names) {
      di::NativeStoredModelPacketIo::PacketWires wires;
      for (const auto& name : names) {
        const auto uri = name.toUri(ndn::name::UriFormat::CANONICAL);
        auto wire = core.getDataPacket(uri);
        if (wire.empty())
          throw std::runtime_error("restarted Repo is missing " + uri);
        wires.push_back(std::move(wire));
      }
      return wires;
    };
    return io;
  };
  const auto fileCount = [&] {
    std::size_t count = 0;
    for (const auto& item : std::filesystem::recursive_directory_iterator(objectsPath))
      if (std::filesystem::is_regular_file(item.path())) ++count;
    return count;
  };
  std::string removedObjectId;
  ndn::Name removedObjectName;
  {
    auto store = std::make_shared<repo::FilesystemRepoStoreBackend>(
      objectsPath.string(), 4 * 1024 * 1024, 1024, "owner-client",
      repo::FilesystemRecoveryPolicy::KEEP_UNCONFIRMED);
    repo::RepoCore core(expected.capability, std::move(store));
    const auto io = makeIo(core);
    const auto index = di::NativeStoredModelMultiObjectIndex::build(
      expected.multiPart->metaHandle, io);
    const auto& entry = index.entries().front();
    const auto& object = entry.part->catalog.objects().at(entry.objectId);
    const auto count = (object.object.ciphertextBytes + object.segmentBytes - 1) /
                       object.segmentBytes;
    const auto segmentName = [&] {
      auto name = object.object.name;
      name.appendSegment(0);
      return name;
    }();
    const auto wire = io.fetch({segmentName}).front();
    BOOST_REQUIRE(!wire.empty());
    removedObjectId = entry.objectId;
    removedObjectName = object.object.name;
    // Remove only the persisted packet whose bytes are this segment wire.
    std::size_t removed = 0;
    for (const auto& item : std::filesystem::recursive_directory_iterator(objectsPath)) {
      if (!std::filesystem::is_regular_file(item.path()))
        continue;
      std::ifstream stream(item.path(), std::ios::binary);
      const std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(stream)),
                                           std::istreambuf_iterator<char>());
      if (file != wire)
        continue;
      std::filesystem::remove(item.path());
      ++removed;
    }
    BOOST_REQUIRE_MESSAGE(removed > 0, "could not locate the persisted part packet");
    BOOST_CHECK(count >= 1u);
  }
  const auto filesBefore = fileCount();
  auto store = std::make_shared<repo::FilesystemRepoStoreBackend>(
    objectsPath.string(), 4 * 1024 * 1024, 1024, "owner-client",
    repo::FilesystemRecoveryPolicy::KEEP_UNCONFIRMED);
  repo::RepoCore core(expected.capability, std::move(store));
  const auto io = makeIo(core);
  const auto index = di::NativeStoredModelMultiObjectIndex::build(
    expected.multiPart->metaHandle, io);
  std::size_t matching = 0;
  for (const auto& entry : index.entries())
    if (entry.part->catalog.objects().at(entry.objectId).object.name == removedObjectName)
      ++matching;
  BOOST_REQUIRE_EQUAL(matching, 1u);
  BOOST_CHECK_THROW(index.read(removedObjectName, io), std::exception);
  // A failed read must not create new persisted packets.
  BOOST_CHECK_EQUAL(fileCount(), filesBefore);
}

BOOST_AUTO_TEST_CASE(PersistentApiSelectsProvidersAndCountsOnlyDurableReceipts)
{
  TempRoot temporary;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  repo::ArtifactLimits artifactLimits;
  artifactLimits.maxChunkBytes = 4;
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec192/persistent/group";
  profile.syncPrefix = "/ndnsf/spec192/persistent/sync";
  profile.userIdentity = "/test/user/spec192/persistent";
  profile.providerIdentity = "/test/provider/spec192/persistent";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec192/persistent";
  profile.providerCount = 3;
  profile.providerCanActAsUser = true;
  const std::vector<std::string> operations{
    "CAPABILITY", "STATUS", "STORE", "STORE_RANGE", "COMMIT_RANGES",
    "ABORT_RANGES", "FETCH", "FETCH_RANGE",
  };
  profile.serviceName = repoService(servicePrefix, operations.front());
  for (size_t index = 1; index < operations.size(); ++index) {
    profile.additionalServices.push_back(repoService(servicePrefix, operations[index]));
  }

  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);

  std::vector<std::shared_ptr<ndn_service_framework::ServiceUser>> publisherUsers;
  publisherUsers.reserve(environment.providerCount());
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    publisherUsers.push_back(
      makeRepoPublisherUser(environment, index, servicePrefix, operations));
  }

  std::vector<std::shared_ptr<repo::RepoNode>> nodes;
  std::map<std::string, fs::path> repoRoots;
  std::map<std::string, fs::path> metadataDatabases;
  std::map<std::string, size_t> expectedManifestCounts;
  std::set<std::string> expectedProviders;
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    const std::string logicalRepo = "/logical/spec192/repo-" + std::to_string(index);
    const auto providerIdentity = environment.provider(index).getName().toUri(ndn::name::UriFormat::ALTERNATE);
    expectedProviders.insert(providerIdentity);
    const auto repoRoot = temporary.path() / ("repo-" + std::to_string(index));
    const auto objectRoot = repoRoot / "objects";
    const auto metadataPath = repoRoot / "artifact-v2.sqlite";
    repo::StorageCapability capability;
    capability.repoNode = logicalRepo;
    capability.freeBytes = 8 * 1024 * 1024;
    capability.failureDomain = "spec192-domain-" + std::to_string(index);
    capability.storageClasses = {"ssd"};
    auto store = std::make_shared<repo::FilesystemRepoStoreBackend>(
      objectRoot.string(), 1024 * 1024, 4096,
      "spec192-persistent-repo-" + std::to_string(index));
    auto node = std::make_shared<repo::RepoNode>(
      servicePrefix, capability, std::move(store), logicalRepo,
      providerIdentity, metadataPath.string(), artifactLimits);
    node->registerServices(environment.provider(index), publisherUsers[index],
                           1000, 8000);
    nodes.push_back(std::move(node));
    repoRoots.emplace(logicalRepo, objectRoot);
    metadataDatabases.emplace(logicalRepo, metadataPath);
    expectedManifestCounts.emplace(logicalRepo, 0);
  }
  environment.enableProductionIngressForTest();
  environment.pumpUntilWithAttributeAuthority([&] {
    return std::all_of(publisherUsers.begin(), publisherUsers.end(), [] (const auto& user) {
      return user->isNacConsumerReadyForTest() && user->isNacProducerReadyForTest();
    });
  });

  repo::PersistentRepoClientConfig clientConfig;
  clientConfig.servicePrefix = servicePrefix;
  clientConfig.ackCollectionTimeMs = 1000;
  clientConfig.requestTimeoutMs = 8000;
  clientConfig.limits = artifactLimits;
  auto persistent = repo::ArtifactRepositoryApi::makePersistent(environment.user(), clientConfig);

  // Give signed discovery and selected-write ACK collection their own windows;
  // availability probes keep their existing shorter timeouts.
  auto discoveryConfig = clientConfig;
  discoveryConfig.ackCollectionTimeMs = 5000;
  discoveryConfig.requestTimeoutMs = 20000;
  auto discoveryApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), discoveryConfig);
  auto selectedWriteConfig = clientConfig;
  selectedWriteConfig.ackCollectionTimeMs = 5000;
  selectedWriteConfig.requestTimeoutMs = 20000;
  auto selectedWriteApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), selectedWriteConfig);

  const std::vector<uint8_t> discoveryBytes{0x10, 0x11, 0x12, 0x13, 0x14};
  repo::ArtifactCapabilityRequirements requirements;
  requirements.artifact = makeReference("discovery-probe", discoveryBytes, profile.userIdentity);
  requirements.artifact.formatVersion = "raw-file-v1";
  requirements.artifact.rootManifestName.clear();
  const auto discovered = runWithFacePump(environment, [&] {
    return discoveryApi.discoverRepoCandidates(requirements,
                                               discoveryConfig.requestTimeoutMs);
  });
  BOOST_REQUIRE_EQUAL(discovered.candidates.size(), 3);
  std::set<std::string> discoveredProviders;
  std::set<std::string> discoveredRepos;
  for (const auto& candidate : discovered.candidates) {
    discoveredProviders.insert(candidate.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE));
    discoveredRepos.insert(candidate.repoNode);
    BOOST_CHECK_NE(candidate.repoNode, candidate.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE));
    BOOST_CHECK_EQUAL(candidate.servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE));
    BOOST_CHECK(candidate.capability.supportsReplicaReceipts);
    BOOST_CHECK_EQUAL(repoManifestCount(repoRoots.at(candidate.repoNode)), 0U);
    BOOST_CHECK(!fs::exists(committedPayloadPath(
      repoRoots.at(candidate.repoNode), requirements.artifact)));
    BOOST_CHECK_EQUAL(persistentReceiptRows(
      metadataDatabases.at(candidate.repoNode), candidate.repoNode,
      candidate.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), requirements.artifact), 0);
  }
  BOOST_CHECK(discoveredProviders == expectedProviders);
  BOOST_CHECK_EQUAL(discoveredRepos.size(), 3);

  auto borrowedUser = std::shared_ptr<ndn_service_framework::ServiceUser>(
    &environment.user(), [] (auto*) {});
  auto facade = repo::RepoClient::makePersistent(borrowedUser, discoveryConfig);
  const auto discover = [&] (const std::string& scope) {
    return runWithFacePump(environment, [&] {
      repo::RepoDiscoveryRequest request;
      request.providerScope = scope;
      request.requiredCapabilities = {"raw-file-v1", "require-replica-receipts"};
      repo::RepoOperationOptions options;
      options.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
      return facade.discover(request, options);
    });
  };
  const auto allRepos = discover("");
  BOOST_REQUIRE_EQUAL(allRepos.candidates.size(), 3U);
  const auto wanted = allRepos.candidates.front().providerIdentity;
  const auto oneRepo = discover(wanted.toUri());
  BOOST_REQUIRE_EQUAL(oneRepo.candidates.size(), 1U);
  BOOST_CHECK(oneRepo.candidates.front().providerIdentity == wanted);
  BOOST_CHECK(!oneRepo.requestId.empty());
  BOOST_CHECK_GT(oneRepo.observedAtMs, 0U);
  BOOST_CHECK_EXCEPTION(discover("/excluded"), repo::RepoClientError,
    [] (const auto& error) { return error.code() == "NO_MATCHING_PROVIDER"; });

  repo::SelectedRepoSet selected;
  for (const auto& candidate : discovered.candidates) {
    selected.targets.push_back({candidate.repoNode, candidate.providerIdentity,
                                candidate.servicePrefix});
  }
  std::sort(selected.targets.begin(), selected.targets.end(),
            [] (const auto& lhs, const auto& rhs) {
              return lhs.repoNode < rhs.repoNode;
            });
  BOOST_REQUIRE_EQUAL(selected.targets.size(), 3);
  selected.seedRepoId = selected.targets.front().repoNode;

  for (const auto consistency : {repo::RepoWriteConsistency::One,
                                 repo::RepoWriteConsistency::Quorum,
                                 repo::RepoWriteConsistency::All}) {
    const auto label = consistencyName(consistency);
    const std::vector<uint8_t> bytes{
      0x53, 0x70, 0x65, 0x63, 0x31, 0x39, 0x32,
      static_cast<uint8_t>(label.size()),
      static_cast<uint8_t>(consistency == repo::RepoWriteConsistency::One ? 1 :
                           consistency == repo::RepoWriteConsistency::Quorum ? 2 : 3),
      0xa1, 0xb2, 0xc3,
    };
    const auto reference = makeReference("direct-" + label, bytes, profile.userIdentity);
    const auto sourcePath = temporary.path() / ("source-" + label + ".bin");
    writeFile(sourcePath, bytes);
    auto placement = selected;
    placement.consistency = consistency;
    const auto published = runWithFacePump(environment, [&] {
      return selectedWriteApi.publishFile(sourcePath.string(), reference,
                                           placement, 60000);
    });

    const auto required = repo::requiredWriteAcks(3, consistency);
    BOOST_REQUIRE(published.receipt);
    BOOST_REQUIRE(published.handle);
    BOOST_CHECK_EQUAL(published.achievedReplicas, required);
    BOOST_CHECK_EQUAL(published.receipt->achievedReplicas, required);
    BOOST_CHECK_EQUAL(published.receipt->requiredAcks, required);
    BOOST_CHECK_EQUAL(published.receipt->state, "COMMITTED");
    BOOST_CHECK_EQUAL(published.receipt->placementState, "SATISFIED");

    uint32_t committed = 0;
    for (const auto& target : placement.targets) {
      const auto replica = std::find_if(
        published.receipt->replicaCommits.begin(),
        published.receipt->replicaCommits.end(),
        [&target] (const auto& item) { return item.repoNode == target.repoNode; });
      BOOST_REQUIRE(replica != published.receipt->replicaCommits.end());
      const auto& payloadPath = committedPayloadPath(repoRoots.at(target.repoNode), reference);
      if (replica->state == "COMMITTED") {
        ++committed;
        ++expectedManifestCounts[target.repoNode];
        BOOST_CHECK_EQUAL(replica->providerIdentity, target.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE));
        BOOST_CHECK_EQUAL(persistentReceiptRows(
          metadataDatabases.at(target.repoNode), target.repoNode,
          target.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), reference), 1);
        BOOST_CHECK(fs::exists(payloadPath));
        BOOST_CHECK(readFile(payloadPath) == bytes);
        BOOST_CHECK_EQUAL(repoManifestCount(repoRoots.at(target.repoNode)),
                          expectedManifestCounts[target.repoNode]);
      }
      else {
        BOOST_CHECK_MESSAGE(
          replica->state == "SKIPPED",
          "target Repo " << target.repoNode << " state=" << replica->state
                         << " failure=" << replica->failureReason);
        BOOST_CHECK_EQUAL(persistentReceiptRows(
          metadataDatabases.at(target.repoNode), target.repoNode,
          target.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), reference), 0);
        BOOST_CHECK(!fs::exists(payloadPath));
        BOOST_CHECK_EQUAL(repoManifestCount(repoRoots.at(target.repoNode)),
                          expectedManifestCounts[target.repoNode]);
      }
    }
    BOOST_CHECK_EQUAL(committed, required);
  }

  auto oneTarget = selected;
  oneTarget.targets.resize(1);
  oneTarget.seedRepoId = oneTarget.targets.front().repoNode;
  oneTarget.consistency = repo::RepoWriteConsistency::All;
  const std::vector<uint8_t> selectedBytes{0x73, 0x65, 0x6c, 0x65, 0x63, 0x74, 0x65, 0x64};
  auto selectedReference = makeReference("selected-only", selectedBytes, profile.userIdentity);
  selectedReference.formatVersion = "raw-file-v1";
  selectedReference.rootManifestName.clear();
  const auto selectedPath = temporary.path() / "selected-only.bin";
  writeFile(selectedPath, selectedBytes);
  const auto selectedResult = runWithFacePump(environment, [&] {
    return selectedWriteApi.publishFile(selectedPath.string(), selectedReference,
                                        oneTarget, 60000);
  });
  BOOST_REQUIRE(selectedResult.receipt);
  BOOST_REQUIRE(selectedResult.handle);
  BOOST_CHECK_EQUAL(selectedResult.requestedReplicas, 1U);
  BOOST_CHECK_EQUAL(selectedResult.achievedReplicas, 1U);
  for (const auto& candidate : discovered.candidates) {
    const bool wasSelected = candidate.repoNode == oneTarget.targets.front().repoNode &&
                             candidate.providerIdentity == oneTarget.targets.front().providerIdentity;
    const auto payloadPath = committedPayloadPath(repoRoots.at(candidate.repoNode), selectedReference);
    const auto rowCount = persistentReceiptRows(
      metadataDatabases.at(candidate.repoNode), candidate.repoNode,
      candidate.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), selectedReference);
    if (wasSelected) {
      ++expectedManifestCounts[candidate.repoNode];
      BOOST_CHECK_EQUAL(rowCount, 1);
      BOOST_CHECK(readFile(payloadPath) == selectedBytes);
    }
    else {
      BOOST_CHECK_EQUAL(rowCount, 0);
      BOOST_CHECK(!fs::exists(payloadPath));
    }
    BOOST_CHECK_EQUAL(repoManifestCount(repoRoots.at(candidate.repoNode)),
                      expectedManifestCounts[candidate.repoNode]);
  }

  const std::string replayKey = "spec192-selected-replay-key";
  const auto firstHandle = runWithFacePump(environment, [&] {
    return selectedWriteApi.beginPublishFile(
      selectedPath.string(), selectedReference, oneTarget, replayKey, 180000);
  });
  const auto replayedHandle = runWithFacePump(environment, [&] {
    return selectedWriteApi.beginPublishFile(
      selectedPath.string(), selectedReference, oneTarget, replayKey, 180000);
  });
  BOOST_CHECK_EQUAL(replayedHandle.toJson(), firstHandle.toJson());
  const auto firstStatus = waitForTerminalPublish(environment, selectedWriteApi, firstHandle);
  BOOST_CHECK_EQUAL(firstStatus.state, "COMMITTED");
  BOOST_REQUIRE(!firstStatus.receiptId.empty());
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    metadataDatabases.at(oneTarget.targets.front().repoNode),
    oneTarget.targets.front().repoNode,
    oneTarget.targets.front().providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), selectedReference), 2);
  BOOST_CHECK_EQUAL(currentLocationVersion(
    metadataDatabases.at(oneTarget.targets.front().repoNode), selectedReference,
    oneTarget.targets.front().repoNode,
    oneTarget.targets.front().providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE)), 2U);

  auto changedSelection = oneTarget;
  const auto changedCandidate = std::find_if(
    discovered.candidates.begin(), discovered.candidates.end(),
    [&oneTarget] (const auto& candidate) {
      return candidate.repoNode != oneTarget.targets.front().repoNode;
    });
  BOOST_REQUIRE(changedCandidate != discovered.candidates.end());
  changedSelection.targets.push_back({changedCandidate->repoNode,
                                      changedCandidate->providerIdentity,
                                      changedCandidate->servicePrefix});
  BOOST_CHECK_EXCEPTION(
    runWithFacePump(environment, [&] {
      return selectedWriteApi.beginPublishFile(
        selectedPath.string(), selectedReference, changedSelection,
        replayKey, 180000);
    }),
    std::exception,
    [] (const std::exception& error) {
      return std::string(error.what()).find(
        "repo-publish-idempotency-conflict:") != std::string::npos;
    });

  const auto repairedHandle = runWithFacePump(environment, [&] {
    return selectedWriteApi.beginPublishFile(
      selectedPath.string(), selectedReference, oneTarget,
      "spec192-selected-repair-key", 180000);
  });
  const auto repairedStatus = waitForTerminalPublish(
    environment, selectedWriteApi, repairedHandle);
  BOOST_CHECK_EQUAL(repairedStatus.state, "COMMITTED");
  BOOST_REQUIRE(!repairedStatus.receiptId.empty());
  BOOST_CHECK_NE(repairedHandle.operationId, firstHandle.operationId);
  BOOST_CHECK_NE(repairedStatus.receiptId, firstStatus.receiptId);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    metadataDatabases.at(oneTarget.targets.front().repoNode),
    oneTarget.targets.front().repoNode,
    oneTarget.targets.front().providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), selectedReference), 3);
  BOOST_CHECK_EQUAL(currentLocationVersion(
    metadataDatabases.at(oneTarget.targets.front().repoNode), selectedReference,
    oneTarget.targets.front().repoNode,
    oneTarget.targets.front().providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE)), 3U);
  const auto historicalStatus = runWithFacePump(environment, [&] {
    return selectedWriteApi.getPublishStatus(firstHandle, 8000);
  });
  BOOST_CHECK_EQUAL(historicalStatus.receiptId, firstStatus.receiptId);
  const auto repairedFetch = temporary.path() / "selected-after-repair.bin";
  runWithFacePump(environment, [&] {
    persistent.fetchFile(*selectedResult.handle, repairedFetch.string(), 60000);
  });
  BOOST_CHECK(readFile(repairedFetch) == selectedBytes);
  const auto repairedAvailability = runWithFacePump(environment, [&] {
    return persistent.checkAvailability(*selectedResult.handle, "metadata", 8000);
  });
  BOOST_REQUIRE_EQUAL(repairedAvailability.locations.size(), 1U);
  const auto repairedTarget = std::find_if(
    repairedStatus.targets.begin(), repairedStatus.targets.end(), [&oneTarget] (const auto& item) {
      return item.target.repoNode == oneTarget.targets.front().repoNode &&
             item.target.providerIdentity == oneTarget.targets.front().providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE);
    });
  BOOST_REQUIRE(repairedTarget != repairedStatus.targets.end());
  BOOST_REQUIRE(repairedTarget->receipt);
  BOOST_CHECK_EQUAL(repairedAvailability.locations[0].reachability, "REACHABLE");
  BOOST_CHECK_EQUAL(repairedAvailability.locations[0].objectPresence, "PRESENT");
  BOOST_CHECK_EQUAL(repairedAvailability.locations[0].operationId,
                    repairedHandle.operationId);
  BOOST_CHECK_EQUAL(repairedAvailability.locations[0].receiptId,
                    repairedTarget->receipt->receiptId);
  BOOST_CHECK_EQUAL(repairedAvailability.locations[0].locationVersion, 3U);
  BOOST_CHECK_EQUAL(repoManifestCount(
    repoRoots.at(oneTarget.targets.front().repoNode)),
    expectedManifestCounts.at(oneTarget.targets.front().repoNode));

  const auto otherCandidate = std::find_if(
    discovered.candidates.begin(), discovered.candidates.end(),
    [&oneTarget] (const auto& candidate) {
      return candidate.repoNode != oneTarget.targets.front().repoNode;
    });
  BOOST_REQUIRE(otherCandidate != discovered.candidates.end());
  repo::SelectedRepoSet disjointTarget;
  disjointTarget.targets.push_back({otherCandidate->repoNode,
                                    otherCandidate->providerIdentity,
                                    otherCandidate->servicePrefix});
  disjointTarget.seedRepoId = otherCandidate->repoNode;
  disjointTarget.consistency = repo::RepoWriteConsistency::One;
  const auto disjointResult = runWithFacePump(environment, [&] {
    return selectedWriteApi.publishFile(selectedPath.string(), selectedReference,
                                        disjointTarget, 60000);
  });
  BOOST_REQUIRE(disjointResult.receipt);
  BOOST_CHECK_NE(disjointResult.operationId, selectedResult.operationId);
  BOOST_CHECK_NE(disjointResult.receipt->receiptId,
                 selectedResult.receipt->receiptId);
  BOOST_CHECK_EQUAL(disjointResult.requestedReplicas, 1U);
  BOOST_CHECK_EQUAL(disjointResult.achievedReplicas, 1U);
  ++expectedManifestCounts[otherCandidate->repoNode];
  for (const auto& candidate : discovered.candidates) {
    const int expectedRows =
      candidate.repoNode == oneTarget.targets.front().repoNode ? 3 :
      candidate.repoNode == otherCandidate->repoNode ? 1 : 0;
    const auto payloadPath = committedPayloadPath(
      repoRoots.at(candidate.repoNode), selectedReference);
    const auto rowCount = persistentReceiptRows(
      metadataDatabases.at(candidate.repoNode), candidate.repoNode,
      candidate.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), selectedReference);
    BOOST_CHECK_EQUAL(rowCount, expectedRows);
    BOOST_CHECK_EQUAL(fs::exists(payloadPath), expectedRows != 0);
    if (expectedRows != 0) {
      BOOST_CHECK(readFile(payloadPath) == selectedBytes);
    }
    BOOST_CHECK_EQUAL(repoManifestCount(repoRoots.at(candidate.repoNode)),
                      expectedManifestCounts[candidate.repoNode]);
  }

  repo::SelectedRepoSet quorumTargets;
  for (const auto& candidate : discovered.candidates) {
    quorumTargets.targets.push_back({candidate.repoNode,
                                    candidate.providerIdentity,
                                    candidate.servicePrefix});
  }
  quorumTargets.seedRepoId = quorumTargets.targets.front().repoNode;
  quorumTargets.consistency = repo::RepoWriteConsistency::Quorum;
  auto permutedQuorumTargets = quorumTargets;
  std::reverse(permutedQuorumTargets.targets.begin(),
               permutedQuorumTargets.targets.end());
  const std::vector<uint8_t> quorumBytes{0x71, 0x75, 0x6f, 0x72, 0x75, 0x6d};
  const auto quorumReference = makeReference("quorum-order", quorumBytes, profile.userIdentity);
  const auto quorumPath = temporary.path() / "quorum-order.bin";
  writeFile(quorumPath, quorumBytes);
  const auto quorumResult = runWithFacePump(environment, [&] {
    return selectedWriteApi.publishFile(quorumPath.string(), quorumReference,
                                        quorumTargets, 60000);
  });
  const auto permutedQuorumResult = runWithFacePump(environment, [&] {
    return selectedWriteApi.publishFile(quorumPath.string(), quorumReference,
                                        permutedQuorumTargets, 60000);
  });
  BOOST_REQUIRE(quorumResult.receipt);
  BOOST_REQUIRE(permutedQuorumResult.receipt);
  BOOST_REQUIRE(quorumResult.handle);
  BOOST_REQUIRE(permutedQuorumResult.handle);
  BOOST_TEST_MESSAGE("Spec202 quorum receipt=" << quorumResult.receipt->toJson());
  BOOST_TEST_MESSAGE("Spec202 permuted quorum receipt=" << permutedQuorumResult.receipt->toJson());
  BOOST_CHECK_NE(quorumResult.operationId, permutedQuorumResult.operationId);
  BOOST_CHECK_NE(quorumResult.receipt->receiptId,
                 permutedQuorumResult.receipt->receiptId);
  BOOST_CHECK_NE(quorumResult.handle->toJson(),
                 permutedQuorumResult.handle->toJson());
  BOOST_CHECK_EQUAL(quorumResult.achievedReplicas,
                    quorumResult.receipt->requiredAcks);
  BOOST_CHECK_EQUAL(permutedQuorumResult.achievedReplicas,
                    permutedQuorumResult.receipt->requiredAcks);
  const auto committedRepos = [] (const repo::ArtifactCommitReceipt& receipt) {
    std::set<std::string> result;
    for (const auto& replica : receipt.replicaCommits) {
      if (replica.state == "COMMITTED") result.insert(replica.repoNode);
    }
    return result;
  };
  const auto firstCommittedRepos = committedRepos(*quorumResult.receipt);
  const auto secondCommittedRepos =
    committedRepos(*permutedQuorumResult.receipt);
  BOOST_CHECK_EQUAL(firstCommittedRepos.size(),
                    quorumResult.receipt->requiredAcks);
  BOOST_CHECK_EQUAL(secondCommittedRepos.size(),
                    permutedQuorumResult.receipt->requiredAcks);
  // Independent quorum operations may durably commit different selected
  // subsets. Account for both receipts instead of treating the first result's
  // subset as the oracle for the second operation. The Core manifest is
  // content-addressed and stored once per Repo/object, while receipt rows and
  // LOCATION versions advance for each operation.
  for (const auto& candidate : discovered.candidates) {
    const auto quorumWrites = static_cast<int>(
      firstCommittedRepos.count(candidate.repoNode) +
      secondCommittedRepos.count(candidate.repoNode));
    if (quorumWrites != 0) {
      ++expectedManifestCounts[candidate.repoNode];
    }
    const auto payloadPath = committedPayloadPath(
      repoRoots.at(candidate.repoNode), quorumReference);
    const auto rowCount = persistentReceiptRows(
      metadataDatabases.at(candidate.repoNode), candidate.repoNode,
      candidate.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), quorumReference);
    BOOST_CHECK_EQUAL(rowCount, quorumWrites);
    BOOST_CHECK_EQUAL(fs::exists(payloadPath), quorumWrites != 0);
    if (quorumWrites != 0) {
      BOOST_CHECK(readFile(payloadPath) == quorumBytes);
      BOOST_CHECK_EQUAL(currentLocationVersion(
        metadataDatabases.at(candidate.repoNode), quorumReference,
        candidate.repoNode, candidate.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE)),
        static_cast<uint64_t>(quorumWrites));
    }
    BOOST_CHECK_EQUAL(repoManifestCount(repoRoots.at(candidate.repoNode)),
                      expectedManifestCounts[candidate.repoNode]);
  }

  // T006 exercises direct signed LOCATION and range fetch failover against
  // the real ServiceUser callback boundary. Only the response transport is
  // injected; the API's identity, tuple, digest, deadline and destination
  // checks remain production code.
  using FetchRequestPublisher = ndn_service_framework::ServiceUser::RequestPublisher;
  auto fetchConfig = clientConfig;
  fetchConfig.ackCollectionTimeMs = 10;
  fetchConfig.requestTimeoutMs = 120;
  fetchConfig.fetchFailureCooldownMs = 1200;
  fetchConfig.maxFetchHealthEntries = 8;
  const auto fetchStatusService = repoService(servicePrefix, "STATUS");
  const auto fetchRangeService = repoService(servicePrefix, "FETCH_RANGE");
  const auto fetchHandle = *quorumResult.handle;
  const auto findFetchTarget = [&] (const repo::ArtifactHandle& handle,
                                   const ndn::Name& provider) -> const repo::SelectedRepoTarget& {
    const auto target = std::find_if(handle.selectedTargets.begin(), handle.selectedTargets.end(),
      [&provider] (const auto& item) { return item.providerIdentity == provider; });
    if (target == handle.selectedTargets.end()) {
      throw std::runtime_error("Spec192 fetch fixture cannot find selected Provider");
    }
    return *target;
  };
  const auto findFetchReplica = [&] (const repo::ArtifactHandle& handle,
                                    const repo::SelectedRepoTarget& target) -> const repo::ArtifactReplicaCommit& {
    const auto replica = std::find_if(handle.replicaCommits.begin(), handle.replicaCommits.end(),
      [&target] (const auto& item) {
        return item.repoNode == target.repoNode &&
               item.providerIdentity == target.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE) &&
               item.state == "COMMITTED";
      });
    if (replica == handle.replicaCommits.end()) {
      throw std::runtime_error("Spec192 fetch fixture cannot find committed replica");
    }
    return *replica;
  };
  const auto fetchLocationJson = [&] (const repo::ArtifactHandle& handle,
                                     const ndn::Name& provider,
                                     bool newerVersion,
                                     const std::string& locationFault) {
    const auto& target = findFetchTarget(handle, provider);
    const auto& replica = findFetchReplica(handle, target);
    repo::ArtifactLocationRecord location;
    location.repoNode = target.repoNode;
    location.providerIdentity = provider.toUri(ndn::name::UriFormat::ALTERNATE);
    location.operationId = replica.operationId;
    location.receiptId = replica.receiptId;
    location.reference = handle.reference;
    location.generation = replica.generation;
    location.locationVersion = replica.locationVersion;
    location.committedAtMs = replica.completedAtMs;
    if (newerVersion) {
      ++location.locationVersion;
      location.operationId = "spec192-fetch-newer-operation";
      location.receiptId = "spec192-fetch-newer-receipt";
    }
    const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    location.expiresAtMs = now + 60000;
    if (locationFault == "expired") location.expiresAtMs = now - 1;
    if (locationFault == "tuple-mismatch") location.repoNode += "/mismatch";
    if (locationFault == "equal-version-conflict" && newerVersion) {
      location.operationId = "spec192-fetch-conflicting-operation";
      location.receiptId = "spec192-fetch-conflicting-receipt";
    }
    location.routeState = "ROUTABLE";
    location.forwardingHint = target.servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE);
    return location.toJson();
  };
  const auto providerIndexFor = [&] (const ndn::Name& provider) {
    for (size_t index = 0; index < environment.providerCount(); ++index) {
      if (environment.provider(index).getName() == provider) return index;
    }
    throw std::runtime_error("Spec192 fetch fixture cannot find Provider transport");
  };
  const auto makeFetchPublisher = [&] (
      const repo::ArtifactHandle& sourceHandle,
      const std::vector<uint8_t>& sourceBytes,
      std::set<std::string> withheldLocations = {},
      std::set<std::string> deniedRanges = {},
      std::set<std::string> corruptRanges = {},
      bool newerLocation = false,
      std::thread* lateLocationThread = nullptr,
      std::string locationFault = {},
      std::atomic<size_t>* rangeRequestCounter = nullptr,
      std::map<std::string, uint32_t> responseDelayMs = {},
      std::string newerLocationProvider = {}) -> FetchRequestPublisher {
    return [&, sourceHandle, sourceBytes,
            withheldLocations = std::move(withheldLocations),
            deniedRanges = std::move(deniedRanges),
            corruptRanges = std::move(corruptRanges),
            newerLocation, lateLocationThread,
            locationFault = std::move(locationFault),
            rangeRequestCounter,
            responseDelayMs = std::move(responseDelayMs),
            newerLocationProvider = std::move(newerLocationProvider)]
      (const ndn::Name& requestId, const ndn::Name&,
       const std::vector<ndn::Name>& providers, const ndn::Name& serviceName,
       const ndn_service_framework::RequestMessage& requestMessage, size_t) mutable {
      if (providers.empty()) return;
      const auto provider = providers.front();
      const auto providerUri = provider.toUri(ndn::name::UriFormat::ALTERNATE);
      const auto providerIndex = providerIndexFor(provider);
      if (serviceName == fetchStatusService) {
        if (const auto delay = responseDelayMs.find(providerUri);
            delay != responseDelayMs.end() && delay->second != 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds(delay->second));
        }
        if (withheldLocations.erase(providerUri) != 0) {
          if (lateLocationThread != nullptr) {
            const auto lateJson = fetchLocationJson(sourceHandle, provider, false, {});
            *lateLocationThread = std::thread([&, requestId, provider, providerIndex,
                                               lateJson, serviceName] {
              std::this_thread::sleep_for(250ms);
              queueAuthenticatedResponseForApiTest(environment, providerIndex, provider,
                serviceName, requestId,
                makeSyntheticResponse(ndn::Buffer(lateJson.begin(), lateJson.end())));
            });
          }
          return;
        }
        const auto requestBuffer = requestMessage.getPayload();
        const std::string requestWire(requestBuffer.begin(), requestBuffer.end());
        if (requestWire.find("\"expectedLocation\"") != std::string::npos) {
          const auto probe = repo::RepoAvailabilityProbeRequest::fromJson(requestWire);
          repo::RepoAvailabilityProbeResponse response;
          response.reference = probe.reference;
          response.expectedLocation = probe.expectedLocation;
          response.report.locationKind = "PERSISTENT";
          response.report.repoNode = probe.expectedLocation.repoNode;
          response.report.providerIdentity = probe.expectedLocation.providerIdentity;
          response.report.generation = probe.expectedLocation.generation;
          response.report.operationId = probe.expectedLocation.operationId;
          response.report.receiptId = probe.expectedLocation.receiptId;
          response.report.locationVersion = probe.expectedLocation.locationVersion;
          response.report.reachability = "REACHABLE";
          response.report.objectPresence = "PRESENT";
          response.report.integrity = "NOT_CHECKED";
          response.report.observedAtMs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch()).count());
          response.report.validUntilMs = response.report.observedAtMs + 30000;
          response.report.probeKind = probe.probeKind;
          response.report.reason = "Spec192 authenticated fetch fixture reports present";
          const auto wire = response.toJson();
          queueAuthenticatedResponseForApiTest(environment, providerIndex, provider,
            serviceName, requestId,
            makeSyntheticResponse(ndn::Buffer(wire.begin(), wire.end())));
        }
        else {
          if (locationFault == "wrong-signer") {
            const auto wrongIndex = (providerIndex + 1) % environment.providerCount();
            const auto wire = fetchLocationJson(sourceHandle, provider, false, {});
            queueSyntheticResponse(environment, wrongIndex, provider, serviceName,
              requestId, makeSyntheticResponse(ndn::Buffer(wire.begin(), wire.end())));
            return;
          }
          if (locationFault == "wrong-provider") {
            const auto wrongIndex = (providerIndex + 1) % environment.providerCount();
            const auto wrongProvider = environment.provider(wrongIndex).getName();
            const auto wire = fetchLocationJson(sourceHandle, provider, false, {});
            queueAuthenticatedResponseForApiTest(environment, wrongIndex, wrongProvider,
              serviceName, requestId,
              makeSyntheticResponse(ndn::Buffer(wire.begin(), wire.end())));
            return;
          }
          const bool useNewerLocation = newerLocation &&
            (newerLocationProvider.empty() || newerLocationProvider == providerUri);
          const auto wire = fetchLocationJson(
            sourceHandle, provider, useNewerLocation, locationFault);
          queueAuthenticatedResponseForApiTest(environment, providerIndex, provider,
            serviceName, requestId,
            makeSyntheticResponse(ndn::Buffer(wire.begin(), wire.end())));
        }
        return;
      }
      if (serviceName != fetchRangeService) return;
      if (rangeRequestCounter != nullptr) {
        rangeRequestCounter->fetch_add(1, std::memory_order_acq_rel);
      }
      if (deniedRanges.count(providerUri) != 0) {
        ndn_service_framework::ResponseMessage response;
        response.setStatus(false);
        response.setErrorInfo("repo-authorization-denied: Spec192 fetch fixture");
        queueAuthenticatedResponseForApiTest(environment, providerIndex, provider,
          serviceName, requestId, std::move(response));
        return;
      }
      const auto requestBuffer = requestMessage.getPayload();
      const std::vector<uint8_t> requestBytes(requestBuffer.begin(), requestBuffer.end());
      std::string objectName;
      repo::RepoByteRange range;
      repo::decodeRangeReadRequest(requestBytes, objectName, range);
      (void)objectName;
      if (range.offsetBytes > sourceBytes.size() ||
          range.lengthBytes > sourceBytes.size() - range.offsetBytes) {
        throw std::runtime_error("Spec192 fetch fixture range is outside payload");
      }
      const auto begin = sourceBytes.begin() + static_cast<std::ptrdiff_t>(range.offsetBytes);
      std::vector<uint8_t> bytes(begin,
        begin + static_cast<std::ptrdiff_t>(range.lengthBytes));
      if (corruptRanges.erase(providerUri) != 0 && !bytes.empty()) bytes.front() ^= 0xff;
      queueAuthenticatedResponseForApiTest(environment, providerIndex, provider,
        serviceName, requestId,
        makeSyntheticResponse(ndn::Buffer(bytes.begin(), bytes.end())));
    };
  };
  const auto runFetchWithPublisher = [&] (FetchRequestPublisher publisher,
                                         auto&& action) {
    ScopedRequestPublisher publisherGuard(environment.user(), std::move(publisher));
    return runWithFacePump(environment, std::forward<decltype(action)>(action));
  };
  const auto seedTarget = std::find_if(fetchHandle.selectedTargets.begin(),
    fetchHandle.selectedTargets.end(), [&fetchHandle] (const auto& target) {
      return target.repoNode == fetchHandle.seedRepoId;
    });
  BOOST_REQUIRE(seedTarget != fetchHandle.selectedTargets.end());
  const auto seedProvider = seedTarget->providerIdentity;
  const auto seedUri = seedProvider.toUri(ndn::name::UriFormat::ALTERNATE);

  for (auto mode : {spec202_test::Fault::SyncError, spec202_test::Fault::SyncDelay}) {
    for (bool existing : {false, true}) {
      const auto directory = temporary.path() /
        ("postrename-" + std::to_string(static_cast<int>(mode)) + (existing ? "-old" : "-absent"));
      fs::create_directory(directory);
      const auto destination = directory / "output.bin";
      const std::vector<uint8_t> oldBytes{0x6f, 0x6c, 0x64};
      struct stat before {};
      if (existing) {
        writeFile(destination, oldBytes);
        BOOST_REQUIRE_EQUAL(::lstat(destination.c_str(), &before), 0);
      }
      std::set<std::string> withheld;
      for (const auto& target : fetchHandle.selectedTargets)
        if (target.providerIdentity != seedProvider) withheld.insert(target.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE));
      auto api = repo::ArtifactRepositoryApi::makePersistent(environment.user(), fetchConfig);
      repo::ArtifactFetchResult failure;
      bool failed = false;
      {
        spec202_test::ScopedFault fault(destination, mode, 1200);
        failure = runFetchWithPublisher(makeFetchPublisher(fetchHandle, quorumBytes, withheld), [&] {
          try { return api.fetchFile(fetchHandle, destination.string(), 1000); }
          catch (const repo::ArtifactFetchError& error) { failed = true; return error.result(); }
        });
        BOOST_CHECK_EQUAL(fault.hits(), 1U);
      }
      BOOST_CHECK(failed);
      BOOST_CHECK_EQUAL(failure.bytesVerified, 0U);
      BOOST_CHECK(std::all_of(failure.attempts.begin(), failure.attempts.end(), [] (const auto& attempt) {
        return attempt.bytesVerified == 0 && attempt.outcome != "SUCCEEDED";
      }));
      if (existing) {
        struct stat after {};
        BOOST_REQUIRE_EQUAL(::lstat(destination.c_str(), &after), 0);
        BOOST_CHECK_EQUAL(after.st_ino, before.st_ino);
        BOOST_CHECK(readFile(destination) == oldBytes);
      }
      else BOOST_CHECK(!fs::exists(destination));
      BOOST_CHECK_EQUAL(std::distance(fs::directory_iterator(directory), fs::directory_iterator()),
                        existing ? 1 : 0);
      auto healthy = repo::ArtifactRepositoryApi::makePersistent(environment.user(), fetchConfig);
      const auto success = runFetchWithPublisher(makeFetchPublisher(fetchHandle, quorumBytes), [&] {
        return healthy.fetchFile(fetchHandle, destination.string(), 1000);
      });
      BOOST_CHECK_EQUAL(success.bytesVerified, quorumBytes.size());
      BOOST_CHECK(readFile(destination) == quorumBytes);
    }
  }

  for (auto mode : {spec202_test::Fault::RollbackRename, spec202_test::Fault::RollbackSync,
                    spec202_test::Fault::CleanupUnlink, spec202_test::Fault::PreparationCleanup}) {
    const auto directory = temporary.path() / ("recovery-" + std::to_string(static_cast<int>(mode)));
    fs::create_directory(directory);
    const auto destination = directory / "output.bin";
    const std::vector<uint8_t> oldBytes{0x6f, 0x6c, 0x64};
    writeFile(destination, oldBytes);
    auto api = repo::ArtifactRepositoryApi::makePersistent(environment.user(), fetchConfig);
    std::string message;
    bool failed = false;
    spec202_test::ScopedFault fault(destination, mode);
    const auto result = runFetchWithPublisher(makeFetchPublisher(fetchHandle, quorumBytes), [&] {
      try { return api.fetchFile(fetchHandle, destination.string(), 1000); }
      catch (const repo::ArtifactFetchError& error) {
        failed = true; message = error.what(); return error.result();
      }
    });
    BOOST_CHECK_EQUAL(result.attempts.size(), 1U);
    if (mode == spec202_test::Fault::CleanupUnlink) {
      BOOST_CHECK(!failed);
      BOOST_CHECK_EQUAL(fault.hits(), 1U);
      BOOST_CHECK_EQUAL(result.bytesVerified, quorumBytes.size());
      BOOST_CHECK(readFile(destination) == quorumBytes);
    }
    else {
      BOOST_CHECK(failed);
      BOOST_CHECK_EQUAL(fault.hits(), 2U);
      BOOST_CHECK_EQUAL(result.bytesVerified, 0U);
      BOOST_CHECK(message.find("repo-artifact-destination-recovery-required") == 0);
    }
    bool foundOld = false;
    for (const auto& entry : fs::directory_iterator(directory)) {
      if (entry.is_regular_file() && readFile(entry.path()) == oldBytes) {
        foundOld = true;
        if (mode != spec202_test::Fault::CleanupUnlink)
          BOOST_CHECK(message.find(entry.path().string()) != std::string::npos);
      }
    }
    BOOST_CHECK(foundOld);
  }

  // A missing Face/Core timeout callback must not leave this synchronous
  // wrapper blocked beyond its own request deadline. Keep the Face pump idle
  // until the independent waiter has had time to settle.
  auto callbackDeadlineApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), fetchConfig);
  std::future<repo::ArtifactFetchResult> callbackDeadlineFuture;
  std::future_status callbackDeadlineStatus;
  {
    ScopedRequestPublisher publisherGuard(environment.user(),
      makeFetchPublisher(fetchHandle, quorumBytes, {seedUri}));
    callbackDeadlineFuture = std::async(std::launch::async, [&] {
      try {
        return callbackDeadlineApi.fetchFile(fetchHandle,
          (temporary.path() / "fetch-missing-timeout-callback.bin").string(), 80);
      }
      catch (const repo::ArtifactFetchError& error) {
        return error.result();
      }
    });
    callbackDeadlineStatus = callbackDeadlineFuture.wait_for(350ms);
    if (callbackDeadlineStatus != std::future_status::ready) {
      environment.pumpUntilWithAttributeAuthority([&] {
        return callbackDeadlineFuture.wait_for(0ms) == std::future_status::ready;
      });
    }
  }
  BOOST_CHECK(callbackDeadlineStatus == std::future_status::ready);
  const auto callbackDeadlineResult = callbackDeadlineFuture.get();
  BOOST_REQUIRE_EQUAL(callbackDeadlineResult.attempts.size(), 1U);
  BOOST_CHECK_EQUAL(callbackDeadlineResult.attempts.front().failureClass, "timeout");
  BOOST_CHECK_LE(callbackDeadlineResult.totalElapsedMs, 250U);

  auto duplicateFetchApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), fetchConfig);
  auto duplicateProviderHandle = fetchHandle;
  BOOST_REQUIRE(duplicateProviderHandle.selectedTargets.size() > 1);
  const auto seedTargetIndex = static_cast<size_t>(std::distance(
    fetchHandle.selectedTargets.begin(), seedTarget));
  const auto duplicateProviderIndex = seedTargetIndex == 0 ? 1U : 0U;
  duplicateProviderHandle.selectedTargets[duplicateProviderIndex].providerIdentity = seedProvider;
  std::atomic<size_t> duplicateFetchInterests{0};
  const auto duplicateProviderError = runFetchWithPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const ndn_service_framework::RequestMessage&, size_t) {
      duplicateFetchInterests.fetch_add(1, std::memory_order_acq_rel);
    }, [&] {
      try {
        (void)duplicateFetchApi.fetchFile(
          duplicateProviderHandle,
          (temporary.path() / "duplicate-fetch.bin").string(), 1000);
      }
      catch (const std::exception& error) {
        return std::string(error.what());
      }
      return std::string{};
    });
  BOOST_CHECK(duplicateProviderError.find("duplicate") != std::string::npos);
  BOOST_CHECK_EQUAL(duplicateFetchInterests.load(std::memory_order_acquire), 0U);

  std::thread lateLocationThread;
  ScopedThreadJoin lateLocationJoin(lateLocationThread);
  auto fallbackApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), fetchConfig);
  const auto fallbackPath = temporary.path() / "fetch-timeout-fallback.bin";
  const auto timeoutFallback = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, {seedUri}, {}, {}, false,
                       &lateLocationThread), [&] {
      return fallbackApi.fetchFile(fetchHandle, fallbackPath.string(), 1500);
    });
  BOOST_REQUIRE_EQUAL(timeoutFallback.attempts.size(), 2U);
  BOOST_CHECK_EQUAL(timeoutFallback.attempts.front().providerIdentity, seedUri);
  BOOST_CHECK_EQUAL(timeoutFallback.attempts.front().failureClass, "timeout");
  BOOST_CHECK_EQUAL(timeoutFallback.attempts.back().outcome, "SUCCEEDED");
  BOOST_CHECK(timeoutFallback.attempts.back().providerIdentity != seedUri);
  BOOST_CHECK_EQUAL(timeoutFallback.bytesVerified, quorumBytes.size());
  BOOST_CHECK(readFile(fallbackPath) == quorumBytes);
  BOOST_REQUIRE(lateLocationThread.joinable());
  lateLocationThread.join();
  const auto lateResponsePump = runWithFacePump(environment, [&] {
    std::this_thread::sleep_for(20ms);
    return true;
  });
  BOOST_CHECK(lateResponsePump);
  BOOST_CHECK_EQUAL(timeoutFallback.attempts.size(), 2U);

  const auto healthyPublisher = makeFetchPublisher(fetchHandle, quorumBytes);
  const auto cooledPath = temporary.path() / "fetch-cooldown-order.bin";
  const auto cooledOrder = runFetchWithPublisher(healthyPublisher, [&] {
    return fallbackApi.fetchFile(fetchHandle, cooledPath.string(), 1000);
  });
  BOOST_REQUIRE(!cooledOrder.attempts.empty());
  BOOST_CHECK(cooledOrder.attempts.front().providerIdentity != seedUri);

  const auto probed = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes), [&] {
      return fallbackApi.checkAvailability(fetchHandle, "metadata", 1500);
    });
  BOOST_REQUIRE_EQUAL(probed.locations.size(), fetchHandle.replicaCommits.size());
  for (size_t i = 0; i < fetchHandle.replicaCommits.size(); ++i) {
    const auto& replica = fetchHandle.replicaCommits[i];
    const auto& location = probed.locations[i];
    BOOST_CHECK_EQUAL(location.repoNode, replica.repoNode);
    BOOST_CHECK_EQUAL(location.providerIdentity, replica.providerIdentity);
    if (replica.state == "COMMITTED" && !replica.receiptId.empty()) {
      BOOST_CHECK_EQUAL(location.reachability, "REACHABLE");
      BOOST_CHECK_EQUAL(location.objectPresence, "PRESENT");
    }
    else {
      BOOST_CHECK_EQUAL(location.reachability, "UNKNOWN");
      BOOST_CHECK_EQUAL(location.objectPresence, "UNKNOWN");
    }
  }
  const auto readmittedPath = temporary.path() / "fetch-probe-readmission.bin";
  const auto afterProbe = runFetchWithPublisher(healthyPublisher, [&] {
    return fallbackApi.fetchFile(fetchHandle, readmittedPath.string(), 1000);
  });
  BOOST_REQUIRE(!afterProbe.attempts.empty());
  BOOST_CHECK_EQUAL(afterProbe.attempts.front().providerIdentity, seedUri);
  BOOST_CHECK(!afterProbe.attempts.front().wasCoolingDownAtSelection);

  auto contentionApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), fetchConfig);
  auto firstContentionRequest = std::make_shared<std::promise<void>>();
  auto firstContentionStarted = std::make_shared<std::atomic<bool>>(false);
  auto contentionStatusCount = std::make_shared<std::atomic<size_t>>(0);
  const auto contentionPublisher = FetchRequestPublisher{
    [&, firstContentionRequest, firstContentionStarted, contentionStatusCount]
    (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
     const ndn::Name& serviceName,
     const ndn_service_framework::RequestMessage&, size_t) {
      if (serviceName != fetchStatusService) return;
      contentionStatusCount->fetch_add(1, std::memory_order_acq_rel);
      if (!firstContentionStarted->exchange(true, std::memory_order_acq_rel)) {
        firstContentionRequest->set_value();
      }
    }};
  const auto contentionResults = runFetchWithPublisher(contentionPublisher, [&] {
    auto firstCall = std::async(std::launch::async, [&] {
      try {
        return contentionApi.fetchFile(fetchHandle,
          (temporary.path() / "fetch-lock-holder.bin").string(), 800);
      }
      catch (const repo::ArtifactFetchError& error) {
        return error.result();
      }
    });
    auto firstRequestReady = firstContentionRequest->get_future();
    if (firstRequestReady.wait_for(1s) != std::future_status::ready) {
      throw std::runtime_error("Spec192 lock-holder fetch did not begin LOCATION");
    }
    repo::ArtifactFetchResult lockWaitFailure;
    try {
      (void)contentionApi.fetchFile(fetchHandle,
        (temporary.path() / "fetch-lock-waiter.bin").string(), 60);
      throw std::runtime_error("Spec192 lock waiter unexpectedly acquired the API");
    }
    catch (const repo::ArtifactFetchError& error) {
      lockWaitFailure = error.result();
    }
    const auto lockHolderFailure = firstCall.get();
    return std::make_pair(lockHolderFailure, lockWaitFailure);
  });
  BOOST_REQUIRE_EQUAL(contentionResults.first.attempts.size(), 2U);
  BOOST_CHECK(contentionResults.first.totalElapsedMs <= 400);
  BOOST_CHECK(contentionResults.second.attempts.empty());
  BOOST_CHECK(contentionResults.second.totalElapsedMs <= 120);
  BOOST_CHECK_EQUAL(contentionStatusCount->load(std::memory_order_acquire), 2U);

  auto cooldownConfig = fetchConfig;
  cooldownConfig.fetchFailureCooldownMs = 250;
  auto cooldownApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), cooldownConfig);
  const std::set<std::string> allCommittedProviders = [&] {
    std::set<std::string> result;
    for (const auto& replica : fetchHandle.replicaCommits) {
      if (replica.state == "COMMITTED") result.insert(replica.providerIdentity);
    }
    return result;
  }();
  const auto allTimeoutPublisher = [&] {
    return makeFetchPublisher(fetchHandle, quorumBytes, allCommittedProviders);
  };
  const auto runAllTimeout = [&] (const std::string& filename) {
    return runFetchWithPublisher(allTimeoutPublisher(), [&] {
      try {
        (void)cooldownApi.fetchFile(fetchHandle,
          (temporary.path() / filename).string(), 240);
      }
      catch (const repo::ArtifactFetchError& error) {
        return error.result();
      }
      throw std::runtime_error("Spec192 all-timeout fixture unexpectedly succeeded");
    });
  };
  const auto cooldownInitial = runAllTimeout("fetch-cooldown-initial.bin");
  BOOST_CHECK(cooldownInitial.totalElapsedMs <= 400);
  const auto cooldownActive = runAllTimeout("fetch-cooldown-active.bin");
  const auto activeSeed = std::find_if(cooldownActive.attempts.begin(),
    cooldownActive.attempts.end(), [&seedUri] (const auto& attempt) {
      return attempt.providerIdentity == seedUri;
    });
  BOOST_REQUIRE(activeSeed != cooldownActive.attempts.end());
  BOOST_CHECK(activeSeed->wasCoolingDownAtSelection);
  std::this_thread::sleep_for(300ms);
  const auto cooldownExpired = runAllTimeout("fetch-cooldown-expired.bin");
  const auto expiredSeed = std::find_if(cooldownExpired.attempts.begin(),
    cooldownExpired.attempts.end(), [&seedUri] (const auto& attempt) {
      return attempt.providerIdentity == seedUri;
    });
  BOOST_REQUIRE(expiredSeed != cooldownExpired.attempts.end());
  BOOST_CHECK(!expiredSeed->wasCoolingDownAtSelection);

  auto boundedHealthConfig = cooldownConfig;
  boundedHealthConfig.fetchFailureCooldownMs = 3000;
  boundedHealthConfig.maxFetchHealthEntries = 1;
  auto boundedHealthApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), boundedHealthConfig);
  const auto boundedHealthFetch = [&] (const std::string& filename) {
    return runFetchWithPublisher(allTimeoutPublisher(), [&] {
      try {
        (void)boundedHealthApi.fetchFile(fetchHandle,
          (temporary.path() / filename).string(), 400);
      }
      catch (const repo::ArtifactFetchError& error) {
        return error.result();
      }
      throw std::runtime_error("Spec192 bounded-health fixture unexpectedly succeeded");
    });
  };
  const auto healthCapacityFilled = boundedHealthFetch("fetch-health-capacity-fill.bin");
  BOOST_REQUIRE_EQUAL(healthCapacityFilled.attempts.size(), 2U);
  const auto healthCapacityEvicted = boundedHealthFetch("fetch-health-capacity-evict.bin");
  BOOST_REQUIRE(!healthCapacityEvicted.attempts.empty());
  BOOST_CHECK_EQUAL(healthCapacityEvicted.attempts.front().providerIdentity, seedUri);
  BOOST_CHECK(!healthCapacityEvicted.attempts.front().wasCoolingDownAtSelection);

  auto budgetConfig = cooldownConfig;
  budgetConfig.requestTimeoutMs = 280;
  auto budgetApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), budgetConfig);
  const auto budgetStarted = std::chrono::steady_clock::now();
  const auto boundedAllTimeouts = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, allCommittedProviders), [&] {
      try {
        (void)budgetApi.fetchFile(fetchHandle,
          (temporary.path() / "fetch-global-budget.bin").string(), 400);
      }
      catch (const repo::ArtifactFetchError& error) {
        return error.result();
      }
      throw std::runtime_error("Spec192 global-budget fixture unexpectedly succeeded");
    });
  const auto boundedAllTimeoutsWallMs = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - budgetStarted).count();
  BOOST_REQUIRE_EQUAL(boundedAllTimeouts.attempts.size(), 2U);
  BOOST_CHECK_LE(boundedAllTimeoutsWallMs, 500); // 400 ms budget + frozen 100 ms tolerance
  BOOST_CHECK_LT(boundedAllTimeouts.attempts.back().requestTimeoutBudgetMs,
                 static_cast<uint64_t>(budgetConfig.requestTimeoutMs));

  auto corruptApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), fetchConfig);
  const auto corruptPath = temporary.path() / "fetch-corrupt-fallback.bin";
  const auto corruptFallback = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, {}, {}, {seedUri}), [&] {
      return corruptApi.fetchFile(fetchHandle, corruptPath.string(), 1200);
    });
  BOOST_REQUIRE_EQUAL(corruptFallback.attempts.size(), 2U);
  BOOST_CHECK_EQUAL(corruptFallback.attempts.front().failureClass, "integrity");
  BOOST_CHECK_EQUAL(corruptFallback.attempts.front().bytesVerified, 0U);
  BOOST_CHECK_EQUAL(corruptFallback.bytesVerified, quorumBytes.size());
  BOOST_CHECK(readFile(corruptPath) == quorumBytes);

  auto deniedApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), fetchConfig);
  const auto deniedPath = temporary.path() / "fetch-denied-fallback.bin";
  const auto deniedFallback = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, {}, {seedUri}), [&] {
      return deniedApi.fetchFile(fetchHandle, deniedPath.string(), 1200);
    });
  BOOST_REQUIRE_EQUAL(deniedFallback.attempts.size(), 2U);
  BOOST_CHECK_EQUAL(deniedFallback.attempts.front().failureClass, "authorization");
  BOOST_CHECK(readFile(deniedPath) == quorumBytes);

  auto newerConfig = fetchConfig;
  newerConfig.fetchFailureCooldownMs = 5000;
  auto newerApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), newerConfig);
  (void)runFetchWithPublisher(allTimeoutPublisher(), [&] {
    try {
      (void)newerApi.fetchFile(fetchHandle,
        (temporary.path() / "fetch-newer-prime.bin").string(), 240);
    }
    catch (const repo::ArtifactFetchError&) {
      return true;
    }
    throw std::runtime_error("Spec192 newer-version fixture unexpectedly succeeded");
  });
  const auto newerPath = temporary.path() / "fetch-newer-readmission.bin";
  const auto newerReadmission = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, {}, {}, {}, true), [&] {
      return newerApi.fetchFile(fetchHandle, newerPath.string(), 1000);
    });
  BOOST_REQUIRE(!newerReadmission.attempts.empty());
  BOOST_CHECK_EQUAL(newerReadmission.attempts.front().providerIdentity, seedUri);
  BOOST_CHECK(newerReadmission.attempts.front().wasCoolingDownAtSelection);
  BOOST_CHECK(newerReadmission.attempts.front().locationVersion >
              findFetchReplica(fetchHandle,
                findFetchTarget(fetchHandle, seedProvider)).locationVersion);
  BOOST_CHECK(readFile(newerPath) == quorumBytes);
  const auto newerFollowup = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, {}, {}, {}, true), [&] {
      return newerApi.fetchFile(fetchHandle,
        (temporary.path() / "fetch-newer-followup.bin").string(), 1000);
    });
  BOOST_REQUIRE(!newerFollowup.attempts.empty());
  BOOST_CHECK_EQUAL(newerFollowup.attempts.front().providerIdentity, seedUri);
  BOOST_CHECK(!newerFollowup.attempts.front().wasCoolingDownAtSelection);
  BOOST_CHECK_EQUAL(newerFollowup.attempts.front().locationVersion,
                    newerReadmission.attempts.front().locationVersion);

  auto latencyConfig = fetchConfig;
  latencyConfig.fetchFailureCooldownMs = 0;
  auto latencyApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), latencyConfig);
  const auto latencyPrime = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, {}, {}, {}, false, nullptr,
                       {}, nullptr, {{seedUri, 60}}), [&] {
      return latencyApi.fetchFile(fetchHandle,
        (temporary.path() / "fetch-ewma-prime.bin").string(), 1200);
    });
  BOOST_REQUIRE(!latencyPrime.attempts.empty());
  BOOST_CHECK_EQUAL(latencyPrime.attempts.front().providerIdentity, seedUri);
  const auto latencyOrder = runFetchWithPublisher(healthyPublisher, [&] {
    return latencyApi.fetchFile(fetchHandle,
      (temporary.path() / "fetch-ewma-order.bin").string(), 1200);
  });
  BOOST_REQUIRE(!latencyOrder.attempts.empty());
  BOOST_CHECK(latencyOrder.attempts.front().providerIdentity != seedUri);
  BOOST_CHECK(!latencyOrder.attempts.front().wasCoolingDownAtSelection);

  // An old handle whose Provider already advertised a newer current LOCATION
  // must not cool that newer version when the old-receipt LOCATION times out.
  auto versionScopeApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), fetchConfig);
  (void)runFetchWithPublisher(healthyPublisher, [&] {
    return versionScopeApi.fetchFile(fetchHandle,
      (temporary.path() / "fetch-version-scope-prime.bin").string(), 1200);
  });
  const auto versionScopeProbe = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, {}, {}, {}, true, nullptr,
                       {}, nullptr, {}, seedUri), [&] {
      return versionScopeApi.checkAvailability(fetchHandle, "metadata", 1500);
    });
  BOOST_REQUIRE_EQUAL(versionScopeProbe.locations.size(), fetchHandle.replicaCommits.size());
  const auto seedReplica = std::find_if(fetchHandle.replicaCommits.begin(),
    fetchHandle.replicaCommits.end(), [&seedTarget] (const auto& replica) {
      return replica.repoNode == seedTarget->repoNode &&
             replica.providerIdentity == seedTarget->providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE);
    });
  BOOST_REQUIRE(seedReplica != fetchHandle.replicaCommits.end());
  const auto seedReplicaIndex = static_cast<size_t>(std::distance(
    fetchHandle.replicaCommits.begin(), seedReplica));
  BOOST_CHECK_EQUAL(versionScopeProbe.locations[seedReplicaIndex].repoNode,
                    seedReplica->repoNode);
  BOOST_CHECK_EQUAL(versionScopeProbe.locations[seedReplicaIndex].providerIdentity,
                    seedReplica->providerIdentity);
  BOOST_CHECK_GT(versionScopeProbe.locations[seedReplicaIndex].locationVersion,
                 seedReplica->locationVersion);
  const auto staleTimeoutFallback = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, {seedUri}), [&] {
      return versionScopeApi.fetchFile(fetchHandle,
        (temporary.path() / "fetch-stale-receipt-fallback.bin").string(), 1500);
    });
  BOOST_REQUIRE_EQUAL(staleTimeoutFallback.attempts.size(), 2U);
  BOOST_CHECK_EQUAL(staleTimeoutFallback.attempts.front().failureClass, "timeout");
  const auto afterStaleFailure = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, {}, {}, {}, true, nullptr,
                       {}, nullptr, {}, seedUri), [&] {
      return versionScopeApi.fetchFile(fetchHandle,
        (temporary.path() / "fetch-stale-receipt-readmission.bin").string(), 1200);
    });
  BOOST_REQUIRE(!afterStaleFailure.attempts.empty());
  BOOST_CHECK_EQUAL(afterStaleFailure.attempts.front().providerIdentity, seedUri);
  BOOST_CHECK(!afterStaleFailure.attempts.front().wasCoolingDownAtSelection);

  const std::vector<uint8_t> sentinelBytes{0x53, 0x41, 0x46, 0x45};
  const auto expectLocationFailure = [&] (repo::ArtifactRepositoryApi& api,
                                         const std::string& fault,
                                         const std::string& fileName,
                                         const std::string& expectedFailureClass,
                                         bool newerLocation = false) {
    const auto destinationPath = temporary.path() / fileName;
    writeFile(destinationPath, sentinelBytes);
    std::atomic<size_t> rangeRequests{0};
    const auto failed = runFetchWithPublisher(
      makeFetchPublisher(fetchHandle, quorumBytes, {}, {}, {}, newerLocation, nullptr,
                         fault, &rangeRequests), [&] () -> repo::ArtifactFetchResult {
        try {
          return api.fetchFile(fetchHandle, destinationPath.string(), 1200);
        }
        catch (const repo::ArtifactFetchError& error) {
          return error.result();
        }
        throw std::runtime_error("Spec192 invalid LOCATION fixture unexpectedly succeeded");
      });
    BOOST_REQUIRE_EQUAL(failed.attempts.size(), 2U);
    BOOST_CHECK(std::all_of(failed.attempts.begin(), failed.attempts.end(),
      [&expectedFailureClass] (const auto& attempt) {
        return attempt.outcome == "FAILED" &&
               attempt.failureClass == expectedFailureClass;
      }));
    BOOST_CHECK_EQUAL(rangeRequests.load(std::memory_order_acquire), 0U);
    BOOST_CHECK(readFile(destinationPath) == sentinelBytes);
  };

  for (const auto& faultCase : std::vector<std::pair<std::string, std::string>>{
         {"wrong-signer", "timeout"},
         {"expired", "location"},
         {"tuple-mismatch", "location"}}) {
    auto invalidLocationApi = repo::ArtifactRepositoryApi::makePersistent(
      environment.user(), fetchConfig);
    expectLocationFailure(invalidLocationApi, faultCase.first,
      "fetch-invalid-location-" + faultCase.first + ".bin", faultCase.second);
  }

  // Failed ranged transfers must keep an existing destination intact even
  // after bytes have arrived and failed digest verification.
  auto corruptAllApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), fetchConfig);
  const auto corruptAllPath = temporary.path() / "fetch-corrupt-all-preserves-destination.bin";
  writeFile(corruptAllPath, sentinelBytes);
  std::atomic<size_t> corruptRangeRequests{0};
  const auto corruptAll = runFetchWithPublisher(
    makeFetchPublisher(fetchHandle, quorumBytes, {}, {}, allCommittedProviders,
                       false, nullptr, {}, &corruptRangeRequests), [&] {
      try {
        return corruptAllApi.fetchFile(fetchHandle, corruptAllPath.string(), 1200);
      }
      catch (const repo::ArtifactFetchError& error) {
        return error.result();
      }
      throw std::runtime_error("Spec192 corrupt-range fixture unexpectedly succeeded");
    });
  BOOST_REQUIRE_EQUAL(corruptAll.attempts.size(), 2U);
  BOOST_CHECK(std::all_of(corruptAll.attempts.begin(), corruptAll.attempts.end(),
    [] (const auto& attempt) {
      return attempt.outcome == "FAILED" && attempt.failureClass == "integrity" &&
             attempt.bytesTransferred > 0 && attempt.bytesVerified == 0;
    }));
  BOOST_CHECK_GE(corruptRangeRequests.load(std::memory_order_acquire), 2U);
  BOOST_CHECK_GT(corruptAll.bytesTransferred, 0U);
  BOOST_CHECK_EQUAL(corruptAll.bytesVerified, 0U);
  BOOST_CHECK(readFile(corruptAllPath) == sentinelBytes);

  // Destination setup errors are operation failures too, so they expose the
  // bounded fetch trace even though no Provider attempt could start.
  auto destinationSetupApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), fetchConfig);
  const auto destinationParentFile = temporary.path() / "fetch-destination-parent-file";
  writeFile(destinationParentFile, sentinelBytes);
  const auto impossibleDestination = destinationParentFile / "child.bin";
  std::string destinationSetupMessage;
  const auto destinationSetupResult = runFetchWithPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const ndn_service_framework::RequestMessage&, size_t) {},
    [&] {
      try {
        return destinationSetupApi.fetchFile(
          fetchHandle, impossibleDestination.string(), 1000);
      }
      catch (const repo::ArtifactFetchError& error) {
        destinationSetupMessage = error.what();
        return error.result();
      }
      throw std::runtime_error("Spec192 destination-setup fixture unexpectedly succeeded");
    });
  BOOST_CHECK(destinationSetupMessage.find("destination-directory-failed") !=
              std::string::npos);
  BOOST_CHECK(destinationSetupResult.reference == fetchHandle.reference);
  BOOST_CHECK(destinationSetupResult.attempts.empty());
  BOOST_CHECK(readFile(destinationParentFile) == sentinelBytes);

  auto tupleHistoryApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), fetchConfig);
  (void)runFetchWithPublisher(makeFetchPublisher(fetchHandle, quorumBytes, {seedUri}), [&] {
    return tupleHistoryApi.fetchFile(fetchHandle,
      (temporary.path() / "fetch-location-history-prime.bin").string(), 1500);
  });
  const auto newerProbePublisher = makeFetchPublisher(
    fetchHandle, quorumBytes, {}, {}, {}, true);
  const auto tupleHistory = runFetchWithPublisher(newerProbePublisher, [&] {
    return tupleHistoryApi.checkAvailability(fetchHandle, "metadata", 1500);
  });
  BOOST_REQUIRE_EQUAL(tupleHistory.locations.size(), fetchHandle.replicaCommits.size());
  for (size_t index = 0; index < fetchHandle.replicaCommits.size(); ++index) {
    const auto& replica = fetchHandle.replicaCommits[index];
    BOOST_CHECK_EQUAL(tupleHistory.locations[index].repoNode, replica.repoNode);
    BOOST_CHECK_EQUAL(tupleHistory.locations[index].providerIdentity,
                      replica.providerIdentity);
    if (replica.state == "COMMITTED") {
      BOOST_CHECK_GT(tupleHistory.locations[index].locationVersion,
                     replica.locationVersion);
    }
  }
  // The preceding successful probe installed v2 health records. Return each
  // Provider's valid signed historical v1 LOCATION to reach rollback handling.
  expectLocationFailure(tupleHistoryApi, "rollback",
    "fetch-location-rollback.bin", "location");
  expectLocationFailure(tupleHistoryApi, "equal-version-conflict",
    "fetch-location-equal-version-conflict.bin", "location", true);

  for (const auto& attempt : timeoutFallback.attempts) {
    BOOST_CHECK_LE(attempt.requestTimeoutBudgetMs,
                   static_cast<uint64_t>(fetchConfig.requestTimeoutMs));
  }
  BOOST_CHECK_GT(timeoutFallback.attempts.back().locationVersion, 0U);

  const std::vector<uint8_t> archivedBytes{
    0x61, 0x72, 0x63, 0x68, 0x69, 0x76, 0x65, 0x2d, 0x73, 0x6f, 0x75, 0x72, 0x63, 0x65,
  };
  const auto archivedReference = makeReference("inapp-archive", archivedBytes, profile.userIdentity);
  const auto archivedSourcePath = temporary.path() / "inapp-archive.bin";
  writeFile(archivedSourcePath, archivedBytes);
  const repo::InAppRepoConfig inAppConfig{
    temporary.path() / "app-local", "spec192-publisher", clientConfig.limits};
  std::optional<repo::ArtifactHandle> localHandle;
  {
    auto inApp = repo::ArtifactRepositoryApi::makeInApp(inAppConfig);
    const auto localCommit = inApp.publishFile(
      archivedSourcePath.string(), archivedReference);
    BOOST_REQUIRE(localCommit.handle);
    localHandle = *localCommit.handle;
  }
  auto reopenedInApp = repo::ArtifactRepositoryApi::makeInApp(inAppConfig);
  auto archivePlacement = selected;
  archivePlacement.consistency = repo::RepoWriteConsistency::One;

  // Hold the In-App API operation lock inside a local commit blocked by a
  // separate SQLite writer. beginArchive must charge this source-side lock
  // wait to its entry deadline and must not start Persistent requests.
  auto archiveDeadlineConfig = clientConfig;
  archiveDeadlineConfig.ackCollectionTimeMs = 10;
  archiveDeadlineConfig.requestTimeoutMs = 250;
  auto archiveDeadlineApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), archiveDeadlineConfig);
  std::atomic<size_t> archiveRequestStarts{0};
  const ndn_service_framework::ServiceUser::RequestPublisher archiveRequestPublisher =
    [&archiveRequestStarts] (const ndn::Name&, const ndn::Name&,
      const std::vector<ndn::Name>&, const ndn::Name&,
      const ndn_service_framework::RequestMessage&, size_t) {
      archiveRequestStarts.fetch_add(1, std::memory_order_relaxed);
    };
  sqlite3* rawArchiveLockDatabase = nullptr;
  const auto archiveDatabasePath =
    (inAppConfig.durableRoot / "metadata.sqlite3").string();
  const int archiveDatabaseOpenResult = sqlite3_open_v2(
    archiveDatabasePath.c_str(), &rawArchiveLockDatabase,
    SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr);
  BOOST_REQUIRE_EQUAL(archiveDatabaseOpenResult, SQLITE_OK);
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> archiveLockDatabase(
    rawArchiveLockDatabase, sqlite3_close);
  char* archiveLockError = nullptr;
  const int archiveLockResult = sqlite3_exec(
    archiveLockDatabase.get(), "BEGIN IMMEDIATE", nullptr, nullptr,
    &archiveLockError);
  const std::string archiveLockErrorText =
    archiveLockError == nullptr ? std::string{} : archiveLockError;
  sqlite3_free(archiveLockError);
  BOOST_REQUIRE_MESSAGE(archiveLockResult == SQLITE_OK,
                        "cannot hold In-App SQLite writer lock: "
                          << archiveLockErrorText);

  const std::vector<uint8_t> blockedLocalBytes{0x62, 0x75, 0x73, 0x79};
  const auto blockedLocalReference = makeReference(
    "archive-source-operation-lock", blockedLocalBytes, profile.userIdentity);
  const auto blockedLocalPath = temporary.path() / "archive-source-lock.bin";
  writeFile(blockedLocalPath, blockedLocalBytes);
  std::atomic<bool> blockedLocalPublishStarted{false};
  auto blockedLocalPublishFuture = std::async(std::launch::async, [&] {
    blockedLocalPublishStarted.store(true, std::memory_order_release);
    try {
      (void)reopenedInApp.publishFile(
        blockedLocalPath.string(), blockedLocalReference);
      return std::string{};
    }
    catch (const std::exception& error) {
      return std::string(error.what());
    }
  });
  const auto localPublishStartDeadline =
    std::chrono::steady_clock::now() + 500ms;
  while (!blockedLocalPublishStarted.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < localPublishStartDeadline) {
    std::this_thread::sleep_for(1ms);
  }
  const bool localPublishStartedInTime =
    blockedLocalPublishStarted.load(std::memory_order_acquire);
  if (localPublishStartedInTime) std::this_thread::sleep_for(100ms);
  const bool localPublishHoldsApiLock =
    localPublishStartedInTime &&
    blockedLocalPublishFuture.wait_for(0ms) != std::future_status::ready;
  bool archiveReturnedWithinBound = false;
  bool archiveFutureReadyForCleanup = false;
  std::chrono::milliseconds archiveDeadlineElapsed{0};
  std::string archiveDeadlineError;
  std::size_t archiveRequestsObserved = 0;
  if (localPublishHoldsApiLock) {
    ScopedRequestPublisher archivePublisherGuard(
      environment.user(), archiveRequestPublisher);
    const auto archiveStartedAt = std::chrono::steady_clock::now();
    auto archiveFuture = std::async(std::launch::async, [&] {
      try {
        (void)archiveDeadlineApi.beginArchive(
          reopenedInApp, *localHandle, archivePlacement,
          "spec192-archive-source-lock-deadline", 150);
        return std::string("unexpected beginArchive success");
      }
      catch (const std::exception& error) {
        return std::string(error.what());
      }
    });
    const auto archiveObserveDeadline = archiveStartedAt + 500ms;
    while (archiveFuture.wait_for(0ms) != std::future_status::ready &&
           std::chrono::steady_clock::now() < archiveObserveDeadline) {
      std::this_thread::sleep_for(1ms);
    }
    archiveFutureReadyForCleanup =
      archiveFuture.wait_for(0ms) == std::future_status::ready;
    archiveReturnedWithinBound = archiveFutureReadyForCleanup &&
      std::chrono::steady_clock::now() <= archiveObserveDeadline;
    if (archiveFutureReadyForCleanup) {
      archiveDeadlineError = archiveFuture.get();
      archiveDeadlineElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - archiveStartedAt);
    }

    char* releaseLockError = nullptr;
    const int releaseLockResult = sqlite3_exec(
      archiveLockDatabase.get(), "ROLLBACK", nullptr, nullptr,
      &releaseLockError);
    const std::string releaseLockErrorText =
      releaseLockError == nullptr ? std::string{} : releaseLockError;
    sqlite3_free(releaseLockError);
    BOOST_CHECK_MESSAGE(releaseLockResult == SQLITE_OK,
                        "cannot release In-App SQLite writer lock: "
                          << releaseLockErrorText);
    const auto blockedLocalPublishError = blockedLocalPublishFuture.get();
    BOOST_CHECK_MESSAGE(blockedLocalPublishError.empty(),
                        "blocked In-App publish failed: " << blockedLocalPublishError);
    if (!archiveFutureReadyForCleanup) {
      archiveDeadlineError = archiveFuture.get();
      archiveDeadlineElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - archiveStartedAt);
    }
    archiveRequestsObserved = archiveRequestStarts.load(std::memory_order_relaxed);
  }
  else {
    char* releaseLockError = nullptr;
    const int releaseLockResult = sqlite3_exec(
      archiveLockDatabase.get(), "ROLLBACK", nullptr, nullptr,
      &releaseLockError);
    sqlite3_free(releaseLockError);
    BOOST_CHECK_EQUAL(releaseLockResult, SQLITE_OK);
    (void)blockedLocalPublishFuture.get();
  }
  BOOST_CHECK(localPublishHoldsApiLock);
  BOOST_CHECK(archiveReturnedWithinBound);
  BOOST_CHECK_MESSAGE(
    archiveDeadlineError.find("repo-operation-timeout: deadline expired waiting for In-App lookup operation") == 0,
    "beginArchive source lock error=" << archiveDeadlineError);
  BOOST_CHECK_LE(archiveDeadlineElapsed.count(), 500);
  BOOST_CHECK_EQUAL(archiveRequestsObserved, 0U);

  const auto archived = runWithFacePump(environment, [&] {
    return selectedWriteApi.archive(reopenedInApp, *localHandle,
                                    archivePlacement, 60000);
  });
  BOOST_REQUIRE(archived.handle);
  BOOST_REQUIRE(archived.receipt);
  BOOST_CHECK_EQUAL(archived.achievedReplicas, 1U);

  const auto destination = temporary.path() / "independent-fetch.bin";
  auto reloadedPersistent = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), clientConfig);
  const auto reloadedHandle = repo::ArtifactHandle::fromJson(archived.handle->toJson());
  runWithFacePump(environment, [&] {
    reloadedPersistent.fetchFile(reloadedHandle, destination.string(), 60000);
  });
  BOOST_CHECK(readFile(destination) == archivedBytes);
  for (const auto& target : archivePlacement.targets) {
    const auto replica = std::find_if(
      archived.receipt->replicaCommits.begin(), archived.receipt->replicaCommits.end(),
      [&target] (const auto& item) { return item.repoNode == target.repoNode; });
    BOOST_REQUIRE(replica != archived.receipt->replicaCommits.end());
    const auto payloadPath = committedPayloadPath(
      repoRoots.at(target.repoNode), archivedReference);
    if (replica->state == "COMMITTED") {
      ++expectedManifestCounts[target.repoNode];
      BOOST_CHECK_EQUAL(persistentReceiptRows(
        metadataDatabases.at(target.repoNode), target.repoNode,
        target.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), archivedReference), 1);
      BOOST_CHECK(readFile(payloadPath) == archivedBytes);
    }
    else {
      BOOST_CHECK_EQUAL(replica->state, "SKIPPED");
      BOOST_CHECK_EQUAL(persistentReceiptRows(
        metadataDatabases.at(target.repoNode), target.repoNode,
        target.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), archivedReference), 0);
      BOOST_CHECK(!fs::exists(payloadPath));
    }
    BOOST_CHECK_EQUAL(repoManifestCount(repoRoots.at(target.repoNode)),
                      expectedManifestCounts[target.repoNode]);
  }

  // Exercise live availability through the registered STATUS handler. The
  // artifact receipt remains immutable while the backing object changes.
  const std::vector<uint8_t> availabilityBytes{0x41, 0x56, 0x41, 0x49};
  const auto availabilityReference = makeReference(
    "availability-state-matrix", availabilityBytes, profile.userIdentity);
  const auto availabilitySource = temporary.path() / "availability-state-matrix.bin";
  writeFile(availabilitySource, availabilityBytes);
  const auto availabilityPublished = runWithFacePump(environment, [&] {
    return selectedWriteApi.publishFile(availabilitySource.string(),
                                        availabilityReference, oneTarget, 60000);
  });
  BOOST_REQUIRE(availabilityPublished.receipt);
  BOOST_REQUIRE(availabilityPublished.handle);
  BOOST_REQUIRE(availabilityPublished.operationHandle);
  const auto availabilityReceiptId = availabilityPublished.receipt->receiptId;
  BOOST_REQUIRE_EQUAL(availabilityPublished.receipt->replicaCommits.size(), 1U);
  const auto availabilityLocalReceiptId =
    availabilityPublished.receipt->replicaCommits.front().receiptId;
  const auto availabilityReceipt = runWithFacePump(environment, [&] {
    return persistent.getReceipt(availabilityReceiptId,
                                 availabilityPublished.handle, 8000);
  });
  BOOST_CHECK_EQUAL(availabilityReceipt.toJson(),
                    availabilityPublished.receipt->toJson());

  auto availability = runWithFacePump(environment, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "metadata", 8000);
  });
  BOOST_REQUIRE_EQUAL(availability.locations.size(), 1U);
  BOOST_CHECK_EQUAL(availability.locations[0].reachability, "REACHABLE");
  BOOST_CHECK_EQUAL(availability.locations[0].objectPresence, "PRESENT");
  BOOST_CHECK_EQUAL(availability.locations[0].integrity, "NOT_CHECKED");
  const auto verifiedAvailability = runWithFacePump(environment, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "verify_content", 8000);
  });
  BOOST_REQUIRE_EQUAL(verifiedAvailability.locations.size(), 1U);
  BOOST_CHECK_EQUAL(verifiedAvailability.locations[0].integrity, "VERIFIED");

  const auto availabilityRepo = oneTarget.targets.front().repoNode;
  const auto availabilityProvider = oneTarget.targets.front().providerIdentity;
  const auto availabilityMetadata = metadataDatabases.at(availabilityRepo);
  size_t availabilityProviderIndex = environment.providerCount();
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    if (environment.provider(index).getName() == availabilityProvider) {
      availabilityProviderIndex = index;
      break;
    }
  }
  BOOST_REQUIRE(availabilityProviderIndex < environment.providerCount());

  // A valid signature from a different Provider must not satisfy LOCATION for
  // the selected Provider named by the response packet.
  const auto wrongSignerIndex = (availabilityProviderIndex + 1) % environment.providerCount();
  const auto wrongSignerIdentity = environment.provider(wrongSignerIndex).getName();
  BOOST_REQUIRE_NE(wrongSignerIdentity, availabilityProvider);
  std::atomic<bool> wrongSignerInjected{false};
  const auto statusService = repoService(servicePrefix, "STATUS");

  // T004 may retain selected replicas that were skipped or failed after the
  // seed commit. They stay in handle order, but generation zero has no current
  // LOCATION tuple and must not trigger a STATUS request.
  const auto skippedCandidate = std::find_if(
    discovered.candidates.begin(), discovered.candidates.end(),
    [&availabilityRepo] (const auto& candidate) {
      return candidate.repoNode != availabilityRepo;
    });
  BOOST_REQUIRE(skippedCandidate != discovered.candidates.end());
  repo::SelectedRepoTarget skippedTarget;
  skippedTarget.repoNode = skippedCandidate->repoNode;
  skippedTarget.providerIdentity = skippedCandidate->providerIdentity;
  skippedTarget.servicePrefix = skippedCandidate->servicePrefix;
  auto handleWithSkippedReplica = *availabilityPublished.handle;
  handleWithSkippedReplica.selectedTargets.push_back(skippedTarget);
  repo::ArtifactReplicaCommit skippedReplica;
  skippedReplica.repoNode = skippedTarget.repoNode;
  skippedReplica.providerIdentity = skippedTarget.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE);
  skippedReplica.operationId = handleWithSkippedReplica.replicaCommits.front().operationId;
  skippedReplica.reference = availabilityReference;
  skippedReplica.completedAtMs = handleWithSkippedReplica.replicaCommits.front().completedAtMs;
  skippedReplica.routeState = "UNKNOWN";
  skippedReplica.state = "SKIPPED";
  handleWithSkippedReplica.replicaCommits.push_back(skippedReplica);
  handleWithSkippedReplica.validate(artifactLimits);

  size_t skippedProviderIndex = environment.providerCount();
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    if (environment.provider(index).getName() == skippedTarget.providerIdentity) {
      skippedProviderIndex = index;
      break;
    }
  }
  BOOST_REQUIRE(skippedProviderIndex < environment.providerCount());
  std::atomic<size_t> skippedProviderStatusSelections{0};
  auto& skippedProviderPubSub = environment.providerPubSub(skippedProviderIndex);
  const auto skippedSelectionSubscription = skippedProviderPubSub.subscribeToProducer(
    environment.profile().userNode,
    [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      const auto selection = parseServiceSelectionNameV2(publication.name);
      if (selection && selection->providerName == skippedTarget.providerIdentity &&
          selection->serviceName == statusService) {
        skippedProviderStatusSelections.fetch_add(1, std::memory_order_acq_rel);
      }
    }, false);
  ProducerSubscriptionGuard skippedSelectionGuard(
    skippedProviderPubSub, skippedSelectionSubscription);
  const auto availabilityWithSkippedReplica = runWithFacePump(environment, [&] {
    return persistent.checkAvailability(handleWithSkippedReplica, "metadata", 8000);
  });
  skippedSelectionGuard.reset();
  BOOST_CHECK_EQUAL(skippedProviderStatusSelections.load(std::memory_order_acquire), 0U);
  BOOST_REQUIRE_EQUAL(availabilityWithSkippedReplica.locations.size(), 2U);
  BOOST_CHECK_EQUAL(availabilityWithSkippedReplica.locations[0].repoNode,
                    availability.locations[0].repoNode);
  BOOST_CHECK_EQUAL(availabilityWithSkippedReplica.locations[0].objectPresence,
                    "PRESENT");
  BOOST_CHECK_EQUAL(availabilityWithSkippedReplica.locations[1].repoNode,
                    skippedTarget.repoNode);
  BOOST_CHECK_EQUAL(availabilityWithSkippedReplica.locations[1].providerIdentity,
                    skippedTarget.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE));
  BOOST_CHECK_EQUAL(availabilityWithSkippedReplica.locations[1].generation, 0U);
  BOOST_CHECK_EQUAL(availabilityWithSkippedReplica.locations[1].reachability,
                    "UNKNOWN");
  BOOST_CHECK_EQUAL(availabilityWithSkippedReplica.locations[1].objectPresence,
                    "UNKNOWN");
  BOOST_CHECK_EQUAL(availabilityWithSkippedReplica.locations[1].integrity,
                    "NOT_CHECKED");
  BOOST_CHECK(availabilityWithSkippedReplica.locations[1].operationId.empty());
  BOOST_CHECK(availabilityWithSkippedReplica.locations[1].receiptId.empty());
  BOOST_CHECK_EQUAL(availabilityWithSkippedReplica.locations[1].locationVersion, 0U);

  using RequestPublisher = ndn_service_framework::ServiceUser::RequestPublisher;
  const auto runWithInjectedResponses = [&] (RequestPublisher publisher, auto&& action) {
    ScopedRequestPublisher publisherGuard(environment.user(), std::move(publisher));
    return runWithFacePump(environment, std::forward<decltype(action)>(action));
  };
  const auto makeCurrentLocationResponse = [&] {
    const auto& replica = availabilityPublished.handle->replicaCommits.front();
    const auto& target = availabilityPublished.handle->selectedTargets.front();
    repo::ArtifactLocationRecord location;
    location.repoNode = target.repoNode;
    location.providerIdentity = target.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE);
    location.operationId = replica.operationId;
    location.receiptId = replica.receiptId;
    location.reference = availabilityReference;
    location.generation = replica.generation;
    location.locationVersion = replica.locationVersion;
    location.committedAtMs = replica.completedAtMs;
    location.expiresAtMs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()) + 60000;
    location.routeState = replica.routeState;
    location.forwardingHint = target.servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE);
    const auto wire = location.toJson();
    return makeSyntheticResponse(ndn::Buffer(wire.begin(), wire.end()));
  };

  const RequestPublisher wrongSignerPublisher =
    [&] (const ndn::Name& requestId, const ndn::Name&,
         const std::vector<ndn::Name>&, const ndn::Name& serviceName,
         const ndn_service_framework::RequestMessage&, size_t) {
      if (serviceName != statusService) {
        return;
      }
      wrongSignerInjected.store(true, std::memory_order_release);
      const ndn::Buffer payload{'w', 'r', 'o', 'n', 'g'};
      queueSyntheticResponse(environment, wrongSignerIndex, availabilityProvider,
                             serviceName, requestId, makeSyntheticResponse(payload));
    };
  const auto wrongSignerAvailability = runWithInjectedResponses(
    wrongSignerPublisher, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "metadata", 1800);
  });
  BOOST_CHECK(wrongSignerInjected.load(std::memory_order_acquire));
  BOOST_REQUIRE_EQUAL(wrongSignerAvailability.locations.size(), 1U);
  BOOST_CHECK_EQUAL(wrongSignerAvailability.locations[0].reachability, "UNREACHABLE");
  BOOST_CHECK_EQUAL(wrongSignerAvailability.locations[0].objectPresence, "UNKNOWN");
  BOOST_CHECK_EQUAL(wrongSignerAvailability.locations[0].integrity, "NOT_CHECKED");
  BOOST_CHECK_EQUAL(wrongSignerAvailability.locations[0].locationVersion, 0U);

  // An authenticated response attributed to Provider B still cannot answer a
  // LOCATION request pinned to Provider A; payload contents cannot override
  // the response Provider identity delivered by ServiceUser.
  std::atomic<bool> wrongProviderLocationInjected{false};
  const RequestPublisher wrongProviderLocationPublisher =
    [&] (const ndn::Name& requestId, const ndn::Name&,
         const std::vector<ndn::Name>&, const ndn::Name& serviceName,
         const ndn_service_framework::RequestMessage&, size_t) {
      if (serviceName != statusService) {
        return;
      }
      wrongProviderLocationInjected.store(true, std::memory_order_release);
      const ndn::Buffer payload{'w', 'r', 'o', 'n', 'g'};
      queueAuthenticatedResponseForApiTest(
        environment, wrongSignerIndex, wrongSignerIdentity, serviceName,
        requestId, makeSyntheticResponse(payload));
    };
  const auto wrongProviderLocation = runWithInjectedResponses(
    wrongProviderLocationPublisher, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "metadata", 5000);
  });
  BOOST_CHECK(wrongProviderLocationInjected.load(std::memory_order_acquire));
  BOOST_REQUIRE_EQUAL(wrongProviderLocation.locations.size(), 1U);
  BOOST_CHECK_EQUAL(wrongProviderLocation.locations[0].reachability, "UNKNOWN");
  BOOST_CHECK_EQUAL(wrongProviderLocation.locations[0].objectPresence, "UNKNOWN");
  BOOST_CHECK_EQUAL(wrongProviderLocation.locations[0].integrity, "NOT_CHECKED");
  BOOST_CHECK_EQUAL(wrongProviderLocation.locations[0].locationVersion, 0U);

  // Let a valid LOCATION from A pass, then deliver AVAILABILITY attributed to
  // B. The accepted LOCATION remains evidence that A is reachable, but the
  // mismatched probe cannot establish object presence.
  std::atomic<size_t> statusRequestCount{0};
  std::atomic<bool> wrongProviderAvailabilityInjected{false};
  const RequestPublisher wrongProviderAvailabilityPublisher =
    [&] (const ndn::Name& requestId, const ndn::Name&,
         const std::vector<ndn::Name>&, const ndn::Name& serviceName,
         const ndn_service_framework::RequestMessage&, size_t) {
      if (serviceName != statusService) {
        return;
      }
      const auto ordinal = statusRequestCount.fetch_add(1, std::memory_order_acq_rel);
      if (ordinal == 0) {
        queueAuthenticatedResponseForApiTest(
          environment, availabilityProviderIndex, availabilityProvider,
          serviceName, requestId, makeCurrentLocationResponse());
      }
      else if (ordinal == 1) {
        wrongProviderAvailabilityInjected.store(true, std::memory_order_release);
        const ndn::Buffer payload{'w', 'r', 'o', 'n', 'g'};
        queueAuthenticatedResponseForApiTest(
          environment, wrongSignerIndex, wrongSignerIdentity, serviceName,
          requestId, makeSyntheticResponse(payload));
      }
    };
  const auto wrongProviderAvailability = runWithInjectedResponses(
    wrongProviderAvailabilityPublisher, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "metadata", 8000);
  });
  BOOST_CHECK(wrongProviderAvailabilityInjected.load(std::memory_order_acquire));
  BOOST_CHECK_EQUAL(statusRequestCount.load(std::memory_order_acquire), 2U);
  BOOST_REQUIRE_EQUAL(wrongProviderAvailability.locations.size(), 1U);
  BOOST_CHECK_EQUAL(wrongProviderAvailability.locations[0].reachability, "REACHABLE");
  BOOST_CHECK_EQUAL(wrongProviderAvailability.locations[0].objectPresence, "UNKNOWN");
  BOOST_CHECK_EQUAL(wrongProviderAvailability.locations[0].integrity, "NOT_CHECKED");
  BOOST_CHECK_GT(wrongProviderAvailability.locations[0].locationVersion, 0U);

  // Receipt lookup is pinned to the immutable seed Provider. A different
  // authorized Provider cannot answer by returning the seed's receipt payload.
  std::atomic<bool> wrongProviderReceiptInjected{false};
  const RequestPublisher wrongProviderReceiptPublisher =
    [&] (const ndn::Name& requestId, const ndn::Name&,
         const std::vector<ndn::Name>&, const ndn::Name& serviceName,
         const ndn_service_framework::RequestMessage&, size_t) {
      if (serviceName != statusService) {
        return;
      }
      wrongProviderReceiptInjected.store(true, std::memory_order_release);
      const ndn::Buffer payload{'w', 'r', 'o', 'n', 'g'};
      queueAuthenticatedResponseForApiTest(
        environment, wrongSignerIndex, wrongSignerIdentity, serviceName,
        requestId, makeSyntheticResponse(payload));
    };
  bool wrongProviderReceiptRejected = false;
  try {
    (void)runWithInjectedResponses(wrongProviderReceiptPublisher, [&] {
      return persistent.getReceipt(availabilityReceiptId,
                                   availabilityPublished.handle, 5000);
    });
  }
  catch (const std::runtime_error&) {
    wrongProviderReceiptRejected = true;
  }
  BOOST_CHECK(wrongProviderReceiptInjected.load(std::memory_order_acquire));
  BOOST_CHECK(wrongProviderReceiptRejected);

  // Exercise the same RepoNode write mutex without changing the published
  // artifact whose receipt and location tuple the availability probe checks.
  const auto statusRaceObject =
    repo::artifactStorageObjectName(availabilityReference) + "/status-race-stress";
  std::atomic<bool> stopConcurrentMutation{false};
  std::exception_ptr mutationError;
  std::thread concurrentMutation([&] {
    try {
      while (!stopConcurrentMutation.load(std::memory_order_acquire)) {
        nodes[availabilityProviderIndex]->put(
          statusRaceObject,
          availabilityBytes, "artifact-v2-bytes", 1,
          availabilityReference.policyEpoch);
        std::this_thread::sleep_for(1ms);
      }
    }
    catch (...) {
      mutationError = std::current_exception();
      stopConcurrentMutation.store(true, std::memory_order_release);
    }
  });
  std::vector<repo::AvailabilityReport> concurrentAvailability;
  std::exception_ptr availabilityError;
  try {
    for (size_t iteration = 0; iteration < 2; ++iteration) {
      concurrentAvailability.push_back(runWithFacePump(environment, [&] {
        return persistent.checkAvailability(*availabilityPublished.handle,
                                            "metadata", 8000);
      }));
    }
  }
  catch (...) {
    availabilityError = std::current_exception();
  }
  stopConcurrentMutation.store(true, std::memory_order_release);
  concurrentMutation.join();
  BOOST_REQUIRE(!mutationError);
  BOOST_REQUIRE(!availabilityError);
  for (const auto& concurrentReport : concurrentAvailability) {
    BOOST_REQUIRE_EQUAL(concurrentReport.locations.size(), 1U);
    BOOST_CHECK_EQUAL(concurrentReport.locations[0].reachability, "REACHABLE");
    BOOST_CHECK_EQUAL(concurrentReport.locations[0].objectPresence, "PRESENT");
  }

  // Persistent availability spends one deadline waiting for the same API
  // operation lock used by fetch. A slow in-flight fetch must not make the
  // availability or begin call wait beyond its own timeout or start new work.
  auto boundedBeginConfig = clientConfig;
  boundedBeginConfig.ackCollectionTimeMs = 10;
  boundedBeginConfig.requestTimeoutMs = 500;
  auto boundedBeginApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), boundedBeginConfig);
  const auto boundedStatusService = repoService(servicePrefix, "STATUS");
  std::atomic<size_t> boundedStatusStarts{0};
  std::atomic<size_t> boundedOtherRequestStarts{0};
  const RequestPublisher suppressStatusPublisher =
    [&] (const ndn::Name&, const ndn::Name&,
         const std::vector<ndn::Name>&, const ndn::Name& serviceName,
         const ndn_service_framework::RequestMessage&, size_t strategy) {
      (void)strategy;
      if (serviceName == boundedStatusService) {
        boundedStatusStarts.fetch_add(1, std::memory_order_acq_rel);
      }
      else {
        boundedOtherRequestStarts.fetch_add(1, std::memory_order_acq_rel);
      }
    };
  // RequestPublisher suppresses the initial request, so no Provider ACK and no
  // response can arrive. A named Provider is addressed directly (no ACK
  // exchange), so the suppressed request surfaces as the targeted request
  // deadline rather than an ACK-selection failure. This still checks that begin
  // stops after its first STATUS attempt; the lock-contention checks below
  // cover operation-deadline enforcement.
  const auto boundedBeginStartedAt = std::chrono::steady_clock::now();
  std::string boundedBeginError;
  try {
    (void)runWithInjectedResponses(suppressStatusPublisher, [&] {
      return boundedBeginApi.beginPublishFile(
        availabilitySource.string(), availabilityReference, oneTarget,
        "spec192-bounded-selected-request", 1800);
    });
  }
  catch (const std::exception& error) {
    boundedBeginError = error.what();
  }
  const auto boundedBeginElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - boundedBeginStartedAt);
  BOOST_CHECK_EQUAL(boundedStatusStarts.load(std::memory_order_acquire), 1U);
  BOOST_CHECK_EQUAL(boundedOtherRequestStarts.load(std::memory_order_acquire), 0U);
  BOOST_CHECK_MESSAGE(
    boundedBeginError.find("repo-request-timeout:") == 0,
    "suppressed STATUS request error=" << boundedBeginError);
  BOOST_CHECK_LE(boundedBeginElapsed.count(), 1200);

  auto availabilityLockConfig = fetchConfig;
  availabilityLockConfig.ackCollectionTimeMs = 500;
  availabilityLockConfig.requestTimeoutMs = 2500;
  auto availabilityLockApi = repo::ArtifactRepositoryApi::makePersistent(
    environment.user(), availabilityLockConfig);
  std::atomic<bool> lockHolderStarted{false};
  std::atomic<bool> firstLocationDelayed{false};
  std::atomic<bool> availabilityCallStarted{false};
  std::atomic<bool> beginCallStarted{false};
  std::atomic<bool> statusCallStarted{false};
  std::atomic<bool> nearAckStatusCallStarted{false};
  std::chrono::steady_clock::time_point lockHolderFirstStatusStartedAt{};
  std::atomic<size_t> availabilityStatusStarts{0};
  std::atomic<size_t> availabilityProbeStarts{0};
  std::atomic<size_t> beginRequestStarts{0};
  std::atomic<size_t> statusRequestStarts{0};
  std::atomic<size_t> nearAckStatusRequestStarts{0};
  auto lockPublisher = makeFetchPublisher(fetchHandle, quorumBytes);
  std::thread delayedLocationResponse;
  ScopedThreadJoin delayedLocationJoin(delayedLocationResponse);
  FetchRequestPublisher delayedLockPublisher =
    [&, lockPublisher = std::move(lockPublisher)]
    (const ndn::Name& requestId, const ndn::Name& requester,
     const std::vector<ndn::Name>& providers, const ndn::Name& serviceName,
     const ndn_service_framework::RequestMessage& requestMessage,
     size_t timeoutMs) mutable {
      if (beginCallStarted.load(std::memory_order_acquire)) {
        beginRequestStarts.fetch_add(1, std::memory_order_relaxed);
      }
      if (statusCallStarted.load(std::memory_order_acquire)) {
        statusRequestStarts.fetch_add(1, std::memory_order_relaxed);
      }
      if (nearAckStatusCallStarted.load(std::memory_order_acquire) &&
          serviceName == fetchStatusService) {
        const auto payload = requestMessage.getPayload();
        const std::string requestWire(payload.begin(), payload.end());
        if (requestWire.find(
              availabilityPublished.operationHandle->operationId) != std::string::npos) {
          nearAckStatusRequestStarts.fetch_add(1, std::memory_order_relaxed);
        }
      }
      if (serviceName == fetchStatusService) {
        if (availabilityCallStarted.load(std::memory_order_acquire)) {
          availabilityStatusStarts.fetch_add(1, std::memory_order_relaxed);
        }
        const auto payload = requestMessage.getPayload();
        const std::string requestWire(payload.begin(), payload.end());
        if (requestWire.find("\"expectedLocation\"") != std::string::npos) {
          availabilityProbeStarts.fetch_add(1, std::memory_order_relaxed);
        }
        else if (!firstLocationDelayed.exchange(true, std::memory_order_acq_rel)) {
          lockHolderFirstStatusStartedAt = std::chrono::steady_clock::now();
          auto delayedRequestMessage = requestMessage;
          auto delayedResponder = lockPublisher;
          delayedLocationResponse = std::thread(
            [delayedResponder = std::move(delayedResponder), requestId, requester,
             providers, serviceName, delayedRequestMessage = std::move(delayedRequestMessage),
             timeoutMs] () mutable {
              std::this_thread::sleep_for(1800ms);
              delayedResponder(requestId, requester, providers, serviceName,
                               delayedRequestMessage, timeoutMs);
            });
          lockHolderStarted.store(true, std::memory_order_release);
          return;
        }
      }
      lockPublisher(requestId, requester, providers, serviceName,
                    requestMessage, timeoutMs);
    };
  std::future<bool> lockHolderFuture;
  std::future<repo::AvailabilityReport> lockDeadlineFuture;
  std::future<std::string> beginLockDeadlineFuture;
  std::future<std::string> statusLockDeadlineFuture;
  std::future<std::string> nearAckStatusDeadlineFuture;
  std::promise<void> nearAckStatusTimeoutPromise;
  auto nearAckStatusTimeoutGate = nearAckStatusTimeoutPromise.get_future();
  int nearAckStatusTimeoutBudgetMs = 0;
  bool nearAckStatusSetupReady = false;
  bool lockHolderStartedInTime = false;
  bool availabilityFinishedWithinBound = false;
  bool beginFinishedWithinBound = false;
  bool statusFinishedWithinBound = false;
  bool nearAckStatusFinishedWithinBound = false;
  std::chrono::milliseconds availabilityLockElapsed{0};
  std::chrono::milliseconds beginLockElapsed{0};
  std::chrono::milliseconds statusLockElapsed{0};
  constexpr int availabilityLockDeadlineToleranceMs = 250;
  std::chrono::steady_clock::time_point availabilityStartedAt{};
  std::chrono::steady_clock::time_point availabilityFinishedAt{};
  std::chrono::steady_clock::time_point beginStartedAt{};
  std::chrono::steady_clock::time_point beginFinishedAt{};
  std::chrono::steady_clock::time_point statusStartedAt{};
  std::chrono::steady_clock::time_point statusFinishedAt{};
  std::string nearAckStatusError;
  repo::AvailabilityReport lockTimeoutReport;
  {
    ScopedRequestPublisher publisherGuard(environment.user(),
      std::move(delayedLockPublisher));
    lockHolderFuture = std::async(std::launch::async, [&] {
      try {
        availabilityLockApi.fetchFile(fetchHandle,
          (temporary.path() / "availability-operation-lock-fetch.bin").string(),
          5000);
        return true;
      }
      catch (...) {
        return false;
      }
    });
    environment.pumpUntilWithAttributeAuthority([&] {
      return lockHolderStarted.load(std::memory_order_acquire) ||
             lockHolderFuture.wait_for(0ms) == std::future_status::ready;
    });
    lockHolderStartedInTime = lockHolderStarted.load(std::memory_order_acquire);
    if (lockHolderStartedInTime) {
      lockDeadlineFuture = std::async(std::launch::async, [&] {
        availabilityCallStarted.store(true, std::memory_order_release);
        availabilityStartedAt = std::chrono::steady_clock::now();
        auto result = availabilityLockApi.checkAvailability(
          fetchHandle, "metadata", 1200);
        availabilityFinishedAt = std::chrono::steady_clock::now();
        return result;
      });
      beginLockDeadlineFuture = std::async(std::launch::async, [&] {
        beginCallStarted.store(true, std::memory_order_release);
        beginStartedAt = std::chrono::steady_clock::now();
        try {
          (void)availabilityLockApi.beginPublishFile(
            availabilitySource.string(), availabilityReference, oneTarget,
            "spec192-begin-operation-lock-timeout", 1200);
          beginFinishedAt = std::chrono::steady_clock::now();
          return std::string{};
        }
        catch (const std::exception& error) {
          beginFinishedAt = std::chrono::steady_clock::now();
          return std::string(error.what());
        }
      });
      statusLockDeadlineFuture = std::async(std::launch::async, [&] {
        statusCallStarted.store(true, std::memory_order_release);
        statusStartedAt = std::chrono::steady_clock::now();
        try {
          (void)availabilityLockApi.getPublishStatus(
            *availabilityPublished.operationHandle, 1200);
          statusFinishedAt = std::chrono::steady_clock::now();
          return std::string{};
        }
        catch (const std::exception& error) {
          statusFinishedAt = std::chrono::steady_clock::now();
          return std::string(error.what());
        }
      });
      // The delayed lock holder releases 1.8 seconds after the first STATUS.
      // Set the absolute deadline 400ms later so the remaining request budget
      // is positive but still below this caller's 500ms ACK collection window.
      const auto nearAckDeadline = lockHolderFirstStatusStartedAt + 2200ms;
      nearAckStatusDeadlineFuture = std::async(
        std::launch::async,
        [&, nearAckStatusTimeoutGate = std::move(nearAckStatusTimeoutGate)]() mutable {
          // Arm only after the shorter lock contenders have completed so their
          // STATUS requests cannot be misattributed to this near-ACK caller.
          nearAckStatusTimeoutGate.get();
          if (!nearAckStatusSetupReady) {
            return std::string(
              "near-ACK status probe skipped because earlier calls are still active");
          }
          // Compute against the fixed lock-holder deadline after waking. Passing
          // a main-thread remainder would extend this API call's own deadline
          // by however long this worker waited to be scheduled.
          const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            nearAckDeadline - std::chrono::steady_clock::now()).count();
          nearAckStatusTimeoutBudgetMs = static_cast<int>(
            std::max<int64_t>(0, remainingMs));
          if (nearAckStatusTimeoutBudgetMs <=
              availabilityLockConfig.ackCollectionTimeMs) {
            return std::string(
              "near-ACK status probe missed its bounded setup window");
          }
          nearAckStatusCallStarted.store(true, std::memory_order_release);
          try {
            (void)availabilityLockApi.getPublishStatus(
              *availabilityPublished.operationHandle,
              nearAckStatusTimeoutBudgetMs);
            return std::string{};
          }
          catch (const std::exception& error) {
            return std::string(error.what());
          }
        });
      const auto contentionDeadline = std::chrono::steady_clock::now() +
        1200ms + std::chrono::milliseconds(availabilityLockDeadlineToleranceMs);
      availabilityFinishedWithinBound =
        lockDeadlineFuture.wait_until(contentionDeadline) ==
        std::future_status::ready;
      beginFinishedWithinBound =
        beginLockDeadlineFuture.wait_until(contentionDeadline) ==
        std::future_status::ready;
      statusFinishedWithinBound =
        statusLockDeadlineFuture.wait_until(contentionDeadline) ==
        std::future_status::ready;
      const auto earlierContentionCallsReady = [&] {
        return lockDeadlineFuture.wait_for(0ms) == std::future_status::ready &&
               beginLockDeadlineFuture.wait_for(0ms) == std::future_status::ready &&
               statusLockDeadlineFuture.wait_for(0ms) == std::future_status::ready;
      };
      for (int attempt = 0; attempt < 5 && !earlierContentionCallsReady(); ++attempt) {
        // pumpUntilWithAttributeAuthority is bounded to 200 face-pump rounds;
        // repeat it if that bound elapsed before every contender completed.
        environment.pumpUntilWithAttributeAuthority([&] {
          return earlierContentionCallsReady();
        });
      }
      nearAckStatusSetupReady = earlierContentionCallsReady();
      BOOST_CHECK_MESSAGE(
        nearAckStatusSetupReady,
        "short API lock contenders did not finish before near-ACK attribution");
      availabilityCallStarted.store(false, std::memory_order_release);
      beginCallStarted.store(false, std::memory_order_release);
      statusCallStarted.store(false, std::memory_order_release);
      nearAckStatusTimeoutPromise.set_value();
      const auto allLockCallsReady = [&] {
        return lockHolderFuture.wait_for(0ms) == std::future_status::ready &&
               lockDeadlineFuture.wait_for(0ms) == std::future_status::ready &&
               beginLockDeadlineFuture.wait_for(0ms) == std::future_status::ready &&
               statusLockDeadlineFuture.wait_for(0ms) == std::future_status::ready &&
               nearAckStatusDeadlineFuture.wait_for(0ms) == std::future_status::ready;
      };
      const auto nearAckFinishDeadline = nearAckDeadline +
        std::chrono::milliseconds(availabilityLockDeadlineToleranceMs);
      const auto allCallsReadyOrNearAckBoundExpired = [&] {
        const bool nearAckReady = nearAckStatusDeadlineFuture.wait_for(0ms) ==
                                  std::future_status::ready;
        if (nearAckReady && std::chrono::steady_clock::now() <= nearAckFinishDeadline) {
          nearAckStatusFinishedWithinBound = true;
        }
        return allLockCallsReady() ||
               std::chrono::steady_clock::now() >= nearAckFinishDeadline;
      };
      while (!allCallsReadyOrNearAckBoundExpired()) {
        environment.pumpUntilWithAttributeAuthority(
          allCallsReadyOrNearAckBoundExpired);
        if (!allCallsReadyOrNearAckBoundExpired()) {
          std::this_thread::sleep_for(1ms);
        }
      }
      // Continue pumping after recording a missed bound so every async caller
      // can unwind before the test fixture and its Faces are destroyed.
      while (!allLockCallsReady()) {
        environment.pumpUntilWithAttributeAuthority(allLockCallsReady);
        if (!allLockCallsReady()) {
          std::this_thread::sleep_for(1ms);
        }
      }
      BOOST_CHECK_MESSAGE(allLockCallsReady(),
                          "bounded API lock contention calls did not finish");
      lockTimeoutReport = lockDeadlineFuture.get();
      availabilityLockElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        availabilityFinishedAt - availabilityStartedAt);
      const auto beginLockError = beginLockDeadlineFuture.get();
      beginLockElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        beginFinishedAt - beginStartedAt);
      BOOST_CHECK_MESSAGE(
        beginLockError.find("repo-operation-timeout:") == 0 &&
        beginLockError.find("waiting for API operation") != std::string::npos,
        "begin API lock error=" << beginLockError);
      const auto statusLockError = statusLockDeadlineFuture.get();
      statusLockElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        statusFinishedAt - statusStartedAt);
      nearAckStatusError = nearAckStatusDeadlineFuture.get();
      BOOST_CHECK_MESSAGE(
        statusLockError.find("repo-operation-timeout:") == 0 &&
          statusLockError.find("waiting for API operation") != std::string::npos,
        "status API lock error=" << statusLockError);
    }
    else {
      environment.pumpUntilWithAttributeAuthority([&] {
        return lockHolderFuture.wait_for(0ms) == std::future_status::ready;
      });
    }
    if (delayedLocationResponse.joinable()) {
      delayedLocationResponse.join();
    }
  }
  BOOST_CHECK(lockHolderStartedInTime);
  BOOST_CHECK(lockHolderFuture.get());
  BOOST_CHECK(availabilityFinishedWithinBound);
  BOOST_CHECK(beginFinishedWithinBound);
  BOOST_CHECK(statusFinishedWithinBound);
  BOOST_CHECK_LE(availabilityLockElapsed.count(),
                 1200 + availabilityLockDeadlineToleranceMs);
  BOOST_CHECK_LE(beginLockElapsed.count(),
                 1200 + availabilityLockDeadlineToleranceMs);
  BOOST_CHECK_LE(statusLockElapsed.count(),
                 1200 + availabilityLockDeadlineToleranceMs);
  BOOST_CHECK_EQUAL(availabilityStatusStarts.load(std::memory_order_relaxed), 0U);
  BOOST_CHECK_EQUAL(availabilityProbeStarts.load(std::memory_order_relaxed), 0U);
  BOOST_CHECK_EQUAL(beginRequestStarts.load(std::memory_order_relaxed), 0U);
  BOOST_CHECK_EQUAL(statusRequestStarts.load(std::memory_order_relaxed), 0U);
  BOOST_CHECK(nearAckStatusFinishedWithinBound);
  BOOST_CHECK_GT(nearAckStatusTimeoutBudgetMs,
                 availabilityLockConfig.ackCollectionTimeMs);
  BOOST_CHECK_MESSAGE(
    nearAckStatusError.find(
      "repo-operation-timeout: status deadline leaves insufficient ACK window after API lock wait") == 0,
    "near-ACK status lock error=" << nearAckStatusError);
  BOOST_CHECK_EQUAL(nearAckStatusRequestStarts.load(std::memory_order_relaxed), 0U);
  BOOST_REQUIRE_EQUAL(lockTimeoutReport.locations.size(),
                      fetchHandle.replicaCommits.size());
  for (const auto& location : lockTimeoutReport.locations) {
    BOOST_CHECK_EQUAL(location.reachability, "UNKNOWN");
    BOOST_CHECK_EQUAL(location.objectPresence, "UNKNOWN");
    BOOST_CHECK_EQUAL(location.integrity, "NOT_CHECKED");
    BOOST_CHECK(location.reason.find("waiting for API operation lock") !=
                std::string::npos);
  }

  const auto originalLocation = currentLocationRecord(
    availabilityMetadata, availabilityReference, availabilityRepo,
    availabilityProvider.toUri(ndn::name::UriFormat::ALTERNATE));
  const auto nowMs = static_cast<uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  BOOST_REQUIRE_GT(nowMs, originalLocation.committedAtMs + 1);
  const auto expiredAtMs = nowMs - 1;
  mutateCurrentLocation(availabilityMetadata, availabilityReference,
    availabilityRepo, availabilityProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    "UPDATE artifact_locations SET expires_at_ms=? WHERE repo_node=? AND provider_identity=? AND logical_name=? AND digest_algorithm=? AND content_digest=? AND size_bytes=? AND format_version=? AND root_manifest_name=? AND publisher_identity=? AND policy_epoch=?",
    [expiredAtMs] (sqlite3_stmt* statement, int index) {
      return sqlite3_bind_int64(statement, index,
                                static_cast<sqlite3_int64>(expiredAtMs));
    });
  const auto expiredAvailability = runWithFacePump(environment, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "metadata", 8000);
  });
  BOOST_REQUIRE_EQUAL(expiredAvailability.locations.size(), 1U);
  BOOST_CHECK_EQUAL(expiredAvailability.locations[0].reachability, "REACHABLE");
  BOOST_CHECK_EQUAL(expiredAvailability.locations[0].objectPresence, "UNKNOWN");
  BOOST_CHECK_EQUAL(expiredAvailability.locations[0].providerIdentity,
                    availabilityProvider.toUri(ndn::name::UriFormat::ALTERNATE));
  mutateCurrentLocation(availabilityMetadata, availabilityReference,
    availabilityRepo, availabilityProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    "UPDATE artifact_locations SET expires_at_ms=? WHERE repo_node=? AND provider_identity=? AND logical_name=? AND digest_algorithm=? AND content_digest=? AND size_bytes=? AND format_version=? AND root_manifest_name=? AND publisher_identity=? AND policy_epoch=?",
    [&originalLocation] (sqlite3_stmt* statement, int index) {
      return sqlite3_bind_int64(statement, index,
        static_cast<sqlite3_int64>(originalLocation.expiresAtMs));
    });

  BOOST_REQUIRE(selectedResult.receipt);
  BOOST_REQUIRE_EQUAL(selectedResult.receipt->replicaCommits.size(), 1U);
  const auto wrongReceiptId = selectedResult.receipt->replicaCommits.front().receiptId;
  BOOST_REQUIRE_NE(wrongReceiptId, availabilityLocalReceiptId);
  mutateCurrentLocation(availabilityMetadata, availabilityReference,
    availabilityRepo, availabilityProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    "UPDATE artifact_locations SET receipt_id=? WHERE repo_node=? AND provider_identity=? AND logical_name=? AND digest_algorithm=? AND content_digest=? AND size_bytes=? AND format_version=? AND root_manifest_name=? AND publisher_identity=? AND policy_epoch=?",
    [&wrongReceiptId] (sqlite3_stmt* statement, int index) {
      return sqlite3_bind_text(statement, index, wrongReceiptId.c_str(), -1,
                               SQLITE_TRANSIENT);
    });
  const auto mismatchedReceiptAvailability = runWithFacePump(environment, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "metadata", 8000);
  });
  BOOST_REQUIRE_EQUAL(mismatchedReceiptAvailability.locations.size(), 1U);
  BOOST_CHECK_EQUAL(mismatchedReceiptAvailability.locations[0].objectPresence,
                    "UNKNOWN");
  BOOST_CHECK_EQUAL(mismatchedReceiptAvailability.locations[0].providerIdentity,
                    availabilityProvider.toUri(ndn::name::UriFormat::ALTERNATE));
  mutateCurrentLocation(availabilityMetadata, availabilityReference,
    availabilityRepo, availabilityProvider.toUri(ndn::name::UriFormat::ALTERNATE),
    "UPDATE artifact_locations SET receipt_id=? WHERE repo_node=? AND provider_identity=? AND logical_name=? AND digest_algorithm=? AND content_digest=? AND size_bytes=? AND format_version=? AND root_manifest_name=? AND publisher_identity=? AND policy_epoch=?",
    [&availabilityLocalReceiptId] (sqlite3_stmt* statement, int index) {
      return sqlite3_bind_text(statement, index, availabilityLocalReceiptId.c_str(), -1,
                               SQLITE_TRANSIENT);
    });

  const auto availabilityObject = committedPayloadPath(
    repoRoots.at(availabilityRepo), availabilityReference);
  std::vector<uint8_t> corruptedBytes = availabilityBytes;
  corruptedBytes.front() ^= 0xff;
  writeFile(availabilityObject, corruptedBytes);
  const auto failedIntegrity = runWithFacePump(environment, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "verify_content", 8000);
  });
  BOOST_REQUIRE_EQUAL(failedIntegrity.locations.size(), 1U);
  BOOST_CHECK_EQUAL(failedIntegrity.locations[0].reachability, "REACHABLE");
  BOOST_CHECK_EQUAL(failedIntegrity.locations[0].objectPresence, "PRESENT");
  BOOST_CHECK_EQUAL(failedIntegrity.locations[0].integrity, "FAILED");

  fs::resize_file(availabilityObject, 1);
  const auto partialAvailability = runWithFacePump(environment, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "metadata", 8000);
  });
  BOOST_REQUIRE_EQUAL(partialAvailability.locations.size(), 1U);
  BOOST_CHECK_EQUAL(partialAvailability.locations[0].objectPresence, "PARTIAL");
  BOOST_CHECK_EQUAL(partialAvailability.locations[0].integrity, "NOT_CHECKED");

  BOOST_REQUIRE(nodes[availabilityProviderIndex]->core().remove(
    repo::artifactStorageObjectName(availabilityReference)));
  const auto absentAvailability = runWithFacePump(environment, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "metadata", 8000);
  });
  BOOST_REQUIRE_EQUAL(absentAvailability.locations.size(), 1U);
  BOOST_CHECK_EQUAL(absentAvailability.locations[0].reachability, "REACHABLE");
  BOOST_CHECK_EQUAL(absentAvailability.locations[0].objectPresence, "ABSENT");
  BOOST_CHECK_EQUAL(absentAvailability.locations[0].integrity, "NOT_CHECKED");
  const auto immutableReceiptAfterMutation = runWithFacePump(environment, [&] {
    return persistent.getReceipt(availabilityReceiptId,
                                 availabilityPublished.handle, 8000);
  });
  BOOST_CHECK_EQUAL(immutableReceiptAfterMutation.toJson(),
                    availabilityReceipt.toJson());

  // Simulate a caller losing the seed commit response: the seed commits its
  // receipt and ACCEPTED state, but the caller discards that response. Once a
  // selected replica is unavailable, replaying the retained key must recover
  // the seed-owned operation before requiring fresh discovery of that replica.
  const auto staleReplayReplica = std::find_if(
    discovered.candidates.begin(), discovered.candidates.end(),
    [&oneTarget] (const auto& candidate) {
      return candidate.repoNode != oneTarget.targets.front().repoNode;
    });
  BOOST_REQUIRE(staleReplayReplica != discovered.candidates.end());
  repo::SelectedRepoSet staleReplayPlacement = oneTarget;
  staleReplayPlacement.targets.push_back({
    staleReplayReplica->repoNode, staleReplayReplica->providerIdentity,
    staleReplayReplica->servicePrefix});
  staleReplayPlacement.consistency = repo::RepoWriteConsistency::One;
  // Keep the direct seed commit within the fixture's single-STORE chunk cap.
  const std::vector<uint8_t> staleReplayBytes{0x72, 0x65, 0x73};
  const auto staleReplayReference = makeReference(
    "accepted-stale-replica-replay", staleReplayBytes, profile.userIdentity);
  BOOST_REQUIRE_EQUAL(staleReplayReference.sizeBytes, staleReplayBytes.size());
  BOOST_REQUIRE(staleReplayBytes.size() <= artifactLimits.maxChunkBytes);
  const auto staleReplaySource = temporary.path() / "accepted-stale-replica.bin";
  writeFile(staleReplaySource, staleReplayBytes);
  const std::string staleReplayKey = "spec192-stale-replay-key";
  const repo::RepoArtifactTarget staleReplaySeed{
    oneTarget.targets.front().repoNode,
    oneTarget.targets.front().providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE),
    oneTarget.targets.front().servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  const repo::RepoArtifactTarget staleReplayReplicaTarget{
    staleReplayReplica->repoNode,
    staleReplayReplica->providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE),
    staleReplayReplica->servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  repo::PublishOperationIntent staleReplayIntent;
  staleReplayIntent.idempotencyKeyDigest =
    repo::digestPublishIdempotencyKey(staleReplayKey);
  staleReplayIntent.reference = staleReplayReference;
  staleReplayIntent.generation = 1;
  staleReplayIntent.seed = staleReplaySeed;
  staleReplayIntent.consistency = "ONE";
  staleReplayIntent.targets = {staleReplaySeed, staleReplayReplicaTarget};
  std::sort(staleReplayIntent.targets.begin(), staleReplayIntent.targets.end(),
    [] (const auto& lhs, const auto& rhs) {
      if (lhs.repoNode != rhs.repoNode) return lhs.repoNode < rhs.repoNode;
      if (lhs.providerIdentity != rhs.providerIdentity)
        return lhs.providerIdentity < rhs.providerIdentity;
      return lhs.servicePrefix < rhs.servicePrefix;
    });
  staleReplayIntent.requestDigest = repo::makePublishRequestDigest(
    staleReplayIntent.reference, staleReplayIntent.generation,
    staleReplayIntent.seed, staleReplayIntent.consistency,
    staleReplayIntent.targets);
  const auto staleReplayOperationId = repo::makePublishOperationId(
    environment.user().getName().toUri(ndn::name::UriFormat::ALTERNATE), staleReplaySeed,
    staleReplayIntent.idempotencyKeyDigest);
  size_t staleReplaySeedIndex = environment.providerCount();
  size_t staleReplayReplicaIndex = environment.providerCount();
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    const auto identity = environment.provider(index).getName();
    if (identity == oneTarget.targets.front().providerIdentity)
      staleReplaySeedIndex = index;
    if (identity == staleReplayReplica->providerIdentity)
      staleReplayReplicaIndex = index;
  }
  BOOST_REQUIRE(staleReplaySeedIndex < environment.providerCount());
  BOOST_REQUIRE(staleReplayReplicaIndex < environment.providerCount());
  const auto staleReplayStoreService = repoService(servicePrefix, "STORE");
  const auto staleReplayIntentJson = staleReplayIntent.toJson();
  const std::vector<uint8_t> staleReplayIntentWire(
    staleReplayIntentJson.begin(), staleReplayIntentJson.end());
  const auto staleReplayIntentResponse = dispatchRepoRequest(
    environment.provider(staleReplaySeedIndex), environment.user().getName(),
    staleReplayStoreService, staleReplayIntentWire,
    "lost-seed-response-intent");
  BOOST_REQUIRE_MESSAGE(staleReplayIntentResponse.getStatus(),
                        staleReplayIntentResponse.getErrorInfo());
  repo::ArtifactStoreRequest staleReplayStore;
  staleReplayStore.operationId = staleReplayOperationId;
  staleReplayStore.generation = staleReplayIntent.generation;
  staleReplayStore.reference = staleReplayReference;
  staleReplayStore.bytes = staleReplayBytes;
  const auto staleReplayStoreWire = staleReplayStore.toWire(artifactLimits);
  (void)dispatchRepoRequest(
    environment.provider(staleReplaySeedIndex), environment.user().getName(),
    staleReplayStoreService, staleReplayStoreWire,
    "lost-seed-response-commit-discarded");

  repo::PublishOperationHandle staleReplayHandle{
    1, staleReplayOperationId, staleReplaySeed};
  const auto staleReplayBeforeDisconnect = waitForTerminalPublish(
    environment, selectedWriteApi, staleReplayHandle);
  BOOST_CHECK_EQUAL(staleReplayBeforeDisconnect.state, "COMMITTED");
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    metadataDatabases.at(staleReplaySeed.repoNode), staleReplaySeed.repoNode,
    staleReplaySeed.providerIdentity, staleReplayReference), 1);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    metadataDatabases.at(staleReplayReplicaTarget.repoNode),
    staleReplayReplicaTarget.repoNode, staleReplayReplicaTarget.providerIdentity,
    staleReplayReference), 0);
  environment.disconnectProviderTransportForTest(staleReplayReplicaIndex);
  const auto staleReplayRecovered = runWithFacePump(environment, [&] {
    return selectedWriteApi.beginPublishFile(
      staleReplaySource.string(), staleReplayReference, staleReplayPlacement,
      staleReplayKey, 60000);
  });
  BOOST_CHECK_EQUAL(staleReplayRecovered.toJson(), staleReplayHandle.toJson());
  const auto staleReplayRecoveredStatus = runWithFacePump(environment, [&] {
    return selectedWriteApi.getPublishStatus(staleReplayRecovered, 8000);
  });
  BOOST_CHECK_EQUAL(staleReplayRecoveredStatus.receiptId,
                    staleReplayBeforeDisconnect.receiptId);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    metadataDatabases.at(staleReplaySeed.repoNode), staleReplaySeed.repoNode,
    staleReplaySeed.providerIdentity, staleReplayReference), 1);
  BOOST_CHECK_EQUAL(persistentReceiptRows(
    metadataDatabases.at(staleReplayReplicaTarget.repoNode),
    staleReplayReplicaTarget.repoNode, staleReplayReplicaTarget.providerIdentity,
    staleReplayReference), 0);

  std::atomic<size_t> availabilityTimeoutStatusRequestCount{0};
  std::atomic<bool> availabilityResponseSuppressed{false};
  const auto timeoutStatusService = repoService(servicePrefix, "STATUS");
  const RequestPublisher availabilityTimeoutPublisher =
    [&] (const ndn::Name& requestId, const ndn::Name&,
         const std::vector<ndn::Name>&, const ndn::Name& serviceName,
         const ndn_service_framework::RequestMessage&, size_t) {
      if (serviceName != timeoutStatusService) {
        return;
      }
      const auto ordinal = availabilityTimeoutStatusRequestCount.fetch_add(
        1, std::memory_order_acq_rel);
      if (ordinal == 0) {
        queueAuthenticatedResponseForApiTest(
          environment, availabilityProviderIndex, availabilityProvider,
          serviceName, requestId, makeCurrentLocationResponse());
      }
      else if (ordinal == 1) {
        // Preserve the authenticated LOCATION, but withhold AVAILABILITY so
        // ServiceUser takes the ordinary request-timeout path.
        availabilityResponseSuppressed.store(true, std::memory_order_release);
      }
    };
  const auto timedOutAvailability = runWithInjectedResponses(
    availabilityTimeoutPublisher, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "metadata", 5000);
  });
  BOOST_CHECK(availabilityResponseSuppressed.load(std::memory_order_acquire));
  BOOST_CHECK_EQUAL(availabilityTimeoutStatusRequestCount.load(
                      std::memory_order_acquire), 2U);
  BOOST_REQUIRE_EQUAL(timedOutAvailability.locations.size(), 1U);
  BOOST_CHECK_EQUAL(timedOutAvailability.locations[0].reachability, "REACHABLE");
  BOOST_CHECK_EQUAL(timedOutAvailability.locations[0].objectPresence, "UNKNOWN");
  BOOST_CHECK_EQUAL(timedOutAvailability.locations[0].integrity, "NOT_CHECKED");
  BOOST_CHECK_GT(timedOutAvailability.locations[0].locationVersion, 0U);

  size_t selectedProviderIndex = environment.providerCount();
  const auto selectedProvider = oneTarget.targets.front().providerIdentity;
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    if (environment.provider(index).getName() == selectedProvider) {
      selectedProviderIndex = index;
      break;
    }
  }
  BOOST_REQUIRE(selectedProviderIndex < environment.providerCount());
  environment.disconnectProviderTransportForTest(selectedProviderIndex);
  environment.disconnectProviderPeerTransportForTest();
  const std::vector<uint8_t> unavailableBytes{0x75, 0x6e, 0x61};
  const auto unavailableReference = makeReference(
    "unavailable-selected-seed", unavailableBytes, profile.userIdentity);
  const auto unavailablePath = temporary.path() / "unavailable-selected-seed.bin";
  writeFile(unavailablePath, unavailableBytes);
  BOOST_CHECK_EXCEPTION(
    runWithFacePump(environment, [&] {
      return persistent.beginPublishFile(
        unavailablePath.string(), unavailableReference, oneTarget,
        "spec192-unavailable-seed-key", 8000);
    }),
    std::exception,
    [] (const std::exception& error) {
      const std::string message = error.what();
      return message.find("repo-selected-target-stale:") != std::string::npos ||
             message.find("repo-ack-authentication-failed:") != std::string::npos ||
             message.find("repo-request-timeout:") != std::string::npos ||
             message.find("repo-request-start-failed:") != std::string::npos;
    });
  for (const auto& candidate : discovered.candidates) {
    BOOST_CHECK_EQUAL(persistentReceiptRows(
      metadataDatabases.at(candidate.repoNode), candidate.repoNode,
      candidate.providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), unavailableReference), 0);
    BOOST_CHECK(!fs::exists(committedPayloadPath(
      repoRoots.at(candidate.repoNode), unavailableReference)));
  }
  const auto offlineAvailability = runWithFacePump(environment, [&] {
    return persistent.checkAvailability(*availabilityPublished.handle,
                                        "metadata", 1500);
  });
  BOOST_REQUIRE_EQUAL(offlineAvailability.locations.size(), 1U);
  BOOST_CHECK_EQUAL(offlineAvailability.locations[0].reachability, "UNREACHABLE");
  BOOST_CHECK_EQUAL(offlineAvailability.locations[0].objectPresence, "UNKNOWN");
  BOOST_CHECK_EQUAL(offlineAvailability.locations[0].integrity, "NOT_CHECKED");
}

BOOST_AUTO_TEST_CASE(PersistentApiFetchHealthStateSerializesConcurrentCalls)
{
  TempRoot temporary;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec192/fetch-health/group";
  profile.syncPrefix = "/ndnsf/spec192/fetch-health/sync";
  profile.userIdentity = "/test/user/spec192/fetch-health";
  profile.providerIdentity = "/test/provider/spec192/fetch-health";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec192/fetch-health";
  profile.providerCount = 2;
  profile.providerCanActAsUser = true;
  const std::vector<std::string> operations{"STATUS", "FETCH_RANGE"};
  profile.serviceName = repoService(servicePrefix, operations.front());
  profile.additionalServices.push_back(repoService(servicePrefix, operations.back()));

  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  std::vector<std::shared_ptr<ndn_service_framework::ServiceUser>> publisherUsers;
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    publisherUsers.push_back(makeRepoPublisherUser(
      environment, index, servicePrefix, operations));
  }
  environment.enableProductionIngressForTest();
  environment.pumpUntilWithAttributeAuthority([&] {
    return std::all_of(publisherUsers.begin(), publisherUsers.end(), [] (const auto& user) {
      return user->isNacConsumerReadyForTest() && user->isNacProducerReadyForTest();
    });
  });

  const std::vector<uint8_t> bytes{0x73, 0x70, 0x65, 0x63, 0x31, 0x39, 0x32};
  repo::ArtifactHandle handle;
  handle.reference = makeReference("fetch-health-concurrency", bytes, profile.userIdentity);
  handle.lifecycleMode = "PERSISTENT";
  handle.seedRepoId = "/logical/spec192/fetch-health/repo-0";
  handle.writeConsistency = "ALL";
  const auto now = static_cast<uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    const auto repoNode = "/logical/spec192/fetch-health/repo-" +
                          std::to_string(index);
    const auto receiptId = "spec192-fetch-health-receipt-" +
                           std::to_string(index);
    const auto operationId = "spec192-fetch-health-operation-" +
                             std::to_string(index);
    const auto providerIdentity = environment.provider(index).getName();
    handle.commitReceiptIds.push_back(receiptId);
    handle.selectedTargets.push_back({repoNode, providerIdentity, servicePrefix});

    repo::ArtifactReplicaCommit replica;
    replica.repoNode = repoNode;
    replica.providerIdentity = providerIdentity.toUri(ndn::name::UriFormat::ALTERNATE);
    replica.receiptId = receiptId;
    replica.operationId = operationId;
    replica.reference = handle.reference;
    replica.generation = 1;
    replica.contentDigest = handle.reference.contentDigest;
    replica.persistedBytes = handle.reference.sizeBytes;
    replica.completedAtMs = now;
    replica.locationVersion = 1;
    replica.routeState = "ROUTABLE";
    replica.state = "COMMITTED";
    replica.forwardingHint = servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE);
    handle.replicaCommits.push_back(std::move(replica));
  }
  handle.validate();

  repo::PersistentRepoClientConfig config;
  config.servicePrefix = servicePrefix;
  config.ackCollectionTimeMs = 10;
  config.requestTimeoutMs = 120;
  config.fetchFailureCooldownMs = 0;
  config.maxFetchHealthEntries = 2;
  auto api = repo::ArtifactRepositoryApi::makePersistent(environment.user(), config);

  using FetchRequestPublisher = ndn_service_framework::ServiceUser::RequestPublisher;
  const auto statusService = repoService(servicePrefix, "STATUS");
  auto firstRequestStarted = std::make_shared<std::atomic<bool>>(false);
  auto firstRequestSignal = std::make_shared<std::promise<void>>();
  auto statusRequestCount = std::make_shared<std::atomic<size_t>>(0);
  const FetchRequestPublisher noResponsePublisher{
    [firstRequestStarted, firstRequestSignal, statusRequestCount, statusService]
    (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
     const ndn::Name& serviceName,
     const ndn_service_framework::RequestMessage&, size_t) {
      if (serviceName != statusService) return;
      statusRequestCount->fetch_add(1, std::memory_order_acq_rel);
      if (!firstRequestStarted->exchange(true, std::memory_order_acq_rel)) {
        firstRequestSignal->set_value();
      }
    }};
  ScopedRequestPublisher publisherGuard(environment.user(), noResponsePublisher);

  const auto fetchFailure = [&] (const std::string& path) {
    try {
      (void)api.fetchFile(handle, path, 2000);
      throw std::runtime_error("Spec192 no-response fetch unexpectedly succeeded");
    }
    catch (const repo::ArtifactFetchError& error) {
      return error.result();
    }
  };
  const auto concurrentResults = runWithFacePump(environment, [&] {
    auto firstCall = std::async(std::launch::async, [&] {
      return fetchFailure((temporary.path() / "fetch-health-first.bin").string());
    });
    auto requestStarted = firstRequestSignal->get_future();
    if (requestStarted.wait_for(1s) != std::future_status::ready) {
      throw std::runtime_error("Spec192 first health-state fetch did not issue LOCATION");
    }
    auto secondCall = std::async(std::launch::async, [&] {
      return fetchFailure((temporary.path() / "fetch-health-second.bin").string());
    });
    return std::make_pair(firstCall.get(), secondCall.get());
  });
  BOOST_REQUIRE_EQUAL(concurrentResults.first.attempts.size(), 2U);
  BOOST_REQUIRE_EQUAL(concurrentResults.second.attempts.size(), 2U);
  BOOST_CHECK_EQUAL(statusRequestCount->load(std::memory_order_acquire), 4U);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(Spec240UnifiedFacade)

BOOST_AUTO_TEST_CASE(PublishDataRejectsAMissingVerifierBeforeAnySideEffect)
{
  TempRoot temporary;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  const std::vector<std::string> operations{"STATUS", "STORE"};
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec240/facade/group";
  profile.syncPrefix = "/ndnsf/spec240/facade/sync";
  profile.userIdentity = "/test/user/spec240/facade";
  profile.providerIdentity = "/test/provider/spec240/facade";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec240/facade";
  profile.providerCount = 2;
  profile.providerCanActAsUser = true;
  profile.serviceName = repoService(servicePrefix, "STATUS");
  profile.additionalServices.push_back(repoService(servicePrefix, "STORE"));
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  auto publisher = makeRepoPublisherUser(environment, 1, servicePrefix, operations);
  const repo::RepoArtifactTarget target{
    "/logical/spec240/facade", environment.provider(1).getName().toUri(ndn::name::UriFormat::ALTERNATE),
    servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  repo::StorageCapability capability;
  capability.repoNode = target.repoNode;
  capability.repoMode = "persistent";
  capability.freeBytes = 1024 * 1024;
  auto node = std::make_shared<repo::RepoNode>(
    servicePrefix, capability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      (temporary.path() / "objects").string(), 1024 * 1024, 4096, "spec240-facade"),
    target.repoNode, target.providerIdentity, (temporary.path() / "facade.sqlite").string());
  node->registerServices(environment.provider(1), publisher, 5000, 10000);

  auto config = repo::PersistentRepoClientConfig{};
  config.servicePrefix = servicePrefix;
  config.providerScope = {ndn::Name(target.providerIdentity)};
  config.dataOnly = true;
  auto client = repo::RepoClient::makePersistent(publisher, std::move(config));

  // CA01: a missing verifier must fail closed before the source is pulled or the
  // Repo is asked to store anything.
  std::atomic<int> pulled{0};
  const auto objectName = ndn::Name(publisher->getName()).append("packet").appendSegment(0);
  repo::RepoDataPublication publication;
  repo::PacketSource source;
  source.packetNames = {objectName.toUri(ndn::name::UriFormat::ALTERNATE)};
  source.packetOffsets = {0, 8};
  source.expectedWireBytes = 8;
  source.expectedDigest = "sha256:" + std::string(64, '0');
  source.next = [&pulled](std::vector<uint8_t>& wire) {
    pulled.fetch_add(1);
    wire.assign(8, 0x5a);
    return true;
  };
  publication.packets = std::move(source);
  publication.target = {target.repoNode, target.providerIdentity, target.servicePrefix};
  publication.producerIdentity = publisher->getName().toUri();
  publication.ownerIdentity = publisher->getName().toUri();
  publication.generation = 1;
  repo::RepoOperationOptions options;
  options.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  BOOST_CHECK_EXCEPTION(client.publishData(publication, options), repo::RepoClientError,
    [] (const repo::RepoClientError& error) {
      return error.code() == "VERIFIER_REQUIRED" && error.phase() == "publishData";
    });
  BOOST_CHECK_EQUAL(pulled.load(), 0);
  BOOST_CHECK_EQUAL(node->core().list().size(), 0U);
}


BOOST_AUTO_TEST_CASE(OrdinaryPublicationPreparesAndSignsTheProducerPayload)
{
  TempRoot temporary;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  const std::vector<std::string> operations{
    "USER_STORAGE_GRANT", "USER_STORAGE_LIST", "USER_STORAGE_USAGE", "USER_STORAGE_DELETE",
    "INSERT", "MANIFEST"};
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec265/ordinary/group";
  profile.syncPrefix = "/ndnsf/spec265/ordinary/sync";
  profile.userIdentity = "/test/user/spec265/ordinary";
  profile.providerIdentity = "/test/provider/spec265/ordinary";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec265/ordinary";
  profile.providerCount = 3;
  profile.providerCanActAsUser = true;
  profile.validateSvsPackets = true;
  profile.serviceName = repoService(servicePrefix, operations.front());
  for (std::size_t i = 1; i < operations.size(); ++i)
    profile.additionalServices.push_back(repoService(servicePrefix, operations[i]));
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  auto publisher = makeRepoPublisherUser(environment, 0, servicePrefix, operations, true);
  const auto controller = profile.attributeAuthority;
  environment.user().fetchPermissionsFromController(controller);
  publisher->fetchPermissionsFromController(controller);
  const auto statusNow = static_cast<uint64_t>(std::chrono::duration_cast<
    std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  const auto controllerCertificate = environment.keyChain().getPib().getIdentity(controller)
    .getDefaultKey().getDefaultCertificate();
  for (const auto& operation : operations) {
    PolicyStatusData status;
    status.setServiceName(repoService(servicePrefix, operation));
    status.setControllerVersion(ControllerVersion{statusNow, 1});
    status.setValidity(statusNow - 1000, statusNow + 120000);
    status.setPolicyDigest("sha256:" + std::string(64, '0'));
    status.setControllerCertificate(controllerCertificate.getName());
    status.setAbePublicParametersName(environment.attributeAuthorityPublicParametersName());
    status.setAbePublicParametersDigest(environment.attributeAuthorityPublicParametersDigest());
    BOOST_REQUIRE(environment.user().installControllerStatus(status));
    BOOST_REQUIRE(publisher->installControllerStatus(status));
    for (std::size_t i = 0; i < environment.providerCount(); ++i)
      BOOST_REQUIRE(environment.provider(i).installControllerStatus(status));
  }
  environment.pumpUntilWithAttributeAuthority([] { return false; });
  BOOST_REQUIRE(environment.user().hasRequestScopedDefault());
  BOOST_REQUIRE(publisher->hasRequestScopedDefault());

  const auto producerIdentity = environment.provider(0).getName();
  const repo::RepoArtifactTarget target{"/logical/spec265/ordinary",
    environment.provider(1).getName().toUri(ndn::name::UriFormat::ALTERNATE),
    servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  repo::StorageCapability capability;
  capability.repoNode = target.repoNode;
  capability.repoMode = "persistent";
  capability.freeBytes = 4 * 1024 * 1024;
  auto node = std::make_shared<repo::RepoNode>(servicePrefix, capability,
    std::make_shared<repo::FilesystemRepoStoreBackend>(
      (temporary.path() / "objects").string(), 4 * 1024 * 1024, 1024, "ordinary-payload",
      repo::FilesystemRecoveryPolicy::KEEP_UNCONFIRMED),
    target.repoNode, target.providerIdentity, (temporary.path() / "metadata.sqlite3").string());
  node->registerServices(environment.provider(1));
  node->registerOriginalDataServing(environment.providerFace(1));
  // The Repo admits a manifest INSERT by fetching the Producer's root, pages and
  // sources itself and validating the root signature, so it needs the production
  // fetcher rather than a bare reference fetch.
  node->setManifestPacketFetcher(
    [&environment](const repo::RepoDataReference& reference,
      const ndn_service_framework::SegmentManifestScope& scope,
      std::chrono::steady_clock::time_point deadline, std::function<void()> requireCurrent) {
      auto& actor = environment.provider(1);
      const repo::detail::FaceDataReferenceFetcher fetch(
        environment.providerFace(1), 1s, 10s);
      return fetch.fetchManifest(reference, scope, deadline,
        [&actor](const auto& wire, const auto& expected, auto expires) {
          return actor.validateManifestRootUntil(wire, expected, expires);
        }, std::move(requireCurrent), repo::detail::MAX_NAMED_PACKET_COUNT);
    });
  // Without production ingress the Provider never serves the request, which is the
  // only reason an Owner grant would time out here.
  environment.enableProductionIngressForTest();
  environment.pumpUntilWithAttributeAuthority([&] {
    return node->isOriginalDataServingReady();
  });
  BOOST_REQUIRE(node->isOriginalDataServingReady());

  repo::PersistentRepoClientConfig config;
  config.servicePrefix = servicePrefix;
  config.providerScope = {ndn::Name(target.providerIdentity)};
  config.dataOnly = true;
  auto writer = repo::RepoClient::makePersistent(publisher, config);

  std::vector<std::vector<uint8_t>> chunks;
  for (std::uint8_t index = 0; index < 4; ++index)
    chunks.push_back(std::vector<uint8_t>{index, static_cast<std::uint8_t>(index + 0x40)});
  const auto objectPrefix = ndn::Name(producerIdentity).append("ordinary").append("payload");
  const auto expectedRoot =
    ndn::Name(objectPrefix).append("MANIFEST").toUri(ndn::name::UriFormat::ALTERNATE);

  const auto ownerCall = [&](auto start) {
    auto result = std::make_shared<std::promise<ResponseMessage>>();
    auto ready = result->get_future();
    environment.user().postToIo([start, result] {
      try {
        const auto requestId = start([result](const ndn::Name&) {
          result->set_exception(std::make_exception_ptr(std::runtime_error("owner-call-timeout")));
        }, [result](const ResponseMessage& response) { result->set_value(response); });
        if (requestId.empty())
          throw std::runtime_error("owner-call-not-admitted");
      }
      catch (...) { result->set_exception(std::current_exception()); }
    });
    const auto deadline = std::chrono::steady_clock::now() + 100s;
    return runWithFacePump(environment, [&] {
      if (ready.wait_until(deadline) != std::future_status::ready)
        throw std::runtime_error("owner-call-callback-deadline");
      return ready.get();
    });
  };

  // The grant authorizes the root the payload will produce. That root is a function of
  // the object prefix, so the Owner grants it before the manifest is signed.
  const repo::RepoUserStorageGrantRequest grant{1, "ordinary-payload-grant",
    producerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), expectedRoot,
    statusNow + 120000};
  const auto grantResponse = ownerCall([&](auto timeout, auto complete) {
    return repo::RepoClientCompat::requestUserStorageGrant(environment.user(), target,
      grant, 60000, std::move(timeout), std::move(complete));
  });
  BOOST_REQUIRE_MESSAGE(grantResponse.getStatus(), grantResponse.getErrorInfo());
  const auto grantPayload = grantResponse.getPayload();
  const auto granted = repo::RepoUserStorageGrantReply::fromJson(
    std::string(grantPayload.begin(), grantPayload.end()));
  BOOST_CHECK_EQUAL(granted.grant.ownerIdentity,
                    profile.userIdentity.toUri(ndn::name::UriFormat::ALTERNATE));

  std::size_t drained = 0;
  repo::RepoDataPublication publication;
  repo::ProducerObjectSource object;
  object.prefix = objectPrefix.toUri(ndn::name::UriFormat::ALTERNATE);
  object.payloadBytes = 8;
  object.nextPayload = [&](std::vector<uint8_t>& chunk) {
    if (drained == chunks.size())
      return false;
    chunk = chunks[drained++];
    return true;
  };
  publication.object = std::move(object);
  publication.target = {target.repoNode, target.providerIdentity, target.servicePrefix};
  publication.producerIdentity = producerIdentity.toUri();
  publication.ownerIdentity = granted.grant.ownerIdentity;
  publication.grantId = granted.grant.grantId;
  publication.ownerEpoch = granted.grant.ownerEpoch;
  publication.generation = 1;
  repo::RepoOperationOptions options;
  options.deadline = std::chrono::steady_clock::now() + 60s;
  // No scope, no verifier, no packet geometry: the client signs the manifest for
  // exactly the granted root and commits it.
  const auto committed = runWithFacePump(environment, [&] {
    return writer.publishData(publication, options);
  });
  BOOST_REQUIRE(committed.packetSet);
  BOOST_CHECK_EQUAL(drained, chunks.size());
  BOOST_CHECK_EQUAL(committed.packetSet->lifecycleState, "COMMITTED");
  // The commit reports the canonical alternate spelling of the same name.
  BOOST_CHECK(ndn::Name(committed.packetSet->objectName) == ndn::Name(expectedRoot));
  BOOST_CHECK_EQUAL(ndn::Name(committed.packetSet->objectName)
                      .toUri(ndn::name::UriFormat::ALTERNATE), expectedRoot);
  const auto stored = node->core().getManifest(expectedRoot);
  BOOST_CHECK_EQUAL(stored.lifecycleState, "COMMITTED");
  BOOST_CHECK_GT(stored.packetNames.size(), chunks.size());

  // A payload cannot be published under a Producer this client is not: the declared
  // Producer must still own the object prefix, so it cannot simply be swapped.
  repo::RepoDataPublication foreign = publication;
  foreign.producerIdentity = ndn::Name(producerIdentity).append("other").toUri();
  BOOST_CHECK_EXCEPTION(runWithFacePump(environment, [&] {
    return writer.publishData(foreign, options);
  }), std::invalid_argument, [](const auto& error) {
    return std::string_view(error.what()) ==
           "publishData producer does not own the object prefix";
  });
  // A Producer that does own the prefix but is not this client is refused too.
  repo::RepoDataPublication notOwner = publication;
  notOwner.producerIdentity = ndn::Name(producerIdentity).toUri();
  notOwner.object->prefix =
    ndn::Name(producerIdentity).append("ordinary").append("payload")
      .toUri(ndn::name::UriFormat::ALTERNATE);
  auto otherHandle = std::shared_ptr<ServiceUser>(&environment.user(), [](ServiceUser*) {});
  auto otherWriter = repo::RepoClient::makePersistent(otherHandle, config);
  BOOST_CHECK_EXCEPTION(runWithFacePump(environment, [&] {
    return otherWriter.publishData(notOwner, options);
  }), std::invalid_argument, [](const auto& error) {
    return std::string_view(error.what()) ==
           "publishData publishes only this client's own namespace";
  });
  // A declared size the payload does not reach is refused before any transport work.
  repo::RepoDataPublication wrongSize = publication;
  wrongSize.object->payloadBytes = 9;
  std::size_t reDrained = 0;
  wrongSize.object->nextPayload = [&](std::vector<uint8_t>& chunk) {
    if (reDrained == chunks.size())
      return false;
    chunk = chunks[reDrained++];
    return true;
  };
  const auto objectsBefore = node->core().list().size();
  BOOST_CHECK_EXCEPTION(runWithFacePump(environment, [&] {
    return writer.publishData(wrongSize, options);
  }), std::invalid_argument, [](const auto& error) {
    return std::string_view(error.what()) ==
           "publishData payload size does not match its declaration";
  });
  BOOST_CHECK_EQUAL(node->core().list().size(), objectsBefore);

  auto mixed = wrongSize;
  mixed.packets.emplace();
  reDrained = 0;
  BOOST_CHECK_EXCEPTION(runWithFacePump(environment, [&] {
    return writer.publishData(mixed, options);
  }), std::invalid_argument, [](const auto& error) {
    return std::string_view(error.what()) == "publishData requires exactly one publication source";
  });
  BOOST_CHECK_EQUAL(reDrained, 0U);

  auto cancelled = options;
  cancelled.requireCurrent = [] { throw std::runtime_error("ordinary-payload-cancelled"); };
  BOOST_CHECK_EXCEPTION(runWithFacePump(environment, [&] {
    return writer.publishData(wrongSize, cancelled);
  }), std::runtime_error, [](const auto& error) {
    return std::string_view(error.what()) == "ordinary-payload-cancelled";
  });
  BOOST_CHECK_EQUAL(reDrained, 0U);
  BOOST_CHECK_EQUAL(node->core().list().size(), objectsBefore);

  // A grant for a different root cannot authorize this payload: the client signs the
  // manifest its payload produces, and the Repo rejects a binding that names another.
  const auto otherRoot = ndn::Name(producerIdentity).append("ordinary").append("other")
    .append("MANIFEST").toUri(ndn::name::UriFormat::ALTERNATE);
  const repo::RepoUserStorageGrantRequest otherGrant{1, "ordinary-other-grant",
    producerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), otherRoot, statusNow + 120000};
  const auto otherGrantResponse = ownerCall([&](auto timeout, auto complete) {
    return repo::RepoClientCompat::requestUserStorageGrant(environment.user(), target,
      otherGrant, 60000, std::move(timeout), std::move(complete));
  });
  BOOST_REQUIRE_MESSAGE(otherGrantResponse.getStatus(), otherGrantResponse.getErrorInfo());
  const auto otherGrantPayload = otherGrantResponse.getPayload();
  const auto otherGranted = repo::RepoUserStorageGrantReply::fromJson(
    std::string(otherGrantPayload.begin(), otherGrantPayload.end()));
  std::size_t thirdDrained = 0;
  repo::RepoDataPublication mismatched = publication;
  thirdDrained = 0;
  mismatched.object->nextPayload = [&](std::vector<uint8_t>& chunk) {
    if (thirdDrained == chunks.size())
      return false;
    chunk = chunks[thirdDrained++];
    return true;
  };
  mismatched.grantId = otherGranted.grant.grantId;
  mismatched.ownerEpoch = otherGranted.grant.ownerEpoch;
  mismatched.ownerIdentity = otherGranted.grant.ownerIdentity;
  const auto objectsBeforeMismatch = node->core().list().size();
  BOOST_CHECK_THROW(runWithFacePump(environment, [&] {
    return writer.publishData(mismatched, options);
  }), std::runtime_error);
  BOOST_CHECK_EQUAL(node->core().list().size(), objectsBeforeMismatch);

  // Declaring a digest the payload does not have is refused before signing.
  std::size_t fourthDrained = 0;
  repo::RepoDataPublication wrongDigest = publication;
  wrongDigest.object->payloadDigest = "sha256:" + std::string(64, 'a');
  wrongDigest.object->nextPayload = [&](std::vector<uint8_t>& chunk) {
    if (fourthDrained == chunks.size())
      return false;
    chunk = chunks[fourthDrained++];
    return true;
  };
  BOOST_CHECK_EXCEPTION(runWithFacePump(environment, [&] {
    return writer.publishData(wrongDigest, options);
  }), std::invalid_argument, [](const auto& error) {
    return std::string_view(error.what()) ==
           "publishData payload does not match its declared digest";
  });
  BOOST_CHECK_EQUAL(node->core().list().size(), objectsBeforeMismatch);

  // An object prefix at or above the Producer identity is refused: a Producer signs
  // its own namespace and cannot claim a broader one.
  std::size_t fifthDrained = 0;
  repo::RepoDataPublication tooWide = publication;
  tooWide.object->prefix = producerIdentity.toUri(ndn::name::UriFormat::ALTERNATE);
  tooWide.object->nextPayload = [&](std::vector<uint8_t>& chunk) {
    if (fifthDrained == chunks.size())
      return false;
    chunk = chunks[fifthDrained++];
    return true;
  };
  BOOST_CHECK_EXCEPTION(runWithFacePump(environment, [&] {
    return writer.publishData(tooWide, options);
  }), std::invalid_argument, [](const auto& error) {
    return std::string_view(error.what()) ==
           "publishData producer does not own the object prefix";
  });

  const SegmentManifestScope preservedScope{
    producerIdentity, ndn::Name(producerIdentity).append("ordinary").append("preserved")};
  std::vector<ndn::Data> originals;
  for (const auto* suffix : {"meta", "weights"}) {
    ndn::Data data(ndn::Name(preservedScope.objectPrefix).append(suffix));
    data.setContent(ndn::Buffer{0x12, 0x34});
    environment.keyChain().sign(data, ndn::security::signingByIdentity(producerIdentity));
    originals.push_back(std::move(data));
  }
  auto prepared = runWithFacePump(environment, [&] {
    return publisher->preparePreservedManifestPublication(preservedScope,
      {2, 64 * 1024, 2}, originals);
  });
  const auto preservedRoot = preservedScope.rootName().toUri(ndn::name::UriFormat::ALTERNATE);
  const repo::RepoUserStorageGrantRequest preservedGrantRequest{1, "ordinary-preserved-grant",
    producerIdentity.toUri(ndn::name::UriFormat::ALTERNATE), preservedRoot,
    statusNow + 120000};
  const auto preservedGrantResponse = ownerCall([&](auto timeout, auto complete) {
    return repo::RepoClientCompat::requestUserStorageGrant(environment.user(), target,
      preservedGrantRequest, 60000, std::move(timeout), std::move(complete));
  });
  BOOST_REQUIRE_MESSAGE(preservedGrantResponse.getStatus(), preservedGrantResponse.getErrorInfo());
  const auto grantWire = preservedGrantResponse.getPayload();
  const auto preservedGrant = repo::RepoUserStorageGrantReply::fromJson(
    std::string(grantWire.begin(), grantWire.end())).grant;

  const auto request = repo::makeManifestInsertRequest(prepared, producerIdentity,
    std::string(64, 'b'), 1, {1, preservedGrant.ownerIdentity,
    preservedGrant.grantId, preservedGrant.ownerEpoch});
  const auto& manifest = *request.reference.packetSetMetadata;
  repo::RepoDataPublication indexed;
  indexed.target = publication.target;
  indexed.producerIdentity = publication.producerIdentity;
  indexed.ownerIdentity = preservedGrant.ownerIdentity;
  indexed.grantId = preservedGrant.grantId;
  indexed.ownerEpoch = preservedGrant.ownerEpoch;
  indexed.generation = 1;
  indexed.idempotencyKey = request.operationId;
  indexed.segmentManifest = std::make_shared<const SegmentManifestScope>(preservedScope);
  indexed.packets.emplace();
  indexed.packets->packetNames = manifest.packetNames;
  indexed.packets->packetOffsets = manifest.packetOffsets;
  indexed.packets->expectedWireBytes = manifest.size;
  indexed.packets->expectedDigest = "sha256:" + manifest.sha256;
  const auto indexedResult = runWithFacePump(environment, [&] {
    return writer.publishPreparedManifest(indexed, prepared, options);
  });
  BOOST_REQUIRE(indexedResult.packetSet);
  BOOST_CHECK_EQUAL(indexedResult.packetSet->lifecycleState, "COMMITTED");
  for (const auto& packet : originals) {
    const auto& wire = packet.wireEncode();
    BOOST_CHECK(node->core().getDataPacket(packet.getName().toUri()) ==
                std::vector<uint8_t>(wire.begin(), wire.end()));
  }
  // The committed object survives the negative cases and still reads back.
  const auto reread = node->core().getManifest(expectedRoot);
  BOOST_CHECK_EQUAL(reread.lifecycleState, "COMMITTED");
  BOOST_CHECK_EQUAL(reread.sha256, stored.sha256);
}

BOOST_AUTO_TEST_CASE(CloseWhileAnOperationWaitsReportsTheTruth)
{
  // CA08: close must report the drain it observed, and a close racing a live
  // operation must not free state under it. The operation runs on the fixture's
  // worker while the caller keeps pumping, which is the only supported pattern here.
  TempRoot temporary;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  const std::vector<std::string> operations{"STATUS", "STORE"};
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec240/close/group";
  profile.syncPrefix = "/ndnsf/spec240/close/sync";
  profile.userIdentity = "/test/user/spec240/close";
  profile.providerIdentity = "/test/provider/spec240/close";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec240/close";
  profile.providerCount = 2;
  profile.providerCanActAsUser = true;
  profile.serviceName = repoService(servicePrefix, "STATUS");
  profile.additionalServices.push_back(repoService(servicePrefix, "STORE"));
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  auto publisher = makeRepoPublisherUser(environment, 1, servicePrefix, operations);
  const repo::RepoArtifactTarget target{
    "/logical/spec240/close",
    environment.provider(1).getName().toUri(ndn::name::UriFormat::ALTERNATE),
    servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};

  auto config = repo::PersistentRepoClientConfig{};
  config.servicePrefix = servicePrefix;
  config.providerScope = {ndn::Name(target.providerIdentity)};
  config.dataOnly = true;
  auto client = repo::RepoClient::makePersistent(publisher, std::move(config));

  bool drained = true;
  BOOST_REQUIRE(runWithFacePump(environment, [&] {
    std::atomic<bool> started{false};
    std::thread worker([&] {
      try {
        repo::RepoDataFetch fetch;
        repo::ExactPacketSetReference commitment;
        commitment.objectName = "/test/provider/spec240/close/never/0";
        commitment.packetNames = {commitment.objectName};
        commitment.wireBytes = 64;
        fetch.packets = commitment;
        fetch.target = {target.repoNode, target.providerIdentity, target.servicePrefix};
        fetch.verifyWire =
          std::make_shared<const std::function<bool(const std::vector<std::uint8_t>&)>>(
            [] (const std::vector<std::uint8_t>&) { return true; });
        repo::RepoOperationOptions options;
        options.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        started.store(true);
        client.fetchData(fetch, options);
      }
      catch (const std::exception&) {
        // A timeout is the expected outcome for a provider that never answers.
      }
    });
    while (!started.load())
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // The operation is still waiting, so this close cannot have drained it.
    drained = client.close(std::chrono::steady_clock::now() +
                           std::chrono::milliseconds(50));
    worker.join();
    return true;
  }));
  BOOST_CHECK(!drained);

  // New work is refused instead of running on closing state.
  repo::RepoDeleteRequest deleteRequest;
  deleteRequest.targets = {repo::RepoTarget{target.repoNode, target.providerIdentity,
                                            target.servicePrefix}};
  deleteRequest.generation = "cleanup-after-close";
  repo::FileReference reference;
  reference.logicalName = "/test/provider/spec240/close/never/0";
  deleteRequest.reference = reference;
  repo::RepoOperationOptions afterOptions;
  afterOptions.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  BOOST_CHECK_THROW(client.remove(deleteRequest, afterOptions), repo::RepoClientError);
}


BOOST_AUTO_TEST_CASE(DataOnlyClientReportsMissingFileCapabilitiesAsUnsupported)
{
  // CA12: a data-only client has no file engine. Its file operations must say so
  // (UNSUPPORTED) rather than pretending the client is closed.
  TempRoot temporary;
  const ndn::Name servicePrefix(repo::RepoClient::DEFAULT_SERVICE_NAME);
  const std::vector<std::string> operations{"STATUS", "STORE"};
  BootstrapProfile profile;
  profile.groupPrefix = "/ndnsf/spec240/dataonly/group";
  profile.syncPrefix = "/ndnsf/spec240/dataonly/sync";
  profile.userIdentity = "/test/user/spec240/dataonly";
  profile.providerIdentity = "/test/provider/spec240/dataonly";
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = "/test/aa/spec240/dataonly";
  profile.providerCount = 1;
  profile.providerCanActAsUser = true;
  profile.serviceName = repoService(servicePrefix, "STATUS");
  profile.additionalServices.push_back(repoService(servicePrefix, "STORE"));
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == EnvironmentStatus::Ready);
  auto publisher = makeRepoPublisherUser(environment, 0, servicePrefix, operations);

  auto config = repo::PersistentRepoClientConfig{};
  config.servicePrefix = servicePrefix;
  config.providerScope = {environment.provider(0).getName()};
  config.dataOnly = true;
  auto client = repo::RepoClient::makePersistent(publisher, std::move(config));

  repo::RepoHandle handle;
  handle.reference = repo::FileReference{"/test/user/spec240/dataonly/object", "sha256",
                                         std::string(64, 'a'), 1, "raw-file-v1", "", "", ""};
  repo::RepoInspectionRequest inspection;
  inspection.kind = repo::RepoInspectionRequest::Kind::OBJECT;
  inspection.object = handle;
  repo::RepoOperationOptions options;
  options.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  BOOST_CHECK_EXCEPTION(client.inspect(inspection, options), repo::RepoClientError,
    [] (const repo::RepoClientError& error) {
      return error.code() == "UNSUPPORTED" && error.phase() == "inspect";
    });
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::test
