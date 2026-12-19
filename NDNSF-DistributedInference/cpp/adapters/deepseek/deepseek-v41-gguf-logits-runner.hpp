#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_LOGITS_RUNNER_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_LOGITS_RUNNER_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-strata-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <ndn-cxx/util/span.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace ndnsf::di::deepseek {

/** Upper bound accepted for `gguf_moe_cache_mib` and `--moe-cache-mib` (1 TiB).
 *
 * The runner converts MiB to bytes for `llama_context_params.moe_cache_size`;
 * this bound keeps that conversion away from integer overflow and is far above
 * any practical device cache.
 */
inline constexpr std::uint32_t GGUF_MOE_CACHE_MIB_LIMIT = 1U << 20;

/** Upper bound accepted for `gguf_moe_cache_cpu_share_pct` and
 *  `--moe-cache-cpu-share-pct` (a percentage of cache misses computed on the
 *  host CPU instead of being uploaded to the device).
 */
inline constexpr std::uint32_t GGUF_MOE_CACHE_CPU_SHARE_PCT_LIMIT = 100;

/** Backend boundary for one GGUF model step.
 *
 * The production backend will adapt llama.cpp/ggml (or a native GGUF graph);
 * tests supply a deterministic fake.  The NativeModelRunner wrapper below owns
 * the NDNSF tensor/scope translation, input-name validation and error codes.
 */
class GgufLogitsBackend
{
public:
  virtual ~GgufLogitsBackend() = default;

  /** Evaluate one token sequence and return float logits for its final token. */
  virtual std::vector<float>
  logits(const std::vector<std::int64_t>& tokens) = 0;
};

/** Process-backed GGUF backend for the native runner prototype.
 *
 * It invokes the maintained `ndnsf-di-gguf-runner` with authenticated token ids
 * and reads its `--logits-out` file.  The runner path/model are explicit; this
 * class does not search PATH or download anything.  It is a transitional backend
 * until llama.cpp/ggml is linked into the Provider process.
 */
class GgufProcessBackend final : public GgufLogitsBackend
{
public:
  GgufProcessBackend(std::string runner, std::string model,
                     std::uint32_t threads = 8, std::int32_t gpuLayers = 0);

  std::vector<float>
  logits(const std::vector<std::int64_t>& tokens) override;

private:
  std::string m_runner;
  std::string m_model;
  std::uint32_t m_threads;
  std::int32_t m_gpuLayers;
};

/** Persistent process-backed backend using the runner's `--serve` protocol.
 *
 * The model/context are loaded once per backend instance; each `logits()` call
 * sends a token line and reads a uint32 count followed by float32 logits.
 * The constructor installs the Provider-global SIGPIPE ignore so a dead runner
 * is reported as EPIPE; that convention is documented here because it affects
 * every pipe/socket write in the provider process while the backend exists.
 */
struct GgufServeStageRange
{
  std::uint32_t begin;
  std::uint32_t end;
};

/** Immutable geometry and limits for one isolated Strata stage child.
 *
 * The Provider verifies the complete absolute argv before constructing the
 * transport.  This structure contains only values that must match the child's
 * readiness line and bound every later request, reply and residual frame.
 */
struct GgufStrataStageProtocol
{
  std::uint32_t contextTokens = 0;
  std::uint32_t timeoutMs = 0;
  GgufServeStageRange layers{};
  std::uint32_t totalLayers = 0;
  std::uint32_t vocabularySize = 0;
  std::uint32_t prefillWidth = 0;
  std::uint32_t verifyWidth = 0;
  std::uint32_t maxPrefillChunk = 0;

  GgufStrataStageProtocol() = default;
  GgufStrataStageProtocol(std::uint32_t contextTokens, std::uint32_t timeoutMs,
                          GgufServeStageRange layers, std::uint32_t totalLayers,
                          std::uint32_t vocabularySize, std::uint32_t prefillWidth,
                          std::uint32_t verifyWidth, std::uint32_t maxPrefillChunk);
};

