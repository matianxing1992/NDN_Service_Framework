#ifndef NDNSF_DISTRIBUTED_INFERENCE_TENSOR_BUNDLE_CODEC_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TENSOR_BUNDLE_CODEC_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/dataflow-types.hpp"

#include <ndn-cxx/util/span.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di {

class NativeWorkStatistics;

enum class TensorElementType : std::uint32_t
{
  Float32 = 1,
  Float16 = 2,
  Int64 = 3,
  Bool = 4,
  UInt8 = 5,
  Int32 = 6,
  INT8 = 7,
  BFLOAT16 = 8,
};

struct NamedTensor
{
  std::string name;
  TensorElementType elementType = TensorElementType::Float32;
  std::vector<std::int64_t> shape;
  std::vector<std::uint8_t> payload;
};

/** Metadata owns its storage; payload borrows unchanged host-readable storage. */
struct NamedTensorView
{
  std::string name;
  TensorElementType elementType = TensorElementType::Float32;
  std::vector<std::int64_t> shape;
  ndn::span<const std::uint8_t> payload;
};

/** Layout bytes known without allocating tensor data; not content authority. */
struct TensorBundleEncodingMember
{
  std::size_t nameBytes = 0;
  std::size_t rank = 0;
  std::uint64_t payloadBytes = 0;
};

/** Exact NDITB001 encoded size, including all framing, with codec limits. */
std::uint64_t
tensorBundleEncodedSize(const std::vector<TensorBundleEncodingMember>& members);

/**
 * Signed root manifest for one immutable request-scoped tensor object.
 *
 * The producer signature covers signingBytes(). The encoded manifest is then
 * carried in an identity-signed NDN Data packet. `manifestContractDigest` is
 * known at plan time; `objectManifestDigest` is computed after execution and
 * binds the concrete content plus every ciphertext segment digest.
 */
struct TensorObjectManifestV1
{
  std::string capabilityDigest;
  std::string epochKeyId;
  std::string requester;
  std::string requestId;
  std::string attemptId;
  std::string planDigest;
  std::string groupId;
  std::string epoch;
  std::uint64_t operationIndex = 0;
  std::uint64_t round = 0;
  std::string operationKind;
  std::string producerRole;
  std::uint64_t producerRank = 0;
  std::vector<std::string> consumerRoles;
  std::uint64_t microbatch = 0;
  std::string sourceLayoutDigest;
  std::string targetLayoutDigest;
  std::string tensorId;
  std::string tensorDigest;
  std::string contentDigest;
  std::uint64_t totalBytes = 0;
  /** Zero retains raw payload semantics; nonzero authenticates packed tensor
   *  encoding and the exact expansion size in the manifest signature/digest. */
  std::uint64_t unpackedBytes = 0;
  std::uint64_t segmentSize = 0;
  std::uint64_t segmentCount = 0;
  std::vector<std::string> orderedSegmentDigests;
  std::uint64_t createdAtMs = 0;
  std::uint64_t noProgressMs = 0;
  std::uint64_t hardDeadlineMs = 0;
  std::string endpointDigest;
  std::string manifestContractDigest;
  std::vector<std::uint8_t> producerSignature;
  std::string objectManifestDigest;

  // The context-bound transport form omits fields that the authenticated
  // Selection edge and group capability reconstruct at the receiver.
  bool compactContextRequired = false;
  std::string compactSegmentDigestCommitment;

  void validate() const;
  std::vector<std::uint8_t> signingBytes() const;
  std::string digest() const;

  /**
   * Complete one decoded context-compact manifest after the receiver restored
   * every signed field and authenticated the ciphertext commitment.
   *
   * The object must still be compact and must not carry a supplied
   * objectManifestDigest. The restored context is validated, the canonical
   * signing bytes are encoded once, and their SHA-256 digest is stored. The
   * same bytes are returned so the caller can verify the producer signature
   * unchanged. On failure the compact state and digest are left untouched.
   */
  std::vector<std::uint8_t> completeCompactContext();

private:
  void validateStructure(bool compactContext) const;
  std::vector<std::uint8_t> encodeSigningBytes() const;
};

std::vector<std::uint8_t>
encodeTensorObjectManifest(const TensorObjectManifestV1& manifest);

std::vector<std::uint8_t>
encodeTensorObjectManifestContextCompact(const TensorObjectManifestV1& manifest);

TensorObjectManifestV1
decodeTensorObjectManifest(const std::vector<std::uint8_t>& wire);

