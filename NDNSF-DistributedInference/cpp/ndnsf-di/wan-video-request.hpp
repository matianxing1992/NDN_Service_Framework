#ifndef NDNSF_DI_WAN_VIDEO_REQUEST_HPP
#define NDNSF_DI_WAN_VIDEO_REQUEST_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModel.hpp"

#include <array>
#include <filesystem>

namespace ndnsf::di::wan {

struct WanPromptTokens
{
  std::vector<std::int64_t> ids;
  std::size_t validTokens = 0;
};

struct WanGenerationOptions
{
  std::array<std::int64_t, 4> latentShape{};
  std::int64_t paddedVideoTokens = 0;
  std::int64_t textWidth = 0;
  std::size_t steps = 0;
  // The Provider owns the whole denoise schedule inside one request; the
  // requester then submits a single denoise call instead of one call per step.
  bool singleRequest = false;
  double shift = 1;
  float guidance = 1;
  std::uint64_t seed = 0;
  std::size_t inlineLimit = 4096;
  std::string generationId;
  std::chrono::steady_clock::time_point deadline;
  RequestOptions childRequest;
  std::int64_t vaeSpatialStride = 8;
  std::uint64_t traceMaxBytes = 1U << 20;
};

/** Submit one complete clip from three verified component models.
 * A Runtime admits one active video at a time. The result payload is the
 * JSON manifest in outputDirectory, published atomically with the frames.
 */
struct VideoRequest
{
  PreparedModel textEncoder;
  PreparedModel denoiser;
  PreparedModel decoder;
  WanPromptTokens positive;
  WanPromptTokens negative;
  WanGenerationOptions options;
  std::filesystem::path outputDirectory;
  std::uint32_t framesPerSecond = 16;
  bool captureFixtureTrace = false;
};

} // namespace ndnsf::di::wan

#endif // NDNSF_DI_WAN_VIDEO_REQUEST_HPP
