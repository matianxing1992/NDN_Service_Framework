#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"

#include <boost/scope_exit.hpp>
#include <openssl/sha.h>

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

// preadv2 is a glibc wrapper over the Linux preadv2 syscall. Older glibc
// releases have no symbol to link, so only use it on Linux with glibc >= 2.26.
#if defined(__linux__) && defined(__GLIBC__) && defined(__GLIBC_PREREQ) && defined(__USE_GNU)
#if __GLIBC_PREREQ(2, 26)
#define NDNSF_DI_HAVE_PREADV2 1
#endif
#endif

#ifdef NDNSF_DI_HAVE_PREADV2
// Stable Linux UAPI RWF_DONTCACHE value; older SDK headers do not define it.
#ifndef RWF_DONTCACHE
#define RWF_DONTCACHE 0x80
#endif
#endif

namespace ndnsf::di::deepseek {
namespace {

constexpr std::uint64_t MAX_TENSORS = 1'000'000;
constexpr std::uint64_t MAX_METADATA = 1'000'000;
constexpr std::uint64_t MAX_DIMS = 8;
constexpr std::uint64_t MAX_STRING = 64 * 1024 * 1024;
constexpr std::uint64_t MAX_METADATA_VALUE = 64 * 1024 * 1024;
constexpr unsigned MAX_ARRAY_DEPTH = 8;
constexpr std::uint64_t INTEGRITY_BLOCK_BYTES = 1 << 20;

[[noreturn]] void
fail(const std::string& code, const std::string& detail = {})
{
  throw std::runtime_error(detail.empty() ? code : code + ": " + detail);
}

std::uint64_t
parseUnsigned(const std::string& text, const char* code)
{
  if (text.empty() || text.front() < '0' || text.front() > '9')
    fail(code);
  try {
    std::size_t consumed = 0;
    const auto value = std::stoull(text, &consumed);
    if (consumed != text.size())
      fail(code);
    return value;
  } catch (const std::runtime_error&) {
    throw;
  } catch (...) {
    fail(code);
  }
}

class Reader
{
public:
  explicit Reader(const std::filesystem::path& path, bool dropBehind = false)
    : m_fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK))
    , m_dropBehind(dropBehind)
  {
    if (m_fd < 0)
      fail("GGUF_OPEN_FAILED", path.string());
    struct stat info{};
    if (::fstat(m_fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0) {
      ::close(m_fd);
      fail("GGUF_SIZE_FAILED", path.string());
    }
    m_size = static_cast<std::uint64_t>(info.st_size);
  }

  Reader(const Reader&) = delete;
  Reader& operator=(const Reader&) = delete;

  explicit Reader(const std::vector<std::uint8_t>& verifiedBytes)
    : m_bytes(&verifiedBytes)
    , m_size(verifiedBytes.size())
  {
  }

  ~Reader()
  {
    if (m_fd >= 0)
      ::close(m_fd);
  }

  std::uint64_t
  size() const noexcept
  {
    return m_size;
  }

  void
  limitReads(std::uint64_t bytes)
  {
    if (bytes < m_position)
      fail("GGUF_INDEX_BUDGET");
    m_readLimit = std::min(bytes, m_size);
  }

  std::uint64_t
  readLimit() const noexcept
  {
    return m_readLimit == 0 ? m_size : m_readLimit;
  }

  std::uint64_t
  position() const noexcept
  {
    return m_position;
  }

  void
  seek(std::uint64_t position)
  {
    if (position > readLimit())
      fail("GGUF_TRUNCATED", "seek beyond read bound");
    m_position = position;
  }

  void
  read(void* destination, std::size_t bytes)
  {
    if (bytes > readLimit() - m_position)
      fail("GGUF_TRUNCATED", "read beyond read bound");
    if (m_bytes) {
      if (bytes != 0)
        std::memcpy(destination, m_bytes->data() + m_position, bytes);
      m_position += bytes;
      return;
    }
    auto* out = static_cast<char*>(destination);
    for (std::size_t done = 0; done < bytes;) {
      const auto count = readAt(out + done, bytes - done);
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        fail("GGUF_TRUNCATED", "read failed");
      done += static_cast<std::size_t>(count);
      m_position += static_cast<std::size_t>(count);
    }
  }

  template<typename T>
  T
  readNumber()
  {
    static_assert(sizeof(T) <= 8 && std::is_integral<T>::value, "integer only");
    std::array<std::uint8_t, sizeof(T)> bytes{};
    read(bytes.data(), bytes.size());
    std::make_unsigned_t<T> bits = 0;
    for (std::size_t index = 0; index < bytes.size(); ++index)
      bits |= static_cast<std::make_unsigned_t<T>>(bytes[index]) << (8 * index);
    T value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
  }

  std::string
  readString()
  {
    const auto length = readNumber<std::uint64_t>();
    if (length > MAX_STRING || length > readLimit() - m_position)
      fail("GGUF_STRING_LENGTH", std::to_string(length));
    std::string value(length, '\0');
    if (length)
      read(value.data(), static_cast<std::size_t>(length));
    return value;
  }

  void
  skip(std::uint64_t bytes)
  {
    if (bytes > m_size - m_position)
      fail("GGUF_TRUNCATED", "skip beyond file");
    seek(m_position + bytes);
  }

private:
  ssize_t
  readAt(char* destination, std::size_t bytes)
  {
#ifdef NDNSF_DI_HAVE_PREADV2
    if (m_dropBehind) {
      struct iovec iov{};
      iov.iov_base = destination;
      iov.iov_len = bytes;
      const auto count = ::preadv2(m_fd, &iov, 1, static_cast<off_t>(m_position),
                                   RWF_DONTCACHE);
      if (count >= 0)
        return count;
      if (errno != ENOSYS && errno != EOPNOTSUPP)
        return count;
      // The kernel or filesystem rejects drop-behind: keep hashing this
      // descriptor with buffered reads from the same offset.
      m_dropBehind = false;
    }
#endif
    return ::pread(m_fd, destination, bytes, static_cast<off_t>(m_position));
  }

  int m_fd = -1;
  const std::vector<std::uint8_t>* m_bytes = nullptr;
  std::uint64_t m_size = 0;
  std::uint64_t m_position = 0;
  std::uint64_t m_readLimit = 0;
  [[maybe_unused]] bool m_dropBehind = false;
};

struct BlockLayout
{
  std::uint64_t elements;
  std::uint64_t bytes;
};

BlockLayout
layoutOf(GgufTensorType type)
{
  switch (type) {
  case GgufTensorType::F32: return {1, 4};
  case GgufTensorType::F16: return {1, 2};
  case GgufTensorType::BF16: return {1, 2};
  case GgufTensorType::I8: return {1, 1};
  case GgufTensorType::I16: return {1, 2};
  case GgufTensorType::I32: return {1, 4};
  case GgufTensorType::I64: return {1, 8};
  case GgufTensorType::F64: return {1, 8};
  case GgufTensorType::Q4_0: return {32, 18};
  case GgufTensorType::Q4_1: return {32, 20};
  case GgufTensorType::Q5_0: return {32, 22};
  case GgufTensorType::Q5_1: return {32, 24};
  case GgufTensorType::Q8_0: return {32, 34};
  case GgufTensorType::Q8_1: return {32, 36};
  case GgufTensorType::Q2_K: return {256, 84};
  case GgufTensorType::Q3_K: return {256, 110};
  case GgufTensorType::Q4_K: return {256, 144};
  case GgufTensorType::Q5_K: return {256, 176};
  case GgufTensorType::Q6_K: return {256, 210};
  case GgufTensorType::Q8_K: return {256, 292};
  case GgufTensorType::IQ2_XXS: return {256, 66};
  case GgufTensorType::IQ2_XS: return {256, 74};
  case GgufTensorType::IQ3_XXS: return {256, 98};
  case GgufTensorType::IQ1_S: return {256, 50};
  case GgufTensorType::IQ4_NL: return {32, 18};
  case GgufTensorType::IQ3_S: return {256, 110};
  case GgufTensorType::IQ2_S: return {256, 82};
  case GgufTensorType::IQ4_XS: return {256, 136};
  case GgufTensorType::IQ1_M: return {256, 56};
  case GgufTensorType::TQ1_0: return {256, 54};
  case GgufTensorType::TQ2_0: return {256, 66};
  case GgufTensorType::MXFP4: return {32, 17};
  case GgufTensorType::NVFP4: return {64, 36};
  case GgufTensorType::Q1_0: return {128, 18};
  }
  fail("GGUF_TENSOR_TYPE_UNSUPPORTED", std::to_string(static_cast<std::uint32_t>(type)));
}

std::uint64_t
checkedMultiply(std::uint64_t left, std::uint64_t right, const char* code)
{
  if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left)
    fail(code);
  return left * right;
}

std::uint64_t
alignUp(std::uint64_t value, std::uint64_t alignment)
{
  if (alignment == 0 || alignment > (std::uint64_t{1} << 31))
    fail("GGUF_ALIGNMENT_INVALID");
  const auto remainder = value % alignment;
  return remainder == 0 ? value : checkedMultiply(value / alignment + 1, alignment,
                                                  "GGUF_ALIGNMENT_OVERFLOW");
}

void
skipValues(Reader& reader, std::uint32_t type, std::uint64_t count,
           unsigned depth, std::uint64_t& budget);

void
skipValue(Reader& reader, std::uint32_t type, unsigned depth, std::uint64_t& budget)
{
  if (budget == 0)
    fail("GGUF_METADATA_BUDGET");
  --budget;
  switch (type) {
  case 0: case 1: case 7: reader.skip(1); return;
  case 2: case 3: reader.skip(2); return;
  case 4: case 5: case 6: reader.skip(4); return;
  case 10: case 11: case 12: reader.skip(8); return;
  case 8: {
    const auto length = reader.readNumber<std::uint64_t>();
    if (length > MAX_STRING || length > reader.size() - reader.position())
      fail("GGUF_STRING_LENGTH", std::to_string(length));
    reader.skip(length);
    return;
  }
  case 9: {
    if (depth >= MAX_ARRAY_DEPTH)
      fail("GGUF_METADATA_DEPTH");
    const auto elementType = reader.readNumber<std::uint32_t>();
    const auto count = reader.readNumber<std::uint64_t>();
    skipValues(reader, elementType, count, depth + 1, budget);
    return;
  }
  default:
    fail("GGUF_METADATA_TYPE", std::to_string(type));
  }
}

void
skipValues(Reader& reader, std::uint32_t type, std::uint64_t count,
           unsigned depth, std::uint64_t& budget)
{
  if (count > MAX_METADATA || count > reader.size() - reader.position())
    fail("GGUF_ARRAY_COUNT", std::to_string(count));
  for (std::uint64_t index = 0; index < count; ++index)
    skipValue(reader, type, depth, budget);
}

std::string
scalarValue(Reader& reader, std::uint32_t type)
{
  switch (type) {
  case 0: return std::to_string(reader.readNumber<std::uint8_t>());
  case 1: return std::to_string(reader.readNumber<std::int8_t>());
  case 2: return std::to_string(reader.readNumber<std::uint16_t>());
  case 3: return std::to_string(reader.readNumber<std::int16_t>());
  case 4: return std::to_string(reader.readNumber<std::uint32_t>());
  case 5: return std::to_string(reader.readNumber<std::int32_t>());
  case 6: {
    std::uint32_t raw = reader.readNumber<std::uint32_t>();
    float value;
    std::memcpy(&value, &raw, sizeof(value));
    return std::to_string(value);
  }
  case 7: return reader.readNumber<std::uint8_t>() ? "true" : "false";
  case 8: {
    auto value = reader.readString();
    if (value.size() > 65536)
      value = value.substr(0, 65536) + "...";
    return value;
  }
  case 10: return std::to_string(reader.readNumber<std::uint64_t>());
  case 11: return std::to_string(reader.readNumber<std::int64_t>());
  case 12: {
    std::uint64_t raw = reader.readNumber<std::uint64_t>();
    double value;
    std::memcpy(&value, &raw, sizeof(value));
    return std::to_string(value);
  }
  default: fail("GGUF_METADATA_TYPE", std::to_string(type));
  }
}

} // namespace

std::uint64_t
nativeGgufTypeBlockElements(GgufTensorType type)
{
  return layoutOf(type).elements;
}

std::uint64_t
nativeGgufTypeBlockBytes(GgufTensorType type)
{
  return layoutOf(type).bytes;
}

std::uint64_t
nativeGgufTensorBytes(GgufTensorType type, const std::vector<std::uint64_t>& shape)
{
  const auto layout = layoutOf(type);
  std::uint64_t elements = 1;
  for (const auto dimension : shape) {
    if (dimension == 0)
      fail("GGUF_TENSOR_SHAPE_EMPTY");
    elements = checkedMultiply(elements, dimension, "GGUF_TENSOR_SHAPE_OVERFLOW");
  }
  if (elements % layout.elements != 0)
    fail("GGUF_TENSOR_SHAPE_BLOCK_MISMATCH");
  return checkedMultiply(elements / layout.elements, layout.bytes,
                         "GGUF_TENSOR_BYTES_OVERFLOW");
}

