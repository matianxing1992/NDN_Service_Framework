#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <openssl/evp.h>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <zlib.h>

#if (defined(__x86_64__) || defined(__amd64__)) && \
    (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <immintrin.h>
#endif

namespace ndnsf::di {
namespace {

constexpr std::size_t MAX_TENSOR_COUNT = 256;
constexpr std::size_t MAX_TENSOR_NAME_BYTES = 1024;
constexpr std::size_t MAX_TENSOR_RANK = 16;
constexpr std::uint64_t MAX_TENSOR_DIMENSION = 1ULL << 31;
constexpr std::uint64_t MAX_TENSOR_PAYLOAD_BYTES = 512ULL * 1024ULL * 1024ULL;
constexpr std::size_t MAX_MANIFEST_STRING_BYTES = 1U << 20;
constexpr std::size_t MAX_MANIFEST_SEGMENTS = 1U << 20;
constexpr std::size_t MAX_MANIFEST_WIRE_BYTES = 64U << 20;
constexpr std::size_t MAX_LINEAGE_STRING_BYTES = 4096;
constexpr std::size_t MAX_LINEAGE_WIRE_BYTES = 64U * 1024U;
constexpr std::size_t MAX_PACKED_TENSOR_BYTES = 64U * 1024U * 1024U;

struct TensorTypeDescriptor
{
  TensorElementType type;
  const char* name;
  std::size_t bytes;
};

constexpr std::array<TensorTypeDescriptor, 8> TENSOR_TYPES{{
  {TensorElementType::Float32, "float32", 4},
  {TensorElementType::Float16, "float16", 2},
  {TensorElementType::Int64, "int64", 8},
  {TensorElementType::Bool, "bool", 1},
  {TensorElementType::UInt8, "uint8", 1},
  {TensorElementType::Int32, "int32", 4},
  {TensorElementType::INT8, "int8", 1},
  {TensorElementType::BFLOAT16, "bfloat16", 2},
}};

const TensorTypeDescriptor&
findTensorType(TensorElementType type)
{
  const auto found = std::find_if(TENSOR_TYPES.begin(), TENSOR_TYPES.end(),
    [type](const auto& item) { return item.type == type; });
  if (found == TENSOR_TYPES.end()) {
    throw std::invalid_argument("unsupported tensor element type");
  }
  return *found;
}

const std::string&
packedTensorBundleMagic()
{
  static const std::string magic = "NDITBZ01";
  return magic;
}

bool
hasMagic(const std::vector<std::uint8_t>& payload, const std::string& magic)
{
  return payload.size() >= magic.size() &&
         std::memcmp(payload.data(), magic.data(), magic.size()) == 0;
}

const std::string&
tensorBundleMagic()
{
  static const std::string magic = "NDITB001";
  return magic;
}

const std::string&
generationLineageMagic()
{
  static const std::string magic = "NDIGEL01";
  return magic;
}

template<typename T>
void
appendScalar(std::vector<std::uint8_t>& output, T value)
{
  static_assert(std::is_integral<T>::value, "appendScalar expects integral type");
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    output.push_back(static_cast<std::uint8_t>(
      (static_cast<typename std::make_unsigned<T>::type>(value) >> (i * 8)) & 0xff));
  }
}

template<typename T>
T
readScalar(ndn::span<const std::uint8_t> input, std::size_t& offset)
{
  static_assert(std::is_integral<T>::value, "readScalar expects integral type");
  if (offset + sizeof(T) > input.size()) {
    throw std::invalid_argument("truncated tensor bundle scalar");
  }
  typename std::make_unsigned<T>::type value = 0;
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    value |= static_cast<typename std::make_unsigned<T>::type>(input[offset + i]) << (i * 8);
  }
  offset += sizeof(T);
  return static_cast<T>(value);
}

void
appendBytes(std::vector<std::uint8_t>& output, const std::uint8_t* data, std::size_t size)
{
  if (size == 0) return;
  if (data == nullptr) throw std::invalid_argument("nonempty byte range has no storage");
  output.insert(output.end(), data, data + size);
}

ndn::span<const std::uint8_t>
readBytesView(ndn::span<const std::uint8_t> input, std::size_t& offset, std::size_t size)
{
  if (offset > input.size() || size > input.size() - offset) {
    throw std::invalid_argument("truncated tensor bundle bytes");
  }
  const auto bytes = input.subspan(offset, size);
  offset += size;
  return bytes;
}

std::vector<std::uint8_t>
readBytes(ndn::span<const std::uint8_t> input, std::size_t& offset, std::size_t size)
{
  const auto bytes = readBytesView(input, offset, size);
  return {bytes.begin(), bytes.end()};
}

void
appendSizedBytes(std::vector<std::uint8_t>& output,
                 const std::vector<std::uint8_t>& value)
{
  if (value.size() > std::numeric_limits<std::uint32_t>::max()) {
    throw std::invalid_argument("TensorObjectManifestV1 byte field exceeds bound");
  }
  appendScalar<std::uint32_t>(output, static_cast<std::uint32_t>(value.size()));
  appendBytes(output, value.data(), value.size());
}

void
appendString(std::vector<std::uint8_t>& output, const std::string& value)
{
  if (value.size() > MAX_MANIFEST_STRING_BYTES) {
    throw std::invalid_argument("TensorObjectManifestV1 string exceeds bound");
  }
  appendScalar<std::uint32_t>(output, static_cast<std::uint32_t>(value.size()));
  appendBytes(output,
              reinterpret_cast<const std::uint8_t*>(value.data()),
              value.size());
}

std::string
readString(ndn::span<const std::uint8_t> input, std::size_t& offset)
{
  const auto size = readScalar<std::uint32_t>(input, offset);
  if (size > MAX_MANIFEST_STRING_BYTES) {
    throw std::invalid_argument("TensorObjectManifestV1 string exceeds bound");
  }
  if (size > input.size() - offset) {
    throw std::invalid_argument("truncated tensor bundle bytes");
  }
  auto value = std::string(reinterpret_cast<const char*>(input.data() + offset), size);
  offset += size;
  return value;
}

ndn::span<const std::uint8_t>
readSizedBytesView(ndn::span<const std::uint8_t> input,
                   std::size_t& offset, std::size_t maxBytes)
{
  const auto size = readScalar<std::uint32_t>(input, offset);
  if (size > maxBytes) {
    throw std::invalid_argument("TensorObjectManifestV1 byte field exceeds bound");
  }
  return readBytesView(input, offset, size);
}

std::vector<std::uint8_t>
readSizedBytes(ndn::span<const std::uint8_t> input,
               std::size_t& offset, std::size_t maxBytes)
{
  const auto bytes = readSizedBytesView(input, offset, maxBytes);
  return {bytes.begin(), bytes.end()};
}

void
appendStrings(std::vector<std::uint8_t>& output,
              const std::vector<std::string>& values)
{
  if (values.size() > MAX_MANIFEST_SEGMENTS) {
    throw std::invalid_argument("TensorObjectManifestV1 list exceeds bound");
  }
  appendScalar<std::uint32_t>(output, static_cast<std::uint32_t>(values.size()));
  for (const auto& value : values) {
    appendString(output, value);
  }
}

std::vector<std::string>
readStrings(ndn::span<const std::uint8_t> input, std::size_t& offset)
{
  const auto count = readScalar<std::uint32_t>(input, offset);
  if (count > MAX_MANIFEST_SEGMENTS) {
    throw std::invalid_argument("TensorObjectManifestV1 list exceeds bound");
  }
  std::vector<std::string> values;
  values.reserve(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    values.push_back(readString(input, offset));
  }
  return values;
}

bool
isSha256Digest(const std::string& value)
{
  if (value.size() != 71 || value.compare(0, 7, "sha256:") != 0) {
    return false;
  }
  return std::all_of(value.begin() + 7, value.end(), [] (unsigned char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
  });
}

const std::string&
contextCompactManifestMagic(bool packed = false)
{
  static const std::string magic = "TensorObjectManifestV1ContextCompact";
  static const std::string packedMagic = "TensorObjectManifestV1ContextCompactPacked";
  return packed ? packedMagic : magic;
}

std::array<std::uint8_t, 32>
decodeSha256Digest(const std::string& value)
{
  if (!isSha256Digest(value)) {
    throw std::invalid_argument(
      "TensorObjectManifestV1 contains an invalid SHA-256 digest");
  }
  std::array<std::uint8_t, 32> result{};
  for (std::size_t index = 0; index < result.size(); ++index) {
    const auto high = value[7 + index * 2];
    const auto low = value[8 + index * 2];
    const auto nibble = [] (char ch) -> std::uint8_t {
      return static_cast<std::uint8_t>(ch <= '9' ? ch - '0' : ch - 'a' + 10);
    };
    result[index] = static_cast<std::uint8_t>(
      (nibble(high) << 4) | nibble(low));
  }
  return result;
}

std::string
encodeSha256Digest(const std::uint8_t* bytes)
{
  static constexpr char HEX[] = "0123456789abcdef";
  std::string result = "sha256:";
  result.reserve(71);
  for (std::size_t index = 0; index < 32; ++index) {
    result.push_back(HEX[bytes[index] >> 4]);
    result.push_back(HEX[bytes[index] & 0x0f]);
  }
  return result;
}

void
appendCompactDigestValue(std::vector<std::uint8_t>& output,
                         const std::string& value)
{
  const auto digest = decodeSha256Digest(value);
  appendBytes(output, digest.data(), digest.size());
}

std::string
readCompactDigestValue(ndn::span<const std::uint8_t> input,
                       std::size_t& offset)
{
  const auto digest = readBytesView(input, offset, 32);
  return encodeSha256Digest(digest.data());
}

void
validateLineageString(const std::string& value, const char* field)
{
  if (value.empty() || value.size() > MAX_LINEAGE_STRING_BYTES) {
    throw std::invalid_argument(
      std::string("GenerationEpochLineageV1 invalid ") + field);
  }
}

std::vector<std::uint8_t>
encodeGenerationEpochLineage(const GenerationEpochLineageV1& lineage)
{
  lineage.validate();
  std::vector<std::uint8_t> output;
  const auto& magic = generationLineageMagic();
  appendBytes(output, reinterpret_cast<const std::uint8_t*>(magic.data()), magic.size());
  appendString(output, lineage.requestId);
  appendScalar<std::uint64_t>(output, lineage.attemptEpoch);
  appendString(output, lineage.planDigest);
  appendString(output, lineage.generationId);
  appendScalar<std::uint64_t>(output, lineage.streamEpoch);
  appendScalar<std::uint64_t>(output, lineage.inferenceEpoch);
  appendString(output, lineage.transitionKind);
  appendString(output, lineage.logicalPrefixDigest);
  appendScalar<std::uint32_t>(output, lineage.logicalPrefixTokenCount);
  appendString(output, lineage.positionDigest);
  appendString(output, lineage.producerRole);
  appendString(output, lineage.consumerRole);
  appendScalar<std::uint64_t>(output, lineage.operationIndex);
  if (output.size() > MAX_LINEAGE_WIRE_BYTES) {
    throw std::invalid_argument("GenerationEpochLineageV1 wire exceeds bound");
  }
  return output;
}

GenerationEpochLineageV1
decodeGenerationEpochLineage(ndn::span<const std::uint8_t> wire)
{
  const auto& magic = generationLineageMagic();
  if (wire.size() < magic.size() || wire.size() > MAX_LINEAGE_WIRE_BYTES ||
      std::memcmp(wire.data(), magic.data(), magic.size()) != 0) {
    throw std::invalid_argument("invalid GenerationEpochLineageV1 wire");
  }
  std::size_t offset = magic.size();
  GenerationEpochLineageV1 lineage;
  lineage.requestId = readString(wire, offset);
  lineage.attemptEpoch = readScalar<std::uint64_t>(wire, offset);
  lineage.planDigest = readString(wire, offset);
  lineage.generationId = readString(wire, offset);
  lineage.streamEpoch = readScalar<std::uint64_t>(wire, offset);
  lineage.inferenceEpoch = readScalar<std::uint64_t>(wire, offset);
  lineage.transitionKind = readString(wire, offset);
  lineage.logicalPrefixDigest = readString(wire, offset);
  lineage.logicalPrefixTokenCount = readScalar<std::uint32_t>(wire, offset);
  lineage.positionDigest = readString(wire, offset);
  lineage.producerRole = readString(wire, offset);
  lineage.consumerRole = readString(wire, offset);
  lineage.operationIndex = readScalar<std::uint64_t>(wire, offset);
  if (offset != wire.size()) {
    throw std::invalid_argument("GenerationEpochLineageV1 has trailing bytes");
  }
  lineage.validate();
  return lineage;
}

} // namespace

