#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_QSA_PROJECT_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_QSA_PROJECT_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

struct QsaProjected
{
  std::vector<float> query;
  std::vector<float> key;
};

/** Project, normalize and rope the QSA indexer query/shared key. */
QsaProjected
qwen4QsaProject(const std::vector<float>& hidden, std::int64_t hiddenSize,
                const std::vector<float>& qkWeight, const std::vector<float>& qNorm,
                const std::vector<float>& kNorm, std::int64_t queryHeads,
                std::int64_t kvHeads, std::int64_t headDim,
                const std::vector<float>& cos, const std::vector<float>& sin);

} // namespace ndnsf::di::qwen4

#endif