GgufRoutedExpertSlice
nativeGgufRoutedExpertSlice(const GgufShardIndex& index,
                            const std::string& tensorName,
                            std::uint64_t expertId)
{
  if (tensorName.find("_exps") == std::string::npos &&
      tensorName.find(".experts.") == std::string::npos)
    fail("GGUF_ROUTED_EXPERT_ROLE", tensorName);
  const auto tensor = std::find_if(index.tensors.begin(), index.tensors.end(),
    [&](const GgufTensorInfo& entry) { return entry.name == tensorName; });
  if (tensor == index.tensors.end())
    fail("GGUF_TENSOR_NOT_FOUND", tensorName);
  if (tensor->shape.empty() || tensor->shape.back() == 0)
    fail("GGUF_ROUTED_EXPERT_SHAPE", tensorName);
  const auto expertCount = tensor->shape.back();
  if (expertId >= expertCount)
    fail("GGUF_ROUTED_EXPERT_RANGE", tensorName);
  if (tensor->dataBytes % expertCount != 0)
    fail("GGUF_ROUTED_EXPERT_STRIDE", tensorName);
  const auto stride = tensor->dataBytes / expertCount;
  return {tensor->name, expertId, expertCount,
          tensor->absoluteOffset + expertId * stride, stride};
}

namespace {

std::uint64_t
integrityBlockCount(std::uint64_t bytes)
{
  return bytes / INTEGRITY_BLOCK_BYTES + (bytes % INTEGRITY_BLOCK_BYTES != 0);
}

bool
isSha256(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
         std::all_of(value.begin() + 7, value.end(), [](char character) {
           return (character >= 'a' && character <= 'f') ||
                  (character >= '0' && character <= '9');
         });
}

class VerifiedBlockReader
{
public:
  explicit VerifiedBlockReader(const GgufShardIndex& index)
    : m_index(index)
    , m_input(index.path)
  {
    if (m_input.size() != m_index.fileSize)
      fail("GGUF_INTEGRITY_FILE", m_index.path);
    if (m_index.blockDigests.empty() ||
        m_index.blockDigests.size() != integrityBlockCount(m_index.fileSize))
      fail("GGUF_INTEGRITY_RANGE", m_index.path);
  }

  void
  read(std::uint64_t offset, std::uint8_t* destination, std::size_t length)
  {
    if (offset > m_index.fileSize || length > m_index.fileSize - offset)
      fail("GGUF_INTEGRITY_RANGE", m_index.path);
    const auto end = offset + length;
    for (auto position = offset; position < end;) {
      const auto number = position / INTEGRITY_BLOCK_BYTES;
      const auto start = number * INTEGRITY_BLOCK_BYTES;
      if (number != m_number) {
        m_number.reset();
        m_block.resize(std::min(INTEGRITY_BLOCK_BYTES, m_index.fileSize - start));
        m_input.seek(start);
        m_input.read(m_block.data(), m_block.size());
        if (nativePlanningDigest(m_block.data(), m_block.size()) !=
            m_index.blockDigests.at(number))
          fail("GGUF_BLOCK_DIGEST_MISMATCH", m_index.path + ":" + std::to_string(number));
        m_number = number;
      }
      const auto bytes = std::min(end, start + m_block.size()) - position;
      std::copy_n(m_block.data() + (position - start), bytes, destination + (position - offset));
      position += bytes;
    }
  }

private:
  const GgufShardIndex& m_index;
  Reader m_input;
  std::optional<std::uint64_t> m_number;
  std::vector<std::uint8_t> m_block;
};

std::vector<std::uint8_t>
readVerifiedRange(const std::filesystem::path& path, const GgufShardIndex& index,
                  std::uint64_t offset, std::uint64_t length)
{
  if (path != index.path || offset > index.fileSize || length > index.fileSize - offset ||
      length > std::numeric_limits<std::size_t>::max())
    fail("GGUF_INTEGRITY_RANGE", path.string());
  VerifiedBlockReader input(index);
  std::vector<std::uint8_t> result(static_cast<std::size_t>(length));
  input.read(offset, result.data(), result.size());
  return result;
}

void
decodeIq4NlRow(const std::vector<std::uint8_t>& encoded, float* output)
{
  constexpr std::array<int, 16> LEVELS = {
    -127, -104, -83, -65, -49, -35, -22, -10, 1, 13, 25, 38, 53, 69, 89, 113};
  for (std::size_t offset = 0; offset < encoded.size(); offset += 18, output += 32) {
    const auto bits = std::uint16_t(encoded[offset]) | (std::uint16_t(encoded[offset + 1]) << 8);
    const auto exponent = (bits >> 10) & 31;
    const auto fraction = bits & 1023;
    if (exponent == 31)
      fail("GGUF_ENGRAM_SCALE");
    const auto magnitude = exponent == 0 ? std::ldexp(static_cast<float>(fraction), -24)
      : std::ldexp(static_cast<float>(1024 + fraction), exponent - 25);
    const auto scale = (bits & 0x8000) ? -magnitude : magnitude;
    for (std::size_t element = 0; element < 16; ++element) {
      const auto codes = encoded[offset + 2 + element];
      output[element] = scale * LEVELS[codes & 15];
      output[16 + element] = scale * LEVELS[codes >> 4];
    }
  }
}

std::uint32_t
readEngramScalar(Reader& reader, std::uint32_t type, const std::string& key)
{
  if (type != 4)
    fail("GGUF_ENGRAM_METADATA_TYPE", key);
  return reader.readNumber<std::uint32_t>();
}

template<typename T>
std::vector<T>
readTypedMetadataArray(Reader& reader, std::uint32_t type, std::uint32_t expectedElementType,
                       const std::string& key, const char* scope, std::uint64_t maxCount,
                       bool allowEmpty = false)
{
  if (type != 9 || reader.readNumber<std::uint32_t>() != expectedElementType)
    fail(std::string(scope) + "_METADATA_TYPE", key);
  const auto count = reader.readNumber<std::uint64_t>();
  if ((!allowEmpty && count == 0) || count > maxCount ||
      count > (reader.size() - reader.position()) / sizeof(T))
    fail(std::string(scope) + "_METADATA_COUNT", key);
  std::vector<T> result(static_cast<std::size_t>(count));
  for (auto& value : result)
    value = reader.readNumber<T>();
  return result;
}

template<typename T>
std::vector<T>
readEngramArray(Reader& reader, std::uint32_t type, std::uint32_t expectedElementType,
                const std::string& key)
{
  return readTypedMetadataArray<T>(reader, type, expectedElementType, key,
                                   "GGUF_ENGRAM", MAX_METADATA);
}

template<typename Visitor>
void
visitVerifiedMetadata(const GgufShardIndex& index, const char* scope, Visitor&& visit)
{
  if (index.blockDigests.empty())
    fail(std::string(scope) + "_UNVERIFIED_SHARD", index.path);
  if (index.dataOffset < 24 || index.dataOffset > MAX_METADATA_VALUE)
    fail(std::string(scope) + "_HEADER_BUDGET", index.path);
  const auto header = readVerifiedRange(index.path, index, 0, index.dataOffset);
  Reader reader(header);
  char magic[4];
  reader.read(magic, sizeof(magic));
  if (std::memcmp(magic, "GGUF", 4) != 0 || reader.readNumber<std::uint32_t>() != 3)
    fail(std::string(scope) + "_HEADER", index.path);
  reader.skip(sizeof(std::uint64_t)); // Tensor count.
  const auto count = reader.readNumber<std::uint64_t>();
  if (count != index.metadataCount || count > MAX_METADATA)
    fail(std::string(scope) + "_HEADER", index.path);

  std::set<std::string> seen;
  for (std::uint64_t entry = 0; entry < count; ++entry) {
    const auto key = reader.readString();
    if (!seen.insert(key).second)
      fail("GGUF_METADATA_DUPLICATE", key);
    const auto type = reader.readNumber<std::uint32_t>();
    if (!visit(reader, key, type)) {
      std::uint64_t budget = MAX_METADATA * 16;
      skipValue(reader, type, 0, budget);
    }
  }
}

GgufPipelineGraph
readPipelineGraph(const GgufShardIndex& index)
{
  constexpr std::uint32_t MAX_LAYERS = 1024;
  constexpr auto SCOPE = "GGUF_PIPELINE_GRAPH";
  GgufPipelineGraph graph;
  std::uint32_t blockCount = 0;
  auto& compressed = graph.compressedAttention;
  std::int32_t candidate = -1;
  std::optional<float> uniformExpertClamp;
  std::optional<float> uniformSharedClamp;
  std::vector<std::int32_t> ratios;
  std::optional<std::vector<std::uint32_t>> kvSources;
  std::optional<std::vector<std::uint32_t>> indexSources;
  const std::map<std::string_view, std::uint32_t*> scalars = {
    {"deepseek41.block_count", &blockCount},
    {"deepseek41.context_length", &graph.maxContextTokens},
    {"deepseek41.embedding_length", &graph.hiddenSize},
    {"deepseek41.hyper_connection.count", &graph.hiddenStreams},
    {"deepseek41.hyper_connection.sinkhorn_iterations", &graph.sinkhornIterations},
    {"deepseek41.expert_count", &graph.moeRouting.expertCount},
    {"deepseek41.expert_used_count", &graph.moeRouting.topK},
    {"deepseek41.expert_feed_forward_length", &graph.moeRouting.intermediateSize},
    {"deepseek41.expert_shared_count", &graph.moeRouting.sharedExpertCount},
    {"deepseek41.expert_gating_func", &graph.moeRouting.gatingFunction},
    {"deepseek41.expert_group_count", &graph.moeRouting.groupCount},
    {"deepseek41.expert_group_used_count", &graph.moeRouting.usedGroupCount},
    {"deepseek41.attention.head_count", &graph.windowAttention.heads},
    {"deepseek41.attention.head_count_kv", &graph.windowAttention.kvHeads},
    {"deepseek41.attention.key_length", &graph.windowAttention.keyWidth},
    {"deepseek41.attention.value_length", &graph.windowAttention.valueWidth},
    {"deepseek41.attention.q_lora_rank", &graph.windowAttention.queryRank},
    {"deepseek41.attention.output_group_count", &graph.windowAttention.outputGroups},
    {"deepseek41.attention.output_lora_rank", &graph.windowAttention.outputRank},
    {"deepseek41.attention.sliding_window", &graph.windowAttention.window},
    {"deepseek41.rope.dimension_count", &graph.windowAttention.rotaryWidth},
    {"deepseek41.attention.indexer.head_count", &compressed.indexHeads},
    {"deepseek41.attention.indexer.key_length", &compressed.indexWidth},
    {"deepseek41.attention.indexer.top_k", &compressed.indexTopK},
    {"deepseek41.attention.indexer.candidate_block_size", &compressed.candidateBlockSize},
    {"deepseek41.attention.indexer.candidate_top_k_blocks", &compressed.candidateTopK},
    {"deepseek41.rope.scaling.original_context_length", &compressed.originalContextTokens},
  };
  const std::map<std::string_view, float*> rotaryScalars = {
    {"deepseek41.rope.freq_base", &graph.windowAttention.rotaryBase},
    {"deepseek41.attention.compress_rope_freq_base", &compressed.rotaryBase},
    {"deepseek41.rope.scaling.factor", &compressed.rotaryFactor},
    {"deepseek41.rope.scaling.yarn_beta_fast", &compressed.yarnBetaFast},
    {"deepseek41.rope.scaling.yarn_beta_slow", &compressed.yarnBetaSlow},
  };
  visitVerifiedMetadata(index, SCOPE, [&](Reader& reader, const std::string& key, auto type) {
    const auto asFloat = [&](std::uint32_t bits) {
      float value;
      std::memcpy(&value, &bits, sizeof(value));
      if (!std::isfinite(value) || value < 0.0f)
        fail("GGUF_PIPELINE_GRAPH_MOE_PARAMETER", key);
      return value;
    };
    const auto rotary = rotaryScalars.find(key);
    if (rotary != rotaryScalars.end()) {
      if (type != 6)
        fail("GGUF_PIPELINE_GRAPH_METADATA_TYPE", key);
      *rotary->second = asFloat(reader.readNumber<std::uint32_t>());
      return true;
    }
    if (key == "deepseek41.rope.scaling.type") {
      if (type != 8)
        fail("GGUF_PIPELINE_GRAPH_METADATA_TYPE", key);
      compressed.rotaryScaling = reader.readString();
      return true;
    }
    if (key == "deepseek41.attention.layer_norm_rms_epsilon" ||
        key == "deepseek41.hyper_connection.epsilon") {
      if (type != 6)
        fail("GGUF_PIPELINE_GRAPH_METADATA_TYPE", key);
      auto& epsilon = key == "deepseek41.hyper_connection.epsilon" ?
        graph.hyperConnectionEpsilon : graph.rmsEpsilon;
      epsilon = asFloat(reader.readNumber<std::uint32_t>());
      return true;
    }
    if (key == "deepseek41.expert_weights_scale") {
      if (type != 6)
        fail("GGUF_PIPELINE_GRAPH_METADATA_TYPE", key);
      graph.moeRouting.weightScale = asFloat(reader.readNumber<std::uint32_t>());
      return true;
    }
    if (key == "deepseek41.expert_weights_norm") {
      if (type != 7)
        fail("GGUF_PIPELINE_GRAPH_METADATA_TYPE", key);
      const auto flag = reader.readNumber<std::uint8_t>();
      if (flag > 1)
        fail("GGUF_PIPELINE_GRAPH_MOE_PARAMETER", key);
      graph.moeRouting.normalizeWeights = flag == 1;
      return true;
    }
    if (key == "deepseek41.swiglu_clamp_exp" || key == "deepseek41.swiglu_clamp_shexp") {
      const bool shared = key == "deepseek41.swiglu_clamp_shexp";
      auto& uniform = shared ? uniformSharedClamp : uniformExpertClamp;
      auto& clamps = shared ? graph.sharedExpertClamps : graph.routedExpertClamps;
      if (type == 6) {
        uniform = asFloat(reader.readNumber<std::uint32_t>());
      }
      else {
        const auto bits = readTypedMetadataArray<std::uint32_t>(
          reader, type, 6, key, SCOPE, MAX_LAYERS);
        for (const auto value : bits)
          clamps.push_back(asFloat(value));
      }
      return true;
    }
    if (key == "tokenizer.ggml.eos_token_id") {
      if (type != 4)
        fail("GGUF_PIPELINE_GRAPH_METADATA_TYPE", key);
      graph.eosTokenId = reader.readNumber<std::uint32_t>();
      return true;
    }
    if (key == "deepseek41.ple.layers") {
      graph.engramLayers = readTypedMetadataArray<std::uint32_t>(
        reader, type, 4, key, SCOPE, MAX_LAYERS, true);
      return true;
    }
    if (key == "deepseek41.attention.compress_ratios") {
      ratios = readTypedMetadataArray<std::int32_t>(reader, type, 5, key, SCOPE, MAX_LAYERS);
      return true;
    }
    if (key == "deepseek41.attention.kv_source_layers") {
      kvSources = readTypedMetadataArray<std::uint32_t>(
        reader, type, 4, key, SCOPE, MAX_LAYERS, true);
      return true;
    }
    if (key == "deepseek41.attention.indexer.source_layers") {
      indexSources = readTypedMetadataArray<std::uint32_t>(
        reader, type, 4, key, SCOPE, MAX_LAYERS, true);
      return true;
    }
    if (key == "deepseek41.attention.indexer.candidate_source_layer") {
      if (type != 5)
        fail("GGUF_PIPELINE_GRAPH_METADATA_TYPE", key);
      candidate = reader.readNumber<std::int32_t>();
      return true;
    }
    const auto field = scalars.find(key);
    if (field == scalars.end())
      return false;
    if (type != 4)
      fail("GGUF_PIPELINE_GRAPH_METADATA_TYPE", key);
    *field->second = reader.readNumber<std::uint32_t>();
    return true;
  });

  const auto validSources = [&](const auto& sources) {
    return sources && std::all_of(sources->begin(), sources->end(), [blockCount](auto layer) {
      return layer < blockCount;
    }) && std::adjacent_find(sources->begin(), sources->end(),
                            std::greater_equal<std::uint32_t>()) == sources->end();
  };
  // The GGUF may include extra compression ratios beyond the executed text layers.
  if (blockCount == 0 || blockCount > ratios.size() || graph.hiddenSize == 0 ||
      graph.hiddenStreams == 0 || !validSources(kvSources) || !validSources(indexSources) ||
      candidate < -1 ||
      (candidate >= 0 && (!compressed.candidateBlockSize || !compressed.candidateTopK ||
        !std::binary_search(indexSources->begin(), indexSources->end(),
                            static_cast<std::uint32_t>(candidate)))))
    fail("GGUF_PIPELINE_GRAPH_LAYOUT", index.path);
  if (candidate >= 0)
    compressed.candidateLayer = static_cast<std::uint32_t>(candidate);

  const auto expandClamps = [&](auto& clamps, const auto& uniform) {
    if (uniform) {
      clamps.assign(blockCount, *uniform);
    }
    else if (!clamps.empty()) {
      if (clamps.size() < blockCount)
        fail("GGUF_PIPELINE_GRAPH_EXPERT_CLAMP", index.path);
      clamps.resize(blockCount);
    }
  };
  expandClamps(graph.routedExpertClamps, uniformExpertClamp);
  expandClamps(graph.sharedExpertClamps, uniformSharedClamp);
  if (graph.sharedExpertClamps.empty())
    graph.sharedExpertClamps = graph.routedExpertClamps;
  if (!graph.engramLayers.empty() && !validSources(std::optional{graph.engramLayers}))
    fail("GGUF_PIPELINE_GRAPH_ENGRAM_LAYERS", index.path);

  std::optional<std::uint32_t> kvSource;
  std::optional<std::uint32_t> indexSource;
  graph.layers.reserve(blockCount);
  for (std::uint32_t layer = 0; layer < blockCount; ++layer) {
    const auto ratio = ratios[layer];
    const bool writesKv = std::binary_search(kvSources->begin(), kvSources->end(), layer);
    const bool writesIndex = std::binary_search(indexSources->begin(), indexSources->end(), layer);
    if (ratio < 0 || ratio > 2 || (ratio == 0 && (writesKv || writesIndex)))
      fail("GGUF_PIPELINE_GRAPH_RATIO", std::to_string(layer));
    if (ratio == 0) {
      graph.layers.emplace_back();
      continue;
    }
    if (writesKv)
      kvSource = layer;
    if (writesIndex)
      indexSource = layer;
    if (!kvSource || !indexSource || *indexSource < *kvSource ||
        ratios[*kvSource] != ratio || ratios[*indexSource] != ratio)
      fail("GGUF_PIPELINE_GRAPH_SOURCE", std::to_string(layer));
    GgufPipelineLayer facts{static_cast<std::uint32_t>(ratio), kvSource, indexSource, {}};
    // Later index writers refine their scores using the candidate layer's selection.
    if (writesIndex && candidate >= 0 && layer > static_cast<std::uint32_t>(candidate)) {
      if (ratios[candidate] != ratio)
        fail("GGUF_PIPELINE_GRAPH_CANDIDATE", std::to_string(layer));
      facts.candidateSource = static_cast<std::uint32_t>(candidate);
    }
    graph.layers.push_back(facts);
  }
  return graph;
}

} // namespace