void
GenerationEpochLineageV1::validateCore() const
{
  validateLineageString(requestId, "requestId");
  validateLineageString(planDigest, "planDigest");
  validateLineageString(generationId, "generationId");
  validateLineageString(transitionKind, "transitionKind");
  if (attemptEpoch == 0 || streamEpoch == 0 || logicalPrefixTokenCount == 0 ||
      !isSha256Digest(planDigest) || !isSha256Digest(logicalPrefixDigest) ||
      !isSha256Digest(positionDigest) ||
      (transitionKind != GenerationEpochLineageV1::PREFILL &&
       transitionKind != GenerationEpochLineageV1::DECODE &&
       transitionKind != GenerationEpochLineageV1::CHECKPOINT_FINALIZE) ||
      (transitionKind == GenerationEpochLineageV1::PREFILL && inferenceEpoch != 0) ||
      (transitionKind != GenerationEpochLineageV1::PREFILL && inferenceEpoch == 0)) {
    throw std::invalid_argument("GenerationEpochLineageV1 core identity is invalid");
  }
}

void
GenerationEpochLineageV1::validate() const
{
  validateCore();
  if (producerRole.empty()) {
    throw std::invalid_argument(
      "GenerationEpochLineageV1 invalid producerRole: requestId=" +
      requestId + " attemptEpoch=" + std::to_string(attemptEpoch) +
      " inferenceEpoch=" + std::to_string(inferenceEpoch) +
      " consumerRole=" + consumerRole + " operationIndex=" +
      std::to_string(operationIndex));
  }
  validateLineageString(producerRole, "producerRole");
  validateLineageString(consumerRole, "consumerRole");
}

bool
GenerationEpochLineageV1::sameGenerationState(
  const GenerationEpochLineageV1& other) const noexcept
{
  return requestId == other.requestId && attemptEpoch == other.attemptEpoch &&
         planDigest == other.planDigest && generationId == other.generationId &&
         streamEpoch == other.streamEpoch && inferenceEpoch == other.inferenceEpoch &&
         transitionKind == other.transitionKind &&
         logicalPrefixDigest == other.logicalPrefixDigest &&
         logicalPrefixTokenCount == other.logicalPrefixTokenCount &&
         positionDigest == other.positionDigest;
}

bool
GenerationEpochLineageV1::operator==(
  const GenerationEpochLineageV1& other) const noexcept
{
  return sameGenerationState(other) && producerRole == other.producerRole &&
         consumerRole == other.consumerRole && operationIndex == other.operationIndex;
}

std::string
sha256TensorBytes(const std::vector<std::uint8_t>& bytes)
{
  return sha256TensorBytesView(ndn::span<const std::uint8_t>(bytes));
}

std::string
sha256TensorBytesView(ndn::span<const std::uint8_t> bytes)
{
  std::vector<std::uint8_t> digest(EVP_MAX_MD_SIZE);
  unsigned int digestSize = 0;
  auto* context = EVP_MD_CTX_new();
  if (context == nullptr ||
      EVP_DigestInit_ex(context, EVP_sha256(), nullptr) != 1 ||
      EVP_DigestUpdate(context, bytes.data(), bytes.size()) != 1 ||
      EVP_DigestFinal_ex(context, digest.data(), &digestSize) != 1 ||
      digestSize != 32) {
    EVP_MD_CTX_free(context);
    throw std::runtime_error("TensorObjectManifestV1 SHA-256 failed");
  }
  EVP_MD_CTX_free(context);
  static constexpr char HEX[] = "0123456789abcdef";
  std::string value = "sha256:";
  value.reserve(71);
  for (std::size_t i = 0; i < digestSize; ++i) {
    value.push_back(HEX[digest[i] >> 4]);
    value.push_back(HEX[digest[i] & 0x0f]);
  }
  return value;
}

void
TensorObjectManifestV1::validate() const
{
  validateStructure(compactContextRequired);
  if (compactContextRequired) {
    return;
  }
  if (!isSha256Digest(objectManifestDigest)) {
    throw std::invalid_argument(
      "TensorObjectManifestV1 contains a non-canonical digest");
  }
  if (objectManifestDigest != digest()) {
    throw std::invalid_argument("TensorObjectManifestV1 digest mismatch");
  }
}

void
TensorObjectManifestV1::validateStructure(bool compactContext) const
{
  if (unpackedBytes != 0 &&
      (unpackedBytes > MAX_PACKED_TENSOR_BYTES || unpackedBytes <= totalBytes)) {
    throw std::invalid_argument("invalid TensorObjectManifestV1 packed bounds");
  }
  if (totalBytes == 0 || segmentSize == 0 || segmentCount == 0 ||
      segmentSize > totalBytes || segmentCount > MAX_MANIFEST_SEGMENTS ||
      segmentCount != 1 + (totalBytes - 1) / segmentSize) {
    throw std::invalid_argument("invalid TensorObjectManifestV1 segmentation");
  }
  if (compactContext) {
    if (!isSha256Digest(contentDigest) || totalBytes == 0 ||
        segmentSize == 0 || segmentCount == 0 ||
        (!orderedSegmentDigests.empty() &&
         segmentCount != orderedSegmentDigests.size()) ||
        segmentCount > MAX_MANIFEST_SEGMENTS || createdAtMs == 0 ||
        producerSignature.empty() ||
        !isSha256Digest(compactSegmentDigestCommitment)) {
      throw std::invalid_argument(
        "invalid context-compact TensorObjectManifestV1 bounds");
    }
    for (const auto& digest : orderedSegmentDigests) {
      if (!isSha256Digest(digest)) {
        throw std::invalid_argument(
          "TensorObjectManifestV1 contains an invalid segment digest");
      }
    }
    return;
  }
  for (const auto* value : {
         &capabilityDigest, &planDigest, &sourceLayoutDigest,
         &targetLayoutDigest, &tensorDigest, &contentDigest,
         &endpointDigest, &manifestContractDigest}) {
    if (!isSha256Digest(*value)) {
      throw std::invalid_argument(
        "TensorObjectManifestV1 contains a non-canonical digest");
    }
  }
  if (epochKeyId.empty() || requester.empty() || requestId.empty() ||
      attemptId.empty() || groupId.empty() || epoch.empty() ||
      operationKind.empty() || producerRole.empty() || consumerRoles.empty() ||
      tensorId.empty() || totalBytes == 0 || segmentSize == 0 ||
      segmentCount == 0 || segmentCount != orderedSegmentDigests.size() ||
      segmentCount > MAX_MANIFEST_SEGMENTS || createdAtMs == 0 ||
      noProgressMs == 0 || hardDeadlineMs < noProgressMs ||
      producerSignature.empty()) {
    throw std::invalid_argument("invalid TensorObjectManifestV1 bounds");
  }
  std::set<std::string> uniqueConsumers;
  for (const auto& consumer : consumerRoles) {
    if (consumer.empty() || !uniqueConsumers.insert(consumer).second) {
      throw std::invalid_argument("invalid TensorObjectManifestV1 consumers");
    }
  }
  for (const auto& digest : orderedSegmentDigests) {
    if (!isSha256Digest(digest)) {
      throw std::invalid_argument(
        "TensorObjectManifestV1 contains an invalid segment digest");
    }
  }
}

std::vector<std::uint8_t>
TensorObjectManifestV1::signingBytes() const
{
  if (compactContextRequired) {
    throw std::logic_error("tensor manifest context is not restored");
  }
  return encodeSigningBytes();
}

std::vector<std::uint8_t>
TensorObjectManifestV1::encodeSigningBytes() const
{
  std::vector<std::uint8_t> output;
  const std::string marker = unpackedBytes == 0 ?
    "TensorObjectManifestV1" : "TensorObjectManifestV1Packed";
  appendString(output, marker);
  appendString(output, capabilityDigest);
  appendString(output, epochKeyId);
  appendString(output, requester);
  appendString(output, requestId);
  appendString(output, attemptId);
  appendString(output, planDigest);
  appendString(output, groupId);
  appendString(output, epoch);
  appendScalar<std::uint64_t>(output, operationIndex);
  appendScalar<std::uint64_t>(output, round);
  appendString(output, operationKind);
  appendString(output, producerRole);
  appendScalar<std::uint64_t>(output, producerRank);
  appendStrings(output, consumerRoles);
  appendScalar<std::uint64_t>(output, microbatch);
  appendString(output, sourceLayoutDigest);
  appendString(output, targetLayoutDigest);
  appendString(output, tensorId);
  appendString(output, tensorDigest);
  appendString(output, contentDigest);
  appendScalar<std::uint64_t>(output, totalBytes);
  appendScalar<std::uint64_t>(output, segmentSize);
  appendScalar<std::uint64_t>(output, segmentCount);
  appendStrings(output, orderedSegmentDigests);
  appendScalar<std::uint64_t>(output, createdAtMs);
  appendScalar<std::uint64_t>(output, noProgressMs);
  appendScalar<std::uint64_t>(output, hardDeadlineMs);
  appendString(output, endpointDigest);
  appendString(output, manifestContractDigest);
  if (unpackedBytes != 0) {
    appendScalar<std::uint64_t>(output, unpackedBytes);
  }
  return output;
}

std::string
TensorObjectManifestV1::digest() const
{
  return sha256TensorBytes(signingBytes());
}

std::vector<std::uint8_t>
TensorObjectManifestV1::completeCompactContext()
{
  if (!compactContextRequired) {
    throw std::logic_error("tensor manifest is not context-compact");
  }
  if (!objectManifestDigest.empty()) {
    throw std::invalid_argument(
      "context-compact tensor manifest supplied an object digest");
  }
  if (!isSha256Digest(compactSegmentDigestCommitment)) {
    throw std::invalid_argument(
      "invalid context-compact TensorObjectManifestV1 commitment");
  }
  validateStructure(false);
  auto signingBytes = encodeSigningBytes();
  auto objectDigest = sha256TensorBytes(signingBytes);
  objectManifestDigest = std::move(objectDigest);
  compactContextRequired = false;
  return signingBytes;
}

std::vector<std::uint8_t>
encodeTensorObjectManifest(const TensorObjectManifestV1& manifest)
{
  manifest.validate();
  auto output = manifest.signingBytes();
  appendSizedBytes(output, manifest.producerSignature);
  appendString(output, manifest.objectManifestDigest);
  if (output.size() > MAX_MANIFEST_WIRE_BYTES) {
    throw std::invalid_argument("TensorObjectManifestV1 wire exceeds bound");
  }
  return output;
}

