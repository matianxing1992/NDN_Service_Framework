#include "tests/fixtures/service-provider-test-access.hpp"
#include "ndnsf-distributed-repo/ArtifactRepositoryApi.hpp"
#include "ndnsf-distributed-repo/PersistentRepoServerConfig.hpp"
#include "ndnsf-distributed-repo/ArtifactTypes.hpp"
#include "ndnsf-distributed-repo/FilesystemArtifactStore.hpp"
#include "ndnsf-distributed-repo/FilesystemRepoStoreBackend.hpp"
#include "ndnsf-distributed-repo/FilesystemRepoStoreBackendTestAccess.hpp"
#include "ndnsf-distributed-repo/RepoClient.hpp"
#include "ndnsf-distributed-repo/repo-client-compat.hpp"
#include "ndnsf-distributed-repo/RepoNode.hpp"
#include "ndnsf-distributed-repo/RepoProtocol.hpp"
#include "ndnsf-distributed-repo/RepoTypes.hpp"
#include "ndnsf-distributed-repo/detail/StrictJson.hpp"
#include "tests/fixtures/fixed-keychain-trust.hpp"
#include "tests/fixtures/test-resource-paths.hpp"
#include "NDNSF-DistributedRepo/src/face-data-reference-fetcher.hpp"
#include "NDNSF-DistributedRepo/src/owned-manifest-query.hpp"
#include "NDNSF-DistributedRepo/src/owner-claim-query.hpp"

#include "ndn-service-framework/ServiceProvider.hpp"
#include "ndn-service-framework/ServiceUser.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"

#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/key-params.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/util/dummy-client-face.hpp>
#include <ndn-cxx/util/io.hpp>
#include <openssl/sha.h>
#include <sqlite3.h>

#include <boost/test/unit_test.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/executor_work_guard.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <sstream>
#include <string>
#include <utility>
#include <thread>
#include <vector>

#include <unistd.h>
#include <sys/stat.h>

namespace ndn_service_framework {



} // namespace ndn_service_framework

namespace ndn_service_framework::test {

struct ProducerPacketValidationOracle
{
  static void configure(ServiceUser& user, const std::string& schema, ndn::Face& face)
  {
    user.validator = std::make_shared<MessageValidator>(schema, std::nullopt, &face);
  }

  static std::function<std::size_t()> pending(const ServiceUser& user)
  {
    const auto control = user.validator->m_producerPacketValidationControl;
    return [control] {
      std::lock_guard<std::mutex> lock(control->mutex);
      return control->outstanding;
    };
  }

  static bool knowsCertificate(const ServiceUser& user, const ndn::Name& name)
  {
    return user.validator->getConfiguredValidatorForSegmentFetcher().isCertKnown(name);
  }
};

} // namespace ndn_service_framework::test

namespace ndnsf_distributed_repo {

struct RepoCorePacketIndexTestAccess
{
  static std::unique_lock<std::mutex>
  holdPacketReads(RepoCore& core)
  {
    return std::unique_lock<std::mutex>(core.m_packetIndexProofMutex);
  }

  static void validate(RepoCore& core, const RepoObjectManifest& manifest)
  {
    core.validateReadPacketIndex(manifest);
  }

  static std::pair<size_t, size_t> measure(const RepoCore& core)
  {
    std::lock_guard<std::mutex> lock(core.m_packetIndexProofMutex);
    return {core.m_packetIndexProofs.size(), core.m_packetIndexProofBytes};
  }
};

struct RepoNodeTestAccess
{
  static void
  write(RepoNode& node, uint64_t bytes, std::function<void()> action,
        const std::function<void()>& requireActive = {},
        std::chrono::steady_clock::time_point deadline =
          std::chrono::steady_clock::time_point::max())
  {
    node.executeStorageWrite(bytes, std::move(action), requireActive, deadline);
  }

  static uint64_t
  storageWriteBytes(RepoNode& node)
  {
    std::lock_guard<std::mutex> lock(node.m_storageWriteQueueMutex);
    return node.m_storageWriteBytes;
  }

  static RepoOperationStatus
  insertOwnedSpool(RepoNode& node, const RepoUserStorageInsertRequest& request,
                   std::size_t packetCount,
                   const std::function<std::vector<uint8_t>(std::size_t)>& readPacket,
                   const RepoCore::OriginalPacketRangeReader& readRange,
                   const std::function<void()>& requireActive,
                   const RepoUserStorageAdmission& admission = {})
  {
    return node.insertWirePacketsImpl(request.reference, packetCount, readPacket, readRange,
      request.operationId, request.generation, "/provider/a", request.storageBinding, requireActive,
      nullptr, admission);
  }

  static std::pair<std::size_t, std::size_t>
  admission(RepoNode& node)
  {
    std::lock_guard<std::mutex> lock(node.m_originalDataMutex);
    return {node.m_originalDataPeakPending, node.m_originalDataAdmissionDrops};
  }

  static std::pair<std::function<std::size_t()>, std::size_t>
  pendingBytes(const RepoNode& node)
  {
    const auto bytes = node.m_originalDataPendingBytes;
    return {[bytes] { return bytes->load(); }, node.ORIGINAL_DATA_PENDING_BYTE_LIMIT};
  }

  static std::function<std::size_t()>
  pending(const RepoNode& node)
  {
    const auto count = node.m_originalDataPending;
    return [count] { return count->load(); };
  }

  static bool
  enqueue(RepoNode& node, const ndn::Interest& interest)
  {
    return node.enqueueOriginalDataInterest(interest);
  }

  static void
  enqueueWave(RepoNode& node, const std::vector<ndn::Interest>& interests,
              std::chrono::steady_clock::time_point now)
  {
    // Make the entire wave visible to the real worker in one turn.
    std::lock_guard<std::mutex> lock(node.m_originalDataMutex);
    for (const auto& interest : interests) {
      const auto bytes = interest.wireEncode().size() + sizeof(RepoNode::OriginalDataJob) +
                         ndn::MAX_NDN_PACKET_SIZE;
      const auto deadline = now + std::chrono::milliseconds(interest.getInterestLifetime().count());
      node.m_originalDataQueue.push_back({interest, deadline, bytes});
      node.m_originalDataPending->fetch_add(1);
      node.m_originalDataPendingBytes->fetch_add(bytes);
    }
    node.m_originalDataWake.notify_one();
  }

  static std::size_t
  queued(RepoNode& node)
  {
    std::lock_guard<std::mutex> lock(node.m_originalDataMutex);
    return node.m_originalDataQueue.size();
  }
};

} // namespace ndnsf_distributed_repo

namespace ndnsf_distributed_repo::tests {

namespace {

int
rejectDirectoryFsync(int fd)
{
  struct stat metadata{};
  if (::fstat(fd, &metadata) == 0 && S_ISDIR(metadata.st_mode)) {
    errno = EIO;
    return -1;
  }
  return ::fsync(fd);
}

struct DirectoryFsyncFailureScope
{
  detail::FilesystemRepoStoreIoHooks previous =
    detail::installFilesystemRepoStoreIoHooks({rejectDirectoryFsync, nullptr, nullptr});
  ~DirectoryFsyncFailureScope() { detail::installFilesystemRepoStoreIoHooks(previous); }
};

class ManifestDirectorySyncProbe
{
public:
  explicit ManifestDirectorySyncProbe(const std::filesystem::path& directory,
                                      unsigned failures = 0)
    : m_failures(failures)
  {
    if (::stat(directory.c_str(), &m_directory) != 0 || s_active != nullptr)
      throw std::runtime_error("cannot install the manifest directory sync probe");
    s_active = this;
    m_previous = detail::installFilesystemRepoStoreIoHooks({sync, nullptr, nullptr});
  }

  ~ManifestDirectorySyncProbe()
  {
    detail::installFilesystemRepoStoreIoHooks(m_previous);
    s_active = nullptr;
  }

  unsigned count() const { return m_count; }

private:
  static int
  sync(int fd)
  {
    auto& probe = *s_active;
    struct stat actual{};
    if (::fstat(fd, &actual) == 0 && actual.st_dev == probe.m_directory.st_dev &&
        actual.st_ino == probe.m_directory.st_ino && ++probe.m_count <= probe.m_failures) {
      errno = EIO;
      return -1;
    }
    return ::fsync(fd);
  }

  inline static ManifestDirectorySyncProbe* s_active = nullptr;
  struct stat m_directory{};
  detail::FilesystemRepoStoreIoHooks m_previous;
  const unsigned m_failures;
  unsigned m_count = 0;
};

class TempRoot
{
public:
  TempRoot()
  {
    static std::atomic<uint64_t> sequence{0};
    m_path = std::filesystem::temp_directory_path() /
      ("spec192-persistent-service-" + std::to_string(getpid()) + "-" +
       std::to_string(sequence.fetch_add(1)));
    std::filesystem::create_directories(m_path);
  }

  ~TempRoot()
  {
    std::error_code error;
    std::filesystem::remove_all(m_path, error);
  }