void
GgufPipelineGraph::requireClosedRange(std::uint64_t begin, std::uint64_t end) const
{
  if (begin >= end || end > layers.size())
    fail("GGUF_PIPELINE_GRAPH_RANGE");
  for (auto layer = begin; layer < end; ++layer) {
    const auto& facts = layers[layer];
    const auto requireLocal = [&](const auto& source, const char* state) {
      if (source && *source < begin)
        fail("GGUF_PIPELINE_GRAPH_OPEN_RANGE", std::string(state) + " " +
             std::to_string(*source) + " -> " + std::to_string(layer));
    };
    requireLocal(facts.kvSource, "compressed KV");
    requireLocal(facts.indexSource, "index top-k");
    requireLocal(facts.candidateSource, "candidate selection");
  }
}

std::vector<std::uint8_t>
nativeReadGgufTensorRange(const std::filesystem::path& path,
                          const GgufShardIndex& index,
                          const std::string& tensorName,
                          std::uint64_t relativeOffset,
                          std::uint64_t length)
{
  const auto found = std::find_if(index.tensors.begin(), index.tensors.end(),
    [&](const GgufTensorInfo& tensor) { return tensor.name == tensorName; });
  if (found == index.tensors.end())
    fail("GGUF_TENSOR_NOT_FOUND", tensorName);
  if (relativeOffset > found->dataBytes || length > found->dataBytes - relativeOffset)
    fail("GGUF_TENSOR_RANGE", tensorName);
  if (!index.blockDigests.empty())
    return readVerifiedRange(path, index, found->absoluteOffset + relativeOffset, length);
  Reader input(path);
  input.seek(found->absoluteOffset + relativeOffset);
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
  input.read(bytes.data(), bytes.size());
  return bytes;
}

std::vector<float>
nativeReadGgufEngramRows(const GgufShardIndex& index, const std::vector<std::uint32_t>& rows,
                        std::uint64_t maxOutputBytes, const std::function<void()>& requireActive)
{
  if (index.blockDigests.empty())
    fail("GGUF_ENGRAM_UNVERIFIED_SHARD", index.path);
  const auto tensor = std::find_if(index.tensors.begin(), index.tensors.end(),
    [](const GgufTensorInfo& entry) { return entry.name == GGUF_ENGRAM_TABLE; });
  if (tensor == index.tensors.end() || tensor->type != GgufTensorType::IQ4_NL ||
      tensor->shape.size() != 2 || tensor->shape[0] == 0 || tensor->shape[1] == 0 ||
      tensor->shape[0] % nativeGgufTypeBlockElements(tensor->type) != 0 ||
      tensor->absoluteOffset > index.fileSize ||
      tensor->dataBytes > index.fileSize - tensor->absoluteOffset ||
      tensor->dataBytes != nativeGgufTensorBytes(tensor->type, tensor->shape))
    fail("GGUF_ENGRAM_TABLE_LAYOUT", index.path);
  if (std::any_of(rows.begin(), rows.end(), [&](auto row) { return row >= tensor->shape[1]; }))
    fail("GGUF_ENGRAM_ROW_RANGE");
  if (rows.empty())
    return {};
  const auto width = tensor->shape[0];
  const auto maxElements = std::min<std::uint64_t>(maxOutputBytes / sizeof(float),
                                                   std::vector<float>{}.max_size());
  if (width > maxElements / rows.size())
    fail("GGUF_ENGRAM_OUTPUT_BUDGET");
  if (requireActive)
    requireActive();
  VerifiedBlockReader input(index);
  const auto rowSize = tensor->dataBytes / tensor->shape[1];
  std::vector<float> output(static_cast<std::size_t>(rows.size() * width));
  std::vector<std::uint8_t> encoded(static_cast<std::size_t>(rowSize));
  std::vector<std::size_t> positions(rows.size());
  std::iota(positions.begin(), positions.end(), 0u);
  std::sort(positions.begin(), positions.end(), [&rows](auto a, auto b) { return rows[a] < rows[b]; });
  std::optional<std::size_t> previous;
  for (const auto position : positions) {
    if (requireActive)
      requireActive();
    auto* destination = output.data() + position * width;
    if (previous && rows[*previous] == rows[position]) {
      std::copy_n(output.data() + *previous * width, width, destination);
    }
    else {
      const auto offset = tensor->absoluteOffset + rows[position] * rowSize;
      input.read(offset, encoded.data(), encoded.size());
      decodeIq4NlRow(encoded, destination);
    }
    previous = position;
  }
  if (requireActive)
    requireActive();
  return output;
}

GgufEngramIndex
nativeReadGgufEngramIndex(const GgufShardIndex& index)
{
  GgufEngramIndex result;
  std::optional<std::uint32_t> padToken;
  std::uint32_t blockCount = 0;
  std::vector<std::uint64_t> offsets;
  std::vector<std::uint64_t> bucketSizes;
  visitVerifiedMetadata(index, "GGUF_ENGRAM", [&](Reader& reader, const std::string& key, auto type) {
    if (key == "deepseek41.block_count")
      blockCount = readEngramScalar(reader, type, key);
    else if (key == "deepseek41.ple.layers")
      result.m_layers = readEngramArray<std::uint32_t>(reader, type, 4, key);
    else if (key == "deepseek41.ple.ngram_size")
      result.m_ngramSize = readEngramScalar(reader, type, key);
    else if (key == "deepseek41.ple.heads_per_ngram")
      result.m_headsPerOrder = readEngramScalar(reader, type, key);
    else if (key == "deepseek41.embedding_length_per_layer_input")
      result.m_rowWidth = readEngramScalar(reader, type, key);
    else if (key == "deepseek41.ple.layer_multipliers")
      result.m_multipliers = readEngramArray<std::uint64_t>(reader, type, 10, key);
    else if (key == "deepseek41.ple.head_offsets")
      offsets = readEngramArray<std::uint64_t>(reader, type, 10, key);
    else if (key == "deepseek41.ple.head_vocab_sizes")
      bucketSizes = readEngramArray<std::uint64_t>(reader, type, 10, key);
    else if (key == "deepseek41.engram.pad_token_id")
      padToken = readEngramScalar(reader, type, key);
    else if (key == GGUF_ENGRAM_TOKEN_MAP)
      result.m_tokenMap = readEngramArray<std::int32_t>(reader, type, 5, key);
    else
      return false;
    return true;
  });

  const auto layerCount = result.m_layers.size();
  if (layerCount == 0 || result.m_layers.back() >= blockCount ||
      std::adjacent_find(result.m_layers.begin(), result.m_layers.end(),
                         std::greater_equal<std::uint32_t>()) != result.m_layers.end() ||
      result.m_ngramSize < 2 || result.m_headsPerOrder == 0 || result.m_rowWidth == 0 ||
      result.m_rowWidth % nativeGgufTypeBlockElements(GgufTensorType::IQ4_NL) != 0 ||
      !padToken || *padToken >= result.m_tokenMap.size() || result.m_tokenMap[*padToken] < 0 ||
      std::any_of(result.m_tokenMap.begin(), result.m_tokenMap.end(), [](auto id) { return id < -1; }))
    fail("GGUF_ENGRAM_METADATA_LAYOUT", index.path);
  const auto columns = std::uint64_t(result.m_ngramSize - 1) * result.m_headsPerOrder;
  if (result.m_multipliers.size() != layerCount * std::uint64_t(result.m_ngramSize) ||
      offsets.size() != bucketSizes.size() || offsets.size() % layerCount != 0 ||
      offsets.size() / layerCount != columns)
    fail("GGUF_ENGRAM_METADATA_LAYOUT", index.path);

  result.m_pad = static_cast<std::uint32_t>(result.m_tokenMap[*padToken]);
  constexpr auto MAX_ROWS = std::uint64_t(std::numeric_limits<std::int32_t>::max());
  for (std::size_t bucket = 0; bucket < offsets.size(); ++bucket) {
    const auto offset = offsets[bucket];
    const auto size = bucketSizes[bucket];
    if (offset > MAX_ROWS || size < 2 || size > MAX_ROWS - offset)
      fail("GGUF_ENGRAM_BUCKET_RANGE", index.path);
    result.m_buckets.push_back({static_cast<std::uint32_t>(offset), static_cast<std::uint32_t>(size)});
    result.m_requiredTableRows = std::max(result.m_requiredTableRows,
                                          static_cast<std::uint32_t>(offset + size));
  }
  return result;
}