std::vector<std::uint8_t>
encodeTensorManifestWithFirstSegment(const std::vector<std::uint8_t>& manifest,
                                    const std::vector<std::uint8_t>& segment,
                                    std::size_t maxWireBytes)
{
  constexpr std::array<std::uint8_t, 8> marker{{'N','D','I','M','S','0','0','1'}};
  constexpr std::size_t framingBytes = marker.size() + 2 * sizeof(std::uint32_t);
  if (manifest.empty() || segment.empty() || maxWireBytes < framingBytes ||
      manifest.size() > maxWireBytes - framingBytes ||
      segment.size() > maxWireBytes - framingBytes - manifest.size())
    throw std::invalid_argument("inline tensor manifest exceeds packet bound");
  std::vector<std::uint8_t> output(marker.begin(), marker.end());
  output.reserve(framingBytes + manifest.size() + segment.size());
  appendSizedBytes(output, manifest);
  appendSizedBytes(output, segment);
  return output;
}

std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>>
decodeTensorManifestWithFirstSegment(const std::vector<std::uint8_t>& wire,
                                    std::size_t maxWireBytes)
{
  const auto views = splitTensorManifestWithFirstSegment(wire, maxWireBytes);
  std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>> result;
  result.first.assign(views.first.begin(), views.first.end());
  if (!views.second.empty()) {
    result.second.assign(views.second.begin(), views.second.end());
  }
  return result;
}

std::pair<ndn::span<const std::uint8_t>, ndn::span<const std::uint8_t>>
splitTensorManifestWithFirstSegment(ndn::span<const std::uint8_t> wire,
                                    std::size_t maxWireBytes)
{
  constexpr std::array<std::uint8_t, 8> marker{{'N','D','I','M','S','0','0','1'}};
  if (wire.empty() || wire.size() > maxWireBytes)
    throw std::invalid_argument("inline tensor manifest exceeds packet bound");
  if (wire.size() < marker.size() ||
      !std::equal(marker.begin(), marker.end(), wire.begin()))
    return {wire, {}};
  std::size_t offset = marker.size();
  const auto manifest = readSizedBytesView(wire, offset, maxWireBytes);
  const auto segment = readSizedBytesView(wire, offset, maxWireBytes);
  if (manifest.empty() || segment.empty() || offset != wire.size())
    throw std::invalid_argument("invalid inline tensor manifest framing");
  return {manifest, segment};
}

std::vector<std::uint8_t>
encodeTensorObjectManifestContextCompact(
  const TensorObjectManifestV1& manifest)
{
  if (manifest.compactContextRequired) {
    throw std::invalid_argument("cannot encode an unrestored tensor manifest");
  }
  manifest.validate();
  std::vector<std::uint8_t> output;
  appendString(output, contextCompactManifestMagic(manifest.unpackedBytes != 0));
  appendCompactDigestValue(output, manifest.contentDigest);
  appendScalar<std::uint64_t>(output, manifest.totalBytes);
  appendScalar<std::uint64_t>(output, manifest.segmentSize);
  appendScalar<std::uint64_t>(output, manifest.segmentCount);
  std::vector<std::uint8_t> digestCommitmentInput;
  for (const auto& digest : manifest.orderedSegmentDigests) {
    appendBytes(digestCommitmentInput,
                reinterpret_cast<const std::uint8_t*>(digest.data()),
                digest.size());
  }
  appendCompactDigestValue(output, sha256TensorBytes(digestCommitmentInput));
  appendScalar<std::uint64_t>(output, manifest.createdAtMs);
  appendSizedBytes(output, manifest.producerSignature);
  if (manifest.unpackedBytes != 0) {
    appendScalar<std::uint64_t>(output, manifest.unpackedBytes);
  }
  if (output.size() > MAX_MANIFEST_WIRE_BYTES) {
    throw std::invalid_argument(
      "TensorObjectManifestV1 context-compact wire exceeds bound");
  }
  return output;
}

TensorObjectManifestV1
decodeTensorObjectManifest(const std::vector<std::uint8_t>& wire)
{
  return decodeTensorObjectManifestView(ndn::span<const std::uint8_t>(wire));
}

TensorObjectManifestV1
decodeTensorObjectManifestView(ndn::span<const std::uint8_t> wire)
{
  if (wire.empty() || wire.size() > MAX_MANIFEST_WIRE_BYTES) {
    throw std::invalid_argument("TensorObjectManifestV1 wire exceeds bound");
  }
  std::size_t offset = 0;
  const auto marker = readString(wire, offset);
  const bool packedContext = marker == contextCompactManifestMagic(true);
  const bool contextCompact = marker == contextCompactManifestMagic() || packedContext;
  if (contextCompact) {
    TensorObjectManifestV1 value;
    value.compactContextRequired = true;
    value.contentDigest = readCompactDigestValue(wire, offset);
    value.totalBytes = readScalar<std::uint64_t>(wire, offset);
    value.segmentSize = readScalar<std::uint64_t>(wire, offset);
    value.segmentCount = readScalar<std::uint64_t>(wire, offset);
    value.compactSegmentDigestCommitment = readCompactDigestValue(wire, offset);
    value.createdAtMs = readScalar<std::uint64_t>(wire, offset);
    value.producerSignature = readSizedBytes(wire, offset, 1U << 20);
    if (packedContext) {
      value.unpackedBytes = readScalar<std::uint64_t>(wire, offset);
      if (value.unpackedBytes == 0)
        throw std::invalid_argument("packed tensor manifest has no expansion size");
    }
    if (offset != wire.size()) {
      throw std::invalid_argument(
        "TensorObjectManifestV1 has trailing context-compact bytes");
    }
    value.validate();
    return value;
  }
  const bool packed = marker == "TensorObjectManifestV1Packed";
  if (marker != "TensorObjectManifestV1" && !packed) {
    throw std::invalid_argument("invalid TensorObjectManifestV1 marker");
  }
  TensorObjectManifestV1 value;
  value.capabilityDigest = readString(wire, offset);
  value.epochKeyId = readString(wire, offset);
  value.requester = readString(wire, offset);
  value.requestId = readString(wire, offset);
  value.attemptId = readString(wire, offset);
  value.planDigest = readString(wire, offset);
  value.groupId = readString(wire, offset);
  value.epoch = readString(wire, offset);
  value.operationIndex = readScalar<std::uint64_t>(wire, offset);
  value.round = readScalar<std::uint64_t>(wire, offset);
  value.operationKind = readString(wire, offset);
  value.producerRole = readString(wire, offset);
  value.producerRank = readScalar<std::uint64_t>(wire, offset);
  value.consumerRoles = readStrings(wire, offset);
  value.microbatch = readScalar<std::uint64_t>(wire, offset);
  value.sourceLayoutDigest = readString(wire, offset);
  value.targetLayoutDigest = readString(wire, offset);
  value.tensorId = readString(wire, offset);
  value.tensorDigest = readString(wire, offset);
  value.contentDigest = readString(wire, offset);
  value.totalBytes = readScalar<std::uint64_t>(wire, offset);
  value.segmentSize = readScalar<std::uint64_t>(wire, offset);
  value.segmentCount = readScalar<std::uint64_t>(wire, offset);
  value.orderedSegmentDigests = readStrings(wire, offset);
  value.createdAtMs = readScalar<std::uint64_t>(wire, offset);
  value.noProgressMs = readScalar<std::uint64_t>(wire, offset);
  value.hardDeadlineMs = readScalar<std::uint64_t>(wire, offset);
  value.endpointDigest = readString(wire, offset);
  value.manifestContractDigest = readString(wire, offset);
  if (packed) {
    value.unpackedBytes = readScalar<std::uint64_t>(wire, offset);
    if (value.unpackedBytes == 0)
      throw std::invalid_argument("packed tensor manifest has no expansion size");
  }
  value.producerSignature = readSizedBytes(wire, offset, 1U << 20);
  value.objectManifestDigest = readString(wire, offset);
  if (offset != wire.size()) {
    throw std::invalid_argument("TensorObjectManifestV1 has trailing bytes");
  }
  value.validate();
  return value;
}

std::size_t
tensorElementByteSize(TensorElementType elementType)
{
  return findTensorType(elementType).bytes;
}

const char*
tensorElementTypeName(TensorElementType elementType)
{
  return findTensorType(elementType).name;
}

TensorElementType
tensorElementTypeFromName(const std::string& name)
{
  const auto found = std::find_if(TENSOR_TYPES.begin(), TENSOR_TYPES.end(),
    [&name](const auto& item) { return name == item.name; });
  if (found == TENSOR_TYPES.end()) {
    throw std::invalid_argument("unsupported tensor element type label");
  }
  return found->type;
}

std::size_t
tensorPayloadBytes(const std::vector<NamedTensor>& tensors)
{
  std::size_t total = 0;
  for (const auto& tensor : tensors) {
    validateNamedTensor(tensor);
    if (tensor.name == generationEpochLineageTensorName()) {
      continue;
    }
    total += tensor.payload.size();
  }
  return total;
}

std::size_t
tensorPayloadBytes(const TensorBundle& bundle)
{
  if (!isEncodedTensorBundle(bundle.payload)) {
    return bundle.payload.size();
  }
  return tensorPayloadBytes(decodeTensorBundle(bundle.payload));
}

std::uint64_t
tensorStorageByteSize(TensorElementType elementType, const std::vector<std::int64_t>& shape)
{
  if (shape.size() > MAX_TENSOR_RANK) {
    throw std::invalid_argument("tensor bundle tensor rank exceeds limit");
  }
  std::uint64_t elements = 1;
  for (const auto dim : shape) {
    if (dim < 0 || static_cast<std::uint64_t>(dim) > MAX_TENSOR_DIMENSION) {
      throw std::invalid_argument("tensor bundle tensor dimension must be bounded and non-negative");
    }
    const auto value = static_cast<std::uint64_t>(dim);
    if (value != 0 && elements > std::numeric_limits<std::uint64_t>::max() / value) {
      throw std::invalid_argument("tensor bundle tensor shape overflows element count");
    }
    elements *= value;
  }
  const auto elementBytes = static_cast<std::uint64_t>(
    tensorElementByteSize(elementType));
  if (elements > MAX_TENSOR_PAYLOAD_BYTES / elementBytes) {
    throw std::invalid_argument("tensor bundle tensor payload exceeds limit");
  }
  const auto expectedBytes = elements * elementBytes;
  return expectedBytes;
}

namespace {

void
validateTensorValues(TensorElementType type, ndn::span<const std::uint8_t> payload)
{
  if (type == TensorElementType::Bool &&
      std::any_of(payload.begin(), payload.end(),
                  [](std::uint8_t value) { return value > 1; })) {
    throw std::invalid_argument("boolean tensor payload must contain only zero or one");
  }
}

void
validateTensorMetadata(const std::string& name, TensorElementType elementType,
                       const std::vector<std::int64_t>& shape, std::size_t payloadBytes)
{
  if (name.empty() || name.size() > MAX_TENSOR_NAME_BYTES) {
    throw std::invalid_argument("tensor bundle tensor name has invalid size");
  }
  const auto expectedBytes = tensorStorageByteSize(elementType, shape);
  if (payloadBytes != expectedBytes) {
    throw std::invalid_argument("tensor bundle tensor payload size does not match dtype and shape");
  }
}

} // namespace

void
validateNamedTensor(const NamedTensor& tensor)
{
  validateTensorMetadata(tensor.name, tensor.elementType, tensor.shape, tensor.payload.size());
  validateTensorValues(tensor.elementType,
    ndn::span<const std::uint8_t>(tensor.payload.data(), tensor.payload.size()));
}

