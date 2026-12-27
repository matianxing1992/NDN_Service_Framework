#include "tests/fixtures/spec294/training-plan-fixture.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV4.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"

#include <boost/test/unit_test.hpp>

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace ndnsf::di;
using namespace ndnsf::di::training_fixture;

const std::string REQUESTER = "/requester";
const std::string PROVIDER_A = "/provider/a";
const std::string SERVICE = "/Inference";
const std::string REQUEST_ID = "/request";
const std::string MODEL_DIGEST = nativePlanningDigest("spec294-training-model");
const std::string GRAPH_DIGEST = nativePlanningDigest("spec294-training-offer-graph");

constexpr std::uint64_t NOW_MS = 200;
constexpr std::uint64_t DEADLINE_MS = 900;

/** Same deterministic Ed25519 seed as the fixture offer key. */
std::string
providerSignDigest(const std::string& digest)
{
  std::array<unsigned char, 32> seed{};
  for (std::size_t index = 0; index < seed.size(); ++index)
    seed[index] = static_cast<unsigned char>(index);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
    EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size()),
    EVP_PKEY_free);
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
    throw std::runtime_error("could not sign the training Provider offer digest");
  return std::string(reinterpret_cast<const char*>(encoded.data()), 88);
}

NativeTrainingRequestBinding
makeBinding()
{
  return makeTrainingBinding(REQUESTER, makeSyncDpSpec(2, 2, 2), makeTrainingGeometry(8, 64),
                             makeParameterByteSizes(8));
}

/** Encode one V3 request envelope, with or without an authenticated binding. */
NativeEncodedRequest
encodeRequest(const std::optional<NativeTrainingRequestBinding>& training)
{
  NativeModelDescriptor model;
  model.modelName = "spec294-training-model";
  model.contentDigest = nativePlanningDigest("spec294-training-model-content");
  model.semanticsDigest = nativePlanningDigest("spec294-training-model-semantics");
  model.graphDigest = GRAPH_DIGEST;
  model.modelFormat = "onnx";
  model.precision = "float32";
  model.adapterId = "spec294-training-adapter";
  model.adapterVersion = "1";
  model.adapter = fixture::modelAdapter(model.adapterId, model.adapterVersion,
                                        model.modelFormat, model.precision);
  NativeRequestContract contract;
  contract.serviceName = SERVICE;
  contract.taskName = "task";
  contract.adapterName = model.adapterId;
  contract.adapterDescriptorDigest = model.adapter.descriptorDigest();
  contract.adapterCompositionDigest = nativePlanningDigest("spec294-composition");
  contract.taskDescriptorDigest = nativePlanningDigest("spec294-task");
  NativeApplicationInput input;
  input.taskName = "task";
  input.inputSchemaDigest = model.adapter.inputSchemaDigest;
  input.optionsSchemaDigest = model.adapter.optionsSchemaDigest;
  input.payload = {1};
  return detail::encodeNativeRequestEnvelopeForRuntime(model, input, contract, REQUEST_ID, 1,
    10000, std::nullopt, {}, std::nullopt, std::nullopt, REQUESTER, "INLINE", {},
    std::nullopt, training,
    training ? std::optional<std::string>(makeTrainingProgramMaterial(makeTrainingGeometry(8, 64),
                                                                      makeParameterByteSizes(8)))
             : std::nullopt);
}

std::string
wireOf(const std::vector<std::uint8_t>& bytes)
{
  return std::string(bytes.begin(), bytes.end());
}

NativeOfferBindingContext
makeContext()
{
  NativeOfferBindingContext context;
  context.requestId = REQUEST_ID;
  context.attempt = 1;
  context.serviceName = SERVICE;
  context.modelDigest = MODEL_DIGEST;
  context.graphDigest = GRAPH_DIGEST;
  context.deadlineMs = DEADLINE_MS;
  return context;
}

TrainingOfferOptions
makeOfferOptions()
{
  TrainingOfferOptions options;
  options.provider = PROVIDER_A;
  options.requestId = REQUEST_ID;
  options.service = SERVICE;
  options.modelDigest = MODEL_DIGEST;
  options.graphDigest = GRAPH_DIGEST;
  return options;
}