class GgufServeBackend final : public GgufLogitsBackend
{
public:
  /** @param cpuMoe keep every routed MoE expert tensor in host (CPU) memory.
   *  @param moeCacheMib device cache size for those CPU-resident experts, in
   *         MiB.  A non-zero value requires @p cpuMoe and @p gpuLayers > 0;
   *         the runner also requires a loaded GPU backend at startup.
   *  @param moeCacheCpuSharePct percentage of device-cache misses computed on
   *         the host CPU instead of being uploaded.  Zero (the default) leaves
   *         the child at its default and preserves older child invocations.  A
   *         non-zero value additionally requires @p moeCacheMib > 0.
   */
  GgufServeBackend(std::string runner, std::string model,
                   std::uint32_t threads = 8, std::int32_t gpuLayers = 0,
                   std::uint32_t contextTokens = 2048,
                   std::uint32_t timeoutMs = 0,
                   bool cpuMoe = false,
                   std::uint32_t moeCacheMib = 0,
                   std::uint32_t moeCacheCpuSharePct = 0,
                   bool incremental = false, std::int32_t cudaDevice = -1,
                   std::optional<GgufServeStageRange> layers = {},
                   bool reportResidentDeviceMemory = false);

  /** Start one isolated Strata stage child from a Provider-verified argv.
   *
   * The complete argv is executed directly, without a shell or PATH lookup;
   * argv[0] must be absolute.  The child must print exactly
   * `NDNSF-STRATA-STAGE 1 <begin> <end> <prefillWidth> <verifyWidth>
   * <vocab> <maxChunk>\\n` with the configured values before this constructor
   * returns.  Readiness, timeout and framing failures reap the child and throw.
   * The returned transport is not a `logits()`/`advance()` backend.
   */
  explicit GgufServeBackend(std::vector<std::string> argv,
                            const GgufStrataStageProtocol& protocol,
                            const std::vector<std::string>& environment = {});

  ~GgufServeBackend() override;

  GgufServeBackend(const GgufServeBackend&) = delete;
  GgufServeBackend& operator=(const GgufServeBackend&) = delete;

  std::vector<float>
  logits(const std::vector<std::int64_t>& tokens) override;

  std::vector<float>
  advance(const std::vector<std::int64_t>& tokens, bool reset,
          const std::vector<float>& residual = {});

  /** Advance using already validated float32 tensor bytes borrowed for this call. */
  std::vector<float>
  advanceFromResidualWire(const std::vector<std::int64_t>& tokens, bool reset,
                          ndn::span<const std::uint8_t> residual);

  /** Advance one Strata stage PREFILL or STEP request.
   *
   * @param tokens non-empty PREFILL tokens or the single STEP token.
   * @param prefill true for PREFILL, false for STEP.
   * @param residual host floats for a non-leading stage; exactly
   *        count * (prefill ? prefillWidth : verifyWidth) values.
   * @return the child's u32 element count followed by that many float32 values.
   */
  std::vector<float>
  advanceStrataStage(const std::vector<std::int64_t>& tokens, bool prefill,
                     const std::vector<float>& residual = {});

  /** Strata stage advance with already validated float32 wire bytes. */
  std::vector<float>
  advanceStrataStageFromResidualWire(const std::vector<std::int64_t>& tokens,
                                     bool prefill,
                                     ndn::span<const std::uint8_t> residual);

  void clear();

  /** True only for a backend constructed in Strata stage mode. */
  bool
  isStrataStage() const noexcept;

  /** True when the configured stage owns the first layer range. */
  bool
  isLeadingStage() const noexcept;

  /** True when the configured stage owns the last layer range. */
  bool
  isFinalStage() const noexcept;

  /** Kill the runner and fail any in-flight/next request. Idempotent. */
  void cancel();

  /** Monotonic parent-local identity of this resident child instance. */
  std::uint64_t
  instanceIdentity() const noexcept;

  bool
  isRunning() const noexcept;

  /** Device allocation last observed after a successful clear, or zero. */
  std::uint64_t
  residentDeviceMemoryMb() const noexcept;

private:
  std::vector<float>
  request(const std::vector<std::int64_t>& tokens, const char* command,
          ndn::span<const std::uint8_t> residual = {});

  void stop() noexcept;

  struct Process;
  std::unique_ptr<Process> m_process;
};

