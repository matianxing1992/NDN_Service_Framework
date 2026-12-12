#include "repo-test-directory.hpp"
#include "ndnsf-distributed-repo/repo-client-compat.hpp"
#include "ndnsf-distributed-repo/repo-store-api.hpp"
#include "ndnsf-distributed-repo/RepoCore.hpp"
#include "ndnsf-distributed-repo/RepoNode.hpp"
#include "ndnsf-distributed-repo/RepoTypes.hpp"
#include "ndnsf-distributed-repo/FilesystemRepoStoreBackend.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"

#include "ndn-service-framework/LocalServiceRegistry.hpp"

#include <ndn-cxx/security/key-chain.hpp>

#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

int
main()
try
{
  using namespace ndnsf_distributed_repo;

  ndn::KeyChain keyChain("pib-memory:", "tpm-memory:");
  ndn::Name signerIdentity("/example/repo/user/smoke");
  signerIdentity.appendNumber(static_cast<uint64_t>(getpid()));
  const auto signingIdentity = keyChain.createIdentity(signerIdentity);
  const RepoTestDirectory scratch;
  const auto& packetRoot = scratch.path();
  const auto embeddedCoreSqlitePath = (packetRoot / "core.sqlite3").string();
  const auto embeddedNodeSqlitePath = (packetRoot / "embedded.sqlite3").string();

  const std::vector<uint8_t> payload = {'n', 'd', 'n', 's', 'f', '-', 'r', 'e', 'p', 'o'};
  std::vector<StorageCapability> candidates = {
    {"/repo/A", 1024 * 1024, 0, 0.10, 0.99, "rack-a", {"model", "intermediate"}},
    {"/repo/B", 512 * 1024, 0, 0.05, 0.98, "rack-b", {"model"}},
    {"/repo/C", 256, 0, 0.01, 1.00, "rack-c", {"intermediate"}},
  };
  StorageCapability localOnlyRepo;
  localOnlyRepo.repoNode = "/repo/in-app-local-only";
  localOnlyRepo.freeBytes = 4 * 1024 * 1024;
  localOnlyRepo.availabilityScore = 1.0;
  localOnlyRepo.repoMode = "in-app";
  localOnlyRepo.acceptsBackupReplica = false;
  candidates.push_back(localOnlyRepo);

  PlacementPolicy policy;
  policy.replicationFactor = 2;

  const auto replicas = selectReplicas(candidates, policy, payload.size());
  if (replicas.size() != 2) {
    std::cerr << "expected two replicas, got " << replicas.size() << "\n";
    return 1;
  }
  for (const auto& replica : replicas) {
    if (replica.repoNode == localOnlyRepo.repoNode) {
      std::cerr << "in-app local-only repo must not be selected as backup replica\n";
      return 1;
    }
  }

  const ndn::Name prefix(RepoClient::DEFAULT_SERVICE_NAME);
  RepoNode node(prefix,
                {"/repo/A", 1024 * 1024, 0, 0.10, 0.99, "rack-a",
                 {"model", "intermediate"}},
                makeTieredRepoStore(makeFilesystemRepoStore((packetRoot / "store").string(),
                  1U << 20, 1U << 20), 4096));
  StorageCapability persistentModeProbe;
  persistentModeProbe.repoNode = "/repo/A";
  persistentModeProbe.repoMode = "persistent";
  StorageCapability inAppModeProbe;
  inAppModeProbe.repoNode = "/repo/in-app";
  inAppModeProbe.repoMode = "in-app";
  inAppModeProbe.acceptsBackupReplica = false;
  if (!isPersistentRepo(persistentModeProbe) ||
      !isInAppRepo(inAppModeProbe)) {
    std::cerr << "repo mode helpers mismatch\n";
    return 1;
  }
  StoreOptions options;
  options.objectType = "model";
  options.replicationFactor = policy.replicationFactor;
  options.policyEpoch = "/Policy/demo/v1";
  for (const auto& replica : replicas) {
    options.replicaNodes.push_back(replica.repoNode);
  }
  const auto manifest = RepoStoreApi::put(node,
                                        "/example/repo/user/NDNSF-DISTRIBUTED-REPO/OBJECT/"
                                        "NDNSF-DI/ARTIFACT/demo/object",
                                        payload,
                                        options);
  const auto fetched = RepoStoreApi::get(node, manifest.objectName);
  const auto manifestResponse = node.handleManifest(toBytes(manifest.objectName));
  const auto capabilityResponse = node.handleCapability();
  const auto listed = RepoStoreApi::list(node);
  const auto catalogStatus = RepoStoreApi::catalogStatus(node);
  const auto catalogSnapshot = RepoStoreApi::catalogSnapshot(node);
  const auto catalogLookup = RepoStoreApi::catalogLookup(node, manifest.objectName);
  const bool removed = RepoStoreApi::remove(node, manifest.objectName);
  const auto catalogDeltaAfterDelete = RepoStoreApi::catalogDelta(node,
                                                                catalogStatus.catalogEpoch);

  if (fetched != payload) {
    std::cerr << "stored object not found\n";
    return 1;
  }
  if (toString(manifestResponse).find(manifest.objectName) == std::string::npos ||
      listed.empty() || listed.front().objectName != manifest.objectName ||
      toString(capabilityResponse).find("/repo/A") == std::string::npos ||
      catalogStatus.repoNode != "/repo/A" ||
      catalogSnapshot.entries.empty() ||
      catalogLookup.manifest.objectName != manifest.objectName ||
      catalogDeltaAfterDelete.entries.empty() ||
      catalogDeltaAfterDelete.entries.back().state != "DELETED" ||
      !removed) {
    std::cerr << "repo node response mismatch\n";
    return 1;
  }

  const auto clientManifest = RepoClientCompat::makeManifest(
    "/example/repo/user/NDNSF-DISTRIBUTED-REPO/OBJECT/"
    "NDNSF-DI/ARTIFACT/demo/client-object",
    "model",
    payload,
    policy.replicationFactor,
    {"/repo/A", "/repo/B"},
    "/Policy/demo/v1");
  if (clientManifest.sha256 != manifest.sha256) {
    std::cerr << "client manifest hash mismatch\n";
    return 1;
  }

  std::vector<uint8_t> largePayload;
  for (int i = 0; i < 37; ++i) {
    largePayload.push_back(static_cast<uint8_t>('A' + (i % 26)));
  }
  StoreOptions segmentedOptions;
  segmentedOptions.objectType = "large-model";
  segmentedOptions.replicationFactor = 1;
  segmentedOptions.replicaNodes = {"/repo/A"};
  segmentedOptions.policyEpoch = "/Policy/demo/v1";
  const auto segmentedManifest = RepoStoreApi::putSegmented(
    node,
    "/example/repo/user/NDNSF-DISTRIBUTED-REPO/OBJECT/large/direct-object",
    largePayload,
    segmentedOptions,
    8);
  if (segmentedManifest.segmentCount <= 1 ||
      RepoStoreApi::getSegmented(node, segmentedManifest) != largePayload ||
      RepoStoreApi::getObject(node, segmentedManifest) != largePayload ||
      node.getManifest(segmentedManifest.objectName).segmentCount !=
        segmentedManifest.segmentCount) {
    std::cerr << "direct segmented repo object mismatch\n";
    return 1;
  }

  StoreOptions insertPayloadOptions;
  insertPayloadOptions.objectType = "signed-payload-data";
  using namespace ndn_service_framework;
  const std::string representation = "{\"encoding\":\"raw\",\"segmentBytes\":8}";
  auto insertPrefix = makeProducerDataPrefix(signerIdentity, "BLOB");
  insertPrefix.append(makeNamingDigestComponent(sha256Hex(largePayload))).append("REPRESENTATION")
    .append(makeNamingDigestComponent(computeNamingDigest("ndnsf-naming/representation",
      {{1, 5, std::vector<uint8_t>(representation.begin(), representation.end())}}))).append("DATA");
  const auto insertPayloadStatus = RepoStoreApi::insertPayload(
    node,
    insertPrefix.toUri(ndn::name::UriFormat::CANONICAL),
    largePayload,
    keyChain,
    ndn::security::SigningInfo(signingIdentity),
    insertPayloadOptions,
    8);
  const auto insertPayloadManifest = node.getManifest(insertPayloadStatus.objectName);
  if (insertPayloadStatus.state != "DONE" ||
      insertPayloadStatus.completedSegments <= 1 ||
      insertPayloadManifest.segmentCount != insertPayloadStatus.completedSegments ||
      insertPayloadManifest.packetNames.size() != insertPayloadStatus.completedSegments ||
      node.getDataPacket(insertPayloadManifest.packetNames.front()).empty()) {
    std::cerr << "repo payload insert did not produce signed Data segments\n";
    return 1;
  }

  RepoDataReference noFetcherReference;
  noFetcherReference.objectName =
    "/example/repo/user/NDNSF-DISTRIBUTED-REPO/OBJECT/app-owned/no-fetcher";
  noFetcherReference.dataPrefix =
    "/example/repo/user/NDNSF-DISTRIBUTED-REPO/UPLOAD/DATA/no-fetcher";
  noFetcherReference.hasFinalSegment = true;
  noFetcherReference.finalSegment = 1;
  const auto noFetcherStatus = RepoStoreApi::insert(node, noFetcherReference);
  if (noFetcherStatus.state != "FAILED" ||
      noFetcherStatus.message.find("SegmentFetcher") == std::string::npos) {
    std::cerr << "repo store-from-reference missing fetcher did not fail visibly\n";
    return 1;
  }

  const std::string fetchedDataPrefix = insertPrefix.toUri(ndn::name::UriFormat::CANONICAL);
  const auto packets = RepoStoreApi::getDataPackets(node, insertPayloadManifest);
  RepoNode replica(prefix, {"/repo/B", 1U << 20, 0, 0.05, 0.98, "rack-b", {"model"}},
                   makeFilesystemRepoStore((packetRoot / "replica").string(), 1U << 20, 1U << 20));
  replica.setDataReferenceFetcher([&] (const RepoDataReference& request) {
    if (request.dataPrefix != fetchedDataPrefix)
      throw std::runtime_error("unexpected reference prefix");
    return packets;
  });
  RepoDataReference reference;
  reference.objectName = insertPayloadStatus.objectName;
  reference.dataPrefix = fetchedDataPrefix;
  reference.hasFinalSegment = true;
  reference.finalSegment = packets.size() - 1;
  reference.expectedSize = insertPayloadManifest.size;
  reference.expectedSha256 = insertPayloadManifest.sha256;
  reference.objectType = insertPayloadManifest.objectType;

  auto truncated = reference;
  --truncated.finalSegment;
  const auto rejected = RepoStoreApi::insert(replica, truncated);
  if (rejected.state != "FAILED" ||
      rejected.message.find("packet count does not match requested segment range") ==
        std::string::npos || !RepoStoreApi::list(replica).empty()) {
    std::cerr << "repo did not reject a mismatched reference before storing packets\n";
    return 1;
  }
  const auto stored = RepoStoreApi::insert(replica, reference);
  const auto observed = RepoStoreApi::status(replica, stored.operationId);
  if (stored.state != "DONE" || observed.state != "DONE" ||
      observed.completedSegments != packets.size() ||
      RepoStoreApi::getDataPackets(replica, replica.getManifest(reference.objectName)) != packets) {
    std::cerr << "repo store-from-reference wire packet path mismatch " << stored.message << "\n";
    return 1;
  }

  RepoCore embeddedCore({"/repo/embedded", 1024 * 1024, 0, 0.0, 1.0,
                         "local", {"embedded"}},
                        makeTieredRepoStore(embeddedCoreSqlitePath, 4096));
  const auto embeddedManifest = embeddedCore.put(
    "/example/repo/user/NDNSF-DISTRIBUTED-REPO/OBJECT/local/core-object",
    payload,
    "embedded-object");
  if (embeddedCore.get(embeddedManifest.objectName) != payload ||
      embeddedCore.getManifest(embeddedManifest.objectName).sha256 !=
        embeddedManifest.sha256 ||
      embeddedCore.list().empty()) {
    std::cerr << "repo core direct API mismatch\n";
    return 1;
  }

  ndn_service_framework::LocalServiceRegistry localRegistry;
  RepoNode embeddedNode(
    prefix,
    {"/repo/in-app", 1024 * 1024, 0, 0.0, 1.0, "local", {"embedded"}},
    makeTieredRepoStore(embeddedNodeSqlitePath, 4096));
  embeddedNode.registerLocalServices(localRegistry);
  if (!localRegistry.hasService(makeRepoServiceName(prefix, "STORE")) ||
      !localRegistry.hasService(makeRepoServiceName(prefix, "CATALOG_STATUS")) ||
      !localRegistry.hasService(makeRepoServiceName(prefix, "CACHE_STATUS"))) {
    std::cerr << "embedded repo block local services not registered\n";
    return 1;
  }
  const auto localManifest = RepoClientCompat::localPut(
    localRegistry, prefix, "/example/repo/user/NDNSF-DISTRIBUTED-REPO/OBJECT/local/block-object",
    payload, segmentedOptions);
  const auto& name = localManifest.objectName;
  const auto localCatalogStatus = RepoClientCompat::localCatalogStatus(localRegistry, prefix);
  const auto localCacheStatus = RepoClientCompat::localCacheStatus(localRegistry, prefix);
  const auto localCatalogLookup = RepoClientCompat::localCatalogLookup(localRegistry, prefix, name);
  const auto storedManifest = RepoClientCompat::localGetManifest(localRegistry, prefix, name);
  if (RepoClientCompat::localGet(localRegistry, prefix, name) != payload ||
      storedManifest.sha256 != localManifest.sha256 ||
      RepoClientCompat::localList(localRegistry, prefix).empty() ||
      localCatalogStatus.repoNode != "/repo/in-app" ||
      localCacheStatus.storageBackend != "tiered" ||
      localCacheStatus.authoritativeBackend != "sqlite" ||
      localCatalogLookup.manifest.objectName != name ||
      !RepoClientCompat::localRemove(localRegistry, prefix, name)) {
    std::cerr << "embedded repo block local API mismatch\n";
    return 1;
  }

  const auto sqlitePath = packetRoot / "restart.sqlite3";
  const std::string persistentObjectName =
    "/example/repo/user/NDNSF-DISTRIBUTED-REPO/OBJECT/local/persistent-object";
  {
    RepoCore persistentCore(
      {"/repo/persistent", 1024 * 1024, 0, 0.0, 1.0, "local", {"persistent"}},
      makeTieredRepoStore(sqlitePath.string(), 4096));
    persistentCore.put(persistentObjectName, payload, "persistent-object");
    if (persistentCore.cacheStatus().authoritativeBackend != "sqlite" ||
        persistentCore.cacheStatus().entryCount != 1) {
      std::cerr << "tiered repo initial cache status mismatch\n";
      return 1;
    }
  }
  uint64_t deletedCatalogEpoch = 0;
  {
    RepoCore restartedCore(
      {"/repo/persistent", 1024 * 1024, 0, 0.0, 1.0, "local", {"persistent"}},
      makeTieredRepoStore(sqlitePath.string(), 4096));
    const auto restartedCatalog = restartedCore.catalogStatus();
    const auto restartedSnapshot = restartedCore.catalogSnapshot();
    const auto restartedDelta = restartedCore.catalogDelta(restartedSnapshot.catalogEpoch);
    if (restartedCore.get(persistentObjectName) != payload ||
        restartedCore.get(persistentObjectName) != payload ||
        restartedCore.getManifest(persistentObjectName).objectType !=
          "persistent-object" ||
        restartedCatalog.objectCount != 1 ||
        restartedSnapshot.entries.size() != 1 ||
        restartedSnapshot.entries.front().manifest.objectName != persistentObjectName ||
        !restartedCatalog.reconciliationRequired || !restartedDelta.entries.empty() ||
        restartedCore.cacheStatus().misses != 1 ||
        restartedCore.cacheStatus().hits != 1) {
      std::cerr << "sqlite repo restart fetch mismatch\n";
      return 1;
    }
    if (!restartedCore.remove(persistentObjectName)) {
      std::cerr << "sqlite repo restart delete mismatch\n";
      return 1;
    }
    const auto deletion = restartedCore.catalogDelta(restartedSnapshot.catalogEpoch);
    if (deletion.entries.size() != 1 || deletion.entries.front().state != "DELETED" ||
        deletion.entries.front().manifest.objectName != persistentObjectName) {
      std::cerr << "sqlite repo did not report the deletion before restart\n";
      return 1;
    }
    deletedCatalogEpoch = deletion.catalogEpoch;
  }
  {
    RepoCore emptyAfterDelete(
      {"/repo/persistent", 1024 * 1024, 0, 0.0, 1.0, "local", {"persistent"}},
      makeTieredRepoStore(sqlitePath.string(), 4096));
    // A new process has no journal for the previous process's deletion cursor.
    try {
      emptyAfterDelete.catalogDelta(deletedCatalogEpoch);
      std::cerr << "sqlite repo accepted a stale deletion cursor\n";
      return 1;
    }
    catch (const std::runtime_error& error) {
      if (std::string_view(error.what()) != "repo-catalog-delta-history-unavailable")
        throw;
    }
    const auto snapshot = emptyAfterDelete.catalogSnapshot();
    if (deletedCatalogEpoch == 0 ||
        emptyAfterDelete.catalogStatus().objectCount != 0 ||
        !emptyAfterDelete.catalogStatus().reconciliationRequired ||
        !snapshot.entries.empty() ||
        !emptyAfterDelete.catalogDelta(snapshot.catalogEpoch).entries.empty()) {
      std::cerr << "sqlite repo empty restart lost catalog reconciliation\n";
      return 1;
    }
  }

  std::cout << "DISTRIBUTED_REPO_SMOKE_OK "
            << toString(manifestResponse) << "\n";
  return 0;
}
catch (const std::exception& error) {
  std::cerr << "DISTRIBUTED_REPO_SMOKE_FAIL " << error.what() << "\n";
  return 1;
}
