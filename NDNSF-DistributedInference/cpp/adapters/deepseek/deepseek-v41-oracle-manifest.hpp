#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_ORACLE_MANIFEST_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_ORACLE_MANIFEST_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** Frozen identity/tolerance manifest of the independent reference (T42).
 *
 * The manifest freezes the model revision, tokenizer identity, BOS policy, EOS
 * tokens, tolerances, required state slices, round count and seed before any
 * full-model run; a candidate whose identity differs must never be compared
 * against it.
 */
struct DeepSeekV41OracleManifest
{
  std::string schema = "ndnsf-di-deepseek-v41-oracle-v1";
  std::string modelRevision;
  /** sha256 of the tokenizer files used to encode the prompt. */
  std::string tokenizerDigest;
  /** `add_bos` or `none`. */
  std::string bosPolicy;
  std::vector<std::int64_t> eosTokenIds;
  float logitsAbsoluteTolerance = 1e-3f;
  float stateAbsoluteTolerance = 1e-4f;
  /** Required state slices reported per round (for example compress_kv). */
  std::vector<std::string> requiredStateSlices;
  std::uint64_t maxRounds = 0;
  std::uint64_t seed = 0;

  void validate() const;
};

/** Canonical JSON of the manifest (strict decode). */
std::string
nativeOracleManifestJson(const DeepSeekV41OracleManifest& manifest);

DeepSeekV41OracleManifest
nativeOracleManifestFromJson(const std::string& json);

/** Candidate identity to compare against the frozen manifest. */
struct DeepSeekV41OracleCandidateIdentity
{
  std::string modelRevision;
  std::string tokenizerDigest;
};

/** Empty string when the candidate identity matches; otherwise a stable code. */
std::string
nativeMatchOracleCandidate(const DeepSeekV41OracleManifest& manifest,
                           const DeepSeekV41OracleCandidateIdentity& candidate);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_ORACLE_MANIFEST_HPP
