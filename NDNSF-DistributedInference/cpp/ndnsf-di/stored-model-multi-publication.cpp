#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-multi-publication.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-capability.hpp"

#include <optional>
#include <string>
#include <utility>

namespace ndnsf::di {
namespace {

constexpr std::size_t MAX_MANIFEST_OBJECT_BYTES = 4 * 1024 * 1024;

void
fail(const std::string& code, const std::string& detail)
{
  throw StoredModelManifestError(code + ": " + detail);
}

} // namespace

NativeStoredModelManifestPublication
nativePublishStoredModelManifest(ndn::KeyChain& keyChain, const ndn::Name& producer,
                                 const ndn::Name& repository,
                                 const ndn::Name& publicationPrefix,
                                 const NativeStoredModelManifest& manifest,
                                 const NativeStoredModelPacketIo& io)
{
  const auto wire = nativeEncodeStoredModelManifest(manifest);
  if (wire.size() > MAX_MANIFEST_OBJECT_BYTES)
    fail("DI_STORED_MANIFEST_OVERSIZED", "manifest object exceeds the byte limit");

  const std::string catalogPayload =
    nativeCanonicalJson(NativeJson{{"schema", "ndnsf-di-meta-catalog-v1"}});
  std::size_t emitted = 0;
  const auto nextObject = [&] () -> std::optional<NativeStoredModelInput> {
    if (emitted == 0) {
      ++emitted;
      NativeStoredModelInput input;
      input.id = STORED_MODEL_MANIFEST_CATALOG_ID;
      input.plaintext.assign(catalogPayload.begin(), catalogPayload.end());
      return input;
    }
    if (emitted == 1) {
      ++emitted;
      NativeStoredModelInput input;
      input.id = STORED_MODEL_MANIFEST_OBJECT_ID;
      input.plaintext.assign(wire.begin(), wire.end());
      return input;
    }
    return std::nullopt;
  };

  NativeStoredModelManifestPublication result;
  result.manifest = manifest;
  result.manifestDigest = nativeStoredModelManifestDigest(manifest);
  result.publication = nativePublishStoredModel(
    keyChain, producer, repository, publicationPrefix, manifest.modelDigest,
    STORED_MODEL_MANIFEST_CATALOG_ID, STORED_MODEL_MANIFEST_OBJECT_ID, nextObject, io);
  if (result.publication.objectCount != 2)
    fail("DI_STORED_MANIFEST_PART_SHAPE", "meta part must carry catalog and manifest objects");
  if (emitted != 2)
    fail("DI_STORED_MANIFEST_PART_SHAPE", "meta part publication did not consume the manifest");
  return result;
}

NativeStoredModelManifest
nativeLoadStoredModelManifest(const NativeStoredModelHandle& handle,
                              const NativeStoredModelPacketIo& io)
{
  const auto catalog = nativeLoadStoredModelCatalog(handle, io);
  const auto& objects = catalog.objects();
  const auto found = objects.find(STORED_MODEL_MANIFEST_OBJECT_ID);
  if (found == objects.end())
    fail("DI_STORED_MANIFEST_OBJECT_MISSING", "meta part has no manifest object");
  if (objects.size() != 2 ||
      objects.count(STORED_MODEL_MANIFEST_CATALOG_ID) != 1 ||
      objects.count(STORED_MODEL_MANIFEST_OBJECT_ID) != 1)
    fail("DI_STORED_MANIFEST_PART_SHAPE",
         "meta part must carry exactly the catalog and manifest objects");

  if (found->second.object.plaintextBytes > MAX_MANIFEST_OBJECT_BYTES)
    fail("DI_STORED_MANIFEST_OVERSIZED", "manifest object exceeds the byte limit");
  const auto plaintext =
    nativeReadStoredModelObject(handle, catalog, STORED_MODEL_MANIFEST_OBJECT_ID, io);
  const std::string wire(plaintext.begin(), plaintext.end());
  return nativeDecodeStoredModelManifest(wire, MAX_MANIFEST_OBJECT_BYTES);
}

} // namespace ndnsf::di
