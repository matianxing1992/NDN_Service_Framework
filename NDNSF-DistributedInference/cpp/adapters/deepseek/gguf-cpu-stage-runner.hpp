#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_STAGE_RUNNER_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_STAGE_RUNNER_HPP

namespace ndnsf::di {

class RegistryNativeModelRunnerFactory;

namespace deepseek {

inline constexpr const char* GGUF_CPU_STAGE_BACKEND = "deepseek-v41-gguf-cpu";
inline constexpr const char* GGUF_CPU_STAGE_ABI = "ndnsf-deepseek-v41-gguf-cpu-v1";
inline constexpr const char* GGUF_CUDA_STAGE_BACKEND = "deepseek-v41-gguf-cuda";
inline constexpr const char* GGUF_CUDA_STAGE_ABI = "ndnsf-deepseek-v41-gguf-cuda-experts-v2";
inline constexpr const char* GGUF_CPU_LIMITS_METADATA = "ggufCpuLimits";
inline constexpr const char* GGUF_CUDA_LIMITS_METADATA = "ggufCudaLimits";

void
registerGgufStageBackends(RegistryNativeModelRunnerFactory& factory);

} // namespace deepseek
} // namespace ndnsf::di

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_STAGE_RUNNER_HPP
