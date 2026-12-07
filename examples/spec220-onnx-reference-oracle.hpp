#ifndef NDNSF_SPEC220_ONNX_REFERENCE_ORACLE_HPP
#define NDNSF_SPEC220_ONNX_REFERENCE_ORACLE_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace spec220::oracle {

struct CompleteKvCapture
{
  std::filesystem::path directory;
  std::string provider;
  std::string boot;
  const std::vector<ndnsf::di::NativeJson>& requests;
  bool captureLogits = true;
  const std::vector<ndnsf::di::NativeJson>* warmupRequests = nullptr;
};

/** Independently replay pinned greedy cold/warm inputs through the unsplit model.
 * Authenticates checkpoints and, when supplied, compares complete Provider KV evidence.
 * Deployment key-file paths must be absolute.
 * An explicit CUDA device runs a separate backend diagnostic. The default is CPU.
 */
ndnsf::di::NativeJson
validateOnnxReference(const ndnsf::di::NativeJson& requester,
                      const std::optional<std::string>& expectedRuntimeVersion,
                      const std::vector<CompleteKvCapture>& captures = {},
                      std::optional<int> cudaDevice = std::nullopt);

} // namespace spec220::oracle

#endif // NDNSF_SPEC220_ONNX_REFERENCE_ORACLE_HPP
