#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

DeepSeekV41OracleComparison
fail(std::uint64_t round, const std::string& reason)
{
  DeepSeekV41OracleComparison comparison;
  comparison.matched = false;
  comparison.firstMismatchRound = round;
  comparison.reason = reason;
  return comparison;
}

} // namespace

DeepSeekV41OracleComparison
nativeCompareDeepSeekOracle(const std::vector<DeepSeekV41OracleRound>& reference,
                            const std::vector<DeepSeekV41OracleRound>& candidate,
                            const DeepSeekV41OraclePolicy& policy)
{
  if (reference.empty())
    throw std::invalid_argument("deepseek v41 oracle: the reference has no round");
  if (!std::isfinite(policy.logitsAbsoluteTolerance) ||
      !std::isfinite(policy.stateAbsoluteTolerance) ||
      policy.logitsAbsoluteTolerance < 0.0f || policy.stateAbsoluteTolerance < 0.0f)
    throw std::invalid_argument("deepseek v41 oracle: tolerance is negative or not finite");
  if (policy.maxRounds != 0 && reference.size() != policy.maxRounds)
    return fail(std::min<std::uint64_t>(reference.size(), policy.maxRounds),
                "reference round count differs from the frozen manifest");
  if (candidate.size() < reference.size())
    return fail(candidate.size(), "candidate is missing a required round");
  if (candidate.size() > reference.size())
    return fail(reference.size(), "candidate emitted an unrequired extra round");
  for (std::uint64_t round = 0; round < reference.size(); ++round) {
    const auto& expected = reference.at(round);
    const auto& actual = candidate.at(round);
    if (expected.tokens.empty())
      throw std::invalid_argument("deepseek v41 oracle: reference round has no token");
    if (expected.tokens.size() != actual.tokens.size())
      return fail(round, "token count differs");
    if (policy.tokensExact && expected.tokens != actual.tokens)
      return fail(round, "token id differs");
    if (expected.logits.empty() && actual.logits.empty())
      return fail(round, "both sides carry no logits");
    if (expected.logits.size() != actual.logits.size())
      return fail(round, "logit vector length differs");
    for (std::size_t index = 0; index < expected.logits.size(); ++index) {
      const auto expectedValue = expected.logits.at(index);
      const auto actualValue = actual.logits.at(index);
      if (!std::isfinite(expectedValue) || !std::isfinite(actualValue))
        return fail(round, "logit is not finite");
      if (std::abs(expectedValue - actualValue) > policy.logitsAbsoluteTolerance)
        return fail(round, "logit " + std::to_string(index) + " is outside tolerance");
    }
    for (const auto& name : policy.requiredStateSlices) {
      if (expected.states.count(name) == 0)
        return fail(round, "required state '" + name + "' is missing from the reference");
      if (actual.states.count(name) == 0)
        return fail(round, "required state '" + name + "' is missing from the candidate");
    }
    for (const auto& [name, expectedState] : expected.states) {
      const auto found = actual.states.find(name);
      if (found == actual.states.end()) {
        if (policy.requireStateCoverage)
          return fail(round, "state '" + name + "' is missing");
        continue;
      }
      if (expectedState.size() != found->second.size())
        return fail(round, "state '" + name + "' length differs");
      for (std::size_t index = 0; index < expectedState.size(); ++index) {
        if (!std::isfinite(expectedState.at(index)) || !std::isfinite(found->second.at(index)))
          return fail(round, "state '" + name + "' is not finite");
        if (std::abs(expectedState.at(index) - found->second.at(index)) >
            policy.stateAbsoluteTolerance)
          return fail(round, "state '" + name + "' is outside tolerance");
      }
    }
  }
  DeepSeekV41OracleComparison comparison;
  comparison.matched = true;
  comparison.firstMismatchRound = reference.size();
  return comparison;
}

} // namespace ndnsf::di::deepseek
