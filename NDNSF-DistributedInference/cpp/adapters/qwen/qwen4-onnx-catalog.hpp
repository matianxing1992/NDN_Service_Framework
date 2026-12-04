#ifndef NDNSF_DI_QWEN4_ONNX_CATALOG_HPP
#define NDNSF_DI_QWEN4_ONNX_CATALOG_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalRolePreparer.hpp"

namespace ndnsf::di::qwen4 {

struct Qwen4OnnxLayout
{
  NativeExecutionPlan plan;
  NativeStateTensorMapping state;
};

/** Bind compiler-owned node groups to the inspected source ports and state pairs. */
Qwen4OnnxLayout
buildQwen4OnnxLayout(const NativeOnnxGraphInspection& inspection,
                     const std::vector<std::uint8_t>& graphBytes, const NativeJson& layout,
                     const std::function<void()>& requireActive);

} // namespace ndnsf::di::qwen4

#endif // NDNSF_DI_QWEN4_ONNX_CATALOG_HPP