void
validateNamedTensorView(const NamedTensorView& tensor)
{
  validateTensorMetadata(tensor.name, tensor.elementType, tensor.shape, tensor.payload.size());
  if (!tensor.payload.empty() && tensor.payload.data() == nullptr)
    throw std::invalid_argument("nonempty tensor view has no storage");
  validateTensorValues(tensor.elementType, tensor.payload);
}

bool
isEncodedTensorBundle(const std::vector<std::uint8_t>& payload)
{
  return hasMagic(payload, tensorBundleMagic());
}

std::optional<std::vector<std::uint8_t>>
tryPackTensorBundleForTransport(const std::vector<std::uint8_t>&)
{
  // Preserve the public ABI for installed callers; new publications use raw wire.
  return std::nullopt;
}

std::vector<std::uint8_t>
unpackTensorBundleFromTransport(const std::vector<std::uint8_t>& payload,
                               std::size_t maxExpansionBytes)
{
  const auto& magic = packedTensorBundleMagic();
  if (!hasMagic(payload, magic)) {
    return payload;
  }
  std::size_t offset = magic.size();
  const auto rawBytes = readScalar<std::uint64_t>(payload, offset);
  if (rawBytes < tensorBundleMagic().size() + sizeof(std::uint32_t) ||
      rawBytes > MAX_PACKED_TENSOR_BYTES || rawBytes > maxExpansionBytes ||
      payload.size() > MAX_PACKED_TENSOR_BYTES ||
      offset == payload.size()) {
    throw std::invalid_argument("packed tensor bundle size exceeds bounds");
  }
  std::vector<std::uint8_t> raw(static_cast<std::size_t>(rawBytes));
  uLongf decodedBytes = raw.size();
  uLong encodedBytes = payload.size() - offset;
  const auto result = uncompress2(raw.data(), &decodedBytes,
                                  payload.data() + offset, &encodedBytes);
  if (result != Z_OK || decodedBytes != rawBytes ||
      encodedBytes != payload.size() - offset || !hasMagic(raw, tensorBundleMagic())) {
    throw std::invalid_argument("packed tensor bundle is corrupt or non-canonical");
  }
  return raw;
}

std::vector<std::uint8_t>
float32Payload(std::initializer_list<float> values)
{
  std::vector<float> floats(values);
  std::vector<std::uint8_t> payload(floats.size() * sizeof(float));
  if (!payload.empty()) {
    std::memcpy(payload.data(), floats.data(), payload.size());
  }
  return payload;
}

NamedTensor
makeFloat32Tensor(std::string name,
                  std::vector<std::int64_t> shape,
                  const std::vector<std::uint8_t>& payload)
{
  NamedTensor tensor;
  tensor.name = std::move(name);
  tensor.elementType = TensorElementType::Float32;
  tensor.shape = std::move(shape);
  tensor.payload = payload;
  return tensor;
}

std::uint64_t
tensorBundleEncodedSize(const std::vector<TensorBundleEncodingMember>& members)
{
  if (members.size() > MAX_TENSOR_COUNT) {
    throw std::invalid_argument("tensor bundle tensor count exceeds limit");
  }
  std::uint64_t bytes = tensorBundleMagic().size() + sizeof(std::uint32_t);
  for (const auto& member : members) {
    if (member.nameBytes == 0 || member.nameBytes > MAX_TENSOR_NAME_BYTES ||
        member.rank > MAX_TENSOR_RANK || member.payloadBytes > MAX_TENSOR_PAYLOAD_BYTES)
      throw std::invalid_argument("tensor bundle encoding layout exceeds codec limits");
    const std::uint64_t framing = 3 * sizeof(std::uint32_t) + sizeof(std::uint64_t) +
      member.nameBytes + member.rank * sizeof(std::int64_t);
    if (member.payloadBytes > std::numeric_limits<std::uint64_t>::max() - framing ||
        framing + member.payloadBytes > std::numeric_limits<std::uint64_t>::max() - bytes)
      throw std::invalid_argument("tensor bundle encoded size overflows");
    bytes += framing + member.payloadBytes;
  }
  return bytes;
}

namespace {

template<typename Tensor>
std::vector<std::uint8_t>
encodeTensorBundleImpl(const std::vector<Tensor>& tensors)
{
  if (tensors.size() > MAX_TENSOR_COUNT)
    throw std::invalid_argument("tensor bundle tensor count exceeds limit");
  std::vector<TensorBundleEncodingMember> members;
  members.reserve(tensors.size());
  for (const auto& tensor : tensors) {
    if constexpr (std::is_same_v<Tensor, NamedTensor>) {
      validateNamedTensor(tensor);
    }
    else {
      validateNamedTensorView(tensor);
    }
    if (!tensor.payload.empty() && tensor.payload.data() == nullptr)
      throw std::invalid_argument("nonempty tensor payload has no storage");
    members.push_back({tensor.name.size(), tensor.shape.size(), tensor.payload.size()});
  }
  const auto encodedSize = tensorBundleEncodedSize(members);
  std::vector<std::uint8_t> output;
  if (encodedSize > output.max_size())
    throw std::length_error("tensor bundle encoded size exceeds vector limit");
  output.reserve(static_cast<std::size_t>(encodedSize));
  const auto& magic = tensorBundleMagic();
  appendBytes(output,
              reinterpret_cast<const std::uint8_t*>(magic.data()),
              magic.size());
  appendScalar<std::uint32_t>(output, static_cast<std::uint32_t>(tensors.size()));
  for (const auto& tensor : tensors) {
    appendScalar<std::uint32_t>(output, static_cast<std::uint32_t>(tensor.name.size()));
    appendBytes(output,
                reinterpret_cast<const std::uint8_t*>(tensor.name.data()),
                tensor.name.size());
    appendScalar<std::uint32_t>(output, static_cast<std::uint32_t>(tensor.elementType));
    appendScalar<std::uint32_t>(output, static_cast<std::uint32_t>(tensor.shape.size()));
    for (const auto dim : tensor.shape) {
      appendScalar<std::int64_t>(output, dim);
    }
    appendScalar<std::uint64_t>(output, static_cast<std::uint64_t>(tensor.payload.size()));
    appendBytes(output, tensor.payload.data(), tensor.payload.size());
  }
  return output;
}

} // namespace

std::uint64_t
tensorBundleWireSize(const LocalTensorBundle& local)
{
  std::vector<TensorBundleEncodingMember> members;
  members.reserve(local.tensors.size());
  for (const auto& tensor : local.tensors) {
    // The same metadata checks `encodeTensorBundle` applies, so a value that could not be encoded
    // does not get a size as if it could.
    validateTensorMetadata(tensor.name, tensor.elementType, tensor.shape,
                           tensor.payload.size());
    members.push_back({tensor.name.size(), tensor.shape.size(), tensor.payload.size()});
  }
  return tensorBundleEncodedSize(members);
}

namespace {

/** Count one codec operation and the tensor bytes it moved.
 *
 * C10 asks for the local handoff to show zero complete encodes and decodes, and the tensor codec
 * is the only place either can happen, so the count belongs here rather than at each caller.
 * These are counters on the existing statistics record; no new profiler is introduced.
 */
void
countCodecOperation(const std::shared_ptr<NativeWorkStatistics>& workStatistics,
                    const char* operation, std::uint64_t tensorBytes)
{
  if (!workStatistics) return;
  workStatistics->addCount(std::string("codec.") + operation + ".calls", 1);
  workStatistics->addCount(std::string("codec.") + operation + ".bytes", tensorBytes);
}

std::uint64_t
tensorBytesOf(const std::vector<NamedTensor>& tensors)
{
  std::uint64_t total = 0;
  for (const auto& tensor : tensors) total += tensor.payload.size();
  return total;
}

std::uint64_t
tensorBytesOf(const std::vector<NamedTensorView>& tensors)
{
  std::uint64_t total = 0;
  for (const auto& tensor : tensors) total += tensor.payload.size();
  return total;
}

} // namespace

std::vector<std::uint8_t>
encodeTensorBundle(const std::vector<NamedTensor>& tensors,
                   const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  NativeWorkScope work(workStatistics, "tensor-bundle-encode", NativeWorkKind::LOCAL);
  countCodecOperation(workStatistics, "encode", tensorBytesOf(tensors));
  return encodeTensorBundleImpl(tensors);
}

std::vector<std::uint8_t>
encodeTensorBundleViews(const std::vector<NamedTensorView>& tensors,
                        const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  NativeWorkScope work(workStatistics, "tensor-bundle-encode", NativeWorkKind::LOCAL);
  countCodecOperation(workStatistics, "encode", tensorBytesOf(tensors));
  return encodeTensorBundleImpl(tensors);
}

namespace {

template<typename Tensor>
std::vector<Tensor>
decodeTensorBundleImpl(const std::vector<std::uint8_t>& payload)
{
  const auto& magic = tensorBundleMagic();
  if (!isEncodedTensorBundle(payload)) {
    throw std::invalid_argument("payload is not an NDNSF-DI tensor bundle");
  }
  std::size_t offset = magic.size();
  const auto count = readScalar<std::uint32_t>(payload, offset);
  if (count > MAX_TENSOR_COUNT) {
    throw std::invalid_argument("tensor bundle tensor count exceeds limit");
  }
  std::vector<Tensor> tensors;
  tensors.reserve(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    const auto nameSize = readScalar<std::uint32_t>(payload, offset);
    if (nameSize == 0 || nameSize > MAX_TENSOR_NAME_BYTES) {
      throw std::invalid_argument("tensor bundle tensor name has invalid size");
    }
    auto nameBytes = readBytes(payload, offset, nameSize);
    Tensor tensor;
    tensor.name.assign(nameBytes.begin(), nameBytes.end());
    tensor.elementType = static_cast<TensorElementType>(
      readScalar<std::uint32_t>(payload, offset));
    const auto rank = readScalar<std::uint32_t>(payload, offset);
    if (rank > MAX_TENSOR_RANK) {
      throw std::invalid_argument("tensor bundle tensor rank exceeds limit");
    }
    tensor.shape.reserve(rank);
    for (std::uint32_t dim = 0; dim < rank; ++dim) {
      tensor.shape.push_back(readScalar<std::int64_t>(payload, offset));
    }
    const auto payloadSize = readScalar<std::uint64_t>(payload, offset);
    if (payloadSize > MAX_TENSOR_PAYLOAD_BYTES ||
        payloadSize > std::numeric_limits<std::size_t>::max()) {
      throw std::invalid_argument("tensor bundle tensor payload exceeds limit");
    }
    if constexpr (std::is_same_v<Tensor, NamedTensor>) {
      tensor.payload = readBytes(payload, offset, static_cast<std::size_t>(payloadSize));
    }
    else {
      if (offset > payload.size() || payloadSize > payload.size() - offset) {
        throw std::invalid_argument("truncated tensor bundle bytes");
      }
      tensor.payload = ndn::span<const std::uint8_t>(
        payload.data() + offset, static_cast<std::size_t>(payloadSize));
      offset += static_cast<std::size_t>(payloadSize);
    }
    if constexpr (std::is_same_v<Tensor, NamedTensor>) {
      validateNamedTensor(tensor);
    }
    else {
      validateNamedTensorView(tensor);
    }
    tensors.push_back(std::move(tensor));
  }
  if (offset != payload.size()) {
    throw std::invalid_argument("tensor bundle has trailing bytes");
  }
  return tensors;
}

} // namespace

std::vector<NamedTensor>
decodeTensorBundle(const std::vector<std::uint8_t>& payload,
                   const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  NativeWorkScope work(workStatistics, "tensor-bundle-decode", NativeWorkKind::LOCAL);
  countCodecOperation(workStatistics, "decode", payload.size());
  return decodeTensorBundleImpl<NamedTensor>(payload);
}

