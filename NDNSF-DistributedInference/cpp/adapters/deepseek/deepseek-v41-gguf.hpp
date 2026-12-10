#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_HPP

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {
struct NativeSelectionRoleV3;
}

namespace ndnsf::di::deepseek {

/** GGML tensor types used by the frozen DeepSeek V4.1 IQ2_XXS artifact.
 *
 * The enum keeps the official numeric ids; the parser rejects an id it does
 * not know instead of inventing a block layout.  Only types with a maintained
 * element/block mapping may enter a material index.
 */
enum class GgufTensorType : std::uint32_t
{
  F32 = 0,
  F16 = 1,
  Q4_0 = 2,
  Q4_1 = 3,
  Q5_0 = 6,
  Q5_1 = 7,
  Q8_0 = 8,
  Q8_1 = 9,
  Q2_K = 10,
  Q3_K = 11,
  Q4_K = 12,
  Q5_K = 13,
  Q6_K = 14,
  Q8_K = 15,
  IQ2_XXS = 16,
  IQ2_XS = 17,
  IQ3_XXS = 18,
  IQ1_S = 19,
  IQ4_NL = 20,
  IQ3_S = 21,
  IQ2_S = 22,
  IQ4_XS = 23,
  I8 = 24,
  I16 = 25,
  I32 = 26,
  I64 = 27,
  F64 = 28,
  IQ1_M = 29,
  BF16 = 30,
  TQ1_0 = 34,
  TQ2_0 = 35,
  MXFP4 = 39,
  NVFP4 = 40,
  Q1_0 = 41,
};

/** One tensor entry from a GGUF shard header.
 *
 * `relativeOffset` is the offset stored in the shard (relative to the tensor
 * data section); `absoluteOffset` is validated against the actual file.
 * `dataBytes` is derived from the declared type and shape, not copied from the
 * file, so a truncated or misaligned tensor cannot be admitted.
 */
struct GgufTensorInfo
{
  std::string name;
  GgufTensorType type = GgufTensorType::F32;
  std::vector<std::uint64_t> shape;
  std::uint64_t relativeOffset = 0;
  std::uint64_t absoluteOffset = 0;
  std::uint64_t dataBytes = 0;
};

/** Validated metadata subset plus the complete tensor inventory of one shard.
 *
 * Metadata arrays are deliberately not materialized: their count is recorded
 * as `<array>` so a tokenizer array cannot consume the preparation budget.
 * Scalar values are kept as canonical strings for the material manifest.
 */
struct GgufShardIndex
{
  std::string path;
  std::uint32_t version = 0;
  std::uint64_t fileSize = 0;
  std::uint64_t dataOffset = 0;
  std::uint64_t alignment = 32;
  std::uint64_t metadataCount = 0;
  std::map<std::string, std::string> metadata;
  std::vector<GgufTensorInfo> tensors;
  // Populated only by material-index verification. One digest per 1 MiB file block.
  std::vector<std::string> blockDigests;
};

/** Read and validate one GGUF v3 shard header without mapping its payload.
 *
 * Throws `std::runtime_error` with stable GGUF_* codes on malformed input:
 * bad magic/version, duplicate names, unsupported tensor type, overflow,
 * misaligned/out-of-bounds tensor data, or truncated metadata/strings.
 */
GgufShardIndex
nativeReadGgufShardIndex(const std::filesystem::path& path, std::uint64_t maxIndexBytes = 0);

/** MoE geometry read from the frozen GGUF metadata. */
struct GgufMoeGeometry
{
  std::uint64_t blockCount = 0;
  std::uint64_t expertCount = 0;
  std::uint64_t topK = 0;
  std::uint64_t sharedExpertCount = 0;
  std::uint64_t hiddenSize = 0;
  std::uint64_t expertIntermediateSize = 0;
};

/** One contiguous expert range assigned to a rank for a given EP degree. */
struct GgufExpertRange
{
  std::uint64_t begin = 0;
  std::uint64_t end = 0;
};

/** Extract and validate the DeepSeek MoE geometry from GGUF scalar metadata. */
GgufMoeGeometry
nativeGgufMoeGeometry(const GgufShardIndex& index);

/** Split the routed-expert space evenly across `degree` ranks. */
std::vector<GgufExpertRange>
nativeGgufExpertRanges(const GgufMoeGeometry& geometry, std::uint64_t degree);

/** Material role family of one tensor, used only for inventory grouping. */
enum class GgufTensorRoleKind
{
  FIXED,
  LAYER_DENSE,
  ROUTED_EXPERT,
  SHARED_EXPERT,
  ENGRAM,
  UNCLASSIFIED,
};

/** One inventory grouping derived from GGUF tensor names.
 *
 * The classifier is deliberately a naming inventory, not a model-fact oracle:
 * a later T50 step must compare the resulting role set with the frozen shard
 * inventory instead of treating this grouping as an execution decision.
 */
struct GgufTensorRole
{
  std::string role;
  GgufTensorRoleKind kind = GgufTensorRoleKind::UNCLASSIFIED;
  std::uint64_t layer = 0;
  std::vector<std::string> tensorNames;
  std::uint64_t bytes = 0;
};

/** Group one validated shard's tensors by their published GGUF names. */
std::vector<GgufTensorRole>
nativeClassifyGgufTensors(const GgufShardIndex& index);

/** Page-cache policy for a complete-shard integrity read.
 *
 * Drop-behind asks the kernel to discard pages brought in by the integrity
 * read, reducing pressure on the Provider's working set.
 */
enum class GgufIntegrityReadMode
{
  BUFFERED,
  DROP_BEHIND,
};

/** SHA-256 of the complete shard bytes, formatted as `sha256:<hex>`. */
std::string
nativeGgufShardSha256(const std::filesystem::path& path);

std::string
nativeGgufShardSha256(const std::filesystem::path& path, std::uint64_t expectedSize,
                      const std::function<void()>& requireActive);

std::string
nativeGgufShardSha256(const std::filesystem::path& path, std::uint64_t expectedSize,
                      const std::function<void()>& requireActive,
                      GgufIntegrityReadMode readMode);

/** Sealed, canonical material-index JSON for a set of GGUF shards.
 *
 * Shards are sorted by path and each entry contains its byte digest, validated
 * header fields, scalar metadata and tensor inventory.  This is an inventory
 * primitive for T50; role/expert closure and deployment sealing are separate
 * steps.  Throws GGUF_* codes on any invalid shard or duplicate path.
 */
std::string
nativeGgufMaterialIndexJson(const std::vector<std::filesystem::path>& shards);

/** Build and validate the cross-shard role material inventory.
 *
 * Verifies the frozen DeepSeek metadata (`block_count`) and that every declared
 * decoder layer has dense, routed-expert and shared-expert tensors, plus the
 * fixed embedding/output/final-norm/Engram material.  The output is a canonical
 * role descriptor for T50 preparation; it does not execute a role.
 */
std::string
nativeGgufRoleMaterialIndexJson(const std::vector<std::filesystem::path>& shards);

/** Reopen and fully revalidate a sealed material-index file.
 *
 * Parses the canonical index, rereads every referenced shard from disk, and
 * requires the regenerated inventory to be byte-equivalent (ignoring JSON
 * formatting).  This is the fresh-process/reopen and tamper-detection boundary
 * for T50 preparation.
 */
std::vector<GgufShardIndex>
nativeReadGgufMaterialIndexFile(const std::filesystem::path& indexFile);

/** Reopen a v2 material index under a deployment-pinned digest.
 * The index and shard headers are verified here. Payload blocks are verified
 * against the pinned index when a consumer reads them.
 */
std::vector<GgufShardIndex>
nativeOpenPinnedGgufMaterialIndexFile(const std::filesystem::path& indexFile,
                                     const std::string& expectedDigest);

/** Derive the role inventory and bind it to the revalidated material index. */
std::string
nativeGgufRoleMaterialsFromIndex(const std::filesystem::path& indexFile);

/** Derive roles from an independently pinned v2 index without reading shard payloads. */
std::string
nativeGgufRoleMaterialsFromIndex(const std::filesystem::path& indexFile,
                                const std::string& expectedDigest);

/** Reject role inventories that differ from the revalidated material index. */
void
nativeVerifyGgufRoleMaterialIndexFile(const std::filesystem::path& indexFile,
                                    const std::filesystem::path& roleFile);

/** Admit the pinned index pair against a node-local copy of its shards.
 * Keep the material identity independent of staging. Returned indexes use the
 * actual local paths and verify each payload block on read.
 */
std::vector<GgufShardIndex>
nativeOpenPinnedGgufRoleMaterialIndexFile(const std::filesystem::path& indexFile,
                                        const std::filesystem::path& roleFile,
                                        const std::string& expectedDigest,
                                        const std::filesystem::path& shardDirectory);

/** Reopen only the shards of the named material roles in the sealed inventory.
 * The complete inventory is authenticated. Returned indexes expose only the selected
 * tensors, even when a shard also contains tensors belonging to other roles.
 * An empty role list verifies and returns the full staged inventory.
 */
std::vector<GgufShardIndex>
nativeOpenPinnedGgufRoleMaterialIndexFile(const std::filesystem::path& indexFile,
                                        const std::filesystem::path& roleFile,
                                        const std::string& expectedDigest,
                                        const std::filesystem::path& shardDirectory,
                                        const std::vector<std::string>& materialRoles);

struct GgufPipelineRoleMaterial
{
  std::string artifactDigest;
  std::vector<std::string> materialRoles;
  std::vector<std::string> shardBasenames;
  std::string metadataShardBasename;
  std::uint64_t sourceBytes = 0;
};

/** Attention state dependencies of a single layer in the pinned text graph. */
struct GgufPipelineLayer
{
  std::uint32_t compressRatio = 0;
  std::optional<std::uint32_t> kvSource;
  std::optional<std::uint32_t> indexSource;
  std::optional<std::uint32_t> candidateSource;
};

/** Router policy read from the authenticated text graph's GGUF header. */
struct GgufMoeRouting
{
  std::uint32_t expertCount = 0;
  std::uint32_t topK = 0;
  std::uint32_t intermediateSize = 0;
  std::uint32_t sharedExpertCount = 0;
  std::uint32_t gatingFunction = 0;
  std::uint32_t groupCount = 0;
  std::uint32_t usedGroupCount = 0;
  std::optional<float> weightScale;
  std::optional<bool> normalizeWeights;
};

struct GgufWindowAttentionFacts
{
  std::uint32_t heads = 0;
  std::uint32_t kvHeads = 0;
  std::uint32_t keyWidth = 0;
  std::uint32_t valueWidth = 0;
  std::uint32_t queryRank = 0;
  std::uint32_t outputGroups = 0;
  std::uint32_t outputRank = 0;
  std::uint32_t window = 0;
  std::uint32_t rotaryWidth = 0;
  float rotaryBase = 0;
};

struct GgufCompressedAttentionFacts
{
  std::uint32_t indexHeads = 0;
  std::uint32_t indexWidth = 0;
  std::uint32_t indexTopK = 0;
  std::optional<std::uint32_t> candidateLayer;
  std::uint32_t candidateBlockSize = 0;
  std::uint32_t candidateTopK = 0;
  std::uint32_t originalContextTokens = 0;
  std::string rotaryScaling;
  float rotaryBase = 0;
  float rotaryFactor = 0;
  float yarnBetaFast = 0;
  float yarnBetaSlow = 0;
};

struct GgufPipelineGraph
{
  std::uint32_t hiddenSize = 0;
  std::uint32_t hiddenStreams = 0;
  std::uint32_t maxContextTokens = 0;
  std::optional<std::uint32_t> eosTokenId;
  std::vector<GgufPipelineLayer> layers;
  std::vector<float> routedExpertClamps;
  std::vector<float> sharedExpertClamps;
  GgufMoeRouting moeRouting;
  GgufWindowAttentionFacts windowAttention;
  GgufCompressedAttentionFacts compressedAttention;
  float rmsEpsilon = 0;
  float hyperConnectionEpsilon = 0;
  std::uint32_t sinkhornIterations = 0;
  std::vector<std::uint32_t> engramLayers;