/** The Strata stage transport shares GgufServeBackend's child lifecycle. */
using GgufStrataStageBackend = GgufServeBackend;

/** Immutable fields that must match before an idle child is reused.
 *
 * The identity contains no request state or model bytes. Path-bearing file
 * identities are compared only inside the Provider process and are never
 * logged.
 */
struct GgufResidentIdentity
{
  std::string role;
  std::string backend;
  std::string backendAbi;
  std::uint64_t layerBegin = 0;
  std::uint64_t layerEnd = 0;
  std::vector<std::string> devices;
  std::string artifactDigest;
  std::string modelManifestDigest;
  std::string recipeDigest;
  std::string materialIndexDigest;
  std::string protectionEpoch;
  std::string artifactProfileDigest;
  std::string graphDigest;
  std::uint64_t rank = 0;
  /** Canonical budget-relevant effective child options, without any path. */
  std::string effectiveOptions;
  GgufFileIdentity executable;
  std::vector<GgufFileIdentity> shards;
  /** Free device memory required to start work on this already loaded child. */
  std::uint64_t warmDeviceMemoryMb = 0;

  bool
  operator==(const GgufResidentIdentity& other) const noexcept
  {
    return role == other.role && backend == other.backend &&
      backendAbi == other.backendAbi && layerBegin == other.layerBegin &&
      layerEnd == other.layerEnd && devices == other.devices &&
      artifactDigest == other.artifactDigest &&
      modelManifestDigest == other.modelManifestDigest &&
      recipeDigest == other.recipeDigest &&
      materialIndexDigest == other.materialIndexDigest &&
      protectionEpoch == other.protectionEpoch &&
      artifactProfileDigest == other.artifactProfileDigest &&
      graphDigest == other.graphDigest && rank == other.rank &&
      effectiveOptions == other.effectiveOptions && executable == other.executable &&
      shards == other.shards && warmDeviceMemoryMb == other.warmDeviceMemoryMb;
  }
};

class GgufResidentSlot;

/** One exclusive request lease over a Provider-owned resident child.
 *
 * The accessors are alternative-specific: backend() succeeds only for a serve
 * child and strataBackend() only for a Strata child.  Using the other accessor
 * throws instead of returning a mistyped reference.
 */
class GgufResidentLease
{
public:
  GgufResidentLease(const GgufResidentLease&) = delete;
  GgufResidentLease& operator=(const GgufResidentLease&) = delete;
  ~GgufResidentLease();

  GgufServeBackend&
  backend();

  const GgufServeBackend&
  backend() const;

  GgufStrataSession&
  strataBackend();

  /** Clear the session and return the child to idle only on a successful reply.
   *
   * A serve child is cleared with clear(); a Strata child is stopped and
   * drained with stopAndDrain().  Any failure poisons the child and rethrows.
   */
  void
  releaseHealthy();

  /** Evict the child immediately; a later request starts a new process. */
  void
  poison() noexcept;

private:
  friend class GgufResidentSlot;
  GgufResidentLease(std::shared_ptr<GgufResidentSlot> slot, std::uint64_t generation);

  std::shared_ptr<GgufResidentSlot> m_slot;
  std::uint64_t m_generation = 0;
  bool m_released = false;
};

/** Provider-owned single resident child slot for one configured role.
 *
 * The slot owns either one GgufServeBackend or one GgufStrataSession, never
 * both. A busy slot rejects immediately instead of starting a second child or
 * waiting. An idle child is reused only when the complete immutable identity
 * and the child alternative both match; otherwise it is closed before the new
 * child starts. Request evidence and KV state remain with the per-request
 * runner and are never stored here.
 */
class GgufResidentSlot : public std::enable_shared_from_this<GgufResidentSlot>
{
public:
  using BackendFactory = std::function<std::unique_ptr<GgufServeBackend>()>;
  using StrataFactory = std::function<std::unique_ptr<GgufStrataSession>()>;

  struct DeviceMemoryObservation
  {
    GgufResidentIdentity identity;
    std::uint64_t runtimeGeneration;
    std::uint64_t memoryMb;
    std::uint64_t warmDeviceMemoryMb = 0;
    std::uint64_t privateHostBytes = 0;
  };

