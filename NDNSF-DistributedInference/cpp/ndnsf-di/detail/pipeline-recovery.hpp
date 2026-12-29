#ifndef NDNSF_DI_DETAIL_PIPELINE_RECOVERY_HPP
#define NDNSF_DI_DETAIL_PIPELINE_RECOVERY_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanSealer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/pipeline-activation.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace ndnsf::di::detail {

inline constexpr char PIPELINE_INPUT_TIMEOUT[] = "PIPELINE_INPUT_TIMEOUT:";

/** Only a transport poll can mark the initial publication wait as expired.
 * A delayed read of an earlier validation error must not change its cause.
 */
struct ActivationPublicationWait
{
  using Clock = std::chrono::steady_clock;

  explicit
  ActivationPublicationWait(Clock::time_point limit)
    : deadline(limit)
  {
  }

  bool
  stopIfExpired(Clock::time_point now)
  {
    if (now < deadline) {
      return false;
    }
    expired.store(true, std::memory_order_release);
    return true;
  }

  const Clock::time_point deadline;
  std::atomic<bool> expired{false};
};

/** Keep the full budget for cold start, non-streaming and non-terminal reads. */
inline std::shared_ptr<ActivationPublicationWait>
activationPublicationWait(std::chrono::steady_clock::time_point start,
                          std::chrono::steady_clock::time_point hardDeadline,
                          std::string_view operation, std::uint64_t epoch,
                          int fetchTimeoutMs, bool ownsStreamTerminal)
{
  const auto limit = start + std::chrono::milliseconds(fetchTimeoutMs);
  if (!ownsStreamTerminal || epoch == 0 || !isPipelineActivationTransfer(operation) ||
      fetchTimeoutMs <= 0 || limit >= hardDeadline) {
    return {};
  }
  return std::make_shared<ActivationPublicationWait>(limit);
}

inline std::string
pipelineInputTimeout(const std::string& planDigest, const std::string& producerRole,
                     const std::string& consumerRole)
{
  return PIPELINE_INPUT_TIMEOUT +
         nativeCanonicalJson(NativeJson::array({planDigest, producerRole, consumerRole}));
}

/**
 * A terminal stage can report an unavailable input. Resolve the producer from
 * our committed plan, never from a provider name supplied in the error text.
 * This is a hint for a single replan, not evidence of a fault on that peer.
 */
inline std::optional<std::string>
missingActivationProvider(const NativeSealedPlan& plan, const std::string& reporter,
                          const std::string& message)
{
  const auto& owners = plan.core.assignment.providerByRole;
  for (const auto& edge : plan.core.executionPlan.dependencies) {
    // NativePlanProjectionBuilder assigns NDNSF_DATA_V1 to the endpoint.
    // An adapter need not have set that transport flag on its logical edge.
    if (!isPipelineActivationTransfer(edge.operationKind) ||
        edge.producers.size() != 1 || edge.consumers.size() != 1) {
      continue;
    }
    const auto& source = edge.producers.front();
    const auto& sink = edge.consumers.front();
    const auto consumer = owners.find(sink);
    const auto producer = owners.find(source);
    if (consumer != owners.end() && consumer->second == reporter &&
        producer != owners.end() && producer->second != reporter &&
        plan.core.offerDigestByProvider.count(producer->second) != 0 &&
        message == pipelineInputTimeout(plan.planDigest, source, sink)) {
      return producer->second;
    }
  }
  return std::nullopt;
}

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_PIPELINE_RECOVERY_HPP
