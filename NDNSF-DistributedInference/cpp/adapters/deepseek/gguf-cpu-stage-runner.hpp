#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_STAGE_RUNNER_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_STAGE_RUNNER_HPP

namespace ndnsf::di {

class RegistryNativeModelRunnerFactory;

namespace deepseek {

inline constexpr const char* GGUF_CPU_STAGE_BACKEND = "deepseek-v41-gguf-cpu";
inline constexpr const char* GGUF_CPU_STAGE_ABI = "ndnsf-deepseek-v41-gguf-cpu-v1";
inline constexpr const char* GGUF_CPU_LIMITS_METADATA = "ggufCpuLimits";

void
registerGgufCpuStageBackend(RegistryNativeModelRunnerFactory& factory);

} // namespace deepseek
} // namespace ndnsf::di

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_STAGE_RUNNER_HPP