NativeTrainingOfferGrantV1
makeGrant(const std::string& requester, const std::string& program, const std::string& source,
          const std::string& graph,
          const std::vector<NativeTrainingShardIdentityV1>& shards,
          const std::vector<std::string>& receivers)
{
  NativeTrainingOfferGrantV1 grant;
  grant.requesterIdentity = requester;
  grant.programDigest = program;
  grant.trainingSourceDigest = source;
  grant.trainingGraphDigest = graph;
  grant.shards = shards;
  grant.updateReceivers = receivers;
  grant.validate();
  return grant;
}

NativeTrainingOfferBlockV1
makeBlock(const NativeTrainingRequestBinding& binding,
          const std::vector<NativeTrainingShardIdentityV1>& shards,
          const std::vector<std::string>& receivers)
{
  NativeTrainingOfferBlockV1 block;
  block.requesterIdentity = binding.requesterIdentity;
  block.programDigest = binding.programDigest;
  block.trainingSourceDigest = binding.trainingSourceDigest;
  block.trainingGraphDigest = binding.trainingGraphDigest;
  block.shards = shards;
  block.updateReceivers = receivers;
  block.validate();
  return block;
}

/** Requested shard identities of the two-role fixture binding, sorted. */
std::vector<NativeTrainingShardIdentityV1>
requestedShards(const NativeTrainingRequestBinding& binding)
{
  std::vector<NativeTrainingShardIdentityV1> shards;
  for (const auto& item : nativeTrainingRoleShardIdentities(binding.spec))
    shards.insert(shards.end(), item.second.begin(), item.second.end());
  std::sort(shards.begin(), shards.end());
  return shards;
}

NativeTrainingShardIdentityV1
foreignShard()
{
  return NativeTrainingShardIdentityV1{"foreign-shard", "v1",
                                       nativePlanningDigest("spec294-foreign-shard")};
}

NativeProviderOfferV3Config
makeOfferConfig(const TrainingOfferKey& key, const std::vector<std::string>& capabilities,
                std::vector<NativeTrainingOfferGrantV1> permissions)
{
  NativeProviderOfferV3Config config;
  config.provider = PROVIDER_A;
  config.service = SERVICE;
  config.bootEpoch = "boot-1";
  config.signerKeyId = key.keyId;
  config.backends = {"onnxruntime-cpu"};
  config.capabilities = capabilities;
  config.trainingPermissions = std::move(permissions);
  config.signDigest = providerSignDigest;
  return config;
}

const std::vector<std::string> PREPARED_ROLE_CAPABILITIES = {
  NATIVE_SELECTION_ROLE_PREPARATION_V1, NATIVE_TRAINING_CAPABILITY_V1,
  "tensor-ecdsa-manifest-v1"};

auto
messageIs(const std::string& expected)
{
  return [expected] (const std::exception& error) {
    return std::string(error.what()) == expected;
  };
}

auto
messageContains(const std::string& expected)
{
  return [expected] (const std::exception& error) {
    return std::string(error.what()).find(expected) != std::string::npos;
  };
}

auto
messageLacks(const std::string& unexpected)
{
  return [unexpected] (const std::exception& error) {
    return std::string(error.what()).find(unexpected) == std::string::npos;
  };
}

/** Exact rejection message of one V3 admission attempt, or "no exception". */
std::string
admissionMessage(const NativeOfferAdmission& admission,
                 const ndn_service_framework::AckSelectionCandidate& ack,
                 const NativeOfferBindingContext& context)
{
  try {
    admission.verify(ack, context, NOW_MS);
  }
  catch (const std::exception& error) {
    return error.what();
  }
  return "no exception";
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingAdmission)

