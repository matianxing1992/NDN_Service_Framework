#include "wan-checkpoint.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/onnx/initializer-slice.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace ndnsf::di::wan {
namespace {

constexpr std::uint64_t PREFIX_BYTES = 8;
constexpr std::uint64_t MAX_HEADER_BYTES = 4U << 20;
constexpr std::uint64_t FLOAT_BYTES = 4;

enum class StorageWidth
{
  F32,
  F16,
  BF16,
  // Weight-only int8 keeps its own bytes; it is not widened to FP32 because
  // the lowering dequantizes it with its per-channel scale tensor.
  INT8
};

/** One source tensor, with both its raw file extent and its FP32 virtual extent. */
struct TensorExtent
{
  std::uint64_t rawBegin = 0;
  std::uint64_t rawLength = 0;
  std::uint64_t virtualBegin = 0;
  std::uint64_t virtualEnd = 0;
  StorageWidth storage = StorageWidth::F32;
};

std::uint64_t
unsignedInteger(const NativeJson& value)
{
  if (!value.is_number_unsigned())
    throw std::invalid_argument("Wan checkpoint expects an unsigned integer");
  return value.get<std::uint64_t>();
}

bool
isShardLabel(const std::string& name)
{
  constexpr std::string_view ALLOWED =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.";
  return !name.empty() && name != "." && name != ".." &&
         name.find_first_not_of(ALLOWED) == std::string::npos;
}

StorageWidth
storageWidth(const NativeJson& row, const std::string& name)
{
  const auto dtype = row.value("dtype", NativeJson());
  if (dtype == "F32")
    return StorageWidth::F32;
  if (dtype == "F16")
    return StorageWidth::F16;
  if (dtype == "BF16")
    return StorageWidth::BF16;
  if (dtype == "I8")
    return StorageWidth::INT8;
  throw std::invalid_argument("Wan checkpoint has an unsupported tensor dtype: " + name);
}

std::uint64_t
sourceElementBytes(StorageWidth storage)
{
  if (storage == StorageWidth::F32)
    return FLOAT_BYTES;
  if (storage == StorageWidth::INT8)
    return 1;
  return 2;
}

NativeJson
readHeader(const NativeCanonicalByteRangeSource& source, std::uint64_t& payloadStart)
{
  if (source.size() < PREFIX_BYTES)
    throw std::invalid_argument("Wan SafeTensors length prefix is missing");
  const auto prefix = source.read(0, PREFIX_BYTES);
  if (prefix.size() != PREFIX_BYTES)
    throw std::invalid_argument("Wan SafeTensors length prefix is truncated");
  std::uint64_t length = 0;
  for (std::size_t i = 0; i < prefix.size(); ++i)
    length |= static_cast<std::uint64_t>(prefix[i]) << (8 * i);
  if (length == 0 || length > MAX_HEADER_BYTES || length > source.size() - PREFIX_BYTES)
    throw std::invalid_argument("Wan SafeTensors header exceeds its bounds");
  const auto bytes = source.read(PREFIX_BYTES, length);
  if (bytes.size() != length || bytes.front() != '{')
    throw std::invalid_argument("Wan SafeTensors header is invalid");
  payloadStart = PREFIX_BYTES + length;
  return nativeParseJson(std::string(bytes.begin(), bytes.end()), 8);
}

void
setExternalRange(onnx::TensorProto& tensor, const std::string& shard,
                 std::uint64_t start, std::uint64_t length)
{
  tensor.clear_external_data();
  tensor.set_data_location(onnx::TensorProto::EXTERNAL);
  for (const auto& [key, value] : {std::pair<std::string, std::string>{"location", shard},
                                   {"offset", std::to_string(start)},
                                   {"length", std::to_string(length)}}) {
    auto* entry = tensor.add_external_data();
    entry->set_key(key);
    entry->set_value(value);
  }
}

bool
isScaleName(const std::string& name)
{
  constexpr std::string_view SUFFIX = ".scale";
  return name.size() > SUFFIX.size() &&
         name.compare(name.size() - SUFFIX.size(), SUFFIX.size(), SUFFIX) == 0;
}

onnx::TensorProto
externalTensor(const std::string& name, const NativeJson& row,
               StorageWidth storage, std::uint64_t rawLength, std::uint64_t& elementCount)
{
  if (!row.is_object() || row.size() != 3 || !row.contains("shape") ||
      !row.at("shape").is_array() || row.at("shape").size() > 5 || name.empty() ||
      name.find('\0') != std::string::npos)
    throw std::invalid_argument("Wan checkpoint has an unsupported tensor descriptor: " +
                                name + " " + row.dump());

  onnx::TensorProto tensor;
  tensor.set_name(name);
  tensor.set_data_type(storage == StorageWidth::INT8 ? onnx::TensorProto::INT8
                                                    : onnx::TensorProto::FLOAT);
  const auto elementBytes = sourceElementBytes(storage);
  std::uint64_t expected = elementBytes;
  for (const auto& extent : row.at("shape")) {
    const auto dim = unsignedInteger(extent);
    if (dim == 0 || dim > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
        dim > std::numeric_limits<std::uint64_t>::max() / expected)
      throw std::invalid_argument("Wan checkpoint tensor extent overflows: " + name);
    expected *= dim;
    tensor.add_dims(static_cast<std::int64_t>(dim));
  }
  if (expected != rawLength)
    throw std::invalid_argument("Wan checkpoint tensor shape and byte length differ: " + name);
  elementCount = expected / elementBytes;
  if (elementCount > std::numeric_limits<std::uint64_t>::max() / FLOAT_BYTES)
    throw std::invalid_argument("Wan checkpoint tensor extent overflows: " + name);

  return tensor;
}

std::uint32_t
halfToFloatBits(std::uint16_t value)
{
  const auto sign = static_cast<std::uint32_t>(value & 0x8000U) << 16;
  const auto exponent = static_cast<std::uint32_t>((value >> 10) & 0x1FU);
  const auto mantissa = static_cast<std::uint32_t>(value & 0x3FFU);
  if (exponent == 0) {
    if (mantissa == 0)
      return sign;
    auto normalized = mantissa;
    std::uint32_t shift = 0;
    while ((normalized & 0x400U) == 0) {
      normalized <<= 1;
      ++shift;
    }
    const auto biased = static_cast<std::uint32_t>(113 - shift);
    return sign | (biased << 23) | ((normalized & 0x3FFU) << 13);
  }
  if (exponent == 0x1FU)
    return sign | 0x7F800000U | (mantissa << 13);
  return sign | ((exponent - 15 + 127) << 23) | (mantissa << 13);
}

std::uint32_t
widenedBits(std::uint16_t value, StorageWidth storage)
{
  if (storage == StorageWidth::BF16)
    return static_cast<std::uint32_t>(value) << 16;
  return halfToFloatBits(value);
}

std::vector<std::uint8_t>
readHalfExtent(const NativeCanonicalByteRangeSource& owner, const TensorExtent& extent,
               std::uint64_t virtualOffset, std::uint64_t length)
{
  const auto relative = virtualOffset - extent.virtualBegin;
  const auto first = relative / FLOAT_BYTES;
  const auto inner = relative % FLOAT_BYTES;
  const auto last = (relative + length - 1) / FLOAT_BYTES;
  const auto count = last - first + 1;
  if (count > std::numeric_limits<std::uint64_t>::max() / 2 ||
      count > std::numeric_limits<std::size_t>::max() / FLOAT_BYTES)
    throw std::out_of_range("Wan checkpoint widened range overflows");
  const auto sourceBytes = count * 2;
  const auto sourceOffset = extent.rawBegin + first * 2;
  if (sourceOffset < extent.rawBegin || sourceOffset > extent.rawBegin + extent.rawLength ||
      sourceBytes > extent.rawLength - (sourceOffset - extent.rawBegin))
    throw std::out_of_range("Wan checkpoint widened range exceeds its tensor");
  auto source = owner.read(sourceOffset, sourceBytes);
  if (source.size() != sourceBytes)
    throw std::invalid_argument("Wan checkpoint tensor read returned a short range");

  std::vector<std::uint8_t> widened(static_cast<std::size_t>(length));
  for (std::uint64_t index = 0; index < count; ++index) {
    const auto position = static_cast<std::size_t>(index * 2);
    const auto value = static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(source[position]) |
      (static_cast<std::uint16_t>(source[position + 1]) << 8));
    const auto bits = widenedBits(value, extent.storage);
    for (std::uint64_t byte = 0; byte < FLOAT_BYTES; ++byte) {
      const auto position = index * FLOAT_BYTES + byte;
      if (position >= inner && position - inner < length)
        widened[static_cast<std::size_t>(position - inner)] =
          static_cast<std::uint8_t>(bits >> (8 * byte));
    }
  }
  return widened;
}

