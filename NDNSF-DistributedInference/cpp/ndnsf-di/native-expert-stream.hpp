#ifndef NDNSF_DI_NATIVE_EXPERT_STREAM_HPP
#define NDNSF_DI_NATIVE_EXPERT_STREAM_HPP

#include "NdnsfCollaborationDependencyIo.hpp"
#include "../adapters/deepseek/deepseek-v41-gguf.hpp"
#include "../adapters/deepseek/gguf-strata-session.hpp"

namespace ndnsf::di {

namespace detail {
class TensorEndpointSeries;
}

/** One selected role, one invocation. A rank has its own serial operation
 * sequence. The single-trunk modes skip empty partitions.
 * The terminal is a protected dispatch with the reserved ID -1 and a zero
 * row. GATHER always exchanges route IDs, even for an empty contribution,
 * and confirms the prompt and output digest in its terminal reply.
 */
class NativeExpertStream
{
public:
  using Context = ndn_service_framework::ServiceProvider::CollaborationContext;
  using Plan = deepseek::ExpertParallelPlan;
  using Batch = deepseek::ExpertBatch;
  using Result = deepseek::ExpertContributions;

  enum class DecodeTransfer
  {
    MANIFESTS,
    EXACT_RETURNS,
    EXACT_BOTH,
    EXACT_BOTH_DIRECTION_MAC,
    GATHER, ///< EP-2, both trunks publish ordered local contributions concurrently
  };

  /** The requester uses these runs to seal the same plan as the Providers.
   * maxBlocks excludes the terminal operation.
   */
  static std::vector<GroupOperationRunV1>
  operations(const Plan& plan, std::size_t maxBlocks, std::size_t rank = 1);

  /** Commit the return geometry rule in the layout digest. The exact mode
   * uses the authenticated dispatch's route count to size decode returns.
   */
  static std::vector<GroupOperationRunV1>
  operations(const Plan& plan, std::size_t maxBlocks, std::size_t rank, bool exactDecodeReturns);

  /** EXACT_BOTH also seals the fixed dispatch layout used after the first
   * admitted decode batch on each peer's stream. EXACT_BOTH_DIRECTION_MAC
   * additionally binds direction keys for the entire stream, including prompt.
   */
  static std::vector<GroupOperationRunV1>
  operations(const Plan& plan, std::size_t maxBlocks, std::size_t rank, DecodeTransfer transfer);

  /** One independently sealed two-member group per peer. The router gets
   * its projections in rank order. An expert receives only its own.
   */
  static ProviderGroupBytes
  encodeSelection(const std::vector<GroupCapabilityV1>& projections);

  static std::vector<GroupCapabilityV1>
  decodeSelection(const ndn::Buffer& payload, std::size_t count);

  NativeExpertStream(Context& context,
                     std::vector<std::shared_ptr<ProviderGroupCoordinator>> groups,
                     Plan plan, std::size_t maxBlocks);

  NativeExpertStream(Context& context, std::shared_ptr<ProviderGroupCoordinator> coordinator,
                     Plan plan, std::size_t maxBlocks);

  ~NativeExpertStream();

  /** Opt into short receive waits on a dedicated worker before running a dual trunk. */
  void
  enableGatherPolling();

  /** One Provider-owned backend with immutable launch material. Calls are
   * serialized by the owner and a failed request releases the child.
   */
  class StrataBackend
  {
  public:
    StrataBackend(deepseek::GgufPipelineMaterials::StrataExecution local,
                  std::size_t hotSlots, std::vector<std::string> environment);

    std::uint64_t
    instanceIdentity() const noexcept;

    /** Close the idle backend and confirm a normal exit. */
    bool
    close() noexcept;

  private:
    friend class NativeExpertStream;
    const deepseek::GgufPipelineMaterials::StrataExecution m_local;
    const std::size_t m_hotSlots;
    const std::vector<std::string> m_environment;
    std::unique_ptr<deepseek::GgufStrataSession> m_session;
  };

  struct ExchangeCounts
  {
    std::size_t prompt = 0;
    std::size_t decode = 0;
    std::chrono::nanoseconds gatherDecodeTime{0};
  };

  ExchangeCounts
  exchangeCounts() const noexcept { return m_counts; }

  /** Run an admitted Provider-local launch, never argv from the request.
   * The router consumes the prompt and returns the complete answer. A peer
   * sees only its admitted activation rows and returns no text. In GATHER
   * both consume independently authorized prompts and only rank zero answers.
   */
  std::vector<std::int64_t>
  runStrata(const deepseek::GgufPipelineMaterials::StrataExecution& local,
            std::size_t hotSlots, std::vector<std::string> environment,
            const std::vector<std::int64_t>& prompt);

  /** Execute one freshly admitted request using a Provider-owned backend.
   * Retain an idle process only after the protected terminal exchange.
   */
  std::vector<std::int64_t>
  runStrata(StrataBackend& backend, const std::vector<std::int64_t>& prompt,
            const std::function<void()>& onToken = {});

private:
  /** Callbacks are valid only for the current invocation. */
  deepseek::GgufStrataExpertRole
  role(std::size_t hotSlots);

  std::vector<float>
  gather(const Result& local, bool terminal);

  void
  finish();

  void
  serve(deepseek::GgufStrataSession& session);

private:
  struct Peer
  {
    void
    acknowledge(std::uint64_t inputIndex);

    std::shared_ptr<ProviderGroupCoordinator> group;
    std::string digest;
    std::vector<GroupOperationRunV1> runs;
    std::unique_ptr<NdnsfCollaborationDependencyIo> io;
    std::unique_ptr<detail::TensorEndpointSeries> endpoints[2];
    std::size_t sequence = 0;
    DecodeTransfer decodeTransfer = DecodeTransfer::MANIFESTS;
    bool hasDecoded = false;
  };

  void
  requireActive() const;

  DependencyEdge
  edge(std::size_t rank, bool returned);

  Peer&
  peer(std::size_t rank);

  Plan::Receive
  dispatch(std::size_t rank, const Batch& batch, bool terminal);

  Batch
  receive(Peer& channel, const DependencyEdge& input, bool returned,
          const std::shared_future<TensorBundle>& pending,
          const std::function<void()>& afterStart = {});

private:
  Context& m_context;
  const Plan m_plan;
  const std::size_t m_limit;
  std::chrono::milliseconds m_timeout{0};
  std::vector<std::string> m_roles;
  std::vector<Peer> m_peers;
  std::size_t m_rank = 0;
  ExchangeCounts m_counts;
  bool m_done = false;
  bool m_poll = false;
};

} // namespace ndnsf::di

#endif
