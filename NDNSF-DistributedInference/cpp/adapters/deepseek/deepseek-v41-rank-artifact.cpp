#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-rank-artifact.hpp"

#include <onnx/onnx_pb.h>

#include <limits>
#include <map>
#include <set>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

void
require(bool condition, const std::string& detail)
{
  if (!condition)
    throw std::invalid_argument("deepseek v41 rank artifact: " + detail);
}

std::uint32_t
elementBytes(int dataType);

std::uint32_t
elementBits(int dataType)
{
  switch (dataType) {
    case onnx::TensorProto::INT4:
    case onnx::TensorProto::UINT4:
      return 4;
    default:
      return 8 * elementBytes(dataType);
  }
}

std::uint32_t
elementBytes(int dataType)
{
  switch (dataType) {
    case onnx::TensorProto::FLOAT:
    case onnx::TensorProto::INT32:
      return 4;
    case onnx::TensorProto::FLOAT16:
    case onnx::TensorProto::BFLOAT16:
    case onnx::TensorProto::INT16:
      return 2;
    case onnx::TensorProto::DOUBLE:
    case onnx::TensorProto::INT64:
      return 8;
    case onnx::TensorProto::FLOAT8E4M3FN:
    case onnx::TensorProto::FLOAT8E4M3FNUZ:
    case onnx::TensorProto::FLOAT8E5M2:
    case onnx::TensorProto::INT8:
    case onnx::TensorProto::UINT8:
    case onnx::TensorProto::BOOL:
      return 1;
    default:
      throw std::invalid_argument(
        "deepseek v41 rank artifact: initializer dtype is not a supported numeric type");
  }
}

std::uint64_t
checkedProduct(const std::vector<std::int64_t>& dims, std::size_t begin, std::size_t end)
{
  std::uint64_t product = 1;
  for (std::size_t index = begin; index < end; ++index) {
    require(dims[index] > 0, "initializer dimension is not positive");
    const auto dimension = static_cast<std::uint64_t>(dims[index]);
    require(product <= std::numeric_limits<std::uint64_t>::max() / dimension,
            "initializer shape overflows");
    product *= dimension;
  }
  return product;
}

void
inlineExternalData(onnx::TensorProto& tensor,
                   const DeepSeekV41ExternalDataLoader& loader)
{
  if (tensor.has_raw_data())
    return;
  require(tensor.data_location() == onnx::TensorProto::EXTERNAL,
          "initializer has no raw_data to slice");
  require(static_cast<bool>(loader), "external-data initializer needs a loader");
  std::string location;
  std::uint64_t offset = 0;
  std::uint64_t length = std::numeric_limits<std::uint64_t>::max();
  for (const auto& entry : tensor.external_data()) {
    if (entry.key() == "location")
      location = entry.value();
    else if (entry.key() == "offset")
      offset = std::stoull(entry.value());
    else if (entry.key() == "length")
      length = std::stoull(entry.value());
    else if (entry.key() == "checksum")
      continue;  // optional integrity hint; the frozen material identity is the loader's
    else
      require(false, "unsupported external-data key '" + entry.key() + "'");
  }
  require(!location.empty(), "external-data initializer has no location");
  const auto file = loader(location);
  require(!file.empty(), "external-data file '" + location + "' is empty");
  require(offset <= file.size(), "external-data offset is outside the file");
  if (length == std::numeric_limits<std::uint64_t>::max())
    length = file.size() - offset;  // ONNX: absent length means rest of the file
  require(length <= file.size() - offset,
          "external-data range is outside the file");
  std::string raw(reinterpret_cast<const char*>(file.data() + offset),
                  static_cast<std::size_t>(length));
  tensor.clear_external_data();
  tensor.set_data_location(onnx::TensorProto::DEFAULT);
  tensor.set_raw_data(std::move(raw));
}

