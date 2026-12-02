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

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_LOGITS_RUNNER_HPP
