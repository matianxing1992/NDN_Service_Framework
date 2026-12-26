#ifndef NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_PLAN_FIXTURE_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_PLAN_FIXTURE_HPP

// Shared read-only fixture for the Spec 294 training plan/admission units. It
// owns only test key material, canonical offer wires, ACK candidates and the
// deterministic training request binding; it never grants admission authority.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeObservedOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program-material.hpp"
#include "ndn-service-framework/ServiceUser.hpp"

#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/key-params.hpp>

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace ndnsf::di::training_fixture {

namespace {

using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;

/** Deterministic Ed25519 seed shared by the offer key and its signatures. */
inline std::array<unsigned char, 32>
trainingOfferSeed()
{
  std::array<unsigned char, 32> seed{};
  for (std::size_t index = 0; index < seed.size(); ++index)
    seed[index] = static_cast<unsigned char>(index);
  return seed;
}

inline PkeyPtr
trainingOfferPrivateKey()
{
  const auto seed = trainingOfferSeed();
  return PkeyPtr(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(),
                                              seed.size()), EVP_PKEY_free);
}

/** Base64 Ed25519 signature over the exact digest bytes, as admission expects. */
inline std::string
trainingOfferSignature(const std::string& digest)
{
  auto key = trainingOfferPrivateKey();
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),
                                                                  EVP_MD_CTX_free);
  std::array<unsigned char, 64> signature{};
  std::size_t length = signature.size();
  std::array<unsigned char, 89> encoded{};
  if (!key || !context ||
      EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr, key.get()) != 1 ||
      EVP_DigestSign(context.get(), signature.data(), &length,
        reinterpret_cast<const unsigned char*>(digest.data()), digest.size()) != 1 ||
      length != signature.size() ||
      EVP_EncodeBlock(encoded.data(), signature.data(), static_cast<int>(length)) != 88)
    throw std::runtime_error("could not sign the training offer fixture digest");
  return std::string(reinterpret_cast<const char*>(encoded.data()), 88);
}

/** Lowercase canonical hex of an encoded certificate wire. */
inline std::string
canonicalHex(const ndn::Block& block)
{
  static const char* const digits = "0123456789abcdef";
  std::string result;
  result.reserve(block.size() * 2);
  for (std::size_t index = 0; index < block.size(); ++index) {
    const auto byte = block.data()[index];
    result.push_back(digits[byte >> 4]);
    result.push_back(digits[byte & 0x0f]);
  }
  return result;
}

/** Distinct in-memory PIB owner so every sealer owns its own identity. */
inline std::string
trainingSealerPibName()
{
  static std::atomic<unsigned> sequence{0};
  return "pib-memory:spec294-training-sealer-" + std::to_string(++sequence);
}

} // namespace

/** Deterministic Ed25519 offer signer identity and its PEM public key. */
struct TrainingOfferKey
{
  std::string keyId;
  std::string publicPem;
};

inline TrainingOfferKey
trainingOfferKey()
{
  auto key = trainingOfferPrivateKey();
  std::array<unsigned char, 32> raw{};
  std::size_t length = raw.size();
  if (!key || EVP_PKEY_get_raw_public_key(key.get(), raw.data(), &length) != 1 ||
      length != raw.size())
    throw std::runtime_error("training offer fixture key has no raw Ed25519 public key");
  BioPtr bio(BIO_new(BIO_s_mem()), BIO_free);
  char* data = nullptr;
  if (!bio || PEM_write_bio_PUBKEY(bio.get(), key.get()) != 1)
    throw std::runtime_error("could not encode the training offer fixture public key");
  const auto size = BIO_get_mem_data(bio.get(), &data);
  TrainingOfferKey result;
  result.keyId = nativePlanningDigest(std::string(reinterpret_cast<const char*>(raw.data()),
                                                  raw.size()));
  result.publicPem.assign(data, static_cast<std::size_t>(size));
  return result;
}

