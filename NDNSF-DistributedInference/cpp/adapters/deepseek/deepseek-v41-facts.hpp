#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_FACTS_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_FACTS_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** How one DeepSeek-V4.1 layer builds attention over the compressed history.
 *
 * The official schedule uses plain sliding-window layers, CSA2 full-attention
 * owners that create a new compression group, layers that reuse the group's
 * compressed KV/index K, and re-index layers that recompute the current step's
 * top-k from that group.  A layer's mode is a model fact; the splitter never
 * infers it from graph shape.
 */
enum class DeepSeekV41AttentionMode
{
  SWA,
  FULL,
  REUSE,
  REINDEX,
};

/** Compression group a CSA2 layer belongs to. */
enum class DeepSeekV41CompressionMode
{
  NONE,
  RATIO_1,
  RATIO_2,
};

/** Physical validity rule of one declared persistent state slot. */
enum class DeepSeekV41ValidRegionKind
{
  /** Independent sliding-window ring; `capacity` is the physical slot count. */
  WINDOW,
  /** Compressed-history buffer; `ratio` selects the compression group. */
  COMPRESSED_GROUP,
  /** Explicit length/cursor counter; `capacity` is its exclusive bound. */
  COUNT,
  /** Verified normalized Engram ID prefix tail; `capacity` is the n-gram bound. */
  PREFIX_TAIL,
};

const char*
toString(DeepSeekV41AttentionMode mode) noexcept;
const char*
toString(DeepSeekV41CompressionMode mode) noexcept;
const char*
toString(DeepSeekV41ValidRegionKind kind) noexcept;
/** Compression group size of a declared mode; zero for `NONE`. */
std::uint64_t
compressionRatio(DeepSeekV41CompressionMode mode) noexcept;

/** Declared epoch-zero value of one persistent state slot.
 *
 * The first epoch has no predecessor state, so the runner has to construct it.
 * `ZEROS` is the ordinary all-zero initialization.  `VALUE` broadcasts one
 * integer into every element of an integral slot (the toy model's Engram pad
 * tail); `NEG_INF` fills a floating slot with negative infinity (compressed
 * score buffers).  These declarations are model facts: they belong to the
 * frozen export, not to a runner default or a caller preference.
 */
enum class DeepSeekV41StateInitKind
{
  ZEROS,
  VALUE,
  NEG_INF,
};

/** One expected persistent state slot of a layer.
 *
 * `name`, `dtype` and `shape` must match the sealed source export; the valid
 * region describes which part of the fixed-capacity tensor is live.  The
 * candidate carries the same tuple, so a state swap or silently changed shape
 * cannot survive candidate validation.  `init` is the declared epoch-zero
 * value; an omitted declaration means `ZEROS`.
 */
struct DeepSeekV41StateSlot
{
  std::string name;
  std::string dtype;
  std::vector<std::int64_t> shape;
  DeepSeekV41ValidRegionKind validRegion = DeepSeekV41ValidRegionKind::COUNT;
  std::uint64_t capacity = 0;
  std::uint64_t ratio = 0;
  DeepSeekV41StateInitKind initKind = DeepSeekV41StateInitKind::ZEROS;
  std::int64_t initValue = 0;
};

/** Model facts of one decoder layer, including its source graph node ownership.
 *
 * Producers are named layers, never inferred from ordering: a `REUSE` layer
 * names the `FULL` owner of its compression group, and a candidate-mask
 * consumer names the layer that produced the mask.  This is what lets the
 * splitter reject a cut that would separate a consumer from its producer.
 */
struct DeepSeekV41LayerFacts
{
  std::uint64_t index = 0;
  DeepSeekV41AttentionMode attention = DeepSeekV41AttentionMode::SWA;
  DeepSeekV41CompressionMode compression = DeepSeekV41CompressionMode::NONE;
  bool engram = false;
  std::vector<std::string> nodes;
  std::optional<std::uint64_t> kvProducer;
  std::optional<std::uint64_t> indexKProducer;
  std::optional<std::uint64_t> candidateMaskProducer;
  bool indexSource = false;
  bool candidateSource = false;
  bool candidateConsumer = false;
  std::vector<DeepSeekV41StateSlot> stateSlots;
};

