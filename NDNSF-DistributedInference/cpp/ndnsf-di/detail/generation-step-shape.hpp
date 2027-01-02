#ifndef NDNSF_DI_DETAIL_GENERATION_STEP_SHAPE_HPP
#define NDNSF_DI_DETAIL_GENERATION_STEP_SHAPE_HPP

#include <cstdint>
#include <string_view>

namespace ndnsf::di::detail {

/** Resolve only current-token axes. Zero leaves the extent unproven. */
inline std::int64_t
generationStepExtent(std::string_view name, std::uint64_t tokens, bool singleBatch)
{
  if (singleBatch && (name == "batch" || name == "batch_size"))
    return 1;
  if ((name == "sequence" || name == "sequence_length") && tokens <= INT64_MAX)
    return static_cast<std::int64_t>(tokens);
  return 0;
}

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_GENERATION_STEP_SHAPE_HPP