/** Every field of one signed DI_PLACEMENT_V3 training offer wire. */
struct TrainingOfferOptions
{
  std::string provider;
  std::string service = "/Inference";
  std::string requestId = "/request";
  std::uint64_t attempt = 1;
  std::string modelDigest;
  std::string graphDigest;
  std::uint64_t capturedAtMs = 100;
  std::uint64_t expiresAtMs = 900;
  std::string bootEpoch = "boot-1";
  std::vector<std::string> backends{"onnxruntime-cpu"};
  std::vector<std::string> devices{};
  std::vector<std::string> capabilities{};
  std::vector<std::string> acceptedRoles{};
  std::optional<NativeTrainingOfferBlockV1> training;
  std::string tensorRecipientV1;
  std::uint64_t tensorRetentionBytes = 0;
};

/** Build a canonically encoded, signed DI_PLACEMENT_V3 offer wire. The
 * signature is base64 Ed25519 over the decoded unsigned offer digest. */
inline std::string
makeTrainingOfferWire(const TrainingOfferKey& key, const TrainingOfferOptions& options)
{
  auto capabilities = options.capabilities;
  if (options.training) {
    for (const auto* capability : {NATIVE_TRAINING_CAPABILITY_V1, "tensor-ecdsa-manifest-v1"}) {
      if (std::find(capabilities.begin(), capabilities.end(), capability) == capabilities.end())
        capabilities.emplace_back(capability);
    }
  }
  const bool cuda = std::any_of(options.devices.begin(), options.devices.end(),
    [] (const std::string& device) { return device.rfind("cuda:", 0) == 0; });
  NativeJson offer{
    {"schema", "DI_PLACEMENT_V3"}, {"schema_version", 3},
    {"request_id", options.requestId}, {"attempt", options.attempt},
    {"service", options.service}, {"provider", options.provider},
    {"model_digest", options.modelDigest}, {"graph_digest", options.graphDigest},
    {"status", true}, {"execution_disposition", "ACCEPT_WITH_PREPARATION"},
    {"preparation_accepted", true},
    {"topology", NativeJson{{"provider", options.provider}, {"devices", options.devices},
                            {"backend", cuda ? "cuda" : "cpu"}, {"topology_digest", ""}}},
    {"resources", NativeJson::array()}, {"residency", NativeJson::array()},
    {"accepted_roles", options.acceptedRoles}, {"backends", options.backends},
    {"queue_depth", 0}, {"estimated_wait_ms", 0.0}, {"rtt_ms", 0.0}, {"bandwidth_mbps", 0.0},
    {"boot_epoch", options.bootEpoch},
    {"captured_at_ms", options.capturedAtMs}, {"expires_at_ms", options.expiresAtMs},
    {"signer_key_id", key.keyId}, {"signature", "pending"},
    {"ack_reservation", false}, {"can_provision", true}, {"has_model", false}};
  if (!capabilities.empty())
    offer["capabilities"] = capabilities;
  if (!options.tensorRecipientV1.empty()) {
    offer["tensor_recipient_v1"] = options.tensorRecipientV1;
    if (options.tensorRetentionBytes != 0)
      offer["tensor_retention_bytes"] = options.tensorRetentionBytes;
  }
  if (options.training)
    offer["training"] = nativeParseJson(options.training->canonicalJson());
  const auto digest = decodeNativeProviderOfferV3(nativeCanonicalJson(offer)).offerDigest;
  offer["signature"] = trainingOfferSignature(digest);
  return nativeCanonicalJson(offer);
}