/** Engram layout facts: producer layers and the normalizer/hash layout identity. */
struct DeepSeekV41EngramFacts
{
  std::vector<std::uint64_t> layers;
  std::string layout;
};

/** Frozen generation contract of one DeepSeek-V4.1 model revision.
 *
 * DeepSeek-V4.1 keeps the position/cursor arithmetic inside the frozen graph
 * and the stop/vocabulary convention is a model fact, not a request preference.
 * Sealing these values with the model facts is what lets request-time admission
 * reject a caller-supplied substitute (for example a different EOS id that would
 * terminate generation early) and bound the request's non-model input bytes by
 * the model's own context limit.
 */
struct DeepSeekV41GenerationFacts
{
  /** Exact graph input tensor that carries the next-epoch token ids. */
  std::string tokenInputName;
  /** Exclusive upper bound of a valid token id. */
  std::uint64_t vocabularySize = 0;
  /** Frozen stop tokens, sorted and unique. */
  std::vector<std::int64_t> eosTokenIds;
  /** Sealed position/cursor convention; empty means the frozen graph owns it. */
  std::string positionInputPolicy;
  /** Maximum context (prefill plus generated) the frozen graph can advance. */
  std::uint64_t maxContextTokens = 0;
  /** Optional digest of the external decoder paired with the frozen token vocabulary. */
  std::string tokenizerDigest;
};


/** True model axis a parallel candidate may shard or replicate. */
enum class DeepSeekV41ShardAxisKind
{
  QUERY_HEADS,
  KV_HEADS,
  INDEX_HEADS,
  HIDDEN,
  INTERMEDIATE,
  EXPERTS,
  OUTPUT_GROUPS,
};

const char*
toString(DeepSeekV41ShardAxisKind kind) noexcept;

/** One shardable/replicated model axis declared by the frozen source. */
struct DeepSeekV41ShardableAxis
{
  /** Stable axis name used by the sealed candidate (e.g. "query_heads"). */
  std::string name;
  DeepSeekV41ShardAxisKind kind = DeepSeekV41ShardAxisKind::HIDDEN;
  /** True model extent; a legal degree must divide it for a sharded axis. */
  std::uint64_t extent = 0;
  /** Per-rank slice must be a multiple of this (quantization/group alignment). */
  std::uint64_t blockMultiple = 1;
  /** Weights on this axis are replicated per rank instead of sharded. */
  bool replicable = false;
  /** Persistent state ownership follows this axis for sharded candidates. */
  bool stateOwner = false;
};

/** Expert-parallel facts of the routed MoE block. */
struct DeepSeekV41ExpertParallelFacts
{
  std::uint64_t count = 0;
  std::uint64_t topK = 0;
  /** Per-rank expert slice must be a multiple of this. */
  std::uint64_t shardMultiple = 1;
};

/** Parallelism facts a candidate may rely on (facts v2 only). */
struct DeepSeekV41ParallelFacts
{
  std::vector<DeepSeekV41ShardableAxis> shardableAxes;
  DeepSeekV41ExpertParallelFacts expertParallel;
  /** Quantization block multiple of the frozen weights. */
  std::uint64_t blockMultiple = 0;
  /** Degrees the geometry may use; each must satisfy every axis constraint. */
  std::vector<std::uint64_t> legalDegrees;
  /** Engram placement mode declared by the frozen source (C13). */
  std::string engramMode;
};


/** One cross-cut live state carried from a producer layer to later consumers.
 *
 * `compress_kv` and `index_k` are produced by a FULL-attention owner and read by
 * every REUSE/REINDEX layer of its compression group; `candidate_mask` is
 * produced by a layer with `candidateSource` and consumed by layers naming it.
 * The declaration is the exact consumer closure: a cut may not separate a
 * producer from an undeclared consumer.
 */