class TensorRange final : public NativeCanonicalByteRangeSource
{
public:
  TensorRange(NativeOnnxExternalReader reader, std::string shard,
              std::uint64_t offset, std::uint64_t length)
    : m_reader(std::move(reader)), m_shard(std::move(shard)), m_offset(offset), m_length(length)
  {
  }

  std::uint64_t size() const noexcept override { return m_length; }

  std::vector<std::uint8_t>
  read(std::uint64_t offset, std::uint64_t length) const override
  {
    if (offset > m_length || length > m_length - offset)
      throw std::out_of_range("Wan checkpoint tensor read exceeds its range");
    return length == 0 ? std::vector<std::uint8_t>{} : m_reader(m_shard, m_offset + offset, length);
  }

private:
  NativeOnnxExternalReader m_reader;
  std::string m_shard;
  std::uint64_t m_offset;
  std::uint64_t m_length;
};

class TensorSlice final : public NativeCanonicalByteRangeSource
{
public:
  TensorSlice(std::shared_ptr<const NativeCanonicalByteRangeSource> source, InitializerSlice slice)
    : m_source(std::move(source)), m_slice(std::move(slice))
  {
    if (m_source->size() != m_slice.sourceBytes())
      throw std::invalid_argument("Wan checkpoint slice differs from its source tensor");
  }

