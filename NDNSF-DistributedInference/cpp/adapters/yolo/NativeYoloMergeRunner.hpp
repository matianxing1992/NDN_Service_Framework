#ifndef NDNSF_DI_ADAPTERS_YOLO_NATIVE_MERGE_RUNNER_HPP
#define NDNSF_DI_ADAPTERS_YOLO_NATIVE_MERGE_RUNNER_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <string>
#include <vector>

namespace ndnsf::di {

/** Exact legacy YOLO26n native postprocessing identity. */
inline constexpr const char* NATIVE_YOLO_POSTPROCESS_LEGACY_IDENTITY =
  "YOLO26n-canonical-detection-rows";
/** Explicit, order-sensitive generalized one2one postprocessing identity. */
inline constexpr const char* NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY =
  "YOLO-one2one-distance-rows-v1";

/**
 * Reorder a native Merge role's signed boundary contracts to the explicit
 * one2one input order declared by splitter.postprocessing.inputNames. That
 * order is the interleaved box/score pair sequence for strides 8, 16 and 32.
 *
 * The legacy (and any non-one2one) identity returns the boundary unchanged so
 * no existing preparation path is reordered. The one2one identity requires the
 * postprocessing object to carry exactly six unique names and those names must
 * exactly cover six unique signed boundary names.
 */
std::vector<NativeAssemblyTensorContractV3>
nativeYoloOrderedPostprocessInputs(
  const std::string& identity, const NativeJson& postprocessing,
  const std::vector<NativeAssemblyTensorContractV3>& boundary);

/**
 * Return the native Merge dependency names for identity in signed order.
 *
 * The legacy identity returns the exact YOLO26n canonical names. The one2one
 * identity derives the order from expectedInputs and requires exactly six
 * unique names. An unknown identity is rejected.
 */
std::vector<std::string>
nativeYoloPostprocessInputNames(
  const std::string& identity,
  const std::vector<NativeAssemblyTensorContractV3>& expectedInputs);

/** Build the request-scoped native consumer spec for a declared YOLO Merge. */
NativeModelRunnerSpec
nativeYoloMergeRunnerSpecFromProjection(const NativeSelectionProjectionV3& projection);

/** Construct the CPU-only YOLO postprocessing runner. */
std::shared_ptr<NativeModelRunner>
makeNativeYoloMergeRunner(const NativeModelRunnerSpec& spec);

} // namespace ndnsf::di

#endif
