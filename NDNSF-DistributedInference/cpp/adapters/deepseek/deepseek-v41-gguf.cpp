#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace ndnsf::di::deepseek {
namespace {

constexpr std::uint64_t MAX_TENSORS = 1'000'000;
constexpr std::uint64_t MAX_METADATA = 1'000'000;
constexpr std::uint64_t MAX_DIMS = 8;
constexpr std::uint64_t MAX_STRING = 64 * 1024 * 1024;
constexpr std::uint64_t MAX_METADATA_VALUE = 64 * 1024 * 1024;
constexpr unsigned MAX_ARRAY_DEPTH = 8;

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
  explicit Reader(const std::filesystem::path& path)
    : m_path(path)
  {
    m_stream.open(path, std::ios::binary);
    if (!m_stream)
      fail("GGUF_OPEN_FAILED", path.string());
    m_stream.seekg(0, std::ios::end);
    const auto end = m_stream.tellg();
    if (end < 0)
      fail("GGUF_SIZE_FAILED", path.string());
    m_size = static_cast<std::uint64_t>(end);
    m_stream.seekg(0, std::ios::beg);
  }

  std::uint64_t
  size() const noexcept
  {
    return m_size;
  }

  std::uint64_t
  position() const noexcept
  {
    return m_position;
  }

  void
  seek(std::uint64_t position)
  {
    if (position > m_size)
      fail("GGUF_TRUNCATED", "seek beyond file");
    m_stream.seekg(static_cast<std::streamoff>(position), std::ios::beg);
    if (!m_stream)
      fail("GGUF_TRUNCATED", "seek failed");
    m_position = position;
  }

  void
  read(void* destination, std::size_t bytes)
  {
    if (bytes > m_size - m_position)
      fail("GGUF_TRUNCATED", "read beyond file");
    m_stream.read(static_cast<char*>(destination), static_cast<std::streamsize>(bytes));
    if (!m_stream)
      fail("GGUF_TRUNCATED", "read failed");
    m_position += bytes;
  }

  template<typename T>
  T
  readNumber()
  {
    static_assert(sizeof(T) <= 8 && std::is_integral<T>::value, "integer only");
    std::array<std::uint8_t, sizeof(T)> bytes{};
    read(bytes.data(), bytes.size());
    T value = 0;
    for (std::size_t index = 0; index < bytes.size(); ++index)
      value |= static_cast<T>(bytes[index]) << (8 * index);
    return value;
  }

