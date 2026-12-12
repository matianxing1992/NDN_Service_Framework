#ifndef NDNSF_DI_PREPARED_MODEL_TYPES_HPP
#define NDNSF_DI_PREPARED_MODEL_TYPES_HPP

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

// A full result with optional application events on the authenticated Core stream.
inline constexpr char FULL_WITH_PROGRESS[] = "FULL_WITH_PROGRESS";

enum class RequestPhase
{
  QUEUED, PREPARING_INPUT, DISCOVERING, PLANNING, AWAITING_EXECUTION, EXECUTING, FINALIZING,
  SUCCEEDED, FAILED, CANCELLED,
};

/** Snapshot of one application request. Generation counts describe admitted work. */
struct RequestProgress
{
  RequestPhase phase = RequestPhase::QUEUED;
  std::optional<std::uint64_t> completed;
  std::optional<std::uint64_t> total;
  std::string failureCode;
  std::string failureBoundary;
};

/** Model artifact input; model semantics are derived from its actual ONNX graph. */
struct OnnxModelInput
{
  std::filesystem::path modelFile;
};

/** Read-only capabilities derived from the verified adapter and task. */
struct ModelCapabilities
{
  std::string inputSchemaJson;
  std::string outputSchemaJson;
  std::vector<std::string> inputKinds;
  std::vector<std::string> outputModes;
  bool streaming = false;
  bool conversations = false;
};

/** Stable identity view of a verified package. */
struct ModelManifest
{
  std::string modelName;
  std::string modelRevision;
  std::string modelDigest;
  std::string taskName;
  std::string canonicalGraphDigest;
  std::string planningGraphDigest;
  std::string catalogConfigurationDigest;
  std::string taskContractDigest;
  std::string preparationKeyDigest;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_PREPARED_MODEL_TYPES_HPP