  /** Reject a half-open stage with attention state owned by an earlier stage. */
  void
  requireClosedRange(std::uint64_t begin, std::uint64_t end) const;
};

/** Authenticate and read the text graph from only the staged metadata shard. */
GgufPipelineGraph
nativeReadPinnedGgufPipelineGraph(const std::filesystem::path& indexFile,
                                 const std::string& expectedDigest,
                                 const std::filesystem::path& shardDirectory);

class GgufResidentSlot;

/** Stable identity of one verified local file.
 *
 * The path plus device/inode/size/ctime runtime tuple identifies the exact
 * directory entry that was verified. Content identity alone is insufficient:
 * replacing a hard link or modifying a shard must invalidate an idle child.
 */
struct GgufFileIdentity
{
  std::string path;
  std::uint64_t device = 0;
  std::uint64_t inode = 0;
  std::uint64_t size = 0;
  std::uint64_t ctimeNs = 0;

  bool
  operator==(const GgufFileIdentity& other) const noexcept
  {
    return path == other.path && device == other.device && inode == other.inode &&
      size == other.size && ctimeNs == other.ctimeNs;
  }

  bool
  operator!=(const GgufFileIdentity& other) const noexcept
  {
    return !(*this == other);
  }
};

/** Capture the current identity of an existing regular non-symlink file. */
GgufFileIdentity
nativeGgufFileIdentity(const std::filesystem::path& path);

/** Immutable local material held for the lifetime of an admitted runner. */
struct GgufPipelineMaterials
{
  struct StrataExecution
  {
    std::vector<std::string> arguments;
    std::uint32_t contextTokens = 0;
    std::uint32_t vocabularySize = 0;
    std::uint32_t maxNewTokens = 0;
    std::int64_t eosTokenId = -1;
    /** Verified decoder layer count, used by the v1 range protocol. */
    std::uint32_t totalLayers = 0;
    /** qwen4exp four-stream boundary widths derived from the model once. */
    std::uint32_t prefillWidth = 0;
    std::uint32_t verifyWidth = 0;
  };