  std::uint64_t size() const noexcept override { return m_slice.sliceBytes(); }

  std::vector<std::uint8_t>
  read(std::uint64_t offset, std::uint64_t length) const override
  {
    if (length > NativeCanonicalMaterialBundleMaxBytes)
      throw std::out_of_range("Wan checkpoint slice exceeds its read window");
    std::vector<std::uint8_t> output;
    output.reserve(length);
    m_slice.forEachRange(offset, length, NativeCanonicalMaterialBundleMaxBytes,
                         [&](auto from, auto bytes) {
      const auto chunk = m_source->read(from, bytes);
      output.insert(output.end(), chunk.begin(), chunk.end());
    });
    return output;
  }

private:
  std::shared_ptr<const NativeCanonicalByteRangeSource> m_source;
  InitializerSlice m_slice;
};

} // namespace

struct WanCheckpoint::Shard
{
  std::shared_ptr<const NativeCanonicalByteRangeSource> owner;
  std::vector<TensorExtent> tensors;
};

WanCheckpoint::WanCheckpoint(WanCheckpointShards shards, const std::string& indexJson)
{
  if (shards.empty() || (indexJson.empty() && shards.size() != 1) ||
      indexJson.size() > MAX_HEADER_BYTES)
    throw std::invalid_argument("Wan checkpoint requires one shard or an explicit index");

  const auto index = indexJson.empty() ? NativeJson() : nativeParseJson(indexJson, 8);
  if (!indexJson.empty() && (!index.is_object() || !index.contains("weight_map") ||
      !index.at("weight_map").is_object() || index.at("weight_map").empty() ||
      !index.contains("metadata") || !index.at("metadata").contains("total_size")))
    throw std::invalid_argument("Wan checkpoint weight index is missing");
  const auto weights = index.is_null() ? NativeJson() : index.at("weight_map");

  auto validated = std::make_shared<std::map<std::string, Shard>>();
  std::uint64_t totalBytes = 0;
  for (const auto& [label, source] : shards) {
    if (!source || !isShardLabel(label))
      throw std::invalid_argument("Wan checkpoint has an invalid shard label or owner");
    std::uint64_t payloadStart = 0;
    auto header = readHeader(*source, payloadStart);
    header.erase("__metadata__");
    if (header.empty())
      throw std::invalid_argument("Wan checkpoint shard contains no tensors");
    auto& shard = validated->try_emplace(label, Shard{source, {}}).first->second;
    const auto payloadSize = source->size() - payloadStart;

    struct Pending
    {
      std::string name;
      std::uint64_t rawEnd;
      std::uint64_t elementCount;
      StorageWidth storage;
      onnx::TensorProto tensor;
    };
    std::map<std::uint64_t, Pending> pending;
    for (const auto& [name, row] : header.items()) {
      if (!weights.is_null() && (!weights.contains(name) || weights.at(name) != label))
        throw std::invalid_argument("Wan checkpoint index disagrees with tensor shard: " + name);
      if (!row.contains("data_offsets") || !row.at("data_offsets").is_array() ||
          row.at("data_offsets").size() != 2)
        throw std::invalid_argument("Wan checkpoint tensor range is missing: " + name);
      const auto& range = row.at("data_offsets");
      const auto begin = unsignedInteger(range.at(0));
      const auto end = unsignedInteger(range.at(1));
      if (begin >= end || end > payloadSize)
        throw std::invalid_argument("Wan checkpoint tensor outside its shard: " + name);
      const auto storage = storageWidth(row, name);
      std::uint64_t elementCount = 0;
      auto tensor = externalTensor(name, row, storage, end - begin, elementCount);
      if (!pending.emplace(payloadStart + begin,
          Pending{name, payloadStart + end, elementCount, storage, std::move(tensor)}).second)
        throw std::invalid_argument("Wan checkpoint tensor outside its shard: " + name);
    }
    shard.tensors.reserve(pending.size());
    auto next = payloadStart;
    std::uint64_t widening = 0;
    for (auto& [rawBegin, entry] : pending) {
      if (rawBegin != next)
        throw std::invalid_argument("Wan checkpoint tensors overlap or leave a gap");
      next = entry.rawEnd;
      const auto virtualLength = entry.elementCount *
        (entry.storage == StorageWidth::INT8 ? 1 : FLOAT_BYTES);
      if (rawBegin > std::numeric_limits<std::uint64_t>::max() - widening ||
          rawBegin + widening > std::numeric_limits<std::uint64_t>::max() - virtualLength)
        throw std::invalid_argument("Wan checkpoint virtual tensor range overflows: " +
                                    entry.name);
      const auto rawLength = entry.rawEnd - rawBegin;
      const auto virtualBegin = rawBegin + widening;
      setExternalRange(entry.tensor, label, virtualBegin, virtualLength);
      shard.tensors.push_back({rawBegin, rawLength, virtualBegin, virtualBegin + virtualLength,
                               entry.storage});
      widening += virtualLength - rawLength;
      if (!m_parameters.emplace(entry.name, std::move(entry.tensor)).second)
        throw std::invalid_argument("duplicate Wan checkpoint tensor: " + entry.name);
    }
    if (next != source->size() ||
        payloadSize > std::numeric_limits<std::uint64_t>::max() - totalBytes)
      throw std::invalid_argument("Wan checkpoint shard size disagrees with its tensor ranges");
    totalBytes += payloadSize;
  }
  if (!weights.is_null() && (weights.size() != m_parameters.size() ||
      unsignedInteger(index.at("metadata").at("total_size")) != totalBytes))
    throw std::invalid_argument("Wan checkpoint index does not cover its declared payload");
  for (auto entry = m_parameters.begin(); entry != m_parameters.end();) {
    if (!isScaleName(entry->first)) {
      ++entry;
      continue;
    }
    m_scales.emplace(entry->first, std::move(entry->second));
    entry = m_parameters.erase(entry);
  }
  for (const auto& [name, tensor] : m_parameters) {
    if (tensor.data_type() != onnx::TensorProto::INT8)
      continue;
    if (tensor.dims_size() != 2 ||
        m_scales.find(name + ".scale") == m_scales.end())
      throw std::invalid_argument("Wan INT8 weight requires a 2D tensor and a scale: " + name);
  }
  for (const auto& [name, tensor] : m_scales) {
    const auto weight = m_parameters.find(name.substr(0, name.size() - 6));
    if (weight == m_parameters.end() ||
        weight->second.data_type() != onnx::TensorProto::INT8)
      throw std::invalid_argument("Wan scale does not belong to an INT8 weight: " + name);
    if (tensor.dims_size() != 1 ||
        (tensor.dims(0) != weight->second.dims(0) && tensor.dims(0) != weight->second.dims(1)))
      throw std::invalid_argument("Wan scale length differs from its weight: " + name);
  }
  m_shards = std::move(validated);
}