std::vector<std::uint32_t>
GgufEngramIndex::rowIds(std::uint32_t layer, const std::vector<std::uint32_t>& tokens,
                       const std::vector<std::uint32_t>& history) const
{
  const auto owner = std::lower_bound(m_layers.begin(), m_layers.end(), layer);
  if (owner == m_layers.end() || *owner != layer)
    fail("GGUF_ENGRAM_LAYER");
  if (history.size() >= m_ngramSize)
    fail("GGUF_ENGRAM_HISTORY");
  const auto outsideVocab = [this](auto id) { return id >= m_tokenMap.size(); };
  if (std::any_of(tokens.begin(), tokens.end(), outsideVocab) ||
      std::any_of(history.begin(), history.end(), outsideVocab))
    fail("GGUF_ENGRAM_TOKEN_RANGE");

  const auto module = static_cast<std::size_t>(owner - m_layers.begin());
  const auto columns = static_cast<std::size_t>(m_ngramSize - 1) * m_headsPerOrder;
  const auto* multipliers = m_multipliers.data() + module * m_ngramSize;
  const auto* buckets = m_buckets.data() + module * columns;
  std::vector<std::uint32_t> result;
  if (tokens.size() > result.max_size() / columns)
    fail("GGUF_ENGRAM_OUTPUT_BUDGET");
  result.reserve(tokens.size() * columns);
  for (std::size_t pos = 0; pos < tokens.size(); ++pos) {
    const auto current = m_tokenMap[tokens[pos]];
    bool blocked = current < 0;
    std::uint64_t hash = (blocked ? m_pad : static_cast<std::uint32_t>(current)) * multipliers[0];
    for (std::size_t shift = 1, column = 0; shift < m_ngramSize; ++shift) {
      std::int32_t previous = -1;
      if (shift <= pos)
        previous = m_tokenMap[tokens[pos - shift]];
      else if (shift - pos <= history.size())
        previous = m_tokenMap[history[history.size() - (shift - pos)]];
      blocked = blocked || previous < 0;
      // GGUF's reference wraps the multiplicative hash in uint64 before XOR.
      hash ^= (blocked ? m_pad : static_cast<std::uint32_t>(previous)) * multipliers[shift];
      for (std::uint32_t head = 0; head < m_headsPerOrder; ++head, ++column) {
        const auto& bucket = buckets[column];
        result.push_back(bucket.offset + static_cast<std::uint32_t>(hash % bucket.size));
      }
    }
  }
  return result;
}

const char*
nativeGgufTensorTypeName(GgufTensorType type) noexcept
{
  switch (type) {
  case GgufTensorType::F32: return "F32";
  case GgufTensorType::F16: return "F16";
  case GgufTensorType::Q4_0: return "Q4_0";
  case GgufTensorType::Q4_1: return "Q4_1";
  case GgufTensorType::Q5_0: return "Q5_0";
  case GgufTensorType::Q5_1: return "Q5_1";
  case GgufTensorType::Q8_0: return "Q8_0";
  case GgufTensorType::Q8_1: return "Q8_1";
  case GgufTensorType::Q2_K: return "Q2_K";
  case GgufTensorType::Q3_K: return "Q3_K";
  case GgufTensorType::Q4_K: return "Q4_K";
  case GgufTensorType::Q5_K: return "Q5_K";
  case GgufTensorType::Q6_K: return "Q6_K";
  case GgufTensorType::Q8_K: return "Q8_K";
  case GgufTensorType::IQ2_XXS: return "IQ2_XXS";
  case GgufTensorType::IQ2_XS: return "IQ2_XS";
  case GgufTensorType::IQ3_XXS: return "IQ3_XXS";
  case GgufTensorType::IQ1_S: return "IQ1_S";
  case GgufTensorType::IQ4_NL: return "IQ4_NL";
  case GgufTensorType::IQ3_S: return "IQ3_S";
  case GgufTensorType::IQ2_S: return "IQ2_S";
  case GgufTensorType::IQ4_XS: return "IQ4_XS";
  case GgufTensorType::I8: return "I8";
  case GgufTensorType::I16: return "I16";
  case GgufTensorType::I32: return "I32";
  case GgufTensorType::I64: return "I64";
  case GgufTensorType::F64: return "F64";
  case GgufTensorType::IQ1_M: return "IQ1_M";
  case GgufTensorType::BF16: return "BF16";
  case GgufTensorType::TQ1_0: return "TQ1_0";
  case GgufTensorType::TQ2_0: return "TQ2_0";
  case GgufTensorType::MXFP4: return "MXFP4";
  case GgufTensorType::NVFP4: return "NVFP4";
  case GgufTensorType::Q1_0: return "Q1_0";
  }
  return "UNKNOWN";
}

const char*
nativeGgufTensorRoleKindName(GgufTensorRoleKind kind) noexcept
{
  switch (kind) {
  case GgufTensorRoleKind::FIXED: return "fixed";
  case GgufTensorRoleKind::LAYER_DENSE: return "layer_dense";
  case GgufTensorRoleKind::ROUTED_EXPERT: return "routed_expert";
  case GgufTensorRoleKind::SHARED_EXPERT: return "shared_expert";
  case GgufTensorRoleKind::ENGRAM: return "engram";
  case GgufTensorRoleKind::UNCLASSIFIED: return "unclassified";
  }
  return "unclassified";
}

GgufShardIndex
nativeReadGgufShardIndex(const std::filesystem::path& path, std::uint64_t maxIndexBytes)
{
  Reader reader(path);
  if (maxIndexBytes > 0)
    reader.limitReads(maxIndexBytes);
  char magic[4];
  reader.read(magic, sizeof(magic));
  if (std::memcmp(magic, "GGUF", 4) != 0)
    fail("GGUF_MAGIC");
  GgufShardIndex index;
  index.path = path.string();
  index.fileSize = reader.size();
  index.version = reader.readNumber<std::uint32_t>();
  if (index.version != 3)
    fail("GGUF_VERSION", std::to_string(index.version));
  const auto tensorCount = reader.readNumber<std::uint64_t>();
  const auto metadataCount = reader.readNumber<std::uint64_t>();
  // Bound allocation by the actual file size before reserving: a tiny file
  // cannot honestly contain a million tensor or metadata entries.
  if (tensorCount > MAX_TENSORS || tensorCount > reader.size() / 24 + 1)
    fail("GGUF_TENSOR_COUNT");
  if (metadataCount > MAX_METADATA || metadataCount > reader.size() / 16 + 1)
    fail("GGUF_METADATA_COUNT");
  if (maxIndexBytes > 0) {
    // Charge retained container entries before allocating their tables.
    const auto entries = 128 * (tensorCount + metadataCount);
    if (entries >= maxIndexBytes)
      fail("GGUF_INDEX_BUDGET");
    reader.limitReads(maxIndexBytes - entries);
  }
  index.metadataCount = metadataCount;
  for (std::uint64_t entry = 0; entry < metadataCount; ++entry) {
    const auto key = reader.readString();
    if (key.empty())
      fail("GGUF_METADATA_KEY_EMPTY");
    const auto type = reader.readNumber<std::uint32_t>();
    if (type == 9) {
      std::uint64_t budget = MAX_METADATA * 16;
      skipValue(reader, type, 0, budget);
      if (!index.metadata.emplace(key, "<array>").second)
        fail("GGUF_METADATA_DUPLICATE", key);
    } else {
      auto value = scalarValue(reader, type);
      if (value.size() > MAX_METADATA_VALUE)
        fail("GGUF_METADATA_VALUE");
      if (!index.metadata.emplace(key, std::move(value)).second)
        fail("GGUF_METADATA_DUPLICATE", key);
    }
  }
  const auto alignmentEntry = index.metadata.find("general.alignment");
  if (alignmentEntry != index.metadata.end()) {
    const auto alignment = parseUnsigned(alignmentEntry->second,
                                         "GGUF_ALIGNMENT_INVALID");
    if (alignment == 0 || alignment > (std::uint64_t{1} << 31))
      fail("GGUF_ALIGNMENT_INVALID");
    index.alignment = alignment;
  }
  std::set<std::string> names;
  index.tensors.reserve(static_cast<std::size_t>(tensorCount));
  for (std::uint64_t ordinal = 0; ordinal < tensorCount; ++ordinal) {
    GgufTensorInfo tensor;
    tensor.name = reader.readString();
    if (tensor.name.empty())
      fail("GGUF_TENSOR_NAME_EMPTY");
    if (!names.insert(tensor.name).second)
      fail("GGUF_TENSOR_DUPLICATE", tensor.name);
    const auto dimensions = reader.readNumber<std::uint32_t>();
    if (dimensions > MAX_DIMS)
      fail("GGUF_TENSOR_DIMS", tensor.name);
    tensor.shape.reserve(dimensions);
    for (std::uint32_t dimension = 0; dimension < dimensions; ++dimension)
      tensor.shape.push_back(reader.readNumber<std::uint64_t>());
    const auto rawType = reader.readNumber<std::uint32_t>();
    tensor.type = static_cast<GgufTensorType>(rawType);
    layoutOf(tensor.type);
    tensor.relativeOffset = reader.readNumber<std::uint64_t>();
    if (tensor.relativeOffset % index.alignment != 0)
      fail("GGUF_TENSOR_ALIGNMENT", tensor.name);
    tensor.dataBytes = nativeGgufTensorBytes(tensor.type, tensor.shape);
    index.tensors.push_back(std::move(tensor));
  }
  // The tensor-info table itself is part of the metadata region; the tensor
  // payload starts only after the aligned end of all tensor headers.
  index.dataOffset = alignUp(reader.position(), index.alignment);
  if (index.dataOffset > reader.readLimit()) {
    // A metadata-only shard has no tensor payload; its aligned data offset may
    // be up to alignment-1 bytes past EOF.
    if (!index.tensors.empty())
      fail("GGUF_DATA_OFFSET");
    index.dataOffset = reader.readLimit();
  }
  const auto dataBytes = reader.size() - index.dataOffset;
  for (auto& tensor : index.tensors) {
    if (tensor.relativeOffset > dataBytes ||
        tensor.dataBytes > dataBytes - tensor.relativeOffset)
      fail("GGUF_TENSOR_BOUNDS", tensor.name);
    tensor.absoluteOffset = index.dataOffset + tensor.relativeOffset;
  }
  auto byOffset = index.tensors;
  std::sort(byOffset.begin(), byOffset.end(),
            [](const GgufTensorInfo& left, const GgufTensorInfo& right) {
              return left.absoluteOffset < right.absoluteOffset;
            });
  for (std::size_t indexPosition = 1; indexPosition < byOffset.size(); ++indexPosition) {
    const auto& previous = byOffset[indexPosition - 1];
    const auto& current = byOffset[indexPosition];
    if (previous.absoluteOffset + previous.dataBytes > current.absoluteOffset)
      fail("GGUF_TENSOR_OVERLAP", current.name);
  }
  return index;
}

