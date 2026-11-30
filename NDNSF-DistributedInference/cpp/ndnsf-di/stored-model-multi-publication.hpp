#ifndef NDNSF_DI_STORED_MODEL_MULTI_PUBLICATION_HPP
#define NDNSF_DI_STORED_MODEL_MULTI_PUBLICATION_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-manifest.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-repository.hpp"

namespace ndnsf::di {

/** Object identifier of the manifest inside the meta part. */
inline constexpr char STORED_MODEL_MANIFEST_OBJECT_ID[] = "manifest";
/** Catalog identifier used by the meta part publication. The publication's
 *  manifest object id is the same object that carries the manifest payload. */
inline constexpr char STORED_MODEL_MANIFEST_CATALOG_ID[] = "meta-catalog";

/** Result of publishing the meta part of a multi-part stored model. */
struct NativeStoredModelManifestPublication
{
  /** Single-object publication carrying the canonical manifest payload. */
  NativeStoredModelPublication publication;
  NativeStoredModelManifest manifest;
  std::string manifestDigest;
};

/** Publish the meta part (C11). The payload is one sealed object named
 *  `manifest`; the returned handle binds the meta root wire.
 *  Weight parts must already be durable before calling this function.
 */
NativeStoredModelManifestPublication
nativePublishStoredModelManifest(ndn::KeyChain& keyChain, const ndn::Name& producer,
                                 const ndn::Name& repository,
                                 const ndn::Name& publicationPrefix,
                                 const NativeStoredModelManifest& manifest,
                                 const NativeStoredModelPacketIo& io);

/** Read the meta part back through its private handle and decode the manifest.
 *  The meta publication must carry exactly the catalog and manifest objects;
 *  anything else is rejected rather than partially interpreted.
 */
NativeStoredModelManifest
nativeLoadStoredModelManifest(const NativeStoredModelHandle& handle,
                              const NativeStoredModelPacketIo& io);

} // namespace ndnsf::di

#endif // NDNSF_DI_STORED_MODEL_MULTI_PUBLICATION_HPP
