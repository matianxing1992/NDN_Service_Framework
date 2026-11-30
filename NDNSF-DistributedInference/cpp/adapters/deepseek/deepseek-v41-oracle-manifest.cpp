#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle-manifest.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

void
require(bool condition, const std::string& message)
{
  if (!condition)
    throw std::invalid_argument("deepseek v41 oracle manifest: " + message);
}

bool
isDigest(const std::string& value)
{
  if (value.size() != 71 || value.compare(0, 7, "sha256:") != 0)
    return false;
  return std::all_of(value.begin() + 7, value.end(), [](char character) {
    return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
  });
}

} // namespace

void
DeepSeekV41OracleManifest::validate() const
{
  require(schema == "ndnsf-di-deepseek-v41-oracle-v1", "unsupported schema");
  require(!modelRevision.empty(), "model revision is empty");
  require(isDigest(tokenizerDigest), "tokenizer digest is not a sha256 digest");
  require(bosPolicy == "add_bos" || bosPolicy == "none", "BOS policy is unsupported");
  require(!eosTokenIds.empty(), "the EOS token list is empty");
  {
    std::set<std::int64_t> tokens;
    for (const auto token : eosTokenIds) {
      require(token >= 0, "an EOS token id is negative");
      require(tokens.insert(token).second, "an EOS token id is repeated");
    }
  }
  require(std::isfinite(logitsAbsoluteTolerance) &&
          std::isfinite(stateAbsoluteTolerance) &&
          logitsAbsoluteTolerance >= 0.0f && stateAbsoluteTolerance >= 0.0f,
          "a tolerance is negative or not finite");
  require(!requiredStateSlices.empty(), "no required state slice is declared");
  {
    std::set<std::string> slices;
    for (const auto& slice : requiredStateSlices) {
      require(!slice.empty(), "a required state slice is empty");
      require(slices.insert(slice).second, "a required state slice is repeated");
    }
  }
  require(maxRounds > 0, "the round count is zero");
}

std::string
nativeOracleManifestJson(const DeepSeekV41OracleManifest& manifest)
{
  manifest.validate();
  return nativeCanonicalJson(NativeJson{
    {"schema", manifest.schema},
    {"modelRevision", manifest.modelRevision},
    {"tokenizerDigest", manifest.tokenizerDigest},
    {"bosPolicy", manifest.bosPolicy},
    {"eosTokenIds", manifest.eosTokenIds},
    {"logitsAbsoluteTolerance", manifest.logitsAbsoluteTolerance},
    {"stateAbsoluteTolerance", manifest.stateAbsoluteTolerance},
    {"requiredStateSlices", manifest.requiredStateSlices},
    {"maxRounds", manifest.maxRounds},
    {"seed", manifest.seed},
  });
}

DeepSeekV41OracleManifest
nativeOracleManifestFromJson(const std::string& json)
{
  const auto value = ndnsf::di::nativeParseJson(json, 8);
  const std::set<std::string> allowed = {
    "schema", "modelRevision", "tokenizerDigest", "bosPolicy", "eosTokenIds",
    "logitsAbsoluteTolerance", "stateAbsoluteTolerance", "requiredStateSlices",
    "maxRounds", "seed"};
  if (!value.is_object() || value.size() != allowed.size())
    require(false, "manifest has an unexpected shape");
  for (const auto& item : value.items()) {
    if (allowed.count(item.key()) == 0)
      require(false, "manifest has an unexpected field '" + item.key() + "'");
  }
  const auto stringField = [&value](const char* key) {
    const auto found = value.find(key);
    require(found != value.end() && found->is_string(),
            std::string("field '") + key + "' is missing or not a string");
    return found->get<std::string>();
  };
  DeepSeekV41OracleManifest manifest;
  manifest.schema = stringField("schema");
  manifest.modelRevision = stringField("modelRevision");
  manifest.tokenizerDigest = stringField("tokenizerDigest");
  manifest.bosPolicy = stringField("bosPolicy");
  const auto eos = value.find("eosTokenIds");
  require(eos != value.end() && eos->is_array(), "eosTokenIds is not an array");
  for (const auto& token : *eos) {
    require(token.is_number_integer() && token.get<std::int64_t>() >= 0,
            "eosTokenIds has a non-token entry");
    manifest.eosTokenIds.push_back(token.get<std::int64_t>());
  }
  const auto slices = value.find("requiredStateSlices");
  require(slices != value.end() && slices->is_array(),
          "requiredStateSlices is not an array");
  for (const auto& slice : *slices) {
    require(slice.is_string() && !slice.get<std::string>().empty(),
            "requiredStateSlices has an invalid entry");
    manifest.requiredStateSlices.push_back(slice.get<std::string>());
  }
  const auto tolerance = [&value](const char* key) {
    const auto found = value.find(key);
    require(found != value.end() && found->is_number(),
            std::string("field '") + key + "' is missing or not a number");
    return found->get<float>();
  };
  manifest.logitsAbsoluteTolerance = tolerance("logitsAbsoluteTolerance");
  manifest.stateAbsoluteTolerance = tolerance("stateAbsoluteTolerance");
  const auto rounds = value.find("maxRounds");
  require(rounds != value.end() && rounds->is_number_unsigned(),
          "maxRounds is not unsigned");
  manifest.maxRounds = rounds->get<std::uint64_t>();
  const auto seed = value.find("seed");
  require(seed != value.end() && seed->is_number_unsigned(), "seed is not unsigned");
  manifest.seed = seed->get<std::uint64_t>();
  manifest.validate();
  return manifest;
}

std::string
nativeMatchOracleCandidate(const DeepSeekV41OracleManifest& manifest,
                           const DeepSeekV41OracleCandidateIdentity& candidate)
{
  manifest.validate();
  if (candidate.modelRevision != manifest.modelRevision)
    return "ORACLE_MODEL_REVISION_MISMATCH";
  if (candidate.tokenizerDigest != manifest.tokenizerDigest)
    return "ORACLE_TOKENIZER_DIGEST_MISMATCH";
  return {};
}

} // namespace ndnsf::di::deepseek