BOOST_AUTO_TEST_CASE(EnvelopeTrainingBindingRoundTripsAndDiscoveryStaysInputFree)
{
  const auto binding = makeBinding();
  const auto encoded = encodeRequest(binding);
  const auto wire = wireOf(encoded.wire);
  BOOST_REQUIRE(encoded.trainingDiscovery);

  const auto envelope = parseNativeRequestEnvelope(wire);
  BOOST_REQUIRE(envelope);
  BOOST_REQUIRE(envelope->contains("training"));
  BOOST_CHECK_EQUAL(nativeCanonicalJson(envelope->at("training")), binding.canonicalJson());
  BOOST_CHECK_EQUAL(NativeTrainingRequestBinding::fromCanonicalJson(
    nativeCanonicalJson(envelope->at("training"))).canonicalJson(), binding.canonicalJson());
  BOOST_CHECK_EQUAL(encoded.requestContractDigest, nativePlanningDigest(wire));
  BOOST_CHECK_EQUAL(envelope->at("task").at("placement_profile").get<std::string>(),
                    "DI_PLACEMENT_V3");

  BOOST_REQUIRE(encoded.discoveryPayload);
  const auto discoveryWire = wireOf(*encoded.discoveryPayload);
  const auto discovery = parseNativeRequestOffer(discoveryWire);
  BOOST_REQUIRE(discovery);
  BOOST_REQUIRE(discovery->contains("training"));
  BOOST_CHECK_EQUAL(nativeCanonicalJson(discovery->at("training")),
                    nativeTrainingDiscoveryFor(binding).canonicalJson());

  // The discovery summary carries only the documented request scope and the
  // input-free training projection.
  const std::set<std::string> discoveryFields{"schema", "schema_version",
    "request_contract_digest", "request_id", "attempt", "service", "model_identity_hash",
    "plan_deadline_ms", "task", "training"};
  BOOST_CHECK_EQUAL(discovery->size(), discoveryFields.size());
  for (const auto& field : discoveryFields)
    BOOST_CHECK(discovery->contains(field));

  const auto& training = discovery->at("training");
  const std::set<std::string> trainingFields{"schema", "requester_identity", "spec_digest",
    "mode", "program_digest", "training_source_digest", "training_graph_digest", "replicas",
    "geometry", "roles", "training_host_bytes", "training_staging_bytes"};
  BOOST_CHECK_EQUAL(training.size(), trainingFields.size());
  for (const auto& field : trainingFields)
    BOOST_CHECK(training.contains(field));
  for (const auto& role : training.at("roles")) {
    BOOST_CHECK_EQUAL(role.size(), 2u);
    for (const auto& shard : role.at("shards")) {
      BOOST_CHECK_EQUAL(shard.size(), 3u);
      BOOST_CHECK(shard.contains("id"));
      BOOST_CHECK(shard.contains("version"));
      BOOST_CHECK(shard.contains("digest"));
    }
  }
  // No raw samples, host paths or key material may reach the discovery wire.
  for (const auto* forbidden : {"input_payload_b64", "options_payload_b64", "repositoryReference",
                                "-----BEGIN", "PRIVATE KEY", "/home/"}) {
    BOOST_CHECK_MESSAGE(discoveryWire.find(forbidden) == std::string::npos, forbidden);
  }

  BOOST_CHECK(matchesNativeRequestDiscovery(wire, discoveryWire));

  auto altered = nativeParseJson(discoveryWire);
  altered["training"]["program_digest"] = nativePlanningDigest("spec294-other-program");
  BOOST_CHECK(!matchesNativeRequestDiscovery(wire, nativeCanonicalJson(altered)));
}

