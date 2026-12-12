#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-repository.hpp"
#include "ndnsf-distributed-repo/repo-commit-pipeline.hpp"
#include "ndn-service-framework/CertificatePublisher.hpp"
#include "ndn-service-framework/ServiceUser.hpp"
#include "ndn-service-framework/common.hpp"
#include "ndn-service-framework/controller-certificate.hpp"
#include "ndn-service-framework/segment-manifest.hpp"
#include "ndnsf-distributed-repo/RepoClient.hpp"
#include "ndnsf-distributed-repo/RepoProtocol.hpp"

#include <ndn-cxx/encoding/tlv.hpp>
#include <csignal>
#include <ucontext.h>
#include <sys/ucontext.h>
#include <cstdio>
#include <execinfo.h>
#include <unistd.h>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/util/scope.hpp>
#include <ndn-cxx/util/sha256.hpp>
#include <boost/asio/signal_set.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

constexpr std::uint64_t NDNSF_DI_WIRE_LIMIT = 256ULL * 1024 * 1024;

namespace {
namespace di = ndnsf::di;
namespace repo = ndnsf_distributed_repo;
using Clock = std::chrono::steady_clock;
using Json = di::NativeJson;
constexpr uint64_t DEFAULT_FILE_BYTES = 500'000'000;
constexpr uint64_t LARGE_FILE_BYTES = 20'000'000'000;
constexpr size_t DEFAULT_CONTENT_BYTES = 7000;
constexpr size_t LARGE_CONTENT_BYTES = 8400;
constexpr uint32_t CERTIFICATE_GROUP_SEGMENTS = 2048;
constexpr uint32_t LARGE_MANIFEST_GROUP_SEGMENTS = 2560;
// Leave room in the Repo's 4096-packet named fetch for the root and index pages.
constexpr uint32_t MAX_BENCHMARK_MANIFEST_GROUP_SEGMENTS = 3840;
static_assert(1 + MAX_BENCHMARK_MANIFEST_GROUP_SEGMENTS +
  ndn_service_framework::SegmentManifestVerifier::pageCountFor(
    MAX_BENCHMARK_MANIFEST_GROUP_SEGMENTS)
  <= 4096);
constexpr uint32_t MANIFEST_READ_WINDOW = 32;
constexpr size_t MAX_MANIFEST_READ_GROUPS = 4;

void
require(bool condition, const char* message)
{
  if (!condition) throw std::runtime_error(message);
}

void
writeAndSync(int descriptor, const std::string& bytes, const char* error)
{
  size_t written = 0;
  while (written < bytes.size()) {
    const auto count = ::write(descriptor, bytes.data() + written, bytes.size() - written);
    if (count < 0 && errno == EINTR) continue;
    require(count > 0, error);
    written += static_cast<size_t>(count);
  }
  require(::fsync(descriptor) == 0, error);
}

std::string
digest(ndn::util::Sha256& hash)
{
  auto value = hash.toString();
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

struct Measurement
{
  Clock::time_point wall = Clock::now();
  std::clock_t cpu = std::clock();
  Json result() const
  {
    const auto end = Clock::now();
    const auto endCpu = std::clock();
    return Json{{"wallSeconds", std::chrono::duration<double>(end - wall).count()},
                {"startMonotonicNs", std::chrono::duration_cast<std::chrono::nanoseconds>(
                  wall.time_since_epoch()).count()},
                {"endMonotonicNs", std::chrono::duration_cast<std::chrono::nanoseconds>(
                  end.time_since_epoch()).count()},
                {"processCpuSeconds", double(endCpu - cpu) / CLOCKS_PER_SEC}};
  }
};

struct Group
{
  ndn::Name prefix;
  size_t packetCount = 0;
  std::string wireDigest;
  uint64_t payloadBytes = 0;
  uint64_t wireBytes = 0;
  uint64_t minimumWireBytes = ndn::MAX_NDN_PACKET_SIZE;
  uint64_t maximumWireBytes = 0;
};

// The v1 reference hashes the concatenated lowercase hex digests in file order.
std::string
orderedWireDigest(const std::vector<Group>& groups)
{
  ndn::util::Sha256 hash;
  for (const auto& group : groups) {
    require(group.wireDigest.size() == 64, "benchmark reference wire digest length invalid");
    hash.update(ndn::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(group.wireDigest.data()), group.wireDigest.size()));
  }
  return digest(hash);
}

ndn_service_framework::SegmentManifestScope
manifestScope(const ndn::Name& producer, const ndn::Name& prefix)
{
  ndn_service_framework::SegmentManifestScope scope{producer, prefix};
  // Encoding fills a mutable cache. Keep it local to the calling thread.
  const auto& name = scope.objectPrefix.wireEncode();
  const auto hash = ndn::util::Sha256::computeDigest(
    ndn::span<const uint8_t>(name.data(), name.size()));
  std::copy(hash->begin(), hash->end(), scope.bindingDigest.begin());
  return scope;
}

repo::RepoClient
makePacketClient(std::shared_ptr<ndn_service_framework::ServiceUser> user,
                 const repo::RepoArtifactTarget& target)
{
  repo::PersistentRepoClientConfig config;
  config.servicePrefix = ndn::Name(target.servicePrefix);
  config.providerScope = {ndn::Name(target.providerIdentity)};
  config.dataOnly = true;
  return repo::RepoClient::makePersistent(std::move(user), std::move(config));
}

int
run(int argc, char** argv)
{
  const std::set<std::string> required{"--group-prefix", "--user-identity",
    "--controller-identity", "--controller-certificate", "--trust-schema", "--repo-node",
    "--provider-identity", "--service-prefix", "--source", "--expected-sha256", "--report"};
  if (argc == 2 && std::string(argv[1]) == "--help") {
    std::cout << "ndnsf-repo-file-benchmark: native original-packet file I/O\n";
    for (const auto& option : required) std::cout << option << " VALUE ";
    std::cout << "[--file-bytes 500000000|20000000000] "
                 "[--phase write|read|write-read] [--reference PATH] "
                 "[--authentication manifest] [--signing-certificate NAME] "
                 "[--manifest-read-pipeline serial|paired|quad] "
                 "[--manifest-read-total-window 32|48|64] "
                 "[--manifest-owner-claims selected|targeted] "
                 "[--manifest-insert indexed|compact] "
                 "[--manifest-segment-bytes 7000|8400] "
                 "[--manifest-group-segments 2048|2560|3840] [--manifest-write-slots 3|5] ";
    std::cout << "\nPacket authentication uses a signed manifest.\n"
                 "Uses existing HOME/PIB/TPM credentials; bounded 4096-packet commits and "
                 "whole-group reads, with a default input of 500000000 bytes and "
              << di::NativeModelCommitPipeline::MAX_ACTIVE_COMMITS
              << " concurrent native commits. Deadline 1800 seconds. Report must not exist.\n";
    return 0;
  }
  std::map<std::string, std::string> options;
  for (int i = 1; i < argc; i += 2) {
    const bool known = required.count(argv[i]) || std::string(argv[i]) == "--phase" ||
      std::string(argv[i]) == "--file-bytes" ||
      std::string(argv[i]) == "--reference" || std::string(argv[i]) == "--authentication" ||
      std::string(argv[i]) == "--signing-certificate" ||
      std::string(argv[i]) == "--manifest-read-pipeline" ||
      std::string(argv[i]) == "--manifest-read-total-window" ||
      std::string(argv[i]) == "--manifest-owner-claims" ||
      std::string(argv[i]) == "--manifest-insert" ||
      std::string(argv[i]) == "--manifest-segment-bytes" ||
      std::string(argv[i]) == "--manifest-group-segments" ||
      std::string(argv[i]) == "--manifest-write-slots";
    require(i + 1 < argc && known && options.emplace(argv[i], argv[i + 1]).second,
            "invalid benchmark option");
  }
  auto fileBytes = DEFAULT_FILE_BYTES;
  if (const auto configured = options.find("--file-bytes"); configured != options.end()) {
    require(configured->second == "500000000" || configured->second == "20000000000",
            "benchmark file bytes must be 500000000 or 20000000000");
    if (configured->second == "20000000000")
      fileBytes = LARGE_FILE_BYTES;
  }
  const std::string phaseOption = options.count("--phase") ? options.at("--phase") : "write-read";
  const std::string authentication = options.count("--authentication")
    ? options.at("--authentication") : "manifest";
  require(authentication == "manifest",
          "Repo file benchmark requires signed manifest authentication");
  const auto configuredSegmentBytes = options.find("--manifest-segment-bytes");
  require(configuredSegmentBytes == options.end() || configuredSegmentBytes->second == "7000" ||
          configuredSegmentBytes->second == "8400",
          "manifest segment bytes require manifest mode and a payload of 7000 or 8400 bytes");
  const auto contentBytes = configuredSegmentBytes != options.end() &&
                            configuredSegmentBytes->second == "8400"
    ? LARGE_CONTENT_BYTES : DEFAULT_CONTENT_BYTES;
  const auto insertMode = options.find("--manifest-insert");
  require(insertMode == options.end() || (phaseOption != "read" &&
          (insertMode->second == "indexed" || insertMode->second == "compact")),
          "manifest INSERT mode requires manifest publication");
  const bool compactInsert = insertMode != options.end() && insertMode->second == "compact";
  const auto writeSlots = options.find("--manifest-write-slots");
  require(writeSlots == options.end() || (phaseOption != "read" &&
          (writeSlots->second == "3" || writeSlots->second == "5")),
          "manifest write slots require manifest publication and a capacity of 3 or 5");
  const auto writeCapacity = writeSlots != options.end() && writeSlots->second == "5"
    ? di::NativeModelCommitPipeline::MAX_CONFIGURED_COMMITS
    : di::NativeModelCommitPipeline::MAX_ACTIVE_COMMITS;
  const auto readPipeline = options.find("--manifest-read-pipeline");
  const bool boundedRead = readPipeline != options.end();
  size_t readGroups = 1;
  if (boundedRead) {
    const auto& mode = readPipeline->second;
    require(phaseOption != "write" &&
            (mode == "serial" || mode == "paired" || mode == "quad"),
            "a bounded read pipeline requires manifest read and serial, paired or quad mode");
    if (mode == "paired") readGroups = 2;
    if (mode == "quad") readGroups = MAX_MANIFEST_READ_GROUPS;
  }
  const auto configuredReadWindow = options.find("--manifest-read-total-window");
  auto totalReadWindow = MANIFEST_READ_WINDOW;
  if (configuredReadWindow != options.end()) {
    const auto& value = configuredReadWindow->second;
    require(boundedRead && (value == "32" || value == "48" || value == "64"),
            "manifest read total window requires a bounded manifest pipeline and 32, 48 or 64");
    totalReadWindow = static_cast<uint32_t>(std::stoul(value));
  }
  const auto readWindow = boundedRead ? totalReadWindow / readGroups : 0;
  const auto claimMode = options.find("--manifest-owner-claims");
  require(claimMode == options.end() || (phaseOption != "write" &&
          (claimMode->second == "selected" || claimMode->second == "targeted")),
          "manifest Owner claim mode requires a manifest read");
  const bool targetedOwnerClaims = claimMode != options.end() && claimMode->second == "targeted";

  const auto selectedCertificate = options.find("--signing-certificate");
  const auto groupSize = options.find("--manifest-group-segments");
  require(groupSize == options.end() || (phaseOption != "read" &&
          (groupSize->second == "2048" || groupSize->second == "2560" ||
           groupSize->second == "3840")),
          "manifest group size requires manifest publication and 2048, 2560 or 3840 segments");
  auto manifestGroupSize = CERTIFICATE_GROUP_SEGMENTS;
  if (groupSize != options.end()) {
    if (groupSize->second == "2560") manifestGroupSize = LARGE_MANIFEST_GROUP_SEGMENTS;
    if (groupSize->second == "3840") manifestGroupSize = MAX_BENCHMARK_MANIFEST_GROUP_SEGMENTS;
  }
  const size_t maxSourcePackets = phaseOption == "read"
    ? MAX_BENCHMARK_MANIFEST_GROUP_SEGMENTS : manifestGroupSize;
  require(phaseOption == "write" || phaseOption == "read" || phaseOption == "write-read",
          "benchmark phase must be write, read or write-read");
  for (const auto& option : required) {
    if (option == "--source") continue;
    require(options.count(option) == 1, "missing benchmark option");
  }
  require(phaseOption == "read" || options.count("--source") == 1,
          "write phase requires --source");
  require(phaseOption != "write-read" || options.count("--reference") == 0,
          "the combined phase does not use a reference file");
  if (phaseOption != "write-read")
    require(options.count("--reference") == 1,
            "staged phases require --reference");
  const auto& source = phaseOption == "read" ? std::string{} : options.at("--source");
  if (phaseOption != "read")
    require(std::filesystem::is_regular_file(source) &&
            !std::filesystem::is_symlink(source) && std::filesystem::file_size(source) == fileBytes,
            "benchmark input must be a regular file of the selected size");
  const auto expected = options.at("--expected-sha256");
  require(expected.size() == 64 && std::all_of(expected.begin(), expected.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  }), "benchmark digest must be lowercase SHA-256");
  const int report = ::open(options.at("--report").c_str(),
    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  require(report >= 0, "cannot create exclusive benchmark report");
  const auto closeReport = ndn::make_scope_exit([report] { ::close(report); });
  std::mutex reportMutex;
  const auto record = [report, &reportMutex](Json value) {
    std::lock_guard<std::mutex> lock(reportMutex);
    writeAndSync(report, di::nativeCanonicalJson(value) + "\n", "benchmark report write failed");
  };
  const Measurement total;
  const auto deadline = Clock::now() + std::chrono::seconds(1800);
  std::atomic<bool> cancelled{false};
  const auto current = [&] {
    require(!cancelled.load() && Clock::now() < deadline, "benchmark cancelled or expired");
  };
  ndn::Face face;
  ndn::KeyChain keys;
  const ndn::Name identity(options.at("--user-identity"));
  const auto producer = keys.getPib().getIdentity(identity);
  keys.setDefaultIdentity(producer);
  const auto serviceCertificate = ndn_service_framework::getRsaEncryptionCertificateOrThrow(
    keys, producer.getDefaultKey().getDefaultCertificate());
  const auto explicitCertificate = selectedCertificate == options.end() ? ndn::Name{} :
    ndn::Name(selectedCertificate->second);
  require(selectedCertificate == options.end() ||
          ndn::security::Certificate::isValidName(explicitCertificate),
          "benchmark signing certificate name is invalid");
  const auto certificate = explicitCertificate.empty()
    ? ndn_service_framework::getEcdsaSigningCertificateOrFallback(keys, serviceCertificate)
    : producer.getKey(ndn::security::extractKeyNameFromCertName(explicitCertificate))
        .getCertificate(explicitCertificate);
  require(certificate.isValid() && keys.getTpm().hasKey(certificate.getKeyName()),
          "benchmark signing certificate or private key unavailable");
  const auto keyType = ndn_service_framework::getCertificateKeyType(certificate);
  require(keyType == ndn::KeyType::RSA || keyType == ndn::KeyType::EC,
          "benchmark certificate mode requires an RSA or ECDSA signing identity");
  const ndn::Name controller(options.at("--controller-identity"));
  const auto controllerCertificate = ndn_service_framework::loadControllerCertificate(
    keys, controller, options.at("--controller-certificate").c_str());
  ndn_service_framework::CertificatePublisher certificates(face, keys, serviceCertificate.getName());
  auto user = std::make_shared<ndn_service_framework::ServiceUser>(face,
    ndn::Name(options.at("--group-prefix")), serviceCertificate, controllerCertificate,
    options.at("--trust-schema"));
  boost::asio::signal_set signals(face.getIoContext(), SIGINT, SIGTERM);
  signals.async_wait([&](const boost::system::error_code& error, int) {
    if (!error) cancelled.store(true);
  });
  user->init();
  user->fetchPermissionsFromController(controller);
  const repo::RepoArtifactTarget target{options.at("--repo-node"),
    options.at("--provider-identity"), options.at("--service-prefix")};
  const auto service = repo::makeRepoServiceName(ndn::Name(target.servicePrefix),
                                                "USER_STORAGE_GRANT");
  while (!user->isRequestBootstrapReady(service, {ndn::Name(target.providerIdentity)})) {
    current();
    face.processEvents(ndn::time::milliseconds(10));
  }
  auto bootstrap = total.result();
  bootstrap["phase"] = "bootstrap";
  bootstrap["contentSegmentBytes"] = contentBytes;
  bootstrap["authentication"] = authentication;
  bootstrap["keyAlgorithm"] = keyType == ndn::KeyType::EC ? "ECDSA" : "RSA";
  bootstrap["signingCertificate"] = certificate.getName().toUri();
  bootstrap["explicitSigningCertificate"] = !explicitCertificate.empty();
  bootstrap["publicationIncludesReadback"] = false;
  bootstrap["publicationMode"] = "bounded-pipeline";
  bootstrap["publicationMaxActiveCommits"] = writeCapacity;
  record(std::move(bootstrap));
  auto work = std::async(std::launch::async, [&] {
    std::string phase = phaseOption == "read" ? "reference" : "publication";
    uint64_t payloadBytes = 0, wireBytes = 0;
    size_t groupIndex = 0;
    try {
      const repo::RepoTarget packetTarget{target.repoNode, target.providerIdentity,
                                          target.servicePrefix};
      const auto rootName = [&](const Group& group) {
        return manifestScope(identity, group.prefix).rootName();
      };
      auto client = makePacketClient(user, target);
      const auto commitSecured = [&](repo::PacketSource packetSource,
                                     repo::RepoPreparedManifest& manifest,
                                     const Group& group, const std::function<void()>& active) {
        const repo::RepoOperationOptions operation{deadline, active, {}};
        repo::RepoDataPublication publication;
        publication.compactSegmentManifestInsert = compactInsert;
        publication.target = packetTarget;
        publication.producerIdentity = identity.toUri(ndn::name::UriFormat::ALTERNATE);
        publication.generation = 1;
        const auto object = rootName(group).toUri(ndn::name::UriFormat::ALTERNATE);
        const auto expiry = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch() + (deadline - Clock::now()));
        const auto grant = client.authorizeWrite({packetTarget, publication.producerIdentity, object,
          group.wireDigest, static_cast<uint64_t>(expiry.count())}, operation);
        publication.ownerIdentity = grant.ownerIdentity;
        publication.grantId = grant.grantId;
        publication.ownerEpoch = grant.ownerEpoch;
        publication.packets.emplace(std::move(packetSource));
        auto& source = *publication.packets;
        source.expectedDigest = "sha256:" + group.wireDigest;
        source.expectedWireBytes = group.wireBytes;
        publication.segmentManifest =
          std::make_shared<ndn_service_framework::SegmentManifestScope>(
            manifest.publication().scope());
        const auto committed = client.publishPreparedManifest(
          publication, std::move(manifest), operation);
        require(committed.packetSet && committed.packetSet->wireDigest == source.expectedDigest &&
                ndn::Name(committed.packetSet->objectName) == ndn::Name(object),
                "benchmark signed publication did not commit the original packet set");
      };
      std::vector<Group> groups;
      if (phaseOption == "read") {
        // A staged reader trusts only the frozen expectation and the recorded
        // group reference; every object is still fetched and verified through
        // the production API below.
        std::ifstream referenceInput(options.at("--reference"));
        require(bool(referenceInput), "benchmark reference open failed");
        const auto reference = Json::parse(referenceInput, nullptr, false);
        require(!reference.is_discarded() &&
                reference.at("schema") == "ndnsf-repo-file-benchmark-reference-v1" &&
                reference.at("fileBytes") == fileBytes &&
                reference.at("sha256") == expected &&
                reference.at("groups").is_array() &&
                reference.value("authentication", "") == authentication &&
                reference.at("signingCertificate") == certificate.getName().toUri() &&
                reference.at("contentSegmentBytes") == contentBytes,
                "benchmark reference identity mismatch");
        for (const auto& item : reference.at("groups")) {
          Group group;
          group.prefix = ndn::Name(item.at("prefix").get<std::string>());
          group.packetCount = item.at("packetCount").get<size_t>();
          group.wireDigest = item.at("wireSha256").get<std::string>();
          group.payloadBytes = item.at("payloadBytes").get<uint64_t>();
          group.wireBytes = item.at("wireBytes").get<uint64_t>();
          require(group.packetCount > 0 &&
                  group.packetCount <= maxSourcePackets &&
                  group.payloadBytes > 0 &&
                  group.payloadBytes == std::min<uint64_t>(group.packetCount * contentBytes,
                                                           fileBytes - payloadBytes) &&
                  group.packetCount == (group.payloadBytes + contentBytes - 1) / contentBytes &&
                  group.wireBytes >= group.payloadBytes &&
                  group.wireBytes <= repo::REPO_USER_STORAGE_OBJECT_MAX_BYTES,
                  "benchmark reference group invalid");
          payloadBytes += group.payloadBytes;
          wireBytes += group.wireBytes;
          groups.push_back(std::move(group));
        }
        require(payloadBytes == fileBytes, "benchmark reference payload size mismatch");
        require(reference.value("orderedWireSha256", "") == orderedWireDigest(groups),
                "benchmark reference ordered wire digest mismatch");
      }
      if (phaseOption != "read") {
      ndn::KeyChain packetKeys;
      ndn::Name publication(identity);
      publication.append("repo-file-benchmark").appendVersion(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count()));
      std::ifstream input(source, std::ios::binary);
      require(bool(input), "benchmark source open failed");
      ndn::util::Sha256 sourceHash;
      const auto publicationRow = [&](const Measurement& measurement, const Group& group,
                                      size_t index, const char* rowPhase) {
        auto row = measurement.result();
        row.update(Json{{"phase", rowPhase}, {"group", index},
          {"payloadBytes", group.payloadBytes}, {"wireBytes", group.wireBytes},
          {"packets", group.packetCount}, {"originalWireSha256", group.wireDigest},
          {"objectName", rootName(group).toUri(ndn::name::UriFormat::CANONICAL)},
          {"authentication", authentication},
          {"certificateSignedPackets", 1},
          {"minimumWireBytes", group.minimumWireBytes},
          {"maximumWireBytes", group.maximumWireBytes},
          {"publicationMode", "bounded-pipeline"},
          {"publicationMaxActiveCommits", writeCapacity},
          {"cpuScope", "process CPU during overlapping group interval"}});
        return row;
      };
      const Measurement publicationTime;
      using CompletionOrder = di::NativeModelCommitPipeline::CompletionOrder;
      di::NativeModelCommitPipeline pipeline(current, NDNSF_DI_WIRE_LIMIT, writeCapacity,
        CompletionOrder::READY);
      while (payloadBytes < fileBytes) {
        const Measurement groupTime;
        Group group;
        group.prefix = ndn::Name(publication).append(std::to_string(groupIndex));
        repo::PacketSource packetSource;
        packetSource.packetOffsets.push_back(0);
        const auto groupPackets = std::min<uint64_t>(maxSourcePackets,
          (fileBytes - payloadBytes + contentBytes - 1) / contentBytes);
        const auto appendOriginal = [&](const ndn::Data& packet) {
          const auto& wire = packet.wireEncode();
          group.wireBytes += wire.size();
          packetSource.packetNames.push_back(packet.getName().toUri(
            ndn::name::UriFormat::CANONICAL));
          packetSource.packetOffsets.push_back(group.wireBytes);
          group.minimumWireBytes = std::min<uint64_t>(group.minimumWireBytes, wire.size());
          group.maximumWireBytes = std::max<uint64_t>(group.maximumWireBytes, wire.size());
        };
        std::vector<ndn::ConstBufferPtr> manifestContent;
        manifestContent.reserve(groupPackets);
        for (size_t segment = 0; segment < groupPackets; ++segment) {
          current();
          const auto count = static_cast<size_t>(std::min<uint64_t>(
            contentBytes, fileBytes - payloadBytes));
          auto manifestPayload = std::make_shared<ndn::Buffer>(count);
          auto* bytes = manifestPayload->data();
          input.read(reinterpret_cast<char*>(bytes), count);
          require(static_cast<size_t>(input.gcount()) == count, "benchmark source truncated");
          sourceHash.update(ndn::span<const uint8_t>(bytes, count));
          manifestContent.push_back(std::move(manifestPayload));
          ++group.packetCount;
          group.payloadBytes += count;
          payloadBytes += count;
        }
        auto manifest = std::make_shared<repo::RepoPreparedManifest>(
          ndn_service_framework::ManifestPublication::prepare(packetKeys,
          ndn::security::signingByCertificate(certificate), manifestScope(identity, group.prefix),
          {manifestGroupSize, repo::REPO_USER_STORAGE_OBJECT_MAX_BYTES,
           static_cast<uint32_t>(groupPackets)}, manifestContent, {}, ndn::time::seconds(60)));
        const auto& root = manifest->publication().packets().front();
        const auto signatureType = keyType == ndn::KeyType::EC
          ? ndn::tlv::SignatureSha256WithEcdsa : ndn::tlv::SignatureSha256WithRsa;
        require(root.getSignatureType() == signatureType &&
                root.getSignatureInfo().getKeyLocator().getName() == certificate.getName(),
                "benchmark manifest root signer mismatch");
        for (const auto& packet : manifest->publication().packets()) {
          appendOriginal(packet);
        }
        group.wireDigest = manifest->wireSha256();
        const auto preparationEnd = std::chrono::duration_cast<std::chrono::nanoseconds>(
          Clock::now().time_since_epoch()).count();
        auto prepared = std::make_shared<Group>(std::move(group));
        const auto index = groupIndex;
        groups.resize(index + 1);
        pipeline.submit(prepared->wireBytes,
          [&, packetSource = std::move(packetSource), manifest = std::move(manifest), prepared, index,
           preparationEnd, groupTime](const di::NativeModelCommitPipeline::CurrentCheck& active)
            mutable {
            const Measurement commitTime;
            try {
              commitSecured(std::move(packetSource), *manifest, *prepared, active);
              auto row = publicationRow(commitTime, *prepared, index, "publication-commit");
              row["status"] = "COMMITTED_MANIFEST_VERIFIED";
              row["preparationStartMonotonicNs"] = std::chrono::duration_cast<
                std::chrono::nanoseconds>(groupTime.wall.time_since_epoch()).count();
              row["preparationEndMonotonicNs"] = preparationEnd;
              record(std::move(row));
            }
            catch (const std::exception& error) {
              try {
                auto row = publicationRow(commitTime, *prepared, index, "publication-commit");
                row["status"] = "FAILED_OR_AMBIGUOUS";
                row["error"] = error.what();
                row["preparationEndMonotonicNs"] = preparationEnd;
                record(std::move(row));
              }
              catch (...) {}
              throw;
            }
          }, [&, prepared, groupTime, preparationEnd, index] {
            wireBytes += prepared->wireBytes;
            auto row = publicationRow(groupTime, *prepared, index, "publication");
            row["status"] = "COMMITTED_MANIFEST_VERIFIED";
            row["preparationEndMonotonicNs"] = preparationEnd;
            row["timingBoundary"] = "preparation start to owner-observed durable confirmation";
            record(std::move(row));
            groups[index] = std::move(*prepared);
          });
        ++groupIndex;
      }
      require(input.peek() == std::char_traits<char>::eof() && digest(sourceHash) == expected,
              "benchmark source SHA-256/size mismatch");
      pipeline.finish();
      auto published = publicationTime.result();
      published.update(Json{{"phase", "publication-total"}, {"payloadBytes", payloadBytes},
        {"wireBytes", wireBytes}, {"sha256", expected}, {"groups", groups.size()},
        {"publicationIncludesReadback", false}, {"publicationMode", "bounded-pipeline"},
        {"sourceGroupLimit", maxSourcePackets}, {"compactManifestInsert", compactInsert},
        {"publicationMaxActiveCommits", writeCapacity}});
      record(std::move(published));
      if (phaseOption == "write") {
        // The reference is an input record for a later independent reader, not
        // a second Repo or publication authority. Write it atomically and sync
        // before claiming the staged write complete.
        const auto orderedWire = orderedWireDigest(groups);
        Json referenceGroups = Json::array();
        for (const auto& group : groups) {
          referenceGroups.push_back(Json{{"prefix", group.prefix.toUri(ndn::name::UriFormat::CANONICAL)},
            {"packetCount", group.packetCount}, {"payloadBytes", group.payloadBytes},
            {"wireBytes", group.wireBytes}, {"wireSha256", group.wireDigest}});
        }
        const auto referencePath = options.at("--reference");
        const auto temporary = referencePath + ".tmp";
        Json reference{{"schema", "ndnsf-repo-file-benchmark-reference-v1"},
          {"fileBytes", fileBytes}, {"sha256", expected}, {"contentSegmentBytes", contentBytes},
          {"orderedWireSha256", orderedWire}, {"groups", std::move(referenceGroups)}};
        reference["authentication"] = authentication;
        reference["signingCertificate"] = certificate.getName().toUri();
        {
          const int descriptor = ::open(temporary.c_str(),
            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
          require(descriptor >= 0, "cannot create exclusive benchmark reference staging file");
          const auto removeTemporary = ndn::make_scope_exit([&] { ::unlink(temporary.c_str()); });
          const auto closeReference = ndn::make_scope_exit([&] { ::close(descriptor); });
          writeAndSync(descriptor, di::nativeCanonicalJson(reference) + "\n",
                       "benchmark reference write failed");
          require(::link(temporary.c_str(), referencePath.c_str()) == 0,
                  "cannot publish new benchmark reference");
        }
        auto parent = std::filesystem::path(referencePath).parent_path();
        if (parent.empty()) parent = ".";
        const int directory = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        require(directory >= 0, "cannot open benchmark reference directory");
        const auto closeDirectory = ndn::make_scope_exit([&] { ::close(directory); });
        require(::fsync(directory) == 0, "benchmark reference directory sync failed");
        auto referenceRow = total.result();
        referenceRow.update(Json{{"phase", "reference"}, {"groups", groups.size()},
          {"orderedWireSha256", orderedWire},
          {"status", "REFERENCE_WRITTEN"}});
        record(std::move(referenceRow));
        auto written = total.result();
        written.update(Json{{"phase", "complete"}, {"pass", true}, {"fileBytes", fileBytes},
          {"sha256", expected}, {"wireBytes", wireBytes}, {"groups", groups.size()},
          {"contentSegmentBytes", contentBytes}, {"stagedPhase", "write"},
          {"authentication", authentication},
          {"publicationMode", "bounded-pipeline"},
          {"publicationMaxActiveCommits", writeCapacity}});
        record(written);
        return written;
      }
      }
      phase = "retrieval";
      const Measurement retrievalTime;
      ndn::util::Sha256 restored;
      uint64_t restoredBytes = 0;
      using OwnerPacketSet = std::shared_ptr<const repo::VerifiedRepoUserStoragePacketSetV1>;
      std::array<std::future<OwnerPacketSet>, MAX_MANIFEST_READ_GROUPS> pending;
      std::mutex readFailureMutex;
      std::exception_ptr readFailure;
      size_t failedReadIndex = 0;
      const auto fetchGroup = [&](size_t index) {
        const Measurement fetchTime;
        const auto& group = groups[index];
        try {
          current();
          repo::RepoDataFetch request;
          auto& claim = request.ownerClaim.emplace();
          claim.objectName = rootName(group).toUri(ndn::name::UriFormat::ALTERNATE);
          claim.target = packetTarget;
          claim.segmentManifest = std::make_shared<const ndn_service_framework::SegmentManifestScope>(
            manifestScope(identity, group.prefix));
          claim.targetedExactOwnerClaims = targetedOwnerClaims;
          if (boundedRead) {
            claim.manifestFetchWindow = readWindow;
            claim.maxPacketWireBytes = group.wireBytes;
          }
          repo::RepoOperationOptions operation;
          operation.deadline = deadline;
          operation.requireCurrent = current;
          auto result = client.fetchData(request, operation);
          require(result.ownerPacketSet &&
                  result.ownerPacketSet->manifest().sha256 == group.wireDigest,
                  "benchmark signed retrieval did not verify the current Owner claim");
          require(result.wireBytes == group.wireBytes, "benchmark group wire size mismatch");
          auto row = fetchTime.result();
          row.update(Json{{"phase", "retrieval-fetch"}, {"group", index}});
          record(std::move(row));
          return std::move(result.ownerPacketSet);
        }
        catch (...) {
          std::lock_guard lock(readFailureMutex);
          if (!readFailure) {
            readFailure = std::current_exception();
            failedReadIndex = index;
          }
          cancelled.store(true);
          throw;
        }
      };
      const auto submitRead = [&](size_t index) {
        current();
        const auto policy = readGroups > 1 ? std::launch::async : std::launch::deferred;
        pending[index % readGroups] = std::async(policy, fetchGroup, index);
      };
      try {
        for (size_t index = 0; index < std::min(readGroups, groups.size()); ++index) {
          submitRead(index);
        }
        for (groupIndex = 0; groupIndex < groups.size(); ++groupIndex) {
          const Measurement groupTime;
          const auto& group = groups[groupIndex];
          std::vector<ndn::Name> names;
          const auto scope = manifestScope(identity, group.prefix);
          names.push_back(scope.rootName());
          const auto pages = ndn_service_framework::SegmentManifestVerifier::pageCountFor(
            static_cast<uint32_t>(group.packetCount));
          for (uint32_t page = 0; page < pages; ++page) {
            names.push_back(scope.pageName(page));
          }
          const auto firstSource = names.size();
          for (size_t segment = 0; segment < group.packetCount; ++segment) {
            names.push_back(scope.sourceName(static_cast<uint32_t>(segment)));
          }
          ndn::util::Sha256 wireHash;
          current();
          auto ownerPackets = pending[groupIndex % readGroups].get();
          const auto& packets = ownerPackets->packetWires();
          current();
          require(packets.size() == names.size(), "benchmark packet count changed");
          const auto next = groupIndex + readGroups;
          const bool overlapNext = readGroups > 1 && next < groups.size();
          // The completed fetch has released its network slot. Keep at most
          // one completed group alongside the bounded fetches for the oracle.
          if (overlapNext)
            submitRead(next);
          const auto groupStart = restoredBytes;
          for (size_t index = 0; index < packets.size(); ++index) {
            const auto& wire = packets[index];
            wireHash.update(ndn::span<const uint8_t>(wire.data(), wire.size()));
            const ndn::Data packet(ndn::Block(ndn::span<const uint8_t>(wire.data(), wire.size())));
            require(packet.getName() == names[index], "benchmark packet name changed");
            if (index < firstSource) {
              continue;
            }
            const auto& content = packet.getContent();
            restored.update(ndn::span<const uint8_t>(content.value(), content.value_size()));
            restoredBytes += content.value_size();
          }
          const auto receivedDigest = digest(wireHash);
          require(receivedDigest == group.wireDigest, "benchmark original wire changed");
          require(restoredBytes - groupStart == group.payloadBytes,
                  "benchmark group payload size mismatch");
          auto row = groupTime.result();
          row.update(Json{{"phase", phase}, {"group", groupIndex},
            {"payloadBytes", group.payloadBytes}, {"wireBytes", group.wireBytes},
            {"originalWireSha256", receivedDigest},
            {"authentication", authentication}, {"manifestControlPackets", firstSource},
            {"status", "VERIFIED"}});
          record(std::move(row));
          if (!overlapNext && next < groups.size()) submitRead(next);
        }
      }
      catch (...) {
        cancelled.store(true);
        for (auto& job : pending) {
          if (job.valid()) job.wait();
        }
        if (readFailure) {
          groupIndex = failedReadIndex;
          std::rethrow_exception(readFailure);
        }
        throw;
      }
      require(restoredBytes == fileBytes && digest(restored) == expected,
              "benchmark reconstructed file SHA-256/size mismatch");
      auto retrieved = retrievalTime.result();
      retrieved.update(Json{{"phase", "retrieval-total"}, {"payloadBytes", restoredBytes},
        {"targetedOwnerClaims", targetedOwnerClaims},
        {"wireBytes", wireBytes}, {"sha256", expected}, {"readMaxGroups", readGroups},
        {"manifestReadWindowPerGroup", readWindow}});
      record(std::move(retrieved));
      auto result = total.result();
      result.update(Json{{"phase", "complete"}, {"pass", true}, {"fileBytes", fileBytes},
        {"sha256", expected}, {"wireBytes", wireBytes}, {"groups", groups.size()},
        {"contentSegmentBytes", contentBytes},
        {"authentication", authentication},
        {"stagedPhase", phaseOption == "read" ? "read" : "write-read"},
        {"retainedGroupMetadata", "prefix/count/digest only; names regenerated per read group"},
        {"scope", "Native original-packet file I/O; publication confirms durable manifest; "
                   "retrieval may hit Repo memory/OS caches; no inference"}});
      if (phaseOption != "read") {
        result["publicationIncludesReadback"] = false;
        result["publicationMode"] = "bounded-pipeline";
        result["publicationMaxActiveCommits"] = writeCapacity;
      }
      record(result);
      return result;
    }
    catch (const std::exception& error) {
      auto failure = total.result();
      // In a standalone read both counters came from the reference, not a local write.
      failure.update(Json{{"phase", phase}, {"group", groupIndex}, {"pass", false},
        {"generatedPayloadBytes", phaseOption == "read" ? 0 : payloadBytes},
        {"committedWireBytes", phaseOption == "read" ? 0 : wireBytes},
        {"error", error.what()}});
      record(std::move(failure));
      throw;
    }
  });
  while (work.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    try { face.processEvents(ndn::time::milliseconds(10)); }
    catch (...) { cancelled.store(true); }
  }
  // The user owns the face callbacks and the SVS timers. Drain queued events
  // while it is still alive, then release it; pumping the face after the user
  // is destroyed would dispatch callbacks against freed framework state.
  face.processEvents(ndn::time::milliseconds(10));
  user.reset();
  const auto result = work.get();
  std::cout << di::nativeCanonicalJson(result) << std::endl;
  return 0;
}
} // namespace