/** Core ACK candidate carrying one signed offer wire and fixture evidence. */
inline ndn_service_framework::AckSelectionCandidate
makeTrainingAck(const std::string& offerWire)
{
  const auto offer = decodeNativeProviderOfferV3(offerWire);
  ndn_service_framework::AckSelectionCandidate ack;
  ack.providerName = ndn::Name(offer.provider);
  ack.serviceName = ndn::Name(offer.service);
  ack.requestId = ndn::Name(offer.requestId);
  ack.ack.setStatus(offer.status);
  ndn::Buffer payload(offerWire.begin(), offerWire.end());
  ack.ack.setPayload(payload, payload.size());
  // Fixture of Core evidence only; no claim of real NFD authentication.
  ack.authenticationEvidence = {offer.provider, offer.provider + "/KEY/fixture/issuer/v=1",
                                "sha256:" + std::string(64, '1'), true};
  return ack;
}

/** Immutable admission policy and public-key registry for one candidate. */
struct TrainingAdmission
{
  std::string policyJson;
  std::map<std::string, std::string> publicKeyPemById;
  std::string candidateDigest;

  /** Admission for exactly the service the policy entries were built for. */
  NativeOfferAdmission
  make(const std::string& service) const
  {
    // Keep the parsed document alive across the loop: binding a range-for
    // reference to a subobject of a temporary does not extend its lifetime.
    const auto parsed = nativeParseJson(policyJson);
    for (const auto& entry : parsed.at("entries")) {
      if (entry.at("service").get<std::string>() != service)
        throw std::invalid_argument("training admission policy is bound to another service");
    }
    return NativeOfferAdmission(policyJson, publicKeyPemById, candidateDigest);
  }
};

inline TrainingAdmission
makeTrainingAdmission(const TrainingOfferKey& key,
                      const std::vector<std::string>& providers,
                      const std::string& service)
{
  TrainingAdmission result;
  result.candidateDigest = nativePlanningDigest("spec294-training-candidate");
  result.publicKeyPemById.emplace(key.keyId, key.publicPem);
  auto entries = NativeJson::array();
  for (const auto& provider : providers) {
    entries.push_back(NativeJson{{"provider", provider}, {"service", service},
      {"keyLocatorPrefix", provider + "/KEY"}, {"signerKeyId", key.keyId},
      {"certificateName", provider + "/KEY/fixture/issuer/v=1"}});
  }
  result.policyJson = nativeCanonicalJson(NativeJson{
    {"schema", "spec180-provider-offer-trust-v1"},
    {"candidateId", "spec294-training-candidate"},
    {"candidateDigest", result.candidateDigest},
    {"trustSchema", "/spec294/training/trust"},
    {"entries", std::move(entries)}});
  return result;
}

/** RSA recipient certificate for tensor_recipient_v1; identity == provider. */
inline std::string
makeTensorRecipientWire(ndn::security::KeyChain& keyChain, const std::string& provider)
{
  const auto certificate = keyChain.createIdentity(ndn::Name(provider), ndn::RsaKeyParams(2048))
    .getDefaultKey().getDefaultCertificate();
  return canonicalHex(certificate.wireEncode());
}

/** Requester ECDSA sealer for a manifest-authenticated training capability. */
struct TrainingSealer
{
  std::unique_ptr<ndn::security::KeyChain> keyChain;
  ndn::Name certificateName;
  std::string identity;
};

inline TrainingSealer
makeTrainingSealer(const std::string& requesterIdentity)
{
  TrainingSealer sealer;
  sealer.keyChain = std::make_unique<ndn::security::KeyChain>(trainingSealerPibName(),
                                                              "tpm-memory:");
  sealer.identity = requesterIdentity;
  sealer.certificateName = sealer.keyChain->createIdentity(ndn::Name(requesterIdentity),
                                                          ndn::EcKeyParams())
    .getDefaultKey().getDefaultCertificate().getName();
  return sealer;
}

/** Deterministic training request binding with valid sha256 digests. */

