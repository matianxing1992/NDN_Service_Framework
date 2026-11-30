#ifndef NDNSF_DI_WAN_SUMMED_PROJECTION_HPP
#define NDNSF_DI_WAN_SUMMED_PROJECTION_HPP

#include "NDNSF-DistributedInference/cpp/adapters/onnx/native-onnx-source-transform.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-source-transform.hpp"

#include <onnx/onnx_pb.h>

#include <array>
#include <limits>
#include <optional>
#include <stdexcept>

namespace ndnsf::di::wan {

inline std::uint64_t
resolveWanTwoWayPrefix(std::uint64_t extent, const std::array<std::uint64_t, 2>& weights)
{
  for (const auto weight : weights) {
    if (weight == 0 || weight > std::numeric_limits<std::uint32_t>::max())
      throw std::invalid_argument("Wan split weight is outside its bound");
  }
  if (extent > std::numeric_limits<std::uint64_t>::max() / weights[0])
    throw std::overflow_error("Wan split quota overflow");
  const auto totalWeight = weights[0] + weights[1];
  const auto quota = extent * weights[0];
  // Largest remainder, with ties assigned to the first stage or rank.
  const auto prefix = quota / totalWeight + (quota % totalWeight >= (totalWeight + 1) / 2);
  if (prefix == 0 || prefix >= extent)
    throw std::invalid_argument("Wan split produces an empty stage or rank");
  return prefix;
}

inline std::vector<std::pair<std::uint64_t, std::uint64_t>>
wanTwoRankRanges(std::uint64_t extent, std::optional<std::uint64_t> prefix)
{
  if (!prefix)
    return nativeConvInputChannelRanges(extent, 2);
  if (*prefix == 0 || *prefix >= extent)
    throw std::invalid_argument("Wan tensor split does not cover two nonempty ranks");
  return {{0, *prefix}, {*prefix, extent}};
}

/** Select inline slicing or the checkpoint sidecar while lowering a graph fragment. */
struct WanInitializerAccess
{
  NativeOnnxExternalReader reader;
  NativeOnnxInitializerSlicer slicer;

  onnx::TensorProto
  slice(const onnx::TensorProto& tensor, std::size_t axis,
        std::uint64_t begin, std::uint64_t end) const
  {
    if (slicer) return slicer(tensor, axis, begin, end);
    return sliceNativeOnnxFloatInitializer(tensor, axis, begin, end, reader);
  }
};

struct OnnxEntryCut
{
  std::vector<std::uint64_t> nodeIndices;
  std::vector<NativeAssemblyTensorContractV3> inputs;
  std::vector<NativeAssemblyTensorContractV3> outputs;
};

/** A canonical Add implemented as a local SUM on its consuming rank or both ranks. */
struct OnnxReductionCut
{
  OnnxEntryCut cut;
  bool bothRanks = false;
  std::size_t firstRank = 0;
};

struct OnnxParallelPlan
{
  NativeExecutionPlan plan;
  std::map<std::string, OnnxEntryCut> entries;
};

/** A shared canonical graph with independent CALL cuts around a native SUM. */
struct SummedProjection
{
  onnx::ModelProto model;
  std::array<OnnxEntryCut, 2> partials;
  OnnxEntryCut addBias;
};

} // namespace ndnsf::di::wan

#endif // NDNSF_DI_WAN_SUMMED_PROJECTION_HPP