std::vector<NamedTensorView>
decodeTensorBundleViews(const std::vector<std::uint8_t>& payload,
                        const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  NativeWorkScope work(workStatistics, "tensor-bundle-decode", NativeWorkKind::LOCAL);
  countCodecOperation(workStatistics, "decode", payload.size());
  return decodeTensorBundleImpl<NamedTensorView>(payload);
}

std::vector<NamedTensorView>
decodeTensorBundleViews(const TensorBundle& bundle,
                        const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  if (bundle.localTensors) {
    // A local value and a wire payload cannot both be current. Guessing which is
    // newer would let a stale payload silently win, so the pair is refused.
    if (!bundle.payload.empty()) {
      throw std::invalid_argument(
        "tensor bundle carries both a local value and an encoded payload");
    }
    NativeWorkScope work(workStatistics, "tensor-bundle-local-view", NativeWorkKind::LOCAL);
    const auto& local = *bundle.localTensors;
    if (local.tensors.empty()) {
      throw std::invalid_argument("local tensor bundle holds no tensors");
    }
    if (!local.owner) {
      throw std::invalid_argument("local tensor bundle has no storage owner");
    }
    for (const auto& tensor : local.tensors) validateNamedTensorView(tensor);
    return local.tensors;
  }
  if (bundle.payload.empty()) {
    throw std::invalid_argument("tensor bundle carries neither a local value nor a payload");
  }
  return decodeTensorBundleViews(bundle.payload, workStatistics);
}

TensorBundle
materializeTensorBundleWire(const TensorBundle& bundle,
                            const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  if (!bundle.localTensors) {
    // Already wire: returning it as-is keeps a legitimate retransmission a reuse
    // rather than a second encoding of the same numbers.
    return bundle;
  }
  NativeWorkScope work(workStatistics, "tensor-bundle-materialize", NativeWorkKind::LOCAL);
  // The one place a local value is allowed to become bytes. Counting it separately from ordinary
  // encoding is what lets a report distinguish "the network boundary materialized once" from
  // "the hops kept re-encoding".
  if (workStatistics)
    workStatistics->addCount("codec.materialize.calls", 1);
  const auto views = decodeTensorBundleViews(bundle, workStatistics);
  TensorBundle wire;
  wire.name = bundle.name;
  wire.payload = encodeTensorBundleViews(views, workStatistics);
  wire.expectedBytes = wire.payload.size();
  wire.expectedSegments = bundle.expectedSegments;
  wire.transferObservation = bundle.transferObservation;
  return wire;
}

namespace {

float
readBinary16(const std::uint8_t* source)
{
  static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
  std::uint16_t bits;
  std::memcpy(&bits, source, sizeof(bits));
  const auto exponent = (bits >> 10) & 0x1f;
  const auto fraction = bits & 0x3ff;
  if (exponent == 0) {
    const float magnitude = std::ldexp(static_cast<float>(fraction), -24);
    return (bits & 0x8000) != 0 ? -magnitude : magnitude;
  }

  const auto floatExponent = exponent == 0x1f ? 0xff : exponent + 112;
  const auto wire = (std::uint32_t(bits & 0x8000) << 16) |
                    (std::uint32_t(floatExponent) << 23) |
                    (std::uint32_t(fraction) << 13);
  float value;
  std::memcpy(&value, &wire, sizeof(value));
  return value;
}

// Convert once after reduction, using round-to-nearest, ties-to-even.
std::uint16_t
encodeBinary16(float value)
{
  static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
  std::uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  const auto sign = static_cast<std::uint16_t>((bits >> 16) & 0x8000);
  const auto exponent = static_cast<int>((bits >> 23) & 0xff);
  auto fraction = bits & 0x7fffff;
  if (exponent == 0xff) {
    return sign | (fraction == 0 ? 0x7c00 : 0x7e00);
  }

  const int halfExponent = exponent - 112;
  if (halfExponent > 30) {
    return sign | 0x7c00;
  }
  if (halfExponent < -10) {
    return sign;
  }

  unsigned shift = 13;
  if (halfExponent <= 0) {
    shift = 14 - halfExponent;
    fraction |= 0x800000;
  }
  const auto halfway = std::uint32_t(1) << (shift - 1);
  const auto rounded = (fraction + halfway - 1 + ((fraction >> shift) & 1)) >> shift;
  const auto biased = static_cast<std::uint32_t>(std::max(halfExponent, 0)) << 10;
  return sign | static_cast<std::uint16_t>(biased + rounded);
}

void
accumulateFloat16PairRange(const std::uint8_t* first, const std::uint8_t* second,
                          std::uint8_t* output, std::size_t size)
{
  constexpr auto width = sizeof(std::uint16_t);
  for (std::size_t offset = 0; offset < size; offset += width) {
    float sum = readBinary16(first + offset);
    sum += readBinary16(second + offset);
    const auto narrowed = encodeBinary16(sum);
    std::memcpy(output + offset, &narrowed, width);
  }
}

#if (defined(__x86_64__) || defined(__amd64__)) && \
    (defined(__GNUC__) || defined(__clang__))

bool
overlapsWithDisplacement(const std::uint8_t* output, std::size_t outputSize,
                         const std::uint8_t* input, std::size_t inputSize)
{
  // Exact in-place output is sequential and safe: each element is read before it is
  // written. A partial overlap with a displacement does not have that property.
  if (output == input || outputSize == 0 || inputSize == 0) {
    return false;
  }
  const auto outputBegin = reinterpret_cast<std::uintptr_t>(output);
  const auto inputBegin = reinterpret_cast<std::uintptr_t>(input);
  return outputBegin < inputBegin
    ? inputBegin - outputBegin < outputSize
    : outputBegin - inputBegin < inputSize;
}

bool
hasAvxFloat16Conversion()
{
  static const bool supported = [] {
    // GCC 9 does not recognize "f16c" in __builtin_cpu_supports. AVX reports the
    // OS-enabled state, while leaf 1 still supplies the hardware F16C bit.
    if (!__builtin_cpu_supports("avx")) {
      return false;
    }
    unsigned int eax = 0;
    unsigned int ebx = 0;
    unsigned int ecx = 0;
    unsigned int edx = 0;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
      return false;
    }
    return (ecx & bit_F16C) != 0;
  }();
  return supported;
}

bool
hasDefaultFloatingPointEnvironment()
{
  // Bits 6 through 15 hold DAZ, the exception masks, rounding control and FTZ.
  // The reset value keeps traps and denormal handling identical to the scalar path.
  return (_mm_getcsr() & 0xffc0U) == 0x1f80U;
}

__attribute__((target("avx,f16c")))
void
accumulateTwoFloat16Avx(const std::uint8_t* first, const std::uint8_t* second,
                       std::uint8_t* output, std::size_t size)
{
  constexpr std::size_t lanes = 8;
  constexpr std::size_t blockBytes = lanes * sizeof(std::uint16_t);
  const __m128i exponentMask = _mm_set1_epi16(0x7c00);
  std::size_t offset = 0;
  for (; offset + blockBytes <= size; offset += blockBytes) {
    __m128i firstBits;
    __m128i secondBits;
    std::memcpy(&firstBits, first + offset, sizeof(firstBits));
    std::memcpy(&secondBits, second + offset, sizeof(secondBits));
    const auto firstExponent = _mm_and_si128(firstBits, exponentMask);
    const auto secondExponent = _mm_and_si128(secondBits, exponentMask);
    const auto nonFinite = _mm_or_si128(_mm_cmpeq_epi16(firstExponent, exponentMask),
                                        _mm_cmpeq_epi16(secondExponent, exponentMask));
    if (_mm_movemask_epi8(nonFinite) != 0) {
      // The original pair arithmetic owns NaN sign/payload and infinity policy.
      accumulateFloat16PairRange(first + offset, second + offset, output + offset,
                                blockBytes);
      continue;
    }
    const __m256 firstValues = _mm256_cvtph_ps(firstBits);
    const __m256 secondValues = _mm256_cvtph_ps(secondBits);
    const __m256 sum = _mm256_add_ps(firstValues, secondValues);
    const __m128i narrowed = _mm256_cvtps_ph(
      sum, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    std::memcpy(output + offset, &narrowed, sizeof(narrowed));
  }
  accumulateFloat16PairRange(first + offset, second + offset, output + offset,
                            size - offset);
}

#endif

void
validateSumTensor(const NamedTensorView& tensor)
{
  if (tensor.elementType != TensorElementType::Float32 &&
      tensor.elementType != TensorElementType::Float16) {
    throw std::invalid_argument(
      "tensor sum requires float32 or float16 contributions: " + tensor.name);
  }
  validateNamedTensorView(tensor);
}

void
validateSumTensorMatches(const NamedTensorView& expected, const NamedTensorView& actual)
{
  if (actual.name != expected.name ||
      actual.elementType != expected.elementType ||
      actual.shape != expected.shape ||
      actual.payload.size() != expected.payload.size()) {
    throw std::invalid_argument("tensor sum contributions disagree on " + expected.name);
  }
}

void
accumulateFloat32Payload(ndn::span<std::uint8_t> into,
                         ndn::span<const std::uint8_t> from)
{
  // Float32 values must be read at four-byte alignment. A view borrows whatever storage its
  // producer owns, and that storage is only byte-aligned in general: an encoded bundle's
  // payload is a vector of bytes, and a tensor inside it starts at a framing offset. Casting
  // such a pointer to float* is unaligned access, which is undefined behaviour and on some
  // targets a fault. The bytes are copied into a float first, so the arithmetic never
  // depends on how the payload happened to be allocated.
  const auto count = into.size() / sizeof(float);
  auto* destination = into.data();
  const auto* source = from.data();
  for (std::size_t value = 0; value < count; ++value) {
    float addend = 0.0f;
    std::memcpy(&addend, source + value * sizeof(float), sizeof(float));
    float sum = 0.0f;
    std::memcpy(&sum, destination + value * sizeof(float), sizeof(float));
    sum += addend;
    std::memcpy(destination + value * sizeof(float), &sum, sizeof(float));
  }
}

void
sumFloat16MemberInSealedOrder(
  ndn::span<std::uint8_t> into,
  const std::vector<std::vector<NamedTensorView>>& contributions,
  std::size_t member)
{
  // Callers have already validated the contribution count and matching payload sizes.
  if (contributions.size() == 1) {
    // A singleton contributes its exact bytes; a widen/narrow round trip could canonicalize a NaN.
    if (!into.empty()) {
      std::memcpy(into.data(), contributions.front()[member].payload.data(), into.size());
    }
    return;
  }
  // Two contributions are a single add per element, so a vector block can preserve the
  // scalar order exactly. Longer chains keep their original scalar accumulation.
  if (contributions.size() == 2) {
    const auto& first = contributions[0][member].payload;
    const auto& second = contributions[1][member].payload;
#if (defined(__x86_64__) || defined(__amd64__)) && \
    (defined(__GNUC__) || defined(__clang__))
    if (!into.empty() && hasAvxFloat16Conversion() &&
        hasDefaultFloatingPointEnvironment() &&
        !overlapsWithDisplacement(into.data(), into.size(), first.data(), first.size()) &&
        !overlapsWithDisplacement(into.data(), into.size(), second.data(), second.size())) {
      accumulateTwoFloat16Avx(first.data(), second.data(), into.data(), into.size());
      return;
    }
#endif
    accumulateFloat16PairRange(first.data(), second.data(), into.data(), into.size());
    return;
  }
  // Accumulate one element at a time in sealed contribution order, then round once.
  constexpr auto width = sizeof(std::uint16_t);
  for (std::size_t offset = 0; offset < into.size(); offset += width) {
    float sum = readBinary16(contributions.front()[member].payload.data() + offset);
    for (std::size_t index = 1; index < contributions.size(); ++index) {
      sum += readBinary16(contributions[index][member].payload.data() + offset);
    }
    const auto narrowed = encodeBinary16(sum);
    std::memcpy(into.data() + offset, &narrowed, width);
  }
}

} // namespace