/** Training layout whose geometry and parameter table match a request binding. */
inline TrainingLayout
makeFixtureTrainingLayout(const NativeTrainingGeometryV1& geometry,
                          const std::vector<std::uint64_t>& parameterByteSizes)
{
  TrainingLayout layout;
  layout.inputs = {
    {TRAINING_FEATURES_INPUT, "float32",
     {static_cast<std::int64_t>(geometry.sampleCapacity),
      static_cast<std::int64_t>(geometry.featureWidth)}},
    {TRAINING_LABELS_INPUT, "float32",
     {static_cast<std::int64_t>(geometry.sampleCapacity),
      static_cast<std::int64_t>(geometry.labelWidth)}},
    {TRAINING_MASK_INPUT, "float32",
     {static_cast<std::int64_t>(geometry.sampleCapacity), std::int64_t{1}}}};
  layout.lossOutput = "lossSum";
  layout.outputNames.push_back(layout.lossOutput);
  std::uint64_t offset = 0;
  for (std::size_t index = 0; index < parameterByteSizes.size(); ++index) {
    if (parameterByteSizes[index] == 0 || parameterByteSizes[index] % sizeof(float) != 0)
      throw std::invalid_argument("fixture parameter byte size is not a whole FP32 tensor");
    const auto elements = parameterByteSizes[index] / sizeof(float);
    TrainingParameterPort port;
    port.name = "w" + std::to_string(index);
    port.gradientOutput = "gradSum" + std::to_string(index);
    port.dtype = "float32";
    port.shape = {static_cast<std::int64_t>(elements)};
    port.offset = offset;
    offset += elements;
    layout.parameters.push_back(port);
    layout.outputNames.push_back(port.gradientOutput);
  }
  layout.predictionInputs = {layout.inputs.front()};
  layout.predictionOutputNames = {"logits"};
  layout.sampleCapacity = geometry.sampleCapacity;
  layout.validate();
  return layout;
}

/** Program whose digests a request binding and its delivered material share. */
inline TrainingProgram
makeFixtureTrainingProgram(const NativeTrainingGeometryV1& geometry,
                           const std::vector<std::uint64_t>& parameterByteSizes)
{
  const auto layout = makeFixtureTrainingLayout(geometry, parameterByteSizes);
  std::vector<std::vector<float>> values;
  values.reserve(parameterByteSizes.size());
  for (const auto bytes : parameterByteSizes)
    values.emplace_back(bytes / sizeof(float), 0.125f);
  return TrainingProgram("train", "predict", layout, std::move(values),
                         nativePlanningDigest("spec294-training-frozen-base"));
}

/** Encoded program material a training request delivers to its Providers. */
inline std::string
makeTrainingProgramMaterial(const NativeTrainingGeometryV1& geometry,
                            const std::vector<std::uint64_t>& parameterByteSizes)
{
  return encodeTrainingProgramMaterial(makeFixtureTrainingProgram(geometry, parameterByteSizes));
}

inline NativeTrainingRequestBinding
makeTrainingBinding(const std::string& requesterIdentity, const TrainingSpec& spec,
                    const NativeTrainingGeometryV1& geometry,
                    const std::vector<std::uint64_t>& parameterByteSizes)
{
  // The binding commits to a real program, so the request can deliver the
  // matching material and a Provider can reconstruct and re-verify it.
  const auto program = makeFixtureTrainingProgram(geometry, parameterByteSizes);
  NativeTrainingRequestBinding binding;
  binding.requesterIdentity = requesterIdentity;
  binding.programDigest = program.digest();
  binding.layoutDigest = program.layoutDigest();
  binding.initializerDigest = program.initializerDigest();
  binding.frozenBaseDigest = program.frozenBaseDigest();
  binding.trainingSourceDigest = nativePlanningDigest("spec294-training-source");
  binding.trainingGraphDigest = nativePlanningDigest("spec294-training-graph");
  binding.spec = spec;
  binding.geometry = geometry;
  binding.parameterByteSizes = parameterByteSizes;
  binding.validate();
  return binding;
}

