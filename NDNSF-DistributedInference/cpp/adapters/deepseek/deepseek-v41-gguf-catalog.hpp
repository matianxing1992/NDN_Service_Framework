#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_CATALOG_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_GGUF_CATALOG_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"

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
