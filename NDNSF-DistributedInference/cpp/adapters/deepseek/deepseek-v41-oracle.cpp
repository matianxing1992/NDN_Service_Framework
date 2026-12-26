#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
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

std::vector<DeepSeekV41OracleRound>
nativeParseOracleCaptureV2(const std::string& json)
{
  const auto value = ndnsf::di::nativeParseJson(json, 16);
  if (!value.is_object() || value.size() != 3)
    throw std::invalid_argument("deepseek v41 typed capture: unexpected shape");
  const auto schema = value.find("schema");
  if (schema == value.end() || !schema->is_string() ||
      schema->get<std::string>() != DEEPSEEK_V41_ORACLE_CAPTURE_SCHEMA_V2)
    throw std::invalid_argument("deepseek v41 typed capture: unsupported schema");
  const auto shapes = value.find("stateShapes");
  if (shapes == value.end() || !shapes->is_object() || shapes->empty())
    throw std::invalid_argument("deepseek v41 typed capture: no state shape");
  std::map<std::string, std::uint64_t> lengths;
  for (const auto& item : shapes->items()) {
    const auto& dimensions = item.value();
    if (!dimensions.is_array() || dimensions.empty())
      throw std::invalid_argument("deepseek v41 typed capture: invalid state shape");
    std::uint64_t length = 1;
    for (const auto& dimension : dimensions) {
      if (!dimension.is_number_integer() || dimension.get<std::int64_t>() <= 0)
        throw std::invalid_argument("deepseek v41 typed capture: invalid state dimension");
      const auto value = static_cast<std::uint64_t>(dimension.get<std::int64_t>());
      if (length > std::numeric_limits<std::uint64_t>::max() / value)
        throw std::invalid_argument("deepseek v41 typed capture: state shape overflows uint64");
      length *= value;
    }
    lengths[item.key()] = length;
  }
  // Reuse the v1 round parser by rebuilding a v1 document with the same rounds.
  const auto roundsField = value.find("rounds");
  if (roundsField == value.end())
    throw std::invalid_argument("deepseek v41 typed capture: rounds are missing");
  NativeJson rounds = NativeJson::object();
  rounds["schema"] = std::string(DEEPSEEK_V41_ORACLE_CAPTURE_SCHEMA);
  rounds["rounds"] = *roundsField;
  const auto parsed = nativeParseOracleCapture(ndnsf::di::nativeCanonicalJson(rounds));
  for (const auto& round : parsed) {
    if (round.states.size() != lengths.size())
      throw std::invalid_argument("deepseek v41 typed capture: unexpected state set");
    for (const auto& [name, elements] : round.states) {
      const auto shape = lengths.find(name);
      if (shape == lengths.end())
        throw std::invalid_argument("deepseek v41 typed capture: undeclared state '" +
                                    name + "'");
      if (elements.size() != shape->second)
        throw std::invalid_argument("deepseek v41 typed capture: state '" + name +
                                    "' length differs from its declared shape");
    }
  }
  return parsed;
}

void
DeepSeekV41OracleStateIdentity::validate() const
{
  if (role.empty() || dtype.empty() || shape.empty())
    throw std::invalid_argument("deepseek v41 oracle identity: incomplete state identity");
  for (const auto dimension : shape)
    if (dimension <= 0)
      throw std::invalid_argument("deepseek v41 oracle identity: non-positive shape dimension");
}