/** Decode one manifest from caller-owned immutable bytes without copying them. */
TensorObjectManifestV1
decodeTensorObjectManifestView(ndn::span<const std::uint8_t> wire);

// Framing only: callers still verify the restored manifest and inner segment.
std::vector<std::uint8_t>
encodeTensorManifestWithFirstSegment(const std::vector<std::uint8_t>& manifest,
                                    const std::vector<std::uint8_t>& segment,
                                    std::size_t maxWireBytes);

// A legacy plain manifest returns an empty second member.
std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>>
decodeTensorManifestWithFirstSegment(const std::vector<std::uint8_t>& wire,
                                    std::size_t maxWireBytes);

/** Bounded inline framing split into two views of `wire`.
 *
 * A legacy plain manifest returns `{wire, {}}`. When the marker is present the
 * manifest and the always-final first segment are nonempty subviews, with all
 * framing and trailing-byte checks identical to the owning decoder. The caller
 * keeps `wire` alive and unchanged while either view is used.
 */
std::pair<ndn::span<const std::uint8_t>, ndn::span<const std::uint8_t>>
splitTensorManifestWithFirstSegment(ndn::span<const std::uint8_t> wire,
                                    std::size_t maxWireBytes);

std::string
sha256TensorBytes(const std::vector<std::uint8_t>& bytes);

/** SHA-256 over borrowed bytes; the digest string owns its storage. */
std::string
sha256TensorBytesView(ndn::span<const std::uint8_t> bytes);

std::size_t
tensorElementByteSize(TensorElementType elementType);

/** Exact dense payload bytes with existing wire geometry limits; allocates no payload. */
std::uint64_t
tensorStorageByteSize(TensorElementType elementType, const std::vector<std::int64_t>& shape);

/** Canonical scalar label used by graph, layout and transfer contracts. */
const char*
tensorElementTypeName(TensorElementType elementType);

/** Resolve a canonical scalar label; unknown labels throw invalid_argument. */
TensorElementType
tensorElementTypeFromName(const std::string& name);

/** Sum the decoded tensor payload bytes without counting bundle framing. */
std::size_t
tensorPayloadBytes(const std::vector<NamedTensor>& tensors);

/** Decode one bundle and sum its tensor payload bytes. */
std::size_t
tensorPayloadBytes(const TensorBundle& bundle);

void
validateNamedTensor(const NamedTensor& tensor);

bool
isEncodedTensorBundle(const std::vector<std::uint8_t>& payload);

/** Compatibility entry point: always return no alternative; new transport is uncompressed.
 *  Existing packed objects remain readable through unpackTensorBundleFromTransport().
 */
std::optional<std::vector<std::uint8_t>>
tryPackTensorBundleForTransport(const std::vector<std::uint8_t>& payload);

/** Restore packed tensor wire, bounded to 64 MiB; other representations pass through.
 *  Reject corrupt, truncated, trailing, nested and oversized packed representations.
 *  Network callers must authenticate the complete object and its explicit
 *  manifest packing declaration first, then supply the signed expansion bound.
 */
std::vector<std::uint8_t>
unpackTensorBundleFromTransport(const std::vector<std::uint8_t>& payload,
                               std::size_t maxExpansionBytes = 64U * 1024U * 1024U);

std::vector<std::uint8_t>
float32Payload(std::initializer_list<float> values);

NamedTensor
makeFloat32Tensor(std::string name,
                  std::vector<std::int64_t> shape,
                  const std::vector<std::uint8_t>& payload);

