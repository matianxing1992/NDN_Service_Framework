#ifndef NDNSF_DI_NATIVE_TENSOR_LAYOUT_JSON_HPP
#define NDNSF_DI_NATIVE_TENSOR_LAYOUT_JSON_HPP

#include "NativeCanonicalJson.hpp"
#include "native-source-transform.hpp"

namespace ndnsf::di {

// Reconstruction inputs are needed by the planner. The signed role recipe
// instead binds the resulting CALL ports and does not carry those inputs.
NativeJson
encodeNativeOnnxTensorLayouts(const std::vector<NativeOnnxNodeLayout>& layouts, bool planning);

std::vector<NativeOnnxNodeLayout>
decodeNativeOnnxTensorLayouts(const NativeJson& layouts, bool planning);

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_TENSOR_LAYOUT_JSON_HPP