namespace {

std::map<std::string, DeepSeekV41OracleStateIdentity>
parseStateIdentities(const NativeJson& value)
{
  if (!value.is_object() || value.empty())
    throw std::invalid_argument("deepseek v41 typed capture: no state identity");
  std::map<std::string, DeepSeekV41OracleStateIdentity> identities;
  for (const auto& item : value.items()) {
    const auto& entry = item.value();
    if (!entry.is_object() || entry.size() != 5)
      throw std::invalid_argument("deepseek v41 typed capture: malformed state identity");
    if (!entry.at("rank").is_number_unsigned() || !entry.at("epoch").is_number_unsigned())
      throw std::invalid_argument("deepseek v41 typed capture: invalid state rank or epoch");
    DeepSeekV41OracleStateIdentity identity;
    identity.role = entry.at("role").get<std::string>();
    identity.rank = entry.at("rank").get<std::uint64_t>();
    identity.epoch = entry.at("epoch").get<std::uint64_t>();
    identity.dtype = entry.at("dtype").get<std::string>();
    const auto& shape = entry.at("shape");
    if (!shape.is_array() || shape.empty())
      throw std::invalid_argument("deepseek v41 typed capture: invalid state identity shape");
    for (const auto& dimension : shape) {
      if (!dimension.is_number_integer() || dimension.get<std::int64_t>() <= 0)
        throw std::invalid_argument("deepseek v41 typed capture: invalid identity dimension");
      identity.shape.push_back(dimension.get<std::int64_t>());
    }
    identity.validate();
    identities.emplace(item.key(), std::move(identity));
  }
  return identities;
}

} // namespace

DeepSeekV41OracleTypedCapture
nativeParseOracleCaptureV3(const std::string& json)
{
  const auto value = ndnsf::di::nativeParseJson(json, 16);
  if (!value.is_object() || (value.size() != 3 && value.size() != 5))
    throw std::invalid_argument("deepseek v41 typed capture: unexpected shape");
  const auto schema = value.find("schema");
  if (schema == value.end() || !schema->is_string() ||
      schema->get<std::string>() != DEEPSEEK_V41_ORACLE_CAPTURE_SCHEMA_V3)
    throw std::invalid_argument("deepseek v41 typed capture: unsupported schema");
  const auto identities = value.find("stateIdentities");
  if (identities == value.end())
    throw std::invalid_argument("deepseek v41 typed capture: no state identity");
  DeepSeekV41OracleTypedCapture result;
  if (value.size() == 5) {
    const auto model = value.find("modelDigest");
    const auto revision = value.find("sourceRevision");
    if (model == value.end() || !model->is_string() || revision == value.end() ||
        !revision->is_string())
      throw std::invalid_argument("deepseek v41 typed capture: incomplete frozen identity");
    result.modelDigest = model->get<std::string>();
    result.sourceRevision = revision->get<std::string>();
  }
  result.stateIdentities = parseStateIdentities(*identities);
  const auto roundsField = value.find("rounds");
  if (roundsField == value.end())
    throw std::invalid_argument("deepseek v41 typed capture: rounds are missing");
  NativeJson rounds = NativeJson::object();
  rounds["schema"] = std::string(DEEPSEEK_V41_ORACLE_CAPTURE_SCHEMA);
  rounds["rounds"] = *roundsField;
  result.rounds = nativeParseOracleCapture(ndnsf::di::nativeCanonicalJson(rounds));
  for (const auto& round : result.rounds) {
    if (round.states.size() != result.stateIdentities.size())
      throw std::invalid_argument("deepseek v41 typed capture: unexpected state set");
    for (const auto& [name, elements] : round.states) {
      const auto identity = result.stateIdentities.find(name);
      if (identity == result.stateIdentities.end())
        throw std::invalid_argument("deepseek v41 typed capture: undeclared state '" + name + "'");
      std::uint64_t length = 1;
      for (const auto dimension : identity->second.shape) {
        if (length > std::numeric_limits<std::uint64_t>::max() /
                       static_cast<std::uint64_t>(dimension))
          throw std::invalid_argument("deepseek v41 typed capture: identity shape overflows");
        length *= static_cast<std::uint64_t>(dimension);
      }
      if (elements.size() != length)
        throw std::invalid_argument("deepseek v41 typed capture: state '" + name +
                                    "' length differs from its identity shape");
    }
  }
  return result;
}

