#ifndef NDNSF_DI_LLAMA_SERVER_RUNNER_HPP
#define NDNSF_DI_LLAMA_SERVER_RUNNER_HPP

#include "llama-cache-hint.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ndnsf::di {

class NativeModelRunner;
class LlamaChatResponseCache;
struct NativeModelRunnerSpec;

/** Create one bounded response cache owned by the configured Provider. */
std::shared_ptr<LlamaChatResponseCache>
makeLlamaChatResponseCache(std::size_t capacityBytes,
                           const std::vector<std::vector<std::string>>& equivalentPrompts);

bool
hasLlamaChatCacheHint(const LlamaChatResponseCache& cache, const NativeJson& scope,
                      std::string_view fingerprint);

/** Start the admitted local backend and check its owned endpoint before serving input. */
void
prepareLlamaServerSidecar(NativeModelRunnerSpec& spec, const std::function<void()>& requireActive,
                         std::shared_ptr<LlamaChatResponseCache> cache = {},
                         std::string cacheScope = {}, NativeJson hintScope = {});

/** Create a finite chat runner for the local HTTP sidecar assigned to this Provider. */
std::shared_ptr<NativeModelRunner>
makeLlamaServerRunner(const NativeModelRunnerSpec& spec);

} // namespace ndnsf::di

#endif // NDNSF_DI_LLAMA_SERVER_RUNNER_HPP