  GgufResidentSlot() = default;
  ~GgufResidentSlot();

  GgufResidentSlot(const GgufResidentSlot&) = delete;
  GgufResidentSlot& operator=(const GgufResidentSlot&) = delete;

  /** Acquire the exclusive serve child, reusing an idle compatible one. */
  std::unique_ptr<GgufResidentLease>
  acquire(const GgufResidentIdentity& identity, const BackendFactory& create);

  /** Acquire the exclusive Strata child, reusing an idle compatible one. */
  std::unique_ptr<GgufResidentLease>
  acquireStrata(const GgufResidentIdentity& identity, const StrataFactory& create);

  /** Snapshot a live, cleared serve child without reserving it for a request.
   *
   * Whole Strata reports warm GPU headroom and observed private host memory.
   */
  std::optional<DeviceMemoryObservation>
  observeIdleDeviceMemory() const;

private:
  /** Child alternatives; the values are also std::variant indexes. */
  enum class ChildKind : std::size_t
  {
    SERVE = 1,
    STRATA = 2,
  };

  using Child = std::variant<std::monostate, std::unique_ptr<GgufServeBackend>,
                             std::unique_ptr<GgufStrataSession>>;
  using ChildFactory = std::function<Child()>;

  friend class GgufResidentLease;
  /** Shared acquire path for both child alternatives. */
  std::unique_ptr<GgufResidentLease>
  acquireChild(const GgufResidentIdentity& identity, ChildKind kind,
               const ChildFactory& create);
  /** Destroy the owned child. The caller holds m_mutex. */
  void
  discardChild() noexcept;
  bool
  childUsable() const noexcept;
  void
  clearLeasedChild(std::uint64_t generation);
  void
  releaseHealthy(std::uint64_t generation) noexcept;
  void
  poison(std::uint64_t generation) noexcept;
  GgufServeBackend&
  leasedBackend(std::uint64_t generation);
  GgufStrataSession&
  leasedStrata(std::uint64_t generation);

  mutable std::mutex m_mutex;
  Child m_child;
  GgufResidentIdentity m_identity;
  std::uint64_t m_generation = 0;
  bool m_busy = false;
};

/** NDNSF NativeModelRunner adapter for a GGUF logits step. */
class GgufLogitsRunner final : public NativeModelRunner
{
public:
  GgufLogitsRunner(std::shared_ptr<GgufLogitsBackend> backend,
                   std::string tokenInputName = "input_ids",
                   std::string logitsOutputName = "logits");

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& context) override;

private:
  std::shared_ptr<GgufLogitsBackend> m_backend;
  std::string m_tokenInputName;
  std::string m_logitsOutputName;
};

/** Register the transitional GGUF process backend under `gguf-llama-process`.
 *
 * Required metadata: `gguf_runner` and `gguf_model`. Optional: `gguf_threads`,
 * `gguf_gpu_layers`, `token_input`, `logits_output`.
 */
void
registerGgufProcessBackend(RegistryNativeModelRunnerFactory& factory);

/** Register the persistent serve backend under `gguf-llama-serve`.
 *
 * Required metadata: `gguf_runner` and `gguf_model`. Optional: `gguf_timeout_ms`,
 * `gguf_context`, `gguf_threads`, `gguf_gpu_layers`, `token_input`,
 * `logits_output`, `gguf_cpu_moe` ("true"/"1" or "false"/"0"),
 * `gguf_moe_cache_mib` (decimal MiB, bounded by GGUF_MOE_CACHE_MIB_LIMIT) and
 * `gguf_moe_cache_cpu_share_pct` (integer percentage, bounded by
 * GGUF_MOE_CACHE_CPU_SHARE_PCT_LIMIT).
 * A non-zero cache requires `gguf_cpu_moe` and `gguf_gpu_layers > 0`; a
 * non-zero CPU share additionally requires a non-zero cache.  Without either
 * opt-in field the runner arguments are unchanged.
 */
void
registerGgufServeBackend(RegistryNativeModelRunnerFactory& factory);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_LOGITS_RUNNER_HPP