BOOST_AUTO_TEST_CASE(LegacyInferenceBytesCarryNoTrainingFieldAndKeepTheirOfferDigest)
{
  const auto encoded = encodeRequest(std::nullopt);
  const auto wire = wireOf(encoded.wire);
  BOOST_CHECK(wire.find("\"training\"") == std::string::npos);
  BOOST_CHECK(!encoded.training);
  BOOST_CHECK(!encoded.trainingDiscovery);
  BOOST_REQUIRE(encoded.discoveryPayload);
  const auto discoveryWire = wireOf(*encoded.discoveryPayload);
  BOOST_CHECK(discoveryWire.find("\"training\"") == std::string::npos);
  const auto discovery = parseNativeRequestOffer(discoveryWire);
  BOOST_REQUIRE(discovery);
  BOOST_CHECK(!discovery->contains("training"));

  const auto key = trainingOfferKey();
  const auto offerWire = makeTrainingOfferWire(key, makeOfferOptions());
  BOOST_CHECK(offerWire.find("\"training\"") == std::string::npos);
  const auto decoded = decodeNativeProviderOfferV3(offerWire);
  BOOST_CHECK(!decoded.training);
  // The training-aware decoder leaves a legacy offer's signed identity intact.
  auto unsignedValue = nativeParseJson(offerWire);
  unsignedValue.erase("signature");
  BOOST_CHECK_EQUAL(decoded.offerDigest, nativePlanningDigest(nativeCanonicalJson(unsignedValue)));

  auto withTraining = makeOfferOptions();
  withTraining.training = makeBlock(makeBinding(), requestedShards(makeBinding()),
                                    {PROVIDER_A});
  const auto trainingWire = makeTrainingOfferWire(key, withTraining);
  BOOST_CHECK_NE(decodeNativeProviderOfferV3(trainingWire).offerDigest, decoded.offerDigest);
}

BOOST_AUTO_TEST_CASE(ProviderDisclosesOnlyAuthorizedShardsAndReceivers)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  const auto requested = requestedShards(binding);
  BOOST_REQUIRE_EQUAL(requested.size(), 2u);
  auto granted = requested;
  granted.push_back(foreignShard());
  std::sort(granted.begin(), granted.end());
  const std::vector<std::string> receivers{PROVIDER_A, "/provider/b"};
  const auto grant = makeGrant(REQUESTER, binding.programDigest, binding.trainingSourceDigest,
                               binding.trainingGraphDigest, granted, receivers);
  const auto encoded = encodeRequest(binding);
  const auto issued = issueNativeProviderOfferV3(encoded.wire,
    makeOfferConfig(key, PREPARED_ROLE_CAPABILITIES, {grant}), NOW_MS);
  BOOST_REQUIRE(issued);
  BOOST_REQUIRE(issued->status);
  BOOST_CHECK_EQUAL(issued->message, "DI_PLACEMENT_V3_OFFER");

  const auto offer = decodeNativeProviderOfferV3(issued->payload);
  BOOST_REQUIRE(offer.training);
  BOOST_CHECK_EQUAL(offer.executionDisposition, "ACCEPT_WITH_PREPARATION");
  BOOST_CHECK(!offer.signature.empty());
  BOOST_CHECK_EQUAL(offer.signerKeyId, key.keyId);
  const auto& block = *offer.training;
  BOOST_CHECK_EQUAL(block.requesterIdentity, binding.requesterIdentity);
  BOOST_CHECK_EQUAL(block.programDigest, binding.programDigest);
  BOOST_CHECK_EQUAL(block.trainingSourceDigest, binding.trainingSourceDigest);
  BOOST_CHECK_EQUAL(block.trainingGraphDigest, binding.trainingGraphDigest);
  // Only the shards the request asked for are disclosed; the extra local shard
  // stays private.
  BOOST_REQUIRE_EQUAL(block.shards.size(), requested.size());
  for (std::size_t index = 0; index < requested.size(); ++index)
    BOOST_CHECK(block.shards[index] == requested[index]);
  BOOST_CHECK_EQUAL(block.updateReceivers.size(), receivers.size());
  BOOST_CHECK_EQUAL(block.updateReceivers.front(), receivers.front());
  BOOST_CHECK_EQUAL(block.updateReceivers.back(), receivers.back());
}

