#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PROVIDER_SESSION_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PROVIDER_SESSION_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program-material.hpp"

#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/util/span.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di {

/** Canonical schema of one Provider-local read-only training shard. */
inline constexpr char TRAINING_PROVIDER_SHARD_SCHEMA_V1[] =
  "ndnsf-di-training-shard-v1";

/**
 * Encode one immutable local shard as a canonical NDITB001 bundle.
 *
 * Supply finite row-major FP32 features and labels with the same nonzero row
 * count. The little-endian v2 representation binds the id, version, matrix
 * names and dimensions. Grant access using the digest of the complete bundle.
 */
std::vector<std::uint8_t>
encodeTrainingShardV2(const std::string& id, const std::string& version,
                      const NativeTrainingGeometryV1& geometry,
                      ndn::span<const float> features, ndn::span<const float> labels);

/**
 * One open Provider-local admission of a shard identity.
 *
 * While an admission is open the shard source returns a pending load, so the
 * session parks instead of reading. Settling the admission exactly once makes
 * the next load read the shard normally.
 */
class NativeTrainingShardAdmission
{
public:
  explicit NativeTrainingShardAdmission(std::string shardId);

  NativeTrainingShardAdmission(const NativeTrainingShardAdmission&) = delete;
  NativeTrainingShardAdmission& operator=(const NativeTrainingShardAdmission&) = delete;

  const std::string& shardId() const noexcept { return m_shardId; }
  std::shared_future<void> ready() const noexcept { return m_ready; }
  bool settled() const noexcept { return m_settled.load(); }
  /** Settle the admission; later calls are ignored. */
  void settle();

private:
  std::string m_shardId;
  std::promise<void> m_promise;
  std::shared_future<void> m_ready;
  std::atomic<bool> m_settled{false};
};

/**
 * Provider-local shard source backed by one configured read-only root.
 *
 * A shard identity resolves to `<root>/<id>/<version>.shard`, a v1 JSON
 * document or a v2 bundle. Its canonical digest must match the grant. Only the shard
 * identities this source was authorized for can be read, and the version, the
 * declared widths and the full-shard digest are verified before a reader is
 * built, so no sample of a stale or substituted shard is ever read.
 */
class NativeTrainingDirectoryShardSource final : public NativeTrainingShardSource
{
public:
  /** Bounds of one admitted shard. Both must be positive. */
  struct Limits
  {
    std::uint64_t maxSamples = 0;
    std::uint64_t maxShardBytes = 0;
  };

  NativeTrainingDirectoryShardSource(std::filesystem::path root,
                                     std::vector<NativeTrainingShardIdentityV1> authorized,
                                     NativeTrainingGeometryV1 geometry, Limits limits);

  /** Settle every open admission so no waiter is left behind. */
  ~NativeTrainingDirectoryShardSource() override;

  /** Open an admission for one authorized shard id. */
  std::shared_ptr<NativeTrainingShardAdmission> openAdmission(const std::string& shardId);
  /** Settle one open admission; unknown ids are ignored. */
  void settleAdmission(const std::string& shardId);

  NativeTrainingShardLoad
  load(const NativeTrainingShardIdentityV1& shard) const override;

  NativeTrainingShardLoad
  loadObserved(const NativeTrainingShardIdentityV1& shard,
               const std::shared_ptr<NativeWorkStatistics>& statistics) const override;

private:
  std::filesystem::path m_root;
  std::vector<NativeTrainingShardIdentityV1> m_authorized;
  NativeTrainingGeometryV1 m_geometry;
  Limits m_limits;
  mutable std::mutex m_mutex;
  std::map<std::string, std::shared_ptr<NativeTrainingShardAdmission>> m_admissions;
  // One bounded reader per role session, released with its source.
  mutable std::optional<std::pair<NativeTrainingShardIdentityV1, TrainingShardReader>> m_last;
};

/** Provider-local configuration of the training session owner. */
struct NativeTrainingProviderConfig
{
  /** Read-only Provider-local root holding the admitted training shards. */
  std::filesystem::path shardRoot;
  /** Local shard permissions. A role may read only identities one of these
   *  grants allows for the role's program. */
  std::vector<NativeTrainingOfferGrantV1> shardPermissions;
  /** Bounds of one admitted shard and of one delivered program material. */
  std::uint64_t maxShardSamples = 0;
  std::uint64_t maxShardBytes = 0;
  std::uint64_t maxProgramMaterialBytes = 0;
  /** Provider-local source of encoded program material by program digest. It is
   *  consulted only when the admitted request carries no material block, and the
   *  reconstructed program is still verified against the sealed role binding. */
  std::function<std::string(const std::string&)> programMaterialSource;