enum class DeepSeekV41CarriedTensorKind
{
  COMPRESS_KV,
  INDEX_K,
  TOPK_IDX,
  CANDIDATE_MASK,
  COUNTERS,
};

const char*
toString(DeepSeekV41CarriedTensorKind kind) noexcept;

struct DeepSeekV41CarriedTensorFacts
{
  static constexpr std::int64_t TOKEN_SEQUENCE_DIMENSION = -1;

  DeepSeekV41CarriedTensorKind kind = DeepSeekV41CarriedTensorKind::COMPRESS_KV;
  std::uint64_t producerLayer = 0;
  /** Strictly increasing layer indexes that read the producer's state. */
  std::vector<std::uint64_t> consumers;
  /** Frozen tensor dtype of the carried state (for example bfloat16/int32/bool). */
  std::string dtype;
  std::vector<std::int64_t> shape;
  /** Validity rule; compressed tensors use COMPRESSED_GROUP with the frozen ratio. */
  DeepSeekV41ValidRegionKind validRegion = DeepSeekV41ValidRegionKind::COMPRESSED_GROUP;
  std::uint64_t capacity = 0;
  std::uint64_t ratio = 0;
  /** Producer state-slot names that bound the valid region (for example compress_len). */
  std::vector<std::string> counters;
  /** Explicit source graph tensor for an epoch handoff, independent of persistent state. */
  std::string liveTensor;
};
/** Versioned `DEEPSEEK_V41` model facts section of the catalog.
 *
 * The section is bound to the catalog's `native-canonical` identity.  Every
 * other member of this type is read from the authenticated section; absent or
 * contradictory facts are rejected instead of being defaulted, because a
 * silently completed state table would change what a role may execute.
 */
struct DeepSeekV41Facts
{
  static constexpr const char* SCHEMA = "ndnsf-di-deepseek-v41-facts-v1";
  /** Multi-rank facts schema; adds the `parallel` section. */
  static constexpr const char* SCHEMA_V2 = "ndnsf-di-deepseek-v41-facts-v2";

  std::string schema;
  std::string adapterId;
  std::string modelName;
  std::string revision;
  std::uint64_t layerCount = 0;
  std::uint64_t hiddenSize = 0;
  DeepSeekV41EngramFacts engram;
  DeepSeekV41GenerationFacts generation;
  std::uint64_t nonModelInputMaxBytes = 0;
  std::uint64_t nonModelInputMaxTensors = 0;
  std::vector<DeepSeekV41LayerFacts> layers;
  /** Whole-layer cut points admitted for pipeline candidates; strictly increasing. */
  std::vector<std::uint64_t> legalWholeLayerCuts;
  /** Present only for facts v2; absent means degree=1 only. */
  std::optional<DeepSeekV41ParallelFacts> parallel;
  /** Cross-cut live state declarations; empty keeps the closed-cut behavior. */
  std::vector<DeepSeekV41CarriedTensorFacts> carriedState;

  /** Validate the declared degrees against every shardable axis and block rule. */
  void validateParallel() const;
  /** Validate the carried-state declarations against the layer producer fields. */
  void validateCarriedState() const;
  void validate() const;
  const DeepSeekV41LayerFacts& layerAt(std::uint64_t index) const;
  /** Describe the producers a cut would separate; empty when the cut is dependency-safe. */
  std::string dependencyConflict(std::uint64_t cut) const;
  /** Cut points that the declared producers make dependency-safe.
   *
   * A cut is safe when no layer at or after it names a producer before it, and
   * it starts a new dependency horizon (`FULL` owner) or the terminal pure-SWA
   * run.  The declared `legalWholeLayerCuts` must be a subset; a catalog that
   * admits a cut outside this set contradicts its own layer facts.
   */
  std::vector<std::uint64_t> derivedLegalWholeLayerCuts() const;

  std::string canonicalJson() const;
  std::string digest() const;
  /** Decode and strictly validate the versioned facts section. */
  static DeepSeekV41Facts fromJson(const std::string& json);
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_FACTS_HPP
