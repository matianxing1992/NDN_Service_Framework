#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_OBJECT_DELIVERY_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_OBJECT_DELIVERY_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/dataflow-types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

/** Canonical schema of every protected training object control payload. */
inline constexpr char TRAINING_OBJECT_SCHEMA_V1[] = "ndnsf-di-training-object-v1";
/** Largest accepted control payload of one training object. */
inline constexpr std::size_t TRAINING_OBJECT_CONTROL_MAX_BYTES = 16U * 1024U;

/** Element slices of one sealed bucket table.
 *
 * The plan seals byte extents that never split a parameter, so every bucket is
 * a whole number of float32 elements and the slices tile the parameter vector.
 */
struct TrainingBucketLayout
{
  /** First element of each bucket, in bucket order. */
  std::vector<std::uint64_t> offsets;
  /** Element count of each bucket, in bucket order. */
  std::vector<std::uint64_t> counts;
  std::uint64_t parameterCount = 0;

  std::size_t
  bucketCount() const noexcept
  {
    return offsets.size();
  }
};

/**
 * Build the element layout of one sealed bucket table.
 *
 * @throws std::invalid_argument when a bucket is empty, is not a whole number
 *         of float32 elements, or the table does not cover the parameters.
 */
TrainingBucketLayout
makeTrainingBucketLayout(const std::vector<std::uint64_t>& bucketBytes,
                         std::uint64_t parameterCount);

/**
 * Instantiate one sealed training edge for one global step and one bucket.
 *
 * The sealed projection carries one endpoint per sealed edge class; the runtime
 * instantiates the current step from it. Only the bucket and the naming port
 * coordinates change, so the object keeps the sealed Producer prefix, the sealed
 * readers, the sealed protection profile and the sealed capability operation.
 * The sealed name is rebuilt from the edge's own facts with the authoritative
 * representation commitment, and the sealed name itself is verified first: an
 * edge whose name does not match its own facts is refused before any object is
 * published or fetched.
 *
 * @throws std::invalid_argument when the sealed edge cannot be instantiated.
 */
DependencyEdge
deriveTrainingObjectEdge(const DependencyEdge& sealed, std::uint64_t step,
                         std::uint64_t bucket);

/** Facts one protected training object carries in its control tensor. */
struct TrainingObjectFacts
{
  /** Sealed training operation, including hierarchical gradient and delta reductions. */
  std::string kind;
  std::string planDigest;
  std::string requestId;
  std::uint64_t attemptEpoch = 0;
  /** Committed version this object was produced from. */
  std::uint64_t parentVersion = 0;
  /** Logical role that produced this object. */
  std::string writer;
  std::uint64_t bucket = 0;
  std::uint64_t bucketCount = 0;
  // GRADIENT, DELTA and their reductions
  std::uint64_t elementOffset = 0;
  std::uint64_t elementCount = 0;
  /** Digest over the writer's complete contribution; identical in every
   *  bucket of one writer, so the counts of a contribution are added once. */
  std::string contributionDigest;
  /** Digest over this bucket's float32 payload bytes. */
  std::string bucketDigest;
  std::uint64_t validSamples = 0;
  double lossSum = 0.0;
  // START
  std::string stateDigest;
  std::uint64_t parameterCount = 0;
  std::vector<std::string> members;
  // CANDIDATE reuses elementOffset, elementCount, bucketDigest, candidateDigest
  // and parameterCount above; it adds the per-contribution identity in sealed
  // role order.
  /** One contribution digest per sealed role, in sealed role order. */
  std::vector<std::string> contributionDigests;
  /** One valid sample count per sealed role, in sealed role order. */
  std::vector<std::uint64_t> contributionSamples;
  // READY, DECISION, APPLIED, ADVANCE, COMPLETE
  std::string candidateDigest;
  std::uint64_t version = 0;
  std::string decision;
  bool final = false;
  std::string advanceDigest;
  std::uint64_t totalValidSamples = 0;
  /** Digest of the Advance object of the previous version. The next Ready
   *  carries it so the coordinator releases that Advance only after every
   *  member confirmed it; empty before the first round. */
  std::string previousAdvanceDigest;
  /** Group and global sums bind each original loss alongside members, digests
   *  and sample counts in sealed order. */
  std::vector<double> contributionLosses;
  /** Hierarchical READY confirms the complete global sum and optimizer state. */
  std::string gradientDigest;
  std::string optimizerDigest;
  /** Actual base version of a DELTA or its READY in bounded lookahead FedAvg. */
  std::optional<std::uint64_t> deltaBaseVersion;
};

/** Canonical control payload of one training object. */
NativeJson
encodeTrainingObjectFacts(const TrainingObjectFacts& facts);

/**
 * Decode one control payload and require exactly the fields of `expectedKind`.
 *
 * @throws std::invalid_argument on an unknown kind, a missing or extra field, a
 *         wrong field type or a non-finite number.
 */
TrainingObjectFacts
decodeTrainingObjectFacts(const NativeJson& control, const std::string& expectedKind);

/**
 * Encode one training object: the canonical control tensor and, when `values`
 * is not empty, one float32 value tensor. An initial START may instead carry
 * a UInt8 snapshot for the members of an explicit restore.
 */
TensorBundle
encodeTrainingObject(const std::string& bundleName, const TrainingObjectFacts& facts,
                     const std::vector<float>& values,
                     const std::shared_ptr<NativeWorkStatistics>& statistics = {},
                     const std::vector<std::uint8_t>& snapshot = {});

/** One admitted training object. The views borrow the admitted bundle, which
 *  the caller keeps alive and unmoved until the values have been consumed. */
struct TrainingObjectAdmission
{
  TrainingObjectFacts facts;
  std::vector<NamedTensorView> tensors;
};

/**
 * Admit one fetched training object for its exact kind.
 *
 * The bundle must carry exactly the control tensor of the kind and, for a value
 * carrying kind (gradient, delta or candidate), exactly one float32 value tensor
 * of the sealed element count.
 *
 * @throws std::invalid_argument on any disagreement.
 */
TrainingObjectAdmission
admitTrainingObject(const TensorBundle& bundle, const std::string& expectedKind,
                    std::uint64_t snapshotBound = 0);

/** Name of the value tensor of one training object bundle. */
std::string
trainingObjectValueTensorName(const std::string& bundleName);

/** Name of the control tensor of one training object bundle. */
std::string
trainingObjectControlTensorName(const std::string& bundleName);

/** Digest over one float32 slice payload, as carried by a bucket object. */
std::string
trainingValueDigest(const std::vector<float>& values);

/** Commit to a contribution or a reduction, with bucket digests in sealed order. */
std::string
trainingContributionDigest(const TrainingObjectFacts& facts,
                           const std::vector<std::string>& buckets);

/**
 * Select the single value tensor of every admitted contribution, in the given
 * order, for the sealed float32 summation. Every value must be finite.
 */
std::vector<std::vector<NamedTensorView>>
trainingValueContributions(const std::vector<TrainingObjectAdmission>& admissions,
                           const std::string& valueName);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_OBJECT_DELIVERY_HPP