BOOST_AUTO_TEST_CASE(ProviderRejectsEveryUnauthorizedGrantWithANegativeAck)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  const auto requested = requestedShards(binding);
  const auto encoded = encodeRequest(binding);
  const auto identity = std::vector<std::string>{PROVIDER_A};
  const std::vector<std::pair<std::string, NativeTrainingOfferGrantV1>> cases{
    {"requester", makeGrant("/other-requester", binding.programDigest,
       binding.trainingSourceDigest, binding.trainingGraphDigest, requested, identity)},
    {"program", makeGrant(REQUESTER, nativePlanningDigest("spec294-other-program"),
       binding.trainingSourceDigest, binding.trainingGraphDigest, requested, identity)},
    {"source", makeGrant(REQUESTER, binding.programDigest,
       nativePlanningDigest("spec294-other-source"), binding.trainingGraphDigest, requested,
       identity)},
    {"graph", makeGrant(REQUESTER, binding.programDigest, binding.trainingSourceDigest,
       nativePlanningDigest("spec294-other-graph"), requested, identity)}};

  for (const auto& item : cases) {
    const auto issued = issueNativeProviderOfferV3(encoded.wire,
      makeOfferConfig(key, PREPARED_ROLE_CAPABILITIES, {item.second}), NOW_MS);
    BOOST_REQUIRE_MESSAGE(issued, item.first);
    BOOST_CHECK_MESSAGE(!issued->status, item.first);
    BOOST_CHECK_MESSAGE(issued->message == "DI_TRAINING_NOT_AUTHORIZED", item.first);
    BOOST_CHECK_MESSAGE(issued->payload.empty(), item.first);
  }
}

BOOST_AUTO_TEST_CASE(ProviderRejectsAGrantThatMatchesNoRequestedShard)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  const auto encoded = encodeRequest(binding);
  const auto grant = makeGrant(REQUESTER, binding.programDigest, binding.trainingSourceDigest,
                               binding.trainingGraphDigest, {foreignShard()}, {PROVIDER_A});
  const auto issued = issueNativeProviderOfferV3(encoded.wire,
    makeOfferConfig(key, PREPARED_ROLE_CAPABILITIES, {grant}), NOW_MS);
  BOOST_REQUIRE(issued);
  BOOST_CHECK(!issued->status);
  BOOST_CHECK_EQUAL(issued->message, "DI_TRAINING_NOT_AUTHORIZED");
  BOOST_CHECK(issued->payload.empty());
}

BOOST_AUTO_TEST_CASE(ProviderRejectsAConfigMissingEitherTrainingCapability)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  const auto encoded = encodeRequest(binding);
  const auto grant = makeGrant(REQUESTER, binding.programDigest, binding.trainingSourceDigest,
                               binding.trainingGraphDigest, requestedShards(binding),
                               {PROVIDER_A});
  const std::vector<std::vector<std::string>> capabilitySets{
    {NATIVE_SELECTION_ROLE_PREPARATION_V1, "tensor-ecdsa-manifest-v1"},
    {NATIVE_SELECTION_ROLE_PREPARATION_V1, NATIVE_TRAINING_CAPABILITY_V1}};

  for (const auto& capabilities : capabilitySets) {
    const auto issued = issueNativeProviderOfferV3(encoded.wire,
      makeOfferConfig(key, capabilities, {grant}), NOW_MS);
    BOOST_REQUIRE(issued);
    BOOST_CHECK(!issued->status);
    BOOST_CHECK_EQUAL(issued->message, "DI_TRAINING_CAPABILITY_MISSING");
    BOOST_CHECK(issued->payload.empty());
  }
}

BOOST_AUTO_TEST_CASE(AdmissionRejectsAnOfferWithoutATrainingBlock)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  auto context = makeContext();
  context.trainingDiscovery = nativeTrainingDiscoveryFor(binding);
  const auto admission = makeTrainingAdmission(key, {PROVIDER_A}, SERVICE).make(SERVICE);
  const auto ack = makeTrainingAck(makeTrainingOfferWire(key, makeOfferOptions()));
  BOOST_CHECK_EXCEPTION(admission.verify(ack, context, NOW_MS), std::runtime_error,
                        messageIs("DI_TRAINING_OFFER_MISSING"));
}

