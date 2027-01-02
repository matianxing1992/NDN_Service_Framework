#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_STRATA_SESSION_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_STRATA_SESSION_HPP

#include "expert-parallel.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ndnsf::di::deepseek {

/** Preserve the CUDA allocation and deployment identity used to audit the process group. */
std::vector<std::string>
strataChildEnvironment();

/** Read a required single-valued option from the bound backend arguments. */
const std::string&
requireStrataOption(const std::vector<std::string>& args, std::string_view name);

/** Fixed CUDA reserve checked after READY and before each resident reuse. */
struct GgufStrataDeviceBudget
{
  explicit GgufStrataDeviceBudget(const std::vector<std::string>& args);

  void
  requireHeadroom() const;

  int device = 0;
  std::uint64_t reserveMiB = 0;
};

/** One local role of a selected EP group. The exchange callback must carry
 * remote requests and results through admitted DI tensor dependencies.
 */
struct GgufStrataExpertRole
{
  ExpertParallelPlan plan;
  std::size_t rank;
  std::size_t hotSlots;
  ExpertParallelPlan::Dispatch dispatch;
  std::function<void()> requireActive = {};
  // All ordered IDs accompany just this rank's compact rows. The callback
  // verifies the peer's identical route sequence before returning its rows.
  using Gather = std::function<std::vector<float>(const ExpertContributions&)>;
  Gather gather = {};

  bool
  validCallbacks() const
  {
    if (gather)
      return !dispatch && plan.degree() == 2 && plan.topK() == 8 && plan.layers() <= 65536;
    return (rank == 0) == static_cast<bool>(dispatch);
  }
};

/** One owned local Strata 0.1.77 `--serve` child process.
 *
 * The caller supplies the complete, already-bound argv.  argv[0] must be an
 * absolute executable path; this class never uses a shell, searches PATH, or
 * appends model or device settings. A selected expert role adds its own
 * partition and private relay descriptors.  stdout carries protocol bytes
 * only; stderr is inherited/borrowed from the caller and is never merged into
 * the protocol stream.
 *
 * The session owns the child process, its stdin socket and its stdout pipe.
 * It creates no worker thread and changes no process-global signal
 * disposition.  The child is reaped from the destructor.  Public operations
 * are single-owner: start(), next(), stopAndDrain() and destruction must not
 * run concurrently.
 *
 * Every public operation is bounded by the constructor timeout, interpreted
 * as an absolute steady-clock deadline for READY, command writes, protocol
 * line reads and stop-drain.  A protocol error, child EOF, timeout or
 * forbidden terminal poisons the session; isUsable() then returns false and
 * the child is cleaned up without reuse.
 *
 * The validated local Strata 0.1.77 serve stream is:
 *   INFO ...                              (prelude, ignored)
 *   READY <context> stop [hold] [holdb]
 *   RESUME 0 / PP ... / REUSED 0 / INFO ... / STAT ...
 *   T <id> ...                            exactly one per true sampled token
 *   DONE <count> <prompt> <prefill> <decode> <finish> <accepted> <offered>
 *        <reused> [extra stats]
 *
 * The currently qualified configuration disables prefix reuse and speculative
 * drafts.  A nonzero RESUME/REUSED row, nonzero accepted/offered/reused counts,
 * an out-of-range token, or an unexpected terminal poisons the session.
 */
class GgufStrataSession
{
public:
  /** Launch the child and wait for a matching READY line.
   *
   * @param argv complete child argv; argv[0] must be an absolute path.
   * @param contextTokens expected READY context.
   * @param vocabularySize exclusive upper bound for every T token id.
   * @param timeout positive bounded timeout for each public operation.
   * @param environment an optional complete child-only environment.
   * @throw std::invalid_argument for invalid arguments or a non-executable
   *        argv[0].
   * @throw std::runtime_error when launch or the READY handshake fails.
   */
  GgufStrataSession(std::vector<std::string> argv, std::uint32_t contextTokens,
                    std::uint32_t vocabularySize,
                    std::chrono::milliseconds timeout,
                    const std::vector<std::string>& environment = {});
  GgufStrataSession(std::vector<std::string> argv, std::uint32_t contextTokens,
                    std::uint32_t vocabularySize, std::chrono::milliseconds timeout,
                    std::vector<std::string> environment, GgufStrataExpertRole role);
  ~GgufStrataSession();

  /** Bind a new admitted request to the same idle expert shard. */
  void
  bindExpertExecution(GgufStrataExpertRole role, std::chrono::milliseconds timeout);

  /** Poll briefly for the next local dual-trunk relay frame until this role is released. */
  void
  enableGatherPolling();

  /** Release request callbacks once generation and relay work have drained. */
  void
  releaseExpertExecution();

  /** Run only this expert role's admitted assignments on its own backend. */
  ExpertContributions
  computeExperts(const ExpertBatch& batch, const std::function<void()>& requireActive);


  GgufStrataSession(const GgufStrataSession&) = delete;
  GgufStrataSession& operator=(const GgufStrataSession&) = delete;
  GgufStrataSession(GgufStrataSession&&) = delete;
  GgufStrataSession& operator=(GgufStrataSession&&) = delete;

  /** Send one independent GEN request.
   *
   * Negative prompt ids and a start while the previous generation is still
   * being drained fail before anything is written.  Once a generation has
   * reached an accepted terminal and stopAndDrain() has returned, the same
   * child accepts the next independent start().
   */
  void start(const std::vector<std::int64_t>& prompt,
             std::uint32_t maxNewTokens);

  /** Return the next true sampled token, or nullopt after an accepted terminal.
   *
   * A `length` terminal requires count == maxNewTokens; `eos` and `stop` may
   * finish early.  `cancel` is not a successful next() terminal and poisons
   * the session.  An execution guard can interrupt waiting by throwing. In
   * that case the caller still owns the active request and can stop and
   * drain it before reusing the child.
   */
  std::optional<std::int64_t> next(const std::function<void()>& requireActive = {});

  /** Send STOP once to an active generation and drain/discard its T rows.
   *
   * The matching DONE must validate against every T row already produced,
   * including rows this session returned from next().  A natural
   * `length`/`eos`/`stop` terminal that raced with STOP is accepted; the
   * STOP-induced `cancel` terminal is accepted only here.  No token is
   * exposed to the caller.  When no generation is active this is a no-op.
   * After a successful drain the child is idle and start() may be called
   * again.
   */
  void stopAndDrain();

  /** Reap the backend and report whether it exited zero without escalation. */
  bool
  close() noexcept;

  /** True while the owned child has not been reaped and no poison is recorded.
   *
   * This probe performs no I/O. An unexpected child exit is observed by the
   * next protocol operation or by isAlive().
   */
  bool isUsable() const noexcept;

  /** Probe a child outside the token path without reaping it. */
  bool isAlive() const noexcept;

  /** Sample the idle child's private anonymous footprint outside the token path. */
  std::uint64_t privateHostBytes() const;

  /** Provider-local identity of the live process instance. */
  std::uint64_t instanceIdentity() const noexcept;

private:
  void
  launch(std::vector<std::string> argv, std::uint32_t contextTokens,
         std::uint32_t vocabularySize, std::chrono::milliseconds timeout,
         const std::vector<std::string>& environment);

  struct Process;
  std::unique_ptr<Process> m_process;
};

} // namespace ndnsf::di::deepseek

#endif
