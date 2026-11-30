#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-rank-artifact.hpp"

#include <onnx/onnx_pb.h>

#include <limits>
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
elementBytes(int dataType)
{
  switch (dataType) {
    case onnx::TensorProto::FLOAT:
      return 4;
    case onnx::TensorProto::FLOAT16:
    case onnx::TensorProto::BFLOAT16:
      return 2;
    default:
      throw std::invalid_argument(
        "deepseek v41 rank artifact: initializer dtype is not a supported float type");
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
  const auto bytes = elementBytes(tensor.data_type());
  const auto outer = checkedProduct(dims, 0, dimension);
  const auto inner = checkedProduct(dims, dimension + 1, dims.size());
  const auto elements = checkedProduct(dims, 0, dims.size());
  require(tensor.raw_data().size() == elements * bytes,
          "initializer raw_data does not match its shape");
  const std::string& source = tensor.raw_data();
  const auto rowBytes = full * inner * bytes;
  const auto sliceBytes = slice.extent * inner * bytes;
  std::string sliced;
  sliced.reserve(static_cast<std::size_t>(outer * sliceBytes));
  for (std::uint64_t index = 0; index < outer; ++index) {
    const auto offset = index * rowBytes + slice.offset * inner * bytes;
    sliced.append(source, static_cast<std::size_t>(offset),
                  static_cast<std::size_t>(sliceBytes));
  }
  dims.at(dimension) = static_cast<std::int64_t>(slice.extent);
  tensor.clear_dims();
  for (const auto value : dims) tensor.add_dims(value);
  tensor.set_raw_data(std::move(sliced));
}

} // namespace

std::vector<std::uint8_t>
nativeMaterializeRankOnnx(const std::vector<std::uint8_t>& frozenModel,
                          const std::vector<DeepSeekV41RankInitializerSlice>& slices)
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
    applySlice(*target, slice);
  }
  std::string serialized;
  require(model.SerializeToString(&serialized), "derived model cannot be serialized");
  return std::vector<std::uint8_t>(serialized.begin(), serialized.end());
}

} // namespace ndnsf::di::deepseek