/** Synchronous DP spec: one immutable shard per role and contiguous step ranges
 * that exactly cover each role's owned range. */
inline TrainingSpec
makeSyncDpSpec(std::uint64_t replicas, std::uint64_t steps, std::uint64_t accumulation)
{
  constexpr std::uint64_t SAMPLES_PER_STEP = 64;
  const auto owned = steps * SAMPLES_PER_STEP;
  const auto batchRows = (SAMPLES_PER_STEP + accumulation - 1) / accumulation;
  TrainingSpec spec;
  spec.mode = TrainingReplicaMode::SyncDp;
  spec.replicas = replicas;
  spec.accumulation = accumulation;
  spec.maxResultBytes = 64ULL << 20;
  for (std::uint64_t role = 0; role < replicas; ++role) {
    TrainingRoleAssignment assignment;
    assignment.roleIndex = role;
    assignment.shard.id = "shard-" + std::to_string(role);
    assignment.shard.version = "v1";
    assignment.shard.digest = nativePlanningDigest("spec294-training-shard-" +
                                                   std::to_string(role));
    assignment.shard.begin = role * owned;
    assignment.shard.count = owned;
    assignment.shard.batchRows = batchRows;
    spec.roles.push_back(std::move(assignment));
  }
  for (std::uint64_t step = 0; step < steps; ++step) {
    TrainingStepAssignment assignment;
    assignment.stepIndex = step;
    for (std::uint64_t role = 0; role < replicas; ++role) {
      TrainingStepRoleRange range;
      range.roleIndex = role;
      range.range = spec.roles[role].shard;
      range.range.begin = role * owned + step * SAMPLES_PER_STEP;
      range.range.count = SAMPLES_PER_STEP;
      range.range.batchRows = batchRows;
      assignment.ranges.push_back(std::move(range));
    }
    spec.steps.push_back(std::move(assignment));
  }
  spec.validate();
  return spec;
}

/** Federated spec: one distinct local shard per role and no per-step ranges. */
inline TrainingSpec
makeFedAvgSpec(std::uint64_t replicas, std::uint64_t rounds)
{
  constexpr std::uint64_t OWNED_SAMPLES = 64;
  TrainingSpec spec;
  spec.mode = TrainingReplicaMode::FedAvg;
  spec.replicas = replicas;
  spec.rounds = rounds;
  spec.accumulation = 1;
  spec.maxResultBytes = 64ULL << 20;
  for (std::uint64_t role = 0; role < replicas; ++role) {
    TrainingRoleAssignment assignment;
    assignment.roleIndex = role;
    assignment.shard.id = "shard-" + std::to_string(role);
    assignment.shard.version = "v1";
    assignment.shard.digest = nativePlanningDigest("spec294-training-shard-" +
                                                   std::to_string(role));
    assignment.shard.begin = role * OWNED_SAMPLES;
    assignment.shard.count = OWNED_SAMPLES;
    assignment.shard.batchRows = 8;
    spec.roles.push_back(std::move(assignment));
  }
  spec.validate();
  return spec;
}

/** Fixed small training geometry; widths never vary per case. */
inline NativeTrainingGeometryV1
makeTrainingGeometry(std::uint64_t parameterCount, std::uint64_t sampleCapacity)
{
  NativeTrainingGeometryV1 geometry;
  geometry.parameterCount = parameterCount;
  geometry.sampleCapacity = sampleCapacity;
  geometry.featureWidth = 4;
  geometry.labelWidth = 1;
  geometry.validate();
  return geometry;
}

/** One FP32 byte size per parameter; the table sums to parameterCount * 4. */
inline std::vector<std::uint64_t>
makeParameterByteSizes(std::uint64_t parameterCount)
{
  return std::vector<std::uint64_t>(static_cast<std::size_t>(parameterCount), 4);
}

} // namespace ndnsf::di::training_fixture

#endif // NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_PLAN_FIXTURE_HPP