std::vector<std::uint8_t>
encodeTensorBundle(const std::vector<NamedTensor>& tensors,
                   const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

/** Element-wise float32 reduction of one contribution into `accumulator[slot]`.
 *
 * SUM is a local admission operation in the sealed step template, not a
 * service, worker or session: the consumer reduces the contributions it already
 * admitted, then runs its next entry. Keeping the arithmetic here rather than in
 * an adapter is what makes every backend reduce identically, so one rank's
 * rounding cannot decide a shared result.
 *
 * The first contribution initialises the slot. Later ones must agree on tensor
 * name and payload size, and the payload must be a whole number of float32
 * elements; a mismatch is a contract violation, never something to truncate.
 */
void
accumulateTensorBundle(std::map<std::string, TensorBundle>& accumulator,
                       const std::string& slot, const TensorBundle& contribution);

/** Sum one decoded contribution into `accumulator` under `slot`.
 *
 * A step input is an encoded bundle, not raw floats, so a SUM must decode it
 * before adding: treating the encoded payload as float32 would add its framing
 * and names as if they were values. Every contribution is checked, including the
 * first, and all of them must agree on the tensor name, element type, shape and
 * payload size — a SUM over mismatched contributions is a contract violation, not
 * something to coerce.
 *
 * The first contribution of a slot initialises the accumulator from a copy so the
 * caller's bundle is never mutated.
 */
void
accumulateDecodedTensorBundle(std::map<std::string, TensorBundle>& accumulator,
                              const std::string& slot,
                              const std::vector<NamedTensor>& contribution,
                              const std::string& bundleName);

/** Validate borrowed payloads and synchronously copy them into owned wire bytes. */
std::vector<std::uint8_t>
encodeTensorBundleViews(const std::vector<NamedTensorView>& tensors,
                        const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

void
validateNamedTensorView(const NamedTensorView& tensor);

std::vector<NamedTensor>
decodeTensorBundle(const std::vector<std::uint8_t>& payload,
                   const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

/**
 * Validate the complete bundle without copying tensor payloads.
 * The source buffer must outlive all views and remain unmoved and unmodified.
 * This is codec validation only, not signature or execution admission.
 */
std::vector<NamedTensorView>
decodeTensorBundleViews(const std::vector<std::uint8_t>& payload,
                        const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

std::vector<NamedTensorView>
decodeTensorBundleViews(std::vector<std::uint8_t>&&) = delete;

std::vector<NamedTensorView>
decodeTensorBundleViews(const std::vector<std::uint8_t>&&) = delete;

/** A typed value held in this process instead of an encoded bundle.
 *
 * `owner` keeps the storage every view points into alive. A local value without
 * an owner would be a dangling view, so a nonempty value always has one.
 */
struct LocalTensorBundle
{
  std::vector<NamedTensorView> tensors;
  std::shared_ptr<const void> owner;
};

/** The wire size a local value would occupy if it crossed a boundary.
 *
 * `expectedBytes` keeps wire semantics (data-model D7:161), so a local value needs the encoded size
 * rather than its raw tensor bytes: the two differ by the bundle framing plus each tensor's name and
 * shape. Computing it from the codec's own layout is what keeps the field comparable with a
 * wire-born bundle's.
 */
std::uint64_t
tensorBundleWireSize(const LocalTensorBundle& local);

/** Read one bundle's tensors as views, whether it is local or wire.
 *
 * Locally-held values are validated and returned without copying; an encoded one
 * goes through the codec. Callers must keep `bundle` and its owner alive while
 * the views are used, which is why the rvalue overloads are deleted.
 */
std::vector<NamedTensorView>
decodeTensorBundleViews(const TensorBundle& bundle,
                        const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

std::vector<NamedTensorView>
decodeTensorBundleViews(TensorBundle&&) = delete;

std::vector<NamedTensorView>
decodeTensorBundleViews(const TensorBundle&&) = delete;

/** Build the wire form of a bundle that only carries local tensors.
 *
 * The result holds an independent encoded copy and no local value, so a receiver
 * that only understands bytes sees exactly what the original codec would have
 * produced. A wire bundle is returned unchanged rather than re-encoded.
 */
TensorBundle
materializeTensorBundleWire(const TensorBundle& bundle,
                            const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

/** Sum typed host views into one owned local bundle.
 *
 * The caller owns admission: it decides that the inputs are complete, legal and
 * of the same dtype and shape, and it fixes the order. This helper only checks
 * the numeric contract and adds, so one order means one result everywhere.
 */
TensorBundle
sumTensorBundleViews(const std::string& outputScope,
                     const std::vector<std::vector<NamedTensorView>>& contributions,
                     const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

/** Sum one tensor per contribution directly into caller-owned output bytes.
 *
 * `contributions` must be nonempty and every contribution must hold exactly one
 * tensor. All tensors are validated before any output byte is written: the dtype
 * must be float32 or float16, the name, dtype, shape and payload size must agree
 * across contributions, and `output.size()` must equal the payload size. The
 * addition order is the sealed contribution order. Float16 addends are widened to
 * float and rounded to binary16 once; a singleton contribution is copied
 * unchanged. Loads and stores are unaligned-safe.
 *
 * `output` is a separate borrowed destination (for example an ORT exchange
 * output). It must not overlap any contribution payload; the caller keeps both
 * buffers alive and unchanged for the duration of this synchronous call. No
 * tensor payload is allocated for the sum, and no reference is retained.
 */
void
sumSingleTensorBundleViewsInto(
  const std::vector<std::vector<NamedTensorView>>& contributions,
  ndn::span<std::uint8_t> output,
  const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

const NamedTensor&
findTensor(const std::vector<NamedTensor>& tensors, const std::string& name);

std::vector<NamedTensor>
selectTensors(const std::vector<NamedTensor>& tensors,
              const std::vector<std::string>& names);

std::vector<NamedTensorView>
selectTensorViews(const std::vector<NamedTensorView>& tensors,
                  const std::vector<std::string>& names);

TensorBundle
makeEncodedTensorBundle(std::string name, const std::vector<NamedTensor>& tensors);

/** Borrow only for this call; the returned bundle owns every payload byte. */
TensorBundle
makeEncodedTensorBundleViews(std::string name, const std::vector<NamedTensorView>& tensors);

TensorBundle
selectTensorBundle(std::string name,
                   const TensorBundle& bundle,
                   const std::vector<std::string>& tensorNames);

/** Reserved tensor name used for authenticated generation-lineage metadata. */
const std::string&
generationEpochLineageTensorName();

/** Exact serialized length for a generation lineage with bound owner and request fields. */
std::size_t
generationEpochLineageWireSize(const GenerationEpochLineageV1& lineage);

/** Encode borrowed activations and the generation binding into one owned wire image. */
TensorBundle
encodeGenerationBoundViews(std::string name, std::vector<NamedTensorView> views,
                           const GenerationEpochLineageV1& lineage,
                           const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

TensorBundle
attachGenerationEpochLineage(const TensorBundle& bundle,
                             const GenerationEpochLineageV1& lineage);

std::optional<GenerationEpochLineageV1>
extractGenerationEpochLineage(const TensorBundle& bundle);

/** Transfer-relevant metadata inspected from one tensor bundle. */
struct TensorBundleTransferMetadata
{
  /** Decoded tensor payload bytes. A raw legacy payload reports its own size and
   *  a local value reports zero wire bytes, matching tensorPayloadBytes(). */
  std::size_t tensorBytes = 0;
  std::optional<GenerationEpochLineageV1> lineage;
};

/**
 * Inspect one bundle for transfer accounting in a single codec pass.
 *
 * This reproduces the supported behavior and rejections of
 * extractGenerationEpochLineage() followed by tensorPayloadBytes(): an encoded
 * bundle is decoded once, its reserved lineage member is validated and decoded,
 * and the remaining payload bytes are summed. A raw legacy payload, including
 * an empty one, reports its own byte size and carries no lineage. A local value
 * is validated and its lineage extracted with the existing rules while
 * reporting zero wire bytes; carrying both a local value and a wire payload is
 * rejected.
 */
TensorBundleTransferMetadata
inspectTensorBundleForTransfer(const TensorBundle& bundle);

TensorBundle
stripGenerationEpochLineage(const TensorBundle& bundle);

/** Remove generation lineage from a moved wire bundle without copying or re-encoding
 *  its remaining tensor payloads; views borrow an immutable shared owner of the wire bytes. */
TensorBundle
stripGenerationEpochLineageZeroCopy(TensorBundle&& bundle);

/** Admit one moved wire or local value by decoding its bundle exactly once.
 *
 * The reserved lineage tensor is extracted from those decoded views, its duplicate and
 * metadata checks run, and `validate` is invoked synchronously before any stripped value is
 * constructed. The callback must reject a lineage that does not match the consumer's sealed
 * authority, so no caller can substitute unrelated views. After validation the reserved
 * tensor is removed while the remaining views keep the original immutable backing owner.
 *
 * Throws `GENERATION_EPOCH_LINEAGE_MISSING` when the reserved tensor is absent; malformed
 * lineage metadata keeps the codec's existing error and ordering.
 */
TensorBundle
admitAndStripGenerationEpochLineage(
  TensorBundle&& bundle,
  const std::function<void(const GenerationEpochLineageV1&)>& validate);

/** Apply adapter-certified GATHER/SCATTER/RESHARD transitions to role inputs. */
std::map<std::string, TensorBundle>
applyCertifiedTensorRedistributions(const RoleExecutionContext& context);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TENSOR_BUNDLE_CODEC_HPP
