#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_LOGITS_RUNNER_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_LOGITS_RUNNER_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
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
                   std::optional<GgufServeStageRange> layers = {});
  ~GgufServeBackend() override;

  GgufServeBackend(const GgufServeBackend&) = delete;
  GgufServeBackend& operator=(const GgufServeBackend&) = delete;

  std::vector<float>
  logits(const std::vector<std::int64_t>& tokens) override;

  std::vector<float>
  advance(const std::vector<std::int64_t>& tokens, bool reset,
          const std::vector<float>& residual = {});

  void clear();

  /** Kill the runner and fail any in-flight/next request. Idempotent. */
  void cancel();

private:
  std::vector<float>
  request(const std::vector<std::int64_t>& tokens, const char* command,
          const std::vector<float>& residual = {});

  void stop() noexcept;

  struct Process;
  std::unique_ptr<Process> m_process;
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
