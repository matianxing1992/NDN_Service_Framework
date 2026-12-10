#ifndef NDNSF_DI_WAN_LOOP_RUNNER_HPP
#define NDNSF_DI_WAN_LOOP_RUNNER_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace ndnsf::di::wan {

/** Bounded denoise loop executed inside one Provider request.
 *
 * The decorated runner owns one DiT session; this runner calls it twice per
 * step (conditional and unconditional branches), applies classifier-free
 * guidance and the uniPC update locally, and returns the final latent. The
 * loop is bounded by the configured step count and checks the request's
 * execution guard before every iteration so cancellation stops it.
 */
class WanLoopModelRunner final : public NativeModelRunner
{
public:
  struct Config
  {
    std::uint64_t steps = 0;
    double shift = 1.0;
    double guidance = 1.0;
    std::string latentSlot = "latent";
    // Empty keeps the child's own output port; the sealed step contract
    // maps it to the request's result port.
    std::string outputSlot;
    std::string positiveContextSlot = "context-positive";
    std::string negativeContextSlot = "context-negative";
    std::string contextSlot = "context";
    std::string timestepSlot = "timestep";
    std::string videoValidSlot = "video-valid";
  };

  WanLoopModelRunner(std::shared_ptr<NativeModelRunner> child, Config config);

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& ctx) override;

  std::optional<ExecutionEvidence>
  executionEvidenceSnapshot() const override;

  std::optional<NativeRuntimeMetrics>
  runtimeMetricsSnapshot() const override;

private:
  std::shared_ptr<NativeModelRunner> m_child;
  Config m_config;
};

/** Wrap an ONNX runner with the bounded denoise loop.
 *
 * Per-role runner metadata (`wanDenoiseLoop`) wins; otherwise `deploymentLoop`
 * applies to the DiT role. The deployment owns that value, so a run's loop
 * parameters are part of its configuration identity instead of an operator
 * environment variable. */
std::shared_ptr<NativeModelRunner>
decorateWanDenoiseLoop(const NativeModelRunnerSpec& spec,
                       std::shared_ptr<NativeModelRunner> runner,
                       const std::string& deploymentLoop = {});

} // namespace ndnsf::di::wan

#endif // NDNSF_DI_WAN_LOOP_RUNNER_HPP