NativeOnnxExternalReader
WanCheckpoint::reader() const
{
  return [shards = m_shards] (const std::string& label, std::uint64_t offset,
                             std::uint64_t length) {
    const auto shard = shards->find(label);
    if (shard == shards->end())
      throw std::invalid_argument("Wan checkpoint reader received an unknown shard");
    const auto& tensors = shard->second.tensors;
    auto range = std::upper_bound(tensors.begin(), tensors.end(), offset,
      [] (std::uint64_t value, const TensorExtent& extent) {
        return value < extent.virtualBegin;
      });
    if (range == tensors.begin())
      throw std::out_of_range("Wan checkpoint reader received a header offset");
    --range;
    if (length == 0 || offset >= range->virtualEnd || length > range->virtualEnd - offset)
      throw std::out_of_range("Wan checkpoint read crosses its tensor range");
    if (range->storage == StorageWidth::F32 || range->storage == StorageWidth::INT8) {
      const auto rawOffset = range->rawBegin + (offset - range->virtualBegin);
      auto result = shard->second.owner->read(rawOffset, length);
      if (result.size() != length)
        throw std::invalid_argument("Wan checkpoint tensor read returned a short range");
      return result;
    }
    return readHalfExtent(*shard->second.owner, *range, offset, length);
  };
}

