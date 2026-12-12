#ifndef NDNSF_DISTRIBUTED_REPO_REPO_CLIENT_HPP
#define NDNSF_DISTRIBUTED_REPO_REPO_CLIENT_HPP

#include "ndnsf-distributed-repo/artifact-client-types.hpp"
#include "ndnsf-distributed-repo/RepoProtocol.hpp"
#include "ndnsf-distributed-repo/repo-client-types.hpp"
#include "ndnsf-distributed-repo/RepoTypes.hpp"

#include "ndn-service-framework/ServiceUser.hpp"

#include <ndn-cxx/data.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/signing-info.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace ndn_service_framework {
class LocalServiceRegistry;
}

namespace ndnsf_distributed_repo {

class RepoNode;

struct RepoUserStoragePacketSetFetchLimits
{
  uint32_t listingPageSize = 100;
  // Applied independently to the initial claim scan and the final recheck.
  uint32_t maxListingPagesPerScan = 128;
  uint64_t maxListedObjectsPerScan = 12800;
  // Applies cumulatively across both scans.
  uint64_t maxListingWireBytes = 16ULL << 20;
  uint32_t maxPacketCount = 4096;
  uint64_t maxPacketWireBytes = 64ULL << 20;
  uint64_t maxManifestWireBytes = 4ULL << 20;
  int ackCollectionTimeMs = 200;
  // Per-operation exact Interest cap for segment-manifest retrieval. Zero is adaptive.
  uint32_t manifestFetchWindow = 0;
  // Opt in only with a Repo deployment that supports targeted Owner queries.
  bool targetedExactOwnerClaims = false;
};

/**
 * Immutable transport result for one exact, currently committed Owner claim.
 * RepoClient mints this only after matching the manifest to that claim, fetching
 * every indexed original Data packet, checking the ordered wire digest, and
 * observing the same claim again. It does not validate protected-KV semantics
 * or grant execution authority.
 */
class VerifiedRepoUserStoragePacketSetV1
{
public:
  VerifiedRepoUserStoragePacketSetV1(VerifiedRepoUserStoragePacketSetV1&&) noexcept = default;
  VerifiedRepoUserStoragePacketSetV1& operator=(VerifiedRepoUserStoragePacketSetV1&&) noexcept = default;
  VerifiedRepoUserStoragePacketSetV1(const VerifiedRepoUserStoragePacketSetV1&) = delete;
  VerifiedRepoUserStoragePacketSetV1& operator=(const VerifiedRepoUserStoragePacketSetV1&) = delete;

  const RepoArtifactTarget& target() const noexcept { return m_target; }
  const RepoUserStorageClaim& claim() const noexcept { return m_claim; }
  const RepoObjectManifest& manifest() const noexcept { return m_manifest; }
  const std::vector<std::vector<uint8_t>>& packetWires() const noexcept { return m_packetWires; }

private:
  VerifiedRepoUserStoragePacketSetV1(RepoArtifactTarget target,
    RepoUserStorageClaim claim, RepoObjectManifest manifest,
    std::vector<std::vector<uint8_t>> packetWires)
    : m_target(std::move(target)), m_claim(std::move(claim)),
      m_manifest(std::move(manifest)), m_packetWires(std::move(packetWires))
  {}

  RepoArtifactTarget m_target;
  RepoUserStorageClaim m_claim;
  RepoObjectManifest m_manifest;
  std::vector<std::vector<uint8_t>> m_packetWires;
  friend class RepoClient;
};

/** Own a locally prepared manifest and its ordered original-wire SHA-256. */
class RepoPreparedManifest
{
public:
  explicit RepoPreparedManifest(ndn_service_framework::ManifestPublication&& publication);
  RepoPreparedManifest(RepoPreparedManifest&&) noexcept;
  ~RepoPreparedManifest();

  const ndn_service_framework::ManifestPublication& publication() const { return *m_publication; }
  const std::string& wireSha256() const { return m_wireSha256; }

private:
  std::unique_ptr<ndn_service_framework::ManifestPublication> m_publication;
  std::string m_wireSha256;
  friend class RepoClient;
};

class RepoClient
{
public:
  static constexpr const char* DEFAULT_SERVICE_NAME = "/NDNSF/DistributedRepo/Object/v1";

  /* Unified Repo client facade. The nine operations below are the whole business surface;
   * the statics in this class are factories plus the Owner proof minter, and the migration
   * helpers live in headers that are deliberately not installed. */

  /** Open a client that owns an in-process Repo (no network). */
  static RepoClient makeInApp(InAppRepoConfig config);

  /** Open a client over an existing service user; most operations need this form. */
  static RepoClient makePersistent(std::shared_ptr<ndn_service_framework::ServiceUser> user,
                                   PersistentRepoClientConfig config = {});

  RepoClient(RepoClient&&) noexcept;
  RepoClient& operator=(RepoClient&&) noexcept;
  ~RepoClient();

  RepoClient(const RepoClient&) = delete;
  RepoClient& operator=(const RepoClient&) = delete;

