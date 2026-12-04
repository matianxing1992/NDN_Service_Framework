#ifndef NDNSF_DISTRIBUTED_INFERENCE_DETAIL_PIPELINE_ACTIVATION_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_DETAIL_PIPELINE_ACTIVATION_HPP

#include <string_view>

namespace ndnsf::di::detail {

/** Recognize activation transfers in both sealed and projected plans. */
constexpr bool
isPipelineActivationTransfer(std::string_view operation) noexcept
{
  return operation == "ACTIVATION" || operation == "PIPELINE" ||
         operation == "PIPELINE_TRANSFER";
}

} // namespace ndnsf::di::detail

#endif // NDNSF_DISTRIBUTED_INFERENCE_DETAIL_PIPELINE_ACTIVATION_HPP