GgufMoeGeometry
nativeGgufMoeGeometry(const GgufShardIndex& index)
{
  const auto read = [&](const char* key) -> std::uint64_t {
    const auto entry = index.metadata.find(key);
    if (entry == index.metadata.end())
      fail("GGUF_MOE_METADATA_MISSING", key);
    return parseUnsigned(entry->second, "GGUF_MOE_METADATA_INVALID");
  };
  GgufMoeGeometry geometry;
  geometry.blockCount = read("deepseek41.block_count");
  geometry.expertCount = read("deepseek41.expert_count");
  geometry.topK = read("deepseek41.expert_used_count");
  geometry.sharedExpertCount = read("deepseek41.expert_shared_count");
  geometry.hiddenSize = read("deepseek41.embedding_length");
  geometry.expertIntermediateSize = read("deepseek41.expert_feed_forward_length");
  if (geometry.blockCount == 0 || geometry.expertCount == 0 || geometry.topK == 0 ||
      geometry.topK > geometry.expertCount ||
      geometry.sharedExpertCount > geometry.expertCount ||
      geometry.hiddenSize == 0 || geometry.expertIntermediateSize == 0)
    fail("GGUF_MOE_GEOMETRY_INVALID");
  return geometry;
}

std::vector<GgufExpertRange>
nativeGgufExpertRanges(const GgufMoeGeometry& geometry, std::uint64_t degree)
{
  if (degree == 0 || geometry.expertCount % degree != 0)
    fail("GGUF_MOE_DEGREE_INVALID");
  std::vector<GgufExpertRange> ranges;
  ranges.reserve(static_cast<std::size_t>(degree));
  const auto width = geometry.expertCount / degree;
  for (std::uint64_t rank = 0; rank < degree; ++rank)
    ranges.push_back({rank * width, (rank + 1) * width});
  return ranges;
}

std::vector<GgufTensorRole>
nativeClassifyGgufTensors(const GgufShardIndex& index)
{
  std::map<std::string, GgufTensorRole> roles;
  for (const auto& tensor : index.tensors) {
    GgufTensorRole role;
    if (tensor.name.rfind("blk.", 0) == 0) {
      const auto layerStart = 4;
      const auto dot = tensor.name.find('.', layerStart);
      if (dot == std::string::npos || dot == layerStart)
        role.role = "unclassified." + tensor.name;
      else {
        std::uint64_t layer = 0;
        try {
          layer = parseUnsigned(tensor.name.substr(layerStart, dot - layerStart),
                                "GGUF_LAYER_INVALID");
        } catch (const std::exception&) {
          role.role = "unclassified." + tensor.name;
        }
        if (role.role.empty()) {
          const auto suffix = tensor.name.substr(dot + 1);
          if (suffix.find("engram") != std::string::npos) {
            role.role = "layer." + std::to_string(layer) + ".engram";
            role.kind = GgufTensorRoleKind::ENGRAM;
          } else if (suffix.find("_exps") != std::string::npos ||
                     suffix.find(".experts.") != std::string::npos) {
            role.role = "layer." + std::to_string(layer) + ".routed_experts";
            role.kind = GgufTensorRoleKind::ROUTED_EXPERT;
          } else if (suffix.find("_shexp") != std::string::npos ||
                     suffix.find("shared_expert") != std::string::npos) {
            role.role = "layer." + std::to_string(layer) + ".shared_expert";
            role.kind = GgufTensorRoleKind::SHARED_EXPERT;
          } else {
            role.role = "layer." + std::to_string(layer) + ".dense";
            role.kind = GgufTensorRoleKind::LAYER_DENSE;
          }
          role.layer = layer;
        }
      }
    } else if (tensor.name.find("engram") != std::string::npos) {
      role.role = "fixed.engram";
      role.kind = GgufTensorRoleKind::ENGRAM;
    } else if (tensor.name.find("per_layer_token_embd") != std::string::npos) {
      role.role = "fixed.engram";
      role.kind = GgufTensorRoleKind::ENGRAM;
    } else if (tensor.name.find("token_embd") != std::string::npos) {
      role.role = "fixed.embedding";
      role.kind = GgufTensorRoleKind::FIXED;
    } else if (tensor.name.find("output_norm") != std::string::npos) {
      role.role = "fixed.final_norm";
      role.kind = GgufTensorRoleKind::FIXED;
    } else if (tensor.name == "output.weight" || tensor.name.rfind("output.", 0) == 0) {
      role.role = "fixed.output";
      role.kind = GgufTensorRoleKind::FIXED;
    } else if (tensor.name.find("vision") != std::string::npos) {
      role.role = "fixed.vision";
      role.kind = GgufTensorRoleKind::FIXED;
    } else if (tensor.name.find("mtp") != std::string::npos) {
      role.role = "fixed.mtp";
      role.kind = GgufTensorRoleKind::FIXED;
    } else {
      role.role = "unclassified." + tensor.name;
    }
    auto& group = roles[role.role];
    group.role = role.role;
    group.kind = role.kind;
    group.layer = role.layer;
    group.tensorNames.push_back(tensor.name);
    group.bytes += tensor.dataBytes;
  }
  std::vector<GgufTensorRole> result;
  result.reserve(roles.size());
  for (auto& entry : roles)
    result.push_back(std::move(entry.second));
  return result;
}

namespace {

struct ShardIntegrity
{
  std::string digest;
  std::vector<std::string> blocks;
};

ShardIntegrity
readShardIntegrity(const std::filesystem::path& path, bool includeBlocks,
                   std::optional<std::uint64_t> expectedSize = std::nullopt,
                   const std::function<void()>& requireActive = {},
                   GgufIntegrityReadMode readMode = GgufIntegrityReadMode::BUFFERED)
{
  Reader input(path, readMode == GgufIntegrityReadMode::DROP_BEHIND);
  if (expectedSize && input.size() != *expectedSize)
    fail("GGUF_INTEGRITY_FILE", path.string());
  ShardIntegrity result;
  SHA256_CTX context;
  SHA256_Init(&context);
  std::vector<std::uint8_t> buffer(INTEGRITY_BLOCK_BYTES);
  while (input.position() < input.size()) {
    if (requireActive)
      requireActive();
    const auto size = std::min(INTEGRITY_BLOCK_BYTES, input.size() - input.position());
    input.read(buffer.data(), size);
    SHA256_Update(&context, buffer.data(), size);
    if (includeBlocks)
      result.blocks.push_back(ndnsf::di::nativePlanningDigest(buffer.data(), size));
  }
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256_Final(digest, &context);
  result.digest = "sha256:";
  for (const auto byte : digest) {
    result.digest += "0123456789abcdef"[byte >> 4];
    result.digest += "0123456789abcdef"[byte & 15];
  }
  return result;
}

} // namespace

std::string
nativeGgufShardSha256(const std::filesystem::path& path)
{
  return readShardIntegrity(path, false).digest;
}

std::string
nativeGgufShardSha256(const std::filesystem::path& path, std::uint64_t expectedSize,
                      const std::function<void()>& requireActive)
{
  return nativeGgufShardSha256(path, expectedSize, requireActive, GgufIntegrityReadMode::BUFFERED);
}

std::string
nativeGgufShardSha256(const std::filesystem::path& path, std::uint64_t expectedSize,
                      const std::function<void()>& requireActive,
                      GgufIntegrityReadMode readMode)
{
  return readShardIntegrity(path, false, expectedSize, requireActive, readMode).digest;
}

