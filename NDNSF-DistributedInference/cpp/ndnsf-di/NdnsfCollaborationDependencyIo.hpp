#ifndef NDNSF_DISTRIBUTED_INFERENCE_NDNSF_COLLABORATION_DEPENDENCY_IO_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_NDNSF_COLLABORATION_DEPENDENCY_IO_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderGroupCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProtectedRuntime.hpp"
#include "ndn-service-framework/ServiceProvider.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace ndnsf::di {

struct PrefetchWorkerOracle;

/** Resolve a sealed or dispatch-derived member count and its wire payload size. */
TensorSegmentManifestGeometry
exactMemberGeometry(const DependencyEdge& edge, std::size_t encodedBytes, bool packedExpert);

std::size_t
validateLocalPipelineOperation(const DependencyEdge& edge, const std::string& provider,
                               const GroupCapabilityV1& capability);

class NdnsfCollaborationDependencyIo : public DependencyIo,
                                     public PromptCancellableDependencyIo
{
public:
  explicit NdnsfCollaborationDependencyIo(
    ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
    int fetchTimeoutMs = 30000,
    std::size_t maxSegmentSize = 7000,
    int freshnessMs = 60000,
    std::shared_ptr<ProviderGroupCoordinator> groupCoordinator = nullptr,
    std::shared_ptr<ProtectedRuntime> protectedRuntime = nullptr,
    std::size_t prefetchWorkerCount = 0,
    std::shared_ptr<NativeWorkStatistics> workStatistics = {},
    std::uint64_t exactPacketDiskBudget = 0);

  NdnsfCollaborationDependencyIo(
    ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
    int fetchTimeoutMs, std::size_t maxSegmentSize, int freshnessMs,
    std::shared_ptr<ProviderGroupCoordinator> groupCoordinator,
    std::shared_ptr<ProtectedRuntime> protectedRuntime,
    std::size_t prefetchWorkerCount, std::shared_ptr<NativeWorkStatistics> workStatistics,
    std::uint64_t exactPacketDiskBudget,
    std::shared_ptr<ndn_service_framework::BoundedWorkerPool> sharedReadyWorkers);

  NdnsfCollaborationDependencyIo(
    ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
    int fetchTimeoutMs, std::size_t maxSegmentSize, int freshnessMs,
    std::shared_ptr<ProviderGroupCoordinator> groupCoordinator,
    std::shared_ptr<ProtectedRuntime> protectedRuntime,
    std::size_t prefetchWorkerCount, std::shared_ptr<NativeWorkStatistics> workStatistics,
    std::uint64_t exactPacketDiskBudget,
    std::shared_ptr<ndn_service_framework::BoundedWorkerPool> sharedReadyWorkers,
    ProviderRoleWorker::DependencyReadySubmitter applicationReady,
    bool collectTransferObservations = true,
    bool deferInlineRootSetup = false);

  /** Called once before use by the stream after verifying both signed EP layouts. */
  void
  enableExpertDirectionMac(bool gather = false);

  /** Keep the Producer-signature path for this IO's data transfer.
   *
   *  The shared edge salt is the default for collaboration data transfer: when
   *  a key is provisioned, members and the manifest root are authenticated by
   *  their per-object MAC. Setting this to true restores the Producer
   *  signature path (the mechanism that remains available for edges that need
   *  third-party verifiability, non-repudiation or several participants). */
  void
  setSignaturePathOnly(bool enabled)
  {
    if (enabled && (m_dispatchMacKey || m_sessionMacKey))
      throw std::logic_error("cannot combine a MAC session with mandatory signatures");
    m_signaturePathOnly = enabled;
  }

  /** Compare root-first and fixed-window retrieval with identical admission. */
  void
  setManifestMemberPrefetch(bool enabled)
  {
    m_prefetchManifestMembers = enabled;
  }

  /** Use a bounded initial poll for serial reads on a dedicated worker. */
  void
  enableSerialPolling()
  {
    m_pollSerial = true;
  }

  ~NdnsfCollaborationDependencyIo() override;

  std::future<TensorBundle>
  prefetchInput(const std::string& sessionId, const DependencyEdge& edge) override;

  /**
   * Read one exact member batch on its serial consumer's worker. The caller
   * owns the stream until return and must not run on the Face thread.
   * afterStart may prepare local work while the Face fetches the members.
   * checkActive may throw to cancel an outstanding read.
   */
  TensorBundle
  readSerialMemberInput(const std::string& sessionId, const DependencyEdge& edge,
                        const std::function<void()>& checkActive,
                        const std::function<void()>& afterStart = {});

  PromptCancellableDependencyIo::PrefetchOperation
  prefetchInputWithFirstReadBarrier(
    const std::string& sessionId, const DependencyEdge& edge) override;

  PrefetchOperation
  prefetchInputWithCompletion(const std::string& sessionId, const DependencyEdge& edge) override;

  bool
  supportsPromptPrefetchCancellation(
    const DependencyEdge& edge) const noexcept override;

  void
  cancelPendingPrefetches() noexcept override;

  void
  drainPendingPrefetches() noexcept override;

  /**
   * Publish a role output under the deterministic Data name assigned by the
   * native execution plan.  This path intentionally does not publish a
   * separate activation-ready notification: consumers discover dependencies by
   * prefetching the planned object/segment names.
   */
  void
  publishOutput(const std::string& sessionId,
                const DependencyEdge& edge,
                const TensorBundle& bundle) override;

  /**
   * Publish once on a serial expert stream. The peer may re-fetch the
   * immutable Data until acknowledgement, but the local role must never
   * resubmit an operation. One output may be outstanding, plus the immediately
   * preceding one during a simultaneous gather.
   */
  void
  publishSerialExpertOutput(const std::string& sessionId, const DependencyEdge& edge,
                            const TensorBundle& bundle);

  /**
   * Retire the oldest outstanding publication of a serial single-consumer stream
   * after the consumer admitted it. Match the index against the locally
   * admitted publication and release its manifest or exact expert packets.
   * No operation through this index may be published again on this IO.
   */
  void
  retireSerialMemberOutput(std::uint64_t operationIndex);

  /** Withdraw outstanding serial manifest packets on failure. Only the
   * final acknowledgement is allowed to outlive a completed stream.
   */
  void
  closeSerialMemberStream(bool retainFinalReply);

private:
  friend struct PrefetchWorkerOracle;

  void
  publishOutputImpl(const std::string& sessionId, const DependencyEdge& edge,
                    const TensorBundle& bundle, bool serialExpert);

  std::shared_ptr<const std::vector<std::uint8_t>>
  memberKey(const DependencyEdge& edge) const;

  void
  configureMac(const DependencyEdge& edge,
               ndn_service_framework::CollaborationTransferMetrics& metrics,
               std::shared_ptr<const std::vector<std::uint8_t>> key) const;

  enum class Notify { NONE, RESULT, FIRST_READ };

  struct SerialRead;

  std::shared_ptr<const TensorReadCredit>
  reserveRead(const DependencyEdge& edge);

  std::mutex m_readMutex;
  std::vector<std::weak_ptr<const TensorReadCredit>> m_reads;

  PrefetchOperation
  startPrefetch(const std::string& sessionId, const DependencyEdge& edge, Notify notify,
                SerialRead* serial = nullptr);

  ndn_service_framework::ServiceProvider::CollaborationContext& m_ctx;
  // CollaborationContext fixes the requester Name at construction. Keep its
  // canonical URI once for manifest signing and verification.
  const std::string m_requesterCanonicalUri;
  int m_fetchTimeoutMs = 30000;
  std::size_t m_maxSegmentSize = 7000;
  int m_freshnessMs = 60000;
  std::shared_ptr<ProviderGroupCoordinator> m_groupCoordinator;
  std::shared_ptr<ProtectedRuntime> m_protectedRuntime;
  std::shared_ptr<NativeWorkStatistics> m_workStatistics;
  // Explicit session-key injection is confined to the transport test fixture.
  std::shared_ptr<const std::vector<std::uint8_t>> m_sessionMacKey;
  std::shared_ptr<const std::vector<std::uint8_t>> m_dispatchMacKey;
  std::shared_ptr<const std::vector<std::uint8_t>> m_returnMacKey;
  // The signed pair admits at most two distinct Producer ranks per invocation.
  mutable std::mutex m_directionMutex;
  mutable std::unordered_map<std::string,
    std::shared_ptr<const std::vector<std::uint8_t>>> m_directionKeys;
  bool m_signaturePathOnly = false;
  bool m_prefetchManifestMembers = true;
  bool m_memberOnly = false;
  const bool m_collectTransferObservations;
  // Narrow construction mode for compiled interval TENSOR_PARTIAL reads. The
  // inline signed root may be armed on the independent ready executor instead
  // of the caller's execution thread. Every other path keeps synchronous setup.
  const bool m_deferInlineRootSetup;
  const std::uint64_t m_exactPacketDiskBudget;
  const std::size_t m_prefetchReadLimit;
  struct SerialOutput
  {
    std::uint64_t operationIndex;
    bool exactMembers;
    std::string manifestScope;
  };
  // Invocation-owned immutable originals. A live entry is never evicted or
  // re-encrypted; changed plaintext or protection bindings fail explicitly.
  struct CachedTensorPublication
  {
    // Empty only for a single-use publication that forbids local retries.
    std::string fingerprint;
    std::vector<std::shared_ptr<const ndn::Data>> originals;
    std::size_t wireBytes = 0;
    std::shared_ptr<const ndn_service_framework::ServiceProvider::CollaborationContext::
      ExactManifestPublication> manifest;
    std::optional<ndn_service_framework::CollaborationTransferMetrics> retainedMetrics;
    std::optional<SerialOutput> serial;
  };
  std::mutex m_tensorPublicationMutex;
  // Exact lookup by the complete component sequence of the validated Name.
  std::unordered_map<std::string, CachedTensorPublication> m_tensorPublications;
  std::size_t m_tensorPublicationBytes = 0;
  std::optional<std::uint64_t> m_retiredThrough;
  bool m_gather = false;
  bool m_pollSerial = false;
  // One invocation-owned advisory, learned only from a fully admitted decode
  // object. It never authorizes input or replaces the next signed manifest.
  struct DecodedTensorSizing {
    std::string key;
    std::uint64_t round = 0;
    std::uint64_t bytes = 0;
    std::uint64_t segmentBytes = 0;
  };
  std::mutex m_decodedSizingMutex;
  std::optional<DecodedTensorSizing> m_decodedSizing;
  std::shared_ptr<std::atomic<bool>> m_pendingPrefetchCancelled =
    std::make_shared<std::atomic<bool>>(false);
  // Own exact operations through both notifications and drain any application work.
  struct PendingRoot;
  struct PrefetchQueue : std::enable_shared_from_this<PrefetchQueue>
  {
    PrefetchQueue(std::size_t limit,
                  std::shared_ptr<ndn_service_framework::BoundedWorkerPool> sharedReadyWorkers,
                  ProviderRoleWorker::DependencyReadySubmitter applicationReady);
    void watch(const std::shared_ptr<PendingRoot>& request, bool members);
    void dispatch(std::shared_ptr<PendingRoot> request);
    // The caller holds mutex and has checked that the invocation is open.
    bool postCompatibility(std::function<void()> task);
    void run(std::shared_ptr<PendingRoot> request,
             std::chrono::steady_clock::time_point notified,
             std::chrono::steady_clock::time_point submitted);
    std::mutex mutex;
    std::condition_variable drained;
    bool stopped = false;
    std::size_t activeReadyTasks = 0;
    std::set<std::shared_ptr<PendingRoot>> pendingRoots;
    const std::size_t readLimit;
    const bool ownsReady;
    std::shared_ptr<ndn_service_framework::BoundedWorkerPool> ready;
    const ProviderRoleWorker::DependencyReadySubmitter applicationReady;
    std::unique_ptr<ndn_service_framework::BoundedWorkerPool> blocking;
  };
  std::shared_ptr<PrefetchQueue> m_prefetchQueue;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_NDNSF_COLLABORATION_DEPENDENCY_IO_HPP