BOOST_AUTO_TEST_CASE(AdmissionRejectsABlockBoundToAnotherRequest)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  const auto shards = requestedShards(binding);
  auto context = makeContext();
  context.trainingDiscovery = nativeTrainingDiscoveryFor(binding);
  const auto admission = makeTrainingAdmission(key, {PROVIDER_A}, SERVICE).make(SERVICE);

  std::vector<std::pair<std::string, NativeTrainingOfferBlockV1>> blocks{
    {"requester", makeBlock(binding, shards, {PROVIDER_A})},
    {"program", makeBlock(binding, shards, {PROVIDER_A})},
    {"source", makeBlock(binding, shards, {PROVIDER_A})},
    {"graph", makeBlock(binding, shards, {PROVIDER_A})}};
  blocks[0].second.requesterIdentity = "/other-requester";
  blocks[1].second.programDigest = nativePlanningDigest("spec294-other-program");
  blocks[2].second.trainingSourceDigest = nativePlanningDigest("spec294-other-source");
  blocks[3].second.trainingGraphDigest = nativePlanningDigest("spec294-other-graph");

  for (const auto& item : blocks) {
    auto options = makeOfferOptions();
    options.training = item.second;
    const auto ack = makeTrainingAck(makeTrainingOfferWire(key, options));
    BOOST_CHECK_MESSAGE(admissionMessage(admission, ack, context) ==
                        "DI_TRAINING_OFFER_MISMATCH", item.first);
  }
}

BOOST_AUTO_TEST_CASE(AdmissionRejectsUnauthorizedAndRepeatedDisclosedShards)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  const auto shards = requestedShards(binding);
  auto context = makeContext();
  context.trainingDiscovery = nativeTrainingDiscoveryFor(binding);
  const auto admission = makeTrainingAdmission(key, {PROVIDER_A}, SERVICE).make(SERVICE);

  auto unauthorized = shards;
  unauthorized.push_back(foreignShard());
  std::sort(unauthorized.begin(), unauthorized.end());
  auto options = makeOfferOptions();
  options.training = makeBlock(binding, unauthorized, {PROVIDER_A});
  const auto unauthorizedAck = makeTrainingAck(makeTrainingOfferWire(key, options));
  BOOST_CHECK_EQUAL(admissionMessage(admission, unauthorizedAck, context),
                    "DI_TRAINING_OFFER_SHARD_UNAUTHORIZED");

  // A repeated shard never reaches admission: the signed block decoder rejects
  // the duplicated identity before any admission policy is consulted.
  auto repeated = nativeParseJson(makeTrainingOfferWire(key, makeOfferOptions()));
  auto training = nativeParseJson(makeBlock(binding, shards, {PROVIDER_A}).canonicalJson());
  training["shards"] = NativeJson::array({training.at("shards").at(0),
                                          training.at("shards").at(0)});
  repeated["training"] = training;
  BOOST_CHECK_EXCEPTION(decodeNativeProviderOfferV3(nativeCanonicalJson(repeated)),
                        std::invalid_argument, messageContains("repeats a shard identity"));
}

BOOST_AUTO_TEST_CASE(AdmissionAcceptsAnAuthorizedTrainingBlock)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  const auto shards = requestedShards(binding);
  auto context = makeContext();
  context.trainingDiscovery = nativeTrainingDiscoveryFor(binding);
  const auto admission = makeTrainingAdmission(key, {PROVIDER_A}, SERVICE).make(SERVICE);
  auto options = makeOfferOptions();
  options.training = makeBlock(binding, shards, {PROVIDER_A});
  const auto ack = makeTrainingAck(makeTrainingOfferWire(key, options));

  const auto admitted = admission.verify(ack, context, NOW_MS);
  BOOST_CHECK_EQUAL(admitted.observation().provider, PROVIDER_A);
  BOOST_CHECK_EQUAL(admitted.observation().service, SERVICE);
  BOOST_REQUIRE(admitted.observation().training);
  BOOST_CHECK_EQUAL(admitted.observation().training->canonicalJson(),
                    options.training->canonicalJson());
  BOOST_CHECK_EQUAL(admitted.observation().training->shards.size(), shards.size());
}

