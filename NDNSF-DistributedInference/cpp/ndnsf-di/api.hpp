#ifndef NDNSF_DI_API_HPP
#define NDNSF_DI_API_HPP

// Stable application entry point. User owns request initiation; PreparedModel
// is the immutable verified model handle passed to User operations.
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Runtime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModel.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Conversation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/wan-video-request.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestOptions.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-optimizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"

// Keep this umbrella dependency-light: the public PreparedModel view imports
// only value types and does not expose the native planner or Python binding.
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

class Runtime;
class User;
class PreparedModel;
class Input;
class RequestHandle;
class Result;
class Conversation;
class DiError;
class TrainingProgram;
struct RuntimeConfig;
struct UserConfig;
struct PrepareOptions;
struct RequestOptions;

inline constexpr std::uint32_t kPreparedModelRuntimeApiVersion = 2;

/** One training request submitted through the maintained requester path.
 *
 * The caller supplies only the computation description and the native request
 * options. Every material identity (program, layout, initializer, frozen base,
 * source and graph digests), the resource geometry and the parameter table come
 * from the prepared training package, never from this structure. */
struct TrainingRequest
{
  /** Model returned by User::prepareTraining. */
  PreparedModel model;
  /** Bounded computation description; validated before anything is sent. */
  TrainingSpec spec;
  /** Native request options. Generation, conversation and stream options are
   * rejected, and remote cancellation is always enabled for training. */
  NativeRequestOptions options;
  /** Optional operator placement strategy, for example a fixed role-to-Provider
   * map registered through RuntimeConfig::fixedPlacementStrategy. Empty keeps
   * the prepared package's default placement. */
  std::shared_ptr<const PlacementStrategy> placement;
};

/** One trained parameter of a committed training result. */
struct TrainingResultParameter
{
  std::string name;
  std::string dtype = "float32";
  std::vector<std::int64_t> shape;
  std::vector<float> values;
};

/** One committed training result, validated against its sealed plan. */
struct TrainingResult
{
  /** Canonical result wire schema. */
  static constexpr char SCHEMA[] = "ndnsf-di-training-result-v1";

  std::string requestId;
  std::string planDigest;
  std::string programDigest;
  std::string layoutDigest;
  std::string initializerDigest;
  std::string frozenBaseDigest;
  /** Committed global step (DP) or round (FedAvg), 1-based. */
  std::uint64_t finalVersion = 0;
  /** Replica count of the sealed plan. */
  std::uint64_t memberCount = 0;
  /** Trained parameters in training layout order. */
  std::vector<TrainingResultParameter> parameters;
  /** Digest verified against the received parameter table. */
  std::string parameterDigest;
  /** Protected reference returned by a successful coordinator save. */
  std::optional<TrainingRestoreReferenceV1> checkpoint;
  /** AdamW first and second moments and update count, as a single digest. */
  std::string optimizerDigest;
  /** Initial committed version of an explicit restore. Zero for fresh training. */
  std::uint64_t restoredVersion = 0;

  /** Combine the trained named parameters with inline named feature samples
   * into an ordinary inference Input for `predictionModel`. */
  Input predictionInput(const PreparedModel& predictionModel, const Input& features) const;

  /** Read one encoded result from `path` and re-validate it against `program`.
   * `expectedDigest` must be the digest of the encoded result bytes kept
   * independently by the caller; a digest reported inside the file is never
   * used as the expectation. */
  static TrainingResult load(const std::filesystem::path& path, const TrainingProgram& program,
                             const std::string& expectedDigest);
};

} // namespace ndnsf::di

#endif // NDNSF_DI_API_HPP