  std::shared_ptr<const NativeSelectionRoleV3> contract;
  std::vector<GgufShardIndex> shards;
  /** Exact identities observed around this request's payload verification. */
  std::vector<GgufFileIdentity> shardIdentities;
  /** Provider-owned resident child slot for an opt-in folder role. */
  std::shared_ptr<GgufResidentSlot> residentSlot;
  /** Present only for a whole-role request admitted to the Strata backend. */
  std::optional<StrataExecution> strata;
};

/** Read the authenticated graph for an admitted stage's local material. */
GgufPipelineGraph
nativeReadGgufPipelineGraph(const GgufPipelineMaterials& materials);

/** Derive the material closure for a single-rank text pipeline stage. The pinned
 * inventory is enough to prepare the role and plan staging without opening shards.
 * The returned digest supplies the Selection role's artifactDigest.
 */
GgufPipelineRoleMaterial
nativePlanGgufPipelineRoleMaterial(const std::filesystem::path& indexFile,
                                 const std::filesystem::path& roleFile,
                                 const std::string& expectedDigest,
                                 const NativeSelectionRoleV3& role);

/** Open the stage materials after the caller admits the Selection. Recompute
 * its artifact identity against the deployment pin before accessing local shards.
 */
std::vector<GgufShardIndex>
nativeOpenGgufPipelineRoleMaterial(const std::filesystem::path& indexFile,
                                 const std::filesystem::path& roleFile,
                                 const std::string& expectedDigest,
                                 const std::filesystem::path& shardDirectory,
                                 const NativeSelectionRoleV3& role);

/** Copy the sealed role's physical shards to a fresh destination directory.
 * All source blocks are authenticated before writing and the directory is
 * published atomically after reopening it with the Provider's admission path.
 */
void
nativeStageGgufPipelineRoleMaterial(const std::filesystem::path& indexFile,
                                  const std::filesystem::path& roleFile,
                                  const std::string& expectedDigest,
                                  const std::filesystem::path& sourceDirectory,
                                  const std::filesystem::path& destination,
                                  const NativeSelectionRoleV3& role,
                                  std::uint64_t diskReserveBytes,
                                  const std::function<void()>& requireActive);

/** One routed expert's byte interval inside a stacked expert tensor.
 *
 * GGUF stores routed experts as an extra last dimension (for example
 * `[2304, 5120, 384]` for the 1017 experts).  This primitive maps an expert id
 * to the exact shard interval used by the future T51 expert supply path; it does
 * not decode or execute the expert.
 */
struct GgufRoutedExpertSlice
{
  std::string tensorName;
  std::uint64_t expertId = 0;
  std::uint64_t expertCount = 0;
  std::uint64_t absoluteOffset = 0;
  std::uint64_t bytes = 0;
};

/** Resolve one expert's slice in a tensor whose final dimension is the expert
 *  count.  Fails unless the tensor name contains `_exps`/`.experts.`, the final
 *  dimension is non-zero, and the tensor bytes divide evenly across experts. */
GgufRoutedExpertSlice
nativeGgufRoutedExpertSlice(const GgufShardIndex& index,
                            const std::string& tensorName,
                            std::uint64_t expertId);

/** Read a bounded byte range inside one named tensor.
 *
 * The range is relative to the tensor start and must remain within its declared
 * `dataBytes`.  This is the read primitive for later selected-expert staging and
 * block verification; the parser itself never interprets the quantized payload.
 */
std::vector<std::uint8_t>
nativeReadGgufTensorRange(const std::filesystem::path& path,
                          const GgufShardIndex& index,
                          const std::string& tensorName,
                          std::uint64_t relativeOffset,
                          std::uint64_t length);

inline constexpr char GGUF_ENGRAM_TABLE[] = "per_layer_token_embd.weight";
inline constexpr char GGUF_ENGRAM_TOKEN_MAP[] = "deepseek41.engram.token_map";

/** Authenticated Engram index for text inference. The caller owns the
 * sequence state and supplies the contiguous tail from the preceding epoch.
 */
class GgufEngramIndex
{
public:
  std::uint32_t rowWidth() const noexcept { return m_rowWidth; }
  std::uint32_t requiredTableRows() const noexcept { return m_requiredTableRows; }
  std::uint32_t historyLength() const noexcept { return m_ngramSize - 1; }
  std::uint64_t rowsPerToken() const noexcept
  { return std::uint64_t(historyLength()) * m_headsPerOrder; }
  const std::vector<std::uint32_t>& layers() const noexcept { return m_layers; }

