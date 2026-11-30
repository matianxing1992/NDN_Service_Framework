#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>
#include <stdexcept>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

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

std::vector<DeepSeekV41OracleRound>
nativeParseOracleCapture(const std::string& json)
{
  const auto value = ndnsf::di::nativeParseJson(json, 16);
  if (!value.is_object() || value.size() != 2)
    throw std::invalid_argument("deepseek v41 oracle capture: unexpected shape");
  const auto schema = value.find("schema");
  if (schema == value.end() || !schema->is_string() ||
      schema->get<std::string>() != DEEPSEEK_V41_ORACLE_CAPTURE_SCHEMA)
    throw std::invalid_argument("deepseek v41 oracle capture: unsupported schema");
  const auto rounds = value.find("rounds");
  if (rounds == value.end() || !rounds->is_array() || rounds->empty())
    throw std::invalid_argument("deepseek v41 oracle capture: no round");
  std::vector<DeepSeekV41OracleRound> result;
  constexpr std::uint64_t MAX_LOGITS = 1U << 20;
  for (const auto& entry : *rounds) {
    if (!entry.is_object() || entry.size() != 3 ||
        entry.find("tokens") == entry.end() || entry.find("logits") == entry.end() ||
        entry.find("states") == entry.end())
      throw std::invalid_argument("deepseek v41 oracle capture: malformed round");
    DeepSeekV41OracleRound round;
    const auto& tokens = entry.at("tokens");
    if (!tokens.is_array() || tokens.empty())
      throw std::invalid_argument("deepseek v41 oracle capture: round has no token");
    for (const auto& token : tokens) {
      if (!token.is_number_integer() || token.get<std::int64_t>() < 0)
        throw std::invalid_argument("deepseek v41 oracle capture: invalid token");
      round.tokens.push_back(token.get<std::int64_t>());
    }
    const auto& logits = entry.at("logits");
    if (!logits.is_array() || logits.empty() || logits.size() > MAX_LOGITS)
      throw std::invalid_argument("deepseek v41 oracle capture: invalid logits");
    for (const auto& logit : logits) {
      if (!logit.is_number())
        throw std::invalid_argument("deepseek v41 oracle capture: non-numeric logit");
      const auto valueFloat = logit.get<float>();
      if (!std::isfinite(valueFloat))
        throw std::invalid_argument("deepseek v41 oracle capture: non-finite logit");
      round.logits.push_back(valueFloat);
    }
    const auto& states = entry.at("states");
    if (!states.is_object() || states.empty())
      throw std::invalid_argument("deepseek v41 oracle capture: round has no state");
    for (const auto& item : states.items()) {
      if (!item.value().is_array() || item.value().empty())
        throw std::invalid_argument("deepseek v41 oracle capture: empty state slice");
      for (const auto& element : item.value()) {
        if (!element.is_number())
          throw std::invalid_argument("deepseek v41 oracle capture: non-numeric state");
        const auto valueFloat = element.get<float>();
        if (!std::isfinite(valueFloat))
          throw std::invalid_argument("deepseek v41 oracle capture: non-finite state");
        round.states[item.key()].push_back(valueFloat);
      }
    }
    result.push_back(std::move(round));
  }
  return result;
}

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
