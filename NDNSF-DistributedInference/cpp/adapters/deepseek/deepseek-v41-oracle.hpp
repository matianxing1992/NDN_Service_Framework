#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_ORACLE_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_ORACLE_HPP

#include <cstdint>
#include <map>
#include <map>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** One generated round of the independent frozen reference. */
struct DeepSeekV41OracleRound
{
  /** Emitted token ids of this round, in generation order. */
  std::vector<std::int64_t> tokens;
  /** Full logits vector of the round (same vocabulary order as the reference). */
  std::vector<float> logits;
  /** Required internal state slices (for example carried tensors or state slots). */
  std::map<std::string, std::vector<float>> states;
};

/** Typed identity of one compared state slice (C14/T42). */
struct DeepSeekV41OracleStateIdentity
{
  std::string role;
  std::uint64_t rank = 0;
  std::uint64_t epoch = 0;
  std::string dtype;
  std::vector<std::int64_t> shape;

  void validate() const;
};

/** Tolerance/coverage policy of one comparison. */
struct DeepSeekV41OraclePolicy
{
  bool tokensExact = true;
  float logitsAbsoluteTolerance = 1e-3f;
  float stateAbsoluteTolerance = 1e-4f;
  /** Every state key the reference declares must also exist in the candidate. */
  bool requireStateCoverage = true;
  /** State slices the frozen manifest requires in both sides, every round. */
  std::vector<std::string> requiredStateSlices;
  /** When non-zero, the reference must carry exactly this many rounds. */
  std::uint64_t maxRounds = 0;
  /** Required state shape per slice name; the element count must match exactly
   *  on both sides, so a truncated vector cannot pass on equal lengths alone. */
  std::map<std::string, std::vector<std::int64_t>> requiredStateShapes;
  /** Declared reference/candidate shapes. When both exist for a slice their full
   *  dimensions must be equal, not merely their element count ([2,2] != [4]). */
  std::map<std::string, std::vector<std::int64_t>> referenceStateShapes;
  std::map<std::string, std::vector<std::int64_t>> candidateStateShapes;
  /** Full typed identity of each state slice (role/rank/epoch/dtype/shape); when
   *  both sides declare it for a slice the identities must match exactly. */
  std::map<std::string, DeepSeekV41OracleStateIdentity> referenceStateIdentities;
  std::map<std::string, DeepSeekV41OracleStateIdentity> candidateStateIdentities;
};

/** Typed capture v3: rounds plus a full identity per state slice. */
struct DeepSeekV41OracleTypedCapture
{
  std::vector<DeepSeekV41OracleRound> rounds;
  std::map<std::string, DeepSeekV41OracleStateIdentity> stateIdentities;
  /** Frozen model identity the capture was produced from (v3 optional fields). */
  std::string modelDigest;
  std::string sourceRevision;
};

/** Bind a typed capture to the frozen model manifest.
 *
 * A capture carrying modelDigest/sourceRevision must match the sealed manifest;
 * a capture without them is rejected here (the frozen identity must be
 * explicit), so a reference from another revision cannot be compared silently.
 */
DeepSeekV41OracleTypedCapture
nativeBindOracleCaptureToManifest(const std::string& json,
                                  const std::string& manifestModelDigest,
                                  const std::string& manifestSourceRevision);

DeepSeekV41OracleTypedCapture
nativeParseOracleCaptureV3(const std::string& json);

/** Result of comparing every required round; a comparison never stops at the
 *  final aggregate: the first mismatching round and reason are reported. */
struct DeepSeekV41OracleComparison
{
  bool matched = false;
  /** Zero-based index of the first mismatch; equals round count when matched. */
  std::uint64_t firstMismatchRound = 0;
  std::string reason;
};

/** Schema of one frozen multi-turn reference capture. */
inline constexpr char DEEPSEEK_V41_ORACLE_CAPTURE_SCHEMA[] =
  "ndnsf-di-deepseek-v41-oracle-capture-v1";
/** Typed capture: every state slice declares its shape (and therefore its
 *  element count) so the identity of the compared state is not lost. */
inline constexpr char DEEPSEEK_V41_ORACLE_CAPTURE_SCHEMA_V2[] =
  "ndnsf-di-deepseek-v41-oracle-capture-v2";
/** Full-identity capture: each state declares role/rank/epoch/dtype/shape. */
inline constexpr char DEEPSEEK_V41_ORACLE_CAPTURE_SCHEMA_V3[] =
  "ndnsf-di-deepseek-v41-oracle-capture-v3";

/** Parse and validate a frozen reference capture (T42).
 *
 * The capture is an array of rounds with `tokens`, `logits` and `states`; every
 * value must be finite, a round must carry at least one token and one logit, and
 * state slices must be non-empty. Unknown fields, missing data and oversized
 * vectors fail closed instead of producing an empty comparison.
 */
std::vector<DeepSeekV41OracleRound>
nativeParseOracleCapture(const std::string& json);

/** Typed capture parse: v2 requires a `stateShapes` object, every round state
 *  must be declared there and its element count must match the shape. */
std::vector<DeepSeekV41OracleRound>
nativeParseOracleCaptureV2(const std::string& json);

/** State shapes declared by one typed capture (v2 only). */
std::map<std::string, std::vector<std::int64_t>>
nativeOracleCaptureStateShapes(const std::string& json);

/** Compare the candidate rounds against the frozen reference rounds.
 *
 * Missing/extra rounds, token mismatch, logits outside the absolute tolerance,
 * missing or out-of-tolerance state slices and non-finite values all fail with
 * the first failing round. An empty reference or policy mismatch is rejected.
 */
DeepSeekV41OracleComparison
nativeCompareDeepSeekOracle(const std::vector<DeepSeekV41OracleRound>& reference,
                            const std::vector<DeepSeekV41OracleRound>& candidate,
                            const DeepSeekV41OraclePolicy& policy);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_ORACLE_HPP
