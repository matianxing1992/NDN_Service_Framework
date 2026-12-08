#ifndef NDNSF_DI_ONNX_RUNTIME_GRAPH_METADATA_HPP
#define NDNSF_DI_ONNX_RUNTIME_GRAPH_METADATA_HPP

#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace ndnsf::di::detail {

/** Immutable reference to one external ONNX initializer in a model file. */
struct ExternalInitializerMetadata
{
  std::string name;
  std::string location;
  std::uint64_t offset = 0;
  std::uint64_t length = 0;
  std::int32_t dataType = 0;
  std::vector<std::int64_t> dims;
};

/** Adapter-owned facts derived from the actual ONNX graph, never caller labels.
 * An empty host inventory preserves the original strict CUDA admission path.
 */
struct OnnxRuntimeGraphMetadata
{
  std::map<std::string, std::string> hostMetadataNodes;
  std::map<std::string, std::string> hostExchangeNodes;
  std::map<std::string, std::string> modelNodes;
  std::map<std::string, std::string> optionalModelNodes;
  std::map<std::string, std::string> modelNodeAliases;
  /** Exact GQA v1 scalar graph inputs; seed only local one-token warmup. */
  std::set<std::string> attentionWarmupLengthInputs;
  /** External initializers eligible for zero-copy read-only device sharing. */
  std::vector<ExternalInitializerMetadata> externalInitializers;
  /** A standard Conv binds a static FP32 [O,I,1,3,3] kernel. */
  bool hasFp32SpatialVideoConvolution = false;
  std::array<std::uint64_t, 7> sourceFileStamp{};
};

/** Inspect a flat, uniquely named graph without materializing weight payloads.
 * Unsupported projections return an empty inventory and cannot relax admission.
 * Exchange steps come from the verified, locally compiled interval.
 */
OnnxRuntimeGraphMetadata
inspectOnnxRuntimeGraphMetadata(const std::string& modelPath, bool collectHostMetadata = true,
                                const std::vector<std::string>& exchangeSteps = {});

/** Reject replacement between graph inspection and ORT session creation. */
void
verifyOnnxRuntimeGraphMetadataSource(const std::string& modelPath,
                                    const OnnxRuntimeGraphMetadata& metadata);

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_ONNX_RUNTIME_GRAPH_METADATA_HPP