BOOST_AUTO_TEST_CASE(AnOfferCarryingABlockStaysAdmissibleWithoutTrainingDiscovery)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  const auto context = makeContext();
  BOOST_CHECK(!context.trainingDiscovery);
  const auto admission = makeTrainingAdmission(key, {PROVIDER_A}, SERVICE).make(SERVICE);
  auto options = makeOfferOptions();
  options.training = makeBlock(binding, requestedShards(binding), {PROVIDER_A});
  const auto ack = makeTrainingAck(makeTrainingOfferWire(key, options));

  const auto admitted = admission.verify(ack, context, NOW_MS);
  BOOST_REQUIRE(admitted.observation().training);
  BOOST_CHECK_EQUAL(admitted.observation().training->programDigest, binding.programDigest);
}

BOOST_AUTO_TEST_CASE(V4RefusesATrainingRequestContextAndTrainingOffers)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  auto context = makeContext();
  context.trainingDiscovery = nativeTrainingDiscoveryFor(binding);
  const auto admission = makeTrainingAdmission(key, {PROVIDER_A}, SERVICE).make(SERVICE);
  const auto ack = makeTrainingAck(makeTrainingOfferWire(key, makeOfferOptions()));

  BOOST_CHECK_EXCEPTION(admission.verifyV4(ack, context, NOW_MS), std::runtime_error,
                        messageIs("DI_TRAINING_V4_UNSUPPORTED"));
  std::string reason = "unset";
  const auto batch = admission.tryVerifyV4Batch({ack}, context, NOW_MS, &reason);
  BOOST_CHECK(!batch);
  BOOST_CHECK_EQUAL(reason, "DI_TRAINING_V4_UNSUPPORTED");

  const auto trainingOffer = nativeCanonicalJson(NativeJson{
    {"schema", "DI_PLACEMENT_V4"}, {"training", NativeJson::object()}});
  BOOST_CHECK_EXCEPTION(decodeNativeProviderOfferV4(trainingOffer), std::invalid_argument,
                        messageContains("cannot carry a training block"));

  // An inference request never reaches the training gate.
  std::string inferenceReason = "unset";
  const auto inferenceContext = makeContext();
  BOOST_CHECK(!admission.tryVerifyV4Batch({}, inferenceContext, NOW_MS, &inferenceReason));
  BOOST_CHECK_EQUAL(inferenceReason, "PROVIDER_V4_OFFER_REJECTED");
  const auto inferenceOffer = nativeCanonicalJson(NativeJson{{"schema", "DI_PLACEMENT_V4"}});
  BOOST_CHECK_EXCEPTION(decodeNativeProviderOfferV4(inferenceOffer), std::invalid_argument,
                        messageLacks("cannot carry a training block"));
}

BOOST_AUTO_TEST_CASE(ExpiredOffersAndExpiredRequestsAreRejected)
{
  const auto key = trainingOfferKey();
  const auto binding = makeBinding();
  const auto shards = requestedShards(binding);
  const auto admission = makeTrainingAdmission(key, {PROVIDER_A}, SERVICE).make(SERVICE);

  auto context = makeContext();
  context.trainingDiscovery = nativeTrainingDiscoveryFor(binding);
  auto options = makeOfferOptions();
  options.training = makeBlock(binding, shards, {PROVIDER_A});
  options.expiresAtMs = DEADLINE_MS - 1;
  const auto expiredOffer = makeTrainingAck(makeTrainingOfferWire(key, options));
  BOOST_CHECK_EXCEPTION(admission.verify(expiredOffer, context, NOW_MS), std::runtime_error,
                        messageIs("DI_NATIVE_OFFER_REJECTED"));

  auto lateContext = makeContext();
  lateContext.trainingDiscovery = nativeTrainingDiscoveryFor(binding);
  lateContext.deadlineMs = NOW_MS;
  auto freshOptions = makeOfferOptions();
  freshOptions.training = makeBlock(binding, shards, {PROVIDER_A});
  const auto freshOffer = makeTrainingAck(makeTrainingOfferWire(key, freshOptions));
  BOOST_CHECK_EXCEPTION(admission.verify(freshOffer, lateContext, NOW_MS), std::runtime_error,
                        messageIs("DI_NATIVE_OFFER_REJECTED"));
}

BOOST_AUTO_TEST_SUITE_END()
