#include "repo-test-directory.hpp"
#include "ndnsf-distributed-repo/FilesystemRepoStoreBackend.hpp"
#include "ndnsf-distributed-repo/repo-client-compat.hpp"
#include "ndnsf-distributed-repo/RepoNode.hpp"

#include "ndn-service-framework/LocalServiceRegistry.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace ndnsf_distributed_repo;

namespace {

void
require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

template<typename Operation>
void
requireRejection(const std::string& reason, Operation operation)
{
  try {
    operation();
  }
  catch (const std::runtime_error& error) {
    if (std::string(error.what()).find(reason) != std::string::npos)
      return;
    throw;
  }
  throw std::runtime_error("expected Repo rejection " + reason);
}

RepoObjectManifest
makeRangeManifest(const std::string& objectName,
                  const std::vector<uint8_t>& payload)
{
  RepoObjectManifest manifest;
  manifest.objectName = objectName;
  manifest.objectType = "spec188-range-transfer";
  manifest.sha256 = sha256Hex(payload);
  manifest.size = payload.size();
  manifest.segmentCount = 1;
  manifest.generation = 1;
  manifest.policyEpoch = "spec188";
  return manifest;
}

std::vector<uint8_t>
slice(const std::vector<uint8_t>& payload, size_t offset, size_t length)
{
  return std::vector<uint8_t>(payload.begin() + static_cast<std::ptrdiff_t>(offset),
                              payload.begin() + static_cast<std::ptrdiff_t>(offset + length));
}

} // namespace

int
main()
{
  try {
    const RepoTestDirectory scratch;
    const auto root = scratch.path() / "store";

    constexpr size_t chunkBytes = 128 * 1024;
    std::vector<uint8_t> payload(3 * chunkBytes + 17);
    for (size_t i = 0; i < payload.size(); ++i) {
      payload[i] = static_cast<uint8_t>((i * 29U + 11U) & 0xffU);
    }
    const auto manifest = makeRangeManifest("/spec188/range/model", payload);
    auto backend = std::make_shared<FilesystemRepoStoreBackend>(
      root.string(), 256 * 1024, 4096, "spec188-range-transfer");
    const ndn::Name prefix(RepoClient::DEFAULT_SERVICE_NAME);
    RepoNode node(prefix,
                  {"/spec188/repo", 16 * 1024 * 1024, 0, 0.0, 1.0,
                   "local", {"model"}},
                  backend);
    ndn_service_framework::LocalServiceRegistry registry;
    node.registerLocalServices(registry);

    require(backend->supportsRange(), "filesystem repo did not advertise range support");
    require(registry.hasService(makeRepoServiceName(prefix, "STORE_RANGE")) &&
              registry.hasService(makeRepoServiceName(prefix, "COMMIT_RANGES")) &&
              registry.hasService(makeRepoServiceName(prefix, "FETCH_RANGE")),
            "range services were not registered");

    for (size_t offset = 0; offset < payload.size(); offset += chunkBytes) {
      const auto length = std::min(chunkBytes, payload.size() - offset);
      const auto bytes = slice(payload, offset, length);
      RepoClientCompat::localPutRange(registry, prefix, manifest, {offset, length}, bytes);
      // Retransmitting an identical verified range is explicitly idempotent.
      RepoClientCompat::localPutRange(registry, prefix, manifest, {offset, length}, bytes);
    }
    require(backend->size() == 0,
            "range writes became visible before COMMIT_RANGES");
    require(std::filesystem::is_empty(root / "manifests"),
            "range writes published a manifest before commit");

    requireRejection("repo-original-packet-not-found", [&] {
      RepoClientCompat::localGetRange(registry, prefix, manifest.objectName,
                                      {chunkBytes, chunkBytes});
    });
    const auto committed = RepoClientCompat::localCommitRanges(registry, prefix, manifest);
    require(committed.objectName == manifest.objectName &&
              committed.sha256 == manifest.sha256 && committed.size == manifest.size,
            "range commit returned the wrong durable manifest");
    const auto tail = RepoClientCompat::localGetRange(
      registry, prefix, manifest.objectName, {payload.size() - 17, 17});
    require(tail == slice(payload, payload.size() - 17, 17),
            "committed tail range did not round trip");
    require(backend->fullCopyFallbackCount() == 0,
            "range transfer used a full-copy fallback before legacy probe");
    requireRejection("repo-large-object-vector-path-disabled", [&] {
      RepoClientCompat::localGet(registry, prefix, manifest.objectName);
    });

    requireRejection("repo-file-range-read-out-of-bounds", [&] {
      RepoClientCompat::localGetRange(registry, prefix, manifest.objectName, {manifest.size, 1});
    });

    auto badManifest = manifest;
    badManifest.sha256[0] = badManifest.sha256[0] == '0' ? '1' : '0';
    requireRejection("repo-generation-conflict: stale range write", [&] {
      RepoClientCompat::localPutRange(registry, prefix, badManifest,
                                      {0, chunkBytes}, slice(payload, 0, chunkBytes));
    });

    std::vector<uint8_t> empty;
    auto emptyManifest = makeRangeManifest("/spec188/range/empty", empty);
    RepoClientCompat::localPutRange(registry, prefix, emptyManifest, {0, 0}, empty);
    const auto emptyCommitted = RepoClientCompat::localCommitRanges(
      registry, prefix, emptyManifest);
    const auto readEmpty = RepoClientCompat::localGetRange(
      registry, prefix, emptyManifest.objectName, {0, 0});
    require(emptyCommitted.size == 0 && readEmpty.empty(),
            "zero-length range object did not commit or read");

    const auto abortManifest = makeRangeManifest("/spec188/range/abort", payload);
    RepoClientCompat::localPutRange(registry, prefix, abortManifest,
                                    {0, chunkBytes}, slice(payload, 0, chunkBytes));
    RepoClientCompat::localAbortRanges(registry, prefix, abortManifest.objectName);
    requireRejection("repo-original-packet-not-found", [&] {
      RepoClientCompat::localGetRange(registry, prefix, abortManifest.objectName, {0, chunkBytes});
    });

    require(backend->fullCopyFallbackCount() == 1,
            "only the rejected compatibility read should touch the vector path");
    std::cout << "SPEC188_REPO_RANGE_TRANSFER_OK {\"rangeBytes\":"
              << payload.size() << ",\"chunks\":"
              << ((payload.size() + chunkBytes - 1) / chunkBytes)
              << ",\"fullCopyFallbacks\":"
              << backend->fullCopyFallbackCount() << "}\n";
    return 0;
  }
  catch (const std::exception& error) {
    std::cerr << "SPEC188_REPO_RANGE_TRANSFER_FAIL " << error.what() << "\n";
    return 1;
  }
}
