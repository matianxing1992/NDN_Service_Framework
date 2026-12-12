#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeStandaloneTokenizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"

#include "native-material-fragment-cache.hpp"

#include <memory>
#include <stdexcept>

namespace ndnsf::di {
namespace {

NativeGenerationTextDecoders
makeDecoders(std::shared_ptr<qwen::NativeTokenizer> tokenizer)
{
  NativeGenerationTextDecoders result;
  result.full = [tokenizer](const std::vector<std::int64_t>& ids) {
    return tokenizer->decode(ids, true);
  };
  result.stable = [tokenizer](const std::vector<std::int64_t>& ids, bool final) {
    return tokenizer->decodeStable(ids, true, final);
  };
  return result;
}

} // namespace

std::function<std::string(const std::vector<std::int64_t>&)>
makeNativeStandaloneTokenizerDecoder(
  NativeStandaloneTokenizerOptions options,
  std::string expectedDigest)
{
  return makeNativeStandaloneTokenizerDecoders(
           std::move(options), std::move(expectedDigest)).full;
}

NativeGenerationTextDecoders
makeNativeStandaloneTokenizerDecoders(
  NativeStandaloneTokenizerOptions options,
  std::string expectedDigest)
{
  if (options.tokenizerPath.empty() || expectedDigest.empty()) {
    throw std::invalid_argument("standalone tokenizer path/digest is required");
  }
  return makeDecoders(std::make_shared<qwen::NativeTokenizer>(
    options.tokenizerPath, expectedDigest));
}

NativeGenerationTextDecoders
makeNativeCachedTokenizerDecoders(const std::string& directory, const std::string& expected)
{
  NativeMaterialFragmentCache objects(std::filesystem::path(directory) / "objects");
  const auto payload = objects.readAny(expected, NATIVE_TOKENIZER_MAX_BYTES);
  if (!payload)
    throw std::invalid_argument("DI_FILESYSTEM_TOKENIZER_UNAVAILABLE");
  return makeDecoders(std::make_shared<qwen::NativeTokenizer>(*payload, expected));
}

NativeGenerationTextDecoders
makeNativeStoredTokenizerDecoders(
  ndn_service_framework::ServiceProvider::CollaborationContext& context,
  const NativeSelectionProjectionV3& projection)
{
  const auto& lease = projection.storedModelObjectKeyLease;
  if (!lease || projection.canonicalArtifactName.empty())
    throw std::invalid_argument("DI_STORED_TOKENIZER_REFERENCE_REQUIRED");

  const ndn::Name rootName(projection.canonicalArtifactName);
  constexpr std::size_t ROOT_MAX_BYTES = 4096;
  if (!lease->contains(rootName) || lease->object(rootName).plaintextBytes > ROOT_MAX_BYTES ||
      lease->object(rootName).plaintextDigest != projection.assemblyContract().modelManifestDigest)
    throw std::invalid_argument("DI_STORED_TOKENIZER_ROOT_MISMATCH");
  const auto deadline = context.assignment().workDeadline;
  const auto root = nativeFetchAndOpenStoredModelObjectCurrent(context, *lease, rootName, deadline);
  if (!root || root->empty())
    throw std::runtime_error("DI_STORED_TOKENIZER_ROOT_UNAVAILABLE");
  const auto manifest = nativeParseJson(std::string(root->begin(), root->end()));
  if (manifest.at("schema") != "ndnsf-di-canonical-model-manifest-v1" ||
      manifest.at("state") != "ACTIVE")
    throw std::invalid_argument("DI_STORED_TOKENIZER_ROOT_MISMATCH");

  const auto& metadata = manifest.at("metadata");
  const auto& expected = projection.generationContract.tokenizerDigest;
  const auto name = metadata.value("tokenizerDataName", std::string{});
  if (name.empty() || expected.empty() || metadata.value("tokenizerDigest", std::string{}) != expected)
    throw std::invalid_argument("DI_STORED_TOKENIZER_REFERENCE_MISMATCH");
  const ndn::Name dataName(name);
  if (!lease->contains(dataName) || !lease->publication().producer.isPrefixOf(dataName))
    throw std::invalid_argument("DI_STORED_TOKENIZER_PRODUCER_MISMATCH");
  const auto& object = lease->object(dataName);
  if (object.plaintextBytes == 0 || object.plaintextBytes > NATIVE_TOKENIZER_MAX_BYTES ||
      metadata.at("tokenizerBytes") != object.plaintextBytes || object.plaintextDigest != expected)
    throw std::invalid_argument("DI_STORED_TOKENIZER_REFERENCE_MISMATCH");
  auto payload = nativeFetchAndOpenStoredModelObjectCurrent(context, *lease, dataName, deadline);
  if (!payload)
    throw std::runtime_error("DI_STORED_TOKENIZER_UNAVAILABLE");
  return makeDecoders(std::make_shared<qwen::NativeTokenizer>(*payload, expected));
}

} // namespace ndnsf::di