TensorBundle
sumTensorBundleViews(const std::string& outputScope,
                     const std::vector<std::vector<NamedTensorView>>& contributions,
                     const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  NativeWorkScope work(workStatistics, "tensor-bundle-sum", NativeWorkKind::LOCAL);
  // A SUM writes one accumulator and encodes nothing: the result is handed on as a local value.
  // Counting both the sum and its resulting bytes lets a report separate the arithmetic from any
  // encoding a later hop might still do.
  if (workStatistics) workStatistics->addCount("sum.accumulators", 1);
  if (contributions.empty()) {
    throw std::invalid_argument("tensor sum has no contributions");
  }
  const auto& first = contributions.front();
  if (first.empty()) {
    throw std::invalid_argument("tensor sum contribution holds no tensors");
  }
  for (const auto& tensor : first) validateSumTensor(tensor);
  // One accumulator, sized once from the first contribution. Every later
  // contribution must match it exactly; a mismatch is a contract violation, not
  // something to broadcast or truncate.
  std::vector<NamedTensor> totals;
  totals.reserve(first.size());
  for (const auto& tensor : first) {
    NamedTensor total;
    total.name = tensor.name;
    total.elementType = tensor.elementType;
    total.shape = tensor.shape;
    total.payload.assign(tensor.payload.begin(), tensor.payload.end());
    totals.push_back(std::move(total));
  }
  for (std::size_t index = 1; index < contributions.size(); ++index) {
    const auto& next = contributions[index];
    if (next.size() != first.size()) {
      throw std::invalid_argument(
        "tensor sum contributions disagree on tensor count");
    }
    for (std::size_t member = 0; member < next.size(); ++member) {
      validateSumTensorMatches(first[member], next[member]);
      if (next[member].elementType == TensorElementType::Float16) continue;
      accumulateFloat32Payload(totals[member].payload, next[member].payload);
    }
  }
  // The validation above proved every contribution for this output has the same type,
  // shape and byte count. Float16 accumulates in float in sealed order and rounds once.
  for (std::size_t member = 0; member < first.size() && contributions.size() > 1; ++member) {
    if (totals[member].elementType != TensorElementType::Float16) continue;
    sumFloat16MemberInSealedOrder(totals[member].payload, contributions, member);
  }
  // The result owns its bytes, and the views point into that owner through a
  // shared record so the two cannot be separated.
  struct OwnedTensors
  {
    std::vector<NamedTensor> tensors;
  };
  auto owner = std::make_shared<const OwnedTensors>(OwnedTensors{std::move(totals)});
  auto local = std::make_shared<LocalTensorBundle>();
  local->owner = owner;
  local->tensors.reserve(owner->tensors.size());
  for (const auto& tensor : owner->tensors) {
    NamedTensorView view;
    view.name = tensor.name;
    view.elementType = tensor.elementType;
    view.shape = tensor.shape;
    view.payload = ndn::span<const std::uint8_t>(tensor.payload.data(),
                                                 tensor.payload.size());
    local->tensors.push_back(std::move(view));
  }
  TensorBundle result;
  result.name = outputScope;
  std::uint64_t summedBytes = 0;
  for (const auto& tensor : local->tensors) summedBytes += tensor.payload.size();
  const auto wireSizeFor = [&local] (const std::shared_ptr<LocalTensorBundle>& value) {
    return tensorBundleWireSize(*value);
  };
  if (workStatistics) {
    workStatistics->addCount("sum.tensors", local->tensors.size());
    workStatistics->addCount("sum.bytes", summedBytes);
  }
  // `expectedBytes` keeps wire semantics (D7:161), so it costs what this value would take to cross
  // a boundary -- the codec's framing and metadata, not the raw tensor bytes. The raw size is still
  // counted above, under its own name, because that is the memory actually held.
  result.expectedBytes = wireSizeFor(local);
  result.localTensors = std::move(local);
  return result;
}

void
sumSingleTensorBundleViewsInto(
  const std::vector<std::vector<NamedTensorView>>& contributions,
  ndn::span<std::uint8_t> output,
  const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  NativeWorkScope work(workStatistics, "tensor-bundle-sum", NativeWorkKind::LOCAL);
  if (workStatistics) workStatistics->addCount("sum.accumulators", 1);
  if (contributions.empty()) {
    throw std::invalid_argument("tensor sum has no contributions");
  }
  // Validate every contribution and the destination before the first write. A rejected sum must
  // leave the caller's borrowed output untouched.
  const NamedTensorView* first = nullptr;
  for (const auto& contribution : contributions) {
    if (contribution.size() != 1) {
      throw std::invalid_argument(
        "single tensor sum contribution must hold exactly one tensor");
    }
    const auto& tensor = contribution.front();
    validateSumTensor(tensor);
    if (first == nullptr) {
      first = &tensor;
    }
    else {
      validateSumTensorMatches(*first, tensor);
    }
  }
  if (!output.empty() && output.data() == nullptr) {
    throw std::invalid_argument("tensor sum output has no storage");
  }
  if (output.size() != first->payload.size()) {
    throw std::invalid_argument(
      "tensor sum output size does not match its contribution");
  }

  if (first->elementType == TensorElementType::Float32) {
    if (!output.empty()) {
      std::memcpy(output.data(), first->payload.data(), output.size());
    }
    for (std::size_t index = 1; index < contributions.size(); ++index) {
      accumulateFloat32Payload(output, contributions[index].front().payload);
    }
  }
  else {
    sumFloat16MemberInSealedOrder(output, contributions, 0);
  }

  if (workStatistics) {
    workStatistics->addCount("sum.tensors", 1);
    workStatistics->addCount("sum.bytes", output.size());
    // Paired with the owned-bundle counters so a report can distinguish the direct borrowed-output
    // path without reinterpreting sum.accumulators.
    workStatistics->addCount("sum.directOutput", 1);
  }
}

namespace {

template<typename Tensor>
const Tensor&
findTensorImpl(const std::vector<Tensor>& tensors, const std::string& name)
{
  for (const auto& tensor : tensors) {
    if (tensor.name == name) {
      return tensor;
    }
  }
  throw std::out_of_range("tensor bundle has no tensor: " + name);
}

template<typename Tensor>
std::vector<Tensor>
selectTensorsImpl(const std::vector<Tensor>& tensors,
                  const std::vector<std::string>& names)
{
  if (names.empty()) {
    return tensors;
  }
  std::vector<Tensor> selected;
  selected.reserve(names.size());
  std::set<std::string> seen;
  for (const auto& name : names) {
    if (!seen.insert(name).second) {
      continue;
    }
    selected.push_back(findTensorImpl(tensors, name));
  }
  return selected;
}

} // namespace

const NamedTensor&
findTensor(const std::vector<NamedTensor>& tensors, const std::string& name)
{
  return findTensorImpl(tensors, name);
}

std::vector<NamedTensor>
selectTensors(const std::vector<NamedTensor>& tensors, const std::vector<std::string>& names)
{
  return selectTensorsImpl(tensors, names);
}

std::vector<NamedTensorView>
selectTensorViews(const std::vector<NamedTensorView>& tensors,
                  const std::vector<std::string>& names)
{
  return selectTensorsImpl(tensors, names);
}

TensorBundle
makeEncodedTensorBundle(std::string name, const std::vector<NamedTensor>& tensors)
{
  TensorBundle bundle;
  bundle.name = std::move(name);
  bundle.payload = encodeTensorBundle(tensors);
  bundle.expectedBytes = bundle.payload.size();
  return bundle;
}

TensorBundle
makeEncodedTensorBundleViews(std::string name, const std::vector<NamedTensorView>& tensors)
{
  TensorBundle bundle;
  bundle.name = std::move(name);
  bundle.payload = encodeTensorBundleViews(tensors);
  bundle.expectedBytes = bundle.payload.size();
  return bundle;
}

TensorBundle
selectTensorBundle(std::string name,
                   const TensorBundle& bundle,
                   const std::vector<std::string>& tensorNames)
{
  if (tensorNames.empty()) {
    TensorBundle copy = bundle;
    copy.name = std::move(name);
    return copy;
  }
  if (bundle.localTensors) {
    auto local = std::make_shared<LocalTensorBundle>();
    local->owner = bundle.localTensors;
    local->tensors = selectTensorViews(bundle.localTensors->tensors, tensorNames);
    TensorBundle selected;
    selected.name = std::move(name);
    selected.expectedBytes = tensorBundleWireSize(*local);
    selected.localTensors = std::move(local);
    return selected;
  }
  if (!isEncodedTensorBundle(bundle.payload)) {
    throw std::invalid_argument(
      "cannot select named tensors from a non-encoded tensor bundle");
  }
  auto selected = selectTensorViews(decodeTensorBundleViews(bundle.payload), tensorNames);
  return makeEncodedTensorBundleViews(std::move(name), selected);
}

const std::string&
generationEpochLineageTensorName()
{
  static const std::string name = "__ndnsf_generation_epoch_lineage_v1";
  return name;
}

std::size_t
generationEpochLineageWireSize(const GenerationEpochLineageV1& lineage)
{
  return encodeGenerationEpochLineage(lineage).size();
}

TensorBundle
attachGenerationEpochLineage(const TensorBundle& bundle,
                             const GenerationEpochLineageV1& lineage)
{
  if (bundle.localTensors) {
    // Attaching adds one small lineage tensor to a value whose tensors stay where they are.
    // Re-encoding the payload would copy every activation just to carry a few bytes of
    // metadata, so the lineage gets its own backing and the resulting views point at both:
    // the original owner for the value, the new one for the lineage.
    const auto& reserved = generationEpochLineageTensorName();
    const auto views = decodeTensorBundleViews(bundle);
    if (std::any_of(views.begin(), views.end(), [&] (const auto& tensor) {
          return tensor.name == reserved;
        })) {
      throw std::invalid_argument("generation lineage tensor is duplicated");
    }
    auto wire = encodeGenerationEpochLineage(lineage);
    auto lineageOwner = std::make_shared<const std::vector<std::uint8_t>>(std::move(wire));
    auto local = std::make_shared<LocalTensorBundle>();
    local->tensors = views;
    NamedTensorView lineageView;
    lineageView.name = reserved;
    lineageView.elementType = TensorElementType::UInt8;
    lineageView.shape = {static_cast<std::int64_t>(lineageOwner->size())};
    lineageView.payload = ndn::span<const std::uint8_t>(lineageOwner->data(),
                                                        lineageOwner->size());
    local->tensors.push_back(lineageView);
    // One owner record holds both backings, so no single reader can keep half the value alive.
    struct CombinedOwner
    {
      std::shared_ptr<const LocalTensorBundle> value;
      std::shared_ptr<const std::vector<std::uint8_t>> lineage;
    };
    local->owner = std::make_shared<const CombinedOwner>(
      CombinedOwner{bundle.localTensors, std::move(lineageOwner)});
    TensorBundle result;
    result.name = bundle.name;
    // `expectedBytes` is the wire size of what this value now holds, so it is recomputed from the
    // transformed views rather than from the previous total plus the lineage payload: the added
    // tensor also contributes its name and framing, and the old total described a different set of
    // tensors. My first version added only the payload length, which understated the value and made
    // the runtime's independent size check reject it.
    result.expectedBytes = tensorBundleWireSize(*local);
    result.localTensors = std::move(local);
    result.transferObservation = bundle.transferObservation;
    return result;
  }
  if (!isEncodedTensorBundle(bundle.payload)) {
    throw std::invalid_argument(
      "generation lineage requires an encoded tensor bundle");
  }
  auto result = encodeGenerationBoundViews(bundle.name, decodeTensorBundleViews(bundle), lineage);
  result.expectedSegments = bundle.expectedSegments;
  return result;
}

