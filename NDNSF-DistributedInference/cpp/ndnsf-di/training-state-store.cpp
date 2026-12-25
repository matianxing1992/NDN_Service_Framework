#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ndnsf::di {

namespace {

std::uint64_t
parameterElements(const std::vector<std::int64_t>& shape)
{
  std::uint64_t elements = 1;
  for (const auto dimension : shape) {
    if (dimension <= 0)
      throw std::invalid_argument("training parameter shape is not positive");
    const auto extent = static_cast<std::uint64_t>(dimension);
    if (extent > std::numeric_limits<std::uint64_t>::max() / elements)
      throw std::overflow_error("training parameter element count overflows");
    elements *= extent;
  }
  return elements;
}

} // namespace

NativeJson
nativeTrainingParameterTableJson(const TrainingLayout& layout,
                                 const std::vector<float>& parameters)
{
  const auto count = static_cast<std::size_t>(layout.parameterCount());
  if (parameters.size() != count)
    throw std::invalid_argument("training parameter vector differs from the layout");
  NativeJson table = NativeJson::array();
  std::size_t offset = 0;
  for (const auto& parameter : layout.parameters) {
    const auto elements = static_cast<std::size_t>(parameterElements(parameter.shape));
    if (elements > count - offset)
      throw std::invalid_argument("training parameter table exceeds the layout parameter count");
    if (parameter.dtype != "float32")
      throw std::invalid_argument("training parameter dtype is not float32: " + parameter.name);
    NativeJson values = NativeJson::array();
    for (std::size_t index = 0; index < elements; ++index) {
      const auto value = parameters[offset + index];
      if (!std::isfinite(value))
        throw std::invalid_argument("training parameter value is not finite: " + parameter.name);
      values.push_back(static_cast<double>(value));
    }
    table.push_back(NativeJson{{"name", parameter.name},
                               {"dtype", parameter.dtype},
                               {"shape", parameter.shape},
                               {"values", std::move(values)}});
    offset += elements;
  }
  if (offset != count)
    throw std::invalid_argument("training parameter table does not cover the layout");
  return table;
}

std::string
nativeTrainingParameterDigest(const TrainingLayout& layout,
                              const std::vector<float>& parameters)
{
  return nativePlanningDigest(
    nativeCanonicalJson(nativeTrainingParameterTableJson(layout, parameters)));
}

TrainingStateStore::TrainingStateStore(std::string planDigest, std::string requestId,
                                       std::uint64_t attemptEpoch,
                                       const TrainingLayout& layout,
                                       std::vector<float> initialParameters)
  : m_planDigest(std::move(planDigest))
  , m_requestId(std::move(requestId))
  , m_attemptEpoch(attemptEpoch)
  , m_layout(layout)
  , m_parameters(std::move(initialParameters))
{
  if (m_planDigest.empty())
    throw std::invalid_argument("training state store requires a sealed plan digest");
  if (m_requestId.empty())
    throw std::invalid_argument("training state store requires a canonical request id");
  if (m_attemptEpoch == 0)
    throw std::invalid_argument("training state store requires a current attempt");
  // Reject an initial state that does not describe this layout before any
  // decision can be recorded against it.
  (void)nativeTrainingParameterTableJson(m_layout, m_parameters);
}

std::uint64_t
TrainingStateStore::committedVersion() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_version;
}

std::vector<float>
TrainingStateStore::committedParameters() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_parameters;
}

std::optional<TrainingDecisionRecord>
TrainingStateStore::lastDecision() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_lastDecision;
}

TrainingDecisionRecord
TrainingStateStore::commit(TrainingDecisionRecord decision,
                           const std::vector<float>& candidate)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  // Every rejection below happens before any state changes, so a rejected
  // decision leaves the committed version and parameters exactly as they were.
  if (decision.planDigest != m_planDigest)
    throw std::invalid_argument("training decision belongs to another sealed plan");
  if (decision.requestId != m_requestId)
    throw std::invalid_argument("training decision belongs to another request");
  if (decision.attemptEpoch != m_attemptEpoch)
    throw std::invalid_argument("training decision belongs to an attempt that is not current");
  if (decision.version != m_version + 1)
    throw std::invalid_argument("training decision replays or skips a committed version");
  if (decision.members.empty())
    throw std::invalid_argument("training decision carries no contributing member");
  if (!std::is_sorted(decision.members.begin(), decision.members.end()) ||
      std::adjacent_find(decision.members.begin(), decision.members.end()) !=
        decision.members.end()) {
    throw std::invalid_argument("training decision member set is not sorted and unique");
  }
  const auto candidateDigest = nativeTrainingParameterDigest(m_layout, candidate);
  if (decision.parameterDigest != candidateDigest)
    throw std::invalid_argument("training decision parameter digest differs from its candidate");
  m_parameters = candidate;
  m_version = decision.version;
  m_lastDecision = decision;
  return decision;
}

} // namespace ndnsf::di