namespace {

/** Diagnostic only: capture the faulting thread's stack for the T012 crash. */
void
onFatalSignal(int signalNumber)
{
  void* frames[64];
  const int count = ::backtrace(frames, 64);
  char header[64];
  const int length = std::snprintf(header, sizeof(header), "BENCHMARK_FATAL_SIGNAL %d\n",
                                   signalNumber);
  if (length > 0) {
    const auto written = ::write(STDERR_FILENO, header, static_cast<std::size_t>(length));
    (void)written;
  }
  ::backtrace_symbols_fd(frames, count, STDERR_FILENO);
  ::_exit(128 + signalNumber);
}

} // namespace

int
main(int argc, char** argv)
{
  // Diagnostic only: capture the faulting PC and stack for the T012 crash.
  struct sigaction action {};
  action.sa_sigaction = [] (int signalNumber, siginfo_t*, void* context) {
    const auto* uc = static_cast<const ucontext_t*>(context);
    const auto pc = static_cast<unsigned long long>(uc->uc_mcontext.gregs[REG_RIP]);
    char header[96];
    const int length = std::snprintf(header, sizeof(header),
                                     "BENCHMARK_FATAL_SIGNAL %d pc=0x%llx\n",
                                     signalNumber, pc);
    if (length > 0) {
      const auto written = ::write(STDERR_FILENO, header, static_cast<std::size_t>(length));
      (void)written;
    }
    onFatalSignal(signalNumber);
  };
  action.sa_flags = SA_SIGINFO;
  sigemptyset(&action.sa_mask);
  ::sigaction(SIGSEGV, &action, nullptr);
  ::sigaction(SIGABRT, &action, nullptr);
  try { return run(argc, argv); }
  catch (const std::exception& error) {
    std::cerr << "REPO_FILE_BENCHMARK_FAILED: " << error.what() << '\n';
    return 1;
  }
}