  /** Emit rows in token, n-gram order, then head order. History is oldest first. */
  std::vector<std::uint32_t>
  rowIds(std::uint32_t layer, const std::vector<std::uint32_t>& tokens,
         const std::vector<std::uint32_t>& history = {}) const;

private:
  friend GgufEngramIndex nativeReadGgufEngramIndex(const GgufShardIndex& index);
  GgufEngramIndex() = default;

  struct Bucket
  {
    std::uint32_t offset;
    std::uint32_t size;
  };

  std::uint32_t m_rowWidth = 0;
  std::uint32_t m_requiredTableRows = 0;
  std::uint32_t m_ngramSize = 0;
  std::uint32_t m_headsPerOrder = 0;
  std::uint32_t m_pad = 0;
  std::vector<std::uint32_t> m_layers;
  std::vector<std::uint64_t> m_multipliers;
  std::vector<Bucket> m_buckets;
  std::vector<std::int32_t> m_tokenMap;
};

/** Parse the relevant arrays from block-verified GGUF header bytes. */
GgufEngramIndex
nativeReadGgufEngramIndex(const GgufShardIndex& index);

/** Gather verified IQ4_NL rows in caller order into a contiguous float32 buffer.
 * The index must carry the sealed shard's block digests. maxOutputBytes bounds
 * the decoded output, and requireActive may throw between rows to cancel the read.
 */
std::vector<float>
nativeReadGgufEngramRows(const GgufShardIndex& index,
                        const std::vector<std::uint32_t>& rows,
                        std::uint64_t maxOutputBytes,
                        const std::function<void()>& requireActive = {});

/** Official type name for diagnostics and material manifests. */
const char*
nativeGgufTensorTypeName(GgufTensorType type) noexcept;

/** Elements per block (1 for scalar types) for a supported tensor type. */
std::uint64_t
nativeGgufTypeBlockElements(GgufTensorType type);

/** Bytes per block (element size for scalar types) for a supported type. */
std::uint64_t
nativeGgufTypeBlockBytes(GgufTensorType type);

/** Exact byte length of a tensor with the given shape; throws on overflow or
 *  a shape that is not a whole number of quantized blocks. */
std::uint64_t
nativeGgufTensorBytes(GgufTensorType type, const std::vector<std::uint64_t>& shape);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_HPP
