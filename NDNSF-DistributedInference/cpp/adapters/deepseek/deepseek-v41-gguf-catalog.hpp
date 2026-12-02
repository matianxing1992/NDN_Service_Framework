#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_CATALOG_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_CATALOG_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"

#include <string_view>
#include <utility>

namespace ndnsf::di {

struct NativeAssemblyControl;

namespace deepseek {

/** Prepared text pipeline derived from one deployment-pinned GGUF inventory. */
struct GgufPipelineCatalogLayout
{
  NativeInspectedModel model;
  NativeSplitCandidate candidate;
  std::vector<NativeSelectionRoleV3> roles;
  std::string recipeDigest;
  DeepSeekV41GenerationFacts generation;
};

inline constexpr std::string_view GGUF_STATE_HANDLE_PREFIX = "ndnsf-resident-state-v1:";
inline constexpr std::int64_t GGUF_STATE_HANDLE_BYTES = GGUF_STATE_HANDLE_PREFIX.size() + 64;

/** The predecessor and successor are opaque Provider-local state references. */
std::pair<NativeTensorContract, NativeTensorContract>
ggufPipelineStatePorts(std::uint64_t layerBegin);

/** Identity of the versioned text graph derived from the pinned inventory. */
std::string
nativeGgufPipelineGraphDigest(const std::string& materialIndexDigest);

/** Check the metadata and role inventory and seal the configured closed stage ranges. */
GgufPipelineCatalogLayout
nativeBuildGgufPipelineCatalogLayout(const NativeJson& root, NativeModelDescriptor descriptor,
  std::map<std::string, NativeRoleResourceRequirement> resources,
  const NativeAssemblyControl& control);

} // namespace deepseek
} // namespace ndnsf::di

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_CATALOG_HPP
