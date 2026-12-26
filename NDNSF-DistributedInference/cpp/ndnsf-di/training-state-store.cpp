#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"

#include <algorithm>
#include <cfenv>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ndnsf::di {

namespace {

bool
isSubnormal(float value)
{
  // A worker may treat subnormal inputs as zero independently of its rounding
  // mode. Inspect the FP32 bits before conversion to double or comparison.
  std::uint32_t bits;
  static_assert(sizeof(bits) == sizeof(value));
  std::memcpy(&bits, &value, sizeof(bits));
  const auto magnitude = bits & 0x7fffffffU;
  return magnitude != 0 && magnitude < 0x00800000U;
}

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

std::string
TrainingStateStore::parameterDigest(const std::vector<float>& parameters)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return parameterDigestLocked(parameters);
}

std::string
TrainingStateStore::parameterDigestLocked(const std::vector<float>& parameters)
{
  if (parameters.size() != m_parameters.size())
    throw std::invalid_argument("training parameter vector differs from the layout");
  if (std::fegetround() != FE_TONEAREST ||
      std::any_of(parameters.begin(), parameters.end(), isSubnormal))
    return nativeTrainingParameterDigest(m_layout, parameters);

  // The byte digest is a local lookup key, never a decision or wire identity.
  // Rehash the actual input even on commit. Signed zeros have distinct JSON.
  auto key = nativePlanningDigest(reinterpret_cast<const std::uint8_t*>(parameters.data()),
                                  parameters.size() * sizeof(float));
  if (key != m_valueBytesDigest) {
    auto canonical = nativeTrainingParameterDigest(m_layout, parameters);
    m_parameterDigest.swap(canonical);
    m_valueBytesDigest.swap(key);
  }
  return m_parameterDigest;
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
  const auto candidateDigest = parameterDigestLocked(candidate);
  if (decision.parameterDigest != candidateDigest)
    throw std::invalid_argument("training decision parameter digest differs from its candidate");
  m_parameters = candidate;
  m_version = decision.version;
  m_lastDecision = decision;
  return decision;
}

namespace {

/** Validate one committed state's own consistency against the layout. */
void
requireConsistentCommittedState(const TrainingLayout& layout,
                                const TrainingCommittedState& state)
{
  if (state.version == 0)
    throw std::invalid_argument("training committed state holds no version");
  if (state.parameters.size() != static_cast<std::size_t>(layout.parameterCount()))
    throw std::invalid_argument("training committed state differs from the layout parameter count");
  if (state.updates < state.version)
    throw std::invalid_argument("training committed state update count precedes its version");
  if (state.decisions.empty())
    throw std::invalid_argument("training committed state carries no applied decision");
  for (std::size_t index = 0; index < state.decisions.size(); ++index) {
    const auto& decision = state.decisions[index];
    if (decision.version == 0 || decision.attemptEpoch == 0)
      throw std::invalid_argument("training committed state decision lacks an attempt or version");
    if (decision.members.empty() ||
        !std::is_sorted(decision.members.begin(), decision.members.end()) ||
        std::adjacent_find(decision.members.begin(), decision.members.end()) !=
          decision.members.end()) {
      throw std::invalid_argument("training committed state decision member set is invalid");
    }
    if (index != 0 && decision.version <= state.decisions[index - 1].version)
      throw std::invalid_argument("training committed state decisions are not ascending");
  }
  const auto& last = state.decisions.back();
  if (last.version != state.version)
    throw std::invalid_argument("training committed state decision does not describe its version");
  if (last.parameterDigest != nativeTrainingParameterDigest(layout, state.parameters))
    throw std::invalid_argument(
      "training committed state decision does not describe its parameters");
  // Reuse the executor's own moment rules: sizes, finiteness and the step
  // counter must agree with the completed updates.
  TrainingLocalState local;
  local.parameters = state.parameters;
  local.adam = state.adam;
  local.updates = state.updates;
  local.validate(state.parameters.size());
}

} // namespace

TrainingCommittedState
TrainingStateStore::saveCheckpoint(TrainingCommittedState committedState) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (committedState.version != m_version)
    throw std::invalid_argument("training committed state differs from the committed version");
  if (committedState.parameters != m_parameters)
    throw std::invalid_argument("training committed state differs from the committed parameters");
  requireConsistentCommittedState(m_layout, committedState);
  if (m_lastDecision) {
    const auto& last = committedState.decisions.back();
    if (last.planDigest != m_lastDecision->planDigest ||
        last.requestId != m_lastDecision->requestId ||
        last.attemptEpoch != m_lastDecision->attemptEpoch ||
        last.version != m_lastDecision->version ||
        last.members != m_lastDecision->members ||
        last.parameterDigest != m_lastDecision->parameterDigest) {
      throw std::invalid_argument(
        "training committed state decision differs from the committed decision");
    }
  }
  return committedState;
}

void
TrainingStateStore::restoreCommittedState(TrainingCommittedState state)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_version != 0 || m_lastDecision)
    throw std::logic_error("training state store restores only into a fresh store");
  requireConsistentCommittedState(m_layout, state);
  m_parameters = std::move(state.parameters);
  m_version = state.version;
  m_lastDecision = std::move(state.decisions.back());
}

} // namespace ndnsf::di
