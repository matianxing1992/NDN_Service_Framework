#ifndef NDNSF_EXPERIMENTS_SELECTED_EXPERT_HPP
#define NDNSF_EXPERIMENTS_SELECTED_EXPERT_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-expert-stream.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/ServiceUser.hpp"

#include <ndn-cxx/util/random.hpp>
#include <ndn-cxx/util/scope.hpp>
#include <openssl/crypto.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iterator>
#include <set>

namespace ndnsf::di::ep {
using namespace ndn_service_framework;

inline bool
matchesExpertProfile(const RequestMessage& request, const ndn::Buffer& profile)
{
  return request.isInvocationV3() && request.hasDiscoveryPayload() &&
         request.getDiscoveryPayload() == profile;
}

inline bool
matchesExpertProfile(const RequestAckMessage& ack, const ndn::Buffer& profile)
{
  return ack.getStatus() && ack.hasPayload() && ack.getAckMetaData() == profile;
}

class SparseExpertProjectionSelection final : public ParticipantSelectionPolicy
{
public:
  SparseExpertProjectionSelection(std::map<std::string, ndn::Name> roleProviders,
                                  GroupCapabilityV1 capability, std::size_t ackCount = 3)
    : SparseExpertProjectionSelection(std::move(roleProviders),
                                      std::vector{std::move(capability)}, ackCount)
  {
  }

  SparseExpertProjectionSelection(std::map<std::string, ndn::Name> roleProviders,
                                  std::vector<GroupCapabilityV1> capabilities,
                                  std::size_t ackCount)
    : m_roleProviders(std::move(roleProviders))
    , m_capabilities(std::move(capabilities))
    , m_ackCount(ackCount)
  {
  }

  std::vector<SelectedParticipant>
  select(const std::vector<AckCandidate>& candidates,
         const std::vector<CollaborationRoleSpec>& roles) const override
  {
    if (candidates.size() != m_ackCount || roles.size() < 2 ||
        roles.size() != m_roleProviders.size())
      return {};
    std::set<std::string> positiveProviders;
    for (const auto& candidate : candidates) {
      if (candidate.ack.getStatus())
        positiveProviders.insert(candidate.providerName.toUri());
    }
    if (positiveProviders.size() != m_ackCount)
      return {};

    std::vector<SelectedParticipant> selected;
    selected.reserve(roles.size());
    std::set<std::string> usedProviders;
    for (const auto& role : roles) {
      const auto provider = m_roleProviders.find(role.role);
      if (provider == m_roleProviders.end())
        return {};
      const auto candidate = std::find_if(
        candidates.begin(), candidates.end(),
        [&role, &provider] (const AckCandidate& value) {
          return value.providerName == provider->second &&
                 value.serviceName == role.service && value.ack.getStatus();
        });
      if (candidate == candidates.end())
        return {};
      if (!usedProviders.insert(candidate->providerName.toUri()).second)
        return {};
      try {
        const auto uri = candidate->providerName.toUri();
        std::vector<GroupCapabilityV1> projections;
        for (const auto& capability : m_capabilities) {
          if (std::any_of(capability.orderedMembers.begin(), capability.orderedMembers.end(),
                          [&uri](const auto& member) { return member.provider == uri; })) {
            projections.push_back(capability.projectForProvider(uri));
          }
        }
        const auto encoded = NativeExpertStream::encodeSelection(projections);
        selected.push_back(SelectedParticipant{
          role.role, role.service, candidate->providerName,
          role.requiredArtifact, false, 0,
          ndn::Buffer(encoded.begin(), encoded.end()), *candidate, {}});
      }
      catch (const std::exception&) {
        return {};
      }
    }
    return selected;
  }

private:
  std::map<std::string, ndn::Name> m_roleProviders;
  std::vector<GroupCapabilityV1> m_capabilities;
  std::size_t m_ackCount;
};

struct SelectedExpertBackend
{
  deepseek::GgufPipelineMaterials::StrataExecution launch;
  std::vector<std::string> environment;
  std::size_t hotSlots = 4;
  std::size_t blocks = 2;
};

inline std::string
readExpertFile(const std::string& path)
{
  std::ifstream file(path, std::ios::ate | std::ios::binary);
  if (!file || file.tellg() <= 0 || file.tellg() > 1024 * 1024)
    throw std::invalid_argument("unreadable or oversized EP configuration");
  std::string value(static_cast<std::size_t>(file.tellg()), '\0');
  if (!file.seekg(0).read(value.data(), value.size()))
    throw std::runtime_error("truncated EP configuration");
  return value;
}

inline void
readExpertReference(const NativeJson& settings, std::vector<std::int64_t>& prompt,
                    std::vector<std::int64_t>& expected)
{
  const auto wire = readExpertFile(settings.at("reference").get<std::string>());
  if (nativePlanningDigest(wire) != "sha256:" + settings.at("referenceSha256").get<std::string>())
    throw std::invalid_argument("EP reference digest mismatch");
  const auto reference = nativeParseJson(wire, 8);
  prompt = reference.at("promptTokenIds").get<std::vector<std::int64_t>>();
  expected = reference.at("tokenIds").get<std::vector<std::int64_t>>();
  const auto maxNew = reference.at("maxNewTokens").get<std::uint32_t>();
  if (prompt.empty() || prompt.size() > 4096 || expected.empty() ||
      expected.size() != maxNew || expected.size() > 512)
    throw std::invalid_argument("EP reference geometry");
}

inline SelectedExpertBackend
gpuExpertBackend(const NativeJson& settings, std::size_t promptSize, std::size_t maxNew)
{
  if (!promptSize || promptSize > 4096 || !maxNew || maxNew > 512)
    throw std::invalid_argument("EP launch geometry");
  SelectedExpertBackend backend;
  auto& launch = backend.launch;
  launch.maxNewTokens = maxNew;
  launch.arguments = settings.at("arguments").get<std::vector<std::string>>();
  const auto& args = launch.arguments;
  if (deepseek::requireStrataOption(args, "--gpu") != "0" ||
      settings.at("environment").contains("CUDA_VISIBLE_DEVICES"))
    throw std::invalid_argument("EP profile requires a single unmasked --gpu 0");
  // The role adapter rewrites the cache arguments for each GPU. Carry the
  // admitted budget through that rewrite and the context through READY.
  const auto positiveOption = [&](const std::string& option) {
    const auto& text = deepseek::requireStrataOption(args, option);
    const auto* end = text.data() + text.size();
    int value = 0;
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value <= 0)
      throw std::invalid_argument("EP profile requires a positive integer for " + option);
    return value;
  };
  backend.hotSlots = positiveOption("--expert-cache");
  launch.contextTokens = positiveOption("--max-context");
  if (promptSize + maxNew > launch.contextTokens)
    throw std::invalid_argument("EP workload exceeds profile context");
  launch.arguments.insert(launch.arguments.end(), {"--ple-io", "direct"});
  launch.vocabularySize = 248320;
  launch.totalLayers = 40;
  for (const auto& [name, field] : settings.at("environment").items())
    backend.environment.push_back(name + "=" + field.get<std::string>());
  backend.blocks = launch.totalLayers * ((promptSize + 30) / 32 + launch.maxNewTokens);
  return backend;
}

