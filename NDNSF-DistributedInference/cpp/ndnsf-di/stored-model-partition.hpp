#ifndef NDNSF_DI_STORED_MODEL_PARTITION_HPP
#define NDNSF_DI_STORED_MODEL_PARTITION_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-manifest.hpp"

#include <cstdint>
#include <set>
#include <map>
#include <string>
#include <vector>

namespace ndnsf::di {

/** Byte plan of one multi-publication attempt (C11/T13b).
 *
 * Each part must stay inside the per-part material limit, the parts must cover
 * the model exactly once, and a model whose minimum part count is higher than
 * what the limit allows is rejected before any publication starts.
 */
struct NativeStoredModelPartitionPlan
{
  std::uint64_t totalBytes = 0;
  std::uint64_t maxPartBytes = 0;
  /** Byte size of every part, in publication order. */
  std::vector<std::uint64_t> partBytes;
};

/** Split `totalBytes` into parts of at most `maxPartBytes`.
 *
 * Part sizes are as even as possible with the remainder on the last part, so a
 * resumed publication keeps stable sizes; `minimumParts` documents the
 * geometry requirement (the full official model needs at least six parts). The
 * plan fails closed if even the limit cannot reach the required part count.
 */
NativeStoredModelPartitionPlan
nativePlanStoredModelPartition(std::uint64_t totalBytes, std::uint64_t maxPartBytes,
                               std::uint64_t minimumParts);

/** Object-granular variant: a sealed object is never split across parts.
 *
 * Objects are grouped in publication order into parts of at most `maxPartBytes`;
 * an object larger than the limit, an empty object list or a grouping that needs
 * fewer parts than `minimumParts` fails closed.
 */
struct NativeStoredModelObjectPartitionPlan
{
  std::vector<std::uint64_t> partBytes;
  /** Number of objects in each part, in publication order. */
  std::vector<std::uint64_t> objectsPerPart;
  std::uint64_t totalObjects = 0;
};

/** Bind an object partition to the sealed manifest parts (C11).
 *
 * The publication plan must declare exactly the manifest's parts, in order, and
 * each part's actual object count/bytes must fit the declared budget; a plan
 * that would publish fewer/more parts, split objects differently or exceed a
 * declared material budget fails before any publication starts.
 */
void
nativeValidateStoredModelPartitionAgainstManifest(
  const NativeStoredModelObjectPartitionPlan& plan,
  const NativeStoredModelManifest& manifest);

/** Exact object-identity coverage of an object partition.
 *
 * `objectIdsByPart` is the ordered object-id list of every part and
 * `objectBytes` the sealed plaintext byte size of each object. Every part's
 * declared bytes must equal the sum of its objects, no object may appear twice
 * and the union must cover every sealed object exactly once; a short-fill or a
 * swapped object cannot pass on shape alone.
 */
void
nativeValidateStoredModelPartitionCoverage(
  const NativeStoredModelObjectPartitionPlan& plan,
  const std::vector<std::vector<std::string>>& objectIdsByPart,
  const std::map<std::string, std::uint64_t>& objectBytes,
  /** Optional authoritative object->part ownership; when supplied, an equal-size
   *  object swapped between two parts is rejected even though both byte sums fit. */
  const std::map<std::string, std::string>& expectedPartByObject = {});

/** One object to place in a manifest part by its declared coverage. */
struct NativeStoredModelObjectPlacement
{
  std::string objectId;
  std::uint64_t bytes = 0;
  std::vector<std::string> covers;
};

/** Place objects into the manifest parts that cover them and check the budgets.
 *
 * Each object must match exactly one declared part through one of its coverage
 * entries (an ambiguous or uncovered object fails), every part must be non-empty
 * and its declared object/material budget must not be exceeded, and the result is
 * checked with the exact coverage validator so a swapped/heavy object cannot be
 * published.
 */
std::vector<std::vector<std::string>>
nativePlanStoredModelObjectParts(const NativeStoredModelManifest& manifest,
                                 const std::vector<NativeStoredModelObjectPlacement>& objects);

NativeStoredModelObjectPartitionPlan
nativePlanStoredModelPartitionByObjects(const std::vector<std::uint64_t>& objectBytes,
                                        std::uint64_t maxPartBytes,
                                        std::uint64_t minimumParts);

} // namespace ndnsf::di

#endif // NDNSF_DI_STORED_MODEL_PARTITION_HPP
