#ifndef NDNSF_DI_PREPARED_ONNX_METADATA_HPP
#define NDNSF_DI_PREPARED_ONNX_METADATA_HPP

#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-source-transform.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace ndnsf::di {

struct AutomaticOnnxContract;
struct AutomaticOnnxModel;
struct NativeInspectedModel;

/** Rebuild planning edges and ports from the same inspected facts used at cold prepare. */
NativeGraphSnapshot
restoreNativeOnnxPlanningGraph(const std::string& graphMetadataJson,
                              const NativeModelDescriptor& model,
                              const NativeAssemblyControl& control);

/** Rebuild the same planning graph without binding its derived identity to a
 * descriptor plan-graph digest.
 *
 * The DeepSeek catalog route pins `graphDigest` to the canonical source identity
 * while the graph metadata records the planning-graph identity, so a reference-only
 * restore cannot use the descriptor-bound overload. The caller must still compare
 * the returned `graphDigest` and node order with the sealed inspection facts it
 * admitted; this function only proves the recorded facts are internally coherent.
 */
NativeGraphSnapshot
restoreNativeOnnxPlanningGraphFacts(const std::string& graphMetadataJson,
                                    const std::string& adapterDescriptorDigest,
                                    const NativeAssemblyControl& control);

/** Decoded preparation facts; neither signature trust nor execution permission. */
struct NativePreparedOnnxMetadata
{
  NativeOnnxGraphInspection graph;
  std::shared_ptr<const AutomaticOnnxContract> automaticContract;
  std::vector<NativeOnnxNodeLayout> tensorLayouts;
};

/** Decode bounded source facts against their original physical inventory.
 * This checks declarations, not object trust, authorization or backend readiness.
 */
std::shared_ptr<const AutomaticOnnxContract>
decodeNativeAutomaticOnnxSourceMetadata(const NativeJson& automatic,
                                      const std::string& modelDigest,
                                      std::uint64_t initializerBytes,
                                      const std::string& initializerObjectDigest,
                                      const NativeAssemblyControl& control);

/** Preserve v1 bytes unless the graph supplies tensor layouts; automatic models use v2. */
std::string
encodeNativePreparedOnnxMetadata(const NativeInspectedModel& model,
                                const NativeOnnxGraphInspection& graph,
                                const AutomaticOnnxModel* automaticModel,
                                const NativeAssemblyControl& control,
                                const std::vector<NativeOnnxNodeLayout>& tensorLayouts = {});

/** Decode graph facts and, for v2, the inventory-bound immutable contract. */
NativePreparedOnnxMetadata
decodeNativePreparedOnnxMetadata(const NativeJson& metadata,
                                const NativeAssemblyControl& control);

/** Preserve historical v1 payloads; fully validate automatic v2 before reuse. */
void
validateNativePreparedMetadataVersion(const NativeJson& metadata,
                                     const NativeAssemblyControl& control);

} // namespace ndnsf::di

#endif // NDNSF_DI_PREPARED_ONNX_METADATA_HPP