  const std::filesystem::path&
  path() const
  {
    return m_path;
  }

private:
  std::filesystem::path m_path;
};

ndn::security::Certificate
makeRsaIdentity(ndn::security::KeyChain& keyChain, const ndn::Name& identity)
{
  auto key = keyChain.createIdentity(identity, ndn::RsaKeyParams(2048));
  return key.getDefaultKey().getDefaultCertificate();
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

ndnsf_distributed_repo::ArtifactReference
makeReference(const std::string& name, const std::vector<uint8_t>& bytes)
{
  ndnsf_distributed_repo::ArtifactReference reference;
  reference.logicalName = "/spec192/publisher-restart/model/" + name;
  reference.contentDigest = sha256(bytes);
  reference.sizeBytes = bytes.size();
  reference.rootManifestName = "/spec192/publisher-restart/manifest/" + name;
  reference.publisherIdentity = "/spec192/publisher-restart";
  reference.policyEpoch = "repo-policy-v1";
  return reference.canonicalized();
}

struct OriginalPacketSource
{
  RepoObjectManifest manifest;
  std::vector<uint8_t> wire;

  explicit OriginalPacketSource(std::size_t packetCount = 2)
  {
    ndn::KeyChain keys("pib-memory:spec221-reader", "tpm-memory:spec221-reader");
    manifest.objectName = ndn::Name("/provider/a/kv/reader").appendSegment(0)
      .toUri(ndn::name::UriFormat::CANONICAL);
    manifest.dataPrefix = ndn::Name("/provider/a/kv/reader")
      .toUri(ndn::name::UriFormat::CANONICAL);
    manifest.objectType = "original-packet-set";
    manifest.generation = 1;
    manifest.operationId = "reader-operation";
    manifest.packetOffsets = {0};
    for (std::size_t i = 0; i < packetCount; ++i) {
      ndn::Data data(ndn::Name("/provider/a/kv/reader").appendSegment(i));
      const std::vector<uint8_t> content(6000, static_cast<uint8_t>(i));
      data.setContent(ndn::span<const uint8_t>(content.data(), content.size()));
      // This fixture proves storage integrity; authentication is tested separately.
      keys.sign(data, ndn::security::signingWithSha256());
      const auto encoded = data.wireEncode();
      wire.insert(wire.end(), encoded.begin(), encoded.end());
      manifest.packetNames.push_back(data.getName().toUri(ndn::name::UriFormat::CANONICAL));
      manifest.packetOffsets.push_back(wire.size());
    }
    manifest.segmentCount = static_cast<uint32_t>(packetCount);
    manifest.size = wire.size();
    manifest.sha256 = sha256(wire);
  }

  std::vector<uint8_t>
  read(uint64_t offset, std::size_t length) const
  {
    if (offset > wire.size() || length > wire.size() - offset) {
      throw std::out_of_range("fixture range exceeds original wire");
    }
    return {wire.begin() + static_cast<std::ptrdiff_t>(offset),
            wire.begin() + static_cast<std::ptrdiff_t>(offset + length)};
  }
};

ndn_service_framework::ResponseMessage
dispatch(ndn_service_framework::ServiceProvider& provider,
         const ndn::Name& requester, const ndn::Name& service,
         const std::vector<uint8_t>& payload, const std::string& requestId)
{
  ndn_service_framework::RequestMessage request;
  ndn::Buffer buffer;
  if (!payload.empty()) buffer = ndn::Buffer(payload.data(), payload.size());
  request.setPayload(buffer, buffer.size());
  return provider.dispatchRequest(
    requester, provider.getName(), service,
    ndn::Name("/spec192/request").append(requestId), request);
}

std::string
responseString(const ndn_service_framework::ResponseMessage& response)
{
  const auto payload = response.getPayload();
  return std::string(payload.begin(), payload.end());
}

int
queryCount(const std::string& databasePath, const char* table)
{
  sqlite3* database = nullptr;
  if (sqlite3_open_v2(databasePath.c_str(), &database,
                      SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    const std::string error = database == nullptr ? "open failed" : sqlite3_errmsg(database);
    if (database != nullptr) sqlite3_close(database);
    throw std::runtime_error("Persistent service oracle database open failed: " + error);
  }
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> databaseOwner(database, sqlite3_close);
  sqlite3_stmt* statement = nullptr;
  const std::string sql = std::string("SELECT COUNT(*) FROM ") + table;
  if (sqlite3_prepare_v2(databaseOwner.get(), sql.c_str(), -1,
                         &statement, nullptr) != SQLITE_OK) {
    throw std::runtime_error("Persistent service count query could not be prepared");
  }
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statementOwner(
    statement, sqlite3_finalize);
  if (sqlite3_step(statementOwner.get()) != SQLITE_ROW) {
    throw std::runtime_error("Persistent service count query returned no row");
  }
  return sqlite3_column_int(statementOwner.get(), 0);
}

std::string
queryOperationValue(const std::string& databasePath, const char* table,
                    const char* column, const std::string& operationId)
{
  sqlite3* database = nullptr;
  if (sqlite3_open_v2(databasePath.c_str(), &database,
                      SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    const std::string error = database == nullptr ? "open failed" : sqlite3_errmsg(database);
    if (database != nullptr) sqlite3_close(database);
    throw std::runtime_error("Persistent service oracle database open failed: " + error);
  }
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> databaseOwner(database, sqlite3_close);
  const std::string sql = std::string("SELECT ") + column + " FROM " + table +
                          " WHERE operation_id=?";
  sqlite3_stmt* statement = nullptr;
  if (sqlite3_prepare_v2(databaseOwner.get(), sql.c_str(), -1,
                         &statement, nullptr) != SQLITE_OK) {
    throw std::runtime_error("Persistent service operation query could not be prepared");
  }
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statementOwner(
    statement, sqlite3_finalize);
  if (sqlite3_bind_text(statementOwner.get(), 1, operationId.c_str(), -1,
                        SQLITE_TRANSIENT) != SQLITE_OK ||
      sqlite3_step(statementOwner.get()) != SQLITE_ROW) {
    throw std::runtime_error("Persistent service operation query returned no row");
  }
  const auto* value = reinterpret_cast<const char*>(sqlite3_column_text(statementOwner.get(), 0));
  if (value == nullptr) {
    throw std::runtime_error("Persistent service operation query returned NULL");
  }
  const std::string result(value);
  return result;
}

std::vector<std::string>
repoOperations()
{
  return {
    "STORE", "STORE_RANGE", "COMMIT_RANGES", "ABORT_RANGES", "INSERT",
    "STORE_MANIFEST", "FETCH", "FETCH_RANGE", "MANIFEST", "INVENTORY",
    "CAPABILITY", "CACHE_STATUS", "STATUS", "CATALOG_STATUS",
    "CATALOG_SNAPSHOT", "CATALOG_DELTA", "CATALOG_LOOKUP", "DELETE",
  };
}

std::vector<char*>
mutableArgv(std::vector<std::string>& arguments)
{
  std::vector<char*> argv;
  argv.reserve(arguments.size());
  for (auto& argument : arguments) {
    argv.push_back(argument.data());
  }
  return argv;
}

} // namespace

BOOST_AUTO_TEST_SUITE(DistributedRepoPersistentService)

BOOST_AUTO_TEST_CASE(CatalogDeltaRequiresSnapshotAfterByteBudgetEviction)
{
  TempRoot temp;
  StorageCapability capability;
  capability.repoNode = "/repo/catalog-budget";
  capability.freeBytes = 1024 * 1024;
  const std::string object = "/repo/catalog-budget/object";
  const std::string removed = "/repo/catalog-budget/removed";
  const std::vector<uint8_t> payload{1, 2, 3};
  const std::string policyEpoch(512 * 1024, 'a');
  const auto database = (temp.path() / "catalog.sqlite3").string();
  {
    RepoCore core(capability, makeSqliteRepoStore(database));
    core.put(removed, payload);
    BOOST_REQUIRE(core.remove(removed));
    const auto early = core.catalogDelta(0);
    BOOST_REQUIRE_EQUAL(early.entries.size(), 2U);
    BOOST_CHECK_EQUAL(early.entries.back().state, "DELETED");
    BOOST_CHECK_EQUAL(early.entries.back().manifest.objectName, removed);

    for (size_t i = 0; i < 66; ++i) {
      core.put(object, payload, "object", 1, policyEpoch);
    }
    const auto requiresSnapshot = [](const std::runtime_error& error) {
      return std::string_view(error.what()) == "repo-catalog-delta-history-unavailable";
    };
    BOOST_CHECK_EXCEPTION(core.catalogDelta(early.catalogEpoch), std::runtime_error,
                          requiresSnapshot);
    const auto snapshot = core.catalogSnapshot();
    BOOST_REQUIRE_EQUAL(snapshot.entries.size(), 1U);
    BOOST_CHECK_EQUAL(snapshot.entries.front().manifest.objectName, object);
    BOOST_CHECK(snapshot.entries.front().manifest.policyEpoch == policyEpoch);
    BOOST_CHECK(core.get(object) == payload);

    BOOST_REQUIRE(core.remove(object));
    const auto delta = core.catalogDelta(snapshot.catalogEpoch);
    BOOST_REQUIRE_EQUAL(delta.entries.size(), 1U);
    BOOST_CHECK_EQUAL(delta.entries.front().state, "DELETED");
    BOOST_CHECK_EQUAL(delta.entries.front().manifest.objectName, object);
    core.put(object, payload);
  }
  RepoCore reopened(capability, makeSqliteRepoStore(database));
  BOOST_CHECK(reopened.get(object) == payload);
  BOOST_CHECK(!reopened.has(removed));
  BOOST_CHECK_EXCEPTION(reopened.catalogDelta(5), std::runtime_error, [] (const auto& error) {
    return std::string_view(error.what()) == "repo-catalog-delta-history-unavailable";
  });
  for (const auto* cursor : {"-1", "0tail", "18446744073709551616"})
    BOOST_CHECK_THROW(reopened.handleCatalogDelta(toBytes(cursor)), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PersistentModeRejectsNonPersistentAndUnknownValues)
{
  BOOST_CHECK(parseRepoServerMode("persistent") == RepoServerMode::Persistent);
  BOOST_CHECK(parseRepoServerMode("Remote") == RepoServerMode::Persistent);
  for (const auto* mode : {"", "in-app", "embedded", "local", "both", "unknown"}) {
    BOOST_CHECK_THROW(parseRepoServerMode(mode), std::invalid_argument);
  }

  TempRoot temp;
  std::vector<std::string> invalidArguments = {
    "DistributedRepoServer", "--repo-mode", "embedded",
    "--repo-node", "/repo/test",
    "--database", (temp.path() / "runtime-must-not-exist" / "repo.sqlite3").string(),
    "--group-prefix", "/repo/group",
    "--provider-identity", "/repo/provider",
    "--authority-identity", "/repo/authority",
    "--trust-schema", ndnsf::test::testFixturePath("config-trust.conf").string(),
  };
  auto argv = mutableArgv(invalidArguments);
  BOOST_CHECK_THROW(PersistentRepoServerConfig::fromArguments(
                      static_cast<int>(argv.size()), argv.data()),
                    std::invalid_argument);
  BOOST_CHECK(!std::filesystem::exists(temp.path() / "runtime-must-not-exist"));

  std::vector<std::string> unknownOptionArguments = {
    "DistributedRepoServer", "--repo-mode", "persistent",
    "--repo-node", "/repo/test",
    "--database", (temp.path() / "unknown-option-must-not-exist" / "repo.sqlite3").string(),
    "--group-prefix", "/repo/group",
    "--provider-identity", "/repo/provider",
    "--authority-identity", "/repo/authority",
    "--trust-schema", ndnsf::test::testFixturePath("config-trust.conf").string(),
    "--unexpected", "value",
  };
  argv = mutableArgv(unknownOptionArguments);
  BOOST_CHECK_THROW(PersistentRepoServerConfig::fromArguments(
                      static_cast<int>(argv.size()), argv.data()),
                    std::invalid_argument);
  BOOST_CHECK(!std::filesystem::exists(temp.path() / "unknown-option-must-not-exist"));

  std::vector<std::string> missingOptionArguments = {
    "DistributedRepoServer", "--repo-mode", "persistent",
    "--repo-node", "/repo/test",
    "--database", (temp.path() / "missing-option-must-not-exist" / "repo.sqlite3").string(),
    "--group-prefix", "/repo/group",
    "--provider-identity", "/repo/provider",
    "--authority-identity", "/repo/authority",
  };
  argv = mutableArgv(missingOptionArguments);
  BOOST_CHECK_THROW(PersistentRepoServerConfig::fromArguments(
                      static_cast<int>(argv.size()), argv.data()),
                    std::invalid_argument);
  BOOST_CHECK(!std::filesystem::exists(temp.path() / "missing-option-must-not-exist"));

  const auto malformedSchema = temp.path() / "malformed-trust-schema.conf";
  {
    std::ofstream output(malformedSchema);
    output << "this is not a valid validator configuration\n";
  }
  std::vector<std::string> malformedSchemaArguments = {
    "DistributedRepoServer", "--repo-mode", "persistent",
    "--repo-node", "/repo/test",
    "--database", (temp.path() / "malformed-schema-must-not-exist" / "repo.sqlite3").string(),
    "--group-prefix", "/repo/group",
    "--provider-identity", "/repo/provider",
    "--authority-identity", "/repo/authority",
    "--trust-schema", malformedSchema.string(),
  };
  argv = mutableArgv(malformedSchemaArguments);
  BOOST_CHECK_THROW(PersistentRepoServerConfig::fromArguments(
                      static_cast<int>(argv.size()), argv.data()),
                    std::exception);
  BOOST_CHECK(!std::filesystem::exists(temp.path() / "malformed-schema-must-not-exist"));

  PersistentRepoServerConfig config;
  config.mode = static_cast<RepoServerMode>(255);
  config.repoNode = "/repo/test";
  config.groupPrefix = ndn::Name("/repo/group");
  config.providerIdentity = ndn::Name("/repo/provider");
  config.authorityIdentity = ndn::Name("/repo/authority");
  config.databasePath = temp.path() / "must-not-be-created" / "repo.sqlite3";
  config.trustSchemaPath = ndnsf::test::testFixturePath("config-trust.conf");
  BOOST_CHECK_THROW(config.validate(), std::invalid_argument);
  BOOST_CHECK(!std::filesystem::exists(config.databasePath.parent_path()));
}

BOOST_AUTO_TEST_CASE(PersistentConfigRequiresExplicitDurableRuntimeInputs)
{
  TempRoot temp;
  PersistentRepoServerConfig config;
  BOOST_CHECK_EQUAL(config.memoryCacheBytes, 1ULL << 30);
  BOOST_CHECK_EQUAL(config.largeObjectThresholdBytes, 32ULL << 20);
  config.repoNode = "/repo/test";
  config.groupPrefix = ndn::Name("/repo/group");
  config.providerIdentity = ndn::Name("/repo/provider");
  config.authorityIdentity = ndn::Name("/repo/authority");
  config.databasePath = temp.path() / "repo.sqlite3";
  config.trustSchemaPath = ndnsf::test::testFixturePath("config-trust.conf");
  config.validate();

  config.databasePath = "relative/repo.sqlite3";
  BOOST_CHECK_THROW(config.validate(), std::invalid_argument);
  config.databasePath = temp.path() / "repo.sqlite3";
  config.trustSchemaPath = "relative/config-trust.conf";
  BOOST_CHECK_THROW(config.validate(), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PersistentOperationWorkerTimeoutsAreParsedAndBounded)
{
  TempRoot temp;
  std::vector<std::string> arguments = {
    "DistributedRepoServer", "--repo-mode", "persistent",
    "--repo-node", "/repo/test",
    "--database", (temp.path() / "repo.sqlite3").string(),
    "--group-prefix", "/repo/group",
    "--provider-identity", "/repo/provider",
    "--authority-identity", "/repo/authority",
    "--trust-schema", ndnsf::test::testFixturePath("config-trust.conf").string(),
    "--ack-collection-ms", "400",
    "--request-timeout-ms", "7000",
  };
  auto argv = mutableArgv(arguments);
  const auto parsed = PersistentRepoServerConfig::fromArguments(
    static_cast<int>(argv.size()), argv.data());
  BOOST_CHECK_EQUAL(parsed.ackCollectionTimeMs, 400);
  BOOST_CHECK_EQUAL(parsed.requestTimeoutMs, 7000);
  BOOST_CHECK_EQUAL(PersistentRepoServerConfig{}.requestTimeoutMs, 15000);
  BOOST_CHECK_EQUAL(parsed.manifestFetchWindow, 28U);
  BOOST_CHECK_EQUAL(parsed.manifestSourceWindow, 40U);
  BOOST_CHECK(parsed.reserveManifestHandler);
  BOOST_CHECK(parsed.dedicatedManifestFetchFace);
  BOOST_CHECK(parsed.memoryManifestSpool);
  auto spoolArguments = arguments;
  spoolArguments.insert(spoolArguments.end(), {"--manifest-spool", "file"});
  auto spoolArgv = mutableArgv(spoolArguments);
  BOOST_CHECK(!PersistentRepoServerConfig::fromArguments(
    static_cast<int>(spoolArgv.size()), spoolArgv.data()).memoryManifestSpool);
  spoolArguments.back() = "invalid";
  spoolArgv = mutableArgv(spoolArguments);
  BOOST_CHECK_THROW(PersistentRepoServerConfig::fromArguments(
    static_cast<int>(spoolArgv.size()), spoolArgv.data()), std::invalid_argument);
  auto fetchFaceArguments = arguments;
  fetchFaceArguments.insert(fetchFaceArguments.end(), {"--manifest-fetch-face", "shared"});
  auto fetchFaceArgv = mutableArgv(fetchFaceArguments);
  BOOST_CHECK(!PersistentRepoServerConfig::fromArguments(
    static_cast<int>(fetchFaceArgv.size()), fetchFaceArgv.data()).dedicatedManifestFetchFace);
  fetchFaceArguments.back() = "invalid";
  fetchFaceArgv = mutableArgv(fetchFaceArguments);
  BOOST_CHECK_THROW(PersistentRepoServerConfig::fromArguments(
    static_cast<int>(fetchFaceArgv.size()), fetchFaceArgv.data()), std::invalid_argument);
  auto executorArguments = arguments;
  executorArguments.insert(executorArguments.end(), {"--manifest-handler", "shared"});
  auto executorArgv = mutableArgv(executorArguments);
  BOOST_CHECK(!PersistentRepoServerConfig::fromArguments(
    static_cast<int>(executorArgv.size()), executorArgv.data()).reserveManifestHandler);
  executorArguments.back() = "invalid";
  executorArgv = mutableArgv(executorArguments);
  BOOST_CHECK_THROW(PersistentRepoServerConfig::fromArguments(
    static_cast<int>(executorArgv.size()), executorArgv.data()), std::invalid_argument);

  auto windowArguments = arguments;
  windowArguments.insert(windowArguments.end(), {"--manifest-fetch-window", "24"});
  auto windowArgv = mutableArgv(windowArguments);
  BOOST_CHECK_EQUAL(PersistentRepoServerConfig::fromArguments(
                    static_cast<int>(windowArgv.size()), windowArgv.data()).manifestFetchWindow, 24U);
  windowArguments.back() = "4097";
  windowArgv = mutableArgv(windowArguments);
  BOOST_CHECK_THROW(PersistentRepoServerConfig::fromArguments(
    static_cast<int>(windowArgv.size()), windowArgv.data()), std::invalid_argument);
  windowArguments = arguments;
  windowArguments.insert(windowArguments.end(), {"--manifest-source-window", "32"});
  windowArgv = mutableArgv(windowArguments);
  BOOST_CHECK_EQUAL(PersistentRepoServerConfig::fromArguments(
                    static_cast<int>(windowArgv.size()), windowArgv.data()).manifestSourceWindow, 32U);
  windowArguments.back() = "4097";
  windowArgv = mutableArgv(windowArguments);
  BOOST_CHECK_THROW(PersistentRepoServerConfig::fromArguments(
    static_cast<int>(windowArgv.size()), windowArgv.data()), std::invalid_argument);

  for (const auto& invalidPair : {
         std::pair<std::string, std::string>{"0", "7000"},
         std::pair<std::string, std::string>{"400", "400"},
         std::pair<std::string, std::string>{"400", "399"}}) {
    auto invalidArguments = arguments;
    invalidArguments[invalidArguments.size() - 3] = invalidPair.first;
    invalidArguments[invalidArguments.size() - 1] = invalidPair.second;
    auto invalidArgv = mutableArgv(invalidArguments);
    BOOST_CHECK_THROW(PersistentRepoServerConfig::fromArguments(
      static_cast<int>(invalidArgv.size()), invalidArgv.data()),
      std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(NetworkRegistrationCoversOperationsAndRetainsRepoLifetime)
{
  TempRoot temp;
  ndn::Face face;
  ndn::security::KeyChain keyChain("pib-memory:spec192-repo-service",
                                   "tpm-memory:spec192-repo-service");
  const auto providerCert =
    makeRsaIdentity(keyChain, ndn::Name("/spec192/provider"));
  const auto authorityCert =
    makeRsaIdentity(keyChain, ndn::Name("/spec192/authority"));

  std::weak_ptr<RepoNode> retainedRepo;
  {
    ndn_service_framework::ServiceProvider provider(
      ndn_service_framework::ServiceProvider::LocalMockTag{},
      face,
      ndn::Name("/spec192/group"),
      providerCert,
      authorityCert,
    writeFixedKeychainTrust(temp.path(), {providerCert, authorityCert}));

    StorageCapability capability;
    capability.repoNode = "/repo/test";
    capability.repoMode = "persistent";
    capability.freeBytes = 1024 * 1024;
    auto repo = std::make_shared<RepoNode>(
      ndn::Name(RepoClient::DEFAULT_SERVICE_NAME),
      capability,
      makeTieredRepoStore((temp.path() / "repo.sqlite3").string(), 4096));
    retainedRepo = repo;
    repo->registerServices(provider);
    repo.reset();

    const auto capabilityName =
      makeRepoServiceName(ndn::Name(RepoClient::DEFAULT_SERVICE_NAME), "CAPABILITY");
    provider.setAckStrategyHandler(
      capabilityName,
      [](const ndn_service_framework::RequestMessage&) {
        ndn_service_framework::ServiceProvider::AckDecision decision;
        decision.status = true;
        decision.message = "replacement-ack";
        return decision;
      });
    BOOST_CHECK(!retainedRepo.expired());
    for (const auto& operation : repoOperations()) {
      const auto serviceName =
        makeRepoServiceName(ndn::Name(RepoClient::DEFAULT_SERVICE_NAME), operation);
      ndn_service_framework::RequestMessage request;
      const auto response = provider.dispatchRequest(
        ndn::Name("/spec192/user"),
        provider.getName(),
        serviceName,
        ndn::Name("/spec192/request").append(operation),
        request);
      BOOST_CHECK_MESSAGE(
        response.getErrorInfo() != "No handler registered for " + serviceName.toUri(ndn::name::UriFormat::ALTERNATE),
        "production Repo handler was not registered for " << operation);
    }

    auto capabilityResponse = provider.dispatchRequest(
      ndn::Name("/spec192/user"), provider.getName(),
      capabilityName,
      ndn::Name("/spec192/capability"), ndn_service_framework::RequestMessage{});
    BOOST_CHECK(capabilityResponse.getStatus());
    BOOST_CHECK(capabilityResponse.getErrorInfo().empty());
    // The provider adds the invocation bindings before encoding a handler result.
    capabilityResponse.setUserToken(std::string(32, 'a'));
    capabilityResponse.setControllerVersion({1, 1});
    ndn_service_framework::ResponseMessage decoded;
    BOOST_REQUIRE(decoded.wireDecodeV3(capabilityResponse.wireEncodeV3()));
    BOOST_CHECK(decoded.getStatus());
    BOOST_CHECK_EQUAL(responseString(decoded), responseString(capabilityResponse));
    BOOST_CHECK_EQUAL(
      makeRepoServiceName(ndn::Name(RepoClient::DEFAULT_SERVICE_NAME), "STATUS").toUri(ndn::name::UriFormat::ALTERNATE),
      "/NDNSF/DistributedRepo/Object/v1/STATUS");
  }

  BOOST_CHECK(retainedRepo.expired());
}

BOOST_AUTO_TEST_CASE(TieredSqliteMetadataProbeUsesAuthoritativePayloadLengths)
{
  TempRoot temp;
  StorageCapability capability;
  capability.repoNode = "/repo/sqlite-metadata-probe";
  capability.repoMode = "persistent";
  capability.freeBytes = 1024 * 1024;
  const auto databasePath = (temp.path() / "repo.sqlite3").string();
  RepoNode node(ndn::Name(RepoClient::DEFAULT_SERVICE_NAME), capability,
    makeTieredRepoStore(databasePath, 4096),
    capability.repoNode);

  const std::string objectName = "/artifact/spec192/sqlite-metadata-probe";
  const std::vector<uint8_t> payload{0x51, 0x52, 0x53, 0x54, 0x55};
  node.put(objectName, payload, "artifact-v2-bytes", 1, "policy-v1");
  auto probe = node.core().probeObjectMetadata(objectName);
  BOOST_REQUIRE(probe.manifestPresent);
  BOOST_CHECK_EQUAL(probe.manifest.objectName, objectName);
  BOOST_CHECK(probe.payloadMetadataAvailable);
  BOOST_CHECK(probe.payloadPresent);
  BOOST_CHECK(probe.payloadRepresentationValid);
  BOOST_CHECK_EQUAL(probe.payloadSize, payload.size());

  const auto executeObjectUpdate = [&] (const char* sql) {
    sqlite3* rawDatabase = nullptr;
    BOOST_REQUIRE_EQUAL(sqlite3_open_v2(databasePath.c_str(), &rawDatabase,
      SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(
      rawDatabase, sqlite3_close);
    sqlite3_stmt* rawStatement = nullptr;
    BOOST_REQUIRE_EQUAL(sqlite3_prepare_v2(database.get(), sql, -1,
      &rawStatement, nullptr), SQLITE_OK);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(
      rawStatement, sqlite3_finalize);
    BOOST_REQUIRE_EQUAL(sqlite3_bind_text(statement.get(), 1, objectName.c_str(),
      -1, SQLITE_TRANSIENT), SQLITE_OK);
    BOOST_REQUIRE_EQUAL(sqlite3_step(statement.get()), SQLITE_DONE);
    BOOST_CHECK_EQUAL(sqlite3_changes(database.get()), 1);
  };
  executeObjectUpdate(
    "UPDATE objects SET payload_size=payload_size-1 WHERE object_name=?");
  probe = node.core().probeObjectMetadata(objectName);
  BOOST_CHECK(probe.payloadMetadataAvailable);
  BOOST_CHECK(probe.payloadPresent);
  BOOST_CHECK(!probe.payloadRepresentationValid);
  BOOST_CHECK_EQUAL(probe.payloadSize, payload.size());

  executeObjectUpdate(
    "UPDATE objects SET payload=CAST(payload AS TEXT),payload_size=5 WHERE object_name=?");
  probe = node.core().probeObjectMetadata(objectName);
  BOOST_CHECK(probe.payloadMetadataAvailable);
  BOOST_CHECK(probe.payloadPresent);
  BOOST_CHECK(!probe.payloadRepresentationValid);
  BOOST_CHECK_EQUAL(probe.payloadSize, payload.size());

  executeObjectUpdate(
    "UPDATE objects SET payload=CAST(substr(payload,1,2) AS BLOB),payload_size=2 WHERE object_name=?");
  probe = node.core().probeObjectMetadata(objectName);
  BOOST_CHECK(probe.payloadMetadataAvailable);
  BOOST_CHECK(probe.payloadPresent);
  BOOST_CHECK(probe.payloadRepresentationValid);
  BOOST_CHECK_EQUAL(probe.payloadSize, 2U);

  BOOST_REQUIRE(node.core().remove(objectName));
  probe = node.core().probeObjectMetadata(objectName);
  BOOST_CHECK(!probe.manifestPresent);
  BOOST_CHECK(!probe.payloadMetadataAvailable);
}

BOOST_AUTO_TEST_CASE(AcceptedPublishRecoversFromSeedReceiptAfterOwnerRestart)
{
  using namespace std::chrono_literals;
  TempRoot temp;
  ndn::Face face;
  ndn::security::KeyChain keyChain("pib-memory:spec192-publish-restart",
                                   "tpm-memory:spec192-publish-restart");
  const auto providerName = ndn::Name("/spec192/provider-restart");
  const auto callerName = ndn::Name("/spec192/publisher-restart");
  const auto providerCert = makeRsaIdentity(keyChain, providerName);
  const auto authorityCert = makeRsaIdentity(
    keyChain, ndn::Name("/spec192/authority-restart"));
  const ndn::Name servicePrefix(RepoClient::DEFAULT_SERVICE_NAME);
  const std::string repoNode = "/logical/restart-seed";
  const auto database = (temp.path() / "artifact-v2.sqlite").string();
  const auto objectRoot = temp.path() / "objects";
  const std::vector<uint8_t> bytes{0x53, 0x70, 0x65, 0x63, 0x31, 0x39, 0x32};
  const auto reference = makeReference("restart-receipt", bytes);
  const RepoArtifactTarget seed{
    repoNode, providerName.toUri(ndn::name::UriFormat::ALTERNATE), servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  const RepoArtifactTarget other{
    "/logical/restart-replica", "/spec192/provider-replica",
    servicePrefix.toUri(ndn::name::UriFormat::ALTERNATE)};
  const std::string key = "spec192-restart-idempotency-key";
  PublishOperationIntent intent;
  intent.idempotencyKeyDigest = digestPublishIdempotencyKey(key);
  intent.reference = reference;
  intent.generation = 1;
  intent.seed = seed;
  intent.consistency = "ONE";
  intent.targets = {seed, other};
  intent.requestDigest = makePublishRequestDigest(
    reference, 1, seed, intent.consistency, intent.targets);
  const auto operationId = makePublishOperationId(
    callerName.toUri(ndn::name::UriFormat::ALTERNATE), seed, intent.idempotencyKeyDigest);
  const auto storeService = makeRepoServiceName(servicePrefix, "STORE");
  const auto statusService = makeRepoServiceName(servicePrefix, "STATUS");
  ndnsf_distributed_repo::RepoArtifactCommitReceipt seedReceiptBeforeRestart;
  {
    ndn_service_framework::ServiceProvider provider(
      ndn_service_framework::ServiceProvider::LocalMockTag{}, face,
      ndn::Name("/spec192/group-restart"), providerCert, authorityCert,
    writeFixedKeychainTrust(temp.path(), {providerCert, authorityCert}));
    StorageCapability capability;
    capability.repoNode = repoNode;
    capability.repoMode = "persistent";
    capability.freeBytes = 1024 * 1024;
    auto node = std::make_shared<RepoNode>(
      servicePrefix, capability,
      std::make_shared<FilesystemRepoStoreBackend>(
        objectRoot.string(), 4096, 1024, "spec192-restart-seed"),
      repoNode, providerName.toUri(ndn::name::UriFormat::ALTERNATE), database);
    node->registerServices(provider);

    const auto intentJson = intent.toJson();
    std::vector<uint8_t> intentWire(intentJson.begin(), intentJson.end());
    const auto foreign = dispatch(provider, ndn::Name("/spec192/foreign-publisher"),
                                  storeService, intentWire, "foreign-publish-intent");
    BOOST_CHECK(!foreign.getStatus());
    BOOST_CHECK_NE(foreign.getErrorInfo().find("repo-publish-producer-mismatch"),
                   std::string::npos);
    BOOST_CHECK_EQUAL(queryCount(database, "artifact_publish_operations"), 0);
    auto response = dispatch(provider, callerName, storeService, intentWire,
                             "publish-intent");
    BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
    BOOST_CHECK_EQUAL(responseString(response), operationId);

    ArtifactStoreRequest store;
    store.operationId = operationId;
    store.generation = 1;
    store.reference = reference;
    store.bytes = bytes;

    auto mismatchedSeedStore = store;
    mismatchedSeedStore.generation = 2;
    response = dispatch(provider, callerName, storeService,
                        mismatchedSeedStore.toWire(), "seed-store-wrong-generation");
    BOOST_CHECK(!response.getStatus());
    BOOST_CHECK(!node->core().has(artifactStorageObjectName(reference)));
    BOOST_CHECK_EQUAL(queryCount(database, "artifact_persistent_receipts"), 0);

    response = dispatch(provider, callerName, storeService, store.toWire(),
                        "seed-store");
    BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
    seedReceiptBeforeRestart =
      RepoArtifactCommitReceipt::fromJson(responseString(response));
    BOOST_CHECK_EQUAL(seedReceiptBeforeRestart.operationId, operationId);

    const PublishOperationStatusRequest query{1, operationId};
    const auto queryJson = query.toJson();
    response = dispatch(provider, callerName, statusService,
      std::vector<uint8_t>(queryJson.begin(), queryJson.end()), "accepted-status");
    BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
    const auto accepted = PublishOperationStatus::fromJson(responseString(response));
    BOOST_CHECK_EQUAL(accepted.state, "ACCEPTED");
    const auto seedProgress = std::find_if(
      accepted.targets.begin(), accepted.targets.end(), [&seed] (const auto& target) {
        return target.target == seed;
      });
    BOOST_REQUIRE(seedProgress != accepted.targets.end());
    BOOST_REQUIRE(seedProgress->receipt);
    BOOST_CHECK_EQUAL(seedProgress->receipt->receiptId,
                      seedReceiptBeforeRestart.receiptId);
    BOOST_CHECK(accepted.receiptId.empty());
  }

  {
    auto publisherUser = std::make_shared<ndn_service_framework::ServiceUser>(
      ndn_service_framework::ServiceUser::LocalMockTag{}, face,
      ndn::Name("/spec192/group-restart"), providerCert, authorityCert,
    writeFixedKeychainTrust(temp.path(), {providerCert, authorityCert}));
    publisherUser->useSigningKeyChainForSigningOnlyForTest(keyChain);
    ndn_service_framework::ServiceProvider provider(
      ndn_service_framework::ServiceProvider::LocalMockTag{}, face,
      ndn::Name("/spec192/group-restart"), providerCert, authorityCert,
    writeFixedKeychainTrust(temp.path(), {providerCert, authorityCert}));
    StorageCapability capability;
    capability.repoNode = repoNode;
    capability.repoMode = "persistent";
    capability.freeBytes = 1024 * 1024;
    auto node = std::make_shared<RepoNode>(
      servicePrefix, capability,
      std::make_shared<FilesystemRepoStoreBackend>(
        objectRoot.string(), 4096, 1024, "spec192-restart-seed"),
      repoNode, providerName.toUri(ndn::name::UriFormat::ALTERNATE), database);
    node->registerServices(provider, publisherUser, 100, 1000);

    const PublishOperationStatusRequest query{1, operationId};
    const auto queryJson = query.toJson();
    const auto queryWire = std::vector<uint8_t>(queryJson.begin(), queryJson.end());
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    PublishOperationStatus recovered;
    for (;;) {
      const auto response = dispatch(provider, callerName, statusService,
                                     queryWire, "recovered-status");
      BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
      recovered = PublishOperationStatus::fromJson(responseString(response));
      if (recovered.state == "COMMITTED" || recovered.state == "PARTIAL" ||
          recovered.state == "FAILED") {
        break;
      }
      BOOST_REQUIRE(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(5ms);
    }
    BOOST_CHECK_EQUAL(recovered.state, "COMMITTED");
    BOOST_REQUIRE(!recovered.receiptId.empty());
    const auto recoveredSeed = std::find_if(
      recovered.targets.begin(), recovered.targets.end(), [&seed] (const auto& target) {
        return target.target == seed;
      });
    BOOST_REQUIRE(recoveredSeed != recovered.targets.end());
    BOOST_REQUIRE(recoveredSeed->receipt);
    BOOST_CHECK_EQUAL(recoveredSeed->receipt->receiptId,
                      seedReceiptBeforeRestart.receiptId);
    const auto skippedReplica = std::find_if(
      recovered.targets.begin(), recovered.targets.end(), [&other] (const auto& target) {
        return target.target == other;
      });
    BOOST_REQUIRE(skippedReplica != recovered.targets.end());
    BOOST_CHECK_EQUAL(skippedReplica->state, "NOT_ATTEMPTED");

    const auto aggregateJson = queryOperationValue(
      database, "artifact_publish_receipts", "receipt_json", operationId);
    const auto aggregate = ArtifactCommitReceipt::fromJson(aggregateJson);
    BOOST_CHECK_EQUAL(aggregate.operationId, operationId);
    BOOST_CHECK_EQUAL(aggregate.receiptId, recovered.receiptId);
    BOOST_CHECK_EQUAL(aggregate.state, "COMMITTED");
    BOOST_CHECK_EQUAL(queryCount(database, "artifact_persistent_receipts"), 1);
    BOOST_CHECK_EQUAL(queryCount(database, "artifact_publish_receipts"), 1);
    BOOST_CHECK_EQUAL(queryOperationValue(
      database, "artifact_publish_operations", "idempotency_key_digest", operationId),
      intent.idempotencyKeyDigest);
    const auto persistedIntent = queryOperationValue(
      database, "artifact_publish_operations", "intent_json", operationId);
    BOOST_CHECK_EQUAL(persistedIntent.find(key), std::string::npos);
    BOOST_CHECK_EQUAL(node->core().getManifest(
      artifactStorageObjectName(reference)).operationId, operationId);

    const auto unauthorized = dispatch(provider, ndn::Name("/spec192/other-user"),
      statusService, queryWire, "unauthorized-status");
    BOOST_CHECK(!unauthorized.getStatus());
    std::this_thread::sleep_for(10ms);
    const auto repeated = dispatch(provider, callerName, statusService,
      queryWire, "repeated-terminal-status");
    BOOST_REQUIRE_MESSAGE(repeated.getStatus(), repeated.getErrorInfo());
    BOOST_CHECK_EQUAL(responseString(repeated), recovered.toJson());
    BOOST_CHECK_EQUAL(queryOperationValue(
      database, "artifact_publish_receipts", "receipt_json", operationId),
      aggregateJson);
  }
}

BOOST_AUTO_TEST_CASE(NetworkRegistrationRejectsStackOwnedRepoBeforePublishingHandlers)
{
  TempRoot temp;
  ndn::Face face;
  ndn::security::KeyChain keyChain("pib-memory:spec192-repo-stack",
                                   "tpm-memory:spec192-repo-stack");
  const auto providerCert =
    makeRsaIdentity(keyChain, ndn::Name("/spec192/provider-stack"));
  const auto authorityCert =
    makeRsaIdentity(keyChain, ndn::Name("/spec192/authority-stack"));
  ndn_service_framework::ServiceProvider provider(
    ndn_service_framework::ServiceProvider::LocalMockTag{},
    face,
    ndn::Name("/spec192/group"),
    providerCert,
    authorityCert,
    writeFixedKeychainTrust(temp.path(), {providerCert, authorityCert}));

  StorageCapability capability;
  capability.repoNode = "/repo/stack";
  capability.repoMode = "persistent";
  RepoNode repo(ndn::Name("/NDNSF/DistributedRepo"), capability,
                makeTieredRepoStore((temp.path() / "stack.sqlite3").string(), 4096));
  BOOST_CHECK_THROW(repo.registerServices(provider), std::logic_error);

  const auto missing = provider.dispatchRequest(
    ndn::Name("/spec192/user"), provider.getName(),
    makeRepoServiceName(ndn::Name("/NDNSF/DistributedRepo"), "CAPABILITY"),
    ndn::Name("/spec192/stack"), ndn_service_framework::RequestMessage{});
  BOOST_CHECK_EQUAL(missing.getErrorInfo(),
                    "No handler registered for " +
                    makeRepoServiceName(ndn::Name("/NDNSF/DistributedRepo"), "CAPABILITY").toUri());
}

BOOST_AUTO_TEST_CASE(ArtifactAndCoreLogicalRepoIdsMustMatch)
{
  TempRoot temp;
  StorageCapability capability;
  capability.repoNode = "/repo/core-identity";
  capability.freeBytes = 4096;
  BOOST_CHECK_EXCEPTION(
    RepoNode(ndn::Name(RepoClient::DEFAULT_SERVICE_NAME), capability,
             makeTieredRepoStore((temp.path() / "identity.sqlite3").string(), 4096),
             "/repo/artifact-identity", "/provider/identity"),
    std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()).find(
        "repo-artifact-identity-mismatch:") == 0;
    });
}

BOOST_AUTO_TEST_CASE(FilesystemVectorReadRejectsCorruptCommittedPayload)
{
  TempRoot temporary;
  FilesystemRepoStoreBackend store(
    (temporary.path() / "objects").string(), 4096, 1024,
    "spec193-o05-vector-integrity");
  const std::vector<uint8_t> source{0x10, 0x20, 0x30, 0x40, 0x50};
  const auto manifest = RepoClientCompat::makeManifest(
    "/spec193/o05/vector", "application/octet-stream", source, 1, {}, "");
  store.put(manifest, source);
  BOOST_CHECK(store.get(manifest.objectName).payload == source);

  const auto payloadPath = temporary.path() / "objects" / "payloads" / "sha256" /
                           manifest.sha256.substr(0, 2) / manifest.sha256;
  auto altered = source;
  altered.front() ^= 0x01;
  {
    std::ofstream output(payloadPath, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(altered.data()), altered.size());
    BOOST_REQUIRE(output.good());
  }
  BOOST_CHECK_EXCEPTION(store.get(manifest.objectName), std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()).find("repo-file-vector-payload-corrupt") !=
             std::string::npos;
    });
  {
    std::ofstream output(payloadPath, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(source.data()), source.size());
    BOOST_REQUIRE(output.good());
  }
  BOOST_CHECK(store.get(manifest.objectName).payload == source);
}

BOOST_AUTO_TEST_CASE(OwnedUserStageAbortRequiresFullIdentityAndRestoresCapacity)
{
  TempRoot temp;
  const auto root = temp.path() / "objects";
  auto backend = std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4096, 1024, "owned-abort");
  StorageCapability capability; capability.repoNode = "/repo/owned-abort"; capability.freeBytes = 4096;
  RepoCore core(capability, backend);
  const std::vector<uint8_t> bytes{1, 2, 3};
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/owned-stage"; manifest.sha256 = sha256(bytes);
  manifest.size = bytes.size(); manifest.generation = 1; manifest.operationId = "owned-stage";
  core.putRange(manifest, {0, 2}, {1, 2});
  const auto stage = root / "staging" / (manifest.sha256 + ".1.part");
  BOOST_REQUIRE(std::filesystem::exists(stage));
  BOOST_REQUIRE(std::filesystem::exists(stage.string() + ".ranges"));
  auto changed = manifest; changed.operationId = "other-operation";
  BOOST_CHECK(!core.abortUserStorageRangesIfOwned(changed));
  BOOST_CHECK(!backend->abortUserStorageRangesIfOwned(changed));
  changed = manifest; changed.generation = 0;
  BOOST_CHECK(!core.abortUserStorageRangesIfOwned(changed));
  changed = manifest; changed.policyEpoch = "other-policy";
  BOOST_CHECK(!core.abortUserStorageRangesIfOwned(changed));
  BOOST_CHECK(std::filesystem::exists(stage));
  BOOST_CHECK(core.abortUserStorageRangesIfOwned(manifest));
  BOOST_CHECK(!std::filesystem::exists(stage));
  BOOST_CHECK(!std::filesystem::exists(stage.string() + ".ranges"));
  BOOST_CHECK(!std::filesystem::exists(stage.string() + ".finalize-intent"));
  BOOST_CHECK(!core.abortUserStorageRangesIfOwned(manifest));
  const std::vector<uint8_t> full(4096, 8);
  auto capacity = manifest; capacity.objectName = "/producer/full-capacity";
  capacity.operationId = "full-capacity"; capacity.sha256 = sha256(full); capacity.size = full.size();
  BOOST_CHECK_NO_THROW(core.putRange(capacity, {0, 0}, {}));
  BOOST_CHECK(core.abortUserStorageRangesIfOwned(capacity));
  BOOST_CHECK_EQUAL(backend->size(), 0U);
}

BOOST_AUTO_TEST_CASE(OwnedUserStageAbortPreservesSameDigestAliasesAcrossGenerations)
{
  for (const uint64_t generation : {1U, 2U}) {
    TempRoot temp;
    const auto root = temp.path() / "objects";
    auto backend = std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4096, 1024, "alias-abort");
    StorageCapability capability; capability.repoNode = "/repo/alias-abort"; capability.freeBytes = 4096;
    RepoCore core(capability, backend);
    const std::vector<uint8_t> bytes{1, 2, 3};
    RepoObjectManifest manifest;
    manifest.objectName = "/producer/stage-a"; manifest.sha256 = sha256(bytes);
    manifest.size = bytes.size(); manifest.generation = 1; manifest.operationId = "stage-a";
    auto alias = manifest; alias.objectName = "/producer/stage-b";
    alias.operationId = "stage-b"; alias.generation = generation;
    core.putRange(manifest, {0, 2}, {1, 2}); core.putRange(alias, {0, 2}, {1, 2});
    const auto stageA = root / "staging" / (manifest.sha256 + ".1.part");
    const auto stageB = root / "staging" / (manifest.sha256 + "." + std::to_string(generation) + ".part");
    BOOST_REQUIRE(std::filesystem::exists(stageA)); BOOST_REQUIRE(std::filesystem::exists(stageB));
    BOOST_CHECK(!core.abortUserStorageRangesIfOwned(manifest));
    BOOST_CHECK(!core.abortUserStorageRangesIfOwned(alias));
    BOOST_CHECK(!backend->abortUserStorageRangesIfOwned(manifest));
    BOOST_CHECK(!backend->abortUserStorageRangesIfOwned(alias));
    BOOST_CHECK(std::filesystem::exists(stageA)); BOOST_CHECK(std::filesystem::exists(stageB));
  }
}

BOOST_AUTO_TEST_CASE(OwnedUserStageAbortRefusesUnknownAndLinkedStagingBeforeDeletion)
{
  TempRoot temp;
  const auto root = temp.path() / "objects";
  auto backend = std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4096, 1024, "guarded-abort");
  StorageCapability capability; capability.repoNode = "/repo/guarded-abort"; capability.freeBytes = 4096;
  RepoCore core(capability, backend);
  const std::vector<uint8_t> bytes{1, 2, 3};
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/guarded-stage"; manifest.sha256 = sha256(bytes);
  manifest.size = bytes.size(); manifest.generation = 1; manifest.operationId = "guarded-stage";
  core.putRange(manifest, {0, 2}, {1, 2});
  const auto stage = root / "staging" / (manifest.sha256 + ".1.part");
  const auto unknown = root / "staging" / (manifest.sha256 + ".99.part");
  { std::ofstream output(unknown); output << "unresolved"; BOOST_REQUIRE(output.good()); }
  BOOST_CHECK(!core.abortUserStorageRangesIfOwned(manifest));
  BOOST_CHECK(std::filesystem::exists(stage)); BOOST_CHECK_EQUAL(std::filesystem::file_size(unknown), 10U);
  std::filesystem::remove(unknown); // Fixture resolves this unrelated unknown holder explicitly.
  const std::filesystem::path ranges = stage.string() + ".ranges";
  const auto saved = temp.path() / "external-ranges";
  BOOST_REQUIRE(std::filesystem::exists(ranges));
  const auto savedSize = std::filesystem::file_size(ranges);
  std::filesystem::rename(ranges, saved); std::filesystem::create_symlink(saved, ranges);
  BOOST_CHECK(!core.abortUserStorageRangesIfOwned(manifest));
  BOOST_CHECK(std::filesystem::exists(stage)); BOOST_CHECK(std::filesystem::is_symlink(ranges));
  BOOST_CHECK_EQUAL(std::filesystem::file_size(saved), savedSize);
  std::filesystem::remove(ranges); std::filesystem::rename(saved, ranges);
  const auto savedDirectory = temp.path() / "saved-staging";
  std::filesystem::rename(root / "staging", savedDirectory);
  std::filesystem::create_directory_symlink(savedDirectory, root / "staging");
  BOOST_CHECK_THROW(core.abortUserStorageRangesIfOwned(manifest), std::runtime_error);
  BOOST_CHECK(std::filesystem::exists(savedDirectory / stage.filename()));
  BOOST_CHECK(std::filesystem::exists(savedDirectory / ranges.filename()));
  std::filesystem::remove(root / "staging"); std::filesystem::rename(savedDirectory, root / "staging");
  BOOST_CHECK(core.abortUserStorageRangesIfOwned(manifest));
  BOOST_CHECK(!std::filesystem::exists(stage)); BOOST_CHECK(!std::filesystem::exists(ranges));
}

BOOST_AUTO_TEST_CASE(OwnedUserStageAbortRequiresOwnershipForOrphansAndRefusesUnsupportedStores)
{
  TempRoot temp;
  const auto root = temp.path() / "objects";
  auto backend = std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4096, 1024, "orphan-abort");
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/orphan-stage"; manifest.sha256 = sha256({1, 2, 3});
  manifest.size = 3; manifest.generation = 1; manifest.operationId = "orphan-stage";
  BOOST_CHECK(backend->abortUserStorageRangesIfOwned(manifest)); // Proven absent; no reservation invented.
  const auto stage = root / "staging" / (manifest.sha256 + ".1.part");
  { std::ofstream output(stage); output << "unresolved"; BOOST_REQUIRE(output.good()); }
  BOOST_CHECK(!backend->abortUserStorageRangesIfOwned(manifest));
  BOOST_CHECK_EQUAL(std::filesystem::file_size(stage), 10U);
  auto missing = manifest; missing.operationId.clear();
  BOOST_CHECK(!backend->abortUserStorageRangesIfOwned(missing));
  missing = manifest; missing.generation = 0;
  BOOST_CHECK(!backend->abortUserStorageRangesIfOwned(missing));
  BOOST_CHECK(!makeSqliteRepoStore((temp.path() / "objects.sqlite3").string())->abortUserStorageRangesIfOwned(manifest));
  BOOST_CHECK(std::filesystem::exists(stage));
}

BOOST_AUTO_TEST_CASE(FailedRollbackProtectsPriorOrphanAndRequiresVerifiedSharing)
{
  TempRoot temp;
  const auto root = temp.path() / "objects";
  auto backend = std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4096, 1024, "failed-rollback");
  const std::vector<uint8_t> bytes{1, 2, 3, 4};
  const ArtifactReference reference{"/artifact/prior-orphan", "sha256", sha256(bytes), bytes.size(),
    "artifact-manifest-v2", "/producer/manifest/prior-orphan", "/producer", "epoch"};
  FilesystemArtifactPayloadStore payload(root.string(), 4096);
  payload.begin(reference, 1);
  payload.writeRange(reference, 1, {0, bytes.size()}, bytes);
  payload.markVerified(reference, 1, {0, bytes.size()});
  payload.flush(reference, 1);
  payload.finalize(reference, 1);
  StorageCapability capability; capability.repoNode = "/repo/failed-rollback"; capability.freeBytes = 4096;
  RepoCore core(capability, backend);
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/failed-orphan-user"; manifest.sha256 = sha256(bytes);
  manifest.size = bytes.size(); manifest.generation = 1; manifest.operationId = "failed-orphan-user";
  core.putRange(manifest, {0, bytes.size()}, bytes);
  BOOST_CHECK(!core.abortFailedRangesIfOwned(manifest));
  BOOST_CHECK_EQUAL(core.reapExpiredRangeReservations(std::chrono::steady_clock::duration::zero()), 0U);
  BOOST_CHECK(payload.readRange(reference, 1, {0, bytes.size()}) == bytes);
  auto peer = manifest; peer.objectName = "/producer/peer"; peer.operationId = "peer";
  backend->put(peer, bytes); // Actual durable reference; no invented sharing claim.
  const auto uncertain = root / "manifests" / "unknown.json";
  { std::ofstream output(uncertain); output << "unresolved"; BOOST_REQUIRE(output.good()); }
  BOOST_CHECK(!core.abortFailedRangesIfOwned(manifest));
  BOOST_CHECK(backend->get(peer.objectName).payload == bytes);
  std::filesystem::remove(uncertain); // Fixture explicitly resolves its malformed row.
  const auto good = backend->getManifest(peer.objectName).toJson();
  const auto peerPath = root / "manifests" /
    (sha256(std::vector<uint8_t>(peer.objectName.begin(), peer.objectName.end())) + ".json");
  auto wrongRootSize = peer; wrongRootSize.size = 999;
  auto metadataRoot = peer; metadataRoot.objectType = "ndn-segmented-data"; metadataRoot.segmentCount = 2;
  const std::vector<std::string> invalid{
    good.substr(0, good.size() - 1),
    "{\"objectName\":\"" + peer.objectName + "\"," + good.substr(1),
    "{\"shadow\":{\"size\":4}," + wrongRootSize.toJson().substr(1),
    "{\"shadow\":{\"objectType\":\"object\",\"segmentCount\":1}," + metadataRoot.toJson().substr(1)};
  for (const auto& bad : invalid) {
    { std::ofstream output(peerPath); output << bad; BOOST_REQUIRE(output.good()); }
    BOOST_CHECK(!core.abortFailedRangesIfOwned(manifest));
    BOOST_CHECK(payload.readRange(reference, 1, {0, bytes.size()}) == bytes);
    { std::ofstream output(peerPath); output << good; BOOST_REQUIRE(output.good()); }
  }
  BOOST_CHECK(core.abortFailedRangesIfOwned(manifest));
  BOOST_CHECK(core.abortFailedRangesIfOwned(manifest)); // Confirmed absence is idempotent.
  BOOST_CHECK(!backend->abortFailedRangesIfOwned(peer)); // Matching committed transaction is not rollback.
  BOOST_CHECK(!makeSqliteRepoStore((temp.path() / "unsupported.sqlite3").string())->abortFailedRangesIfOwned(manifest));
  BOOST_CHECK(backend->get(peer.objectName).payload == bytes);
}

BOOST_AUTO_TEST_CASE(FailedRollbackUsesTieredAuthorityWithoutDeletingOlderCommit)
{
  TempRoot temp;
  auto authority = std::make_shared<FilesystemRepoStoreBackend>((temp.path() / "objects").string(), 4096, 1024, "tiered-failed-rollback");
  auto tiered = makeTieredRepoStore(authority, 4096, "file", 1024);
  const std::vector<uint8_t> oldBytes{1, 2, 3};
  RepoObjectManifest old;
  old.objectName = "/producer/tiered-failed-stage"; old.sha256 = sha256(oldBytes);
  old.size = oldBytes.size(); old.generation = 1; old.operationId = "committed";
  authority->put(old, oldBytes);
  StorageCapability capability; capability.repoNode = "/repo/tiered-failed-rollback"; capability.freeBytes = 4096;
  RepoCore core(capability, tiered);
  const std::vector<uint8_t> next{4, 5, 6};
  auto replacement = old; replacement.sha256 = sha256(next);
  replacement.generation = 2; replacement.operationId = "replacement";
  core.putRange(replacement, {0, 2}, {4, 5});
  BOOST_CHECK(tiered->get(old.objectName).payload == oldBytes);
  BOOST_CHECK_EQUAL(tiered->cacheStatus().entryCount, 1U);
  auto wrong = replacement; wrong.operationId = "other";
  BOOST_CHECK(!tiered->abortFailedRangesIfOwned(wrong));
  BOOST_CHECK_EQUAL(tiered->cacheStatus().entryCount, 1U);
  BOOST_CHECK(core.abortFailedRangesIfOwned(replacement));
  BOOST_CHECK_EQUAL(tiered->cacheStatus().entryCount, 0U);
  BOOST_CHECK(authority->get(old.objectName).payload == oldBytes);
}

BOOST_AUTO_TEST_CASE(OwnedUserStageAbortUsesTieredAuthorityAndInvalidatesOnlyAfterSuccess)
{
  TempRoot temp;
  const auto root = temp.path() / "objects";
  auto authority = std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4096, 1024, "tiered-abort");
  auto tiered = makeTieredRepoStore(authority, 4096, "file", 1024);
  const std::vector<uint8_t> oldBytes{1, 2, 3};
  RepoObjectManifest old;
  old.objectName = "/producer/tiered-stage"; old.sha256 = sha256(oldBytes);
  old.size = oldBytes.size(); old.generation = 1; old.operationId = "committed";
  authority->put(old, oldBytes);
  StorageCapability capability; capability.repoNode = "/repo/tiered-abort"; capability.freeBytes = 4096;
  RepoCore core(capability, tiered);
  const std::vector<uint8_t> bytes{4, 5, 6};
  auto manifest = old; manifest.sha256 = sha256(bytes); manifest.generation = 2; manifest.operationId = "replacement";
  core.putRange(manifest, {0, 2}, {4, 5});
  BOOST_CHECK(tiered->get(old.objectName).payload == oldBytes);
  BOOST_CHECK_EQUAL(tiered->cacheStatus().entryCount, 1U);
  auto wrong = manifest; wrong.operationId = "other";
  BOOST_CHECK(!tiered->abortUserStorageRangesIfOwned(wrong));
  BOOST_CHECK_EQUAL(tiered->cacheStatus().entryCount, 1U);
  BOOST_CHECK(core.abortUserStorageRangesIfOwned(manifest));
  BOOST_CHECK_EQUAL(tiered->cacheStatus().entryCount, 0U);
  BOOST_CHECK_EQUAL(authority->getManifest(old.objectName).operationId, "committed");
  BOOST_CHECK(tiered->get(old.objectName).payload == oldBytes);
  BOOST_CHECK(!std::filesystem::exists(root / "staging" / (manifest.sha256 + ".2.part")));
}

BOOST_AUTO_TEST_CASE(FencedUserRemovalRejectsDriftAndPreservesSharedOrUnknownStaging)
{
  TempRoot temp;
  const auto root = temp.path() / "objects";
  auto backend = std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4096, 1024, "fenced-removal");
  const std::vector<uint8_t> bytes{1, 2, 3};
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/fenced"; manifest.sha256 = sha256(bytes);
  manifest.size = bytes.size(); manifest.generation = 1; manifest.operationId = "put";
  backend->put(manifest, bytes);
  const RepoUserStorageObject expected{manifest.objectName, manifest.sha256, 1, bytes.size(), manifest.toJson().size()};
  StorageCapability capability; capability.repoNode = "/repo/fenced"; capability.freeBytes = 4096;
  RepoCore core(capability, backend);
  for (int field = 0; field < 4; ++field) {
    auto wrong = expected;
    if (field == 0) ++wrong.generation;
    if (field == 1) ++wrong.manifestBytes;
    if (field == 2) ++wrong.payloadWireBytes;
    if (field == 3) wrong.wireSha256 = std::string(64, 'a');
    BOOST_CHECK(!core.removeUserStorageObject(wrong));
    BOOST_CHECK(core.get(manifest.objectName) == bytes);
  }
  auto alias = manifest; alias.objectName = "/producer/staged-alias";
  alias.generation = 2; alias.operationId = "stage";
  const auto payload = root / "payloads" / "sha256" / manifest.sha256.substr(0, 2) / manifest.sha256;
  const auto retained = temp.path() / "retained-payload";
  // Establish real partial staging while the committed digest is temporarily
  // absent; restore it before the cleanup action. Normal dedup would skip staging.
  std::filesystem::rename(payload, retained);
  core.putRange(alias, {0, 1}, {bytes[0]});
  std::filesystem::rename(retained, payload);
  const auto stage = root / "staging" / (manifest.sha256 + ".2.part");
  BOOST_REQUIRE(std::filesystem::exists(stage));
  BOOST_CHECK(!core.removeUserStorageObject(expected));
  BOOST_CHECK(core.get(manifest.objectName) == bytes);
  BOOST_CHECK(std::filesystem::exists(stage));
  core.abortRanges(alias.objectName);
  alias.generation = 3;
  std::filesystem::rename(payload, retained);
  backend->putRange(alias, {0, 1}, {bytes[0]}); // No Core reservation: backend check must protect this alias.
  std::filesystem::rename(retained, payload);
  BOOST_CHECK(!core.removeUserStorageObject(expected));
  BOOST_CHECK(core.get(manifest.objectName) == bytes);
  backend->abortRanges(alias.objectName);
  const auto unknown = root / "staging" / (manifest.sha256 + ".7.part.ranges");
  { std::ofstream output(unknown); output << "unresolved"; BOOST_REQUIRE(output.good()); }
  BOOST_CHECK(!core.removeUserStorageObject(expected));
  BOOST_CHECK(std::filesystem::exists(unknown));
  BOOST_CHECK(core.get(manifest.objectName) == bytes);
  std::filesystem::remove(unknown); // Explicit fixture settlement, not claimed owner cleanup.
  const std::vector<uint8_t> otherBytes{9, 9, 9};
  auto unrelated = alias; unrelated.objectName = "/producer/unrelated-stage";
  unrelated.sha256 = sha256(otherBytes);
  backend->putRange(unrelated, {0, 1}, {otherBytes[0]});
  const auto otherStage = root / "staging" / (unrelated.sha256 + ".3.part");
  BOOST_REQUIRE(std::filesystem::exists(otherStage));
  BOOST_CHECK(core.removeUserStorageObject(expected));
  BOOST_CHECK(std::filesystem::exists(otherStage));
  BOOST_CHECK(core.removeUserStorageObject(expected));
  BOOST_CHECK_THROW(core.getManifest(manifest.objectName), std::out_of_range);
  BOOST_CHECK(!backend->RepoStoreBackend::canRemoveUserStorageObject(expected));
}

BOOST_AUTO_TEST_CASE(FencedUserRemovalRetainsUntrackedStagingAfterBackendReopen)
{
  TempRoot temp;
  const auto root = temp.path() / "objects";
  const std::vector<uint8_t> bytes{1, 7};
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/reopened-removal"; manifest.sha256 = sha256(bytes);
  manifest.size = bytes.size(); manifest.generation = 1; manifest.operationId = "put";
  auto alias = manifest; alias.objectName = "/producer/reopened-alias"; alias.generation = 2;
  const auto stage = root / "staging" / (manifest.sha256 + ".2.part");
  {
    FilesystemRepoStoreBackend initial(root.string(), 4096, 1024, "fenced-initial");
    initial.putRange(alias, {0, 1}, {bytes[0]});
    initial.put(manifest, bytes);
    BOOST_REQUIRE(std::filesystem::exists(stage));
  }
  // Healthy-catalog startup deliberately reclaims staging. An uncertain sidecar
  // takes the existing conservative recovery branch, leaving an untracked stage.
  const auto uncertain = root / "manifests" / "uncertain.json";
  { std::ofstream output(uncertain); output << "invalid"; BOOST_REQUIRE(output.good()); }
  auto backend = std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4096, 1024, "fenced-reopened");
  std::filesystem::remove(uncertain); // Explicit fixture catalog repair; staging is still unresolved.
  StorageCapability capability; capability.repoNode = "/repo/fenced"; capability.freeBytes = 4096;
  RepoCore core(capability, backend);
  const RepoUserStorageObject expected{manifest.objectName, manifest.sha256, 1, bytes.size(), manifest.toJson().size()};
  BOOST_REQUIRE(std::filesystem::exists(stage));
  BOOST_CHECK(!core.removeUserStorageObject(expected));
  BOOST_CHECK(std::filesystem::exists(stage));
  BOOST_CHECK(core.get(manifest.objectName) == bytes);
  for (const auto& suffix : {"", ".ranges", ".finalize-intent"})
    std::filesystem::remove(stage.string() + suffix); // Fixture's explicit physical settlement only.
  BOOST_CHECK(core.removeUserStorageObject(expected));
  BOOST_CHECK_THROW(core.getManifest(manifest.objectName), std::out_of_range);
}

BOOST_AUTO_TEST_CASE(RecoveryUncertainManifestPreservesOrphanPayloadAndStaging)
{
  const std::vector<uint8_t> bytes{2, 5};
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/recovery-uncertain"; manifest.sha256 = sha256(bytes);
  manifest.size = bytes.size(); manifest.generation = 1; manifest.operationId = "put";
  const std::vector<std::string> invalid{"invalid", "{}", manifest.toJson(),
    "{\"objectName\":\"/producer/a\",\"objectName\":\"/producer/b\"}"};
  for (const auto& wire : invalid) {
    TempRoot temp;
    const auto root = temp.path() / "objects";
    auto alias = manifest; alias.objectName = "/producer/partial-alias"; alias.generation = 2;
    const auto stage = root / "staging" / (manifest.sha256 + ".2.part");
    const auto payload = root / "payloads" / "sha256" / manifest.sha256.substr(0, 2) / manifest.sha256;
    {
      FilesystemRepoStoreBackend initial(root.string(), 4096, 1024, "uncertain-initial");
      initial.putRange(alias, {0, 1}, {bytes[0]});
      initial.put(manifest, bytes);
      BOOST_REQUIRE(std::filesystem::exists(stage));
      std::vector<std::filesystem::path> paths;
      for (const auto& entry : std::filesystem::directory_iterator(root / "manifests"))
        paths.push_back(entry.path());
      BOOST_REQUIRE_EQUAL(paths.size(), 1U);
      std::filesystem::remove(paths.front()); // Actual committed orphan, no manifest ownership proof.
      std::ofstream output(root / "manifests" / "uncertain.json"); output << wire;
      BOOST_REQUIRE(output.good());
    }
    FilesystemRepoStoreBackend reopened(root.string(), 4096, 1024, "uncertain-reopened");
    BOOST_CHECK(std::filesystem::exists(stage));
    BOOST_REQUIRE(std::filesystem::exists(payload));
    BOOST_CHECK_EQUAL(std::filesystem::file_size(payload), bytes.size());
    std::ifstream input(payload, std::ios::binary);
    const std::vector<uint8_t> retained{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    BOOST_CHECK(retained == bytes);
    BOOST_CHECK(std::filesystem::exists(root / "manifests" / "uncertain.json"));
  }
}

BOOST_AUTO_TEST_CASE(FencedUserRemovalRequiresRetryAfterAmbiguousDirectorySync)
{
  TempRoot temp;
  auto backend = std::make_shared<FilesystemRepoStoreBackend>((temp.path() / "objects").string(), 4096, 1024, "fenced-sync");
  const std::vector<uint8_t> bytes{5};
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/fenced-sync"; manifest.sha256 = sha256(bytes);
  manifest.size = bytes.size(); manifest.generation = 1; manifest.operationId = "put";
  backend->put(manifest, bytes);
  const RepoUserStorageObject expected{manifest.objectName, manifest.sha256, 1, 1, manifest.toJson().size()};
  StorageCapability capability; capability.repoNode = "/repo/fenced"; capability.freeBytes = 4096;
  RepoCore core(capability, backend);
  {
    DirectoryFsyncFailureScope faults;
    BOOST_CHECK_THROW(core.removeUserStorageObject(expected), std::runtime_error);
  }
  BOOST_CHECK(core.removeUserStorageObject(expected));
  const auto published = detail::parseJson(toString(core.handleCapability()), 1024 * 1024);
  const auto& values = detail::requireObject(published);
  BOOST_CHECK_EQUAL(detail::member(values, "usedBytes", detail::JsonValue::Kind::Unsigned).number, backend->usedBytes());
  BOOST_CHECK_EQUAL(detail::member(values, "usedBytes", detail::JsonValue::Kind::Unsigned).number, 0U);
  BOOST_CHECK_EQUAL(detail::member(values, "freeBytes", detail::JsonValue::Kind::Unsigned).number, 4096U);
  BOOST_CHECK(core.removeUserStorageObject(expected));
  BOOST_CHECK_THROW(core.getManifest(manifest.objectName), std::out_of_range);
}

BOOST_AUTO_TEST_CASE(FencedUserRemovalRejectsLinkedDirectoriesBeforeErase)
{
  TempRoot temp;
  const auto root = temp.path() / "objects";
  auto backend = std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4096, 1024, "fenced-links");
  const std::vector<uint8_t> bytes{6};
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/fenced-links"; manifest.sha256 = sha256(bytes);
  manifest.size = 1; manifest.generation = 1; manifest.operationId = "put";
  backend->put(manifest, bytes);
  const RepoUserStorageObject expected{manifest.objectName, manifest.sha256, 1, 1, manifest.toJson().size()};
  StorageCapability capability; capability.repoNode = "/repo/fenced"; capability.freeBytes = 4096;
  RepoCore core(capability, backend);
  const auto external = temp.path() / "external";
  std::filesystem::create_directory(external);
  { std::ofstream output(external / manifest.sha256); output << "untouched"; BOOST_REQUIRE(output.good()); }
  const std::vector<std::filesystem::path> paths{root / "data-receipts", root / "staging",
    root / "payloads" / "sha256" / manifest.sha256.substr(0, 2)};
  for (const auto& path : paths) {
    const auto backup = temp.path() / "directory-backup";
    std::filesystem::rename(path, backup);
    std::filesystem::create_directory_symlink(external, path);
    BOOST_CHECK_THROW(core.removeUserStorageObject(expected), std::runtime_error);
    BOOST_CHECK_EQUAL(backend->getManifest(manifest.objectName).sha256, manifest.sha256);
    std::ifstream input(external / manifest.sha256); std::string content; input >> content;
    BOOST_CHECK_EQUAL(content, "untouched");
    std::filesystem::remove(path);
    std::filesystem::rename(backup, path);
    BOOST_CHECK(core.get(manifest.objectName) == bytes);
  }
  BOOST_CHECK(core.removeUserStorageObject(expected));
}

BOOST_AUTO_TEST_CASE(FencedUserRemovalUsesSqliteTieredAuthorityAndPreservesOtherRows)
{
  TempRoot temp;
  auto authority = makeSqliteRepoStore((temp.path() / "objects.sqlite3").string());
  const std::vector<uint8_t> bytes{3};
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/sqlite-fenced"; manifest.sha256 = sha256(bytes);
  manifest.size = 1; manifest.generation = 1;
  auto alias = manifest; alias.objectName = "/producer/sqlite-alias";
  authority->put(manifest, bytes); authority->put(alias, bytes);
  auto tiered = makeTieredRepoStore(authority, 4096, "sqlite", 1024);
  BOOST_CHECK(tiered->get(manifest.objectName).payload == bytes);
  StorageCapability capability; capability.repoNode = "/repo/fenced"; capability.freeBytes = 4096;
  RepoCore core(capability, tiered);
  const RepoUserStorageObject expected{manifest.objectName, manifest.sha256, 1, 1, manifest.toJson().size()};
  BOOST_CHECK(core.removeUserStorageObject(expected));
  BOOST_CHECK(core.removeUserStorageObject(expected));
  BOOST_CHECK(tiered->get(alias.objectName).payload == bytes);
  BOOST_CHECK_THROW(tiered->get(manifest.objectName), std::out_of_range);
  BOOST_CHECK_EQUAL(tiered->cacheStatus().entryCount, 1U);
}

BOOST_AUTO_TEST_CASE(UserRemovalConfirmationRejectsAmbiguousCoreDeletionUntilDurableRetry)
{
  TempRoot temp;
  const std::vector<uint8_t> bytes{1, 2, 3, 4};
  auto backend = std::make_shared<FilesystemRepoStoreBackend>((temp.path() / "objects").string(), 4096, 1024, "removal");
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/removal"; manifest.sha256 = sha256(bytes);
  manifest.size = bytes.size(); manifest.generation = 1; manifest.operationId = "remove";
  backend->put(manifest, bytes);
  const RepoUserStorageObject expected{manifest.objectName, manifest.sha256, 1,
    bytes.size(), manifest.toJson().size()};
  StorageCapability capability; capability.repoNode = "/repo/removal"; capability.freeBytes = 4096;
  RepoCore core(capability, backend);
  const auto payload = temp.path() / "objects" / "payloads" / "sha256" /
    manifest.sha256.substr(0, 2) / manifest.sha256;
  BOOST_CHECK(!core.confirmUserStorageRemoval(expected));
  {
    DirectoryFsyncFailureScope faults;
    BOOST_CHECK(core.remove(manifest.objectName)); // Legacy visibility success is not durability.
    BOOST_CHECK_THROW(core.confirmUserStorageRemoval(expected), std::runtime_error);
    BOOST_CHECK(std::filesystem::exists(payload));
  }
  BOOST_CHECK(core.confirmUserStorageRemoval(expected));
  BOOST_CHECK(!std::filesystem::exists(payload));
  BOOST_CHECK(core.confirmUserStorageRemoval(expected));
  BOOST_CHECK_THROW(backend->getManifest(manifest.objectName), std::out_of_range);
}

BOOST_AUTO_TEST_CASE(UserRemovalConfirmationKeepsSharedDigestAndCleansEmptyOrphan)
{
  TempRoot temp;
  FilesystemRepoStoreBackend backend((temp.path() / "objects").string(), 4096, 1024, "shared-removal");
  const std::vector<uint8_t> bytes{5, 6, 7};
  RepoObjectManifest first;
  first.objectName = "/producer/first"; first.sha256 = sha256(bytes);
  first.size = bytes.size(); first.generation = 1;
  auto second = first; second.objectName = "/producer/second";
  backend.put(first, bytes); backend.put(second, bytes);
  BOOST_REQUIRE(backend.erase(first.objectName));
  BOOST_CHECK(backend.confirmUserStorageRemoval({first.objectName, first.sha256, 1, bytes.size(), first.toJson().size()}));
  BOOST_CHECK(backend.get(second.objectName).payload == bytes);
  const auto shared = temp.path() / "objects" / "payloads" / "sha256" /
    first.sha256.substr(0, 2) / first.sha256;
  BOOST_CHECK(std::filesystem::exists(shared));
  BOOST_REQUIRE(backend.erase(second.objectName));
  BOOST_CHECK(backend.confirmUserStorageRemoval({second.objectName, second.sha256, 1, bytes.size(), second.toJson().size()}));
  BOOST_CHECK(!std::filesystem::exists(shared));
  RepoObjectManifest empty;
  empty.objectName = "/producer/empty"; empty.sha256 = sha256({}); empty.generation = 1;
  backend.put(empty, {});
  const auto emptyPayload = temp.path() / "objects" / "payloads" / "sha256" /
    empty.sha256.substr(0, 2) / empty.sha256;
  BOOST_REQUIRE(std::filesystem::exists(emptyPayload));
  BOOST_REQUIRE(backend.erase(empty.objectName));
  BOOST_CHECK(std::filesystem::exists(emptyPayload)); // Legacy erase leaves this zero-byte orphan.
  BOOST_CHECK(backend.confirmUserStorageRemoval({empty.objectName, empty.sha256, 1, 0, empty.toJson().size()}));
  BOOST_CHECK(!std::filesystem::exists(emptyPayload));
}

BOOST_AUTO_TEST_CASE(UserRemovalConfirmationProtectsActiveAliasStaging)
{
  TempRoot temp;
  FilesystemRepoStoreBackend backend((temp.path() / "objects").string(), 4096, 1024, "staged-removal");
  const std::vector<uint8_t> bytes{9};
  RepoObjectManifest other;
  other.objectName = "/producer/other-stage"; other.sha256 = sha256(bytes);
  other.size = bytes.size(); other.generation = 2;
  backend.putRange(other, {0, 1}, bytes);
  const RepoUserStorageObject removed{"/producer/deleted", other.sha256, 2, 1, 1};
  const auto stage = temp.path() / "objects" / "staging" / (other.sha256 + ".2.part");
  BOOST_REQUIRE(std::filesystem::exists(stage));
  BOOST_CHECK(!backend.confirmUserStorageRemoval(removed));
  BOOST_CHECK(std::filesystem::exists(stage));
  backend.abortRanges(other.objectName);
  BOOST_CHECK(backend.confirmUserStorageRemoval(removed));
  BOOST_CHECK(!std::filesystem::exists(stage));
  auto invalid = removed; invalid.generation = 0;
  BOOST_CHECK_THROW(backend.confirmUserStorageRemoval(invalid), std::invalid_argument);
  BOOST_CHECK(!backend.RepoStoreBackend::confirmUserStorageRemoval(removed));
}

BOOST_AUTO_TEST_CASE(UserRemovalConfirmationRejectsLinkedDirectoriesBeforeCleanup)
{
  TempRoot temp;
  const auto root = temp.path() / "objects";
  FilesystemRepoStoreBackend backend(root.string(), 4096, 1024, "linked-removal");
  const std::string digest = sha256({1});
  const RepoUserStorageObject removed{"/producer/deleted", digest, 2, 1, 1};
  const auto external = temp.path() / "external";
  std::filesystem::create_directory(external);
  const std::vector<std::string> names{digest, digest + ".2.part",
    digest + ".2.part.ranges", digest + ".2.part.finalize-intent"};
  for (const auto& name : names) {
    std::ofstream output(external / name, std::ios::binary);
    output << "untouched";
    BOOST_REQUIRE(output.good());
  }
  const std::vector<std::filesystem::path> paths{
    root / "payloads" / "sha256" / digest.substr(0, 2), root / "staging",
    root / "payloads" / "sha256", root / "payloads", root / "manifests"};
  for (const auto& path : paths) {
    const auto backup = temp.path() / "directory-backup";
    const bool existed = std::filesystem::exists(path);
    if (existed) std::filesystem::rename(path, backup);
    std::filesystem::create_directory_symlink(external, path);
    BOOST_CHECK_THROW(backend.confirmUserStorageRemoval(removed), std::runtime_error);
    for (const auto& name : names) {
      std::ifstream input(external / name, std::ios::binary);
      std::string content;
      input >> content;
      BOOST_CHECK_EQUAL(content, "untouched");
    }
    std::filesystem::remove(path);
    if (existed) std::filesystem::rename(backup, path);
  }
  BOOST_CHECK(backend.confirmUserStorageRemoval(removed));
}

BOOST_AUTO_TEST_CASE(SqliteRemovalConfirmationRequiresCompleteCheckpointAndTieredInvalidation)
{
  TempRoot temp;
  const auto databasePath = (temp.path() / "objects.sqlite3").string();
  auto authority = makeSqliteRepoStore(databasePath);
  const std::vector<uint8_t> bytes{1, 4, 9};
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/sqlite-remove"; manifest.sha256 = sha256(bytes);
  manifest.size = bytes.size(); manifest.generation = 1;
  authority->put(manifest, bytes);
  const RepoUserStorageObject expected{manifest.objectName, manifest.sha256, 1,
    bytes.size(), manifest.toJson().size()};
  BOOST_CHECK(!authority->confirmUserStorageRemoval(expected));
  sqlite3* raw = nullptr;
  BOOST_REQUIRE_EQUAL(sqlite3_open_v2(databasePath.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> reader(raw, sqlite3_close);
  BOOST_REQUIRE_EQUAL(sqlite3_exec(reader.get(), "BEGIN; SELECT COUNT(*) FROM objects;", nullptr, nullptr, nullptr), SQLITE_OK);
  auto tiered = makeTieredRepoStore(authority, 4096, "sqlite", 1024);
  BOOST_CHECK(tiered->get(manifest.objectName).payload == bytes);
  BOOST_REQUIRE_EQUAL(tiered->cacheStatus().entryCount, 1U);
  BOOST_REQUIRE(authority->erase(manifest.objectName));
  BOOST_CHECK(!tiered->confirmUserStorageRemoval(expected));
  BOOST_REQUIRE_EQUAL(sqlite3_exec(reader.get(), "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);
  BOOST_CHECK(tiered->confirmUserStorageRemoval(expected));
  BOOST_CHECK_EQUAL(tiered->cacheStatus().entryCount, 0U);
  BOOST_CHECK_THROW(tiered->get(manifest.objectName), std::out_of_range);
  BOOST_CHECK(tiered->confirmUserStorageRemoval(expected));
  reader.reset(); tiered.reset(); authority.reset();
  const auto restarted = makeSqliteRepoStore(databasePath);
  BOOST_CHECK(!restarted->has(manifest.objectName));
}

BOOST_AUTO_TEST_CASE(DirectRemovalConfirmationRetainsRestartUnknownStages)
{
  for (const auto generation : {1U, 2U}) {
    TempRoot temporary;
    const auto root = temporary.path() / "objects";
    const auto digest = sha256({1, 2, 3});
    const auto stage = root / "staging" /
      (digest + "." + std::to_string(generation) + ".part");
    const std::vector<std::filesystem::path> files{
      stage, stage.string() + ".ranges", stage.string() + ".finalize-intent"};
    {
      FilesystemRepoStoreBackend initial(root.string(), 4096, 1024, "unknown-confirm");
      for (const auto& file : files) {
        std::ofstream output(file);
        output << "unresolved";
        BOOST_REQUIRE(output.good());
      }
      std::ofstream uncertain(root / "manifests" / "unknown.json");
      uncertain << "unresolved";
      BOOST_REQUIRE(uncertain.good());
    }
    auto backend = std::make_shared<FilesystemRepoStoreBackend>(
      root.string(), 4096, 1024, "unknown-confirm");
    // Resolve the unrelated fixture row; recovered stages still have no owner.
    std::filesystem::remove(root / "manifests" / "unknown.json");
    StorageCapability capability;
    capability.repoNode = "/repo/unknown-confirm";
    capability.freeBytes = 4096;
    RepoCore core(capability, backend);
    const RepoUserStorageObject expected{"/producer/removed", digest, 1, 3, 0};
    BOOST_CHECK(!backend->confirmUserStorageRemoval(expected));
    BOOST_CHECK(!core.confirmUserStorageRemoval(expected));
    for (const auto& file : files) {
      std::ifstream input(file);
      const std::string bytes{std::istreambuf_iterator<char>(input), {}};
      BOOST_CHECK_EQUAL(bytes, "unresolved");
    }
  }
}

BOOST_AUTO_TEST_CASE(DirectConfirmationPreservesOtherGenerationAndCoreReservations)
{
  TempRoot temporary;
  const auto root = temporary.path() / "objects";
  auto backend = std::make_shared<FilesystemRepoStoreBackend>(
    root.string(), 4096, 1024, "active-confirm");
  const std::vector<uint8_t> bytes{1, 2, 3};
  const auto digest = sha256(bytes);
  const ArtifactReference reference{"/artifact/orphan", "sha256", digest, bytes.size(),
    "artifact-manifest-v2", "/producer/manifest/orphan", "/producer", "epoch"};
  FilesystemArtifactPayloadStore payload(root.string(), 4096);
  payload.begin(reference, 1);
  payload.writeRange(reference, 1, {0, bytes.size()}, bytes);
  payload.markVerified(reference, 1, {0, bytes.size()});
  payload.flush(reference, 1);
  RepoObjectManifest alias;
  alias.objectName = "/producer/alias";
  alias.sha256 = digest;
  alias.size = bytes.size();
  alias.generation = 2;
  alias.operationId = "alias";
  backend->putRange(alias, {0, 2}, {1, 2});
  const auto aliasStage = root / "staging" / (digest + ".2.part");
  BOOST_REQUIRE(std::filesystem::exists(aliasStage));
  BOOST_REQUIRE(std::filesystem::exists(aliasStage.string() + ".ranges"));
  payload.finalize(reference, 1);
  StorageCapability capability;
  capability.repoNode = "/repo/active-confirm";
  capability.freeBytes = 4096;
  RepoCore core(capability, backend);
  const RepoUserStorageObject expected{"/producer/removed", digest, 1, bytes.size(), 0};
  BOOST_CHECK(!backend->confirmUserStorageRemoval(expected));
  BOOST_CHECK(!core.confirmUserStorageRemoval(expected));
  BOOST_CHECK(payload.readRange(reference, 1, {0, bytes.size()}) == bytes);
  BOOST_REQUIRE(backend->abortUserStorageRangesIfOwned(alias));
  core.putRange(alias, {0, 2}, {1, 2});
  backend->abortRanges(alias.objectName); // Physical abort alone does not retire Core ownership.
  BOOST_REQUIRE(!std::filesystem::exists(aliasStage));
  BOOST_REQUIRE(backend->canRemoveUserStorageObject(expected));
  BOOST_CHECK(!core.confirmUserStorageRemoval(expected));
  BOOST_CHECK(payload.readRange(reference, 1, {0, bytes.size()}) == bytes);
  BOOST_CHECK(core.abortUserStorageRangesIfOwned(alias));
  BOOST_CHECK(core.confirmUserStorageRemoval(expected));
  BOOST_CHECK(!std::filesystem::exists(payload.committedPath(reference)));
}

BOOST_AUTO_TEST_CASE(CheckedManifestParserKeepsSignedParentAndUnsignedOwnershipSeparate)
{
  for (const auto& wire : {std::string("-1"), std::string("-9223372036854775808")}) {
    const auto value = detail::parseJson(wire, 4096);
    BOOST_CHECK(value.kind == detail::JsonValue::Kind::Signed);
    BOOST_CHECK_EQUAL(detail::renderJson(value), wire);
  }
  const auto maximum = detail::parseJson("18446744073709551615", 4096);
  BOOST_CHECK(maximum.kind == detail::JsonValue::Kind::Unsigned);
  BOOST_CHECK_EQUAL(maximum.number, std::numeric_limits<uint64_t>::max());
  for (const auto& wire : {"-9223372036854775809", "-", "--1", "-01", "-1.5", "-1e2"}) {
    BOOST_CHECK_THROW(detail::parseJson(wire, 4096), std::invalid_argument);
  }
  BOOST_CHECK_THROW(RepoUserStorageBinding::fromJson(
    "{\"schemaVersion\":1,\"ownerIdentity\":\"/owner\",\"grantId\":\"g\",\"ownerEpoch\":-1}"),
    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(OwnerMetadataMeasurementUsesActualFileBytes)
{
  TempRoot temporary;
  const auto root = temporary.path() / "objects";
  FilesystemRepoStoreBackend backend(root.string(), 4096, 1024, "measurement");
  const std::vector<uint8_t> bytes{1, 2, 3};
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/measured";
  manifest.sha256 = sha256(bytes);
  manifest.size = bytes.size();
  manifest.generation = 1;
  backend.put(manifest, bytes);
  const auto metadata = std::filesystem::directory_iterator(root / "manifests")->path();
  const auto first = backend.probeObjectMetadata(manifest.objectName);
  BOOST_REQUIRE(first.manifestMeasurementAvailable);
  BOOST_CHECK_EQUAL(first.manifestWireBytes, std::filesystem::file_size(metadata));
  {
    std::ofstream output(metadata, std::ios::app | std::ios::binary);
    output << '\n';
    BOOST_REQUIRE(output.good());
  }
  const auto second = backend.probeObjectMetadata(manifest.objectName);
  BOOST_REQUIRE(second.manifestMeasurementAvailable);
  BOOST_CHECK_EQUAL(second.manifestWireBytes, first.manifestWireBytes + 1);
  BOOST_CHECK(second.manifest.hasSameMetadata(first.manifest));
  BOOST_CHECK(backend.get(manifest.objectName).payload == bytes);

  const ArtifactReference reference{manifest.objectName, "sha256", manifest.sha256, bytes.size(),
    "artifact-manifest-v2", "/producer/manifest/measured", "/producer", "epoch"};
  FilesystemArtifactPayloadStore payloadStore(root.string(), 4096);
  const auto committed = payloadStore.committedPath(reference);
  const auto saved = root / "saved-payload";
  std::filesystem::rename(committed, saved);
  const auto missing = backend.probeObjectMetadata(manifest.objectName);
  BOOST_CHECK(!missing.payloadPresent);
  BOOST_CHECK(!missing.payloadRepresentationValid);
  std::filesystem::create_symlink(saved, committed);
  const auto symlink = backend.probeObjectMetadata(manifest.objectName);
  BOOST_CHECK(symlink.payloadPresent);
  BOOST_CHECK(!symlink.payloadRepresentationValid);
  BOOST_CHECK_EQUAL(symlink.payloadSize, 0);
  std::filesystem::remove(committed);
  std::filesystem::rename(saved, committed);
  BOOST_CHECK(backend.get(manifest.objectName).payload == bytes);
}

BOOST_AUTO_TEST_CASE(SqliteMetadataMeasurementPreservesEmptyPayloadRepresentation)
{
  TempRoot temporary;
  const auto backend = makeSqliteRepoStore((temporary.path() / "objects.sqlite3").string());
  RepoObjectManifest manifest;
  manifest.objectName = "/producer/empty";
  manifest.sha256 = sha256({});
  manifest.generation = 1;
  backend->put(manifest, {});
  const auto probe = backend->probeObjectMetadata(manifest.objectName);
  BOOST_REQUIRE(probe.manifestPresent);
  BOOST_REQUIRE(probe.manifestMeasurementAvailable);
  BOOST_CHECK_EQUAL(probe.manifestWireBytes, manifest.toJson().size());
  BOOST_CHECK(probe.payloadPresent);
  BOOST_CHECK(probe.payloadRepresentationValid);
  BOOST_CHECK_EQUAL(probe.payloadSize, 0);
}

BOOST_AUTO_TEST_CASE(OwnerServicesUseAuthenticatedRequesterAndPersistExactGrants)
{
  TempRoot temp;
  ndn::Face face;
  ndn::KeyChain keys("pib-memory:spec221-owner-services", "tpm-memory:spec221-owner-services");
  const auto providerCertificate = makeRsaIdentity(keys, ndn::Name("/repo/provider"));
  const auto authorityCertificate = makeRsaIdentity(keys, ndn::Name("/repo/authority"));
  ndn_service_framework::ServiceProvider provider(
    ndn_service_framework::ServiceProvider::LocalMockTag{}, face, ndn::Name("/group"),
    providerCertificate, authorityCertificate,
    writeFixedKeychainTrust(temp.path(), {providerCertificate, authorityCertificate}));
  StorageCapability capability;
  capability.repoNode = "/repo/a";
  capability.repoMode = "persistent";
  capability.freeBytes = 1024 * 1024;
  const auto database = (temp.path() / "metadata.sqlite3").string();
  auto node = std::make_shared<RepoNode>(ndn::Name("/SERVICE/repo"), capability,
    makeSqliteRepoStore((temp.path() / "payload.sqlite3").string()),
    "/repo/a", "/repo/provider", database);
  node->registerServices(provider);
  const auto invoke = [&](const std::string& operation, const std::string& owner,
                          const std::string& json) {
    return dispatch(provider, ndn::Name(owner),
      makeRepoServiceName(node->servicePrefix(), operation),
      std::vector<uint8_t>(json.begin(), json.end()), operation);
  };
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count());
  RepoUserStorageGrantRequest grant{1, "grant-a", "/provider/a",
    "/provider/a/kv/checkpoint", now + 60000};
  auto response = invoke("USER_STORAGE_GRANT", "/owner/a", grant.toJson());
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  // Attach the invocation context that the network provider adds after dispatch.
  BOOST_CHECK(response.getErrorInfo().empty());
  response.setUserToken(std::string(32, 'a'));
  response.setControllerVersion({5, 9});
  response.setAttempt(1);
  ndn_service_framework::ResponseMessage decoded;
  BOOST_REQUIRE(decoded.wireDecodeV3(response.wireEncodeV3()));
  BOOST_CHECK(decoded.getStatus());
  BOOST_CHECK_EQUAL(responseString(decoded), responseString(response));
  decoded.setErrorInfo("No error");
  BOOST_CHECK_THROW(decoded.wireEncodeV3(), std::invalid_argument);

  const auto accepted = RepoUserStorageGrantReply::fromJson(responseString(response));
  const auto admittedAt = accepted.grant.createdAtMs;
  BOOST_CHECK_EQUAL(accepted.grant.ownerIdentity, "/owner/a");
  BOOST_CHECK_EQUAL(accepted.grant.writerIdentity, "/provider/a");
  BOOST_CHECK_EQUAL(accepted.grant.objectName, grant.objectName);
  BOOST_CHECK_EQUAL(accepted.grant.repoNode, "/repo/a");

  // A second authenticated principal cannot consume the first Owner's grant.
  SqliteArtifactMetadataStore journal(database);
  BOOST_CHECK_THROW(journal.validateUserStorageGrant("/provider/a", "/repo/a",
    "/owner/b", grant.grantId, grant.objectName, accepted.grant.ownerEpoch, admittedAt),
    std::exception);
  const RepoUserStorageObject object{grant.objectName, std::string(64, 'a'), 1, 99, 1};
  journal.reconcileUserStorageInventory("/repo/a", {}, admittedAt);
  journal.reserveUserStorage("/provider/a", "/repo/a", "/owner/a", grant.grantId,
    "owner-service-fixture", object, admittedAt);
  journal.commitUserStorage("/repo/a", "/owner/a",
    "owner-service-fixture", admittedAt);

  response = invoke("USER_STORAGE_USAGE", "/owner/a", RepoUserStorageUsageRequest{}.toJson());
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  const auto usage = RepoUserStorageUsageReply::fromJson(responseString(response));
  BOOST_CHECK_EQUAL(usage.usage.committedBytes, 100U);
  response = invoke("USER_STORAGE_USAGE", "/owner/b", RepoUserStorageUsageRequest{}.toJson());
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  BOOST_CHECK_EQUAL(RepoUserStorageUsageReply::fromJson(responseString(response))
    .usage.committedBytes, 0U);
  response = invoke("USER_STORAGE_LIST", "/owner/a", RepoUserStorageListRequest{}.toJson());
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  const auto listed = RepoUserStorageListReply::fromJson(responseString(response));
  BOOST_REQUIRE_EQUAL(listed.objects.size(), 1U);
  BOOST_CHECK_EQUAL(listed.objects.front().ownerIdentity, "/owner/a");
  response = invoke("USER_STORAGE_LIST", "/owner/b", RepoUserStorageListRequest{}.toJson());
  BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
  BOOST_CHECK(RepoUserStorageListReply::fromJson(responseString(response)).objects.empty());

  // The service must not interpret payload text as an authenticated Owner.
  response = invoke("USER_STORAGE_USAGE", "/owner/b", "{\"schemaVersion\":1,"
    "\"ownerIdentity\":\"/owner/a\"}");
  BOOST_CHECK(!response.getStatus());
  grant.grantId = "expired";
  grant.expiresAtMs = now - 1;
  response = invoke("USER_STORAGE_GRANT", "/owner/a", grant.toJson());
  BOOST_CHECK(!response.getStatus());
  response = invoke("USER_STORAGE_GRANT", "/owner/a", "{}");
  BOOST_CHECK(!response.getStatus());

  SqliteArtifactMetadataStore reopened(database);
  const auto persisted = reopened.validateUserStorageGrant("/provider/a", "/repo/a",
    "/owner/a", "grant-a", object.objectName, accepted.grant.ownerEpoch, admittedAt);
  BOOST_CHECK_EQUAL(persisted.writerIdentity, "/provider/a");
  BOOST_CHECK_EQUAL(persisted.ownerEpoch, accepted.grant.ownerEpoch);
  // This fixture seeds metadata only; it proves no physical packet durability.
}

BOOST_AUTO_TEST_CASE(PreparedGrantLookupsRebindEveryTupleAndRecheckExpiry)
{
  TempRoot temporary;
  SqliteArtifactMetadataStore journal((temporary.path() / "prepared.sqlite3").string());
  const auto first = journal.grantUserStorage("/owner/a", "/repo/a", "grant-a",
    "/provider/a", "/provider/a/object", 2000, 1000);
  const auto second = journal.grantUserStorage("/owner/b", "/repo/b", "grant-b",
    "/provider/b", "/provider/b/object", 3000, 1000);
  const auto validate = [&](const RepoUserStorageGrant& grant, uint64_t now) {
    return journal.validateUserStorageGrant(grant.writerIdentity, grant.repoNode,
      grant.ownerIdentity, grant.grantId, grant.objectName, grant.ownerEpoch, now);
  };
  for (unsigned i = 0; i < 32; ++i) {
    const auto& grant = i % 2 == 0 ? first : second;
    BOOST_CHECK_EQUAL(validate(grant, 1500).grantId, grant.grantId);
    auto wrong = grant;
    wrong.grantId = "missing-grant";
    BOOST_CHECK_THROW(validate(wrong, 1500), std::runtime_error);
    wrong = grant;
    wrong.writerIdentity += "/wrong";
    BOOST_CHECK_THROW(validate(wrong, 1500), std::runtime_error);
    wrong = grant;
    wrong.objectName += "/wrong";
    BOOST_CHECK_THROW(validate(wrong, 1500), std::runtime_error);
    BOOST_CHECK_EQUAL(validate(grant, 1500).objectName, grant.objectName);
  }
  BOOST_CHECK_EXCEPTION(validate(first, 2000), std::runtime_error, [](const auto& error) {
    return std::string(error.what()) == "repo-user-storage-grant-expired";
  });
  BOOST_CHECK_EQUAL(validate(second, 2000).grantId, second.grantId);
  BOOST_CHECK_EXCEPTION(validate(first, 999), std::runtime_error, [](const auto& error) {
    return std::string(error.what()) == "repo-user-storage-grant-expired";
  });
  BOOST_CHECK_EQUAL(validate(first, 1999).grantId, first.grantId);
}

BOOST_AUTO_TEST_CASE(PreparedGrantLookupsObserveOtherConnectionCommitsAndOwnerFences)
{
  TempRoot temporary;
  const auto database = (temporary.path() / "prepared-peer.sqlite3").string();
  SqliteArtifactMetadataStore reader(database);
  SqliteArtifactMetadataStore peer(database);
  const auto grant = peer.grantUserStorage("/owner/a", "/repo/a", "grant-a",
    "/provider/a", "/provider/a/object", 10000, 1000);
  const auto validate = [&](const std::string& id) {
    return reader.validateUserStorageGrant("/provider/a", "/repo/a", "/owner/a",
      id, grant.objectName, grant.ownerEpoch, 2000);
  };
  BOOST_CHECK_EQUAL(validate(grant.grantId).grantId, grant.grantId);
  // A missing row must not remain a read snapshot while a peer creates it.
  BOOST_CHECK_THROW(validate("later-grant"), std::runtime_error);
  peer.grantUserStorage("/owner/a", "/repo/a", "later-grant", "/provider/a",
    grant.objectName, 10000, 1001);
  BOOST_CHECK_EQUAL(validate("later-grant").grantId, "later-grant");
  peer.reconcileUserStorageInventory("/repo/a", {}, 1100);
  const RepoUserStorageObject object{grant.objectName, std::string(64, 'a'), 1, 99, 1};
  peer.reserveUserStorage("/provider/a", "/repo/a", "/owner/a", grant.grantId,
    "prepared-write", object, 1200);
  peer.commitUserStorage("/repo/a", "/owner/a", "prepared-write", 1300);
  BOOST_CHECK_EQUAL(validate(grant.grantId).grantId, grant.grantId);
  const auto cleanup = peer.prepareUserStorageCleanup("/owner/a", "/repo/a",
    "prepared-cleanup", grant.objectName, grant.ownerEpoch, 1400);
  BOOST_REQUIRE(cleanup.state == RepoUserStorageClaimState::CLEANUP_PREPARED);
  for (const auto& id : {grant.grantId, std::string("later-grant")}) {
    BOOST_CHECK_EXCEPTION(validate(id), std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "repo-user-storage-deleted";
    });
  }
  const auto other = peer.grantUserStorage("/owner/a", "/repo/a", "other-object",
    "/provider/a", "/provider/a/other", 10000, 1500);
  BOOST_CHECK_EQUAL(reader.validateUserStorageGrant("/provider/a", "/repo/a", "/owner/a",
    other.grantId, other.objectName, other.ownerEpoch, 2000).grantId, other.grantId);
}

struct RecipientConsumerFixture
{
  using Provider = ndn_service_framework::ServiceProvider;
  TempRoot temp;
  ndn::KeyChain keys{"pib-memory:spec221-consumer", "tpm-memory:spec221-consumer"};
  ndn::DummyClientFace face{keys};
  boost::asio::executor_work_guard<boost::asio::io_context::executor_type> ioWork =
    boost::asio::make_work_guard(face.getIoContext());
  ndn::security::Certificate recipient = makeRsaIdentity(keys, ndn::Name("/provider/recipient"));
  ndn::security::Certificate authority = makeRsaIdentity(keys, ndn::Name("/authority"));
  Provider provider{Provider::LocalMockTag{}, face, ndn::Name("/group"), recipient, authority,
    writeFixedKeychainTrust(temp.path(), {recipient, authority})};
  std::shared_ptr<std::atomic<bool>> active = std::make_shared<std::atomic<bool>>(true);
  ndn::Buffer secret = ndn::Buffer(32, 0x5a);
  ndn::Buffer aad = ndn::Buffer(32, 0x42);
  ndn_service_framework::RecipientEncryptedAssignment capsule;
  std::string publicDigest;
  std::unique_ptr<Provider::CollaborationContext> context;

  RecipientConsumerFixture()
  {
    provider.useSigningKeyChainForTest(keys);
    const auto publicKey = recipient.getPublicKey();
    publicDigest = "sha256:" + sha256({publicKey.begin(), publicKey.end()});
    capsule = ndn_service_framework::encryptRecipientAssignment(secret, publicKey,
      recipient.getIdentity(), recipient.getName(), aad);
    Provider::CollaborationAssignment assignment;
    assignment.role = "decoder";
    assignment.service = ndn::Name("/SERVICE/infer");
    assignment.workDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    assignment.workCurrent = [live = active] { return live->load(); };
    context = std::make_unique<Provider::CollaborationContext>(provider,
      ndn::Name("/owner"), ndn::Name("/owner/request/1"),
      ndn_service_framework::RequestMessage{}, assignment);
  }

  bool consume(const ndn_service_framework::RecipientEncryptedAssignment& encrypted,
    const ndn::Name& certificate, const std::string& digest, const ndn::Buffer& associatedData,
    const std::function<void(const ndn::Buffer&)>& callback)
  {
    return context->consumeRecipientAssignmentCurrent(encrypted, certificate, digest,
      associatedData, std::chrono::steady_clock::now() + std::chrono::seconds(2), callback);
  }

  bool sign(ndn::Data& data)
  {
    return context->signProducerPacketCurrent(data,
      std::chrono::steady_clock::now() + std::chrono::seconds(2));
  }

  template<typename Work>
  bool pump(Work work)
  {
    face.getIoContext().restart();
    auto result = std::async(std::launch::async, std::move(work));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (result.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline) {
      face.getIoContext().restart();
      face.getIoContext().poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BOOST_REQUIRE(result.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    return result.get();
  }
};

BOOST_AUTO_TEST_CASE(CurrentRecipientConsumerUsesOwnerThreadAndExactCryptoBindings)
{
  RecipientConsumerFixture fixture;
  size_t calls = 0;
  const auto mainThread = std::this_thread::get_id();
  bool workerOnly = false;
  ndn::Buffer recovered;
  const auto accept = [&](const ndn::Buffer& secret) {
    ++calls;
    workerOnly = std::this_thread::get_id() != mainThread;
    recovered = secret;
  };
  const auto run = [&](const auto& encrypted, const auto& certificate,
                       const auto& digest, const auto& aad) {
    return fixture.pump([&] { return fixture.consume(encrypted, certificate, digest, aad, accept); });
  };
  BOOST_CHECK(run(fixture.capsule, fixture.recipient.getName(), fixture.publicDigest, fixture.aad));
  BOOST_CHECK(workerOnly);
  BOOST_CHECK_EQUAL(calls, 1U);
  BOOST_CHECK(recovered == fixture.secret);
  BOOST_CHECK(!run(fixture.capsule, fixture.authority.getName(), fixture.publicDigest, fixture.aad));
  BOOST_CHECK(!run(fixture.capsule, fixture.recipient.getName(), "sha256:" + std::string(64, '0'),
    fixture.aad));
  BOOST_CHECK(!run(fixture.capsule, fixture.recipient.getName(), fixture.publicDigest,
    ndn::Buffer(32, 0)));
  BOOST_CHECK(!run(fixture.capsule, fixture.recipient.getName(), fixture.publicDigest,
    ndn::Buffer(65537, 0)));
  auto oversized = fixture.capsule;
  BOOST_CHECK_THROW(oversized.setField("ciphertext",
      std::string(ndn_service_framework::DeploymentControlMessage::MAX_FIELD_VALUE + 1, 'a')),
    std::invalid_argument);
  BOOST_CHECK(!fixture.pump([&] {
    return fixture.context->consumeRecipientAssignmentCurrent(fixture.capsule,
      fixture.recipient.getName(), fixture.publicDigest, fixture.aad,
      std::chrono::steady_clock::now(), accept);
  }));
  bool faceAccepted = true;
  fixture.face.getIoContext().restart();
  boost::asio::post(fixture.face.getIoContext(), [&] {
    faceAccepted = fixture.consume(fixture.capsule, fixture.recipient.getName(),
      fixture.publicDigest, fixture.aad, accept);
  });
  fixture.face.getIoContext().poll();
  BOOST_CHECK(!faceAccepted);
  BOOST_CHECK(!fixture.pump([&] {
    return fixture.consume(fixture.capsule, fixture.recipient.getName(), fixture.publicDigest,
      fixture.aad, [&](const ndn::Buffer&) {
        ++calls;
        fixture.context->revokeCurrentWorkAuthority();
      });
  }));
  BOOST_CHECK(!fixture.context->hasCurrentWorkAuthority());
  BOOST_CHECK(!run(fixture.capsule, fixture.recipient.getName(), fixture.publicDigest, fixture.aad));
  BOOST_CHECK_EQUAL(calls, 2U);
}

BOOST_AUTO_TEST_CASE(CurrentRecipientConsumerKeepsSlotsUntilCancelledCallbacksDrain)
{
  RecipientConsumerFixture fixture;
  fixture.face.getIoContext().restart();
  const auto pending = ndn_service_framework::ServiceProviderTestAccess::observeRecipientDecrypts(
    fixture.provider);
  std::atomic<size_t> calls{0};
  const auto invoke = [&] {
    return fixture.consume(fixture.capsule, fixture.recipient.getName(), fixture.publicDigest,
      fixture.aad, [&](const ndn::Buffer&) { ++calls; });
  };
  std::vector<std::future<bool>> waiters;
  for (size_t i = 0; i < 16; ++i)
    waiters.push_back(std::async(std::launch::async, invoke));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (pending() != 16 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  BOOST_REQUIRE_EQUAL(pending(), 16U);
  BOOST_CHECK(!invoke());
  ndn::Data packet(ndn::Name(fixture.recipient.getIdentity()).append("kv").appendSegment(0));
  packet.setContent(fixture.aad);
  BOOST_CHECK(!fixture.sign(packet));
  *fixture.active = false;
  for (auto& waiter : waiters) BOOST_CHECK(!waiter.get());
  BOOST_CHECK_EQUAL(pending(), 16U);
  *fixture.active = true;
  BOOST_CHECK(!invoke());
  fixture.face.getIoContext().poll();
  BOOST_CHECK_EQUAL(pending(), 0U);
  BOOST_CHECK_EQUAL(calls.load(), 0U);
  BOOST_CHECK(fixture.pump(invoke));
  BOOST_CHECK_EQUAL(calls.load(), 1U);
  BOOST_CHECK(fixture.pump([&] { return fixture.sign(packet); }));
  BOOST_CHECK(ndn::security::verifySignature(packet, fixture.recipient));
}

BOOST_AUTO_TEST_CASE(CurrentProducerSignerPreservesApplicationFieldsAndFailedInputs)
{
  RecipientConsumerFixture fixture;
  ndn::Data packet(ndn::Name(fixture.recipient.getIdentity()).append("kv").appendSegment(0));
  packet.setContent(fixture.aad);
  packet.setFreshnessPeriod(ndn::time::milliseconds(60000));
  packet.setFinalBlock(ndn::name::Component::fromSegment(0));
  const auto name = packet.getName();
  const auto meta = packet.getMetaInfo().wireEncode();
  const auto content = packet.getContent();
  BOOST_REQUIRE(fixture.pump([&] { return fixture.sign(packet); }));
  BOOST_CHECK(packet.getName() == name);
  BOOST_CHECK(packet.getMetaInfo().wireEncode() == meta);
  BOOST_CHECK(packet.getContent() == content);
  BOOST_CHECK(ndn::security::verifySignature(packet, fixture.recipient));
  const auto unchanged = [](const ndn::Data& data) {
    const auto& wire = data.wireEncode();
    return std::vector<uint8_t>(wire.begin(), wire.end());
  };
  auto foreign = packet;
  foreign.setName(ndn::Name("/foreign/kv").appendSegment(0));
  const auto foreignWire = unchanged(foreign);
  BOOST_CHECK(!fixture.pump([&] { return fixture.sign(foreign); }));
  BOOST_CHECK(unchanged(foreign) == foreignWire);
  auto oversized = packet;
  oversized.setContent(ndn::Buffer(ndn::MAX_NDN_PACKET_SIZE + 1));
  const auto oversizedWire = unchanged(oversized);
  BOOST_CHECK(!fixture.pump([&] { return fixture.sign(oversized); }));
  BOOST_CHECK(unchanged(oversized) == oversizedWire);
  const auto validWire = unchanged(packet);
  BOOST_CHECK(!fixture.pump([&] {
    return fixture.context->signProducerPacketCurrent(packet, std::chrono::steady_clock::now());
  }));
  BOOST_CHECK(unchanged(packet) == validWire);
  bool faceAccepted = true;
  bool faceExecuted = false;
  fixture.face.getIoContext().restart();
  boost::asio::post(fixture.face.getIoContext(), [&] {
    faceExecuted = true;
    faceAccepted = fixture.sign(packet);
  });
  fixture.face.getIoContext().poll();
  BOOST_CHECK(faceExecuted);
  BOOST_CHECK(!faceAccepted);
  BOOST_CHECK(unchanged(packet) == validWire);
  BOOST_REQUIRE(fixture.context->revokeCurrentWorkAuthority());
  BOOST_CHECK(!fixture.pump([&] { return fixture.sign(packet); }));
  BOOST_CHECK(unchanged(packet) == validWire);
}

BOOST_AUTO_TEST_CASE(TargetedProducerSignerNeedsNoCollaborationAndSharesBoundedOwner)
{
  RecipientConsumerFixture fixture;
  fixture.context.reset();
  const auto current = [active = fixture.active] {
    if (!active->load()) throw std::runtime_error("HANDOFF_CANCELLED");
  };
  const auto sign = [&](ndn::Data& packet) {
    return fixture.provider.signProducerDataUntil(packet,
      std::chrono::steady_clock::now() + std::chrono::seconds(2), current);
  };
  ndn::Data packet(ndn::Name(fixture.recipient.getIdentity())
    .append("withdrawal-intent").append("v1").append("event-1"));
  packet.setContent(fixture.aad);
  packet.setFreshnessPeriod(ndn::time::milliseconds(60000));
  const auto name = packet.getName();
  const auto meta = packet.getMetaInfo().wireEncode();
  BOOST_REQUIRE(fixture.pump([&] { return sign(packet); }));
  BOOST_CHECK(packet.getName() == name);
  BOOST_CHECK(packet.getMetaInfo().wireEncode() == meta);
  BOOST_CHECK(packet.getContent().value_size() == fixture.aad.size());
  BOOST_CHECK(ndn::security::verifySignature(packet, fixture.recipient));
  const auto wire = [](const ndn::Data& data) {
    const auto& encoded = data.wireEncode();
    return std::vector<uint8_t>(encoded.begin(), encoded.end());
  };
  const auto original = wire(packet);
  auto foreign = packet;
  foreign.setName(ndn::Name("/foreign/withdrawal-intent/v1/event-1"));
  const auto foreignWire = wire(foreign);
  BOOST_CHECK(!fixture.pump([&] { return sign(foreign); }));
  BOOST_CHECK(wire(foreign) == foreignWire);
  BOOST_CHECK(!fixture.pump([&] {
    return fixture.provider.signProducerDataUntil(packet,
      std::chrono::steady_clock::now(), current);
  }));
  BOOST_CHECK(wire(packet) == original);
  BOOST_CHECK(!fixture.pump([&] {
    return fixture.provider.signProducerDataUntil(packet,
      std::chrono::steady_clock::now() + std::chrono::seconds(2), {});
  }));
  BOOST_CHECK(wire(packet) == original);

  const auto pending = ndn_service_framework::ServiceProviderTestAccess::observeRecipientDecrypts(
    fixture.provider);
  std::vector<ndn::Data> packets(16, packet);
  std::vector<std::future<bool>> waiters;
  for (std::size_t i = 0; i < packets.size(); ++i)
    waiters.push_back(std::async(std::launch::async, [&, i] { return sign(packets[i]); }));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (pending() != 16 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  BOOST_REQUIRE_EQUAL(pending(), 16U);
  BOOST_CHECK(!sign(packet));
  *fixture.active = false;
  for (auto& waiter : waiters) BOOST_CHECK(!waiter.get());
  for (const auto& item : packets) BOOST_CHECK(wire(item) == original);
  BOOST_CHECK_EQUAL(pending(), 16U);
  *fixture.active = true;
  BOOST_CHECK(!sign(packet));
  fixture.face.getIoContext().poll();
  BOOST_CHECK_EQUAL(pending(), 0U);
  BOOST_CHECK(fixture.pump([&] { return sign(packet); }));
  BOOST_CHECK(ndn::security::verifySignature(packet, fixture.recipient));
}

BOOST_AUTO_TEST_CASE(FixedTrustIncludesOnlyExplicitAnchorsFromSharedKeychain)
{
  TempRoot temp;
  ndn::KeyChain keys("pib-memory:explicit-anchors", "tpm-memory:explicit-anchors");
  const auto trusted = makeRsaIdentity(keys, ndn::Name("/fixture/trusted"));
  const auto untrusted = makeRsaIdentity(keys, ndn::Name("/fixture/untrusted"));
  BOOST_CHECK_THROW(writeFixedKeychainTrust(temp.path(), {}), std::invalid_argument);
  const auto schema = writeFixedKeychainTrust(temp.path(), {trusted});
  ndn::DummyClientFace face(keys, ndn::DummyClientFace::Options{true, true});
  ndn_service_framework::MessageValidator validator(schema, std::nullopt, &face);
  auto fetchedUntrusted = std::make_shared<bool>(false);
  auto certificateLink = face.onSendInterest.connect(
    [&, fetchedUntrusted] (const ndn::Interest& interest) {
      if (interest.getName().isPrefixOf(untrusted.getName())) {
        *fetchedUntrusted = true;
        boost::asio::post(face.getIoContext(), [&face, untrusted] { face.receive(untrusted); });
      }
    });
  const auto validate = [&] (const ndn::Data& packet) {
    auto result = std::make_shared<std::optional<bool>>();
    validator.getConfiguredValidatorForSegmentFetcher().validate(packet,
      [result] (const ndn::Data&) { *result = true; },
      [result] (const ndn::Data&, const ndn::security::ValidationError&) { *result = false; });
    face.getIoContext().restart();
    face.getIoContext().run_for(std::chrono::seconds(1));
    BOOST_REQUIRE(result->has_value());
    return **result;
  };
  ndn::Data good(ndn::Name("/fixture/trusted/data"));
  keys.sign(good, ndn::security::signingByCertificate(trusted));
  BOOST_CHECK(validate(good));
  ndn::Data rogue(ndn::Name("/fixture/untrusted/data"));
  keys.sign(rogue, ndn::security::signingByCertificate(untrusted));
  BOOST_CHECK(!validate(rogue));
  BOOST_CHECK(*fetchedUntrusted);
}

BOOST_AUTO_TEST_CASE(OriginalPacketValidationRequiresTrustProducerAndExactWire)
{
  TempRoot temp;
  ndn::Face face;
  ndn::KeyChain keys("pib-memory:spec221-packet-validation", "tpm-memory:spec221-packet-validation");
  const auto certificate = makeRsaIdentity(keys, ndn::Name("/provider/a"));
  const auto foreign = makeRsaIdentity(keys, ndn::Name("/provider/b"));
  ndn_service_framework::ServiceProvider provider(
    ndn_service_framework::ServiceProvider::LocalMockTag{}, face, ndn::Name("/group"),
    certificate, foreign, writeFixedKeychainTrust(temp.path(), {certificate, foreign}));
  ndn::Data packet(ndn::Name("/provider/a/kv/checkpoint/seg=0"));
  const std::vector<uint8_t> content{1, 2, 3};
  packet.setContent(ndn::span<const uint8_t>(content.data(), content.size()));
  keys.sign(packet, ndn::security::signingByCertificate(certificate));
  const auto encoded = packet.wireEncode();
  const std::vector<uint8_t> wire(encoded.begin(), encoded.end());
  const auto verify = [&](const std::vector<uint8_t>& bytes, const ndn::Name& producer) {
    return provider.validateProducerPacketWireUntil(bytes, producer,
      std::chrono::steady_clock::now() + std::chrono::seconds(1));
  };
  BOOST_CHECK(verify(wire, ndn::Name("/provider/a")));
  BOOST_CHECK(!verify(wire, ndn::Name("/provider/b")));
  auto trailing = wire;
  trailing.push_back(0);
  BOOST_CHECK(!verify(trailing, ndn::Name("/provider/a")));
  BOOST_CHECK(!verify({}, ndn::Name("/provider/a")));
  BOOST_CHECK(!verify({1, 2, 3}, ndn::Name("/provider/a")));
  auto corrupted = wire;
  corrupted.back() ^= 1;
  BOOST_CHECK(!verify(corrupted, ndn::Name("/provider/a")));
  keys.sign(packet, ndn::security::signingByCertificate(foreign));
  const auto foreignWire = packet.wireEncode();
  BOOST_CHECK(!verify(std::vector<uint8_t>(foreignWire.begin(), foreignWire.end()),
    ndn::Name("/provider/a")));
  BOOST_CHECK(!provider.validateProducerPacketWireUntil(wire, ndn::Name("/provider/a"),
    std::chrono::steady_clock::now()));
  provider.stopProducerPacketValidation();
  BOOST_CHECK(!verify(wire, ndn::Name("/provider/a")));
}

BOOST_AUTO_TEST_CASE(OriginalCertificateAdmissionChecksSubjectIssuerAndSeedsOnlyCandidates)
{
  TempRoot temp;
  ndn::DummyClientFace face(ndn::DummyClientFace::Options{true, true});
  ndn::KeyChain keys("pib-memory:spec221-certificates", "tpm-memory:spec221-certificates");
  const auto source = makeRsaIdentity(keys, ndn::Name("/provider/a"));
  const auto authority = makeRsaIdentity(keys, ndn::Name("/authority"));
  const auto foreign = makeRsaIdentity(keys, ndn::Name("/foreign"));
  const auto target = makeRsaIdentity(keys, ndn::Name("/target/a"));
  const auto schemaPath = temp.path() / "certificate-trust.conf";
  std::ofstream schema(schemaPath);
  schema << "rule { id source-certificate for data "
            "filter { type name name /provider/a/KEY relation is-prefix-of } "
            "checker { type customized sig-type rsa-sha256 "
            "key-locator { type name name /authority relation equal } } }\n"
            "rule { id application for data checker { type customized sig-type rsa-sha256 "
            "key-locator { type name regex \"^<>*<KEY|8=KEY><>{1,3}$\" } } }\n";
  for (const auto& anchor : {authority, foreign}) {
    std::ostringstream encoded;
    ndn::io::save(anchor, encoded);
    auto base64 = encoded.str();
    base64.erase(std::remove(base64.begin(), base64.end(), '\n'), base64.end());
    schema << "trust-anchor { type base64 base64-string \"" << base64 << "\" }\n";
  }
  schema.close();
  BOOST_REQUIRE(schema);
  ndn_service_framework::ServiceProvider provider(
    ndn_service_framework::ServiceProvider::LocalMockTag{}, face, ndn::Name("/group"),
    target, authority, schemaPath.string());
  ndn_service_framework::ServiceProviderTestAccess::configureFaceBackedProducerValidator(
    provider, schemaPath.string(), face);
  provider.setHandlerThreads(1);
  ndn::security::MakeCertificateOptions options;
  options.version = 101;
  const auto issued = keys.makeCertificate(source,
    ndn::security::signingByCertificate(authority), options);
  BOOST_REQUIRE(issued.getValidityPeriod().isValid());
  ndn_service_framework::ServiceProviderTestAccess::checkCertificateTrust(provider, issued);
  keys.addCertificate(keys.getPib().getIdentity(source.getIdentity()).getDefaultKey(), issued);
  const auto wireOf = [](const ndn::Data& data) {
    const auto wire = data.wireEncode();
    return std::vector<uint8_t>(wire.begin(), wire.end());
  };
  const auto verify = [&](const std::vector<uint8_t>& wire, const ndn::Name& subject) {
    auto result = std::async(std::launch::async, [&] {
      return provider.validateProducerPacketWireUntil(wire, subject,
        std::chrono::steady_clock::now() + std::chrono::seconds(1));
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (result.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline) {
      face.getIoContext().restart();
      face.getIoContext().poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BOOST_REQUIRE(result.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    return result.get();
  };
  using Access = ndn_service_framework::ServiceProviderTestAccess;
  BOOST_CHECK(!Access::knowsCertificate(provider, issued.getName()));
  BOOST_CHECK(!verify(wireOf(issued), ndn::Name("/provider/b")));
  auto damaged = wireOf(issued);
  damaged.back() ^= 1;
  BOOST_CHECK(!verify(damaged, source.getIdentity()));
  options.version = 102;
  const auto wrongIssuer = keys.makeCertificate(source,
    ndn::security::signingByCertificate(foreign), options);
  BOOST_CHECK(!verify(wireOf(wrongIssuer), source.getIdentity()));
  options.version = 103;
  const auto now = ndn::time::system_clock::now();
  options.validity = ndn::security::ValidityPeriod(now - ndn::time::hours(2),
                                                 now - ndn::time::hours(1));
  const auto expired = keys.makeCertificate(source,
    ndn::security::signingByCertificate(authority), options);
  BOOST_CHECK(!verify(wireOf(expired), source.getIdentity()));
  auto malformedKey = issued;
  const std::vector<uint8_t> invalidDer{1, 2, 3};
  malformedKey.setContent(invalidDer);
  keys.sign(malformedKey, ndn::security::signingByCertificate(authority)
    .setSignatureInfo(issued.getSignatureInfo()));
  BOOST_CHECK(!verify(wireOf(malformedKey), source.getIdentity()));
  BOOST_CHECK(!Access::knowsCertificate(provider, issued.getName()));
  BOOST_CHECK(verify(wireOf(issued), source.getIdentity()));
  BOOST_CHECK(Access::knowsCertificate(provider, issued.getName()));
  size_t certificateInterests = 0;
  auto connection = face.onSendInterest.connect([&](const ndn::Interest& interest) {
    if (source.getKeyName().isPrefixOf(interest.getName())) ++certificateInterests;
  });
  ndn::Data application(ndn::Name("/provider/a/kv/checkpoint"));
  keys.sign(application, ndn::security::signingByCertificate(issued));
  BOOST_CHECK(verify(wireOf(application), source.getIdentity()));
  BOOST_CHECK_EQUAL(certificateInterests, 0U);
  // Trusting an issuer for certificates does not delegate application signing.
  keys.sign(application, ndn::security::signingByCertificate(authority));
  BOOST_CHECK(!verify(wireOf(application), source.getIdentity()));
  application.setContentType(ndn::tlv::ContentType_Key);
  application.setContent(source.getPublicKey());
  keys.sign(application, ndn::security::signingByCertificate(issued));
  BOOST_CHECK(verify(wireOf(application), source.getIdentity()));
  BOOST_CHECK(!Access::knowsCertificate(provider, application.getName()));
  application.setName(issued.getName());
  application.setContentType(ndn::tlv::ContentType_Blob);
  keys.sign(application, ndn::security::signingByCertificate(issued));
  BOOST_CHECK(!verify(wireOf(application), source.getIdentity()));
}

BOOST_AUTO_TEST_CASE(OriginalPacketValidationBoundsPendingCallbacksAndWakesOnShutdown)
{
  TempRoot temp;
  auto face = std::make_unique<ndn::DummyClientFace>();
  ndn::KeyChain keys("pib-memory:spec221-validation-stop", "tpm-memory:spec221-validation-stop");
  const auto certificate = makeRsaIdentity(keys, ndn::Name("/provider/a"));
  const auto authority = makeRsaIdentity(keys, ndn::Name("/authority"));
  const auto schema = writeFixedKeychainTrust(temp.path(), {certificate, authority});
  auto provider = std::make_unique<ndn_service_framework::ServiceProvider>(
    ndn_service_framework::ServiceProvider::LocalMockTag{}, *face, ndn::Name("/group"),
    certificate, authority, schema);
  ndn_service_framework::ServiceProviderTestAccess::configureFaceBackedProducerValidator(
    *provider, schema, *face);
  ndn::Data packet(ndn::Name("/provider/a/kv/checkpoint/seg=0"));
  keys.sign(packet, ndn::security::signingByCertificate(certificate));
  const auto encoded = packet.wireEncode();
  const std::vector<uint8_t> wire(encoded.begin(), encoded.end());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  // Zero-worker dispatch is on Face and must reject before waiting.
  provider->setHandlerThreads(0);
  BOOST_CHECK(!provider->validateProducerPacketWireUntil(wire, ndn::Name("/provider/a"), deadline));
  provider->setHandlerThreads(1);
  const auto outstanding =
    ndn_service_framework::ServiceProviderTestAccess::observeProducerValidationWaiters(*provider);
  bool faceThreadRejected = false;
  boost::asio::post(face->getIoContext(), [&] {
    faceThreadRejected = !provider->validateProducerPacketWireUntil(
      wire, ndn::Name("/provider/a"), deadline);
  });
  face->getIoContext().restart();
  (void)face->getIoContext().poll();
  BOOST_CHECK(faceThreadRejected);
  BOOST_CHECK_EQUAL(outstanding(), 0U);
  BOOST_CHECK(!provider->validateProducerPacketWireUntil(wire, ndn::Name("/provider/a"),
    std::chrono::steady_clock::now() + std::chrono::milliseconds(1)));
  BOOST_CHECK_EQUAL(outstanding(), 1U);
  face->getIoContext().restart();
  (void)face->getIoContext().poll();
  BOOST_CHECK_EQUAL(outstanding(), 0U);
  auto valid = std::async(std::launch::async, [&] {
    return provider->validateProducerPacketWireUntil(wire, ndn::Name("/provider/a"), deadline);
  });
  while (valid.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
         std::chrono::steady_clock::now() < deadline) {
    face->getIoContext().restart();
    (void)face->getIoContext().poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  BOOST_REQUIRE(valid.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
  BOOST_CHECK(valid.get());
  BOOST_CHECK_EQUAL(outstanding(), 0U);
  std::vector<std::future<bool>> waiters;
  for (size_t i = 0; i < 16; ++i) {
    waiters.emplace_back(std::async(std::launch::async, [&] {
      return provider->validateProducerPacketWireUntil(wire, ndn::Name("/provider/a"), deadline);
    }));
  }
  const auto admissionDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (outstanding() != 16 && std::chrono::steady_clock::now() < admissionDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  BOOST_REQUIRE_EQUAL(outstanding(), 16U);
  BOOST_CHECK(!provider->validateProducerPacketWireUntil(wire, ndn::Name("/provider/a"), deadline));
  provider->stopProducerPacketValidation();
  for (auto& waiter : waiters) {
    BOOST_REQUIRE(waiter.wait_until(deadline) == std::future_status::ready);
    BOOST_CHECK(!waiter.get());
  }
  provider.reset();
  BOOST_CHECK_EQUAL(outstanding(), 16U);
  face->getIoContext().restart();
  (void)face->getIoContext().poll();
  face.reset();
  BOOST_CHECK_EQUAL(outstanding(), 0U);
}

BOOST_AUTO_TEST_CASE(OriginalPacketSetVerifiesReplicaCertificateBeforeContentWithoutProducer)
{
  using Oracle = ndn_service_framework::test::ProducerPacketValidationOracle;
  TempRoot temp;
  ndn::DummyClientFace face(ndn::DummyClientFace::Options{true, true});
  ndn::KeyChain keys("pib-memory:spec221-replica-cert", "tpm-memory:spec221-replica-cert");
  const auto source = makeRsaIdentity(keys, ndn::Name("/producer/source"));
  const auto authority = makeRsaIdentity(keys, ndn::Name("/authority"));
  const auto owner = makeRsaIdentity(keys, ndn::Name("/owner/fresh"));
  const auto schemaPath = temp.path() / "replica-trust.conf";
  std::ofstream schema(schemaPath);
  schema << "rule { id certificate for data "
            "filter { type name name /producer/source/KEY relation is-prefix-of } "
            "checker { type customized sig-type rsa-sha256 "
            "key-locator { type name name /authority relation equal } } }\n"
            "rule { id application for data checker { type customized sig-type rsa-sha256 "
            "key-locator { type name regex \"^<>*<KEY|8=KEY><>{1,3}$\" } } }\n";
  std::ostringstream encodedAnchor;
  ndn::io::save(authority, encodedAnchor);
  auto anchor = encodedAnchor.str();
  anchor.erase(std::remove(anchor.begin(), anchor.end(), '\n'), anchor.end());
  schema << "trust-anchor { type base64 base64-string \"" << anchor << "\" }\n";
  schema.close();
  BOOST_REQUIRE(schema);
  auto userOwner = std::make_shared<ndn_service_framework::ServiceUser>(
    ndn_service_framework::ServiceUser::LocalMockTag{}, face, ndn::Name("/group"),
    owner, authority, schemaPath.string());
  auto& user = *userOwner;
  Oracle::configure(user, schemaPath.string(), face);
  ndn::security::MakeCertificateOptions options;
  options.version = 301;
  const auto certificate = keys.makeCertificate(source,
    ndn::security::signingByCertificate(authority), options);
  keys.addCertificate(keys.getPib().getIdentity(source.getIdentity()).getDefaultKey(), certificate);
  ndn::Data root(ndn::Name("/producer/source/kv/manifest"));
  ndn::Data segment(ndn::Name("/producer/source/kv").appendSegment(0));
  keys.sign(root, ndn::security::signingByCertificate(certificate));
  keys.sign(segment, ndn::security::signingByCertificate(certificate));
  std::map<ndn::Name, ndn::Data> stored;
  std::vector<std::vector<uint8_t>> expected;
  RepoDataReference reference;
  reference.objectName = root.getName().toUri();
  reference.dataPrefix = source.getIdentity().toUri();
  reference.forwardingHint = "/replica/storage";
  reference.packetSetMetadata.emplace();
  auto& metadata = *reference.packetSetMetadata;
  metadata.objectName = reference.objectName;
  metadata.objectType = "original-packet-set";
  metadata.dataPrefix = reference.dataPrefix;
  metadata.packetOffsets = {0};
  std::vector<uint8_t> aggregate;
  for (const auto& packet : std::vector<ndn::Data>{root, segment, certificate}) {
    const auto wire = packet.wireEncode();
    expected.emplace_back(wire.begin(), wire.end());
    aggregate.insert(aggregate.end(), wire.begin(), wire.end());
    metadata.packetNames.push_back(packet.getName().toUri());
    metadata.packetOffsets.push_back(aggregate.size());
    stored.emplace(packet.getName(), packet);
  }
  reference.expectedSize = metadata.size = aggregate.size();
  reference.expectedSha256 = metadata.sha256 = sha256(aggregate);
  std::size_t unexpectedInterests = 0;
  std::ostringstream unexpectedInterestNames;
  auto connection = face.onSendInterest.connect([&](const ndn::Interest& interest) {
    // The real LocalMock User still bootstraps its NAC public parameters.
    // This fixture supplies no NAC response; only certificate/Data fetches are counted here.
    if (interest.getName() == ndn::Name("/authority/PUBPARAMS")) {
      return;
    }
    const auto found = stored.find(interest.getName());
    if (found != stored.end() && interest.getForwardingHint().size() == 1 &&
        interest.getForwardingHint().front() == ndn::Name(reference.forwardingHint))
      face.receive(found->second);
    else {
      ++unexpectedInterests;
      unexpectedInterestNames << interest.getName() << '\n';
    }
  });
  BOOST_CHECK(!Oracle::knowsCertificate(user, certificate.getName()));
  std::vector<ndn::Name> verified;
  const auto verifier = [&](const ndn::Data& data) {
    verified.push_back(data.getName());
    const auto wire = data.wireEncode();
    return user.validateProducerPacketWireUntil(
      std::vector<uint8_t>(wire.begin(), wire.end()), source.getIdentity(),
      std::chrono::steady_clock::now() + std::chrono::seconds(2));
  };
  const auto finish = [&](std::future<std::vector<std::vector<uint8_t>>> result) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (result.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline) {
      face.getIoContext().restart();
      (void)face.getIoContext().poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (result.wait_until(deadline) != std::future_status::ready)
      throw std::runtime_error("replica-fetch-fixture-deadline");
    return result.get();
  };
  const auto run = [&](const RepoDataReference& selected) {
    return finish(std::async(std::launch::async, [&] {
      return RepoClientCompat::fetchOriginalDataPacketSet(user, selected, verifier, 3000);
    }));
  };
  BOOST_CHECK(run(reference) == expected);
  BOOST_REQUIRE_EQUAL(verified.size(), expected.size());
  BOOST_CHECK(verified.front() == certificate.getName());
  BOOST_CHECK(verified[1] == root.getName());
  BOOST_CHECK(Oracle::knowsCertificate(user, certificate.getName()));
  const RepoArtifactTarget target{"/repo/node", "/replica/storage", "/repo/service"};
  const std::vector<ndn::Name> names{root.getName(), segment.getName()};
  const auto named = finish(std::async(std::launch::async, [&] {
    return RepoClientCompat::fetchOriginalDataPackets(userOwner, target, names, 8U << 20,
                                               verifier, 3000);
  }));
  BOOST_REQUIRE_EQUAL(named.size(), 2);
  BOOST_CHECK(named[0] == expected[0]);
  BOOST_CHECK(named[1] == expected[1]);
  BOOST_CHECK_THROW(finish(std::async(std::launch::async, [&] {
    return RepoClientCompat::fetchOriginalDataPackets(userOwner, target, names, 8U << 20,
      [] (const ndn::Data&) { return false; }, 3000);
  })), std::runtime_error);
  BOOST_CHECK_THROW(RepoClientCompat::fetchOriginalDataPackets(userOwner, target, names, 1,
                                                       verifier, 3000), std::invalid_argument);
  BOOST_CHECK_MESSAGE(unexpectedInterests == 0U, unexpectedInterestNames.str());
  verified.clear();
  auto damaged = reference;
  damaged.expectedSha256 = damaged.packetSetMetadata->sha256 = std::string(64, '0');
  BOOST_CHECK_THROW(run(damaged), std::runtime_error);
  BOOST_CHECK(verified.empty());
  auto invalid = reference;
  invalid.packetSetMetadata->packetOffsets.pop_back();
  BOOST_CHECK_THROW(run(invalid), std::invalid_argument);
  bool executed = false;
  bool rejected = false;
  boost::asio::post(face.getIoContext(), [&] {
    executed = true;
    try { (void)RepoClientCompat::fetchOriginalDataPacketSet(user, reference, verifier, 100); }
    catch (const std::logic_error&) { rejected = true; }
  });
  face.getIoContext().restart();
  (void)face.getIoContext().poll();
  BOOST_CHECK(executed);
  BOOST_CHECK(rejected);
}

BOOST_AUTO_TEST_CASE(OwnerOriginalPacketValidationUsesConfiguredTrustAndSubject)
{
  TempRoot temp;
  ndn::DummyClientFace face;
  ndn::KeyChain keys("pib-memory:spec221-owner-validation", "tpm-memory:spec221-owner-validation");
  const auto owner = makeRsaIdentity(keys, ndn::Name("/owner/a"));
  const auto source = makeRsaIdentity(keys, ndn::Name("/provider/a"));
  const auto authority = makeRsaIdentity(keys, ndn::Name("/authority"));
  const auto schema = writeFixedKeychainTrust(temp.path(), {owner, source, authority});
  ndn_service_framework::ServiceUser user(
    ndn_service_framework::ServiceUser::LocalMockTag{}, face, ndn::Name("/group"),
    owner, authority, schema);
  const auto verify = [&](const ndn::Data& data, const ndn::Name& producer) {
    const auto wire = data.wireEncode();
    return user.validateProducerPacketWireUntil(
      std::vector<uint8_t>(wire.begin(), wire.end()), producer,
      std::chrono::steady_clock::now() + std::chrono::seconds(2));
  };
  ndn::Data data(ndn::Name("/provider/a/kv/checkpoint").appendSegment(0));
  data.setContent(ndn::Buffer{1, 2, 3});
  keys.sign(data, ndn::security::signingByCertificate(source));
  BOOST_CHECK(verify(source, source.getIdentity()));
  BOOST_CHECK(!verify(source, owner.getIdentity()));
  BOOST_CHECK(verify(data, source.getIdentity()));
  BOOST_CHECK(!verify(data, owner.getIdentity()));
  data.setContent(ndn::Buffer{4, 5, 6});
  BOOST_CHECK(!verify(data, source.getIdentity()));
  keys.sign(data, ndn::security::signingByCertificate(source));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  BOOST_CHECK(!user.validateProducerPacketWireUntil({}, source.getIdentity(), deadline));
  BOOST_CHECK(!user.validateProducerPacketWireUntil({0x06}, source.getIdentity(), deadline));
  user.stopProducerPacketValidation();
  BOOST_CHECK(!verify(data, source.getIdentity()));
}

BOOST_AUTO_TEST_CASE(OwnerOriginalPacketValidationBoundsCallbacksThroughTeardown)
{
  using Oracle = ndn_service_framework::test::ProducerPacketValidationOracle;
  TempRoot temp;
  auto face = std::make_unique<ndn::DummyClientFace>();
  ndn::KeyChain keys("pib-memory:spec221-owner-validation-stop",
                     "tpm-memory:spec221-owner-validation-stop");
  const auto owner = makeRsaIdentity(keys, ndn::Name("/owner/a"));
  const auto source = makeRsaIdentity(keys, ndn::Name("/provider/a"));
  const auto authority = makeRsaIdentity(keys, ndn::Name("/authority"));
  const auto schema = writeFixedKeychainTrust(temp.path(), {owner, source, authority});
  auto user = std::make_unique<ndn_service_framework::ServiceUser>(
    ndn_service_framework::ServiceUser::LocalMockTag{}, *face, ndn::Name("/group"),
    owner, authority, schema);
  Oracle::configure(*user, schema, *face);
  const auto pending = Oracle::pending(*user);
  ndn::Data packet(ndn::Name("/provider/a/kv/checkpoint").appendSegment(0));
  keys.sign(packet, ndn::security::signingByCertificate(source));
  const auto encoded = packet.wireEncode();
  const std::vector<uint8_t> wire(encoded.begin(), encoded.end());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool faceCallbackExecuted = false;
  bool faceThreadRejected = false;
  boost::asio::post(face->getIoContext(), [&] {
    faceCallbackExecuted = true;
    faceThreadRejected = !user->validateProducerPacketWireUntil(
      wire, source.getIdentity(), deadline);
  });
  face->getIoContext().restart();
  (void)face->getIoContext().poll();
  BOOST_REQUIRE(faceCallbackExecuted);
  BOOST_CHECK(faceThreadRejected);
  BOOST_CHECK_EQUAL(pending(), 0U);
  BOOST_CHECK(!user->validateProducerPacketWireUntil(wire, source.getIdentity(),
    std::chrono::steady_clock::now() + std::chrono::milliseconds(1)));
  BOOST_CHECK_EQUAL(pending(), 1U);
  face->getIoContext().restart();
  (void)face->getIoContext().poll();
  BOOST_CHECK_EQUAL(pending(), 0U);
  auto valid = std::async(std::launch::async, [&] {
    return user->validateProducerPacketWireUntil(wire, source.getIdentity(), deadline);
  });
  while (valid.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
         std::chrono::steady_clock::now() < deadline) {
    face->getIoContext().restart();
    (void)face->getIoContext().poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  BOOST_REQUIRE(valid.wait_until(deadline) == std::future_status::ready);
  BOOST_CHECK(valid.get());
  BOOST_CHECK_EQUAL(pending(), 0U);
  std::vector<std::future<bool>> waiters;
  for (size_t i = 0; i < 16; ++i) {
    waiters.emplace_back(std::async(std::launch::async, [&] {
      return user->validateProducerPacketWireUntil(wire, source.getIdentity(), deadline);
    }));
  }
  const auto admissionDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (pending() != 16 && std::chrono::steady_clock::now() < admissionDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  BOOST_REQUIRE_EQUAL(pending(), 16U);
  BOOST_CHECK(!user->validateProducerPacketWireUntil(wire, source.getIdentity(), deadline));
  // Stop wakes callers; actor teardown precedes the late callbacks' drain.
  user->stopProducerPacketValidation();
  for (auto& waiter : waiters) {
    BOOST_REQUIRE(waiter.wait_until(deadline) == std::future_status::ready);
    BOOST_CHECK(!waiter.get());
  }
  user.reset();
  BOOST_CHECK_EQUAL(pending(), 16U);
  face->getIoContext().restart();
  (void)face->getIoContext().poll();
  face.reset();
  BOOST_CHECK_EQUAL(pending(), 0U);
}

BOOST_AUTO_TEST_CASE(OriginalPacketReaderCommitsReusesFileAndSurvivesReopen)
{
  TempRoot temp;
  OriginalPacketSource source;
  StorageCapability capability;
  capability.repoNode = "/repo/a";
  capability.freeBytes = 4 * 1024 * 1024;
  const auto root = (temp.path() / "objects").string();
  const auto file = temp.path() / "original.wire";
  {
    std::ofstream output(file, std::ios::binary);
    output.write(reinterpret_cast<const char*>(source.wire.data()), source.wire.size());
    BOOST_REQUIRE(output.good());
  }
  {
    auto backend = std::make_shared<FilesystemRepoStoreBackend>(root, 4 * 1024 * 1024,
      1024, "reader-first");
    RepoCore core(capability, backend);
    std::size_t reads = 0;
    std::size_t guards = 0;
    const auto stored = core.commitOriginalPacketReader(source.manifest,
      [&](uint64_t offset, std::size_t length) {
        ++reads;
        BOOST_CHECK_LE(length, 1024U * 1024U);
        return source.read(offset, length);
      }, [&] { ++guards; });
    BOOST_CHECK_GE(reads, source.manifest.packetNames.size() + 1);
    BOOST_CHECK_GT(guards, 0U);
    BOOST_CHECK(stored.hasSameMetadata(source.manifest));
    BOOST_CHECK(core.getRange(source.manifest.objectName, {0, source.wire.size()}) == source.wire);
    BOOST_CHECK(core.get(source.manifest.objectName) ==
      source.read(0, source.manifest.packetOffsets[1]));
    const auto repeated = core.commitOriginalPacketFile(source.manifest, file);
    BOOST_CHECK(repeated.hasSameMetadata(stored));
    BOOST_CHECK_EQUAL(core.list().size(), 1U);
  }
  {
    auto backend = std::make_shared<FilesystemRepoStoreBackend>(root, 4 * 1024 * 1024,
      1024, "reader-reopened");
    RepoCore core(capability, backend);
    BOOST_CHECK(core.getRange(source.manifest.objectName, {0, source.wire.size()}) == source.wire);
    BOOST_CHECK(core.getDataPacket(source.manifest.packetNames.back()) ==
      source.read(source.manifest.packetOffsets[1],
        source.manifest.packetOffsets[2] - source.manifest.packetOffsets[1]));
    BOOST_CHECK(core.commitOriginalPacketReader(source.manifest,
      [&](uint64_t offset, std::size_t length) { return source.read(offset, length); })
      .hasSameMetadata(source.manifest));
  }
}

BOOST_AUTO_TEST_CASE(OriginalPacketReaderRejectsMissingShortAndMutatedInput)
{
  TempRoot temp;
  OriginalPacketSource source;
  StorageCapability capability;
  capability.repoNode = "/repo/a";
  capability.freeBytes = 4 * 1024 * 1024;
  auto backend = std::make_shared<FilesystemRepoStoreBackend>(
    (temp.path() / "objects").string(), 4 * 1024 * 1024, 1024, "reader-negative");
  RepoCore core(capability, backend);
  BOOST_CHECK_THROW(core.commitOriginalPacketReader(source.manifest, {}), std::invalid_argument);
  BOOST_CHECK_THROW(core.commitOriginalPacketReader(source.manifest,
    [&](uint64_t offset, std::size_t length) {
      auto bytes = source.read(offset, length);
      bytes.pop_back();
      return bytes;
    }), std::runtime_error);
  BOOST_CHECK(core.list().empty());
  std::size_t reads = 0;
  BOOST_CHECK_THROW(core.commitOriginalPacketReader(source.manifest,
    [&](uint64_t offset, std::size_t length) {
      auto bytes = source.read(offset, length);
      if (++reads > source.manifest.packetNames.size()) {
        bytes.back() ^= 1;
      }
      return bytes;
    }), std::runtime_error);
  BOOST_CHECK(core.list().empty());
  BOOST_CHECK_EQUAL(backend->size(), 0U);
  BOOST_CHECK_NO_THROW(core.commitOriginalPacketReader(source.manifest,
    [&](uint64_t offset, std::size_t length) { return source.read(offset, length); }));
}

BOOST_AUTO_TEST_CASE(OriginalPacketReaderFailureAfterWindowRollsBackAndRestoresCapacity)
{
  TempRoot temp;
  OriginalPacketSource source(180);
  StorageCapability capability;
  capability.repoNode = "/repo/a";
  capability.freeBytes = 4 * 1024 * 1024;
  const auto root = temp.path() / "objects";
  auto backend = std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4 * 1024 * 1024,
    1024, "reader-window-failure");
  RepoCore core(capability, backend);
  std::size_t windows = 0;
  BOOST_CHECK_THROW(core.commitOriginalPacketReader(source.manifest,
    [&](uint64_t offset, std::size_t length) {
      if (length > ndn::MAX_NDN_PACKET_SIZE && ++windows == 2) {
        throw std::runtime_error("fixture second window failed");
      }
      return source.read(offset, length);
    }), std::runtime_error);
  BOOST_CHECK_EQUAL(windows, 2U);
  BOOST_CHECK(core.list().empty());
  BOOST_CHECK_EQUAL(backend->size(), 0U);
  BOOST_CHECK(std::filesystem::is_empty(root / "staging"));
  // A different operation must be able to reserve the full budget after rollback.
  RepoObjectManifest probe;
  probe.objectName = "/provider/a/kv/capacity-probe";
  probe.objectType = "blob";
  probe.operationId = "capacity-probe";
  probe.generation = 1;
  probe.size = capability.freeBytes;
  probe.sha256 = sha256(std::vector<uint8_t>(probe.size, 8));
  BOOST_CHECK_NO_THROW(core.putRange(probe, {0, 0}, {}));
  BOOST_CHECK(core.abortUserStorageRangesIfOwned(probe));
  const auto stored = core.commitOriginalPacketReader(source.manifest,
    [&](uint64_t offset, std::size_t length) { return source.read(offset, length); });
  BOOST_CHECK_EQUAL(stored.size, source.wire.size());
  BOOST_CHECK(core.getRange(source.manifest.objectName, {0, source.wire.size()}) == source.wire);
}

BOOST_AUTO_TEST_CASE(CompleteOriginalPacketStagingRollsBackAndSurvivesReopen)
{
  TempRoot temp;
  OriginalPacketSource source(180);
  const auto root = temp.path() / "objects";
  {
    FilesystemRepoStoreBackend backend(root.string());
    std::size_t chunks = 0;
    BOOST_CHECK_EXCEPTION(backend.stageOriginalPacketSet(source.manifest,
      [&](uint64_t offset, std::size_t length) {
        BOOST_CHECK_LE(length, 1U << 20);
        if (++chunks == 2) {
          throw std::runtime_error("fixture cancelled during staging");
        }
        return source.read(offset, length);
      }), std::runtime_error, [](const auto& error) {
        return std::string_view(error.what()) == "fixture cancelled during staging";
      });
    BOOST_REQUIRE_EQUAL(chunks, 2U);
    BOOST_CHECK(!backend.has(source.manifest.objectName));
    BOOST_CHECK(std::filesystem::is_empty(root / "staging"));
    backend.stageOriginalPacketSet(source.manifest,
      [&](uint64_t offset, std::size_t length) { return source.read(offset, length); });
    BOOST_CHECK(!backend.has(source.manifest.objectName));
    backend.commitRanges(source.manifest);
  }
  auto reopened = std::make_shared<FilesystemRepoStoreBackend>(root.string());
  StorageCapability capability;
  capability.repoNode = "/repo/a";
  capability.freeBytes = 4U << 20;
  RepoCore core(capability, reopened);
  BOOST_CHECK(core.getManifest(source.manifest.objectName).hasSameMetadata(source.manifest));
  BOOST_CHECK(core.getRange(source.manifest.objectName, {0, source.wire.size()}) == source.wire);
}

BOOST_AUTO_TEST_CASE(CompleteOriginalPacketStageCanBeCommittedAfterReopen)
{
  TempRoot temp;
  OriginalPacketSource source(180);
  const auto root = temp.path() / "objects";
  const auto open = [&] {
    return std::make_shared<FilesystemRepoStoreBackend>(root.string(), 4U << 20, 1U << 20,
      "staging-recovery", FilesystemRecoveryPolicy::KEEP_UNCONFIRMED);
  };
  {
    auto backend = open();
    backend->stageOriginalPacketSet(source.manifest,
      [&](uint64_t offset, std::size_t length) { return source.read(offset, length); });
  }
  {
    auto backend = open();
    BOOST_CHECK(!backend->has(source.manifest.objectName));
    backend->commitRanges(source.manifest);
  }
  StorageCapability capability;
  capability.repoNode = "/repo/a";
  capability.freeBytes = 4U << 20;
  RepoCore core(capability, open());
  BOOST_CHECK(core.getManifest(source.manifest.objectName).hasSameMetadata(source.manifest));
  BOOST_CHECK(core.getRange(source.manifest.objectName, {0, source.wire.size()}) == source.wire);
}

struct OwnedPacketFixture
{
  TempRoot temp;
  ndn::Face face;
  ndn::KeyChain keys{"pib-memory:spec221-owned-node", "tpm-memory:spec221-owned-node"};
  std::vector<std::vector<uint8_t>> packets;
  std::vector<uint8_t> original;
  RepoUserStorageInsertRequest request;
  std::shared_ptr<RepoNode> node;
  std::unique_ptr<ndn_service_framework::ServiceProvider> provider;
  unsigned fetches = 0;
  FilesystemRecoveryPolicy recoveryPolicy;
  uint64_t capacityBytes;

  static uint64_t
  now()
  {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  }

  explicit OwnedPacketFixture(
    FilesystemRecoveryPolicy policy = FilesystemRecoveryPolicy::KEEP_UNCONFIRMED,
    uint64_t capacity = 4U << 20, bool tiered = false)
    : recoveryPolicy(policy)
    , capacityBytes(capacity)
  {
    const auto producer = makeRsaIdentity(keys, ndn::Name("/provider/a"));
    const auto repo = makeRsaIdentity(keys, ndn::Name("/repo/provider"));
    const auto authority = makeRsaIdentity(keys, ndn::Name("/authority"));
    request.operationId = "owned-original";
    request.generation = 1;
    auto& reference = request.reference;
    reference.objectName = "/provider/a/kv/manifest";
    reference.dataPrefix = "/provider/a";
    reference.packetSetMetadata.emplace();
    auto& metadata = *reference.packetSetMetadata;
    metadata.objectName = reference.objectName;
    metadata.objectType = "original-packet-set";
    metadata.packetNames = {reference.objectName, "/provider/a/kv/seg=0",
                            "/provider/a/keys/kv"};
    for (const auto& name : metadata.packetNames) {
      ndn::Data data{ndn::Name(name)};
      const std::vector<uint8_t> content{1, 2, static_cast<uint8_t>(packets.size())};
      data.setContent(ndn::span<const uint8_t>(content.data(), content.size()));
      keys.sign(data, ndn::security::signingByCertificate(producer));
      const auto wire = data.wireEncode();
      packets.emplace_back(wire.begin(), wire.end());
      original.insert(original.end(), wire.begin(), wire.end());
    }
    metadata.size = reference.expectedSize = original.size();
    metadata.sha256 = reference.expectedSha256 = sha256(original);
    open(tiered);
    provider = std::make_unique<ndn_service_framework::ServiceProvider>(
      ndn_service_framework::ServiceProvider::LocalMockTag{}, face, ndn::Name("/group"),
      repo, authority, writeFixedKeychainTrust(temp.path(), {producer, repo, authority}));
    node->registerServices(*provider);
    node->setDataReferenceFetcher([this](const RepoDataReference&) {
      ++fetches;
      return packets;
    });
    const RepoUserStorageGrantRequest grant{1, "owned-grant", "/provider/a",
      reference.objectName, now() + 60000};
    const auto wire = node->handleUserStorageGrant(toBytes(grant.toJson()), "/owner/a");
    const auto granted = RepoUserStorageGrantReply::fromJson(toString(wire));
    request.storageBinding = {1, "/owner/a", grant.grantId, granted.grant.ownerEpoch};
  }

  void
  open(bool tiered = false)
  {
    StorageCapability capability;
    capability.repoNode = "/repo/a";
    capability.repoMode = "persistent";
    capability.freeBytes = capacityBytes;
    std::shared_ptr<RepoStoreBackend> store = std::make_shared<FilesystemRepoStoreBackend>(
      (temp.path() / "objects").string(), capacityBytes, 1024, "owned-node", recoveryPolicy);
    if (tiered) store = makeTieredRepoStore(std::move(store), capacityBytes, "filesystem");
    node = std::make_shared<RepoNode>(ndn::Name("/SERVICE/repo"), capability, std::move(store),
      "/repo/a", "/repo/provider",
      (temp.path() / "metadata.sqlite3").string());
  }

  RepoOperationStatus
  insert()
  {
    const auto response = dispatch(*provider, ndn::Name("/provider/a"),
      makeRepoServiceName(node->servicePrefix(), "INSERT"),
      encodeUserStorageInsertRequest(request), "owned-insert");
    if (!response.getStatus()) {
      throw std::runtime_error(response.getErrorInfo());
    }
    return parseOperationStatusJson(responseString(response));
  }

  void
  useDigestPackets()
  {
    request.schemaVersion = 2;
    original.clear();
    for (auto& wire : packets) {
      ndn::Data packet{ndn::Block(ndn::span<const uint8_t>(wire))};
      keys.sign(packet, ndn::security::signingWithSha256());
      const auto& encoded = packet.wireEncode();
      wire.assign(encoded.begin(), encoded.end());
      original.insert(original.end(), wire.begin(), wire.end());
    }
    auto& reference = request.reference;
    reference.expectedSize = reference.packetSetMetadata->size = original.size();
    reference.expectedSha256 = reference.packetSetMetadata->sha256 = sha256(original);
  }

  void
  useLargeDigestPackets(const ndn::Name& prefix = ndn::Name("/provider/a/kv"))
  {
    request.schemaVersion = 2;
    packets.clear();
    original.clear();
    auto& reference = request.reference;
    auto& metadata = *reference.packetSetMetadata;
    reference.objectName = metadata.objectName = ndn::Name(prefix).append("manifest").toUri();
    metadata.packetNames.clear();
    metadata.packetOffsets = {0};
    const std::vector<uint8_t> content(6144, 0x73);
    for (unsigned i = 0; i < 4096; ++i) {
      const auto name = i == 0 ? ndn::Name(reference.objectName) :
        ndn::Name(prefix).appendSegment(i);
      ndn::Data packet{name};
      packet.setContent(ndn::span<const uint8_t>(content));
      keys.sign(packet, ndn::security::signingWithSha256());
      const auto& wire = packet.wireEncode();
      packets.emplace_back(wire.begin(), wire.end());
      original.insert(original.end(), wire.begin(), wire.end());
      metadata.packetNames.push_back(name.toUri(ndn::name::UriFormat::ALTERNATE));
      metadata.packetOffsets.push_back(original.size());
    }
    metadata.size = reference.expectedSize = original.size();
    metadata.sha256 = reference.expectedSha256 = sha256(original);
    BOOST_REQUIRE_GT(reference.expectedSize, 8U << 20);
    BOOST_REQUIRE_LE(reference.expectedSize, 32U << 20);
  }

  void
  usePacketSpool(bool alterStagedBytes = false)
  {
    class AlteredRangeSource : public detail::DataReferencePacketSource
    {
    public:
      explicit AlteredRangeSource(std::shared_ptr<detail::DataReferencePacketSource> source)
        : m_source(std::move(source))
      {
      }

      std::size_t
      packetCount() const noexcept override
      {
        return m_source->packetCount();
      }

      uint64_t
      totalWireBytes() const override
      {
        return m_source->totalWireBytes();
      }

      std::vector<uint8_t>
      readPacket(std::size_t index) const override
      {
        return m_source->readPacket(index);
      }

      std::vector<uint8_t>
      readRange(uint64_t offset, std::size_t length) const override
      {
        auto bytes = m_source->readRange(offset, length);
        if (offset == 0 && !bytes.empty()) bytes.back() ^= 1;
        return bytes;
      }

    private:
      std::shared_ptr<detail::DataReferencePacketSource> m_source;
    };

    node->setDataReferenceSpoolFetcher([this, alterStagedBytes](const RepoDataReference&)
        -> std::shared_ptr<detail::DataReferencePacketSource> {
      ++fetches;
      auto spool = std::make_shared<detail::FaceDataReferencePacketSpool>(
        packets.size(), original.size());
      for (std::size_t i = packets.size(); i > 0; --i) {
        spool->append(i - 1, packets[i - 1]);
      }
      spool->finalize();
      if (alterStagedBytes) return std::make_shared<AlteredRangeSource>(std::move(spool));
      return spool;
    });
  }

  RepoUserStorageUsage
  usage()
  {
    return RepoUserStorageUsageReply::fromJson(toString(node->handleUserStorageUsage(
      toBytes(RepoUserStorageUsageRequest{}.toJson()), "/owner/a"))).usage;
  }

  RepoUserStorageDeleteReply
  erase(const std::string& owner, const std::string& cleanupId, uint64_t epoch)
  {
    const RepoUserStorageDeleteRequest cleanup{1, cleanupId,
      request.reference.objectName, epoch};
    const auto response = dispatch(*provider, ndn::Name(owner),
      makeRepoServiceName(node->servicePrefix(), "USER_STORAGE_DELETE"),
      toBytes(cleanup.toJson()), cleanupId);
    if (!response.getStatus()) {
      throw std::runtime_error(response.getErrorInfo());
    }
    return RepoUserStorageDeleteReply::fromJson(responseString(response));
  }
};

BOOST_AUTO_TEST_CASE(OwnedInsertValidatesPacketsCommitsClaimAndReopensOriginalWire)
{
  OwnedPacketFixture fixture;
  fixture.usePacketSpool();
  const std::vector<uint8_t> modelBytes{7, 8, 9};
  fixture.node->core().put("/provider/a/model/weights", modelBytes, "artifact-v2-bytes");
  const auto result = fixture.insert();
  BOOST_REQUIRE_MESSAGE(result.state == "DONE", result.message);
  BOOST_CHECK_EQUAL(result.operationId, fixture.request.operationId);
  BOOST_CHECK_EQUAL(result.completedSegments, fixture.packets.size());
  BOOST_CHECK_EQUAL(fixture.fetches, 1U);
  const auto& packetNames = fixture.request.reference.packetSetMetadata->packetNames;
  const auto& child = packetNames.back();
  BOOST_CHECK(fixture.node->hasDataPacket(child));
  BOOST_CHECK(fixture.node->handleFetch(toBytes(child)) == fixture.packets.back());
  const auto& lastWire = fixture.packets.back();
  BOOST_CHECK(fixture.node->handleFetchRange(encodeRangeReadRequest(child,
    {1, lastWire.size() - 1})) == std::vector<uint8_t>(lastWire.begin() + 1, lastWire.end()));
  BOOST_CHECK_THROW(fixture.node->getRange(child, {1, lastWire.size()}), std::out_of_range);
  BOOST_CHECK_EQUAL(parseManifestJson(toString(
    fixture.node->handleManifest(toBytes(child)))).sha256, sha256(fixture.packets.back()));
  const auto entry = parseCatalogEntryJson(toString(
    fixture.node->handleCatalogLookup(toBytes(packetNames.front()))));
  BOOST_CHECK_EQUAL(entry.sourceRepo, "/repo/a");
  BOOST_CHECK(entry.manifest.replicaNodes.empty());
  BOOST_CHECK_NO_THROW(fixture.node->handleCatalogSnapshot());
  BOOST_CHECK_NO_THROW(fixture.node->handleCatalogDelta(encodeCatalogDeltaRequest(0)));
  const auto stored = fixture.node->getManifest(fixture.request.reference.objectName);
  BOOST_CHECK(fixture.node->getRange(stored.objectName, {0, stored.size}) == fixture.original);
  BOOST_CHECK(fixture.node->getRange(fixture.request.reference.objectName,
    {0, stored.size}) == fixture.original);
  BOOST_CHECK(fixture.node->handleFetchRange(encodeRangeReadRequest(
    fixture.request.reference.objectName, {0, stored.size})) == fixture.original);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, stored.size + stored.toJson().size());
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  const auto repeated = fixture.insert();
  BOOST_REQUIRE_MESSAGE(repeated.state == "DONE", repeated.message);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, stored.size + stored.toJson().size());
  fixture.provider.reset();
  fixture.node.reset();
  fixture.open();
  BOOST_CHECK(fixture.node->getRange(stored.objectName, {0, stored.size}) == fixture.original);
  BOOST_CHECK(fixture.node->core().getRange("/provider/a/model/weights", {0, modelBytes.size()})
    == modelBytes);
  const auto listed = RepoUserStorageListReply::fromJson(toString(
    fixture.node->handleUserStorageList(toBytes(RepoUserStorageListRequest{}.toJson()), "/owner/a")));
  BOOST_REQUIRE_EQUAL(listed.objects.size(), 1U);
  BOOST_CHECK(listed.objects.front().state == RepoUserStorageClaimState::COMMITTED);
}

BOOST_AUTO_TEST_CASE(OwnedSpoolPublishesOnceAndConfirmsAmbiguousCommitBeforeClaim)
{
  for (unsigned syncFailures : {0U, 1U, 2U}) {
    BOOST_TEST_CONTEXT("initial directory sync failures=" << syncFailures) {
      OwnedPacketFixture fixture;
      fixture.usePacketSpool();
      const auto directory = fixture.temp.path() / "objects" / "manifests";
      {
        ManifestDirectorySyncProbe probe(directory, syncFailures);
        const auto result = fixture.insert();
        if (syncFailures == 2) {
          BOOST_CHECK_EQUAL(result.state, "FAILED");
          BOOST_CHECK(result.message.find("repo-file-ambiguous-commit") != std::string::npos);
          BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
          BOOST_CHECK_THROW(fixture.node->getManifest(fixture.request.reference.objectName),
                            std::out_of_range);
        }
        else {
          BOOST_REQUIRE_MESSAGE(result.state == "DONE", result.message);
        }
        BOOST_CHECK_EQUAL(probe.count(), syncFailures == 0 ? 1U : 2U);
      }
      {
        ManifestDirectorySyncProbe probe(directory);
        const auto repeated = fixture.insert();
        BOOST_REQUIRE_MESSAGE(repeated.state == "DONE", repeated.message);
        BOOST_CHECK_EQUAL(probe.count(), 1U);
      }
      const auto name = fixture.request.reference.objectName;
      const auto stored = fixture.node->getManifest(name);
      BOOST_CHECK_EQUAL(stored.operationId, fixture.request.operationId);
      BOOST_CHECK_EQUAL(fixture.usage().committedBytes, stored.size + stored.toJson().size());
      fixture.provider.reset();
      fixture.node.reset();
      fixture.open();
      BOOST_CHECK(fixture.node->getRange(name, {0, stored.size}) == fixture.original);
    }
  }
}

BOOST_AUTO_TEST_CASE(OwnedSpoolRejectsStagedBytesThatDifferFromAdmittedPackets)
{
  OwnedPacketFixture fixture;
  fixture.usePacketSpool(true);
  const auto result = fixture.insert();
  BOOST_CHECK_EQUAL(result.state, "FAILED");
  BOOST_CHECK(result.message.find("repo-original-packet-spool-digest-mismatch") !=
              std::string::npos);
  const auto& name = fixture.request.reference.objectName;
  BOOST_CHECK_THROW(fixture.node->getManifest(name), std::out_of_range);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);

  fixture.usePacketSpool();
  const auto repeated = fixture.insert();
  BOOST_REQUIRE_MESSAGE(repeated.state == "DONE", repeated.message);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  fixture.provider.reset();
  fixture.node.reset();
  fixture.open();
  BOOST_CHECK(fixture.node->getRange(name, {0, fixture.original.size()}) == fixture.original);
}

BOOST_AUTO_TEST_CASE(OwnedSpoolRechecksExistingPayloadBeforePublishingAnObject)
{
  for (const bool tiered : {false, true}) {
    BOOST_TEST_CONTEXT("tiered=" << tiered) {
      OwnedPacketFixture fixture(FilesystemRecoveryPolicy::KEEP_UNCONFIRMED, 4U << 20, tiered);
      const auto& reference = fixture.request.reference;
      const auto& digest = reference.expectedSha256;
      const auto payload = fixture.temp.path() / "objects" / "payloads" / "sha256" /
        digest.substr(0, 2) / digest;
      std::filesystem::create_directories(payload.parent_path());
      const auto writePayload = [&](const auto& bytes) {
        std::ofstream output(payload, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        output.close();
        BOOST_REQUIRE(output.good());
      };
      auto altered = fixture.original;
      altered.back() ^= 1;
      writePayload(altered);
      fixture.usePacketSpool(true);

      const auto result = fixture.insert();
      BOOST_CHECK_EQUAL(result.state, "FAILED");
      BOOST_CHECK(result.message.find("repo-original-packet-spool-digest-mismatch") !=
                  std::string::npos);
      BOOST_CHECK_THROW(fixture.node->core().getManifest(reference.objectName), std::out_of_range);
      BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);

      writePayload(fixture.original);
      fixture.usePacketSpool();
      const auto repeated = fixture.insert();
      BOOST_REQUIRE_MESSAGE(repeated.state == "DONE", repeated.message);
      BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
      fixture.provider.reset();
      fixture.node.reset();
      fixture.open(tiered);
      BOOST_CHECK(fixture.node->getRange(reference.objectName, {0, fixture.original.size()}) ==
                  fixture.original);
    }
  }
}

BOOST_AUTO_TEST_CASE(LargeDigestOwnedUploadPreservesOriginalWireAndRecoveryManifest)
{
  OwnedPacketFixture fixture(FilesystemRecoveryPolicy::KEEP_UNCONFIRMED, 64U << 20);
  fixture.useLargeDigestPackets();
  const auto& metadata = *fixture.request.reference.packetSetMetadata;
  fixture.node->setDataReferenceSpoolFetcher([&](const RepoDataReference&) {
    ++fixture.fetches;
    auto spool = std::make_shared<detail::FaceDataReferencePacketSpool>(
      fixture.packets.size(), fixture.original.size());
    for (std::size_t i = 0; i < fixture.packets.size(); ++i)
      spool->append(i, fixture.packets[i]);
    spool->finalize();
    return spool;
  });
  const auto result = fixture.insert();
  BOOST_REQUIRE_MESSAGE(result.state == "DONE", result.message);
  BOOST_CHECK_EQUAL(result.completedSegments, 4096U);
  const auto encoded = encodeUserStorageInsertRequest(fixture.request);
  const auto recovery = fixture.node->handleManifest(encoded, "/provider/a");
  BOOST_CHECK_LE(recovery.size(), 1U << 20);
  const auto stored = parseManifestJson(toString(recovery));
  BOOST_REQUIRE_EQUAL(stored.packetNames.size(), metadata.packetNames.size());
  for (std::size_t i = 0; i < stored.packetNames.size(); ++i)
    BOOST_CHECK(ndn::Name(stored.packetNames[i]) == ndn::Name(metadata.packetNames[i]));
  BOOST_CHECK(fixture.node->getRange(stored.objectName, {0, stored.size}) == fixture.original);
  fixture.provider.reset();
  fixture.node.reset();
  fixture.open();
  BOOST_CHECK(fixture.node->getRange(stored.objectName, {0, stored.size}) == fixture.original);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
}

BOOST_AUTO_TEST_CASE(HashManifestOwnedInsertSupportsBothWireVersionsAndLiveWriterGrant)
{
  OwnedPacketFixture fixture;
  const auto legacy = encodeUserStorageInsertRequest(fixture.request);
  BOOST_REQUIRE_EQUAL(legacy.at(4), '1');
  BOOST_CHECK(encodeUserStorageInsertRequest(decodeUserStorageInsertRequest(legacy)) == legacy);
  fixture.useDigestPackets();
  const auto encoded = encodeUserStorageInsertRequest(fixture.request);
  BOOST_REQUIRE_EQUAL(encoded.at(4), '2');
  BOOST_CHECK_EQUAL(decodeUserStorageInsertRequest(encoded).schemaVersion, 2);
  BOOST_CHECK(encodeUserStorageInsertRequest(decodeUserStorageInsertRequest(encoded)) == encoded);
  fixture.request.schemaVersion = 1;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto originalCharge = fixture.usage().committedBytes;
  fixture.request.schemaVersion = 2;
  auto wrongGrant = fixture.request.storageBinding;
  fixture.request.storageBinding.ownerIdentity = "/owner/other";
  const auto before = fixture.fetches;
  BOOST_CHECK_EQUAL(fixture.insert().state, "FAILED");
  BOOST_CHECK_EQUAL(fixture.fetches, before);
  fixture.request.storageBinding = wrongGrant;
  const auto result = fixture.insert();
  BOOST_REQUIRE_MESSAGE(result.state == "DONE", result.message);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, originalCharge);
  const auto manifest = parseManifestJson(toString(fixture.node->handleManifest(
    encoded, "/provider/a")));
  BOOST_CHECK(fixture.node->getRange(manifest.objectName, {0, manifest.size}) == fixture.original);
  BOOST_CHECK_THROW(fixture.node->handleManifest(encoded, "/provider/other"), std::exception);
  const auto charged = fixture.usage().committedBytes;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, charged);
  fixture.provider.reset();
  fixture.node.reset();
  fixture.open();
  BOOST_CHECK(fixture.node->getRange(manifest.objectName, {0, manifest.size}) == fixture.original);
}

BOOST_AUTO_TEST_CASE(HashManifestOwnedInsertRejectsBadHashWrongNamespaceAndVersion)
{
  {
    OwnedPacketFixture fixture;
    fixture.request.schemaVersion = 2;
    BOOST_CHECK_EQUAL(fixture.insert().state, "DONE");
    BOOST_CHECK_GT(fixture.usage().committedBytes, 0U);
  }
  {
    OwnedPacketFixture fixture;
    fixture.useDigestPackets();
    fixture.packets.back().back() ^= 1;
    BOOST_CHECK_EQUAL(fixture.insert().state, "FAILED");
    BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
    BOOST_CHECK(fixture.node->core().list().empty());
  }
  {
    OwnedPacketFixture fixture;
    fixture.useDigestPackets();
    ndn::Data packet{ndn::Name("/unrelated/producer/object")};
    fixture.keys.sign(packet, ndn::security::signingWithSha256());
    const auto& wire = packet.wireEncode();
    fixture.packets.back().assign(wire.begin(), wire.end());
    fixture.original.clear();
    for (const auto& bytes : fixture.packets)
      fixture.original.insert(fixture.original.end(), bytes.begin(), bytes.end());
    auto& reference = fixture.request.reference;
    reference.expectedSize = reference.packetSetMetadata->size = fixture.original.size();
    reference.expectedSha256 = reference.packetSetMetadata->sha256 = sha256(fixture.original);
    BOOST_CHECK_EQUAL(fixture.insert().state, "FAILED");
    BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  }
  {
    OwnedPacketFixture fixture;
    fixture.useDigestPackets();
    fixture.request.reference.expectedSha256 =
      fixture.request.reference.packetSetMetadata->sha256 = std::string(64, '0');
    BOOST_CHECK_EQUAL(fixture.insert().state, "FAILED");
    BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
    fixture.request.schemaVersion = 3;
    BOOST_CHECK_THROW(encodeUserStorageInsertRequest(fixture.request), std::invalid_argument);
    auto malformed = encodeUserStorageInsertRequest(RepoUserStorageInsertRequest{
      2, "malformed", 1, fixture.request.reference, fixture.request.storageBinding});
    malformed.at(4) = '3';
    BOOST_CHECK_THROW(decodeUserStorageInsertRequest(malformed), std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(StorageWriterSerializesCallbacksAndReleasesChargesAfterFailure)
{
  OwnedPacketFixture fixture;
  const auto caller = std::this_thread::get_id();
  std::thread::id writer;
  RepoNodeTestAccess::write(*fixture.node, 1024, [&] { writer = std::this_thread::get_id(); });
  BOOST_CHECK(writer != caller);
  bool sameWorker = false;
  BOOST_CHECK_THROW(RepoNodeTestAccess::write(*fixture.node, 2048, [&] {
    sameWorker = std::this_thread::get_id() == writer;
    throw std::runtime_error("write failure");
  }), std::runtime_error);
  BOOST_CHECK(sameWorker);
  BOOST_CHECK_EQUAL(RepoNodeTestAccess::storageWriteBytes(*fixture.node), 0U);
  RepoNodeTestAccess::write(*fixture.node, 1024, [&] {
    sameWorker = std::this_thread::get_id() == writer;
  });
  BOOST_CHECK(sameWorker);
  BOOST_CHECK_THROW(RepoNodeTestAccess::write(*fixture.node, (64U << 20) + 1, [] {}),
                    std::length_error);
}

BOOST_AUTO_TEST_CASE(StorageWriterBackpressureCancelsBeforeAdmissionAndDrainsOnStop)
{
  OwnedPacketFixture fixture;
  std::promise<void> entered;
  auto ready = entered.get_future();
  std::promise<void> release;
  const auto released = release.get_future().share();
  auto active = std::async(std::launch::async, [&] {
    RepoNodeTestAccess::write(*fixture.node, 64U << 20, [&] {
      entered.set_value();
      released.wait();
    });
  });
  const auto activeStatus = ready.wait_for(std::chrono::seconds(2));
  std::atomic<bool> executed{false};
  const auto began = std::chrono::steady_clock::now();
  auto waiting = std::async(std::launch::async, [&] {
    try {
      RepoNodeTestAccess::write(*fixture.node, 1024, [&] { executed = true; }, [&] {
        if (std::chrono::steady_clock::now() - began > std::chrono::milliseconds(50))
          throw std::runtime_error("admission cancelled");
      });
      return false;
    }
    catch (const std::runtime_error& error) {
      return std::string(error.what()) == "admission cancelled";
    }
  });
  const auto waitStatus = waiting.wait_for(std::chrono::seconds(2));
  const auto charged = RepoNodeTestAccess::storageWriteBytes(*fixture.node);
  fixture.node->stopOriginalPacketOperations();
  release.set_value();
  active.get();
  BOOST_CHECK(activeStatus == std::future_status::ready);
  BOOST_CHECK(waitStatus == std::future_status::ready);
  BOOST_CHECK(waiting.get());
  BOOST_CHECK_EQUAL(charged, 64U << 20);
  BOOST_CHECK(!executed.load());
  BOOST_CHECK_EQUAL(RepoNodeTestAccess::storageWriteBytes(*fixture.node), 0U);
  BOOST_CHECK_THROW(RepoNodeTestAccess::write(*fixture.node, 1024, [] {}), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(StorageWriterExpiresQueuedWorkWithoutReleasingActiveSource)
{
  using namespace std::chrono_literals;
  OwnedPacketFixture fixture;
  const auto activeDeadline = std::chrono::steady_clock::now() + 300ms;
  std::promise<void> entered;
  auto ready = entered.get_future();
  std::promise<void> release;
  const auto released = release.get_future().share();
  auto active = std::async(std::launch::async, [&] {
    RepoNodeTestAccess::write(*fixture.node, 1024, [&] {
      entered.set_value();
      released.wait();
    }, {}, activeDeadline);
  });
  const auto activeStatus = ready.wait_for(2s);
  const auto deadline = std::chrono::steady_clock::now() + 300ms;
  std::atomic<bool> expiredWasRun{false};
  auto queued = std::async(std::launch::async, [&] {
    try {
      RepoNodeTestAccess::write(*fixture.node, 2048, [&] { expiredWasRun = true; }, [&] {
        if (std::chrono::steady_clock::now() >= deadline) {
          throw std::runtime_error(detail::OWNED_MANIFEST_VALIDATION_DEADLINE);
        }
      }, deadline);
      return false;
    }
    catch (const std::runtime_error& error) {
      return std::string_view(error.what()) == detail::OWNED_MANIFEST_VALIDATION_DEADLINE;
    }
  });
  bool chargedBoth = false;
  while (!chargedBoth && std::chrono::steady_clock::now() < deadline) {
    chargedBoth = RepoNodeTestAccess::storageWriteBytes(*fixture.node) == 3072;
    if (!chargedBoth) std::this_thread::sleep_for(1ms);
  }
  const auto queuedStatus = queued.wait_for(2s);
  const auto remainingCharge = RepoNodeTestAccess::storageWriteBytes(*fixture.node);
  const auto remainingActive = active.wait_for(0ms);
  release.set_value();
  active.get();
  BOOST_CHECK(activeStatus == std::future_status::ready);
  BOOST_CHECK(chargedBoth);
  BOOST_CHECK(queuedStatus == std::future_status::ready);
  BOOST_CHECK(queued.get());
  BOOST_CHECK(!expiredWasRun.load());
  BOOST_CHECK_EQUAL(remainingCharge, 1024U);
  BOOST_CHECK(remainingActive == std::future_status::timeout);
  BOOST_CHECK_EQUAL(RepoNodeTestAccess::storageWriteBytes(*fixture.node), 0U);
}

BOOST_AUTO_TEST_CASE(OwnedInsertStoresHashBoundOpaqueSignatureWithoutApprovingConsumerTrust)
{
  OwnedPacketFixture fixture;
  fixture.packets.back().back() ^= 1;
  fixture.original.clear();
  for (const auto& wire : fixture.packets)
    fixture.original.insert(fixture.original.end(), wire.begin(), wire.end());
  auto& reference = fixture.request.reference;
  reference.expectedSha256 = reference.packetSetMetadata->sha256 = sha256(fixture.original);
  const auto producer = fixture.keys.getPib().getIdentity(ndn::Name("/provider/a"))
    .getDefaultKey().getDefaultCertificate();
  const ndn::Data invalid{ndn::Block(ndn::span<const uint8_t>(fixture.packets.back()))};
  BOOST_REQUIRE(!ndn::security::verifySignature(invalid, producer));
  const auto result = fixture.insert();
  BOOST_REQUIRE_MESSAGE(result.state == "DONE", result.message);
  const auto stored = fixture.node->getDataPacket(reference.packetSetMetadata->packetNames.back());
  BOOST_CHECK(stored == fixture.packets.back());
  const ndn::Data retrieved{ndn::Block(ndn::span<const uint8_t>(stored))};
  BOOST_CHECK(!ndn::security::verifySignature(retrieved, producer));
}

BOOST_AUTO_TEST_CASE(OwnedInsertRejectsHashBoundIncorrectPacketOffsets)
{
  OwnedPacketFixture fixture;
  auto& offsets = fixture.request.reference.packetSetMetadata->packetOffsets;
  offsets = {0};
  for (const auto& wire : fixture.packets)
    offsets.push_back(offsets.back() + wire.size());
  ++offsets[1];
  const auto result = fixture.insert();
  BOOST_CHECK_EQUAL(result.state, "FAILED");
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK(fixture.node->core().list().empty());
}

BOOST_AUTO_TEST_CASE(OwnedInsertFetchesIndependentObjectsConcurrentlyBeforeSerializedCommit)
{
  OwnedPacketFixture fixture;
  auto other = fixture.request;
  other.operationId = "concurrent-other";
  auto& reference = other.reference;
  reference.objectName = "/provider/a/concurrent/root";
  reference.packetSetMetadata->objectName = reference.objectName;
  reference.packetSetMetadata->packetNames = {reference.objectName};
  ndn::Data data{ndn::Name(reference.objectName)};
  fixture.keys.sign(data, ndn::security::signingWithSha256());
  const auto& wire = data.wireEncode();
  const std::vector<uint8_t> otherBytes(wire.begin(), wire.end());
  reference.expectedSize = reference.packetSetMetadata->size = otherBytes.size();
  reference.expectedSha256 = reference.packetSetMetadata->sha256 = sha256(otherBytes);
  const RepoUserStorageGrantRequest grant{1, "concurrent-grant", "/provider/a",
    reference.objectName, fixture.now() + 60000};
  const auto granted = RepoUserStorageGrantReply::fromJson(toString(
    fixture.node->handleUserStorageGrant(toBytes(grant.toJson()), "/owner/a")));
  other.storageBinding = {1, "/owner/a", grant.grantId, granted.grant.ownerEpoch};

  std::promise<void> firstEntered;
  std::promise<void> bothEntered;
  auto firstReady = firstEntered.get_future();
  auto bothReady = bothEntered.get_future();
  std::promise<void> release;
  const auto released = release.get_future().share();
  std::atomic<unsigned> entered{0};
  fixture.node->setDataReferenceFetcher([&](const RepoDataReference& requested) {
    const auto count = entered.fetch_add(1) + 1;
    if (count == 1) firstEntered.set_value();
    if (count == 2) bothEntered.set_value();
    if (released.wait_for(std::chrono::seconds(3)) != std::future_status::ready)
      throw std::runtime_error("concurrent fetch fixture release timed out");
    return requested.objectName == reference.objectName
      ? std::vector<std::vector<uint8_t>>{otherBytes} : fixture.packets;
  });
  auto first = std::async(std::launch::async, [&] { return fixture.insert(); });
  const auto firstStatus = firstReady.wait_for(std::chrono::seconds(2));
  auto second = std::async(std::launch::async, [&] {
    const auto reply = dispatch(*fixture.provider, ndn::Name("/provider/a"),
      makeRepoServiceName(fixture.node->servicePrefix(), "INSERT"),
      encodeUserStorageInsertRequest(other), "concurrent-other-request");
    if (!reply.getStatus()) throw std::runtime_error(reply.getErrorInfo());
    return parseOperationStatusJson(responseString(reply));
  });
  const auto bothStatus = bothReady.wait_for(std::chrono::seconds(2));
  release.set_value();
  const auto firstResult = first.get();
  const auto secondResult = second.get();
  BOOST_CHECK(firstStatus == std::future_status::ready);
  BOOST_CHECK(bothStatus == std::future_status::ready);
  BOOST_REQUIRE_MESSAGE(firstResult.state == "DONE", firstResult.message);
  BOOST_REQUIRE_MESSAGE(secondResult.state == "DONE", secondResult.message);
  BOOST_CHECK(fixture.node->getRange(fixture.request.reference.objectName,
    {0, fixture.original.size()}) == fixture.original);
  BOOST_CHECK(fixture.node->getRange(reference.objectName, {0, otherBytes.size()}) == otherBytes);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  const auto firstManifest = fixture.node->getManifest(fixture.request.reference.objectName);
  const auto secondManifest = fixture.node->getManifest(reference.objectName);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes,
    fixture.original.size() + firstManifest.toJson().size() +
    otherBytes.size() + secondManifest.toJson().size());
}

BOOST_AUTO_TEST_CASE(LargeOwnedPacketSetReadsOriginalWireAndRechecksDeletion)
{
  OwnedPacketFixture fixture;
  auto& reference = fixture.request.reference;
  auto& metadata = *reference.packetSetMetadata;
  metadata.packetNames.clear();
  metadata.packetOffsets = {0};
  fixture.packets.clear();
  fixture.original.clear();
  const auto certificate = fixture.keys.getPib().getIdentity(ndn::Name("/provider/a"))
    .getDefaultKey().getDefaultCertificate();
  constexpr std::size_t PACKET_COUNT = 1000;
  for (std::size_t i = 0; i < PACKET_COUNT; ++i) {
    const auto name = i == 0 ? ndn::Name(reference.objectName) :
      ndn::Name("/provider/a/kv").append(std::string(64, 'a')).append("packets")
        .append(std::string(64, 'b')).appendSegment(i - 1);
    ndn::Data data(name);
    const std::vector<uint8_t> content(8, static_cast<uint8_t>(i));
    data.setContent(ndn::span<const uint8_t>(content.data(), content.size()));
    fixture.keys.sign(data, ndn::security::signingByCertificate(certificate));
    const auto& wire = data.wireEncode();
    metadata.packetNames.push_back(name.toUri(ndn::name::UriFormat::ALTERNATE));
    fixture.packets.emplace_back(wire.begin(), wire.end());
    fixture.original.insert(fixture.original.end(), wire.begin(), wire.end());
    metadata.packetOffsets.push_back(fixture.original.size());
  }
  metadata.size = reference.expectedSize = fixture.original.size();
  metadata.sha256 = reference.expectedSha256 = sha256(fixture.original);
  const auto result = fixture.insert();
  BOOST_REQUIRE_MESSAGE(result.state == "DONE", result.message);
  const auto charged = fixture.usage().committedBytes;
  const auto began = std::chrono::steady_clock::now();
  bool exact = true;
  for (std::size_t i = 0; i < PACKET_COUNT; ++i) {
    const ndn::Interest interest(ndn::Name(metadata.packetNames[i]));
    exact = (fixture.node->getDataPacket(interest) == fixture.packets[i]) && exact;
  }
  const auto seconds = std::chrono::duration<double>(
    std::chrono::steady_clock::now() - began).count();
  BOOST_TEST_MESSAGE("SPEC221_ORIGINAL_PACKET_READ packets=" << PACKET_COUNT
    << " wireBytes=" << fixture.original.size() << " wallSeconds=" << seconds);
  BOOST_CHECK(exact);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, charged);
  const auto proof = RepoCorePacketIndexTestAccess::measure(fixture.node->core());
  BOOST_CHECK_EQUAL(proof.first, 1U);
  BOOST_CHECK_LE(proof.second, 8U * 1024U * 1024U);
  const auto stored = fixture.node->getManifest(reference.objectName);
  auto aliased = stored;
  aliased.packetNames[2] = ndn::Name(aliased.packetNames[1])
    .toUri(ndn::name::UriFormat::ALTERNATE);
  BOOST_REQUIRE_NE(aliased.packetNames[1], aliased.packetNames[2]);
  BOOST_CHECK_THROW(RepoCorePacketIndexTestAccess::validate(fixture.node->core(), aliased),
                    std::invalid_argument);
  auto mixedSpelling = stored;
  const ndn::Name member(mixedSpelling.packetNames[2]);
  const auto canonicalParent = member.getPrefix(-1).toUri(ndn::name::UriFormat::CANONICAL);
  mixedSpelling.packetNames[2] = canonicalParent + "/" +
    member[-1].toUri(ndn::name::UriFormat::ALTERNATE);
  BOOST_CHECK_THROW(RepoCorePacketIndexTestAccess::validate(fixture.node->core(), mixedSpelling),
                    std::invalid_argument);
  for (unsigned mutation = 0; mutation < 3; ++mutation) {
    auto changed = stored;
    if (mutation == 0) ++changed.size;
    if (mutation == 1) changed.objectName += "/different";
    if (mutation == 2) changed.objectType = "ndn-data-wire";
    BOOST_CHECK_THROW(RepoCorePacketIndexTestAccess::validate(fixture.node->core(), changed),
                      std::invalid_argument);
  }
  auto changed = stored;
  changed.packetOffsets[500] = changed.packetOffsets[499];
  BOOST_REQUIRE_EQUAL(changed.toJson().size(), stored.toJson().size());
  const auto directory = fixture.temp.path() / "objects" / "manifests";
  const auto manifestFile = std::filesystem::directory_iterator(directory)->path();
  {
    std::ofstream output(manifestFile, std::ios::binary | std::ios::trunc);
    output << changed.toJson();
  }
  BOOST_CHECK_THROW(fixture.node->getDataPacket(ndn::Interest(ndn::Name(reference.objectName))),
                    std::invalid_argument);
  {
    std::ofstream output(manifestFile, std::ios::binary | std::ios::trunc);
    output << stored.toJson();
  }
  BOOST_CHECK(fixture.node->getDataPacket(ndn::Interest(ndn::Name(reference.objectName))) ==
              fixture.packets.front());
  BOOST_REQUIRE_EQUAL(fixture.erase("/owner/a", "large-reader-cleanup",
    fixture.request.storageBinding.ownerEpoch).state, "DELETED");
  BOOST_CHECK_THROW(fixture.node->getDataPacket(ndn::Interest(ndn::Name(reference.objectName))),
                    std::exception);
}

BOOST_AUTO_TEST_CASE(SparsePacketSegmentsRetainExactWireAcrossRestart)
{
  OwnedPacketFixture fixture;
  auto& reference = fixture.request.reference;
  auto& metadata = *reference.packetSetMetadata;
  metadata.packetNames.clear();
  metadata.packetOffsets = {0};
  fixture.packets.clear();
  fixture.original.clear();
  const auto certificate = fixture.keys.getPib().getIdentity(ndn::Name("/provider/a"))
    .getDefaultKey().getDefaultCertificate();
  const auto prefix = ndn::Name("/provider/a/kv/sparse/version-1");
  const std::vector<uint8_t> wideZero{0, 0};
  const std::vector<uint8_t> nonNumeric{0, 0, 0};
  const std::vector<ndn::Name> names = {
    ndn::Name(reference.objectName), ndn::Name(prefix).appendSegment(0),
    ndn::Name(prefix).appendSegment(7),
    ndn::Name(prefix).appendSegment(std::numeric_limits<uint64_t>::max()),
    ndn::Name("/provider/a/kv/another/version-1").appendSegment(7),
    ndn::Name(prefix).append("unsegmented"),
    ndn::Name(prefix).append(ndn::name::Component(ndn::tlv::SegmentNameComponent,
      ndn::span<const uint8_t>(wideZero))),
    ndn::Name(prefix).append(ndn::name::Component(ndn::tlv::SegmentNameComponent,
      ndn::span<const uint8_t>(nonNumeric)))};
  for (size_t i = 0; i < names.size(); ++i) {
    ndn::Data packet(names[i]);
    packet.setContent(toBytes("packet-" + std::to_string(i)));
    fixture.keys.sign(packet, ndn::security::signingByCertificate(certificate));
    const auto& wire = packet.wireEncode();
    metadata.packetNames.push_back(i == 0 ? reference.objectName : names[i].toUri(i % 2 == 0
      ? ndn::name::UriFormat::CANONICAL : ndn::name::UriFormat::ALTERNATE));
    fixture.packets.emplace_back(wire.begin(), wire.end());
    fixture.original.insert(fixture.original.end(), wire.begin(), wire.end());
    metadata.packetOffsets.push_back(fixture.original.size());
  }
  metadata.size = reference.expectedSize = fixture.original.size();
  metadata.sha256 = reference.expectedSha256 = sha256(fixture.original);
  const auto inserted = fixture.insert();
  BOOST_REQUIRE_MESSAGE(inserted.state == "DONE", inserted.message);
  for (unsigned pass = 0; pass < 2; ++pass) {
    if (pass == 1) {
      fixture.provider.reset();
      fixture.node.reset();
      fixture.open();
    }
    // A fresh instance must resolve a nonroot packet before any root read warms its proof.
    const std::vector<std::size_t> selected{3, 6, 2, 1, 4};
    std::vector<ndn::Interest> interests;
    for (const auto i : selected) interests.emplace_back(names[i]);
    const auto batch = fixture.node->core().tryGetDataPacketBatch(interests,
      [](const RepoObjectManifest&) { return true; }, [] {});
    BOOST_REQUIRE(batch);
    BOOST_REQUIRE_EQUAL(batch->size(), selected.size());
    for (std::size_t i = 0; i < selected.size(); ++i) {
      const auto& wire = batch->at(i).wireEncode();
      BOOST_CHECK(std::vector<uint8_t>(wire.begin(), wire.end()) == fixture.packets[selected[i]]);
    }
    interests.emplace_back(names[7]);
    BOOST_CHECK(!fixture.node->core().tryGetDataPacketBatch(interests,
      [](const RepoObjectManifest&) { return true; }, [] {}));
    interests.back() = ndn::Interest(ndn::Name("/provider/a/other-batch").appendSegment(0));
    BOOST_CHECK(!fixture.node->core().tryGetDataPacketBatch(interests,
      [](const RepoObjectManifest&) { return true; }, [] {}));
    BOOST_CHECK(fixture.node->getDataPacket(ndn::Interest(names[3])) == fixture.packets[3]);
    for (size_t i = 0; i < names.size(); ++i) {
      BOOST_CHECK(fixture.node->getDataPacket(ndn::Interest(names[i])) == fixture.packets[i]);
      BOOST_CHECK_THROW(fixture.node->core().getDataPacket(names[i].toUri(),
        [](const auto&) { return false; }), std::exception);
    }
    BOOST_CHECK_THROW(fixture.node->getDataPacket(ndn::Interest(
      ndn::Name(prefix).appendSegment(8))), std::exception);
  }
}

BOOST_AUTO_TEST_CASE(PacketIndexProofsHaveFixedEntryAndByteBounds)
{
  TempRoot temp;
  StorageCapability capability;
  capability.freeBytes = 1024 * 1024;
  RepoCore core(capability,
    makeFilesystemRepoStore((temp.path() / "objects").string(), 1024 * 1024, 1024));
  for (unsigned i = 0; i < 25; ++i) {
    RepoObjectManifest index;
    index.objectName = ndn::Name("/producer/index").appendNumber(i)
      .toUri(ndn::name::UriFormat::CANONICAL);
    index.objectType = "original-packet-set";
    index.size = 200;
    index.packetNames = {index.objectName, ndn::Name(index.objectName).appendSegment(0)
      .toUri(ndn::name::UriFormat::CANONICAL)};
    index.packetOffsets = {0, 100, 200};
    RepoCorePacketIndexTestAccess::validate(core, index);
    const auto proof = RepoCorePacketIndexTestAccess::measure(core);
    BOOST_CHECK_LE(proof.first, 16U);
    BOOST_CHECK_LE(proof.second, 8U * 1024U * 1024U);
  }
  const auto before = RepoCorePacketIndexTestAccess::measure(core);
  RepoObjectManifest large;
  large.objectType = "original-packet-set";
  large.packetOffsets = {0};
  for (unsigned i = 0; i < 2200; ++i) {
    large.packetNames.push_back(ndn::Name("/producer").append(std::string(4000, 'a'))
      .appendSegment(i).toUri(ndn::name::UriFormat::CANONICAL));
    large.packetOffsets.push_back(large.packetOffsets.back() + 5000);
  }
  large.objectName = large.packetNames.front();
  large.size = large.packetOffsets.back();
  RepoCorePacketIndexTestAccess::validate(core, large);
  BOOST_CHECK(RepoCorePacketIndexTestAccess::measure(core) == before);
}

BOOST_AUTO_TEST_CASE(OwnedManifestReadbackBindsAuthenticatedWriterGrantAndPhysicalPacketTuple)
{
  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto query = encodeUserStorageInsertRequest(fixture.request);
  const auto stored = parseManifestJson(toString(fixture.node->handleManifest(query, "/provider/a")));
  BOOST_CHECK_EQUAL(stored.generation, fixture.request.generation);
  BOOST_CHECK_EQUAL(stored.sha256, fixture.request.reference.expectedSha256);
  BOOST_CHECK_THROW(fixture.node->handleManifest(query), std::runtime_error);
  BOOST_CHECK_THROW(fixture.node->handleManifest(query, "/owner/a"), std::runtime_error);
  auto changed = fixture.request;
  ++changed.generation;
  BOOST_CHECK_THROW(fixture.node->handleManifest(encodeUserStorageInsertRequest(changed),
    "/provider/a"), std::runtime_error);
  changed = fixture.request;
  changed.operationId += "-other";
  BOOST_CHECK_THROW(fixture.node->handleManifest(encodeUserStorageInsertRequest(changed),
    "/provider/a"), std::runtime_error);
  changed = fixture.request;
  changed.storageBinding.ownerIdentity = "/owner/b";
  BOOST_CHECK_THROW(fixture.node->handleManifest(encodeUserStorageInsertRequest(changed),
    "/provider/a"), std::exception);
  changed = fixture.request;
  auto& names = changed.reference.packetSetMetadata->packetNames;
  std::swap(names[1], names[2]);
  BOOST_CHECK_THROW(fixture.node->handleManifest(encodeUserStorageInsertRequest(changed),
    "/provider/a"), std::runtime_error);
  const auto charged = fixture.usage().committedBytes;
  const RepoUserStorageGrantRequest renewal{1, "renewed-writer-grant", "/provider/a",
    fixture.request.reference.objectName, fixture.now() + 60000};
  const auto renewed = RepoUserStorageGrantReply::fromJson(toString(
    fixture.node->handleUserStorageGrant(toBytes(renewal.toJson()), "/owner/a")));
  fixture.request.operationId = "renewed-writer-operation";
  fixture.request.storageBinding.grantId = renewal.grantId;
  fixture.request.storageBinding.ownerEpoch = renewed.grant.ownerEpoch;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto renewedManifest = parseManifestJson(toString(fixture.node->handleManifest(
    encodeUserStorageInsertRequest(fixture.request), "/provider/a")));
  BOOST_CHECK_EQUAL(renewedManifest.operationId, stored.operationId);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, charged);
  BOOST_CHECK_EQUAL(fixture.erase("/owner/a", "manifest-cleanup",
    fixture.request.storageBinding.ownerEpoch).state, "DELETED");
  BOOST_CHECK_THROW(fixture.node->handleManifest(query, "/provider/a"), std::exception);
}

BOOST_AUTO_TEST_CASE(ExactOwnerClaimUsesCurrentAuthenticatedObject)
{
  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto name = fixture.request.reference.objectName;
  const auto query = detail::encodeExactOwnerClaimQuery(name);
  const auto service = makeRepoServiceName(fixture.node->servicePrefix(), "USER_STORAGE_LIST");
  const auto lookup = [&](const ndn::Name& owner, const std::string& request) {
    const auto response = dispatch(*fixture.provider, owner, service, toBytes(request), "exact");
    BOOST_REQUIRE_MESSAGE(response.getStatus(), response.getErrorInfo());
    return RepoUserStorageListReply::fromJson(responseString(response));
  };
  const auto result = lookup(ndn::Name("/owner/a"), query);
  BOOST_REQUIRE_EQUAL(result.objects.size(), 1U);
  BOOST_CHECK(result.nextAfterObjectName.empty());
  BOOST_CHECK_EQUAL(result.objects.front().object.objectName, name);
  BOOST_CHECK_EQUAL(result.objects.front().object.wireSha256, fixture.request.reference.expectedSha256);
  BOOST_CHECK(lookup(ndn::Name("/owner/b"), query).objects.empty());
  BOOST_CHECK(lookup(ndn::Name("/owner/a"), detail::encodeExactOwnerClaimQuery(name + "/child"))
                .objects.empty());
  const auto compact = detail::encodeExactOwnerClaimQuery(name, true);
  const auto compactResponse = dispatch(*fixture.provider, ndn::Name("/owner/a"), service,
                                        toBytes(compact), "compact");
  BOOST_REQUIRE_MESSAGE(compactResponse.getStatus(), compactResponse.getErrorInfo());
  const auto compactWire = responseString(compactResponse);
  const auto separator = compactWire.find('\n');
  BOOST_REQUIRE_NE(separator, std::string::npos);
  BOOST_REQUIRE_GT(compactWire.size() - separator, 66U);
  BOOST_CHECK_EQUAL(compactWire.substr(0, separator), result.toJson());
  const auto stored = fixture.node->core().getManifest(name);
  BOOST_CHECK_EQUAL(compactWire.substr(separator + 1, 64), sha256(toBytes(stored.toJson())));
  const auto header = parseManifestJson(compactWire.substr(separator + 66));
  BOOST_CHECK(header.packetNames.empty());
  BOOST_CHECK(header.packetOffsets.empty());
  BOOST_CHECK_EQUAL(header.segmentCount, stored.segmentCount);
  BOOST_CHECK(lookup(ndn::Name("/owner/b"), compact).objects.empty());
  BOOST_CHECK_EXCEPTION(RepoUserStorageListRequest::fromJson(query), std::invalid_argument,
    [](const auto& error) {
      return std::string_view(error.what()) == "artifact-json-invalid: object keys do not match schema";
    });
  BOOST_CHECK_THROW(detail::decodeExactOwnerClaimQuery(
    "{\"schemaVersion\":2,\"objectName\":\"/provider/a/kv/manifest\",\"limit\":1}"),
    std::invalid_argument);
  BOOST_REQUIRE_EQUAL(fixture.erase("/owner/a", "exact-cleanup",
    fixture.request.storageBinding.ownerEpoch).state, "DELETED");
  BOOST_CHECK(lookup(ndn::Name("/owner/a"), query).objects.empty());
  BOOST_CHECK(lookup(ndn::Name("/owner/a"), compact).objects.empty());
}

BOOST_AUTO_TEST_CASE(CompactOwnedManifestQueryHasBoundedCanonicalFraming)
{
  RepoOperationStatus status;
  status.operationId = "retry";
  status.state = "DONE";
  const auto durableOperation = std::string("first-\"commit");
  const auto statusWire = detail::encodeManifestInsertStatus(status, durableOperation);
  BOOST_CHECK_EQUAL(parseOperationStatusJson(statusWire).operationId, status.operationId);
  BOOST_CHECK_EQUAL(detail::extractCommittedManifestOperationId(statusWire), durableOperation);
  BOOST_CHECK_EQUAL(detail::encodeManifestInsertStatus(status, {}), status.toJson());
  status.state = "FAILED";
  BOOST_CHECK_EQUAL(detail::encodeManifestInsertStatus(status, durableOperation), status.toJson());

  OwnedPacketFixture fixture;
  detail::OwnedManifestQuery query(fixture.request);
  const auto wire = detail::encodeOwnedManifestQuery(query);
  BOOST_CHECK_LT(wire.size(), 2048U);
  BOOST_CHECK(detail::encodeOwnedManifestQuery(detail::decodeOwnedManifestQuery(wire)) == wire);
  auto large = fixture.request;
  large.reference.packetSetMetadata->packetNames.resize(4096, "/provider/a/very/long/name");
  BOOST_CHECK(detail::encodeOwnedManifestQuery(detail::OwnedManifestQuery(large)) == wire);
  auto changed = wire;
  changed.push_back(0);
  BOOST_CHECK_THROW(detail::decodeOwnedManifestQuery(changed), std::invalid_argument);
  changed = wire;
  changed[4] = '2';
  BOOST_CHECK_THROW(detail::decodeOwnedManifestQuery(changed), std::invalid_argument);
  changed = wire;
  changed.insert(changed.begin() + 6, '0');
  BOOST_CHECK_THROW(detail::decodeOwnedManifestQuery(changed), std::invalid_argument);
  changed = wire;
  changed.pop_back();
  BOOST_CHECK_THROW(detail::decodeOwnedManifestQuery(changed), std::invalid_argument);
  BOOST_CHECK_THROW(detail::decodeOwnedManifestQuery(toBytes("RPOM1\n99999999999999999999\n")),
                    std::invalid_argument);
  BOOST_CHECK_THROW(detail::decodeOwnedManifestQuery(std::vector<uint8_t>(32769, 'x')),
                    std::invalid_argument);
  query.manifestSha256 = sha256(fixture.original);
  const auto digestWire = detail::encodeOwnedManifestQuery(query);
  BOOST_CHECK_EQUAL(detail::decodeOwnedManifestQuery(digestWire).manifestSha256,
                    query.manifestSha256);
  query.manifestSha256 = "bad";
  BOOST_CHECK_THROW(detail::encodeOwnedManifestQuery(query), std::exception);
  query = detail::OwnedManifestQuery(fixture.request);
  query.operationId.resize(257, 'x');
  BOOST_CHECK_THROW(detail::encodeOwnedManifestQuery(query), std::invalid_argument);
  query = detail::OwnedManifestQuery(fixture.request);
  query.expectedSize = REPO_USER_STORAGE_OBJECT_MAX_BYTES + 1;
  BOOST_CHECK_THROW(detail::encodeOwnedManifestQuery(query), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(CompactOwnedManifestRetainsWriterGrantAndCommittedTupleAdmission)
{
  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto legacy = fixture.node->handleManifest(
    encodeUserStorageInsertRequest(fixture.request), "/provider/a");
  const detail::OwnedManifestQuery query(fixture.request);
  const auto encoded = detail::encodeOwnedManifestQuery(query);
  const auto response = dispatch(*fixture.provider, ndn::Name("/provider/a"),
    makeRepoServiceName(fixture.node->servicePrefix(), "MANIFEST"), encoded, "compact-manifest");
  BOOST_REQUIRE(response.getStatus());
  BOOST_CHECK_EQUAL(responseString(response), toString(legacy));
  for (const auto& writer : {"", "/owner/a", "/provider/other"}) {
    BOOST_CHECK_THROW(fixture.node->handleManifest(encoded, writer), std::exception);
  }
  for (unsigned mutation = 0; mutation < 7; ++mutation) {
    auto changed = query;
    if (mutation == 0) ++changed.generation;
    if (mutation == 1) changed.operationId += "-other";
    if (mutation == 2) changed.storageBinding.ownerIdentity = "/owner/b";
    if (mutation == 3) changed.storageBinding.grantId += "-other";
    if (mutation == 4) ++changed.storageBinding.ownerEpoch;
    if (mutation == 5) ++changed.expectedSize;
    if (mutation == 6) changed.expectedSha256 = std::string(64, '0');
    BOOST_CHECK_THROW(fixture.node->handleManifest(detail::encodeOwnedManifestQuery(changed),
      "/provider/a"), std::exception);
  }
  SqliteArtifactMetadataStore journal((fixture.temp.path() / "metadata.sqlite3").string());
  const auto now = fixture.now();
  journal.grantUserStorage("/owner/a", "/repo/a", "expired-query-grant", "/provider/a",
    query.objectName, now - 1, now - 1000);
  auto expired = query;
  expired.storageBinding.grantId = "expired-query-grant";
  BOOST_CHECK_EXCEPTION(fixture.node->handleManifest(detail::encodeOwnedManifestQuery(expired),
    "/provider/a"), std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "repo-user-storage-grant-expired";
    });
}

BOOST_AUTO_TEST_CASE(CompactManifestDigestDetectsSameSizeMetadataMutation)
{
  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  detail::OwnedManifestQuery query(fixture.request);
  const auto original = fixture.node->handleManifest(detail::encodeOwnedManifestQuery(query),
                                                    "/provider/a");
  query.manifestSha256 = sha256(original);
  const auto confirmation = detail::encodeOwnedManifestQuery(query);
  BOOST_CHECK_EQUAL(toString(fixture.node->handleManifest(confirmation, "/provider/a")),
                    query.manifestSha256);
  auto changed = parseManifestJson(toString(original));
  ++changed.replicationFactor;
  BOOST_REQUIRE_EQUAL(changed.toJson().size(), original.size());
  const auto root = fixture.temp.path() / "objects" / "manifests";
  const auto path = std::filesystem::directory_iterator(root)->path();
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << changed.toJson();
  }
  BOOST_CHECK_EXCEPTION(fixture.node->handleManifest(confirmation, "/provider/a"),
    std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "repo-owned-manifest-changed";
    });
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << toString(original);
  }
  BOOST_CHECK_EQUAL(toString(fixture.node->handleManifest(confirmation, "/provider/a")),
                    query.manifestSha256);
}

BOOST_AUTO_TEST_CASE(CompactManifestConfirmationChecksPhysicalBytesRestartAndDeletion)
{
  OwnedPacketFixture fixture(FilesystemRecoveryPolicy::KEEP_UNCONFIRMED, 4U << 20, true);
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  detail::OwnedManifestQuery query(fixture.request);
  query.manifestSha256 = sha256(fixture.node->handleManifest(
    detail::encodeOwnedManifestQuery(query), "/provider/a"));
  const auto confirmation = detail::encodeOwnedManifestQuery(query);
  const RepoByteRange fullRange{0, fixture.original.size()};
  const auto storedName = fixture.node->core().getManifest(query.objectName).objectName;
  BOOST_REQUIRE(fixture.node->core().getRange(storedName, fullRange) == fixture.original);
  const auto cacheHits = fixture.node->core().cacheStatus().hits;
  BOOST_REQUIRE(fixture.node->core().getRange(storedName, fullRange) == fixture.original);
  BOOST_REQUIRE_GT(fixture.node->core().cacheStatus().hits, cacheHits);
  const auto payload = fixture.temp.path() / "objects" / "payloads" / "sha256" /
    query.expectedSha256.substr(0, 2) / query.expectedSha256;
  auto corrupt = fixture.original;
  corrupt.back() ^= 1;
  {
    std::ofstream output(payload, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(corrupt.data()), corrupt.size());
  }
  BOOST_CHECK_EXCEPTION(fixture.node->handleManifest(confirmation, "/provider/a"),
    std::runtime_error, [](const auto& error) {
      return std::string_view(error.what()) ==
        "repo-artifact-byte-verification-failed: stored bytes do not match full reference digest";
    });
  {
    std::ofstream output(payload, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(fixture.original.data()), fixture.original.size());
  }
  fixture.provider.reset();
  fixture.node.reset();
  fixture.open(true);
  BOOST_CHECK_EQUAL(toString(fixture.node->handleManifest(confirmation, "/provider/a")),
                    query.manifestSha256);
  const RepoUserStorageDeleteRequest cleanup{1, "compact-confirm-delete", query.objectName,
                                            query.storageBinding.ownerEpoch};
  const auto erased = RepoUserStorageDeleteReply::fromJson(toString(
    fixture.node->handleUserStorageDelete(toBytes(cleanup.toJson()), "/owner/a")));
  BOOST_REQUIRE_EQUAL(erased.state, "DELETED");
  BOOST_CHECK_THROW(fixture.node->handleManifest(confirmation, "/provider/a"), std::exception);
}

BOOST_AUTO_TEST_CASE(OwnedManifestConfirmationRechecksDeleteAfterReadingCommittedBytes)
{
  class PausedRangeStore final : public RepoStoreBackend
  {
  public:
    explicit PausedRangeStore(const std::filesystem::path& path)
      : files(path.string(), 4U << 20, 1024, "owned-node",
              FilesystemRecoveryPolicy::KEEP_UNCONFIRMED)
    {
    }

    void put(const RepoObjectManifest& manifest, std::vector<uint8_t> bytes) override
    { files.put(manifest, std::move(bytes)); }
    void putManifest(const RepoObjectManifest& manifest) override { files.putManifest(manifest); }
    StoredObject get(const std::string& name) const override { return files.get(name); }
    bool has(const std::string& name) const override { return files.has(name); }
    bool erase(const std::string& name) override { return files.erase(name); }
    size_t size() const override { return files.size(); }
    uint64_t usedBytes() const override { return files.usedBytes(); }
    std::vector<RepoObjectManifest> listManifests() const override { return files.listManifests(); }
    RepoObjectManifest getManifest(const std::string& name) const override
    { return files.getManifest(name); }
    RepoObjectMetadataProbe probeObjectMetadata(const std::string& name) const override
    { return files.probeObjectMetadata(name); }
    bool supportsRange() const noexcept override { return true; }
    bool supportsManifestLookup() const noexcept override { return true; }
    bool supportsConcurrentCommittedReads() const noexcept override { return true; }
    bool supportsUserStorageRecovery() const noexcept override { return true; }
    bool canRemoveUserStorageObject(const RepoUserStorageObject& expected) const override
    { return files.canRemoveUserStorageObject(expected); }
    bool confirmUserStorageRemoval(const RepoUserStorageObject& expected) override
    { return files.confirmUserStorageRemoval(expected); }

    std::vector<uint8_t> getRange(const std::string& name, RepoByteRange range) const override
    {
      auto bytes = files.getRange(name, range);
      if (appendTrailingByte) bytes.push_back(0);
      if (auto pause = std::exchange(afterRead, {}))
        pause();
      return bytes;
    }

    FilesystemRepoStoreBackend files;
    mutable std::function<void()> afterRead;
    bool appendTrailingByte = false;
  };

  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  detail::OwnedManifestQuery query(fixture.request);
  query.manifestSha256 = sha256(fixture.node->handleManifest(
    detail::encodeOwnedManifestQuery(query), "/provider/a"));
  const auto confirmation = detail::encodeOwnedManifestQuery(query);
  fixture.provider.reset();
  fixture.node.reset();
  auto store = std::make_shared<PausedRangeStore>(fixture.temp.path() / "objects");
  StorageCapability capability;
  capability.repoNode = "/repo/a";
  capability.repoMode = "persistent";
  capability.freeBytes = fixture.capacityBytes;
  fixture.node = std::make_shared<RepoNode>(ndn::Name("/SERVICE/repo"), capability, store,
    "/repo/a", "/repo/provider", (fixture.temp.path() / "metadata.sqlite3").string());
  BOOST_REQUIRE_EQUAL(toString(fixture.node->handleManifest(confirmation, "/provider/a")),
                      query.manifestSha256);

  using namespace std::chrono_literals;
  store->appendTrailingByte = true;
  const auto badLength = [] (const auto& error) {
    return std::string_view(error.what()) == "repo-original-packet-length-mismatch";
  };
  BOOST_CHECK_EXCEPTION(fixture.node->getDataPacket("/provider/a/kv/seg=0"), std::runtime_error,
                        badLength);
  ndn::Interest prefix(ndn::Name("/provider/a/kv"));
  prefix.setCanBePrefix(true);
  BOOST_CHECK_EXCEPTION(fixture.node->getDataPacket(prefix), std::runtime_error, badLength);
  store->appendTrailingByte = false;
  std::promise<void> rangeChecked;
  auto reachedRead = rangeChecked.get_future();
  std::promise<void> resume;
  auto resumeRead = resume.get_future();
  store->afterRead = [&] {
    rangeChecked.set_value();
    resumeRead.wait();
  };
  auto confirming = std::async(std::launch::async, [&] {
    return fixture.node->handleManifest(confirmation, "/provider/a");
  });
  const auto readState = reachedRead.wait_for(3s);
  if (readState != std::future_status::ready) {
    resume.set_value();
    confirming.wait();
    BOOST_FAIL("confirmation did not reach the authoritative range read");
    return;
  }
  auto deleting = std::async(std::launch::async, [&] {
    const RepoUserStorageDeleteRequest cleanup{1, "overlapping-delete", query.objectName,
                                              query.storageBinding.ownerEpoch};
    return RepoUserStorageDeleteReply::fromJson(toString(
      fixture.node->handleUserStorageDelete(toBytes(cleanup.toJson()), "/owner/a")));
  });
  const bool deletedWhileReading = deleting.wait_for(3s) == std::future_status::ready;
  resume.set_value();
  BOOST_CHECK(deletedWhileReading);
  BOOST_CHECK_EQUAL(deleting.get().state, "DELETED");
  BOOST_CHECK_EXCEPTION(confirming.get(), std::runtime_error, [](const auto& error) {
    return std::string_view(error.what()) == "repo-user-storage-deleted";
  });
  BOOST_CHECK(!store->has(query.objectName));
}

BOOST_AUTO_TEST_CASE(OwnedInsertRejectsHashAndWrongGrantBeforePhysicalCommit)
{
  OwnedPacketFixture fixture;
  fixture.packets.back().back() ^= 1;
  auto failed = fixture.insert();
  BOOST_CHECK_EQUAL(failed.state, "FAILED");
  BOOST_CHECK(failed.message.find("sha256") != std::string::npos);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK(fixture.node->core().list().empty());
  fixture.request.storageBinding.ownerIdentity = "/owner/b";
  const auto fetches = fixture.fetches;
  failed = fixture.insert();
  BOOST_CHECK_EQUAL(failed.state, "FAILED");
  BOOST_CHECK_EQUAL(fixture.fetches, fetches);
  BOOST_CHECK(fixture.node->core().list().empty());
}

BOOST_AUTO_TEST_CASE(OwnedInsertRechecksGrantAfterFetchingAndStopsBeforeMutation)
{
  OwnedPacketFixture fixture;
  const RepoUserStorageGrantRequest shortGrant{1, "short-grant", "/provider/a",
    fixture.request.reference.objectName, fixture.now() + 100};
  const auto granted = RepoUserStorageGrantReply::fromJson(toString(
    fixture.node->handleUserStorageGrant(toBytes(shortGrant.toJson()), "/owner/a")));
  fixture.request.storageBinding.grantId = shortGrant.grantId;
  fixture.request.storageBinding.ownerEpoch = granted.grant.ownerEpoch;
  fixture.node->setDataReferenceFetcher([&](const RepoDataReference&) {
    ++fixture.fetches;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    return fixture.packets;
  });
  const auto failed = fixture.insert();
  BOOST_CHECK_EQUAL(failed.state, "FAILED");
  BOOST_CHECK_EQUAL(fixture.fetches, 1U);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK(fixture.node->core().list().empty());
  fixture.node->stopOriginalPacketOperations();
  const auto stopped = fixture.insert();
  BOOST_CHECK_EQUAL(stopped.state, "FAILED");
  BOOST_CHECK(stopped.message.find("shutting-down") != std::string::npos);
  BOOST_CHECK_EQUAL(fixture.fetches, 1U);
}

BOOST_AUTO_TEST_CASE(OwnedInsertRespectsFundedQuotaBeforePublishingOriginalPackets)
{
  OwnedPacketFixture fixture;
  const RepoUserStorageGrantRequest fill{1, "fill-grant", "/provider/a",
    "/provider/a/funded-write", fixture.now() + 60000};
  const auto granted = RepoUserStorageGrantReply::fromJson(toString(
    fixture.node->handleUserStorageGrant(toBytes(fill.toJson()), "/owner/a")));
  SqliteArtifactMetadataStore journal((fixture.temp.path() / "metadata.sqlite3").string());
  journal.reconcileUserStorageInventory("/repo/a", {}, granted.grant.createdAtMs);
  // Seed a funded but unfinished write; no physical durability is claimed for it.
  for (unsigned index = 0; index < 99; ++index) {
    const auto id = "funded-" + std::to_string(index);
    const RepoUserStorageObject item{fill.objectName + "/" + std::to_string(index),
      std::string(64, 'a'), 1, REPO_USER_STORAGE_OBJECT_MAX_BYTES - 1, 1};
    (void)journal.grantUserStorage("/owner/a", "/repo/a", id, "/provider/a", item.objectName,
      granted.grant.expiresAtMs, granted.grant.createdAtMs);
    (void)journal.reserveUserStorage("/provider/a", "/repo/a", "/owner/a", id, id, item,
      granted.grant.createdAtMs);
  }
  const RepoUserStorageObject funded{fill.objectName, std::string(64, 'a'), 1,
    REPO_USER_STORAGE_OBJECT_MAX_BYTES - 128, 1};
  journal.reserveUserStorage("/provider/a", "/repo/a", "/owner/a", fill.grantId,
    "funded-write", funded, granted.grant.createdAtMs);
  const auto before = fixture.usage();
  const auto failed = fixture.insert();
  BOOST_CHECK_EQUAL(failed.state, "FAILED");
  BOOST_CHECK(failed.message.find("quota") != std::string::npos ||
    failed.message.find("QUOTA") != std::string::npos);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, before.reservedBytes);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  BOOST_CHECK(fixture.node->core().list().empty());
}

BOOST_AUTO_TEST_CASE(OwnedInsertRestartCancelsOnlyPhysicallyConfirmedAbsentReservation)
{
  OwnedPacketFixture fixture;
  const auto operation = fixture.request.operationId;
  const auto& reference = fixture.request.reference;
  {
    SqliteArtifactMetadataStore journal((fixture.temp.path() / "metadata.sqlite3").string());
    BOOST_REQUIRE(journal.reconcileUserStorageInventory("/repo/a", {}, fixture.now()).ready);
    const RepoUserStorageObject reserved{reference.objectName, reference.expectedSha256,
      fixture.request.generation, reference.expectedSize, 64};
    journal.reserveUserStorage("/provider/a", "/repo/a", "/owner/a",
      fixture.request.storageBinding.grantId, operation, reserved, fixture.now());
    BOOST_CHECK_GT(fixture.usage().reservedBytes, 0U);
  }
  fixture.provider.reset();
  fixture.node.reset();
  {
    DirectoryFsyncFailureScope failure;
    BOOST_CHECK_THROW(fixture.open(), std::exception);
  }
  {
    SqliteArtifactMetadataStore journal((fixture.temp.path() / "metadata.sqlite3").string());
    const auto pending = journal.lookupUserStorageWrite("/repo/a", "/owner/a", operation);
    BOOST_REQUIRE(pending);
    BOOST_CHECK(pending->state == RepoUserStorageWriteState::RESERVED);
    BOOST_CHECK_GT(pending->reservedBytes, 0U);
  }
  fixture.open();
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  {
    SqliteArtifactMetadataStore journal((fixture.temp.path() / "metadata.sqlite3").string());
    const auto previous = journal.lookupUserStorageWrite("/repo/a", "/owner/a", operation);
    BOOST_REQUIRE(previous);
    BOOST_CHECK(previous->state == RepoUserStorageWriteState::CANCELLED);
    BOOST_CHECK(journal.pendingUserStorageWrites("/repo/a").empty());
  }
  // The cancelled operation remains terminal; the next attempt has its own ID.
  const auto replay = fixture.node->insertWirePackets(fixture.request, fixture.packets, "/provider/a");
  BOOST_CHECK_EQUAL(replay.state, "FAILED");
  fixture.request.operationId = "owned-original-retry";
  const auto retried = fixture.node->insertWirePackets(fixture.request, fixture.packets, "/provider/a");
  BOOST_REQUIRE_MESSAGE(retried.state == "DONE", retried.message);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK_GT(fixture.usage().committedBytes, 0U);
  fixture.node.reset();
  fixture.open();
  for (std::size_t i = 0; i < fixture.packets.size(); ++i) {
    const auto name = reference.packetSetMetadata->packetNames.at(i);
    BOOST_CHECK(fixture.node->getDataPacket(ndn::Interest(ndn::Name(name))) == fixture.packets[i]);
  }
}

BOOST_AUTO_TEST_CASE(OwnedInsertRestartRetainsReservationWhenUnknownStagingRemains)
{
  OwnedPacketFixture fixture;
  const auto& reference = fixture.request.reference;
  {
    SqliteArtifactMetadataStore journal((fixture.temp.path() / "metadata.sqlite3").string());
    BOOST_REQUIRE(journal.reconcileUserStorageInventory("/repo/a", {}, fixture.now()).ready);
    const RepoUserStorageObject reserved{reference.objectName, reference.expectedSha256,
      fixture.request.generation, reference.expectedSize, 64};
    journal.reserveUserStorage("/provider/a", "/repo/a", "/owner/a",
      fixture.request.storageBinding.grantId, fixture.request.operationId, reserved, fixture.now());
  }
  const auto charged = fixture.usage().reservedBytes;
  const auto stage = fixture.temp.path() / "objects/staging" /
    (reference.expectedSha256 + ".99.part");
  {
    std::ofstream output(stage);
    output << "unknown restart staging";
    BOOST_REQUIRE(output.good());
  }
  fixture.provider.reset();
  fixture.node.reset();
  fixture.open();
  BOOST_CHECK(std::filesystem::exists(stage));
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, charged);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  fixture.request.operationId = "owned-original-blocked-retry";
  const auto blocked = fixture.node->insertWirePackets(fixture.request, fixture.packets, "/provider/a");
  BOOST_CHECK_EQUAL(blocked.state, "FAILED");
  BOOST_CHECK_EQUAL(blocked.message, "repo-user-storage-reconciliation-required");
  BOOST_CHECK(fixture.node->core().list().empty());
  BOOST_CHECK(std::filesystem::exists(stage));
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, charged);
}

BOOST_AUTO_TEST_CASE(OwnedInsertRestartRecoversPhysicalCommitBeforeClaimPublication)
{
  OwnedPacketFixture fixture;
  auto manifest = *fixture.request.reference.packetSetMetadata;
  manifest.objectName = ndn::Name(manifest.objectName).toUri(ndn::name::UriFormat::CANONICAL);
  manifest.dataPrefix = ndn::Name("/provider/a").toUri(ndn::name::UriFormat::CANONICAL);
  manifest.generation = fixture.request.generation;
  manifest.operationId = fixture.request.operationId;
  manifest.segmentCount = fixture.packets.size();
  manifest.packetOffsets = {0};
  for (std::size_t i = 0; i < fixture.packets.size(); ++i) {
    manifest.packetNames[i] = ndn::Name(manifest.packetNames[i])
      .toUri(ndn::name::UriFormat::CANONICAL);
    manifest.packetOffsets.push_back(manifest.packetOffsets.back() + fixture.packets[i].size());
  }
  {
    SqliteArtifactMetadataStore journal((fixture.temp.path() / "metadata.sqlite3").string());
    journal.reconcileUserStorageInventory("/repo/a", {}, fixture.now());
    const RepoUserStorageObject reserved{fixture.request.reference.objectName,
      manifest.sha256, manifest.generation, manifest.size, manifest.toJson().size()};
    journal.reserveUserStorage("/provider/a", "/repo/a", "/owner/a",
      fixture.request.storageBinding.grantId, manifest.operationId, reserved, fixture.now());
    fixture.node->core().commitOriginalPacketReader(manifest,
      [&](uint64_t offset, std::size_t length) {
        return std::vector<uint8_t>(fixture.original.begin() + offset,
          fixture.original.begin() + offset + length);
      });
    BOOST_CHECK_THROW(fixture.node->getManifest(manifest.objectName), std::out_of_range);
    BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
    BOOST_CHECK_GT(fixture.usage().reservedBytes, 0U);
  }
  fixture.provider.reset();
  fixture.node.reset();
  {
    DirectoryFsyncFailureScope failure;
    BOOST_CHECK_THROW(fixture.open(), std::exception);
  }
  {
    SqliteArtifactMetadataStore journal((fixture.temp.path() / "metadata.sqlite3").string());
    const auto usage = journal.userStorageUsage("/owner/a", "/repo/a");
    BOOST_CHECK_EQUAL(usage.committedBytes, 0U);
    BOOST_CHECK_GT(usage.reservedBytes, 0U);
  }
  fixture.open();
  BOOST_CHECK(fixture.node->getRange(manifest.objectName, {0, manifest.size}) == fixture.original);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes,
    manifest.size + fixture.node->getManifest(manifest.objectName).toJson().size());
}

BOOST_AUTO_TEST_CASE(OwnedSpoolLeavesWorkerFreeAndClaimHiddenDuringFinalVerification)
{
  using namespace std::chrono_literals;
  OwnedPacketFixture fixture;
  const auto& name = fixture.request.reference.objectName;
  std::promise<void> published;
  auto reached = published.get_future();
  std::promise<void> resume;
  auto resumeRead = resume.get_future();
  auto writing = std::async(std::launch::async, [&] {
    const auto handler = std::this_thread::get_id();
    bool paused = false;
    return RepoNodeTestAccess::insertOwnedSpool(*fixture.node, fixture.request,
      fixture.packets.size(), [&](std::size_t index) { return fixture.packets.at(index); },
      [&](uint64_t offset, std::size_t length) {
        return std::vector<uint8_t>(fixture.original.begin() + offset,
                                    fixture.original.begin() + offset + length);
      }, [&] {
        if (std::this_thread::get_id() == handler && !paused && fixture.node->core().has(name)) {
          paused = true;
          published.set_value();
          resumeRead.wait();
        }
      });
  });
  if (reached.wait_for(3s) != std::future_status::ready) {
    resume.set_value();
    const auto result = writing.get();
    BOOST_FAIL("owned write did not reach verification on the handler: " << result.message);
    return;
  }
  auto queued = std::async(std::launch::async, [&] {
    RepoNodeTestAccess::write(*fixture.node, 1024, [] {});
  });
  const auto freeWorker = queued.wait_for(3s) == std::future_status::ready;
  BOOST_CHECK_THROW(fixture.node->getManifest(name), std::out_of_range);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  BOOST_CHECK_GT(fixture.usage().reservedBytes, 0U);
  fixture.node->stopOriginalPacketOperations();
  resume.set_value();
  BOOST_CHECK(freeWorker);
  queued.get();
  const auto failed = writing.get();
  BOOST_CHECK_EQUAL(failed.state, "FAILED");
  BOOST_CHECK_EQUAL(failed.message, "repo-original-packet-insert-shutting-down");
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);

  fixture.provider.reset();
  fixture.node.reset();
  fixture.open();
  BOOST_CHECK(fixture.node->getRange(name, {0, fixture.original.size()}) == fixture.original);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK_GT(fixture.usage().committedBytes, fixture.original.size());
}

BOOST_AUTO_TEST_CASE(ManifestWriteWithStaleProofRemainsHiddenAfterReopen)
{
  OwnedPacketFixture fixture;
  const auto name = fixture.request.reference.objectName;
  const RepoUserStorageAdmission admission{
    RepoUserStorageAdmissionMode::MANIFEST_V1, std::array<uint8_t, 32>{}};
  const auto handler = std::this_thread::get_id();
  const auto failed = RepoNodeTestAccess::insertOwnedSpool(*fixture.node, fixture.request,
    fixture.packets.size(), [&](std::size_t index) { return fixture.packets.at(index); },
    [&](uint64_t offset, std::size_t length) {
      return std::vector<uint8_t>(fixture.original.begin() + offset,
                                  fixture.original.begin() + offset + length);
    }, [&] {
      if (std::this_thread::get_id() == handler && fixture.node->core().has(name))
        throw std::runtime_error("test-proof-expired-after-physical-commit");
    }, admission);
  BOOST_REQUIRE_EQUAL(failed.state, "FAILED");
  BOOST_CHECK_EQUAL(failed.message, "test-proof-expired-after-physical-commit");
  BOOST_REQUIRE(fixture.node->core().has(name));
  fixture.provider.reset();
  fixture.node.reset();
  fixture.open();
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  BOOST_CHECK_GT(fixture.usage().reservedBytes, 0U);
  const auto& first = fixture.packets.front();
  const ndn::Data packet{ndn::Block(ndn::span<const uint8_t>(first))};
  BOOST_CHECK_THROW(fixture.node->getDataPacket(ndn::Interest(packet.getName())), std::exception);
  BOOST_CHECK_THROW(fixture.node->getDataPacket(ndn::Interest(packet.getFullName())), std::exception);
  const auto& child = fixture.request.reference.packetSetMetadata->packetNames.back();
  BOOST_CHECK(!fixture.node->hasDataPacket(child));
  BOOST_CHECK_THROW(fixture.node->getDataPacket(child), std::runtime_error);
  BOOST_CHECK_THROW(fixture.node->get(child), std::out_of_range);
  BOOST_CHECK_THROW(fixture.node->handleFetch(toBytes(child)), std::out_of_range);
  BOOST_CHECK_THROW(fixture.node->handleManifest(toBytes(child)), std::out_of_range);
  BOOST_CHECK_THROW(fixture.node->handleCatalogLookup(toBytes(child)), std::out_of_range);
  const RepoUserStorageDeleteRequest cleanup{1, "cleanup", name,
    fixture.request.storageBinding.ownerEpoch};
  const auto erased = RepoUserStorageDeleteReply::fromJson(toString(
    fixture.node->handleUserStorageDelete(toBytes(cleanup.toJson()), "/owner/a")));
  BOOST_CHECK_EQUAL(erased.state, "DELETED");
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK(!fixture.node->core().has(name));
}

BOOST_AUTO_TEST_CASE(LargeOriginalStorageRestartChecksPendingAndCorruptBytes)
{
  OwnedPacketFixture fixture(FilesystemRecoveryPolicy::KEEP_UNCONFIRMED, 64U << 20);
  fixture.useLargeDigestPackets();
  const auto& reference = fixture.request.reference;
  const RepoUserStorageAdmission admission{
    RepoUserStorageAdmissionMode::MANIFEST_V1, std::array<uint8_t, 32>{}};
  const auto submit = [&](const std::function<void()>& requireCurrent) {
    return RepoNodeTestAccess::insertOwnedSpool(*fixture.node, fixture.request,
      fixture.packets.size(), [&](std::size_t index) { return fixture.packets.at(index); },
      [&](uint64_t offset, std::size_t length) {
        return std::vector<uint8_t>(fixture.original.begin() + offset,
                                    fixture.original.begin() + offset + length);
      }, requireCurrent, admission);
  };

  const auto handler = std::this_thread::get_id();
  const auto failed = submit([&] {
    if (std::this_thread::get_id() == handler && fixture.node->core().has(reference.objectName))
      throw std::runtime_error("test-proof-expired-after-physical-commit");
  });
  BOOST_REQUIRE_EQUAL(failed.state, "FAILED");
  BOOST_REQUIRE_EQUAL(failed.message, "test-proof-expired-after-physical-commit");
  BOOST_REQUIRE(fixture.node->core().has(reference.objectName));
  fixture.provider.reset();
  fixture.node.reset();
  BOOST_TEST_MESSAGE("repo restart pending begin");
  fixture.open();
  BOOST_TEST_MESSAGE("repo restart pending end");

  const ndn::Data first{ndn::Block(ndn::span<const uint8_t>(fixture.packets.front()))};
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  BOOST_CHECK_GT(fixture.usage().reservedBytes, fixture.original.size());
  BOOST_CHECK_THROW(fixture.node->getDataPacket(ndn::Interest(first.getName())), std::exception);
  BOOST_CHECK_THROW(fixture.node->getDataPacket(ndn::Interest(first.getFullName())), std::exception);
  const RepoUserStorageDeleteRequest cleanup{1, "large-restart-cleanup", reference.objectName,
    fixture.request.storageBinding.ownerEpoch};
  const auto erased = RepoUserStorageDeleteReply::fromJson(toString(
    fixture.node->handleUserStorageDelete(toBytes(cleanup.toJson()), "/owner/a")));
  BOOST_REQUIRE_EQUAL(erased.state, "DELETED");
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);

  fixture.request.operationId = "large-restart-companion-write";
  fixture.useLargeDigestPackets(ndn::Name("/provider/a/kv-companion"));
  const RepoUserStorageGrantRequest companionGrant{1, "large-restart-companion-grant",
    "/provider/a", reference.objectName, OwnedPacketFixture::now() + 60000};
  const auto companionGranted = RepoUserStorageGrantReply::fromJson(toString(
    fixture.node->handleUserStorageGrant(toBytes(companionGrant.toJson()), "/owner/a")));
  fixture.request.storageBinding = {1, "/owner/a", companionGrant.grantId,
    companionGranted.grant.ownerEpoch};
  const auto companionName = reference.objectName;
  const auto companionDigest = reference.expectedSha256;
  const auto companionLastByte = fixture.original.back();
  const auto companionWire = fixture.packets.front();
  const ndn::Data companionFirst{ndn::Block(ndn::span<const uint8_t>(companionWire))};
  const auto companionWritten = submit([] {});
  BOOST_REQUIRE_MESSAGE(companionWritten.state == "DONE", companionWritten.message);

  fixture.request.operationId = "large-restart-new-write";
  fixture.useLargeDigestPackets(ndn::Name("/provider/a/kv-committed"));
  const RepoUserStorageGrantRequest grant{1, "large-restart-grant", "/provider/a",
    reference.objectName, OwnedPacketFixture::now() + 60000};
  const auto granted = RepoUserStorageGrantReply::fromJson(toString(
    fixture.node->handleUserStorageGrant(toBytes(grant.toJson()), "/owner/a")));
  fixture.request.storageBinding = {1, "/owner/a", grant.grantId, granted.grant.ownerEpoch};
  const ndn::Data committedFirst{ndn::Block(ndn::span<const uint8_t>(fixture.packets.front()))};
  const auto written = submit([] {});
  BOOST_REQUIRE_MESSAGE(written.state == "DONE", written.message);
  fixture.node.reset();
  BOOST_TEST_MESSAGE("repo restart committed begin");
  fixture.open();
  BOOST_TEST_MESSAGE("repo restart committed end");
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK_GT(fixture.usage().committedBytes, fixture.original.size());
  BOOST_CHECK(fixture.node->getRange(reference.objectName, {0, reference.expectedSize}) ==
              fixture.original);
  BOOST_CHECK(fixture.node->getDataPacket(ndn::Interest(committedFirst.getFullName())) ==
              fixture.packets.front());
  BOOST_CHECK(fixture.node->getDataPacket(ndn::Interest(companionFirst.getFullName())) ==
              companionWire);
  fixture.node.reset();

  const auto checkCorruptObject = [&](const std::string& name, const std::string& digest,
                                      uint8_t lastByte) {
    const auto payload = fixture.temp.path() / "objects" / "payloads" / "sha256" /
      digest.substr(0, 2) / digest;
    const auto replaceLastByte = [&](uint8_t value) {
      std::fstream stream(payload, std::ios::binary | std::ios::in | std::ios::out);
      stream.seekp(-1, std::ios::end);
      stream.write(reinterpret_cast<const char*>(&value), sizeof(value));
      stream.close();
      BOOST_REQUIRE(stream);
    };
    replaceLastByte(lastByte ^ 1);
    BOOST_CHECK_EXCEPTION(fixture.open(), std::runtime_error, [&](const auto& error) {
      const std::string_view message(error.what());
      constexpr std::string_view reason =
        "repo-artifact-byte-verification-failed: stored bytes do not match full reference digest: ";
      return message.compare(0, reason.size(), reason) == 0 &&
             ndn::Name(std::string(message.substr(reason.size()))) == ndn::Name(name);
    });
    BOOST_CHECK(!fixture.node);
    replaceLastByte(lastByte);
  };
  BOOST_TEST_MESSAGE("repo restart corrupt begin");
  checkCorruptObject(reference.objectName, reference.expectedSha256, fixture.original.back());
  checkCorruptObject(companionName, companionDigest, companionLastByte);
  BOOST_TEST_MESSAGE("repo restart corrupt end");

  fixture.open();
  BOOST_CHECK(fixture.node->getRange(reference.objectName, {0, reference.expectedSize}) ==
              fixture.original);
  BOOST_CHECK(fixture.node->getDataPacket(ndn::Interest(companionFirst.getFullName())) ==
              companionWire);
}

BOOST_AUTO_TEST_CASE(ManifestWriteKeepsCommitWhenReceiptProofBecomesStale)
{
  OwnedPacketFixture fixture;
  const auto name = fixture.request.reference.objectName;
  const RepoUserStorageAdmission admission{
    RepoUserStorageAdmissionMode::MANIFEST_V1, std::array<uint8_t, 32>{}};
  const SqliteArtifactMetadataStore observer(
    (fixture.temp.path() / "metadata.sqlite3").string(), false);
  const auto result = RepoNodeTestAccess::insertOwnedSpool(*fixture.node, fixture.request,
    fixture.packets.size(), [&](std::size_t index) { return fixture.packets.at(index); },
    [&](uint64_t offset, std::size_t length) {
      return std::vector<uint8_t>(fixture.original.begin() + offset,
                                  fixture.original.begin() + offset + length);
    }, [&] {
      if (observer.lookupCurrentUserStorageClaim("/owner/a", "/repo/a", name))
        throw std::runtime_error("test-proof-expired-after-owner-commit");
    }, admission);
  BOOST_REQUIRE_EQUAL(result.state, "UNKNOWN");
  BOOST_CHECK_EQUAL(result.message, "repo-user-storage-commit-receipt-no-longer-current");
  BOOST_REQUIRE(observer.lookupCurrentUserStorageClaim("/owner/a", "/repo/a", name));
  fixture.provider.reset();
  fixture.node.reset();
  fixture.open();
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK_GT(fixture.usage().committedBytes, fixture.original.size());
  for (const auto& wire : fixture.packets) {
    const ndn::Data packet{ndn::Block(ndn::span<const uint8_t>(wire))};
    BOOST_CHECK(fixture.node->getDataPacket(ndn::Interest(packet.getName())) == wire);
    BOOST_CHECK(fixture.node->getDataPacket(ndn::Interest(packet.getFullName())) == wire);
  }
}

BOOST_AUTO_TEST_CASE(OwnedInsertResultsAreAbsentFromUnscopedStatus)
{
  OwnedPacketFixture fixture;
  const auto queryStatus = [&](const std::string& requester) {
    const auto response = dispatch(*fixture.provider, ndn::Name(requester),
      makeRepoServiceName(fixture.node->servicePrefix(), "STATUS"),
      encodeStatusRequest(fixture.request.operationId), "unscoped-status");
    BOOST_REQUIRE(response.getStatus());
    const auto status = parseOperationStatusJson(responseString(response));
    BOOST_CHECK_EQUAL(status.operation, "UNKNOWN");
    BOOST_CHECK_EQUAL(status.state, "UNKNOWN");
    BOOST_CHECK(status.objectName.empty());
  };
  const auto grantId = fixture.request.storageBinding.grantId;
  fixture.request.storageBinding.grantId = "missing-grant";
  BOOST_CHECK_EQUAL(fixture.insert().state, "FAILED");
  queryStatus("/owner/b");
  fixture.request.storageBinding.grantId = grantId;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  queryStatus("/owner/b");
  queryStatus("/provider/a");
  BOOST_CHECK_GT(fixture.usage().committedBytes, 0U);
}

BOOST_AUTO_TEST_CASE(OwnerCleanupRemovesCanonicalPacketIndexOnlyAfterDurableConfirmation)
{
  OwnedPacketFixture fixture;
  const auto stored = fixture.insert();
  BOOST_REQUIRE_MESSAGE(stored.state == "DONE", stored.message);
  const auto charged = fixture.usage().committedBytes;
  const auto epoch = fixture.request.storageBinding.ownerEpoch;
  BOOST_CHECK_THROW(fixture.erase("/owner/b", "foreign-cleanup", epoch), std::runtime_error);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, charged);
  const auto erased = fixture.erase("/owner/a", "cleanup", epoch);
  BOOST_CHECK_EQUAL(erased.state, "DELETED");
  BOOST_CHECK_EQUAL(erased.releasedBytes, charged);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  BOOST_CHECK(fixture.node->core().list().empty());
  BOOST_CHECK_EQUAL(fixture.erase("/owner/a", "cleanup", epoch).releasedBytes, 0U);
  const auto replay = fixture.insert();
  BOOST_CHECK_EQUAL(replay.state, "FAILED");
  BOOST_CHECK(fixture.node->core().list().empty());
}

BOOST_AUTO_TEST_CASE(OwnerCleanupPreservesAnotherOwnersIdenticalOriginalPackets)
{
  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto epochA = fixture.request.storageBinding.ownerEpoch;
  const RepoUserStorageGrantRequest grant{1, "owner-b-grant", "/provider/a",
    fixture.request.reference.objectName, fixture.now() + 60000};
  const auto granted = RepoUserStorageGrantReply::fromJson(toString(
    fixture.node->handleUserStorageGrant(toBytes(grant.toJson()), "/owner/b")));
  fixture.request.storageBinding = {1, "/owner/b", grant.grantId, granted.grant.ownerEpoch};
  fixture.request.operationId = "owner-b-original";
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto root = fixture.request.reference.objectName;
  BOOST_CHECK_EQUAL(fixture.erase("/owner/a", "cleanup-a", epochA).state, "DELETED");
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  BOOST_CHECK(fixture.node->core().has(root));
  BOOST_CHECK(fixture.node->getRange(root, {0, fixture.original.size()}) == fixture.original);
  BOOST_CHECK_EQUAL(fixture.erase("/owner/b", "cleanup-b", granted.grant.ownerEpoch).state,
    "DELETED");
  BOOST_CHECK(fixture.node->core().list().empty());
}

BOOST_AUTO_TEST_CASE(OwnerCleanupRetainsChargeOnDirectoryFailureAndResumesAfterRestart)
{
  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto charge = fixture.usage().committedBytes;
  {
    DirectoryFsyncFailureScope failure;
    BOOST_CHECK_THROW(fixture.erase("/owner/a", "restart-cleanup",
      fixture.request.storageBinding.ownerEpoch), std::runtime_error);
  }
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, charge);
  BOOST_CHECK_THROW(fixture.node->getManifest(fixture.request.reference.objectName),
    std::exception);
  fixture.provider.reset();
  fixture.node.reset();
  fixture.open();
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
  BOOST_CHECK(fixture.node->core().list().empty());
}

BOOST_AUTO_TEST_CASE(OwnerCleanupLeavesUntrackedStagePendingAcrossRestart)
{
  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto charge = fixture.usage().committedBytes;
  const auto stage = fixture.temp.path() / "objects" / "staging" /
    (fixture.request.reference.expectedSha256 + ".99.part");
  {
    std::ofstream output(stage);
    output << "untracked stage";
    BOOST_REQUIRE(output.good());
  }
  const auto epoch = fixture.request.storageBinding.ownerEpoch;
  const auto pending = fixture.erase("/owner/a", "stage-cleanup", epoch);
  BOOST_CHECK_EQUAL(pending.state, "PENDING");
  BOOST_CHECK_EQUAL(pending.releasedBytes, 0U);
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, charge);
  fixture.provider.reset();
  fixture.node.reset();
  fixture.open();
  BOOST_CHECK(std::filesystem::exists(stage));
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, charge);
  // This deliberately created fixture file has no production ownership proof.
  BOOST_REQUIRE(std::filesystem::remove(stage));
  const RepoUserStorageDeleteRequest cleanup{1, "stage-cleanup",
    fixture.request.reference.objectName, epoch};
  const auto erased = RepoUserStorageDeleteReply::fromJson(toString(
    fixture.node->handleUserStorageDelete(toBytes(cleanup.toJson()), "/owner/a")));
  BOOST_CHECK_EQUAL(erased.state, "DELETED");
  BOOST_CHECK_EQUAL(fixture.usage().committedBytes, 0U);
}

BOOST_AUTO_TEST_CASE(PersistentOriginalReadUsesAcceptedHolderAndStandardInterestMatching)
{
  OwnedPacketFixture fixture;
  const auto keyName = fixture.request.reference.packetSetMetadata->packetNames.back();
  fixture.node->core().putDataPacket(keyName, fixture.packets.back());
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto& wire = fixture.packets.back();
  const ndn::Data packet(ndn::Block(ndn::span<const uint8_t>(wire.data(), wire.size())));
  // SegmentFetcher sets CanBePrefix even when its probe identifies a full Data Name.
  ndn::Interest bootstrap(packet.getFullName());
  bootstrap.setCanBePrefix(true);
  BOOST_CHECK(fixture.node->getDataPacket(bootstrap) == wire);
  BOOST_CHECK(fixture.node->hasDataPacket(keyName));
  BOOST_CHECK(fixture.node->getDataPacket(keyName) == wire);
  BOOST_CHECK(fixture.node->handleFetch(toBytes(keyName)) == wire);
  BOOST_CHECK_NO_THROW(fixture.node->handleManifest(toBytes(keyName)));
  BOOST_CHECK_NO_THROW(fixture.node->handleCatalogLookup(toBytes(keyName)));
  ndn::Name wrong = packet.getName();
  const std::vector<uint8_t> digest(32, 0);
  wrong.appendImplicitSha256Digest(ndn::span<const uint8_t>(digest.data(), digest.size()));
  BOOST_CHECK_THROW(fixture.node->getDataPacket(ndn::Interest(wrong)), std::runtime_error);
  ndn::Interest prefix(ndn::Name("/provider/a/kv"));
  prefix.setCanBePrefix(true);
  BOOST_CHECK(fixture.node->getDataPacket(prefix) == fixture.packets[1]);
  ndn::Interest directory(ndn::Name("/provider/a"));
  directory.setCanBePrefix(true);
  BOOST_CHECK_THROW(fixture.node->getDataPacket(directory), std::runtime_error);
  BOOST_CHECK_EQUAL(fixture.erase("/owner/a", "reader-cleanup",
    fixture.request.storageBinding.ownerEpoch).state, "DELETED");
  BOOST_CHECK(fixture.node->core().hasDataPacket(keyName));
  BOOST_CHECK(!fixture.node->hasDataPacket(keyName));
  BOOST_CHECK_THROW(fixture.node->getDataPacket(keyName), std::runtime_error);
  BOOST_CHECK_THROW(fixture.node->handleFetch(toBytes(keyName)), std::out_of_range);
  BOOST_CHECK_THROW(fixture.node->getRange(keyName, {0, 1}), std::out_of_range);
  BOOST_CHECK_THROW(fixture.node->handleManifest(toBytes(keyName)), std::out_of_range);
  BOOST_CHECK_THROW(fixture.node->handleCatalogLookup(toBytes(keyName)), std::out_of_range);
  BOOST_CHECK_THROW(fixture.node->getDataPacket(ndn::Interest(ndn::Name(keyName))),
    std::runtime_error);
}

BOOST_AUTO_TEST_CASE(PersistentOriginalFaceServesExactWireAndBoundsPendingWorkThroughStop)
{
  // The serving Face must outlive Node's worker and queued publications.
  ndn::DummyClientFace face(ndn::DummyClientFace::Options{true, true});
  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto pumpUntil = [&](const std::function<bool()>& complete) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
      face.getIoContext().restart();
      (void)face.getIoContext().poll();
      if (complete()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    return complete();
  };
  const ndn::Name syncGroup("/repo-test/group");
  fixture.node->registerOriginalDataServing(face, syncGroup);
  BOOST_REQUIRE(pumpUntil([&] { return fixture.node->isOriginalDataServingReady(); }));
  const auto pending = RepoNodeTestAccess::pending(*fixture.node);
  const auto [pendingBytes, byteLimit] = RepoNodeTestAccess::pendingBytes(*fixture.node);
  auto received = std::make_shared<std::vector<std::vector<uint8_t>>>();
  auto connection = face.onSendData.connect([received](const ndn::Data& data) {
    const auto encoded = data.wireEncode();
    received->emplace_back(encoded.begin(), encoded.end());
  });
  ndn::Interest interest(ndn::Name(
    fixture.request.reference.packetSetMetadata->packetNames.back()));
  interest.setCanBePrefix(false);
  auto local = face.expressInterest(interest,
    [](const ndn::Interest&, const ndn::Data&) {},
    [](const ndn::Interest&, const ndn::lp::Nack&) {},
    [](const ndn::Interest&) {});
  for (const auto version : {2, 3}) {
    ndn::Interest sync(ndn::Name(syncGroup).appendVersion(version));
    sync.setApplicationParameters("state-vector");
    face.receive(sync);
  }
  auto dispatched = std::make_shared<bool>(false);
  boost::asio::post(face.getIoContext(), [&face, dispatched] {
    boost::asio::post(face.getIoContext(), [dispatched] { *dispatched = true; });
  });
  BOOST_REQUIRE(pumpUntil([&] { return *dispatched; }));
  // Neither local fetches nor this group's Sync Interests belong in the read queue.
  BOOST_CHECK_EQUAL(RepoNodeTestAccess::admission(*fixture.node).first, 0U);
  local.cancel();
  received->clear();
  face.receive(interest);
  BOOST_REQUIRE(pumpUntil([&] { return received->size() == 1 && pending() == 0; }));
  BOOST_CHECK(received->front() == fixture.packets.back());
  BOOST_CHECK_EQUAL(fixture.erase("/owner/a", "face-cleanup",
    fixture.request.storageBinding.ownerEpoch).state, "DELETED");
  received->clear();
  face.receive(interest);
  BOOST_REQUIRE(pumpUntil([&] { return pending() == 0; }));
  BOOST_CHECK(received->empty());

  // Hold the actual read-index boundary; writes no longer block committed reads.
  auto readGuard = RepoCorePacketIndexTestAccess::holdPacketReads(fixture.node->core());
  std::size_t admitted = 0;
  while (admitted < 100000 && RepoNodeTestAccess::enqueue(*fixture.node, interest))
    ++admitted;
  BOOST_REQUIRE_LT(admitted, 100000U);
  BOOST_CHECK_GT(admitted, 256U);
  BOOST_CHECK_EQUAL(pending(), admitted);
  BOOST_CHECK_GT(pendingBytes(), 0U);
  BOOST_CHECK_LE(pendingBytes(), byteLimit);
  const auto [peakPending, admissionDrops] = RepoNodeTestAccess::admission(*fixture.node);
  BOOST_CHECK_EQUAL(peakPending, admitted);
  BOOST_CHECK_EQUAL(admissionDrops, 1U);
  fixture.node->stopOriginalPacketOperations();
  BOOST_CHECK_LE(pending(), RepoCore::MAX_ORIGINAL_PACKET_READ_BATCH);
  readGuard.unlock();
  BOOST_REQUIRE(pumpUntil([&] { return pending() == 0; }));
  BOOST_CHECK_EQUAL(pendingBytes(), 0U);
  BOOST_CHECK(!fixture.node->isOriginalDataServingReady());
  fixture.provider.reset();
  fixture.node.reset();
  BOOST_CHECK(pumpUntil([&] { return pending() == 0; }));
  BOOST_CHECK_EQUAL(pendingBytes(), 0U);
  BOOST_CHECK(received->empty());
}

BOOST_AUTO_TEST_CASE(PersistentOriginalFaceBurstChecksEachDeadlineAndDrainsQueuedReplies)
{
  using namespace std::chrono_literals;
  ndn::DummyClientFace face(ndn::DummyClientFace::Options{true, true});
  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto pumpUntil = [&](const std::function<bool()>& complete) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    do {
      face.getIoContext().restart();
      (void)face.getIoContext().poll();
      if (complete()) return true;
      std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return complete();
  };
  fixture.node->registerOriginalDataServing(face);
  BOOST_REQUIRE(pumpUntil([&] { return fixture.node->isOriginalDataServingReady(); }));
  const auto pending = RepoNodeTestAccess::pending(*fixture.node);
  const auto [pendingBytes, byteLimit] = RepoNodeTestAccess::pendingBytes(*fixture.node);
  std::vector<std::vector<uint8_t>> received;
  ndn::signal::ScopedConnection connection = face.onSendData.connect([&](const ndn::Data& data) {
    const auto& wire = data.wireEncode();
    received.emplace_back(wire.begin(), wire.end());
  });
  ndn::Interest interest(ndn::Name(
    fixture.request.reference.packetSetMetadata->packetNames.back()));
  interest.setInterestLifetime(ndn::time::milliseconds(2000));
  auto readGuard = RepoCorePacketIndexTestAccess::holdPacketReads(fixture.node->core());
  for (unsigned i = 0; i < 96; ++i) {
    auto request = interest;
    if (i % 3 == 1) request.setName(ndn::Name("/provider/a/missing").appendSegment(i));
    if (i % 3 == 2) request.setInterestLifetime(ndn::time::milliseconds(10));
    BOOST_REQUIRE(RepoNodeTestAccess::enqueue(*fixture.node, request));
  }
  BOOST_CHECK_LE(pendingBytes(), byteLimit);
  std::this_thread::sleep_for(25ms);
  readGuard.unlock();
  BOOST_REQUIRE(pumpUntil([&] { return pending() == 0; }));
  BOOST_REQUIRE_EQUAL(received.size(), 32U);
  for (const auto& wire : received)
    BOOST_CHECK(wire == fixture.packets.back());
  BOOST_CHECK_EQUAL(pendingBytes(), 0U);

  // Let successful lookups queue replies while the Face remains unpumped.
  // Stopping must suppress those replies and release every queued byte lease.
  received.clear();
  for (unsigned i = 0; i < 64; ++i)
    BOOST_REQUIRE(RepoNodeTestAccess::enqueue(*fixture.node, interest));
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (RepoNodeTestAccess::queued(*fixture.node) != 0 &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(1ms);
  BOOST_REQUIRE_EQUAL(RepoNodeTestAccess::queued(*fixture.node), 0U);
  BOOST_CHECK_GT(pending(), 0U);
  fixture.node->stopOriginalPacketOperations();
  fixture.provider.reset();
  fixture.node.reset();
  BOOST_REQUIRE(pumpUntil([&] { return pending() == 0; }));
  BOOST_CHECK(received.empty());
  BOOST_CHECK_EQUAL(pendingBytes(), 0U);
}

BOOST_AUTO_TEST_CASE(InterleavedOriginalPacketBatchesKeepIndependentAdmissionAndWireOrder)
{
  using namespace std::chrono_literals;
  ndn::DummyClientFace face(ndn::DummyClientFace::Options{true, true});
  OwnedPacketFixture fixture;
  const auto certificate = fixture.keys.getPib().getIdentity(ndn::Name("/provider/a"))
    .getDefaultKey().getDefaultCertificate();
  const auto publish = [&](const std::string& group) {
    auto& reference = fixture.request.reference;
    auto& metadata = *reference.packetSetMetadata;
    auto prefix = ndn::Name("/provider/a/batch").append(group);
    reference.objectName = ndn::Name(prefix).appendSegment(0).toUri();
    metadata.objectName = reference.objectName;
    fixture.request.operationId = "batch-" + group;
    metadata.packetNames.clear();
    fixture.packets.clear();
    fixture.original.clear();
    std::vector<ndn::Data> data;
    for (unsigned i = 0; i < 2; ++i) {
      auto& packet = data.emplace_back(ndn::Name(prefix).appendSegment(i));
      packet.setContent(toBytes(group + std::to_string(i)));
      fixture.keys.sign(packet, ndn::security::signingByCertificate(certificate));
      const auto& wire = packet.wireEncode();
      metadata.packetNames.push_back(packet.getName().toUri());
      fixture.packets.emplace_back(wire.begin(), wire.end());
      fixture.original.insert(fixture.original.end(), wire.begin(), wire.end());
    }
    metadata.size = reference.expectedSize = fixture.original.size();
    metadata.sha256 = reference.expectedSha256 = sha256(fixture.original);
    const RepoUserStorageGrantRequest grant{1, "batch-grant-" + group, "/provider/a",
      reference.objectName, fixture.now() + 60000};
    const auto granted = RepoUserStorageGrantReply::fromJson(toString(
      fixture.node->handleUserStorageGrant(toBytes(grant.toJson()), "/owner/a")));
    fixture.request.storageBinding = {1, "/owner/a", grant.grantId, granted.grant.ownerEpoch};
    const auto inserted = fixture.insert();
    BOOST_REQUIRE_MESSAGE(inserted.state == "DONE", inserted.message);
    return data;
  };
  const auto a = publish("a");
  const auto b = publish("b");
  const auto pumpUntil = [&](const auto& complete) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    do {
      face.getIoContext().restart();
      (void)face.getIoContext().poll();
      if (complete()) return true;
      std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return complete();
  };
  fixture.node->registerOriginalDataServing(face);
  BOOST_REQUIRE(pumpUntil([&] { return fixture.node->isOriginalDataServingReady(); }));
  const auto pending = RepoNodeTestAccess::pending(*fixture.node);
  const auto pendingBytes = RepoNodeTestAccess::pendingBytes(*fixture.node).first;
  std::vector<ndn::Block> received;
  ndn::signal::ScopedConnection observed = face.onSendData.connect([&](const ndn::Data& packet) {
    received.push_back(packet.wireEncode());
  });
  const auto enqueue = [&](const ndn::Name& name) {
    ndn::Interest interest(name);
    interest.setCanBePrefix(false);
    interest.setInterestLifetime(ndn::time::milliseconds(4000));
    BOOST_REQUIRE(RepoNodeTestAccess::enqueue(*fixture.node, interest));
  };
  const std::array<uint8_t, 32> wrongDigest{};
  auto wrong = a[1].getName();
  wrong.appendImplicitSha256Digest(wrongDigest);
  for (const bool invalid : {false, true}) {
    received.clear();
    auto guard = RepoCorePacketIndexTestAccess::holdPacketReads(fixture.node->core());
    enqueue(a[0].getFullName());
    BOOST_REQUIRE(pumpUntil([&] { return RepoNodeTestAccess::queued(*fixture.node) == 0; }));
    enqueue(a[0].getFullName());
    enqueue(b[0].getFullName());
    enqueue(invalid ? wrong : a[1].getFullName());
    enqueue(b[1].getFullName());
    guard.unlock();
    BOOST_REQUIRE(pumpUntil([&] { return pending() == 0; }));
    BOOST_REQUIRE_EQUAL(received.size(), invalid ? 3U : 5U);
    BOOST_CHECK(received[0] == a[0].wireEncode());
    BOOST_CHECK(received[invalid ? 1 : 2] == b[0].wireEncode());
    BOOST_CHECK(received.back() == b[1].wireEncode());
    if (!invalid) {
      BOOST_CHECK(received[1] == a[0].wireEncode());
      BOOST_CHECK(received[3] == a[1].wireEncode());
    }
    BOOST_CHECK_EQUAL(pendingBytes(), 0U);
  }

  received.clear();
  auto expired = b[1].getName();
  expired.appendImplicitSha256Digest(wrongDigest);
  const auto makeRequest = [](const ndn::Name& name, int lifetimeMs) {
    ndn::Interest request(name);
    request.setCanBePrefix(false);
    request.setInterestLifetime(ndn::time::milliseconds(lifetimeMs));
    return request;
  };
  // A ready prefix can be dispatched while an independent later group is
  // being resolved. Its failure must neither retract nor duplicate that prefix.
  for (const bool invalid : {false, true}) {
    received.clear();
    const std::vector<ndn::Interest> orderedWave{makeRequest(a[0].getFullName(), 4000),
      makeRequest(a[1].getFullName(), 4000), makeRequest(b[0].getFullName(), 4000),
      makeRequest(invalid ? expired : b[1].getFullName(), 4000)};
    RepoNodeTestAccess::enqueueWave(*fixture.node, orderedWave, std::chrono::steady_clock::now());
    BOOST_REQUIRE(pumpUntil([&] { return pending() == 0; }));
    BOOST_REQUIRE_EQUAL(received.size(), invalid ? 2U : 4U);
    BOOST_CHECK(received[0] == a[0].wireEncode());
    BOOST_CHECK(received[1] == a[1].wireEncode());
    if (!invalid) {
      BOOST_CHECK(received[2] == b[0].wireEncode());
      BOOST_CHECK(received[3] == b[1].wireEncode());
    }
    BOOST_CHECK_EQUAL(pendingBytes(), 0U);
  }

  // The later group must exclude an expired bad digest without losing its
  // valid siblings. Hold the first group's lookup after the whole queue drains.
  received.clear();
  const auto wave = std::vector<ndn::Interest>{makeRequest(a[0].getFullName(), 4000),
    makeRequest(b[0].getFullName(), 4000), makeRequest(a[1].getFullName(), 4000),
    makeRequest(expired, 400), makeRequest(b[1].getFullName(), 4000)};
  auto guard = RepoCorePacketIndexTestAccess::holdPacketReads(fixture.node->core());
  const auto waveStart = std::chrono::steady_clock::now();
  RepoNodeTestAccess::enqueueWave(*fixture.node, wave, waveStart);
  BOOST_REQUIRE(pumpUntil([&] { return RepoNodeTestAccess::queued(*fixture.node) == 0; }));
  BOOST_REQUIRE(std::chrono::steady_clock::now() < waveStart + 400ms);
  BOOST_REQUIRE_EQUAL(pending(), wave.size());
  std::this_thread::sleep_until(waveStart + 400ms);
  guard.unlock();
  BOOST_REQUIRE(pumpUntil([&] { return pending() == 0; }));
  BOOST_REQUIRE_EQUAL(received.size(), 4U);
  BOOST_CHECK(received[0] == a[0].wireEncode());
  BOOST_CHECK(received[1] == b[0].wireEncode());
  BOOST_CHECK(received[2] == a[1].wireEncode());
  BOOST_CHECK(received[3] == b[1].wireEncode());
  BOOST_CHECK_EQUAL(pendingBytes(), 0U);
}

BOOST_AUTO_TEST_CASE(UnbootstrappedSelectedRepoRequestWaitsUntilTimeoutOrCancellation)
{
  TempRoot temp;
  ndn::KeyChain keys("pib-memory:spec222-selected-bootstrap",
                     "tpm-memory:spec222-selected-bootstrap");
  const auto owner = makeRsaIdentity(keys, ndn::Name("/owner/a"));
  const auto authority = makeRsaIdentity(keys, ndn::Name("/authority"));
  ndn::DummyClientFace face(keys, ndn::DummyClientFace::Options{true, true});
  ndn_service_framework::ServiceUser user(face, ndn::Name("/group"), owner, owner,
    authority, writeFixedKeychainTrust(temp.path(), {owner, authority}), keys);
  // A production User with no Controller bootstrap must not enter Begin.
  // LocalMock intentionally reports ready and cannot cover this boundary.
  for (const bool cancel : {false, true}) {
    const auto began = std::chrono::steady_clock::now();
    std::atomic<unsigned> probes{0};
    std::atomic<bool> closed{false};
    const auto emitted = std::make_shared<std::atomic<bool>>(false);
    auto result = std::async(std::launch::async, [&] {
      return RepoClientCompat::requestSelectedService(user, ndn::Name("/repo/provider"),
        ndn::Name("/SERVICE/repo/INSERT"), {1}, 10, cancel ? 1000 : 100, emitted, [&] {
          ++probes;
          if (closed.load())
            throw std::runtime_error("test-bootstrap-closed");
        });
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (result.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline) {
      face.getIoContext().restart();
      face.getIoContext().poll();
      if (cancel && probes.load() >= 3)
        closed.store(true);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BOOST_REQUIRE(result.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    BOOST_CHECK_EXCEPTION(result.get(), std::runtime_error, [cancel] (const auto& error) {
      // The timeout now names the provider and service it waited for, so the case checks the
      // classification it is about rather than the whole sentence.
      return std::string(error.what()).rfind(cancel ? "test-bootstrap-closed"
        : "repo-request-timeout: Provider request timed out", 0) == 0;
    });
    BOOST_CHECK(!emitted->load());
    face.getIoContext().restart();
    face.getIoContext().poll();
    BOOST_CHECK(!emitted->load());
    BOOST_TEST_MESSAGE("SPEC222_REPO_BOOTSTRAP cancel=" << cancel << " wallSeconds=" <<
      std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
  }
}

BOOST_AUTO_TEST_CASE(SelectedRepoRequestCancellationAbandonsQueuedDispatchBeforeItsDeadline)
{
  ndn::DummyClientFace face(ndn::DummyClientFace::Options{true, true});
  TempRoot temp;
  ndn::KeyChain keys("pib-memory:spec221-selected-cancel", "tpm-memory:spec221-selected-cancel");
  const auto owner = makeRsaIdentity(keys, ndn::Name("/owner/a"));
  const auto authority = makeRsaIdentity(keys, ndn::Name("/authority"));
  ndn_service_framework::ServiceUser user(
    ndn_service_framework::ServiceUser::LocalMockTag{}, face, ndn::Name("/group"),
    owner, authority, writeFixedKeychainTrust(temp.path(), {owner, authority}));
  std::atomic<unsigned> probes{0};
  std::atomic<bool> closed{false};
  const auto emitted = std::make_shared<std::atomic<bool>>(false);
  const auto began = std::chrono::steady_clock::now();
  auto result = std::async(std::launch::async, [&] {
    return RepoClientCompat::requestSelectedService(user, ndn::Name("/repo/provider"),
      ndn::Name("/SERVICE/repo/INSERT"), {1}, 10, 5000, emitted, [&] {
        ++probes;
        if (closed.load())
          throw std::runtime_error("test-source-closed");
      });
  });
  // Leave the Face paused so dispatch cannot complete or supply a response.
  const auto probeDeadline = began + std::chrono::seconds(1);
  while (probes.load() < 2 && std::chrono::steady_clock::now() < probeDeadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  BOOST_REQUIRE_GE(probes.load(), 2U);
  closed.store(true);
  BOOST_REQUIRE(result.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready);
  BOOST_CHECK_EXCEPTION(result.get(), std::runtime_error, [] (const auto& error) {
    return std::string(error.what()) == "test-source-closed";
  });
  BOOST_CHECK(!emitted->load());
  // A late start callback must observe abandonment and cannot publish Selection.
  face.getIoContext().restart();
  face.getIoContext().poll();
  BOOST_CHECK(!emitted->load());
  BOOST_TEST_MESSAGE("SPEC221_SELECTED_RPC_CANCEL wallSeconds=" <<
    std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
}

BOOST_AUTO_TEST_CASE(OwnerPacketClientUsesConfiguredFaceAndChecksWireSignerSizeAndDeadline)
{
  ndn::DummyClientFace ownerFace(ndn::DummyClientFace::Options{true, true});
  ndn::DummyClientFace repoFace(ndn::DummyClientFace::Options{true, true});
  OwnedPacketFixture fixture;
  BOOST_REQUIRE_EQUAL(fixture.insert().state, "DONE");
  const auto owner = makeRsaIdentity(fixture.keys, ndn::Name("/owner/a"));
  const auto authority = fixture.keys.getPib().getIdentity(ndn::Name("/authority"))
    .getDefaultKey().getDefaultCertificate();
  const auto producer = fixture.keys.getPib().getIdentity(ndn::Name("/provider/a"))
    .getDefaultKey().getDefaultCertificate();
  ndn_service_framework::ServiceUser user(
    ndn_service_framework::ServiceUser::LocalMockTag{}, ownerFace, ndn::Name("/group"),
    owner, authority, writeFixedKeychainTrust(fixture.temp.path(), {owner, authority, producer}));
  const RepoArtifactTarget target{"/repo/a", "/repo/provider", "/SERVICE/repo"};
  const ndn::Name name(fixture.request.reference.packetSetMetadata->packetNames.front());
  fixture.node->registerOriginalDataServing(repoFace);
  auto interestLink = ownerFace.onSendInterest.connect([&](const ndn::Interest& interest) {
    if (interest.getName() == name) {
      BOOST_CHECK(!interest.getCanBePrefix());
      BOOST_REQUIRE_EQUAL(interest.getForwardingHint().size(), 1U);
      BOOST_CHECK(interest.getForwardingHint().front() == ndn::Name(target.providerIdentity));
      repoFace.receive(interest);
    }
  });
  auto dataLink = repoFace.onSendData.connect([&](const ndn::Data& data) {
    ownerFace.receive(data);
  });
  const auto pump = [&](const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
      ownerFace.getIoContext().restart();
      ownerFace.getIoContext().poll();
      repoFace.getIoContext().restart();
      repoFace.getIoContext().poll();
      if (done()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    return done();
  };
  BOOST_REQUIRE(pump([&] { return fixture.node->isOriginalDataServingReady(); }));
  const auto verify = [producer](const ndn::Data& data) {
    return ndn::security::verifySignature(data, producer);
  };
  const auto run = [&](uint64_t size, const std::function<bool(const ndn::Data&)>& validator,
                       int timeoutMs = 1000) {
    auto result = std::async(std::launch::async, [&] {
      return RepoClientCompat::fetchOriginalDataPacketFromUserStorage(
        user, target, name, size, validator, timeoutMs);
    });
    BOOST_REQUIRE(pump([&] { return result.wait_for(std::chrono::milliseconds(0)) ==
      std::future_status::ready; }));
    return result.get();
  };
  BOOST_CHECK(run(fixture.packets.front().size(), verify) == fixture.packets.front());
  BOOST_CHECK_THROW(run(fixture.packets.front().size() + 1, verify), std::runtime_error);
  BOOST_CHECK_THROW(run(fixture.packets.front().size(),
    [](const ndn::Data&) { return false; }), std::runtime_error);
  BOOST_CHECK_THROW(run(fixture.packets.front().size(), [verify](const ndn::Data& data) {
    std::this_thread::sleep_for(std::chrono::milliseconds(45));
    return verify(data);
  }, 30), std::runtime_error);

  bool rejectedOnFace = false;
  user.postToIo([&] {
    BOOST_CHECK_THROW(RepoClientCompat::fetchOriginalDataPacketFromUserStorage(
      user, target, name, fixture.packets.front().size(), verify, 100), std::logic_error);
    rejectedOnFace = true;
  });
  BOOST_REQUIRE(pump([&] { return rejectedOnFace; }));
}

BOOST_AUTO_TEST_CASE(OwnerPacketTimeoutKeepsAdmissionUntilPausedFaceCallbacksDrain)
{
  ndn::DummyClientFace face(ndn::DummyClientFace::Options{true, true});
  TempRoot temp;
  ndn::KeyChain keys("pib-memory:spec221-client", "tpm-memory:spec221-client");
  const auto owner = makeRsaIdentity(keys, ndn::Name("/owner/a"));
  const auto authority = makeRsaIdentity(keys, ndn::Name("/authority"));
  auto user = std::make_unique<ndn_service_framework::ServiceUser>(
    ndn_service_framework::ServiceUser::LocalMockTag{}, face, ndn::Name("/group"),
    owner, authority, writeFixedKeychainTrust(temp.path(), {owner, authority}));
  const RepoArtifactTarget target{"/repo/a", "/repo/provider", "/SERVICE/repo"};
  for (size_t i = 0; i < 16; ++i) {
    BOOST_CHECK_THROW(RepoClientCompat::fetchOriginalDataPacketFromUserStorage(
      *user, target, ndn::Name("/provider/a/missing"), 100,
      [](const ndn::Data&) { return true; }, 3), std::runtime_error);
  }
  BOOST_CHECK_EXCEPTION(RepoClientCompat::fetchOriginalDataPacketFromUserStorage(
    *user, target, ndn::Name("/provider/a/missing"), 100,
    [](const ndn::Data&) { return true; }, 3), std::runtime_error,
    [](const std::runtime_error& error) {
      return std::string(error.what()) == "service-user-face-operation-capacity";
    });
  face.getIoContext().restart();
  face.getIoContext().poll();
  // An expired queued start must not emit a late original Interest.
  BOOST_CHECK(std::none_of(face.sentInterests.begin(), face.sentInterests.end(),
    [](const ndn::Interest& interest) { return interest.getName() ==
      ndn::Name("/provider/a/missing"); }));
  std::weak_ptr<void> lease;
  {
    auto admitted = user->postToIoWithFace([](ndn::Face&) {});
    lease = admitted;
  }
  BOOST_CHECK(!lease.expired());
  user.reset();
  face.getIoContext().restart();
  face.getIoContext().poll();
  BOOST_CHECK(lease.expired());
}

BOOST_AUTO_TEST_CASE(SourcePublicationAdmissionPrecedesPacketGenerationAndSpooling)
{
  ndn::DummyClientFace face(ndn::DummyClientFace::Options{true, true});
  OwnedPacketFixture fixture;
  const auto source = fixture.keys.getPib().getIdentity(ndn::Name("/provider/a"))
    .getDefaultKey().getDefaultCertificate();
  const auto authority = fixture.keys.getPib().getIdentity(ndn::Name("/authority"))
    .getDefaultKey().getDefaultCertificate();
  ndn_service_framework::ServiceUser writer(
    ndn_service_framework::ServiceUser::LocalMockTag{}, face, ndn::Name("/group"),
    source, authority, writeFixedKeychainTrust(fixture.temp.path(), {source, authority}));
  std::vector<std::shared_ptr<void>> leases;
  for (size_t i = 0; i < 16; ++i) {
    leases.push_back(writer.postToIoWithFace([](ndn::Face&) {}));
  }
  const RepoArtifactTarget target{"/repo/a", "/repo/provider", "/SERVICE/repo"};
  size_t produced = 0;
  BOOST_CHECK_EXCEPTION(RepoClientCompat::commitUserStorageOriginalPackets(writer, target,
    fixture.request, [&]() -> std::optional<std::vector<uint8_t>> {
      if (produced == fixture.packets.size()) return std::nullopt;
      return fixture.packets[produced++];
    }, [source](const ndn::Data& data) {
      return ndn::security::verifySignature(data, source);
    }, 10, 1000), std::runtime_error, [](const std::runtime_error& error) {
      return std::string(error.what()) == "service-user-face-operation-capacity";
    });
  BOOST_CHECK_EQUAL(produced, 0U);
  leases.clear();
  // Draining queued leases restores capacity for a later publication.
  face.getIoContext().restart();
  face.getIoContext().poll();
  auto fresh = writer.postToIoWithFace([](ndn::Face&) {});
  BOOST_CHECK(fresh);
  face.getIoContext().restart();
  face.getIoContext().poll();
}

BOOST_AUTO_TEST_CASE(OwnerRecoveryPolicyPreservesAndChargesUnconfirmedFilesBeforeNodeStartup)
{
  TempRoot temp;
  const auto root = temp.path() / "policy";
  const auto stage = root / "staging" / (std::string(64, 'a') + ".9.part");
  const auto payload = root / "payloads" / "sha256" / "aa" / std::string(64, 'a');
  {
    auto backend = makeFilesystemRepoStore(root.string(), 4096, 1024, "policy",
      FilesystemRecoveryPolicy::KEEP_UNCONFIRMED);
    BOOST_CHECK(backend->supportsUserStorageRecovery());
    std::filesystem::create_directories(payload.parent_path());
    std::ofstream(stage) << "stage";
    std::ofstream(payload) << "orphan";
  }
  {
    auto backend = makeFilesystemRepoStore(root.string(), 4096, 1024, "policy",
      FilesystemRecoveryPolicy::KEEP_UNCONFIRMED);
    BOOST_CHECK(std::filesystem::exists(stage));
    BOOST_CHECK(std::filesystem::exists(payload));
    BOOST_CHECK_EQUAL(backend->usedBytes(), 11U);
    auto tiered = makeTieredRepoStore(backend, 4096, "filesystem", 1024);
    BOOST_CHECK(tiered->supportsUserStorageRecovery());
  }
  {
    auto legacy = makeFilesystemRepoStore(root.string(), 4096, 1024, "policy");
    BOOST_CHECK(!legacy->supportsUserStorageRecovery());
    BOOST_CHECK(!std::filesystem::exists(stage));
    BOOST_CHECK(!std::filesystem::exists(payload));
    BOOST_CHECK_EQUAL(legacy->usedBytes(), 0U);
  }
}

BOOST_AUTO_TEST_CASE(PhysicalNameNormalizationDoesNotRelaxOwnerJournalOrWire)
{
  TempRoot temp;
  const std::string logical = "/provider/a/kv/manifest";
  const RepoUserStorageObject physical{
    ndn::Name(logical).toUri(ndn::name::UriFormat::CANONICAL), std::string(64, 'a'), 1, 3, 1};
  BOOST_CHECK_NO_THROW(validateRepoUserStorageObject(physical));
  SqliteArtifactMetadataStore journal((temp.path() / "metadata.sqlite3").string());
  const auto grant = journal.grantUserStorage("/owner/a", "/repo/a", "grant", "/provider/a",
    logical, 1000, 100);
  journal.reconcileUserStorageInventory("/repo/a", {}, 100);
  BOOST_CHECK_THROW(journal.reserveUserStorage("/provider/a", "/repo/a", "/owner/a",
    grant.grantId, "write", physical, 101), std::invalid_argument);
  RepoUserStorageClaim claim;
  claim.repoNode = "/repo/a";
  claim.ownerIdentity = "/owner/a";
  claim.grantId = grant.grantId;
  claim.ownerEpoch = grant.ownerEpoch;
  claim.object = physical;
  claim.committedAtMs = 101;
  RepoUserStorageListReply reply{1, "/repo/a", "/owner/a", {claim}, {}};
  BOOST_CHECK_THROW(reply.toJson(), std::invalid_argument);
  reply.objects.front().object.objectName = logical;
  BOOST_CHECK_NO_THROW(reply.toJson());
}

BOOST_AUTO_TEST_CASE(OwnedInsertRejectsBackendWithoutPreservingStartupRecovery)
{
  OwnedPacketFixture fixture(FilesystemRecoveryPolicy::RECLAIM_ORPHANS);
  const auto failed = fixture.insert();
  BOOST_CHECK_EQUAL(failed.state, "FAILED");
  BOOST_CHECK_EQUAL(failed.message, "repo-user-storage-recovery-unsupported");
  BOOST_CHECK_EQUAL(fixture.fetches, 0U);
  BOOST_CHECK(fixture.node->core().list().empty());
  BOOST_CHECK_EQUAL(fixture.usage().reservedBytes, 0U);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf_distributed_repo::tests
