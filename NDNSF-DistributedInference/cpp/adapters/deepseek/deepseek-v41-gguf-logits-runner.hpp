#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_LOGITS_RUNNER_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_LOGITS_RUNNER_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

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
class GgufServeBackend final : public GgufLogitsBackend
{
public:
  GgufServeBackend(std::string runner, std::string model,
                   std::uint32_t threads = 8, std::int32_t gpuLayers = 0,
                   std::uint32_t contextTokens = 2048,
                   std::uint32_t timeoutMs = 0);
  ~GgufServeBackend() override;

  GgufServeBackend(const GgufServeBackend&) = delete;
  GgufServeBackend& operator=(const GgufServeBackend&) = delete;

  std::vector<float>
  logits(const std::vector<std::int64_t>& tokens) override;

  /** Kill the runner and fail any in-flight/next request. Idempotent. */
  void cancel();

private:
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

/** Register the persistent serve backend under `gguf-llama-serve`. */
void
registerGgufServeBackend(RegistryNativeModelRunnerFactory& factory);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_LOGITS_RUNNER_HPP