TensorBundle
encodeGenerationBoundViews(std::string name, std::vector<NamedTensorView> views,
                           const GenerationEpochLineageV1& lineage,
                           const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  const auto& reserved = generationEpochLineageTensorName();
  if (std::any_of(views.begin(), views.end(), [&] (const auto& tensor) {
        return tensor.name == reserved;
      })) {
    throw std::invalid_argument("generation lineage tensor is duplicated");
  }
  const auto wire = encodeGenerationEpochLineage(lineage);
  views.push_back({reserved, TensorElementType::UInt8,
                   {static_cast<std::int64_t>(wire.size())}, {wire.data(), wire.size()}});
  TensorBundle result;
  result.name = std::move(name);
  result.payload = encodeTensorBundleViews(views, workStatistics);
  result.expectedBytes = result.payload.size();
  return result;
}

namespace {

/** Locate the one reserved generation-lineage view, rejecting duplicate or malformed metadata.
 *
 * Admission and the compatibility extractor share this check so both see the same error and
 * ordering for one decoded view list.
 */
const NamedTensorView*
findGenerationEpochLineageView(const std::vector<NamedTensorView>& views)
{
  const auto& reserved = generationEpochLineageTensorName();
  const auto found = std::find_if(views.begin(), views.end(), [&] (const auto& tensor) {
    return tensor.name == reserved;
  });
  if (found == views.end()) {
    return nullptr;
  }
  if (std::find_if(std::next(found), views.end(), [&] (const auto& tensor) {
        return tensor.name == reserved;
      }) != views.end() || found->elementType != TensorElementType::UInt8 ||
      found->shape.size() != 1 ||
      static_cast<std::uint64_t>(found->shape.front()) != found->payload.size()) {
    throw std::invalid_argument("generation lineage tensor is malformed");
  }
  return &*found;
}

// Moving the wire vector preserves the storage referenced by the decoded views.
TensorBundle
makeStrippedGenerationLineageBundle(TensorBundle&& bundle, std::vector<NamedTensorView> views)
{
  if (views.empty()) {
    throw std::invalid_argument("generation lineage cannot be the only tensor");
  }
  auto local = std::make_shared<LocalTensorBundle>();
  local->tensors = std::move(views);
  if (bundle.localTensors) {
    local->owner = bundle.localTensors->owner;
  }
  else {
    local->owner = std::make_shared<const std::vector<std::uint8_t>>(std::move(bundle.payload));
  }
  TensorBundle result;
  result.name = std::move(bundle.name);
  result.expectedBytes = tensorBundleWireSize(*local);
  result.expectedSegments = bundle.localTensors ? 0 : bundle.expectedSegments;
  result.readCredit = std::move(bundle.readCredit);
  result.localTensors = std::move(local);
  result.transferObservation = std::move(bundle.transferObservation);
  return result;
}

} // namespace

std::optional<GenerationEpochLineageV1>
extractGenerationEpochLineage(const TensorBundle& bundle)
{
  if (!bundle.localTensors && !isEncodedTensorBundle(bundle.payload)) {
    return std::nullopt;
  }
  const auto tensors = decodeTensorBundleViews(bundle);
  const auto* found = findGenerationEpochLineageView(tensors);
  if (found == nullptr) {
    return std::nullopt;
  }
  return decodeGenerationEpochLineage(found->payload);
}

TensorBundleTransferMetadata
inspectTensorBundleForTransfer(const TensorBundle& bundle)
{
  TensorBundleTransferMetadata metadata;
  // A raw legacy payload has no bundle metadata to parse: its own bytes are the
  // wire size and it cannot carry a generation lineage.
  if (!bundle.localTensors && !isEncodedTensorBundle(bundle.payload)) {
    metadata.tensorBytes = bundle.payload.size();
    return metadata;
  }
  // Decode once for both metadata reads; the bundle-aware overload also rejects
  // a local value paired with a wire payload before either representation wins.
  const auto views = decodeTensorBundleViews(bundle);
  const auto* found = findGenerationEpochLineageView(views);
  if (found != nullptr) {
    metadata.lineage = decodeGenerationEpochLineage(found->payload);
  }
  if (bundle.localTensors) {
    // The current sequence reports the empty wire payload's size for a local
    // value; local tensors never contribute wire bytes.
    return metadata;
  }
  for (const auto& view : views) {
    if (view.name == generationEpochLineageTensorName()) continue;
    metadata.tensorBytes += view.payload.size();
  }
  return metadata;
}

TensorBundle
stripGenerationEpochLineage(const TensorBundle& bundle)
{
  if (bundle.localTensors) {
    // Removing one name is metadata work: the remaining views keep the same owner.
    const auto& reserved = generationEpochLineageTensorName();
    const auto views = decodeTensorBundleViews(bundle);
    auto local = std::make_shared<LocalTensorBundle>();
    for (const auto& view : views) {
      if (view.name == reserved) continue;
      local->tensors.push_back(view);
    }
    if (local->tensors.size() == views.size()) return bundle;
    if (local->tensors.empty()) {
      throw std::invalid_argument("generation lineage cannot be the only tensor");
    }
    local->owner = bundle.localTensors->owner;
    TensorBundle result;
    result.name = bundle.name;
    // Same rule in the other direction: removing the lineage tensor changes the wire size, so the
    // field is recomputed instead of carrying the pre-strip total forward.
    result.expectedBytes = tensorBundleWireSize(*local);
    result.localTensors = std::move(local);
    result.transferObservation = bundle.transferObservation;
    return result;
  }
  if (!isEncodedTensorBundle(bundle.payload)) {
    return bundle;
  }
  auto tensors = decodeTensorBundleViews(bundle.payload);
  const auto& reserved = generationEpochLineageTensorName();
  const auto originalSize = tensors.size();
  tensors.erase(std::remove_if(tensors.begin(), tensors.end(), [&] (const auto& tensor) {
                  return tensor.name == reserved;
                }), tensors.end());
  if (tensors.size() == originalSize) {
    return bundle;
  }
  if (tensors.empty()) {
    throw std::invalid_argument("generation lineage cannot be the only tensor");
  }
  TensorBundle result;
  result.name = bundle.name;
  result.payload = encodeTensorBundleViews(tensors);
  result.expectedBytes = result.payload.size();
  result.expectedSegments = bundle.expectedSegments;
  // Remove lineage from the model-facing payload without discarding the
  // runtime-only transport observation used by Provider accounting.
  result.transferObservation = bundle.transferObservation;
  return result;
}

TensorBundle
stripGenerationEpochLineageZeroCopy(TensorBundle&& bundle)
{
  if (bundle.localTensors) {
    return stripGenerationEpochLineage(bundle);
  }
  if (!isEncodedTensorBundle(bundle.payload)) {
    return std::move(bundle);
  }
  auto views = decodeTensorBundleViews(bundle.payload);
  const auto& reserved = generationEpochLineageTensorName();
  const auto originalSize = views.size();
  views.erase(std::remove_if(views.begin(), views.end(), [&] (const auto& tensor) {
                return tensor.name == reserved;
              }), views.end());
  if (views.size() == originalSize) {
    return std::move(bundle);
  }
  return makeStrippedGenerationLineageBundle(std::move(bundle), std::move(views));
}

TensorBundle
admitAndStripGenerationEpochLineage(
  TensorBundle&& bundle,
  const std::function<void(const GenerationEpochLineageV1&)>& validate)
{
  if (!bundle.localTensors && !isEncodedTensorBundle(bundle.payload)) {
    throw std::runtime_error("GENERATION_EPOCH_LINEAGE_MISSING");
  }
  auto views = decodeTensorBundleViews(bundle);
  const auto* found = findGenerationEpochLineageView(views);
  if (found == nullptr) {
    throw std::runtime_error("GENERATION_EPOCH_LINEAGE_MISSING");
  }
  validate(decodeGenerationEpochLineage(found->payload));
  views.erase(views.begin() + (found - views.data()));
  return makeStrippedGenerationLineageBundle(std::move(bundle), std::move(views));
}

namespace {

std::size_t
resolvedAxis(const RedistributionSpec& redistribution, const NamedTensor& tensor)
{
  if (tensor.shape.empty()) {
    throw std::invalid_argument("redistribution requires a ranked tensor");
  }
  const auto rank = static_cast<std::int64_t>(tensor.shape.size());
  const auto axis = redistribution.axis < 0
    ? rank + redistribution.axis
    : redistribution.axis;
  if (axis < 0 || axis >= rank) {
    throw std::invalid_argument("redistribution axis is outside tensor rank");
  }
  return static_cast<std::size_t>(axis);
}

std::size_t
dimensionProduct(const std::vector<std::int64_t>& shape,
                 std::size_t begin,
                 std::size_t end)
{
  std::size_t value = 1;
  for (std::size_t index = begin; index < end; ++index) {
    if (shape[index] <= 0 ||
        static_cast<std::uint64_t>(shape[index]) >
          std::numeric_limits<std::size_t>::max() / value) {
      throw std::invalid_argument("redistribution tensor shape is invalid");
    }
    value *= static_cast<std::size_t>(shape[index]);
  }
  return value;
}

NamedTensor
scatterTensor(const NamedTensor& source,
              const RedistributionSpec& redistribution,
              std::uint64_t consumerRank)
{
  const auto found = std::find(redistribution.consumerRanks.begin(),
                               redistribution.consumerRanks.end(),
                               consumerRank);
  if (found == redistribution.consumerRanks.end()) {
    throw std::invalid_argument(
      "redistribution consumer rank is outside certified cover");
  }
  const auto shardIndex = static_cast<std::size_t>(
    std::distance(redistribution.consumerRanks.begin(), found));
  const auto shardCount = redistribution.consumerRanks.size();
  const auto axis = resolvedAxis(redistribution, source);
  const auto axisSize = static_cast<std::size_t>(source.shape[axis]);
  if (axisSize % shardCount != 0) {
    throw std::invalid_argument(
      "SCATTER tensor axis is not divisible by consumer rank count");
  }

  const auto outer = dimensionProduct(source.shape, 0, axis);
  const auto inner = dimensionProduct(source.shape, axis + 1, source.shape.size());
  const auto shardAxisSize = axisSize / shardCount;
  const auto elementBytes = tensorElementByteSize(source.elementType);
  const auto shardBlockBytes = shardAxisSize * inner * elementBytes;
  const auto sourceBlockBytes = axisSize * inner * elementBytes;

  NamedTensor shard = source;
  shard.shape[axis] = static_cast<std::int64_t>(shardAxisSize);
  shard.payload.clear();
  shard.payload.reserve(outer * shardBlockBytes);
  for (std::size_t outerIndex = 0; outerIndex < outer; ++outerIndex) {
    const auto offset = outerIndex * sourceBlockBytes +
                        shardIndex * shardBlockBytes;
    shard.payload.insert(shard.payload.end(),
                         source.payload.begin() + static_cast<std::ptrdiff_t>(offset),
                         source.payload.begin() +
                           static_cast<std::ptrdiff_t>(offset + shardBlockBytes));
  }
  validateNamedTensor(shard);
  return shard;
}

NamedTensor
gatherTensor(const std::map<std::uint64_t, NamedTensor>& shards,
             const RedistributionSpec& redistribution)
{
  if (shards.size() != redistribution.producerRanks.size()) {
    throw std::invalid_argument(
      "GATHER input does not cover every certified producer rank");
  }
  std::vector<const NamedTensor*> ordered;
  ordered.reserve(redistribution.producerRanks.size());
  for (const auto rank : redistribution.producerRanks) {
    const auto shard = shards.find(rank);
    if (shard == shards.end()) {
      throw std::invalid_argument(
        "GATHER input is missing a certified producer rank");
    }
    ordered.push_back(&shard->second);
  }

  NamedTensor gathered = *ordered.front();
  const auto axis = resolvedAxis(redistribution, gathered);
  std::size_t gatheredAxisSize = 0;
  for (const auto* shard : ordered) {
    validateNamedTensor(*shard);
    if (shard->name != gathered.name ||
        shard->elementType != gathered.elementType ||
        shard->shape.size() != gathered.shape.size()) {
      throw std::invalid_argument("GATHER tensor metadata mismatch");
    }
    for (std::size_t dimension = 0; dimension < gathered.shape.size(); ++dimension) {
      if (dimension != axis && shard->shape[dimension] != gathered.shape[dimension]) {
        throw std::invalid_argument("GATHER tensor non-axis shape mismatch");
      }
    }
    gatheredAxisSize += static_cast<std::size_t>(shard->shape[axis]);
  }

  const auto outer = dimensionProduct(gathered.shape, 0, axis);
  const auto inner = dimensionProduct(
    gathered.shape, axis + 1, gathered.shape.size());
  const auto elementBytes = tensorElementByteSize(gathered.elementType);
  gathered.shape[axis] = static_cast<std::int64_t>(gatheredAxisSize);
  gathered.payload.clear();
  gathered.payload.reserve(
    outer * gatheredAxisSize * inner * elementBytes);
  for (std::size_t outerIndex = 0; outerIndex < outer; ++outerIndex) {
    for (const auto* shard : ordered) {
      const auto shardAxisSize = static_cast<std::size_t>(shard->shape[axis]);
      const auto shardBlockBytes = shardAxisSize * inner * elementBytes;
      const auto offset = outerIndex * shardBlockBytes;
      gathered.payload.insert(
        gathered.payload.end(),
        shard->payload.begin() + static_cast<std::ptrdiff_t>(offset),
        shard->payload.begin() +
          static_cast<std::ptrdiff_t>(offset + shardBlockBytes));
    }
  }
  validateNamedTensor(gathered);
  return gathered;
}

} // namespace