void
applySlice(onnx::TensorProto& tensor, const DeepSeekV41RankInitializerSlice& slice)
{
  require(tensor.has_raw_data(), "initializer has no raw_data to slice");
  require(slice.extent > 0, "slice extent is zero");
  const auto dimension = slice.dimension;
  require(dimension < static_cast<std::uint32_t>(tensor.dims_size()),
          "slice dimension is out of range for '" + slice.name + "'");
  std::vector<std::int64_t> dims(tensor.dims().begin(), tensor.dims().end());
  const auto full = static_cast<std::uint64_t>(dims.at(dimension));
  require(slice.offset <= full && slice.extent <= full - slice.offset,
          "slice range is outside '" + slice.name + "'");
  const auto bits = elementBits(tensor.data_type());
  const auto outer = checkedProduct(dims, 0, dimension);
  const auto inner = checkedProduct(dims, dimension + 1, dims.size());
  const auto elements = checkedProduct(dims, 0, dims.size());
  require(tensor.raw_data().size() * 8 == elements * bits,
          "initializer raw_data does not match its shape");
  const std::string& source = tensor.raw_data();
  std::string sliced;
  if (bits % 8 == 0) {
    const auto bytes = bits / 8;
    const auto rowBytes = full * inner * bytes;
    const auto sliceBytes = slice.extent * inner * bytes;
    sliced.reserve(static_cast<std::size_t>(outer * sliceBytes));
    for (std::uint64_t index = 0; index < outer; ++index) {
      const auto offset = index * rowBytes + slice.offset * inner * bytes;
      sliced.append(source, static_cast<std::size_t>(offset),
                    static_cast<std::size_t>(sliceBytes));
    }
  }
  else {
    require(bits == 4, "only 4-bit packed initializers are supported");
    const auto outputElements = outer * slice.extent * inner;
    require(outputElements % 2 == 0,
            "packed 4-bit slice is not byte-aligned");
    sliced.assign(static_cast<std::size_t>(outputElements / 2), '\0');
    std::uint64_t outputNibble = 0;
    for (std::uint64_t index = 0; index < outer; ++index) {
      for (std::uint64_t element = slice.offset * inner;
           element < (slice.offset + slice.extent) * inner; ++element) {
        const auto sourceIndex = index * full * inner + element;
        const auto sourceByte = static_cast<std::uint8_t>(
          source.at(static_cast<std::size_t>(sourceIndex / 2)));
        const auto nibble = static_cast<std::uint8_t>(
          (sourceByte >> (sourceIndex % 2 == 0 ? 0 : 4)) & 0xF);
        auto& byte = sliced[static_cast<std::size_t>(outputNibble / 2)];
        const auto value = static_cast<std::uint8_t>(outputNibble % 2 == 0
          ? nibble : static_cast<std::uint8_t>(nibble << 4));
        byte = static_cast<char>(static_cast<std::uint8_t>(byte) | value);
        ++outputNibble;
      }
    }
  }
  dims.at(dimension) = static_cast<std::int64_t>(slice.extent);
  tensor.clear_dims();
  for (const auto value : dims) tensor.add_dims(value);
  tensor.set_raw_data(std::move(sliced));
}

} // namespace

std::vector<DeepSeekV41RankInitializerSlice>
nativeRankArtifactSlices(const DeepSeekV41RankWeightPlan& plan,
                         const std::vector<DeepSeekV41TensorSpec>& tensors)
{
  std::map<std::string, const DeepSeekV41TensorSpec*> byName;
  for (const auto& tensor : tensors)
    require(byName.emplace(tensor.name, &tensor).second, "duplicate tensor '" + tensor.name + "'");
  std::set<std::string> seen;
  std::vector<DeepSeekV41RankInitializerSlice> slices;
  for (const auto& slice : plan.slices) {
    require(!slice.name.empty(), "weight-plan slice has no tensor name");
    require(seen.insert(slice.name).second, "tensor '" + slice.name + "' appears twice");
    const auto found = byName.find(slice.name);
    require(found != byName.end(), "weight-plan tensor '" + slice.name + "' is undeclared");
    const auto& tensor = *found->second;
    if (slice.replicated)
      continue;
    require(tensor.shardDimension < tensor.dims.size(),
            "tensor '" + slice.name + "' has no shard dimension");
    require(slice.extent == tensor.dims.at(tensor.shardDimension),
            "slice extent differs from tensor '" + slice.name + "' shape");
    require(slice.end > slice.begin && slice.end <= slice.extent,
            "slice range is outside tensor '" + slice.name + "'");
    require(tensor.elementBytes > 0, "tensor '" + slice.name + "' has no element size");
    slices.push_back(DeepSeekV41RankInitializerSlice{slice.name, tensor.shardDimension,
                                                    slice.begin, slice.end - slice.begin});
  }
  return slices;
}