namespace {

std::vector<GgufShardIndex>
readShardIndexes(std::vector<std::filesystem::path> shards)
{
  std::sort(shards.begin(), shards.end());
  const auto duplicate = std::adjacent_find(shards.begin(), shards.end());
  if (duplicate != shards.end())
    fail("GGUF_SHARD_DUPLICATE", duplicate->string());
  std::vector<GgufShardIndex> indexes;
  indexes.reserve(shards.size());
  for (const auto& path : shards)
    indexes.push_back(nativeReadGgufShardIndex(path));
  return indexes;
}

ndnsf::di::NativeJson
buildMaterialIndex(std::vector<GgufShardIndex>& indexes, bool includeBlocks,
                   const ndnsf::di::NativeJson* pinnedShards = nullptr)
{
  ndnsf::di::NativeJson document;
  document["schema"] = includeBlocks ? "ndnsf-di-gguf-material-index-v2"
                                    : "ndnsf-di-gguf-material-index-v1";
  if (includeBlocks)
    document["blockBytes"] = INTEGRITY_BLOCK_BYTES;
  document["shards"] = ndnsf::di::NativeJson::array();
  for (auto& index : indexes) {
    ShardIntegrity integrity;
    if (pinnedShards == nullptr) {
      integrity = readShardIntegrity(index.path, includeBlocks, index.fileSize);
    } else {
      const auto& pinned = pinnedShards->at(document["shards"].size());
      integrity.digest = pinned.at("sha256").get<std::string>();
      integrity.blocks = pinned.at("blockDigests").get<std::vector<std::string>>();
      if (integrity.blocks.size() != integrityBlockCount(index.fileSize))
        fail("GGUF_INTEGRITY_BLOCK_COUNT", index.path);
      if (!isSha256(integrity.digest) ||
          !std::all_of(integrity.blocks.begin(), integrity.blocks.end(), isSha256))
        fail("GGUF_INTEGRITY_DIGEST_FORMAT", index.path);
    }
    ndnsf::di::NativeJson shard;
    shard["alignment"] = index.alignment;
    shard["bytes"] = index.fileSize;
    shard["dataOffset"] = index.dataOffset;
    shard["metadata"] = index.metadata;
    shard["metadataCount"] = index.metadataCount;
    shard["path"] = index.path;
    shard["sha256"] = std::move(integrity.digest);
    if (includeBlocks) {
      index.blockDigests = std::move(integrity.blocks);
      shard["blockDigests"] = index.blockDigests;
    }
    shard["roles"] = ndnsf::di::NativeJson::array();
    for (const auto& role : nativeClassifyGgufTensors(index)) {
      ndnsf::di::NativeJson entry;
      entry["bytes"] = role.bytes;
      entry["kind"] = nativeGgufTensorRoleKindName(role.kind);
      entry["layer"] = role.layer;
      entry["role"] = role.role;
      entry["tensors"] = role.tensorNames;
      shard["roles"].push_back(std::move(entry));
    }
    shard["tensors"] = ndnsf::di::NativeJson::array();
    for (const auto& tensor : index.tensors) {
      ndnsf::di::NativeJson entry;
      entry["absoluteOffset"] = tensor.absoluteOffset;
      entry["bytes"] = tensor.dataBytes;
      entry["name"] = tensor.name;
      entry["offset"] = tensor.relativeOffset;
      entry["shape"] = tensor.shape;
      entry["type"] = nativeGgufTensorTypeName(tensor.type);
      entry["typeId"] = static_cast<std::uint32_t>(tensor.type);
      shard["tensors"].push_back(std::move(entry));
    }
    shard["version"] = index.version;
    document["shards"].push_back(std::move(shard));
  }
  return document;
}

ndnsf::di::NativeJson
readIndexDocument(const std::filesystem::path& indexFile, std::uint64_t* remaining = nullptr)
{
  Reader input(indexFile);
  if (input.size() > 256 * 1024 * 1024)
    fail("GGUF_INDEX_SIZE", indexFile.string());
  if (remaining) {
    if (input.size() > *remaining)
      fail("GGUF_PIPELINE_CATALOG_SOURCE_BUDGET", indexFile.string());
    *remaining -= input.size();
  }
  std::string text(static_cast<std::size_t>(input.size()), '\0');
  input.read(text.data(), text.size());
  try {
    return ndnsf::di::nativeParseJson(text, 64);
  } catch (const std::exception&) {
    fail("GGUF_INDEX_JSON", indexFile.string());
  }
}

struct VerifiedMaterialIndex
{
  std::vector<GgufShardIndex> shards;
  std::string digest;
};

std::vector<GgufShardIndex>
readSealedShardIndexes(const ndnsf::di::NativeJson& shards)
{
  std::set<std::filesystem::path> names;
  std::vector<GgufShardIndex> indexes;
  indexes.reserve(shards.size());
  for (const auto& shard : shards) {
    GgufShardIndex index;
    index.path = shard.at("path").get<std::string>();
    const auto name = std::filesystem::path(index.path).filename();
    if (name.empty() || name == "." || name == "..")
      fail("GGUF_SHARD_FILENAME", index.path);
    if (!names.insert(name).second)
      fail("GGUF_SHARD_FILENAME_DUPLICATE", name.string());
    index.version = shard.at("version").get<std::uint32_t>();
    index.fileSize = shard.at("bytes").get<std::uint64_t>();
    index.dataOffset = shard.at("dataOffset").get<std::uint64_t>();
    index.alignment = shard.at("alignment").get<std::uint64_t>();
    index.metadataCount = shard.at("metadataCount").get<std::uint64_t>();
    shard.at("metadata").get_to(index.metadata);
    for (const auto& entry : shard.at("tensors")) {
      GgufTensorInfo tensor;
      tensor.name = entry.at("name").get<std::string>();
      tensor.type = static_cast<GgufTensorType>(entry.at("typeId").get<std::uint32_t>());
      entry.at("shape").get_to(tensor.shape);
      tensor.relativeOffset = entry.at("offset").get<std::uint64_t>();
      tensor.absoluteOffset = entry.at("absoluteOffset").get<std::uint64_t>();
      tensor.dataBytes = entry.at("bytes").get<std::uint64_t>();
      index.tensors.push_back(std::move(tensor));
    }
    indexes.push_back(std::move(index));
  }
  return indexes;
}

bool
matchesSealedGgufHeader(const GgufShardIndex& actual, const GgufShardIndex& sealed)
{
  return actual.version == sealed.version && actual.fileSize == sealed.fileSize &&
         actual.dataOffset == sealed.dataOffset && actual.alignment == sealed.alignment &&
         actual.metadataCount == sealed.metadataCount && actual.metadata == sealed.metadata &&
         std::equal(actual.tensors.begin(), actual.tensors.end(),
                    sealed.tensors.begin(), sealed.tensors.end(),
                    [](const GgufTensorInfo& actual, const GgufTensorInfo& sealed) {
    return actual.name == sealed.name && actual.type == sealed.type &&
           actual.shape == sealed.shape && actual.relativeOffset == sealed.relativeOffset &&
           actual.absoluteOffset == sealed.absoluteOffset && actual.dataBytes == sealed.dataBytes;
  });
}

VerifiedMaterialIndex
readVerifiedMaterialIndex(const std::filesystem::path& indexFile,
                          const std::string* expectedDigest = nullptr,
                          bool sealedMetadataOnly = false, std::uint64_t* remaining = nullptr)
{
  const auto document = readIndexDocument(indexFile, remaining);
  const auto canonical = ndnsf::di::nativeCanonicalJson(document);
  const auto digest = ndnsf::di::nativePlanningDigest(canonical);
  if ((expectedDigest != nullptr && digest != *expectedDigest) ||
      (sealedMetadataOnly && expectedDigest == nullptr))
    fail("GGUF_INDEX_DIGEST_MISMATCH", indexFile.string());
  try {
    if (!document.is_object() || !document.at("shards").is_array())
      fail("GGUF_INDEX_SCHEMA", indexFile.string());
    const auto schema = document.at("schema").get<std::string>();
    const bool includeBlocks = schema == "ndnsf-di-gguf-material-index-v2";
    if (!includeBlocks && (expectedDigest != nullptr || schema != "ndnsf-di-gguf-material-index-v1"))
      fail("GGUF_INDEX_SCHEMA", indexFile.string());
    std::vector<std::filesystem::path> shards;
    for (const auto& entry : document.at("shards")) {
      if (!entry.is_object() || !entry.at("path").is_string())
        fail("GGUF_INDEX_SCHEMA", indexFile.string());
      shards.emplace_back(entry.at("path").get<std::string>());
    }
    if (shards.empty())
      fail("GGUF_INDEX_SCHEMA", indexFile.string());
    auto indexes = sealedMetadataOnly ? readSealedShardIndexes(document.at("shards"))
                                      : readShardIndexes(std::move(shards));
    const auto* pinnedShards = expectedDigest != nullptr ? &document.at("shards") : nullptr;
    const auto regenerated = ndnsf::di::nativeCanonicalJson(
      buildMaterialIndex(indexes, includeBlocks, pinnedShards));
    if (regenerated != canonical)
      fail("GGUF_INDEX_MISMATCH", indexFile.string());
    return {std::move(indexes), digest};
  } catch (const std::exception& error) {
    const std::string message = error.what();
    if (message.rfind("GGUF_", 0) == 0)
      throw;
    fail("GGUF_INDEX_SCHEMA", indexFile.string());
  }
}

ndnsf::di::NativeJson
buildRoleMaterials(const std::vector<GgufShardIndex>& shards)
{
  if (shards.empty())
    fail("GGUF_ROLE_SHARDS_EMPTY");
  std::map<std::string, GgufTensorRole> roles;
  std::map<std::string, std::vector<std::pair<std::string, GgufTensorInfo>>> entries;
  std::map<std::string, std::uint64_t> roleBytes;
  std::set<std::string> tensorNames;
  std::uint64_t blockCount = 0;
  for (const auto& index : shards) {
    const auto block = index.metadata.find("deepseek41.block_count");
    if (block != index.metadata.end()) {
      const auto value = parseUnsigned(block->second, "GGUF_ROLE_BLOCK_COUNT");
      if (value == 0 || value > 1024)
        fail("GGUF_ROLE_BLOCK_COUNT");
      if (blockCount != 0 && blockCount != value)
        fail("GGUF_ROLE_BLOCK_COUNT_MISMATCH");
      blockCount = value;
    }
    for (const auto& role : nativeClassifyGgufTensors(index)) {
      auto& group = roles[role.role];
      group.role = role.role;
      group.kind = role.kind;
      group.layer = role.layer;
      group.bytes += role.bytes;
      for (const auto& tensorName : role.tensorNames) {
        const auto tensor = std::find_if(index.tensors.begin(), index.tensors.end(),
          [&](const GgufTensorInfo& entry) { return entry.name == tensorName; });
        if (tensor == index.tensors.end())
          fail("GGUF_ROLE_TENSOR_MISSING", tensorName);
        if (!tensorNames.insert(tensorName).second)
          fail("GGUF_ROLE_TENSOR_DUPLICATE", tensorName);
        entries[role.role].emplace_back(index.path, *tensor);
        roleBytes[role.role] += tensor->dataBytes;
      }
    }
  }
  if (blockCount == 0)
    fail("GGUF_ROLE_BLOCK_COUNT_MISSING");
  for (std::uint64_t layer = 0; layer < blockCount; ++layer) {
    for (const auto* family : {"dense", "routed_experts", "shared_expert"}) {
      const auto role = "layer." + std::to_string(layer) + "." + family;
      if (!roles.count(role))
        fail("GGUF_ROLE_CLOSURE_MISSING", role);
    }
  }
  for (const auto* fixed : {"fixed.embedding", "fixed.output", "fixed.final_norm",
                            "fixed.engram"}) {
    if (!roles.count(fixed))
      fail("GGUF_ROLE_CLOSURE_MISSING", fixed);
  }
  for (const auto& [role, group] : roles) {
    if (role.rfind("layer.", 0) != 0)
      continue;
    const auto dot = role.find('.', 6);
    if (dot == std::string::npos)
      fail("GGUF_ROLE_LAYER_INVALID", role);
    const auto layer = parseUnsigned(role.substr(6, dot - 6),
                                     "GGUF_ROLE_LAYER_INVALID");
    if (layer >= blockCount)
      fail("GGUF_ROLE_LAYER_OUT_OF_RANGE", role);
  }
  bool hasEngramLayer = false;
  for (const auto& [role, group] : roles) {
    if (group.kind == GgufTensorRoleKind::ENGRAM && role.rfind("layer.", 0) == 0)
      hasEngramLayer = true;
    if (role.rfind("unclassified.", 0) == 0)
      fail("GGUF_ROLE_UNCLASSIFIED", role);
  }
  if (!hasEngramLayer)
    fail("GGUF_ROLE_ENGRAM_LAYER_MISSING");

  ndnsf::di::NativeJson document;
  document["blockCount"] = blockCount;
  document["roles"] = ndnsf::di::NativeJson::array();
  for (const auto& [name, group] : roles) {
    ndnsf::di::NativeJson role;
    role["bytes"] = roleBytes[name];
    role["kind"] = nativeGgufTensorRoleKindName(group.kind);
    role["layer"] = group.layer;
    role["role"] = group.role;
    role["tensors"] = ndnsf::di::NativeJson::array();
    for (const auto& [shard, tensor] : entries[name]) {
      ndnsf::di::NativeJson entry;
      entry["bytes"] = tensor.dataBytes;
      entry["name"] = tensor.name;
      entry["offset"] = tensor.relativeOffset;
      entry["shard"] = shard;
      entry["shape"] = tensor.shape;
      entry["type"] = nativeGgufTensorTypeName(tensor.type);
      entry["typeId"] = static_cast<std::uint32_t>(tensor.type);
      role["tensors"].push_back(std::move(entry));
    }
    document["roles"].push_back(std::move(role));
  }
  document["schema"] = "ndnsf-di-gguf-role-materials-v1";
  document["shardCount"] = shards.size();
  return document;
}

ndnsf::di::NativeJson
buildVerifiedRoleMaterials(const VerifiedMaterialIndex& material)
{
  auto roles = buildRoleMaterials(material.shards);
  roles["materialIndexDigest"] = material.digest;
  return roles;
}

ndnsf::di::NativeJson
verifyRoleMaterials(const VerifiedMaterialIndex& material, const std::filesystem::path& roleFile,
                    std::uint64_t* remaining = nullptr)
{
  const auto roles = ndnsf::di::nativeCanonicalJson(readIndexDocument(roleFile, remaining));
  auto verified = buildVerifiedRoleMaterials(material);
  if (ndnsf::di::nativeCanonicalJson(verified) != roles)
    fail("GGUF_ROLE_INDEX_MISMATCH", roleFile.string());
  return verified;
}

std::filesystem::path
resolveStagedGgufDirectory(const std::filesystem::path& shardDirectory)
{
  if (!shardDirectory.is_absolute())
    fail("GGUF_SHARD_DIRECTORY", shardDirectory.string());
  std::error_code error;
  const auto localDirectory = std::filesystem::canonical(shardDirectory, error);
  if (error || !std::filesystem::is_directory(localDirectory, error) || error)
    fail("GGUF_SHARD_DIRECTORY", shardDirectory.string());
  return localDirectory;
}

void
bindStagedGgufShard(GgufShardIndex& shard, const std::filesystem::path& directory)
{
  const auto localPath = directory / std::filesystem::path(shard.path).filename();
  if (!matchesSealedGgufHeader(nativeReadGgufShardIndex(localPath), shard))
    fail("GGUF_INDEX_MISMATCH", localPath.string());
  shard.path = localPath.string();
}

bool
isPipelineMetadataShard(const GgufShardIndex& shard)
{
  return shard.metadata.count("deepseek41.block_count") != 0;
}

auto
findPipelineMetadataShard(const std::vector<GgufShardIndex>& shards)
{
  const auto owner = std::find_if(shards.begin(), shards.end(), isPipelineMetadataShard);
  if (owner == shards.end())
    fail("GGUF_PIPELINE_METADATA_SHARD_MISSING");
  if (std::find_if(std::next(owner), shards.end(), isPipelineMetadataShard) != shards.end())
    fail("GGUF_PIPELINE_METADATA_SHARD_AMBIGUOUS");
  return owner;
}

std::vector<GgufShardIndex>
openStagedGgufRoleShards(VerifiedMaterialIndex material, const ndnsf::di::NativeJson& roles,
                        const std::filesystem::path& shardDirectory,
                        const std::vector<std::string>& materialRoles,
                        const std::string& metadataShardBasename = {})
{
  const auto localDirectory = resolveStagedGgufDirectory(shardDirectory);
  std::set<std::string> remainingRoles(materialRoles.begin(), materialRoles.end());
  if (remainingRoles.size() != materialRoles.size())
    fail("GGUF_MATERIAL_ROLE_DUPLICATE");

  std::map<std::string, std::set<std::string>> selectedTensors;
  for (const auto& role : roles.at("roles")) {
    if (remainingRoles.erase(role.at("role").get<std::string>()) == 0)
      continue;
    for (const auto& tensor : role.at("tensors")) {
      selectedTensors[tensor.at("shard").get<std::string>()].insert(
        tensor.at("name").get<std::string>());
    }
  }
  if (!remainingRoles.empty())
    fail("GGUF_MATERIAL_ROLE_UNKNOWN", *remainingRoles.begin());

  std::vector<GgufShardIndex> admitted;
  for (auto& shard : material.shards) {
    const auto selected = selectedTensors.find(shard.path);
    const auto basename = std::filesystem::path(shard.path).filename();
    const bool includeMetadata = !metadataShardBasename.empty() && basename == metadataShardBasename;
    if (!materialRoles.empty() && selected == selectedTensors.end() && !includeMetadata)
      continue;
    bindStagedGgufShard(shard, localDirectory);
    if (selected != selectedTensors.end()) {
      const auto& names = selected->second;
      shard.tensors.erase(std::remove_if(shard.tensors.begin(), shard.tensors.end(),
        [&names](const GgufTensorInfo& tensor) { return names.count(tensor.name) == 0; }),
        shard.tensors.end());
    }
    else if (!materialRoles.empty()) {
      shard.tensors.clear();
    }
    admitted.push_back(std::move(shard));
  }
  return admitted;
}

GgufPipelineRoleMaterial
planGgufPipelineRoleMaterial(const VerifiedMaterialIndex& material,
                            const ndnsf::di::NativeJson& roles,
                            const NativeSelectionRoleV3& role)
{
  const auto blockCount = roles.at("blockCount").get<std::uint64_t>();
  if (roles.at("materialIndexDigest") != role.ggufMaterialIndexDigest)
    fail("GGUF_PIPELINE_ROLE_INDEX_MISMATCH", role.selectedRole);
  if (role.adapterId != "deepseek-v41" || role.adapterVersion.empty() ||
      role.roleKind != "PIPELINE_RANGE" || role.role.empty() || role.selectedRole.empty() ||
      role.rank != 0 || role.tensorParallelDegree != 0 || role.tensorParallelRank != 0 ||
      !role.tensorShardV1.empty() || role.layerBegin >= role.layerEnd ||
      role.layerEnd > blockCount || role.backendAbi.empty() || !isSha256(role.graphDigest) ||
      !isSha256(role.recipeDigest) ||
      role.expectedInputs.empty() || role.expectedOutputs.empty()) {
    fail("GGUF_PIPELINE_ROLE_CONTRACT", role.selectedRole);
  }

  GgufPipelineRoleMaterial result;
  std::set<std::string> shardNames;
  const auto metadata = findPipelineMetadataShard(material.shards);
  result.metadataShardBasename = std::filesystem::path(metadata->path).filename().string();
  shardNames.insert(result.metadataShardBasename);
  for (const auto& group : roles.at("roles")) {
    const auto name = group.at("role").get<std::string>();
    const auto layer = group.at("layer").get<std::uint64_t>();
    const bool layerOwned = name.rfind("layer.", 0) == 0 &&
                            role.layerBegin <= layer && layer < role.layerEnd;
    const bool ownsEmbedding = role.layerBegin == 0 && name == "fixed.embedding";
    const bool ownsOutput = role.layerEnd == blockCount &&
                            (name == "fixed.final_norm" || name == "fixed.output");
    if (!layerOwned && !ownsEmbedding && !ownsOutput)
      continue;
    result.materialRoles.push_back(name);
    if (layerOwned && group.at("kind") == nativeGgufTensorRoleKindName(GgufTensorRoleKind::ENGRAM))
      result.materialRoles.push_back("fixed.engram");
  }
  std::sort(result.materialRoles.begin(), result.materialRoles.end());
  result.materialRoles.erase(std::unique(result.materialRoles.begin(), result.materialRoles.end()),
                             result.materialRoles.end());
  for (const auto& group : roles.at("roles")) {
    if (!std::binary_search(result.materialRoles.begin(), result.materialRoles.end(),
                            group.at("role").get<std::string>()))
      continue;
    for (const auto& tensor : group.at("tensors")) {
      const std::filesystem::path path(tensor.at("shard").get<std::string>());
      shardNames.insert(path.filename().string());
    }
  }
  result.shardBasenames.assign(shardNames.begin(), shardNames.end());
  for (const auto& shard : material.shards) {
    if (shardNames.count(std::filesystem::path(shard.path).filename().string()) == 0)
      continue;
    if (shard.fileSize > std::numeric_limits<std::uint64_t>::max() - result.sourceBytes)
      fail("GGUF_PIPELINE_SOURCE_SIZE_OVERFLOW", role.selectedRole);
    result.sourceBytes += shard.fileSize;
  }
  const auto assembly = ndnsf::di::nativeAssemblyJson(role);
  const ndnsf::di::NativeJson identity = {
    {"schema", "ndnsf-di-gguf-pipeline-material-v2"},
    {"materialIndexDigest", roles.at("materialIndexDigest")},
    {"stage", role.role}, {"role", role.selectedRole}, {"rank", role.rank},
    {"layerBegin", role.layerBegin}, {"layerEnd", role.layerEnd},
    {"adapterId", role.adapterId}, {"adapterVersion", role.adapterVersion},
    {"backendAbi", role.backendAbi}, {"graphDigest", role.graphDigest},
    {"recipeDigest", role.recipeDigest},
    {"inputs", assembly.at("expected_inputs")}, {"outputs", assembly.at("expected_outputs")},
    {"materialRoles", result.materialRoles},
    {"metadataShard", result.metadataShardBasename},
  };
  result.artifactDigest = ndnsf::di::nativePlanningDigest(ndnsf::di::nativeCanonicalJson(identity));
  return result;
}

} // namespace