std::shared_ptr<const NativeCanonicalByteRangeSource>
WanCheckpoint::tensorSource(const std::string& name) const
{
  auto found = m_parameters.find(name);
  if (found == m_parameters.end())
    found = m_scales.find(name);
  if (found == m_parameters.end() && found == m_scales.end())
    throw std::out_of_range("Wan checkpoint tensor is unknown: " + name);
  const auto& tensor = found->second;
  // These three fields were built by setExternalRange during checkpoint admission.
  return std::make_shared<TensorRange>(reader(), tensor.external_data(0).value(),
    std::stoull(tensor.external_data(1).value()), std::stoull(tensor.external_data(2).value()));
}

WanCheckpointSidecar::WanCheckpointSidecar(
  std::shared_ptr<const NativeCanonicalByteRangeSource> prefix)
{
  if (prefix) append(std::move(prefix));
}

std::uint64_t
WanCheckpointSidecar::append(std::shared_ptr<const NativeCanonicalByteRangeSource> source)
{
  const auto offset = m_size;
  const auto length = source->size();
  if (length == 0 || length > std::numeric_limits<std::uint64_t>::max() - offset)
    throw std::invalid_argument("Wan checkpoint sidecar range overflows");
  m_sources.emplace(offset, std::move(source));
  m_size += length;
  return offset;
}

onnx::TensorProto
WanCheckpointSidecar::addSlice(const WanCheckpoint& checkpoint, const std::string& name,
                              std::size_t axis, std::uint64_t begin, std::uint64_t end)
{
  auto found = checkpoint.parameters().find(name);
  if (found == checkpoint.parameters().end())
    found = checkpoint.scales().find(name);
  if (found == checkpoint.parameters().end() && found == checkpoint.scales().end())
    throw std::invalid_argument("Wan checkpoint slice source is unknown: " + name);
  const auto& tensor = found->second;
  const std::vector<std::uint64_t> dimensions(tensor.dims().begin(), tensor.dims().end());
  const auto elementBytes = tensor.data_type() == onnx::TensorProto::INT8 ? 1 : 4;
  const InitializerSlice range(dimensions, axis, begin, end, elementBytes);
  onnx::TensorProto result = tensor;
  result.set_dims(static_cast<int>(axis), static_cast<std::int64_t>(end - begin));
  const auto offset = append(
    std::make_shared<TensorSlice>(checkpoint.tensorSource(name), range));
  setExternalRange(result, "model.onnx.data", offset, range.sliceBytes());
  return result;
}

std::vector<std::uint8_t>
WanCheckpointSidecar::read(std::uint64_t offset, std::uint64_t length) const
{
  if (offset > m_size || length > m_size - offset || length > NativeCanonicalMaterialBundleMaxBytes)
    throw std::out_of_range("Wan checkpoint sidecar read exceeds its range or window");
  std::vector<std::uint8_t> output;
  output.reserve(length);
  while (length != 0) {
    const auto source = std::prev(m_sources.upper_bound(offset));
    const auto local = offset - source->first;
    const auto count = std::min(length, source->second->size() - local);
    auto chunk = source->second->read(local, count);
    if (chunk.size() != count)
      throw std::runtime_error("Wan checkpoint sidecar source returned a short range");
    output.insert(output.end(), chunk.begin(), chunk.end());
    offset += count;
    length -= count;
  }
  return output;
}

} // namespace ndnsf::di::wan