std::map<std::string, TensorBundle>
applyCertifiedTensorRedistributions(const RoleExecutionContext& context)
{
  auto transformed = context.inputsByScope;
  std::set<std::string> completedTransportScopes;
  for (const auto& item : context.inputEdgesByScope) {
    const auto& scope = item.first;
    const auto& edge = item.second;
    if (edge.redistributions.empty()) {
      continue;
    }
    const auto transportScope = edge.transportScope.empty()
      ? scope
      : edge.transportScope;
    if (!completedTransportScopes.insert(transportScope).second) {
      continue;
    }
    const auto input = context.inputsByScope.find(scope);
    if (input == context.inputsByScope.end() ||
        !isEncodedTensorBundle(input->second.payload)) {
      throw std::invalid_argument(
        "certified redistribution requires an encoded tensor bundle");
    }
    auto tensors = decodeTensorBundle(input->second.payload);
    for (const auto& redistribution : edge.redistributions) {
      if (redistribution.operation == "GATHER" ||
          redistribution.operation == "RESHARD") {
        std::map<std::uint64_t, NamedTensor> shards;
        for (const auto& candidate : context.inputEdgesByScope) {
          const auto& candidateEdge = candidate.second;
          const auto candidateTransportScope = candidateEdge.transportScope.empty()
            ? candidate.first
            : candidateEdge.transportScope;
          if (candidateTransportScope != transportScope) {
            continue;
          }
          if (!candidateEdge.redistributionProducerRank) {
            throw std::invalid_argument(
              "GATHER projection is missing its producer rank");
          }
          const auto candidateInput = context.inputsByScope.find(candidate.first);
          if (candidateInput == context.inputsByScope.end() ||
              !isEncodedTensorBundle(candidateInput->second.payload)) {
            throw std::invalid_argument(
              "GATHER requires an encoded input from every producer rank");
          }
          const auto candidateTensors =
            decodeTensorBundle(candidateInput->second.payload);
          if (!shards.emplace(
                *candidateEdge.redistributionProducerRank,
                findTensor(candidateTensors, redistribution.tensor)).second) {
            throw std::invalid_argument("GATHER has a duplicate producer rank");
          }
          transformed.erase(candidate.first);
        }
        auto tensor = std::find_if(
          tensors.begin(), tensors.end(), [&] (const NamedTensor& candidate) {
            return candidate.name == redistribution.tensor;
          });
        if (tensor == tensors.end()) {
          throw std::invalid_argument(
            "redistribution tensor is absent from encoded input bundle");
        }
        auto gathered = gatherTensor(shards, redistribution);
        if (redistribution.operation == "RESHARD") {
          if (!edge.redistributionConsumerRank) {
            throw std::invalid_argument(
              "RESHARD projection is missing its consumer rank");
          }
          gathered = scatterTensor(
            gathered, redistribution, *edge.redistributionConsumerRank);
        }
        *tensor = std::move(gathered);
        continue;
      }
      if (redistribution.operation != "SCATTER") {
        throw std::invalid_argument(
          "certified redistribution operation is not implemented");
      }
      if (!edge.redistributionConsumerRank) {
        throw std::invalid_argument(
          "SCATTER projection is missing its consumer rank");
      }
      auto tensor = std::find_if(
        tensors.begin(), tensors.end(), [&] (const NamedTensor& candidate) {
          return candidate.name == redistribution.tensor;
        });
      if (tensor == tensors.end()) {
        throw std::invalid_argument(
          "redistribution tensor is absent from encoded input bundle");
      }
      *tensor = scatterTensor(
        *tensor, redistribution, *edge.redistributionConsumerRank);
    }
    const auto outputScope = transportScope;
    if (outputScope != scope) {
      transformed.erase(scope);
    }
    transformed[outputScope] = makeEncodedTensorBundle(outputScope, tensors);
  }
  return transformed;
}

namespace {

/** A contribution is summable only if it is a whole number of float32 elements.
 * The first contribution is checked too: an empty or misaligned payload accepted
 * as the initial value would poison every later sum, and it would never be
 * examined again because the accumulator already exists.
 */
void
requireSummablePayload(const TensorBundle& contribution)
{
  if (contribution.payload.empty() ||
      contribution.payload.size() % sizeof(float) != 0) {
    throw std::invalid_argument(
      "step SUM contribution is empty or not a whole number of float32 elements");
  }
}

} // namespace

void
accumulateTensorBundle(std::map<std::string, TensorBundle>& accumulator,
                       const std::string& slot, const TensorBundle& contribution)
{
  requireSummablePayload(contribution);
  const auto found = accumulator.find(slot);
  if (found == accumulator.end()) {
    accumulator.emplace(slot, contribution);
    return;
  }
  auto& target = found->second;
  // A SUM over mismatched contributions would silently produce a wrong tensor,
  // so the contract is enforced here rather than left to the arithmetic below.
  if (target.name != contribution.name ||
      contribution.payload.size() != target.payload.size()) {
    throw std::invalid_argument(
      "step SUM contributions disagree on tensor identity or payload size");
  }
  // Read and write through memcpy: a payload is a byte vector, so its storage is only
  // byte-aligned and casting it to float* is unaligned access. AddressSanitizer's companion
  // UBSan check reported exactly this in the sibling sum helper.
  const auto elements = target.payload.size() / sizeof(float);
  auto* sum = target.payload.data();
  const auto* addend = contribution.payload.data();
  for (std::size_t index = 0; index < elements; ++index) {
    const auto offset = index * sizeof(float);
    float addendValue = 0.0f;
    std::memcpy(&addendValue, addend + offset, sizeof(float));
    float sumValue = 0.0f;
    std::memcpy(&sumValue, sum + offset, sizeof(float));
    sumValue += addendValue;
    std::memcpy(sum + offset, &sumValue, sizeof(float));
  }
}

void
accumulateDecodedTensorBundle(std::map<std::string, TensorBundle>& accumulator,
                              const std::string& slot,
                              const std::vector<NamedTensor>& contribution,
                              const std::string& bundleName)
{
  if (contribution.empty()) {
    throw std::invalid_argument("step SUM contribution has no tensors");
  }
  // SUM reduces one tensor: the partial both ranks contribute. More than one
  // tensor would make the reduction order-dependent, so it is refused rather
  // than silently reduced over the first one.
  if (contribution.size() != 1) {
    throw std::invalid_argument(
      "step SUM contribution must carry exactly one tensor");
  }
  const auto& tensor = contribution.front();
  if (tensor.elementType != TensorElementType::Float32) {
    throw std::invalid_argument(
      "step SUM contribution is not float32");
  }
  if (tensor.payload.empty() || tensor.payload.size() % sizeof(float) != 0) {
    throw std::invalid_argument(
      "step SUM contribution payload is empty or not a whole number of float32 elements");
  }

  const auto existing = accumulator.find(slot);
  if (existing == accumulator.end()) {
    // Encode a fresh single-tensor bundle so the accumulator has the same wire
    // shape every other step input has.
    TensorBundle initial;
    initial.name = bundleName;
    initial.payload = encodeTensorBundle({tensor});
    initial.expectedBytes = initial.payload.size();
    accumulator.emplace(slot, std::move(initial));
    return;
  }

  // Later contributions must match the accumulated tensor exactly. The
  // accumulator is decoded to compare, because the stored form is a bundle.
  const auto decoded = decodeTensorBundle(existing->second.payload);
  if (decoded.size() != 1 || decoded.front().name != tensor.name ||
      decoded.front().elementType != tensor.elementType ||
      decoded.front().shape != tensor.shape ||
      decoded.front().payload.size() != tensor.payload.size()) {
    // Report what disagreed: a reduction over two rank partials fails on shape or identity
    // for reasons a caller cannot guess from the message alone.
    throw std::invalid_argument(
      std::string("step SUM contributions disagree on tensor identity, type, shape or "
                  "size: accumulated name=") + decoded.front().name +
      " type=" + std::to_string(static_cast<int>(decoded.front().elementType)) +
      " payload=" + std::to_string(decoded.front().payload.size()) +
      " vs name=" + tensor.name +
      " type=" + std::to_string(static_cast<int>(tensor.elementType)) +
      " payload=" + std::to_string(tensor.payload.size()));
  }
  const auto elements = tensor.payload.size() / sizeof(float);
  std::vector<std::uint8_t> sum(decoded.front().payload);
  auto* target = sum.data();
  const auto* addend = tensor.payload.data();
  for (std::size_t index = 0; index < elements; ++index) {
    const auto offset = index * sizeof(float);
    float addendValue = 0.0f;
    std::memcpy(&addendValue, addend + offset, sizeof(float));
    float sumValue = 0.0f;
    std::memcpy(&sumValue, target + offset, sizeof(float));
    sumValue += addendValue;
    std::memcpy(target + offset, &sumValue, sizeof(float));
  }

  auto replaced = decoded.front();
  replaced.payload = std::move(sum);
  TensorBundle updated;
  updated.name = existing->second.name;
  updated.payload = encodeTensorBundle({replaced});
  updated.expectedBytes = updated.payload.size();
  existing->second = std::move(updated);
}

} // namespace ndnsf::di