std::string
nativeGgufMaterialIndexJson(const std::vector<std::filesystem::path>& shards)
{
  auto indexes = readShardIndexes(shards);
  return ndnsf::di::nativeCanonicalJson(buildMaterialIndex(indexes, true));
}

std::string
nativeGgufRoleMaterialIndexJson(const std::vector<std::filesystem::path>& shards)
{
  return ndnsf::di::nativeCanonicalJson(buildRoleMaterials(readShardIndexes(shards)));
}

std::vector<GgufShardIndex>
nativeReadGgufMaterialIndexFile(const std::filesystem::path& indexFile)
{
  return readVerifiedMaterialIndex(indexFile).shards;
}

std::vector<GgufShardIndex>
nativeOpenPinnedGgufMaterialIndexFile(const std::filesystem::path& indexFile,
                                     const std::string& expectedDigest)
{
  return readVerifiedMaterialIndex(indexFile, &expectedDigest).shards;
}

std::string
nativeGgufRoleMaterialsFromIndex(const std::filesystem::path& indexFile)
{
  const auto material = readVerifiedMaterialIndex(indexFile);
  return ndnsf::di::nativeCanonicalJson(buildVerifiedRoleMaterials(material));
}

std::string
nativeGgufRoleMaterialsFromIndex(const std::filesystem::path& indexFile,
                                const std::string& expectedDigest)
{
  const auto material = readVerifiedMaterialIndex(indexFile, &expectedDigest, true);
  return ndnsf::di::nativeCanonicalJson(buildVerifiedRoleMaterials(material));
}

void
nativeVerifyGgufRoleMaterialIndexFile(const std::filesystem::path& indexFile,
                                    const std::filesystem::path& roleFile)
{
  verifyRoleMaterials(readVerifiedMaterialIndex(indexFile), roleFile);
}

std::vector<GgufShardIndex>
nativeOpenPinnedGgufRoleMaterialIndexFile(const std::filesystem::path& indexFile,
                                        const std::filesystem::path& roleFile,
                                        const std::string& expectedDigest,
                                        const std::filesystem::path& shardDirectory)
{
  return nativeOpenPinnedGgufRoleMaterialIndexFile(indexFile, roleFile, expectedDigest,
                                                 shardDirectory, {});
}

std::vector<GgufShardIndex>
nativeOpenPinnedGgufRoleMaterialIndexFile(const std::filesystem::path& indexFile,
                                        const std::filesystem::path& roleFile,
                                        const std::string& expectedDigest,
                                        const std::filesystem::path& shardDirectory,
                                        const std::vector<std::string>& materialRoles)
{
  auto material = readVerifiedMaterialIndex(indexFile, &expectedDigest, true);
  const auto roles = verifyRoleMaterials(material, roleFile);
  return openStagedGgufRoleShards(std::move(material), roles, shardDirectory, materialRoles);
}

GgufPipelineRoleMaterial
nativePlanGgufPipelineRoleMaterial(const std::filesystem::path& indexFile,
                                 const std::filesystem::path& roleFile,
                                 const std::string& expectedDigest,
                                 const NativeSelectionRoleV3& role)
{
  const auto material = readVerifiedMaterialIndex(indexFile, &expectedDigest, true);
  return planGgufPipelineRoleMaterial(material, verifyRoleMaterials(material, roleFile), role);
}

GgufPipelineGraph
nativeReadPinnedGgufPipelineGraph(const std::filesystem::path& indexFile,
                                 const std::string& expectedDigest,
                                 const std::filesystem::path& shardDirectory)
{
  const auto material = readVerifiedMaterialIndex(indexFile, &expectedDigest, true);
  auto shard = *findPipelineMetadataShard(material.shards);
  bindStagedGgufShard(shard, resolveStagedGgufDirectory(shardDirectory));
  return readPipelineGraph(shard);
}

GgufPipelineGraph
nativeReadGgufPipelineGraph(const GgufPipelineMaterials& materials)
{
  if (!materials.contract)
    fail("GGUF_PIPELINE_GRAPH_ROLE");
  auto result = readPipelineGraph(*findPipelineMetadataShard(materials.shards));
  result.requireClosedRange(materials.contract->layerBegin, materials.contract->layerEnd);
  return result;
}

std::vector<GgufShardIndex>
nativeOpenGgufPipelineRoleMaterial(const std::filesystem::path& indexFile,
                                 const std::filesystem::path& roleFile,
                                 const std::string& expectedDigest,
                                 const std::filesystem::path& shardDirectory,
                                 const NativeSelectionRoleV3& role)
{
  auto material = readVerifiedMaterialIndex(indexFile, &expectedDigest, true);
  const auto roles = verifyRoleMaterials(material, roleFile);
  const auto planned = planGgufPipelineRoleMaterial(material, roles, role);
  if (planned.artifactDigest != role.artifactDigest)
    fail("GGUF_PIPELINE_ROLE_ARTIFACT_MISMATCH", role.selectedRole);
  auto shards = openStagedGgufRoleShards(std::move(material), roles, shardDirectory,
                                         planned.materialRoles, planned.metadataShardBasename);
  const auto metadata = findPipelineMetadataShard(shards);
  readPipelineGraph(*metadata).requireClosedRange(role.layerBegin, role.layerEnd);
  return shards;
}

void
nativeStageGgufPipelineRoleMaterial(const std::filesystem::path& indexFile,
                                  const std::filesystem::path& roleFile,
                                  const std::string& expectedDigest,
                                  const std::filesystem::path& sourceDirectory,
                                  const std::filesystem::path& destination,
                                  const NativeSelectionRoleV3& role,
                                  std::uint64_t diskReserveBytes,
                                  const std::function<void()>& requireActive)
{
  requireActive();
  const auto parent = resolveStagedGgufDirectory(destination.parent_path());
  if (parent != destination.parent_path() || destination.filename().empty() ||
      destination.filename() == "." || destination.filename() == "..")
    fail("GGUF_STAGE_DESTINATION", destination.string());
  if (std::filesystem::exists(std::filesystem::symlink_status(destination)))
    fail("GGUF_STAGE_DESTINATION_EXISTS", destination.string());
  if (resolveStagedGgufDirectory(sourceDirectory) != sourceDirectory)
    fail("GGUF_STAGE_SOURCE_DIRECTORY", sourceDirectory.string());

  const auto shards = nativeOpenGgufPipelineRoleMaterial(indexFile, roleFile, expectedDigest,
                                                       sourceDirectory, role);
  auto remaining = role.maxSourceBytes;
  for (const auto& shard : shards) {
    if (shard.fileSize > remaining)
      fail("GGUF_PIPELINE_SOURCE_BUDGET", role.selectedRole);
    remaining -= shard.fileSize;
  }
  if (remaining != 0)
    fail("GGUF_PIPELINE_SOURCE_BUDGET", role.selectedRole);
  remaining = role.maxSourceBytes;
  const auto checkSpace = [&] {
    const auto available = std::filesystem::space(parent).available;
    if (available < diskReserveBytes || remaining > available - diskReserveBytes)
      fail("GGUF_STAGE_DISK_BUDGET", destination.string());
  };
  checkSpace();

  auto pattern = (parent / ".gguf-stage-XXXXXX").string();
  if (!::mkdtemp(pattern.data()))
    fail("GGUF_STAGE_CREATE", parent.string());
  const std::filesystem::path staging(pattern);
  bool committed = false;
  BOOST_SCOPE_EXIT_ALL(&) {
    if (!committed) {
      std::error_code cleanup;
      std::filesystem::remove_all(staging, cleanup);
    }
  };

  std::vector<std::uint8_t> buffer(INTEGRITY_BLOCK_BYTES);
  constexpr std::uint64_t DISK_CHECK_INTERVAL = 64 * INTEGRITY_BLOCK_BYTES;
  for (const auto& shard : shards) {
    requireActive();
    VerifiedBlockReader source(shard);
    const auto outputPath = staging / std::filesystem::path(shard.path).filename();
    std::ofstream output(outputPath, std::ios::binary);
    if (!output)
      fail("GGUF_STAGE_WRITE", outputPath.string());
    for (std::uint64_t offset = 0; offset < shard.fileSize;) {
      requireActive();
      if (offset % DISK_CHECK_INTERVAL == 0)
        checkSpace();
      const auto size = std::min<std::uint64_t>(buffer.size(), shard.fileSize - offset);
      source.read(offset, buffer.data(), size);
      output.write(reinterpret_cast<const char*>(buffer.data()), size);
      if (!output)
        fail("GGUF_STAGE_WRITE", outputPath.string());
      remaining -= size;
      offset += size;
    }
    output.close();
    if (!output)
      fail("GGUF_STAGE_WRITE", outputPath.string());
  }
  requireActive();
  checkSpace();
  (void)nativeOpenGgufPipelineRoleMaterial(indexFile, roleFile, expectedDigest, staging, role);
  requireActive();
  if (::renameat2(AT_FDCWD, staging.c_str(), AT_FDCWD, destination.c_str(), RENAME_NOREPLACE) != 0)
    fail("GGUF_STAGE_PUBLISH", destination.string() + ": " + std::strerror(errno));
  committed = true;
}

std::string
nativeGgufPipelineGraphDigest(const std::string& materialIndexDigest)
{
  if (!isSha256(materialIndexDigest))
    fail("GGUF_PIPELINE_GRAPH_INDEX_DIGEST");
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-deepseek41-gguf-text-graph-v1"},
    {"materialIndexDigest", materialIndexDigest}}));
}