  std::string
  readString()
  {
    const auto length = readNumber<std::uint64_t>();
    if (length > MAX_STRING || length > m_size - m_position)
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
  std::filesystem::path m_path;
  std::ifstream m_stream;
  std::uint64_t m_size = 0;
  std::uint64_t m_position = 0;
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
  std::ifstream input(path, std::ios::binary);
  if (!input)
    fail("GGUF_OPEN_FAILED", path.string());
  input.seekg(static_cast<std::streamoff>(found->absoluteOffset + relativeOffset),
              std::ios::beg);
  if (!input)
    fail("GGUF_TENSOR_RANGE", tensorName);
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
  if (length) {
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(length));
    if (!input)
      fail("GGUF_TENSOR_READ", tensorName);
  }
  return bytes;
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
nativeReadGgufShardIndex(const std::filesystem::path& path)
{
  Reader reader(path);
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
  if (index.dataOffset > reader.size())
    fail("GGUF_DATA_OFFSET");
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

std::string
nativeGgufShardSha256(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input)
    fail("GGUF_OPEN_FAILED", path.string());
  SHA256_CTX context;
  SHA256_Init(&context);
  std::array<char, 1 << 20> buffer{};
  while (input) {
    input.read(buffer.data(), buffer.size());
    const auto read = input.gcount();
    if (read > 0)
      SHA256_Update(&context, buffer.data(), static_cast<std::size_t>(read));
  }
  if (!input.eof())
    fail("GGUF_READ_FAILED", path.string());
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256_Final(digest, &context);
  std::string value = "sha256:";
  for (const auto byte : digest) {
    value += "0123456789abcdef"[byte >> 4];
    value += "0123456789abcdef"[byte & 15];
  }
  return value;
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
buildMaterialIndex(const std::vector<GgufShardIndex>& indexes)
{
  ndnsf::di::NativeJson document;
  document["schema"] = "ndnsf-di-gguf-material-index-v1";
  document["shards"] = ndnsf::di::NativeJson::array();
  for (const auto& index : indexes) {
    ndnsf::di::NativeJson shard;
    shard["alignment"] = index.alignment;
    shard["bytes"] = index.fileSize;
    shard["dataOffset"] = index.dataOffset;
    shard["metadata"] = index.metadata;
    shard["metadataCount"] = index.metadataCount;
    shard["path"] = index.path;
    shard["sha256"] = nativeGgufShardSha256(index.path);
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
readIndexDocument(const std::filesystem::path& indexFile)
{
  std::ifstream input(indexFile, std::ios::binary);
  if (!input)
    fail("GGUF_INDEX_OPEN_FAILED", indexFile.string());
  input.seekg(0, std::ios::end);
  const auto length = input.tellg();
  if (length < 0 || static_cast<std::uint64_t>(length) > 256 * 1024 * 1024)
    fail("GGUF_INDEX_SIZE", indexFile.string());
  input.seekg(0, std::ios::beg);
  std::string text(static_cast<std::size_t>(length), '\0');
  if (length)
    input.read(text.data(), length);
  if (!input)
    fail("GGUF_INDEX_READ", indexFile.string());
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

VerifiedMaterialIndex
readVerifiedMaterialIndex(const std::filesystem::path& indexFile)
{
  const auto document = readIndexDocument(indexFile);
  try {
    if (!document.is_object() ||
        document.at("schema").get<std::string>() != "ndnsf-di-gguf-material-index-v1" ||
        !document.at("shards").is_array())
      fail("GGUF_INDEX_SCHEMA", indexFile.string());
    std::vector<std::filesystem::path> shards;
    for (const auto& entry : document.at("shards")) {
      if (!entry.is_object() || !entry.at("path").is_string())
        fail("GGUF_INDEX_SCHEMA", indexFile.string());
      shards.emplace_back(entry.at("path").get<std::string>());
    }
    if (shards.empty())
      fail("GGUF_INDEX_SCHEMA", indexFile.string());
    auto indexes = readShardIndexes(std::move(shards));
    const auto regenerated = ndnsf::di::nativeCanonicalJson(buildMaterialIndex(indexes));
    if (regenerated != ndnsf::di::nativeCanonicalJson(document))
      fail("GGUF_INDEX_MISMATCH", indexFile.string());
    return {std::move(indexes), ndnsf::di::nativePlanningDigest(regenerated)};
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

} // namespace

std::string
nativeGgufMaterialIndexJson(const std::vector<std::filesystem::path>& shards)
{
  return ndnsf::di::nativeCanonicalJson(buildMaterialIndex(readShardIndexes(shards)));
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

std::string
nativeGgufRoleMaterialsFromIndex(const std::filesystem::path& indexFile)
{
  const auto material = readVerifiedMaterialIndex(indexFile);
  return ndnsf::di::nativeCanonicalJson(buildVerifiedRoleMaterials(material));
}

void
nativeVerifyGgufRoleMaterialIndexFile(const std::filesystem::path& indexFile,
                                    const std::filesystem::path& roleFile)
{
  const auto roles = ndnsf::di::nativeCanonicalJson(readIndexDocument(roleFile));
  if (nativeGgufRoleMaterialsFromIndex(indexFile) != roles)
    fail("GGUF_ROLE_INDEX_MISMATCH", roleFile.string());
}

} // namespace ndnsf::di::deepseek
