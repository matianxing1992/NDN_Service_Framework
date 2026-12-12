#ifndef NDNSF_DI_NATIVE_GGUF_FOLDER_CATALOG_HPP
#define NDNSF_DI_NATIVE_GGUF_FOLDER_CATALOG_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-catalog.hpp"

namespace ndnsf::di {

struct NativeGgufFolder;

/** Derive a whole-model role from the prepared directory, independently of its location. */
deepseek::GgufPipelineCatalogLayout
buildNativeGgufFolderCatalog(const NativeJson& root, NativeModelDescriptor descriptor,
  std::map<std::string, NativeRoleResourceRequirement> resources,
  const NativeAssemblyControl& control, const NativeGgufFolder* storedGguf = nullptr);

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_GGUF_FOLDER_CATALOG_HPP