GgufPipelineCatalogLayout
nativeBuildGgufPipelineCatalogLayout(const NativeJson& root, NativeModelDescriptor descriptor,
  std::map<std::string, NativeRoleResourceRequirement> resources,
  const NativeAssemblyControl& control)
{
  control.requireActive();
  const auto& sourceConfig = root.at("source");
  const auto& split = root.at("splitter");
  const auto& recipe = root.at("recipe");
  GgufPipelineCatalogLayout result;
  auto& model = result.model;
  model.descriptor = std::move(descriptor);
  model.canonicalSourceName = sourceConfig.at("data_name").get<std::string>();
  model.canonicalSourceDigest = sourceConfig.at("digest").get<std::string>();
  model.modelManifestDigest = sourceConfig.at("model_manifest_digest").get<std::string>();
  model.canonicalGraphDigest = nativeGgufPipelineGraphDigest(model.canonicalSourceDigest);
  if (model.descriptor.adapterId != "deepseek-v41" || model.descriptor.modelFormat != "gguf" ||
      model.descriptor.graphDigest != model.canonicalGraphDigest ||
      sourceConfig.at("canonical_graph_digest") != model.canonicalGraphDigest)
    fail("GGUF_PIPELINE_CATALOG_MODEL_IDENTITY");
  const std::filesystem::path indexFile = sourceConfig.at("gguf_material_index").get<std::string>();
  const std::filesystem::path roleFile = sourceConfig.at("gguf_role_index").get<std::string>();
  const std::filesystem::path metadataDirectory =
    sourceConfig.at("gguf_metadata_directory").get<std::string>();
  if (!indexFile.is_absolute() || !roleFile.is_absolute() || !metadataDirectory.is_absolute())
    fail("GGUF_PIPELINE_CATALOG_PATH");
  auto remaining = control.maxSourceBytes;
  const auto material = readVerifiedMaterialIndex(indexFile, &model.canonicalSourceDigest, true,
                                                  &remaining);
  control.requireActive();
  const auto inventory = verifyRoleMaterials(material, roleFile, &remaining);
  auto metadata = *findPipelineMetadataShard(material.shards);
  if (metadata.dataOffset > remaining)
    fail("GGUF_PIPELINE_CATALOG_SOURCE_BUDGET", metadata.path);
  control.requireActive();
  bindStagedGgufShard(metadata, resolveStagedGgufDirectory(metadataDirectory));
  const auto facts = readPipelineGraph(metadata);
  model.canonicalSourceBytes = metadata.fileSize;
  const auto layerCount = facts.layers.size();
  if (inventory.at("blockCount") != layerCount)
    fail("GGUF_PIPELINE_CATALOG_LAYER_COUNT");

  const auto vocabSize = [&](const std::string& name) {
    for (const auto& shard : material.shards) {
      const auto tensor = std::find_if(shard.tensors.begin(), shard.tensors.end(),
        [&](const auto& value) { return value.name == name; });
      if (tensor == shard.tensors.end())
        continue;
      if (tensor->shape.size() != 2 || tensor->shape.front() != facts.hiddenSize ||
          tensor->shape.back() > std::numeric_limits<std::int32_t>::max())
        fail("GGUF_PIPELINE_CATALOG_VOCABULARY", name);
      return static_cast<std::int64_t>(tensor->shape.back());
    }
    fail("GGUF_PIPELINE_CATALOG_VOCABULARY", name);
  };
  const auto vocab = vocabSize("output.weight");
  if (vocabSize("token_embd.weight") != vocab)
    fail("GGUF_PIPELINE_CATALOG_VOCABULARY");
  if (facts.maxContextTokens == 0 ||
      facts.maxContextTokens > std::numeric_limits<std::int32_t>::max() ||
      !facts.eosTokenId || *facts.eosTokenId >= vocab)
    fail("GGUF_PIPELINE_CATALOG_GENERATION_FACTS");
  result.generation = {"input_ids", static_cast<std::uint64_t>(vocab), {*facts.eosTokenId},
                       {}, facts.maxContextTokens};

  auto& graph = model.graph;
  graph.graphDigest = model.canonicalGraphDigest;
  const auto tokens = std::string("tokens");
  graph.modelInputs = {{result.generation.tokenInputName, "int64", {std::int64_t{1}, tokens}, {}}};
  graph.modelOutputs = {{"logits", "float32", {std::int64_t{1}, tokens, vocab}, {}}};
  const auto boundaryPorts = [&](std::uint64_t cut) {
    const auto label = std::to_string(cut);
    const auto width = static_cast<std::int64_t>(facts.hiddenSize);
    const auto streams = static_cast<std::int64_t>(facts.hiddenStreams);
    return std::vector<NativeTensorContract>{
      {"h." + label, "float32", {tokens, streams, width}, {}},
      {"pre_mix." + label, "float32", {tokens, streams}, {}},
      {"position_ids." + label, "int64", {tokens}, {}},
      {"input_ids." + label, "int64", {std::int64_t{1}, tokens}, {}}};
  };
  std::vector<bool> canCut(layerCount, true);
  for (std::size_t layer = 0; layer < layerCount; ++layer) {
    const auto name = "layer." + std::to_string(layer);
    graph.nodes.push_back({name, "DeepSeekV41DecoderLayer", layer});
    graph.topologicalOrder.push_back(name);
    const auto& fact = facts.layers[layer];
    for (const auto& source : {fact.kvSource, fact.indexSource, fact.candidateSource}) {
      if (!source)
        continue;
      for (auto cut = static_cast<std::size_t>(*source) + 1; cut <= layer; ++cut)
        canCut[cut] = false;
    }
  }
  // The planning graph's identity does not change when a different closed
  // subset of the physical boundaries is chosen for this candidate.
  for (std::size_t cut = 1; cut < layerCount; ++cut) {
    for (auto port : boundaryPorts(cut)) {
      if (canCut[cut])
        graph.legalCutEdges.push_back(port.name);
      const auto id = port.name;
      graph.edges.push_back({id, graph.topologicalOrder[cut - 1],
                             {graph.topologicalOrder[cut]}, std::move(port)});
    }
  }

  auto& candidate = result.candidate;
  candidate.model = model.descriptor;
  candidate.graphDigest = graph.graphDigest;
  candidate.source = "PRE_SPLIT";
  auto& plan = candidate.executionPlan;
  plan.modelName = model.descriptor.modelName;
  plan.modelFamily = "deepseek-v41";
  plan.modelFormat = "gguf";
  plan.plannerKind = "deepseek-v41-gguf-pp";
  plan.roles = split.at("roles").get<std::vector<std::string>>();
  auto ranges = split.at("cuts").get<std::vector<std::uint64_t>>();
  if (plan.roles.empty() || ranges.size() >= layerCount ||
      ranges.size() + 1 != plan.roles.size())
    fail("GGUF_PIPELINE_CATALOG_COVER");
  const auto roleAbis = recipe.find("backend_abi_by_role");
  if (roleAbis != recipe.end() && (recipe.contains("backend_abi") || !roleAbis->is_object() ||
      roleAbis->size() != plan.roles.size())) {
    fail("GGUF_PIPELINE_CATALOG_BACKEND_ABI");
  }
  ranges.insert(ranges.begin(), 0);
  ranges.push_back(layerCount);
  candidate.inputIngressRole = plan.roles.front();
  candidate.resultEgressRole = plan.roles.back();
  candidate.requirementsByRole = std::move(resources);
  result.recipeDigest = nativePlanningDigest(nativeCanonicalJson(recipe));
  candidate.splitter = {plan.plannerKind, "1", nativePlanningDigest(nativeCanonicalJson(
    NativeJson{{"graph", graph.graphDigest}, {"split", split}, {"recipe", result.recipeDigest}}))};

  const auto assemblyPorts = [](const std::vector<NativeTensorContract>& ports) {
    std::vector<NativeAssemblyTensorContractV3> result;
    for (const auto& port : ports)
      result.push_back({port.name, port.dtype, port.shape});
    return result;
  };
  auto inputs = graph.modelInputs;
  for (std::size_t stage = 0; stage < plan.roles.size(); ++stage) {
    control.requireActive();
    const auto begin = ranges[stage];
    const auto end = ranges[stage + 1];
    facts.requireClosedRange(begin, end);
    const auto& name = plan.roles[stage];
    for (auto layer = begin; layer < end; ++layer)
      candidate.nodeRoles.emplace(graph.topologicalOrder[layer], name);
    auto outputs = graph.modelOutputs;
    if (stage + 1 < plan.roles.size()) {
      outputs = boundaryPorts(end);
      std::vector<std::string> names;
      for (const auto& port : outputs) {
        candidate.crossPartitionTensors.push_back(port.name);
        names.push_back(port.name);
      }
      const auto keyScope = "gguf-stage-" + std::to_string(end);
      plan.dependencies.emplace_back(std::vector<std::string>{name},
        std::vector<std::string>{plan.roles[stage + 1]}, keyScope,
        "/NDNSF/DI/DeepSeekV41/Pipeline",
        "{producerProvider}/NDNSF/DI/DeepSeekV41/Pipeline/"
        "{sessionId}/{producerRole}/{keyScope}/{sequence}",
        0, 0, std::move(names));
      plan.dependencies.back().dependencyId = keyScope;
      plan.dependencies.back().operationKind = "PIPELINE";
    }
    const auto& budget = candidate.requirementsByRole.at(name);
    const auto peak = budget.estimatedPeakGpuMemoryBytes();
    if (budget.backends.size() != 1 || !peak)
      fail("GGUF_PIPELINE_CATALOG_RESOURCE_PROFILE", name);
    constexpr std::uint64_t MIB = 1 << 20;
    NativeSelectionRoleV3 role;
    role.role = role.selectedRole = name;
    role.roleKind = "PIPELINE_RANGE";
    role.layerBegin = begin;
    role.layerEnd = end;
    role.backend = budget.backends.front();
    role.requiredDeviceMemoryMb = *peak / MIB + (*peak % MIB != 0);
    role.recipeDigest = result.recipeDigest;
    role.adapterId = model.descriptor.adapterId;
    role.adapterVersion = model.descriptor.adapterVersion;
    role.adapterDescriptorDigest = model.descriptor.adapter.descriptorDigest();
    role.modelManifestDigest = model.modelManifestDigest;
    role.artifactProfileDigest = recipe.at("artifact_profile_digest").get<std::string>();
    role.graphDigest = graph.graphDigest;
    role.ggufMaterialIndexDigest = model.canonicalSourceDigest;
    if (roleAbis != recipe.end()) {
      const auto abi = roleAbis->find(name);
      if (abi == roleAbis->end() || !abi->is_string() || abi->get_ref<const std::string&>().empty())
        fail("GGUF_PIPELINE_CATALOG_BACKEND_ABI", name);
      role.backendAbi = abi->get<std::string>();
    }
    else {
      role.backendAbi = recipe.at("backend_abi").get<std::string>();
    }
    role.expectedInputs = assemblyPorts(inputs);
    role.expectedOutputs = assemblyPorts(outputs);
    auto [stateInput, stateOutput] = ggufPipelineStatePorts(begin);
    role.expectedInputs.push_back({stateInput.name, stateInput.dtype, stateInput.shape});
    role.expectedOutputs.push_back({stateOutput.name, stateOutput.dtype, stateOutput.shape});
    candidate.roleStateInputsByRole.emplace(name,
      std::vector<NativeTensorContract>{std::move(stateInput)});
    candidate.roleStateOutputsByRole.emplace(name,
      std::vector<NativeTensorContract>{std::move(stateOutput)});
    role.precision = model.descriptor.precision;
    role.quantization = recipe.at("quantization").get<std::string>();
    role.layout = "native";
    role.padding = "none";
    role.protectionEpoch = recipe.at("protection_epoch").get<std::string>();
    const auto planned = planGgufPipelineRoleMaterial(material, inventory, role);
    role.artifactDigest = planned.artifactDigest;
    role.maxSourceBytes = planned.sourceBytes;
    candidate.fragmentsByRole.emplace(name, nativePlanningDigest(nativeCanonicalJson(
      NativeJson{{"graph", graph.graphDigest}, {"begin", begin}, {"end", end}})));
    candidate.artifactsByRole.emplace(name, std::vector<std::string>{role.artifactDigest});
    result.roles.push_back(std::move(role));
    inputs = std::move(outputs);
  }
  candidate.candidateDigest = candidate.computedDigest();
  NativeRequestPreparation::validateRoles(model, candidate, result.roles);
  control.requireActive();
  return result;
}

std::pair<NativeTensorContract, NativeTensorContract>
ggufPipelineStatePorts(std::uint64_t layerBegin)
{
  const auto suffix = "." + std::to_string(layerBegin);
  return {{"gguf_state_in" + suffix, "uint8", {GGUF_STATE_HANDLE_BYTES}, {}},
          {"gguf_state_out" + suffix, "uint8", {GGUF_STATE_HANDLE_BYTES}, {}}};
}

} // namespace ndnsf::di::deepseek