inline NativeExpertStream::StrataBackend
prepareSelectedExpertBackend(SelectedExpertBackend local, bool router)
{
  auto& args = local.launch.arguments;
  const auto gpu = std::find(args.begin(), args.end(), "--gpu");
  if (gpu != args.end() && std::next(gpu) != args.end())
    *std::next(gpu) = router ? "0" : "1";
  return {std::move(local.launch), local.hotSlots, std::move(local.environment)};
}

inline std::vector<std::int64_t>
runSelectedExpertBackend(NativeExpertStream& stream, SelectedExpertBackend local,
                         const std::vector<std::int64_t>& prompt)
{
  auto backend = prepareSelectedExpertBackend(std::move(local), !prompt.empty());
  return stream.runStrata(backend, prompt);
}

// A 4096-token prompt exceeds the inline assignment limit. The ordinary
// protected request carries one ciphertext. A second key wrap is only
// issued for an explicitly selected dual-trunk placement.
inline ndn::Buffer
sealExpertPrompt(const std::vector<std::int64_t>& prompt, ndn::span<const uint8_t> publicKey,
                 const ndn::Buffer& aad, ndn::span<const uint8_t> peerKey = {})
{
  const auto input = nativeCanonicalJson(NativeJson(prompt));
  ndn::Buffer key(HybridMessageCrypto::MESSAGE_KEY_SIZE);
  ndn::random::generateSecureBytes(key);
  const auto erase = ndn::make_scope_exit([&] { OPENSSL_cleanse(key.data(), key.size()); });
  const auto sealed = hybridAesGcmEncrypt(key,
    {reinterpret_cast<const std::uint8_t*>(input.data()), input.size()}, aad);
  const auto wrapped = wrapSelectionGatedInputKey(key, publicKey);
  NativeJson envelope{
    {"key", selectionGatedHex(wrapped)}, {"nonce", selectionGatedHex(sealed.nonce)},
    {"body", selectionGatedHex(sealed.ciphertext)}, {"tag", selectionGatedHex(sealed.tag)}};
  if (!peerKey.empty())
    envelope["peerKey"] = selectionGatedHex(wrapSelectionGatedInputKey(key, peerKey));
  const auto wire = nativeCanonicalJson(envelope);
  return ndn::Buffer(wire.begin(), wire.end());
}

inline std::vector<std::int64_t>
openExpertPrompt(const ndn::Buffer& payload, const ndn::Name& certificate,
                 const ndn::KeyChain& keys, const ndn::Buffer& aad,
                 bool peer = false)
{
  if (payload.size() > 128 * 1024)
    throw std::invalid_argument("EP envelope exceeds budget");
  const auto encrypted = nativeParseJson(std::string(payload.begin(), payload.end()), 2);
  const auto unwrap = [&] (const char* name) {
    return selectionGatedUnhex(encrypted.at(name).get<std::string>());
  };
  ndn::Buffer input;
  auto key = unwrapSelectionGatedInputKey(unwrap(peer ? "peerKey" : "key"), certificate, keys);
  const auto erase = ndn::make_scope_exit([&] { OPENSSL_cleanse(key.data(), key.size()); });
  if (!hybridAesGcmDecrypt(key, unwrap("nonce"), unwrap("body"), unwrap("tag"), aad, input))
    throw std::runtime_error("EP prompt authentication");
  return nativeParseJson(std::string(input.begin(), input.end()), 2)
    .get<std::vector<std::int64_t>>();
}

} // namespace ndnsf::di::ep

#endif