std::vector<DeepSeekV41RankInitializerSlice>
nativeRankArtifactScaleSlices(const DeepSeekV41RankWeightPlan& plan,
                              const std::vector<DeepSeekV41ScaleTensorSpec>& scales)
{
  std::map<std::string, const DeepSeekV41RankTensorSlice*> weightSlices;
  for (const auto& slice : plan.slices)
    require(weightSlices.emplace(slice.name, &slice).second,
            "weight plan repeats tensor '" + slice.name + "'");
  std::set<std::string> seen;
  std::vector<DeepSeekV41RankInitializerSlice> slices;
  for (const auto& scale : scales) {
    require(!scale.name.empty() && !scale.weightName.empty(), "scale tensor is unnamed");
    require(seen.insert(scale.name).second,
            "scale tensor '" + scale.name + "' appears twice");
    require(scale.unitsPerScale > 0, "scale tensor '" + scale.name + "' has zero block size");
    require(scale.dimension < scale.dims.size(),
            "scale tensor '" + scale.name + "' has no shard dimension");
    const auto found = weightSlices.find(scale.weightName);
    require(found != weightSlices.end(),
            "scale tensor '" + scale.name + "' names an undeclared weight");
    if (found->second->replicated)
      continue;
    const auto begin = found->second->begin;
    const auto end = found->second->end;
    require(begin % scale.unitsPerScale == 0 && (end - begin) % scale.unitsPerScale == 0,
            "weight slice is not aligned to the scale block size");
    const auto first = begin / scale.unitsPerScale;
    const auto count = (end - begin) / scale.unitsPerScale;
    require(count > 0 && first + count <= scale.dims.at(scale.dimension),
            "scale slice is outside tensor '" + scale.name + "' shape");
    slices.push_back(DeepSeekV41RankInitializerSlice{scale.name, scale.dimension, first, count});
  }
  return slices;
}

std::vector<std::uint8_t>
nativeMaterializeRankOnnx(const std::vector<std::uint8_t>& frozenModel,
                          const std::vector<DeepSeekV41RankInitializerSlice>& slices,
                          const DeepSeekV41ExternalDataLoader& externalData)
{
  require(!frozenModel.empty(), "frozen model is empty");
  onnx::ModelProto model;
  require(model.ParseFromArray(frozenModel.data(),
                               static_cast<int>(frozenModel.size())),
          "frozen model is not an ONNX ModelProto");
  require(model.has_graph(), "frozen model has no graph");
  auto& graph = *model.mutable_graph();
  std::set<std::string> applied;
  for (const auto& slice : slices) {
    require(!slice.name.empty(), "slice name is empty");
    require(applied.insert(slice.name).second,
            "initializer '" + slice.name + "' is sliced twice");
    onnx::TensorProto* target = nullptr;
    for (auto& initializer : *graph.mutable_initializer()) {
      if (initializer.name() != slice.name)
        continue;
      require(target == nullptr, "duplicate initializer '" + slice.name + "'");
      target = &initializer;
    }
    require(target != nullptr, "initializer '" + slice.name + "' is missing");
    inlineExternalData(*target, externalData);
    applySlice(*target, slice);
  }
  std::string serialized;
  require(model.SerializeToString(&serialized), "derived model cannot be serialized");
  return std::vector<std::uint8_t>(serialized.begin(), serialized.end());
}

} // namespace ndnsf::di::deepseek
