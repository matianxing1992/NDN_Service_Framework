#ifndef NDNSF_DISTRIBUTED_INFERENCE_NATIVE_STANDALONE_TOKENIZER_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_NATIVE_STANDALONE_TOKENIZER_HPP

#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeTokenizer.hpp"
#include "ndn-service-framework/ServiceProvider.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ndnsf::di {

struct NativeSelectionProjectionV3;

struct NativeStandaloneTokenizerOptions
{
  std::string tokenizerPath;
};

struct NativeGenerationTextDecoders
{
  std::function<std::string(const std::vector<std::int64_t>&)> full;
  std::function<std::string(const std::vector<std::int64_t>&, bool)> stable;
};

/**
 * Create paired digest-bound callbacks for the native terminal role.  Both
 * callbacks share one read-only Rust tokenizer owner; no process, interpreter,
 * or per-token helper is created.
 */
std::function<std::string(const std::vector<std::int64_t>&)>
makeNativeStandaloneTokenizerDecoder(
  NativeStandaloneTokenizerOptions options,
  std::string expectedDigest);

NativeGenerationTextDecoders
makeNativeStandaloneTokenizerDecoders(
  NativeStandaloneTokenizerOptions options,
  std::string expectedDigest);

/** Read a digest-bound tokenizer from an admitted local source cache. */
NativeGenerationTextDecoders
makeNativeCachedTokenizerDecoders(const std::string& directory, const std::string& expected);

/** Decode a tokenizer admitted by the current stored model assignment. */
NativeGenerationTextDecoders
makeNativeStoredTokenizerDecoders(
  ndn_service_framework::ServiceProvider::CollaborationContext& context,
  const NativeSelectionProjectionV3& projection);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_NATIVE_STANDALONE_TOKENIZER_HPP