  // Snapshot and decision-record ports. Every field of a group is set together
  // or not at all: a half-configured group is rejected before any role is
  // admitted, because a partial group cannot be honoured safely.
  /** Restricted directory of this Provider's training snapshots. Empty means
   *  this Provider saves no snapshot. */
  std::filesystem::path checkpointDirectory;
  /** Total bytes one save may occupy, counting the snapshot it replaces. */
  std::uint64_t checkpointQuotaBytes = 0;
  /** Validity of one saved snapshot. */
  std::uint64_t checkpointValidityMs = 0;
  /** Producer identity of this Provider as a snapshot saver. Required whenever
   *  a snapshot publication is configured. */
  std::string saverIdentity;
  /** Producer-owned name prefix of this Provider's immutable snapshots. It must
   *  lie under the saver identity. */
  std::string producerPrefix;
  /** The serving Provider's encryption identity. Each restore opens its own
   *  KeyChain on the worker, without borrowing the Face's KeyChain. */
  struct CheckpointKeys
  {
    ndn::security::Certificate certificate;
    std::string pibLocator;
    std::string tpmLocator;
  };
  std::optional<CheckpointKeys> checkpointKeys;
  /** Restricted directory for durable decisions. Required for every Selection,
   *  including roles that save no snapshot. */
  std::filesystem::path decisionLogDirectory;
  /** Must cover the remaining Selection lifetime before the replay window. */
  std::uint64_t decisionRequestValidityMs = 0;
  /** Replay window that follows the request validity. */
  std::uint64_t decisionReplayWindowMs = 0;
  /** Reserved number of retained decision records. */
  std::uint64_t decisionMaxRecords = 0;

  /** Check the authenticated Selection against one complete local permission.
   *  The role binding has already been validated against the sealed plan. */
  bool
  authorizesRole(const std::string& requester, const NativeTrainingRoleBindingV1& binding,
                 const std::map<std::string, std::string>& providerByRole) const;

  /** Reject an incomplete or internally inconsistent port configuration.
   *  @throws std::invalid_argument on any disagreement. */
  void validate() const;
};

/** Everything the Provider-local owner needs to admit one training role. */
struct NativeTrainingRoleAdmission
{
  std::shared_ptr<const NativeTrainingPlanV1> plan;
  NativeTrainingRoleBindingV1 binding;
  /** Logical role name `trainer-N`. */
  std::string role;
  std::string requestId;
  std::uint64_t attemptEpoch = 0;
  /** Authenticated caller and absolute Selection expiry of this attempt. */
  std::string requesterIdentity;
  std::uint64_t requestDeadlineMs = 0;
  /** Adapter identity the prepared training graph was prepared for. */
  std::string adapterId;
  /** Encoded program material delivered by the admitted request. */
  std::string programMaterial;
  /** Prepared training-graph runner of this role. */
  std::shared_ptr<NativeModelRunner> trainingRunner;
  std::shared_ptr<NativeTrainingShardSource> shards;
  /** Cancellation and attempt-expiry fence; must throw when not current. */
  std::function<void()> executionGuard;
  /** Receives one canonical progress report per phase change. */
  std::function<void(const NativeTrainingProgressReport&)> progressSink;
  /** Whether this role claims to return the terminal training result. */
  bool answers = false;
  /** Deadlines that bound every wait of the session. The session waits no
   *  longer than the earliest one that is set; an unset deadline does not
   *  bound anything, and a timeout implies nothing about any other node. */
  struct Deadlines
  {
    /** Validity of the admitted request. */
    std::optional<std::chrono::steady_clock::time_point> request;
    /** Authenticated execution lease of this role. */
    std::optional<std::chrono::steady_clock::time_point> lease;
    /** Provider-local resource deadline of this role. */
    std::optional<std::chrono::steady_clock::time_point> local;
  };
  Deadlines deadlines;
};

/**
 * Build the Provider-local shard source of one admitted role.
 *
 * A shard identity is readable only when the role binding authorizes it and a
 * local grant for the role's program permits it.
 *
 * @throws std::invalid_argument when the configuration is incomplete or the
 *         role binding authorizes a shard no local grant permits.
 */
std::shared_ptr<NativeTrainingDirectoryShardSource>
makeNativeTrainingShardSource(const NativeTrainingProviderConfig& config,
                              const NativeTrainingRoleBindingV1& binding);

/** Bind the local decision log and, only at the admitted coordinator, the
 *  online saver's protected checkpoint ports. */
NativeTrainingCheckpointing
makeNativeTrainingCheckpointing(const NativeTrainingRoleAdmission& admission,
                                const NativeTrainingProviderConfig& config);

/**
 * Build the bound session runner of one admitted training role.
 *
 * The role binding must be exactly the binding the sealed plan seals for this
 * role position, the reconstructed program must match that binding's program,
 * layout, initializer and frozen-base digests, every shard the plan assigns to
 * this role must be authorized by the binding, and only the sealed terminal
 * owner may claim to answer. A Selection requires a decision log covering
 * its lifetime and plan. A local role without a Selection deadline can run
 * in memory. No sample is read here.
 *
 * @throws std::invalid_argument on any disagreement.
 */
std::shared_ptr<NativeTrainingSessionRunner>
makeNativeTrainingSessionRunner(NativeTrainingRoleAdmission admission,
                                const NativeTrainingProviderConfig& config = {});

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PROVIDER_SESSION_HPP