  /** Publish a file as a chunked artifact with its manifest.
   *
   * Selected targets are validated against fresh authenticated discovery, so the Repo must
   * advertise a capability satisfying the full reference, including its policy epoch. */
  RepoPublishResult publishFile(const RepoFilePublication& input,
                                const RepoOperationOptions& options);

  /** Publish an original packet set under an Owner grant.
   *
   * `grantId`, `ownerIdentity` and `ownerEpoch` must come from authorizeWrite. Multi-packet
   * sets are supported; the Repo names the set by its first packet name. */
  RepoPublishResult publishData(const RepoDataPublication& input,
                                const RepoOperationOptions& options);

  /** Publish Data owned by a locally prepared manifest. The packet source supplies
   * geometry and the expected digest through input.packets, with no wire callback.
   * The prepared packet set is used only during this call. */
  RepoPublishResult publishPreparedManifest(
    const RepoDataPublication& input, const ndn_service_framework::ManifestPublication& prepared,
    const RepoOperationOptions& options);

  /** Take ownership of the local packet set.
   *
   * A client can retain verified packets within its shared budget through the queued replies.
   * A publication using the file spool releases its local packet set after staging.
   */
  RepoPublishResult publishPreparedManifest(
    const RepoDataPublication& input, ndn_service_framework::ManifestPublication&& prepared,
    const RepoOperationOptions& options);

  /** Publish the same locally owned packets used to compute the grant's wire digest. */
  RepoPublishResult publishPreparedManifest(
    const RepoDataPublication& input, RepoPreparedManifest prepared,
    const RepoOperationOptions& options);

  /** Retrieve an artifact by exactly one of a committed handle or a file reference. */
  RepoFetchResult fetchFile(const RepoFileFetch& input,
                            const RepoOperationOptions& options) const;

  /** Retrieve original Data in one of three modes: explicit names, a caller-held manifest bound,
   *  or an Owner claim that returns the Repo's verified proof. */
  RepoDataFetchResult fetchData(const RepoDataFetch& input,
                                const RepoOperationOptions& options) const;

  /** Ask the Repo for an Owner write grant, which publishData then presents. */
  RepoWriteGrant authorizeWrite(const RepoWriteAuthorization& input,
                                const RepoOperationOptions& options);

  /** Observe one object, receipt, or publication operation. Owner, node and claim inspections
   *  are refused; an OBJECT probe reports availability and size but no lifecycle state. */
  RepoInspection inspect(const RepoInspectionRequest& input,
                         const RepoOperationOptions& options) const;

  /** Page the authenticated Owner listing. Each entry carries the claim that `remove` needs. */
  RepoPage list(const RepoListRequest& input,
                const RepoOperationOptions& options) const;

  /** Delete one object using the claim from a listing entry, or a file reference, plus a unique
   *  cleanup id so a retry is idempotent rather than a second deletion. */
  RepoDeleteResult remove(const RepoDeleteRequest& input,
                          const RepoOperationOptions& options);

  /** Discover Repo candidates for an operation. */
  RepoCandidateSet discover(const RepoDiscoveryRequest& input,
                            const RepoOperationOptions& options) const;

  /** Bounds this client enforces on one publication group. */
  RepoPublicationLimits
  publicationLimits() const;

  bool close(std::chrono::steady_clock::time_point deadline);

private:
  /** Ordinary publication: prepare and sign this client's own payload, then commit. */
  RepoPublishResult publishProducerObject(const RepoDataPublication& input,
                                          const RepoOperationOptions& options);
  RepoPublishResult publishDataImpl(const RepoDataPublication& input,
                                    const ndn_service_framework::ManifestPublication* prepared,
                                    const RepoOperationOptions& options,
                                    std::unique_ptr<ndn_service_framework::ManifestPublication>*
                                      owner = nullptr,
                                    const std::string* preparedDigest = nullptr);
  struct Impl;
  explicit RepoClient(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> m_impl;

  /**
   * Page the authenticated Owner listing for one exact claim, fetch its Repo
   * manifest and every original packet from the selected Provider, then
   * revalidate the Owner claim. Producer trust is caller-owned. Packet Interests
   * use the Owner's existing Face; this blocks outside its I/O thread and
   * requires the Owner Face event loop to remain active during the fetch.
   */
  static VerifiedRepoUserStoragePacketSetV1 fetchOwnerPacketSet(
    ndn_service_framework::ServiceUser& owner,
    const RepoArtifactTarget& target,
    const std::string& objectName,
    const std::function<bool(const ndn::Data&)>& verifyProducerSignature,
    int timeoutMs,
    RepoUserStoragePacketSetFetchLimits limits = {},
    const std::function<void()>& requireCurrent = {},
    const std::optional<ndn_service_framework::SegmentManifestScope>& segmentManifest = {});
};

} // namespace ndnsf_distributed_repo

#endif // NDNSF_DISTRIBUTED_REPO_REPO_CLIENT_HPP