DeepSeekV41OracleTypedCapture
nativeBindOracleCaptureToManifest(const std::string& json,
                                  const std::string& manifestModelDigest,
                                  const std::string& manifestSourceRevision)
{
  auto capture = nativeParseOracleCaptureV3(json);
  if (capture.modelDigest.empty() || capture.sourceRevision.empty())
    throw std::invalid_argument(
      "deepseek v41 typed capture: frozen model identity is not declared");
  if (capture.modelDigest != manifestModelDigest)
    throw std::invalid_argument(
      "deepseek v41 typed capture: capture model digest differs from the manifest");
  if (capture.sourceRevision != manifestSourceRevision)
    throw std::invalid_argument(
      "deepseek v41 typed capture: capture sourceRevision differs from the manifest");
  return capture;
}

std::map<std::string, std::vector<std::int64_t>>
nativeOracleCaptureStateShapes(const std::string& json)
{
  const auto value = ndnsf::di::nativeParseJson(json, 16);
  if (!value.is_object())
    throw std::invalid_argument("deepseek v41 typed capture: unexpected shape");
  const auto schema = value.find("schema");
  if (schema == value.end() || !schema->is_string() ||
      schema->get<std::string>() != DEEPSEEK_V41_ORACLE_CAPTURE_SCHEMA_V2)
    throw std::invalid_argument("deepseek v41 typed capture: unsupported schema");
  const auto shapes = value.find("stateShapes");
  if (shapes == value.end() || !shapes->is_object() || shapes->empty())
    throw std::invalid_argument("deepseek v41 typed capture: no state shape");
  std::map<std::string, std::vector<std::int64_t>> result;
  for (const auto& item : shapes->items()) {
    const auto& dimensions = item.value();
    if (!dimensions.is_array() || dimensions.empty())
      throw std::invalid_argument("deepseek v41 typed capture: invalid state shape");
    std::vector<std::int64_t> shape;
    for (const auto& dimension : dimensions) {
      if (!dimension.is_number_integer() || dimension.get<std::int64_t>() <= 0)
        throw std::invalid_argument("deepseek v41 typed capture: invalid state dimension");
      shape.push_back(dimension.get<std::int64_t>());
    }
    result.emplace(item.key(), std::move(shape));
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
    for (const auto& [name, shape] : policy.requiredStateShapes) {
      std::uint64_t expectedLength = 1;
      for (const auto dimension : shape) {
        if (dimension <= 0)
          throw std::invalid_argument("deepseek v41 oracle: required state shape is invalid");
        if (expectedLength > std::numeric_limits<std::uint64_t>::max() /
                               static_cast<std::uint64_t>(dimension))
          throw std::invalid_argument("deepseek v41 oracle: state shape overflows uint64");
        expectedLength *= static_cast<std::uint64_t>(dimension);
      }
      const auto referenceState = expected.states.find(name);
      const auto candidateState = actual.states.find(name);
      if (referenceState == expected.states.end() || candidateState == actual.states.end())
        return fail(round, "required state '" + name + "' is missing");
      if (referenceState->second.size() != expectedLength ||
          candidateState->second.size() != expectedLength)
        return fail(round, "state '" + name + "' length differs from its declared shape");
    }
    for (const auto& [name, referenceIdentity] : policy.referenceStateIdentities) {
      const auto candidateIdentity = policy.candidateStateIdentities.find(name);
      if (candidateIdentity == policy.candidateStateIdentities.end())
        return fail(round, "state '" + name + "' has no candidate identity");
      if (referenceIdentity.role != candidateIdentity->second.role ||
          referenceIdentity.rank != candidateIdentity->second.rank ||
          referenceIdentity.epoch != candidateIdentity->second.epoch ||
          referenceIdentity.dtype != candidateIdentity->second.dtype ||
          referenceIdentity.shape != candidateIdentity->second.shape)
        return fail(round, "state '" + name + "' identity differs between reference and candidate");
    }
    for (const auto& [name, referenceShape] : policy.referenceStateShapes) {
      const auto candidateShape = policy.candidateStateShapes.find(name);
      if (candidateShape == policy.candidateStateShapes.end())
        continue;
      if (referenceShape != candidateShape->second)
        return fail(round, "state '" + name + "' shape differs between reference and candidate");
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
