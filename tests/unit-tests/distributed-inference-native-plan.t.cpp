#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxAssemblyWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalOnnxAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanProjectionBuilder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProtectedRuntime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/FixedAssignmentWork.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"

#include <ctime>
#include <fstream>
#include <cstdlib>
#include <iomanip>
#include <cfenv>
#include <exception>
#include <iostream>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ndnsf::di::test {

namespace {

std::string
digest(char value)
{
  return "sha256:" + std::string(64, value);
}

std::string
roleJson(const std::string& digestValue)
{
  return std::string("{\"adapter_id\":\"onnx\",") +
         "\"adapter_version\":\"1\",\"artifact_digest\":\"" +
         digestValue +
         "\",\"backend\":\"onnxruntime-cpu\",\"device_set\":[]," +
         "\"layer_begin\":0,\"layer_end\":4,\"rank\":0," +
         "\"protection_epoch\":\"plaintext-v1\"," +
         "\"required_device_memory_mb\":0," +
         "\"recipe_digest\":\"" + digestValue +
         "\",\"role\":\"S0R0\",\"role_kind\":\"PIPELINE_RANGE\"}";
}

std::string
certifiedRoleJson(const std::string& digestValue)
{
  auto value = roleJson(digestValue);
  if (value.empty() || value.back() != '}') {
    throw std::logic_error("role fixture is malformed");
  }
  value.pop_back();
  value += std::string(",\"model_manifest_digest\":\"") + digest('b') +
    "\",\"artifact_profile_digest\":\"" + digest('c') +
    "\",\"graph_digest\":\"" + digest('d') +
    "\",\"canonical_initializer_digest\":\"" + digest('e') +
    "\",\"adapter_descriptor_digest\":\"" + digest('f') +
    "\",\"assembler_descriptor_digest\":\"" + digest('1') +
    "\",\"backend_abi\":\"onnxruntime-1.26-cpu\"" +
    ",\"node_indices\":[0,1,2,3]" +
    ",\"expected_inputs\":[{\"name\":\"x\",\"dtype\":\"float32\"," +
    "\"shape\":[1,4]}]" +
    ",\"expected_outputs\":[{\"name\":\"y\",\"dtype\":\"float32\"," +
    "\"shape\":[1,4]}]" +
    ",\"precision\":\"fp32\",\"quantization\":\"none\"," +
    "\"layout\":\"native\",\"padding\":\"none\"," +
    "\"resource_envelope\":{\"maxSourceBytes\":4096," +
    "\"maxAssembledBytes\":2048,\"maxNodes\":4}}";
  return value;
}

std::string
projectionJson(std::uint64_t dataflowAttempt = 1,
               std::string dataflowPlanDigest = {},
               std::string deviceMode = "CPU",
               std::string deviceHandle = {},
               bool duplicateLocalRole = false,
               bool certifiedAssembly = false)
{
  const auto d = digest('a');
  if (dataflowPlanDigest.empty()) {
    dataflowPlanDigest = d;
  }
  const auto role = certifiedAssembly ? certifiedRoleJson(d) : roleJson(d);
  return std::string("{\"ack_closed_digest\":\"") + d +
    "\",\"assembly\":" + role +
    ",\"attempt\":1,\"dataflow\":{" +
    "\"attempt\":" + std::to_string(dataflowAttempt) +
    ",\"dataflow_digest\":\"" + d +
    "\",\"may_publish\":[],\"must_fetch\":[],\"plan_digest\":\"" +
    dataflowPlanDigest +
    "\",\"request_id\":\"/request/1\",\"role\":\"S0R0\"," +
    "\"terminal_response_owner\":true,\"wait_for\":[]}," +
    "\"deadline_ms\":120000,\"dependencies\":[],\"device_binding\":{" +
    "\"mode\":\"" + deviceMode + "\",\"offer_digest\":\"" + d +
    "\",\"offer_scoped_device_handle\":\"" + deviceHandle +
    "\",\"provider\":\"/provider/0\",\"resource_sequence\":1," +
    "\"resource_snapshot_digest\":\"" + d +
    "\",\"role\":\"S0R0\",\"sharing_policy\":\"EXCLUSIVE_ROLE\"," +
    "\"topology_profile_digest\":\"" + d + "\"}," +
    "\"execution_role\":{\"adapter_id\":\"onnx\"," +
    "\"adapter_version\":\"1\",\"backend\":\"onnxruntime-cpu\"," +
    "\"layer_begin\":0,\"layer_end\":4,\"rank\":0," +
    "\"role_id\":\"S0R0\",\"stage_id\":\"S0R0\"}," +
    "\"group_capability_v1\":\"\",\"offer_digest\":\"" + d +
    "\",\"plan_core_digest\":\"" + d +
    "\",\"plan_digest\":\"" + d +
    "\",\"provider\":\"/provider/0\",\"request_id\":\"/request/1\"," +
    "\"request_contract_digest\":\"" + digest('9') + "\"," +
    "\"roles\":[" + role + (duplicateLocalRole ? "," + role : "") +
    "],\"schema\":\"ndnsf-di-selection-v3\",\"schema_version\":3," +
    "\"security_policy_snapshot_digest\":\"" + d + "\"}";
}

NativeSelectionProjectionV3
parseProjection(const std::string& wire)
{
  std::istringstream input(wire);
  return nativeSelectionProjectionV3FromJson(input, "S0R0");
}

std::string
streamingProjectionJson()
{
  auto wire = projectionJson();
  const auto dependencies = wire.find("\"dependencies\":[]");
  if (dependencies == std::string::npos) {
    throw std::logic_error("projection fixture has no dependencies field");
  }
  wire.replace(
    dependencies, std::string("\"dependencies\":[]").size(),
    "\"dependencies\":[{\"producers\":[\"S0R0\"],"
    "\"consumers\":[\"S0R0\"],\"key_scope\":\"token-feedback\","
    "\"topic_prefix\":\"/feedback\",\"object_name_template\":"
    "\"{producerProvider}/{sessionId}/{sequence}\","
    "\"tensors\":[\"input_ids\"],\"operationKind\":\"TOKEN_FEEDBACK\","
    "\"transportProfile\":\"NDNSF_DATA_V1\","
    "\"collectiveOperationIndex\":0}]");
  const auto insertion = wire.find("\"group_capability_v1\"");
  if (insertion == std::string::npos) {
    throw std::logic_error("projection fixture has no capability field");
  }
  wire.insert(
    insertion,
    "\"generation_contract\":{\"mode\":\"TOKEN_STREAMING\","
    "\"max_generated_tokens\":8,\"token_input_name\":\"input_ids\","
    "\"state_input_names\":[\"attention_kv_in\",\"recurrent_state_in\","
    "\"convolution_state_in\"],\"state_output_names\":["
    "\"attention_kv_out\",\"recurrent_state_out\","
    "\"convolution_state_out\"],\"eos_token_ids\":[2],"
    "\"sampling_digest\":\"" + digest('7') + "\","
    "\"tokenizer_digest\":\"" + digest('8') + "\","
    "\"committed_prefix_token_ids\":[],"
    "\"streaming_operation_stride\":1},");
  return wire;
}

std::string
conversationProjectionJson()
{
  auto wire = projectionJson();
  const auto insertion = wire.find("\"group_capability_v1\"");
  if (insertion == std::string::npos) {
    throw std::logic_error("projection fixture has no capability field");
  }
  wire.insert(
    insertion,
    "\"conversation_turn_binding\":{"
    "\"schema\":\"ndnsf-di-conversation-turn-binding-v1\","
    "\"version\":1,\"conversation_id\":\"0123456789abcdef0123456789abcdef\","
    "\"parent_context_epoch\":2,\"successor_context_epoch\":3,"
    "\"service_name\":\"/LLM/Qwen\","
    "\"plan_role_map_digest\":\"" + digest('2') + "\","
    "\"request_contract_digest\":\"" + digest('9') + "\","
    "\"retention_deadline_ms\":120000,"
    "\"parent_checkpoint_digest\":\"" + digest('3') + "\"},"
    "\"conversation_state_reference\":{"
    "\"schema\":\"ndnsf-di-conversation-state-reference-v1\","
    "\"version\":1,\"conversation_id\":\"0123456789abcdef0123456789abcdef\","
    "\"context_epoch\":2,\"service_name\":\"/LLM/Qwen\","
    "\"plan_role_map_digest\":\"" + digest('2') + "\","
    "\"checkpoint_digest\":\"" + digest('3') + "\","
    "\"role_name\":\"S0R0\",\"role_receipt_digest\":\"" +
      digest('4') + "\",\"expires_at_ms\":120000},");
  return wire;
}

void certifyNamingEndpoint(NativeTensorEndpointV3& value)
{
  auto identity = nativeEndpointJson(value);
  identity.erase("endpoint_digest"); identity.erase("consumer_role");
  value.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));
}

void certifyNamingFlow(NativeSelectionProjectionV3& projection)
{
  std::map<std::string, std::string> replaced;
  for (auto* endpoints : {&projection.dataflow.mayPublish, &projection.dataflow.mustFetch}) {
    for (auto& value : *endpoints) {
      const auto old = value.endpointDigest;
      value.namingOperationStride = value.sourceKind == "ROLE" && projection.generationContract.enabled ?
        projection.generationContract.streamingOperationStride : 0;
      certifyNamingEndpoint(value);
      replaced[old] = value.endpointDigest;
    }
  }
  for (auto& ready : projection.dataflow.waitFor)
    for (auto& digest : ready.endpointDigests) digest = replaced.at(digest);
}

NativeTensorEndpointV3
endpoint(std::string producer,
         std::string consumer,
         std::string endpointDigest)
{
  NativeTensorEndpointV3 value;
  value.producerNamespace = "/provider/0";
  value.requester = "/requester";
  value.requestId = "/request/1";
  value.attempt = 1;
  value.planDigest = digest('b');
  value.groupId = "group-0";
  value.groupEpoch = "epoch-0";
  value.operation = "PIPELINE";
  value.sourceKind = "ROLE";
  value.producerRole = std::move(producer);
  value.consumerRole = std::move(consumer);
  value.consumerRoles = {value.consumerRole};
  value.tensorId = "activation";
  value.tensorDigest = digest('c');
  value.layoutDigest = digest('d');
  value.targetLayoutDigest = value.layoutDigest;
  value.segmentCount = 1;
  value.manifestDigest = digest('e');
  value.securityProfile = "NDNSF_DATA_V1";
  value.noProgressDeadlineMs = 1000;
  value.hardDeadlineMs = 5000;
  value.endpointDigest = std::move(endpointDigest);
  certifyNamingEndpoint(value);
  return value;
}

NativeSelectionProjectionV3
projection(std::string provider, std::string role, bool terminal)
{
  NativeSelectionProjectionV3 value;
  value.provider = std::move(provider);
  value.requestId = "/request/1";
  value.attempt = 1;
  value.planCoreDigest = digest('a');
  value.planDigest = digest('b');
  value.ackClosedDigest = digest('c');
  value.offerDigest = digest('d');
  value.securityPolicySnapshotDigest = digest('e');
  value.deadlineMs = 5000;
  value.selectedRole.role = role;
  value.selectedRole.selectedRole = role;
  value.executionRole.roleId = role;
  value.dataflow.requestId = value.requestId;
  value.dataflow.attempt = value.attempt;
  value.dataflow.planDigest = value.planDigest;
  value.dataflow.role = role;
  value.dataflow.terminalResponseOwner = terminal;
  value.deviceBinding.provider = value.provider;
  value.deviceBinding.role = role;
  return value;
}

std::vector<NativeSelectionProjectionV3>
validProjectionSet()
{
  auto source = projection("/provider/0", "S0R0", false);
  auto sink = projection("/provider/1", "S1R0", true);
  const auto edge = endpoint("S0R0", "S1R0", digest('f'));
  source.dataflow.mayPublish.push_back(edge);
  sink.dataflow.mustFetch.push_back(edge);
  return {source, sink};
}

} // namespace

BOOST_AUTO_TEST_CASE(NativeV3ProjectionDecodesCompleteSingleRoleContract)
{
  const auto value = parseProjection(projectionJson());
  BOOST_CHECK_EQUAL(value.selectedRole.selectedRole, "S0R0");
  BOOST_CHECK_EQUAL(value.executionRole.roleId, "S0R0");
  BOOST_CHECK_EQUAL(value.dataflow.role, "S0R0");
  BOOST_CHECK(value.dataflow.terminalResponseOwner);
  BOOST_CHECK_EQUAL(value.deviceBinding.mode, "CPU");
  BOOST_CHECK_EQUAL(value.requestContractDigest, digest('9'));
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionParsesAndBindsNativePostprocess)
{
  auto wire = projectionJson(1, {}, "CPU", {}, false, true);
  const std::vector<std::pair<std::string, std::string>> replacements{
    {"\"layer_end\":4", "\"layer_end\":0"},
    {"\"role_kind\":\"PIPELINE_RANGE\"", "\"role_kind\":\"COMPONENT_SET\""},
    {"\"protection_epoch\":\"plaintext-v1\"",
     "\"protection_epoch\":\"plaintext-v1\",\"merge_kind\":\"NATIVE_POSTPROCESS\","
     "\"postprocess_identity\":\"YOLO26n-canonical-detection-rows\","
     "\"postprocess_output_name\":\"y\","
     "\"postprocess_confidence_threshold\":0.001,"
     "\"postprocess_sort\":\"confidence-desc,class-asc,xyxy-asc\""},
  };
  for (const auto& [from, to] : replacements) {
    BOOST_REQUIRE_NE(wire.find(from), std::string::npos);
    for (auto pos = wire.find(from); pos != std::string::npos;
         pos = wire.find(from, pos + to.size())) {
      wire.replace(pos, from.size(), to);
    }
  }
  NativeSelectionProjectionV3 value;
  BOOST_REQUIRE_NO_THROW(value = parseProjection(wire));
  BOOST_CHECK_EQUAL(value.assembly.roleKind, "COMPONENT_SET");
  BOOST_CHECK_EQUAL(value.executionRole.layerEnd, 0);
  BOOST_CHECK_EQUAL(value.assembly.mergeKind, "NATIVE_POSTPROCESS");
  BOOST_CHECK_EQUAL(value.assembly.postprocessOutputName, "y");
  BOOST_CHECK_EQUAL(value.assembly.postprocessConfidenceThreshold, .001);

  auto mismatched = wire;
  const std::string outputName = "\"postprocess_output_name\":\"y\"";
  const auto output = mismatched.find(outputName);
  BOOST_REQUIRE_NE(output, std::string::npos);
  mismatched.replace(output, outputName.size(),
                     "\"postprocess_output_name\":\"other\"");
  BOOST_CHECK_THROW(parseProjection(mismatched), std::invalid_argument);

  const std::string threshold = "\"postprocess_confidence_threshold\":0.001";
  const std::string invalid = "\"postprocess_confidence_threshold\":2.0";
  for (auto pos = wire.find(threshold); pos != std::string::npos;
       pos = wire.find(threshold, pos + invalid.size())) {
    wire.replace(pos, threshold.size(), invalid);
  }
  BOOST_CHECK_THROW(parseProjection(wire), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionNeverTakesRootAuthorityFromJson)
{
  auto wire = projectionJson();
  wire.insert(1, "\"canonicalArtifactName\":\"/untrusted/camel\","
                 "\"canonical_artifact_name\":\"/untrusted/snake\",");
  BOOST_CHECK(parseProjection(wire).canonicalArtifactName.empty());
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionBindsStreamedGenerationContract)
{
  auto multiTransfer = streamingProjectionJson();
  const auto stride = multiTransfer.find("\"streaming_operation_stride\":1");
  BOOST_REQUIRE_NE(stride, std::string::npos);
  multiTransfer.replace(stride, std::string("\"streaming_operation_stride\":1").size(),
                        "\"streaming_operation_stride\":3");
  BOOST_CHECK_EQUAL(parseProjection(multiTransfer).plan.streamingOperationStride, 3);
  const auto value = parseProjection(streamingProjectionJson());
  BOOST_CHECK(value.generationContract.enabled);
  BOOST_CHECK_EQUAL(value.generationContract.maxGeneratedTokens, 8);
  BOOST_CHECK_EQUAL(value.generationContract.stateInputNames.size(), 3);
  BOOST_CHECK_EQUAL(value.plan.streamingOperationStride, 1);
  BOOST_REQUIRE_EQUAL(value.plan.dependencies.size(), 1);
  BOOST_CHECK_EQUAL(value.plan.dependencies.front().operationKind,
                    "TOKEN_FEEDBACK");

  auto missing = streamingProjectionJson();
  const auto begin = missing.find("\"generation_contract\"");
  const auto end = missing.find("\"group_capability_v1\"", begin);
  BOOST_REQUIRE_NE(begin, std::string::npos);
  BOOST_REQUIRE_NE(end, std::string::npos);
  missing.erase(begin, end - begin);
  BOOST_CHECK_THROW(parseProjection(missing), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeGenerationBudgetAccepts1025AndRetainsWireBounds)
{
  NativeJson options{{"useCache", true}, {"outputMode", "TOKEN_STREAMING"},
    {"maxNewTokens", 64}, {"tokenizerDigest", digest('8')},
    {"eosTokenIds", NativeJson::array({2})}};
  const auto decodeOptions = [](const NativeJson& value) {
    const auto wire = value.dump();
    return nativeGenerationFromOptions({wire.begin(), wire.end()}, std::string(32, 'a'));
  };
  const auto samplingDigest = decodeOptions(options).samplingDigest;
  auto full = options;
  full["outputMode"] = "FULL";
  const auto final = decodeOptions(full);
  BOOST_CHECK_EQUAL(final.mode, "TOKEN_FINAL");
  BOOST_CHECK_EQUAL(final.samplingDigest, samplingDigest);
  auto budget = final;
  budget.maxGeneratedTokens = 2;
  budget.eosTokenIds = {2};
  NativeJson answer{{"schema", "NDNSF-DI-FINAL-V1"}, {"requestId", "/request"},
    {"generationId", budget.generationId}, {"text", "a"}, {"finishHint", "EOS"},
    {"finishReason", "eos"}, {"tokenIds", {1, 2}}, {"generatedTokens", 2}};
  BOOST_CHECK(matchesNativeGenerationResult(answer, "/request", budget));
  BOOST_CHECK(!matchesNativeGenerationResult(answer, "/other", budget));
  for (const auto& mutation : std::vector<NativeJson>{
         {{"generationId", std::string(32, 'b')}}, {{"generatedTokens", 3}},
         {{"tokenIds", {1, 1, 2}}, {"generatedTokens", 3}}, {{"tokenIds", {2, 1}}},
         {{"finishReason", "max_tokens"}}, {{"tokenIds", {1}}, {"generatedTokens", 1}}}) {
    auto altered = answer;
    altered.update(mutation);
    BOOST_CHECK(!matchesNativeGenerationResult(altered, "/request", budget));
  }
  auto finalWire = nativeParseJson(streamingProjectionJson());
  auto& sealed = finalWire["generation_contract"];
  sealed["mode"] = final.mode;
  sealed["generation_id"] = final.generationId;
  BOOST_CHECK_EQUAL(parseProjection(finalWire.dump()).generationContract.mode, "TOKEN_FINAL");
  sealed["committed_prefix_token_ids"] = NativeJson::array({1});
  BOOST_CHECK_THROW(parseProjection(finalWire.dump()), std::invalid_argument);
  sealed["committed_prefix_token_ids"] = NativeJson::array();
  sealed["generation_id"] = "";
  BOOST_CHECK_THROW(parseProjection(finalWire.dump()), std::invalid_argument);
  for (const auto budget : {1, 64, 1024, 1025}) {
    BOOST_TEST_CONTEXT("generation budget=" << budget) {
      options["maxNewTokens"] = budget;
      const auto generation = decodeOptions(options);
      BOOST_CHECK_EQUAL(generation.maxGeneratedTokens, budget);
      BOOST_CHECK_EQUAL(generation.samplingDigest, samplingDigest);
      auto wire = nativeParseJson(streamingProjectionJson());
      wire["generation_contract"]["max_generated_tokens"] = budget;
      const auto projection = parseProjection(wire.dump());
      BOOST_CHECK_EQUAL(projection.generationContract.maxGeneratedTokens, budget);
      BOOST_CHECK_EQUAL(parseProjection(nativeSelectionProjectionV3ToJson(projection))
                          .generationContract.maxGeneratedTokens, budget);
    }
  }
  for (const auto budget : {0, 1026}) {
    options["maxNewTokens"] = budget;
    BOOST_CHECK_THROW(decodeOptions(options), std::invalid_argument);
    auto wire = nativeParseJson(streamingProjectionJson());
    wire["generation_contract"]["max_generated_tokens"] = budget;
    BOOST_CHECK_THROW(parseProjection(wire.dump()), std::invalid_argument);
    auto projection = parseProjection(streamingProjectionJson());
    projection.generationContract.maxGeneratedTokens = budget;
    BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(projection, projection.provider, 0),
                      std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionBindsRoleLocalConversationReference)
{
  const auto value = parseProjection(conversationProjectionJson());
  BOOST_REQUIRE(value.conversationStateReference);
  BOOST_REQUIRE(value.conversationTurnBinding);
  BOOST_CHECK_EQUAL(value.conversationStateReference->roleName, "S0R0");
  BOOST_CHECK_EQUAL(value.conversationStateReference->contextEpoch, 2);
  BOOST_CHECK_EQUAL(value.conversationStateReference->roleReceiptDigest,
                    digest('4'));
  BOOST_CHECK_EQUAL(value.conversationTurnBinding->successorContextEpoch, 3);

  auto wrongRole = conversationProjectionJson();
  const auto role = wrongRole.find("\"role_name\":\"S0R0\"");
  BOOST_REQUIRE_NE(role, std::string::npos);
  wrongRole.replace(role, std::string("\"role_name\":\"S0R0\"").size(),
                    "\"role_name\":\"S1R0\"");
  BOOST_CHECK_THROW(parseProjection(wrongRole), std::invalid_argument);

  auto invalidReceipt = conversationProjectionJson();
  const auto receipt = invalidReceipt.find(digest('4'));
  BOOST_REQUIRE_NE(receipt, std::string::npos);
  invalidReceipt.replace(receipt, digest('4').size(), "not-a-digest");
  BOOST_CHECK_THROW(parseProjection(invalidReceipt), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeRequestContractDigestBindsExactPayload)
{
  const std::string prompt = "prompt";
  const ndn::Buffer payload(
    reinterpret_cast<const std::uint8_t*>(prompt.data()), prompt.size());
  const auto expected = std::string("sha256:") +
    "cf07194ee232eb531e15f690000d19846dea69cf05504782658afcfacb9228a2";
  BOOST_CHECK(nativeRequestContractDigestMatches(expected, payload));

  auto changed = payload;
  changed.back() ^= 0x01;
  BOOST_CHECK(!nativeRequestContractDigestMatches(expected, changed));
  BOOST_CHECK(!nativeRequestContractDigestMatches(digest('A'), payload));
  BOOST_CHECK(!nativeRequestContractDigestMatches("", payload));
}

BOOST_AUTO_TEST_CASE(NativeV3ProtectedProjectionRequiresExactGrantBinding)
{
  auto missing = projectionJson();
  const auto plaintext = std::string("\"protection_epoch\":\"plaintext-v1\"");
  const auto protectedEpoch = std::string(
    "\"protection_epoch\":\"policy-epoch-7\"");
  for (auto pos = missing.find(plaintext); pos != std::string::npos;
       pos = missing.find(plaintext, pos + protectedEpoch.size())) {
    missing.replace(pos, plaintext.size(), protectedEpoch);
  }
  BOOST_CHECK_THROW(parseProjection(missing), std::invalid_argument);

  auto bound = missing;
  const auto insertion = bound.find("\"group_capability_v1\"");
  BOOST_REQUIRE(insertion != std::string::npos);
  bound.insert(insertion,
    "\"grant_binding\":{\"attempt\":1,"
    "\"grant_digest\":\"" + digest('9') + "\","
    "\"grant_name\":\"/authority/grants/request-1/provider-0\","
    "\"plan_core_digest\":\"" + digest('a') + "\","
    "\"protection_epoch\":\"policy-epoch-7\","
    "\"provider\":\"/provider/0\","
    "\"request_id\":\"/request/1\","
    "\"security_policy_snapshot_digest\":\"" + digest('a') + "\"},");
  const auto value = parseProjection(bound);
  BOOST_CHECK(value.hasGrantBinding);
  BOOST_CHECK_EQUAL(value.grantName,
                    "/authority/grants/request-1/provider-0");
  BOOST_CHECK_EQUAL(value.grantDigest, digest('9'));
  BOOST_CHECK_EQUAL(value.selectedRole.protectionEpoch, "policy-epoch-7");
}

BOOST_AUTO_TEST_CASE(NativeV3ProtectedRuntimeMustMatchSelectionBeforeExecution)
{
  auto selected = projection("/provider/0", "S0R0", true);
  selected.selectedRole.protectionEpoch = "policy-epoch-7";
  selected.assembly.protectionEpoch = "policy-epoch-7";
  selected.hasGrantBinding = true;
  selected.grantName = "/authority/grants/request-1/provider-0";
  selected.grantDigest = digest('9');
  auto endpointValue = endpoint("S0R0", "S1R0", digest('f'));
  selected.dataflow.mayPublish = {endpointValue};

  ProtectedRuntimeBindingV1 runtimeBinding;
  runtimeBinding.provider = selected.provider;
  runtimeBinding.role = selected.executionRole.roleId;
  runtimeBinding.requestId = selected.requestId;
  runtimeBinding.attempt = selected.attempt;
  runtimeBinding.planCoreDigest = selected.planCoreDigest;
  runtimeBinding.planDigest = selected.planDigest;
  runtimeBinding.securityPolicySnapshotDigest =
    selected.securityPolicySnapshotDigest;
  runtimeBinding.protectionEpoch = selected.selectedRole.protectionEpoch;
  runtimeBinding.grantName = selected.grantName;
  runtimeBinding.grantDigest = selected.grantDigest;
  runtimeBinding.providerBootId = "boot-1";
  runtimeBinding.fencingToken = "fence-1";
  runtimeBinding.revocationSequence = 4;
  runtimeBinding.expiresAtMs = 5000;
  runtimeBinding.mayPublishEndpointDigests = {endpointValue.endpointDigest};
  runtimeBinding.mayPublishConsumerByEndpoint = {
    {endpointValue.endpointDigest, endpointValue.consumerRole}};
  ProtectedRuntime runtime(runtimeBinding);
  // spec181 R002: binding consistency grants no execution authority and the
  // real verification entry fails closed until T002 installs the verifier.
  runtime.verifyBindingConsistency(runtimeBinding, 1000);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::NoGrant);
  BOOST_CHECK_THROW(runtime.verifyGrant(runtimeBinding, 1001),
                    std::runtime_error);

  BOOST_CHECK(!validateProtectedRuntimeBinding(
    selected, runtime, nullptr, "boot-1", "fence-1"));
  BOOST_CHECK_EQUAL(
    *validateProtectedRuntimeBinding(
      selected, runtime, nullptr, "boot-wrong", "fence-1"),
    "DI_PROTECTED_RUNTIME_BINDING_MISMATCH");
}

BOOST_AUTO_TEST_CASE(NativeV3ProtectedRuntimeExcludesApplicationInputProducer)
{
  auto selected = projection("/provider/0", "S0R0", true);
  selected.selectedRole.protectionEpoch = "policy-epoch-7";
  selected.assembly.protectionEpoch = "policy-epoch-7";
  selected.hasGrantBinding = true;
  selected.grantName = "/authority/grants/request-1/provider-0";
  selected.grantDigest = digest('9');
  auto application = endpoint("", "S0R0", digest('f'));
  application.sourceKind = "APPLICATION_INPUT";
  application.operation = "APPLICATION_INPUT";
  application.producerNamespace = application.requester;
  certifyNamingEndpoint(application);
  application.producerRole.clear();
  selected.dataflow.mustFetch = {application};

  ProtectedRuntimeBindingV1 runtimeBinding;
  runtimeBinding.provider = selected.provider;
  runtimeBinding.role = selected.executionRole.roleId;
  runtimeBinding.requestId = selected.requestId;
  runtimeBinding.attempt = selected.attempt;
  runtimeBinding.planCoreDigest = selected.planCoreDigest;
  runtimeBinding.planDigest = selected.planDigest;
  runtimeBinding.securityPolicySnapshotDigest =
    selected.securityPolicySnapshotDigest;
  runtimeBinding.protectionEpoch = selected.selectedRole.protectionEpoch;
  runtimeBinding.grantName = selected.grantName;
  runtimeBinding.grantDigest = selected.grantDigest;
  runtimeBinding.providerBootId = "boot-1";
  runtimeBinding.fencingToken = "fence-1";
  runtimeBinding.expiresAtMs = 5000;
  ProtectedRuntime runtime(runtimeBinding);
  // spec181 R002: binding consistency grants no execution authority and the
  // real verification entry fails closed until T002 installs the verifier.
  runtime.verifyBindingConsistency(runtimeBinding, 1000);
  BOOST_CHECK(runtime.state() == ProtectedRuntimeState::NoGrant);
  BOOST_CHECK_THROW(runtime.verifyGrant(runtimeBinding, 1001),
                    std::runtime_error);

  BOOST_CHECK(!validateProtectedRuntimeBinding(
    selected, runtime, nullptr, "boot-1", "fence-1"));
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionDecodesCertifiedAssemblyRecipe)
{
  const auto value = parseProjection(
    projectionJson(1, {}, "CPU", {}, false, true));
  BOOST_CHECK_EQUAL(value.assembly.canonicalInitializerDigest, digest('e'));
  BOOST_CHECK_EQUAL(value.assembly.nodeIndices.size(), 4);
  BOOST_REQUIRE_EQUAL(value.assembly.expectedInputs.size(), 1);
  BOOST_CHECK_EQUAL(std::get<std::int64_t>(value.assembly.expectedInputs.front().shape.at(1)), 4);
  BOOST_CHECK_EQUAL(value.assembly.precision, "fp32");
  BOOST_CHECK_EQUAL(value.assembly.maxSourceBytes, 4096);

  auto incomplete = projectionJson(1, {}, "CPU", {}, false, true);
  const auto field = incomplete.find("\"canonical_initializer_digest\"");
  BOOST_REQUIRE_NE(field, std::string::npos);
  const auto valueStart = incomplete.find('"', incomplete.find(':', field) + 1);
  const auto valueEnd = incomplete.find('"', valueStart + 1);
  incomplete.replace(valueStart + 1, valueEnd - valueStart - 1, "");
  BOOST_CHECK_THROW(parseProjection(incomplete), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionRejectsMultipleLocalRoles)
{
  BOOST_CHECK_THROW(parseProjection(projectionJson(1, {}, "CPU", {}, true)),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionCompleteEncoderRoundTripsProductionParser)
{
  const auto original = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  const auto wire = nativeSelectionProjectionV3ToJson(original);
  const auto parsed = parseProjection(wire);
  BOOST_CHECK_EQUAL(parsed.planDigest, original.planDigest);
  BOOST_CHECK_EQUAL(parsed.offerDigest, original.offerDigest);
  BOOST_CHECK_EQUAL(parsed.dataflow.dataflowDigest, original.dataflow.dataflowDigest);
  BOOST_CHECK_EQUAL(parsed.deviceBinding.resourceSnapshotDigest, original.deviceBinding.resourceSnapshotDigest);
  BOOST_CHECK(parsed.assembly.expectedInputs.front().shape == original.assembly.expectedInputs.front().shape);
  BOOST_CHECK_EQUAL(nativeSelectionProjectionV3ToJson(parsed), wire);
  auto incomplete = original;
  incomplete.deadlineMs = 0;
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(incomplete), std::invalid_argument);
  incomplete = original;
  incomplete.deviceBinding.offerDigest = digest('9');
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(incomplete), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3CompactAssemblyPreservesCompleteContract)
{
  auto original = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  const auto legacy = nativeSelectionProjectionV3ToJson(original);
  original.compactAssembly = true;
  const auto wire = nativeSelectionProjectionV3ToJson(original);
  const auto value = nativeParseJson(wire);
  BOOST_CHECK(!value.contains("assembly"));
  BOOST_CHECK(value.at("assembly_same_as_role").is_boolean());
  BOOST_CHECK(value.at("assembly_same_as_role").get<bool>());
  BOOST_CHECK_LT(wire.size(), legacy.size());
  const auto decoded = parseProjection(wire);
  BOOST_CHECK(decoded.compactAssembly);
  BOOST_CHECK_EQUAL(decoded.planDigest, original.planDigest);
  BOOST_CHECK_EQUAL(decoded.assembly.recipeDigest, original.assembly.recipeDigest);
  BOOST_CHECK(decoded.assembly.nodeIndices == original.assembly.nodeIndices);
  BOOST_CHECK(decoded.assembly.expectedInputs.front().shape == original.assembly.expectedInputs.front().shape);
  BOOST_CHECK_EQUAL(nativeSelectionProjectionV3ToJson(decoded), wire);
  auto bad = value;
  bad["assembly_same_as_role"] = "true";
  BOOST_CHECK_THROW(parseProjection(nativeCanonicalJson(bad)), std::invalid_argument);
  bad = value; bad["assembly_same_as_role"] = false;
  BOOST_CHECK_THROW(parseProjection(nativeCanonicalJson(bad)), std::invalid_argument);
  bad = value; bad["assembly"] = value.at("roles").at(0);
  BOOST_CHECK_THROW(parseProjection(nativeCanonicalJson(bad)), std::invalid_argument);
  bad = value; bad.erase("assembly_same_as_role");
  BOOST_CHECK_THROW(parseProjection(nativeCanonicalJson(bad)), std::invalid_argument);
  bad = value; bad["roles"].push_back(value.at("roles").at(0));
  BOOST_CHECK_THROW(parseProjection(nativeCanonicalJson(bad)), std::invalid_argument);
  bad = value; bad["roles"] = NativeJson::array();
  BOOST_CHECK_THROW(parseProjection(nativeCanonicalJson(bad)), std::invalid_argument);
  auto mismatch = original;
  mismatch.assembly.layerEnd += 1;
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(mismatch), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3FixedRoleStorageKeepsIdentityAndWireContract)
{
  auto projection = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  projection.compactAssembly = true;
  const auto before = nativeSelectionProjectionV3ToJson(projection);
  const auto nodes = projection.selectedRole.nodeIndices;
  const auto inputs = projection.selectedRole.expectedInputs.front().shape;
  const auto owner = projection.shareFixedRoleStorage();
  BOOST_REQUIRE(owner);
  BOOST_CHECK(projection.selectedRole.nodeIndices.empty());
  BOOST_CHECK(projection.assembly.nodeIndices.empty());
  BOOST_CHECK(projection.selectedRoleContract().nodeIndices == nodes);
  BOOST_CHECK(projection.assemblyContract().expectedInputs.front().shape == inputs);
  BOOST_CHECK_EQUAL(&projection.selectedRoleContract(), owner.get());
  BOOST_CHECK_EQUAL(&projection.assemblyContract(), owner.get());
  BOOST_CHECK_EQUAL(nativeSelectionProjectionV3ToJson(projection), before);
  auto copy = projection;
  BOOST_CHECK_EQUAL(copy.shareFixedRoleStorage().get(), owner.get());
  copy.requestId = "/request/independent-context";
  BOOST_CHECK_EQUAL(projection.requestId, "/request/1");
  BOOST_CHECK_EQUAL(copy.fixedRoleOwner.get(), owner.get());
  copy = projection;
  copy.executionRole.layerEnd += 1;
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(copy), std::invalid_argument);
  copy = projection;
  copy.provider = "/provider/other";
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(copy), std::invalid_argument);
  copy = projection;
  copy.deviceBinding.role = "wrong-role";
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(copy), std::invalid_argument);
  copy = projection;
  copy.hasGrantBinding = true;
  copy.grantName = "/grant/invalid";
  copy.grantDigest = "invalid-digest";
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(copy), std::invalid_argument);
  copy = projection;
  projection = {};
  BOOST_CHECK(copy.selectedRoleContract().nodeIndices == nodes);

  auto mismatch = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  mismatch.assembly.layerEnd += 1;
  BOOST_CHECK_THROW(mismatch.shareFixedRoleStorage(), std::invalid_argument);
  BOOST_CHECK(!mismatch.fixedRoleOwner);

  auto protectedProjection = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  protectedProjection.selectedRole.protectionEpoch = "policy-epoch-7";
  protectedProjection.assembly.protectionEpoch = "policy-epoch-7";
  protectedProjection.hasGrantBinding = true;
  protectedProjection.grantName = "/authority/grants/request-1/provider-0";
  protectedProjection.grantDigest = digest('9');
  const auto protectedWire = nativeSelectionProjectionV3ToJson(protectedProjection);
  protectedProjection.shareFixedRoleStorage();
  BOOST_CHECK_EQUAL(nativeSelectionProjectionV3ToJson(protectedProjection), protectedWire);
  protectedProjection.grantDigest = "invalid-digest";
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(protectedProjection), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeAssemblyJsonMatcherPreservesWireFieldIdentity)
{
  auto projection = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  auto role = projection.selectedRoleContract();
  role.expectedInputs = {{"input", "float32", {std::int64_t(-1), std::string("sequence")}}};
  role.expectedOutputs = {{"output", "float32", {std::int64_t(1), std::int64_t(8)}}};
  role.nodeIndices = {0, 3, 9};
  role.maxSourceBytes = 4096;
  role.maxAssembledBytes = 8192;
  role.maxNodes = 16;
  const auto value = nativeAssemblyJson(role);
  const auto before = detail::fixedAssignmentWork();
  BOOST_CHECK(nativeAssemblyJsonMatches(role, value));
  for (auto it = value.begin(); it != value.end(); ++it) {
    auto missing = value;
    missing.erase(it.key());
    BOOST_CHECK_MESSAGE(!nativeAssemblyJsonMatches(role, missing), it.key());
    auto changed = value;
    changed[it.key()] = nullptr;
    BOOST_CHECK_MESSAGE(!nativeAssemblyJsonMatches(role, changed), it.key());
  }
  auto changed = value;
  changed["extra"] = true;
  BOOST_CHECK(!nativeAssemblyJsonMatches(role, changed));
  changed = value;
  changed["rank"] = double(role.rank);
  BOOST_CHECK(!nativeAssemblyJsonMatches(role, changed));
  changed = value;
  changed["expected_inputs"][0]["shape"][0] = std::numeric_limits<std::uint64_t>::max();
  BOOST_CHECK(!nativeAssemblyJsonMatches(role, changed));
  changed = value;
  changed["expected_inputs"][0]["extra"] = true;
  BOOST_CHECK(!nativeAssemblyJsonMatches(role, changed));
  changed = value;
  changed["expected_outputs"][0]["shape"][1] = 7;
  BOOST_CHECK(!nativeAssemblyJsonMatches(role, changed));
  changed = value;
  changed["node_indices"][1] = 4;
  BOOST_CHECK(!nativeAssemblyJsonMatches(role, changed));
  changed = value;
  changed["resource_envelope"]["maxNodes"] = 17;
  BOOST_CHECK(!nativeAssemblyJsonMatches(role, changed));
  role.postprocessConfidenceThreshold = -0.0;
  changed = value;
  changed["postprocess_confidence_threshold"] = 0.0;
  BOOST_CHECK(!nativeAssemblyJsonMatches(role, changed));
  changed["postprocess_confidence_threshold"] = -0.0;
  BOOST_CHECK(nativeAssemblyJsonMatches(role, changed));
  const auto after = detail::fixedAssignmentWork();
  BOOST_CHECK_EQUAL(after.roleEncodes, before.roleEncodes);
  for (const auto invalid : {std::numeric_limits<double>::infinity(),
                            -std::numeric_limits<double>::infinity(),
                            std::numeric_limits<double>::quiet_NaN()}) {
    role.postprocessConfidenceThreshold = invalid;
    auto invalidValue = value;
    invalidValue["postprocess_confidence_threshold"] = invalid;
    BOOST_CHECK_THROW(nativeAssemblyJsonMatches(role, invalidValue), std::invalid_argument);
  }
  struct RestoreRounding {
    int previous = std::fegetround();
    ~RestoreRounding() { std::fesetround(previous); }
  } restoreRounding;
  role.postprocessConfidenceThreshold = 0.1;
  auto fractionalValue = value;
  fractionalValue["postprocess_confidence_threshold"] = 0.1;
  for (const auto mode : {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO}) {
    BOOST_REQUIRE_EQUAL(std::fesetround(mode), 0);
    std::string oldFailure;
    try { (void)nativeCanonicalJson(nativeAssemblyJson(role)); }
    catch (const std::invalid_argument& error) { oldFailure = error.what(); }
    if (oldFailure.empty()) BOOST_CHECK(nativeAssemblyJsonMatches(role, fractionalValue));
    else BOOST_CHECK_EXCEPTION(nativeAssemblyJsonMatches(role, fractionalValue), std::invalid_argument,
      [&](const std::invalid_argument& error) { return oldFailure == error.what(); });
  }
  NativePreparedPlanningCache legacyCache;
  BOOST_CHECK(!legacyCache.preparedRoleJson(0));
}

BOOST_AUTO_TEST_CASE(NativeFixedRoleInvocationReusesOwnerWithoutRoleWire)
{
  auto projection = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  const auto coldBefore = detail::fixedAssignmentWork();
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
  const auto coldAfter = detail::fixedAssignmentWork();
  BOOST_CHECK_EQUAL(coldAfter.roleBuilds, coldBefore.roleBuilds + 1);
  BOOST_CHECK_GT(coldAfter.roleEncodes, coldBefore.roleEncodes);
  BOOST_REQUIRE(fixed);
  const auto wire = nativeSelectionInvocationV1ToJson(projection, *fixed);
  const auto root = nativeParseJson(wire);
  BOOST_CHECK_EQUAL(root.at("schema").get<std::string>(), "ndnsf-di-selection-invocation-v1");
  BOOST_CHECK_EQUAL(root.at("fixed_role_ref").get<std::string>(), fixed->digest());
  BOOST_CHECK(!root.contains("roles"));
  BOOST_CHECK(!root.contains("assembly"));
  BOOST_REQUIRE(root.at("execution_role").is_object());
  BOOST_CHECK_EQUAL(root.at("execution_role").size(), 1);
  BOOST_CHECK_EQUAL(root.at("execution_role").at("role_id").get<std::string>(), "S0R0");
  const auto fullRoot = nativeParseJson(nativeSelectionProjectionV3ToJson(projection));
  BOOST_CHECK_EQUAL(fullRoot.at("execution_role").size(), 8);
  BOOST_CHECK_EQUAL(fullRoot.at("execution_role").at("backend").get<std::string>(),
                    fixed->executionRole().backend);
  const auto sourceBefore = detail::fixedAssignmentWork();
  std::istringstream fixedSource(nativeFixedRoleAssignmentV1ToJson(*fixed));
  const auto restoredFixed = nativeFixedRoleAssignmentV1FromJson(fixedSource);
  const auto sourceAfter = detail::fixedAssignmentWork();
  BOOST_CHECK_EQUAL(sourceAfter.sourceEncodes, sourceBefore.sourceEncodes + 1);
  BOOST_CHECK_EQUAL(sourceAfter.sourceParses, sourceBefore.sourceParses + 1);
  BOOST_CHECK_EQUAL(sourceAfter.roleBuilds, sourceBefore.roleBuilds + 1);
  BOOST_CHECK_EQUAL(restoredFixed->digest(), fixed->digest());
  BOOST_CHECK_EQUAL(restoredFixed->executionRole().roleId, projection.executionRole.roleId);
  BOOST_CHECK_EQUAL(restoredFixed->executionRole().stageId, projection.executionRole.stageId);
  BOOST_CHECK_EQUAL(restoredFixed->executionRole().rank, projection.executionRole.rank);
  BOOST_CHECK_EQUAL(restoredFixed->executionRole().layerBegin, projection.executionRole.layerBegin);
  BOOST_CHECK_EQUAL(restoredFixed->executionRole().layerEnd, projection.executionRole.layerEnd);
  BOOST_CHECK_EQUAL(restoredFixed->executionRole().backend, projection.executionRole.backend);
  BOOST_CHECK_EQUAL(restoredFixed->executionRole().adapterId, projection.executionRole.adapterId);
  BOOST_CHECK_EQUAL(restoredFixed->executionRole().adapterVersion, projection.executionRole.adapterVersion);
  BOOST_CHECK_LT(wire.size(), nativeSelectionProjectionV3ToJson(projection).size());
  const auto decode = [&fixed](const NativeJson& value) {
    std::istringstream input(nativeCanonicalJson(value));
    return nativeSelectionInvocationV1FromJson(input, "S0R0", *fixed);
  };
  const auto decoded = decode(root);
  BOOST_CHECK_EQUAL(decoded.fixedRoleOwner.get(), fixed->roleOwner().get());
  const ndn::Buffer invocationPayload(wire.begin(), wire.end());
  const auto fields = parseNativeProviderAssignmentFields(invocationPayload, "S0R0", &decoded);
  BOOST_CHECK_EQUAL(fields.at("executionRequestId"), projection.requestId);
  BOOST_CHECK_EQUAL(fields.at("artifactDigest"), fixed->roleOwner()->artifactDigest);
  NativeModelRunnerSpec preassembled;
  preassembled.role = "S0R0";
  preassembled.metadata["fragmentDigest"] = fixed->roleOwner()->artifactDigest;
  BOOST_CHECK(!validateNativeProviderAssignmentPayload({preassembled}, "S0R0", invocationPayload, &decoded));
  preassembled.metadata["fragmentDigest"] = digest('f');
  BOOST_CHECK_EQUAL(*validateNativeProviderAssignmentPayload({preassembled}, "S0R0", invocationPayload, &decoded),
                    "DI_BINDING_FRAGMENT_MISMATCH");
  BOOST_CHECK_THROW(parseNativeProviderAssignmentFields(invocationPayload, "S0R0"), std::invalid_argument);
  auto foreignContext = decoded;
  foreignContext.requestId = "/request/foreign";
  BOOST_CHECK_THROW(parseNativeProviderAssignmentFields(invocationPayload, "S0R0", &foreignContext),
                    std::invalid_argument);
  BOOST_CHECK(decoded.selectedRole.nodeIndices.empty());
  BOOST_CHECK(decoded.assembly.nodeIndices.empty());
  BOOST_CHECK(decoded.selectedRoleContract().nodeIndices == projection.selectedRole.nodeIndices);
  BOOST_CHECK_EQUAL(nativeSelectionInvocationV1ToJson(decoded, *fixed), wire);
  auto mutableAlias = std::make_shared<NativeSelectionRoleV3>(projection.selectedRole);
  auto aliasedProjection = projection;
  aliasedProjection.fixedRoleOwner = mutableAlias;
  const auto frozenAlias = nativeFixedRoleAssignmentV1FromProjection(aliasedProjection);
  BOOST_CHECK_NE(frozenAlias->roleOwner().get(), mutableAlias.get());
  BOOST_CHECK_EQUAL(frozenAlias->digest(), fixed->digest());
  mutableAlias->nodeIndices.push_back(99);
  BOOST_CHECK(frozenAlias->roleOwner()->nodeIndices == projection.selectedRole.nodeIndices);
  BOOST_CHECK_EQUAL(nativeSelectionInvocationV1ToJson(projection, *frozenAlias), wire);
  auto current = projection;
  current.requestId = "/request/2";
  current.dataflow.requestId = current.requestId;
  const auto workBefore = detail::fixedAssignmentWork();
  std::istringstream nextInput(nativeSelectionInvocationV1ToJson(current, *fixed));
  const auto next = nativeSelectionInvocationV1FromJson(nextInput, "S0R0", *fixed);
  const auto workAfter = detail::fixedAssignmentWork();
  BOOST_CHECK_EQUAL(workAfter.placementBuilds, workBefore.placementBuilds);
  BOOST_CHECK_EQUAL(workAfter.roleBuilds, workBefore.roleBuilds);
  BOOST_CHECK_EQUAL(workAfter.roleEncodes, workBefore.roleEncodes);
  BOOST_CHECK_EQUAL(workAfter.sourceEncodes, workBefore.sourceEncodes);
  BOOST_CHECK_EQUAL(workAfter.sourceParses, workBefore.sourceParses);
  BOOST_CHECK_EQUAL(next.requestId, "/request/2");
  BOOST_CHECK_EQUAL(next.fixedRoleOwner.get(), decoded.fixedRoleOwner.get());

  // A factory running on a different executor must not inflate this
  // request thread's work. Join before examining the worker's results.
  detail::FixedAssignmentWork workerBefore, workerAfter;
  std::exception_ptr workerFailure;
  std::thread worker([&] {
    try {
      workerBefore = detail::fixedAssignmentWork();
      const auto workerFixed = nativeFixedRoleAssignmentV1FromProjection(projection);
      workerAfter = detail::fixedAssignmentWork();
    }
    catch (...) { workerFailure = std::current_exception(); }
  });
  worker.join();
  if (workerFailure) std::rethrow_exception(workerFailure);
  BOOST_CHECK_EQUAL(workerAfter.roleBuilds, workerBefore.roleBuilds + 1);
  BOOST_CHECK_GT(workerAfter.roleEncodes, workerBefore.roleEncodes);
  const auto parentAfter = detail::fixedAssignmentWork();
  BOOST_CHECK_EQUAL(parentAfter.placementBuilds, workAfter.placementBuilds);
  BOOST_CHECK_EQUAL(parentAfter.roleBuilds, workAfter.roleBuilds);
  BOOST_CHECK_EQUAL(parentAfter.roleEncodes, workAfter.roleEncodes);
  BOOST_CHECK_EQUAL(parentAfter.sourceEncodes, workAfter.sourceEncodes);
  BOOST_CHECK_EQUAL(parentAfter.sourceParses, workAfter.sourceParses);

  auto bad = root;
  bad["fixed_role_ref"] = digest('f');
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["execution_role"]["backend"] = "CPU";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["execution_role"]["role_id"] = "foreign";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["execution_role"] = "S0R0";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["execution_role"]["role_id"] = 1;
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  auto changedExecution = projection;
  changedExecution.executionRole.backend = "foreign";
  BOOST_CHECK_THROW(nativeSelectionInvocationV1ToJson(changedExecution, *fixed), std::invalid_argument);
  bad = root;
  bad["provider"] = "/provider/other";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["roles"] = NativeJson::array();
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["schema_version"] = "1";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  for (const auto version : {std::uint64_t{2}, std::uint64_t{4294967297}}) {
    bad = root;
    bad["schema_version"] = version;
    BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  }
  bad = root;
  bad["request_id"] = "/request/foreign-context";
  // The flow header now derives its request binding from the invocation.
  // Reusing a fixed assignment for another valid request is intentional.
  BOOST_CHECK_EQUAL(decode(bad).dataflow.requestId, "/request/foreign-context");
  bad["request_id"] = "";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  BOOST_CHECK_THROW(parseProjection(wire), std::invalid_argument);
  auto foreignProjection = projection;
  foreignProjection.provider = "/provider/other";
  foreignProjection.deviceBinding.provider = foreignProjection.provider;
  const auto foreignFixed = nativeFixedRoleAssignmentV1FromProjection(foreignProjection);
  BOOST_CHECK_NE(foreignFixed->digest(), fixed->digest());
  std::istringstream foreignInput(wire);
  BOOST_CHECK_THROW(nativeSelectionInvocationV1FromJson(foreignInput, "S0R0", *foreignFixed),
                    std::invalid_argument);
  current = projection;
  current.assembly.layerEnd += 1;
  BOOST_CHECK_THROW(nativeSelectionInvocationV1ToJson(current, *fixed), std::invalid_argument);

  auto protectedProjection = projection;
  protectedProjection.selectedRole.protectionEpoch = "policy-epoch-7";
  protectedProjection.assembly.protectionEpoch = "policy-epoch-7";
  protectedProjection.hasGrantBinding = true;
  protectedProjection.grantName = "/authority/grants/request-1/provider-0";
  protectedProjection.grantDigest = digest('9');
  const auto protectedFixed = nativeFixedRoleAssignmentV1FromProjection(protectedProjection);
  std::istringstream protectedInput(nativeSelectionInvocationV1ToJson(protectedProjection, *protectedFixed));
  const auto protectedDecoded = nativeSelectionInvocationV1FromJson(protectedInput, "S0R0", *protectedFixed);
  BOOST_CHECK_EQUAL(protectedDecoded.fixedRoleOwner.get(), protectedFixed->roleOwner().get());
  protectedProjection.grantDigest = "invalid-digest";
  BOOST_CHECK_THROW(nativeSelectionInvocationV1ToJson(protectedProjection, *protectedFixed), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeFixedRoleCacheScopesIdentityReplacementAndLifetime)
{
  const auto projection = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
  NativeFixedRoleAssignmentCache cache(1);
  auto statistics = std::make_shared<NativeWorkStatistics>();
  std::weak_ptr<NativeWorkStatistics> weakStatistics = statistics;
  BOOST_CHECK(!cache.find("/user/A", "/service", fixed->provider(), "S0R0",
                          fixed->digest(), statistics));
  const auto installed = cache.remember("/user/A", "/service", fixed, statistics);
  BOOST_CHECK_EQUAL(installed.get(), fixed.get());
  BOOST_CHECK_EQUAL(cache.find("/user/A", "/service", fixed->provider(), "S0R0",
                                fixed->digest(), statistics).get(), fixed.get());
  BOOST_CHECK_EQUAL(cache.findMatching("/user/A", "/service", fixed->provider(),
                                      projection.selectedRole, statistics).get(), fixed.get());
  BOOST_CHECK_EQUAL(cache.findMatching("/user/A", "/service", projection, statistics).get(),
                    fixed.get());
  const auto observed = statistics->snapshot();
  BOOST_CHECK(observed.complete);
  BOOST_CHECK_EQUAL(observed.activeSpans, 0U);
  BOOST_CHECK_EQUAL(observed.counts.count("fixedRole.cacheEntriesErased"), 0U);
  BOOST_CHECK_EQUAL(observed.phases.at("fixed-cache-lookup").calls, 4U);
  BOOST_CHECK(observed.phases.at("fixed-cache-lookup").kind == NativeWorkKind::LOCAL);
  BOOST_CHECK_EQUAL(observed.phases.at("fixed-cache-lock").calls, 5U);
  BOOST_CHECK(observed.phases.at("fixed-cache-lock").kind == NativeWorkKind::WAIT);
  statistics.reset();
  BOOST_CHECK(weakStatistics.expired());
  BOOST_CHECK_EQUAL(cache.find("/user/A", "/service", fixed->provider(), "S0R0", fixed->digest()).get(), fixed.get());
  BOOST_CHECK_EQUAL(cache.findMatching("/user/A", "/service", fixed->provider(), projection.selectedRole).get(), fixed.get());
  BOOST_CHECK(!cache.find("/user/B", "/service", fixed->provider(), "S0R0", fixed->digest()));
  BOOST_CHECK(!cache.find("/user/A", "/foreign-service", fixed->provider(), "S0R0", fixed->digest()));
  BOOST_CHECK(!cache.find("/user/A", "/service", "/provider/foreign", "S0R0", fixed->digest()));
  BOOST_CHECK(!cache.find("/user/A", "/service", fixed->provider(), "S0R0", digest('f')));
  const auto duplicate = nativeFixedRoleAssignmentV1FromProjection(projection);
  BOOST_CHECK_EQUAL(cache.remember("/user/A", "/service", duplicate).get(), fixed.get());

  auto changed = projection;
  changed.selectedRole.protectionEpoch = "policy-epoch-7";
  changed.assembly.protectionEpoch = "policy-epoch-7";
  changed.hasGrantBinding = true;
  changed.grantName = "/authority/grants/request-1/provider-0";
  changed.grantDigest = digest('9');
  const auto replacement = nativeFixedRoleAssignmentV1FromProjection(changed);
  BOOST_CHECK(!cache.findMatching("/user/A", "/service", fixed->provider(), changed.selectedRole));
  auto replacementStatistics = std::make_shared<NativeWorkStatistics>();
  BOOST_CHECK_EQUAL(cache.remember("/user/A", "/service", replacement,
                                   replacementStatistics).get(), replacement.get());
  BOOST_CHECK_EQUAL(replacementStatistics->snapshot().counts.at(
                      "fixedRole.cacheEntriesErased"), 1U);
  BOOST_CHECK(!cache.find("/user/A", "/service", fixed->provider(), "S0R0", fixed->digest()));
  BOOST_CHECK_EQUAL(installed->digest(), fixed->digest());
  BOOST_CHECK(installed->roleOwner()->nodeIndices == projection.selectedRole.nodeIndices);
  cache.remember("/user/B", "/service", fixed);
  BOOST_CHECK(!cache.find("/user/A", "/service", replacement->provider(), "S0R0", replacement->digest()));
  cache.clear();
  BOOST_CHECK(!cache.find("/user/B", "/service", fixed->provider(), "S0R0", fixed->digest()));
  BOOST_CHECK_EQUAL(installed->roleOwner().get(), fixed->roleOwner().get());

  NativeFixedRoleAssignmentCache expiring(1, std::chrono::milliseconds(1));
  expiring.remember("/user/A", "/service", fixed);
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  auto expiryStatistics = std::make_shared<NativeWorkStatistics>();
  BOOST_CHECK(!expiring.find("/user/A", "/service", fixed->provider(), "S0R0",
                             fixed->digest(), expiryStatistics));
  BOOST_CHECK_EQUAL(expiryStatistics->snapshot().counts.at(
                      "fixedRole.cacheEntriesErased"), 1U);
  BOOST_CHECK_THROW(NativeFixedRoleAssignmentCache(0), std::invalid_argument);
  BOOST_CHECK_THROW(NativeFixedRoleAssignmentCache(1025), std::invalid_argument);
  BOOST_CHECK_THROW(NativeFixedRoleAssignmentCache(1, std::chrono::milliseconds(0)), std::invalid_argument);
  BOOST_CHECK_THROW(cache.remember("", "/service", fixed), std::invalid_argument);
  BOOST_CHECK_THROW(cache.remember("/user/A", "/service", nullptr), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeFixedExecutionTemplateBindsCurrentGenerationWithoutInterfaceWire)
{
  const auto projection = parseProjection(streamingProjectionJson());
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
  const auto root = nativeParseJson(nativeSelectionInvocationV1ToJson(projection, *fixed));
  BOOST_CHECK(!root.at("generation_contract").contains("state_input_names"));
  BOOST_CHECK(!root.at("generation_contract").contains("token_input_name"));
  BOOST_CHECK(!root.at("dependencies").at(0).contains("producers"));
  BOOST_CHECK(!root.at("dataflow").contains("role"));
  BOOST_CHECK(!root.at("dataflow").contains("terminal_response_owner"));
  const auto decode = [&](const NativeJson& value) {
    std::istringstream input(nativeCanonicalJson(value));
    return nativeSelectionInvocationV1FromJson(input, "S0R0", *fixed);
  };
  const auto decoded = decode(root);
  BOOST_CHECK(decoded.generationContract.stateInputNames == projection.generationContract.stateInputNames);
  BOOST_CHECK_EQUAL(decoded.fixedExecutionTemplateOwner.get(), fixed->executionTemplate().get());
  BOOST_CHECK_EQUAL(&decoded.providerOwnership(), &fixed->executionTemplate()->providerByRole);
  auto current = projection;
  current.requestId = current.dataflow.requestId = "/request/next-generation";
  current.plan.dependencies.front().keyScope = "next-token-feedback";
  current.generationContract.samplingSeed = 91;
  BOOST_CHECK(fixed->matchesExecutionTemplate(current));
  const auto next = decode(nativeParseJson(nativeSelectionInvocationV1ToJson(current, *fixed)));
  BOOST_CHECK_EQUAL(next.plan.dependencies.front().keyScope, "next-token-feedback");
  BOOST_CHECK_EQUAL(next.generationContract.samplingSeed, 91);
  BOOST_CHECK_EQUAL(next.fixedExecutionTemplateOwner.get(), decoded.fixedExecutionTemplateOwner.get());
  BOOST_CHECK_EQUAL(nativeFixedRoleAssignmentV1FromProjection(current)->digest(), fixed->digest());
  auto changed = current;
  changed.generationContract.stateInputNames.front() = "foreign-state";
  BOOST_CHECK(!fixed->matchesExecutionTemplate(changed));
  BOOST_CHECK_THROW(nativeSelectionInvocationV1ToJson(changed, *fixed), std::invalid_argument);
  auto bad = root;
  bad["generation_contract"]["token_input_name"] = "foreign-input";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["dependencies"][0]["producers"] = NativeJson::array({"foreign"});
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["dependencies"][0]["key_scope"] = "";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad.erase("generation_contract");
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  NativeFixedRoleAssignmentCache cache(1);
  cache.remember("/user", "/service", fixed);
  BOOST_CHECK_EQUAL(cache.findMatching("/user", "/service", current).get(), fixed.get());
  cache.clear();
  BOOST_CHECK_EQUAL(next.fixedExecutionTemplateOwner.get(), fixed->executionTemplate().get());
  BOOST_CHECK_EQUAL(next.fixedRoleReference, fixed->digest());
  auto differentOwners = projection;
  differentOwners.fixedProviderByRole = {{"S0R0", projection.provider}, {"S1R0", "/provider/peer-1"}};
  const auto withPeer = nativeFixedRoleAssignmentV1FromProjection(differentOwners);
  differentOwners.fixedProviderByRole.at("S1R0") = "/provider/peer-2";
  BOOST_CHECK(!withPeer->matchesExecutionTemplate(differentOwners));
  const auto changedPeer = nativeFixedRoleAssignmentV1FromProjection(differentOwners);
  BOOST_CHECK_NE(changedPeer->digest(), withPeer->digest());
  BOOST_CHECK_EQUAL(withPeer->executionTemplate()->providerByRole.at("S1R0"), "/provider/peer-1");
  cache.remember("/user", "/service", changedPeer);
  BOOST_CHECK_EQUAL(next.fixedExecutionTemplateOwner.get(), fixed->executionTemplate().get());
  BOOST_CHECK_EQUAL(next.fixedRoleReference, fixed->digest());
}

BOOST_AUTO_TEST_CASE(NativeRangeInvocationEnforcesIndependentExpandedByteBound)
{
  // This exercises pre-I/O shape/allocation admission, not authorization.
  // Materialize a separate legacy reference only in this fixture.
  NativeJson binding{{"producer_namespace", "/provider/0"}, {"requester", "/requester"},
    {"group_id", "group-\"line\nquoted"}, {"group_epoch", "epoch"}, {"microbatch", 0},
    {"segment_count", 2}, {"manifest_digest", digest('a')}, {"endpoint_digest", digest('b')},
    {"no_progress_deadline_ms", 1000}, {"hard_deadline_ms", 5000},
    {"prefetch_bundle_bytes", 7000}, {"prefetch_segment_bytes", 4000},
    {"inline_first_segment", true}};
  auto input = binding;
  input.erase("prefetch_bundle_bytes"); input.erase("prefetch_segment_bytes");
  input["tensor_digest"] = digest('c'); input["layout_digest"] = digest('d');
  input["target_layout_digest"] = digest('d');
  NativeJson root{{"schema", "ndnsf-di-selection-invocation-v3"}, {"schema_version", 3},
    {"request_id", "/request"}, {"dependencies", NativeJson::array()},
    {"generation_contract", {{"max_generated_tokens", 32}}},
    {"dataflow", {{"endpoint_range", {{"epoch_count", 33}, {"operation_stride", 3}}},
      {"may_publish", NativeJson::array({binding})},
      {"must_fetch", NativeJson::array({input, binding})},
      {"wait_for", NativeJson::array()}, {"dataflow_digest", digest('e')}}}};
  root = nativeParseJson(nativeCanonicalJson(root));
  const auto expandReference = [](NativeJson current) {
    const auto count = current.at("dataflow").at("endpoint_range").at("epoch_count")
      .get<std::size_t>();
    current["schema"] = "ndnsf-di-selection-invocation-v1";
    current["schema_version"] = 1;
    current["dataflow"].erase("endpoint_range");
    for (const auto* key : {"may_publish", "must_fetch"}) {
      const auto originals = current.at("dataflow").at(key);
      current["dataflow"][key] = NativeJson::array();
      for (const auto& original : originals) {
        const auto repetitions = original.contains("tensor_digest") ? 1 : count;
        for (std::size_t epoch = 0; epoch < repetitions; ++epoch) {
          auto entry = original;
          if (epoch != 0) {
            entry.erase("prefetch_bundle_bytes"); entry.erase("prefetch_segment_bytes");
          }
          current["dataflow"][key].push_back(std::move(entry));
        }
      }
    }
    return nativeCanonicalJson(current).size();
  };
  for (const std::size_t budget : {32U, 128U, 256U, 1025U}) {
    root["generation_contract"]["max_generated_tokens"] = budget;
    root["dataflow"]["endpoint_range"]["epoch_count"] = budget + 1;
    BOOST_REQUIRE_LT(expandReference(root), 4U << 20);
    BOOST_CHECK_NO_THROW(validateNativeSelectionInvocationBindingShapeV1(root));
    auto noSizing = root;
    for (const auto* key : {"may_publish", "must_fetch"}) {
      for (auto& item : noSizing["dataflow"][key]) {
        item.erase("prefetch_bundle_bytes"); item.erase("prefetch_segment_bytes");
      }
    }
    BOOST_REQUIRE_LT(expandReference(noSizing), 4U << 20);
    BOOST_CHECK_NO_THROW(validateNativeSelectionInvocationBindingShapeV1(noSizing));
  }
  const auto epochs = std::size_t{1026};
  const auto base = expandReference(root);
  const auto padding = ((4U << 20) - base) / epochs;
  root["dataflow"]["may_publish"][0]["producer_namespace"] =
    "/provider/0" + std::string(padding, 'x');
  const auto remainder = (4U << 20) - expandReference(root);
  root["request_id"] = "/request" + std::string(remainder, 'x');
  BOOST_REQUIRE_EQUAL(expandReference(root), 4U << 20);
  BOOST_REQUIRE_LT(nativeCanonicalJson(root).size(), 10000U);
  BOOST_CHECK_NO_THROW(validateNativeSelectionInvocationBindingShapeV1(root));
  auto tooLarge = root;
  tooLarge["request_id"] = root.at("request_id").get<std::string>() + "x";
  BOOST_CHECK_EQUAL(expandReference(tooLarge), (4U << 20) + 1);
  BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(tooLarge), std::invalid_argument);
  auto bad = root;
  bad["dataflow"]["may_publish"][0]["manifest_digest"] = "short";
  BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(bad), std::invalid_argument);
  bad = root;
  bad["dataflow"]["endpoint_range"]["operation_stride"] = std::uint64_t{0};
  BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(bad), std::invalid_argument);
  bad = root;
  bad["schema"] = "ndnsf-di-selection-invocation-v4";
  BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(bad), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeFixedTemplateReusesBaseEpochAcrossTokenBudgets)
{
  const auto make = [](std::size_t budget) {
    auto current = parseProjection(streamingProjectionJson());
    current.generationContract.maxGeneratedTokens = budget;
    for (std::size_t epoch = 0; epoch <= budget; ++epoch) {
      auto transfer = endpoint("S0R0", "S0R0", nativePlanningDigest("fetch-" + std::to_string(epoch)));
      transfer.consumerRoles = {"S0R0"};
      transfer.requestId = current.requestId;
      transfer.planDigest = current.planDigest;
      transfer.round = epoch;
      transfer.namingOperationStride = current.generationContract.streamingOperationStride;
      certifyNamingEndpoint(transfer);
      current.dataflow.mustFetch.push_back(transfer);
      transfer.endpointDigest = nativePlanningDigest("publish-" + std::to_string(epoch));
      current.dataflow.mayPublish.push_back(std::move(transfer));
    }
    NativeReadinessPredicateV3 ready;
    ready.mode = "ALL";
    ready.endpointDigests = {current.dataflow.mustFetch.front().endpointDigest};
    current.dataflow.waitFor = {ready};
    return parseProjection(nativeSelectionProjectionV3ToJson(current));
  };
  const auto cold = make(2);
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(cold);
  BOOST_REQUIRE(fixed->executionTemplate()->expandRoleEpochs);
  BOOST_CHECK_EQUAL(fixed->executionTemplate()->dataflow.mustFetch.size(), 1U);
  BOOST_CHECK_EQUAL(fixed->executionTemplate()->dataflow.mayPublish.size(), 1U);
  std::istringstream source(nativeFixedRoleAssignmentV1ToJson(*fixed));
  const auto restored = nativeFixedRoleAssignmentV1FromJson(source);
  BOOST_CHECK(restored->executionTemplate()->expandRoleEpochs);
  BOOST_CHECK_EQUAL(restored->digest(), fixed->digest());
  const auto warm = make(4);
  BOOST_CHECK(restored->matchesExecutionTemplate(warm));
  BOOST_CHECK_EQUAL(nativeFixedRoleAssignmentV1FromProjection(warm)->digest(), fixed->digest());
  const auto wire = nativeParseJson(nativeSelectionInvocationV1ToJson(warm, *restored));
  const auto decode = [&](const NativeJson& value) {
    std::istringstream input(nativeCanonicalJson(value));
    return nativeSelectionInvocationV1FromJson(input, "S0R0", *restored);
  };
  const auto decoded = decode(wire);
  BOOST_REQUIRE_EQUAL(decoded.dataflow.mustFetch.size(), 5U);
  for (const std::size_t budget : {32U, 128U, 256U}) {
    const auto current = make(budget);
    const auto expandedWire = nativeSelectionInvocationV1ToJson(current, *restored);
    const auto compactWire = nativeSelectionInvocationV2ToJson(current, *restored);
    BOOST_CHECK_LT(compactWire.size() * 2, expandedWire.size());
    const auto compact = nativeParseJson(compactWire);
    BOOST_CHECK_EQUAL(compact.at("schema").get<std::string>(), "ndnsf-di-selection-invocation-v2");
    BOOST_REQUIRE(compact.at("dataflow").at("must_fetch").is_object());
    const auto replay = decode(compact);
    BOOST_CHECK_EQUAL(nativeSelectionInvocationV1ToJson(replay, *restored), expandedWire);
    BOOST_CHECK_EQUAL(replay.fixedExecutionTemplateOwner.get(), restored->executionTemplate().get());
    auto malformed = compact;
    auto& bindings = malformed["dataflow"]["must_fetch"];
    const auto field = bindings.at("common").begin();
    bindings["entries"][0][field.key()] = field.value();
    BOOST_CHECK_THROW(decode(malformed), std::invalid_argument);
    malformed = compact;
    malformed["dataflow"]["must_fetch"]["common"]["fixed_role_ref"] = fixed->digest();
    BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(malformed), std::invalid_argument);
    malformed = compact;
    malformed["dataflow"]["must_fetch"]["common"]["producer_namespace"] = std::string(1U << 20, 'x');
    BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(malformed), std::invalid_argument);
    malformed = compact;
    malformed["schema_version"] = 1;
    BOOST_CHECK_THROW(decode(malformed), std::invalid_argument);
  }
  BOOST_REQUIRE_EQUAL(decoded.dataflow.mayPublish.size(), 5U);
  for (std::size_t epoch = 0; epoch < 5; ++epoch) {
    BOOST_CHECK_EQUAL(decoded.dataflow.mustFetch[epoch].round, epoch);
    BOOST_CHECK_EQUAL(decoded.dataflow.mustFetch[epoch].endpointDigest, warm.dataflow.mustFetch[epoch].endpointDigest);
  }
  BOOST_CHECK_EQUAL(decoded.dataflow.waitFor.front().endpointDigests.front(),
                    decoded.dataflow.mustFetch.front().endpointDigest);
  BOOST_CHECK_EQUAL(decoded.fixedExecutionTemplateOwner.get(), restored->executionTemplate().get());
  auto changed = warm;
  changed.dataflow.mustFetch.back().tensorId = "different-interface";
  BOOST_CHECK(!restored->matchesExecutionTemplate(changed));
  changed = warm;
  changed.dataflow.mustFetch.pop_back();
  BOOST_CHECK(!restored->matchesExecutionTemplate(changed));
  auto bad = wire;
  bad["dataflow"]["must_fetch"].erase(4);
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = wire;
  bad["dataflow"]["wait_for"][0][0] = warm.dataflow.mustFetch.back().endpointDigest;
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  const auto irregular = parseProjection(streamingProjectionJson());
  BOOST_CHECK(!nativeFixedRoleAssignmentV1FromProjection(irregular)->executionTemplate()->expandRoleEpochs);
  auto sourceRoot = nativeParseJson(nativeFixedRoleAssignmentV1ToJson(*restored));
  sourceRoot["execution_template"]["expand_role_epochs"] = "true";
  std::istringstream badSource(nativeCanonicalJson(sourceRoot));
  BOOST_CHECK_THROW(nativeFixedRoleAssignmentV1FromJson(badSource), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeFixedTemplateRepeatedInterfacesKeepDistinctSlots)
{
  auto current = parseProjection(projectionJson());
  auto first = endpoint("S0R0", "S0R0", digest('1'));
  first.consumerRoles = {"S0R0"};
  first.planDigest = current.planDigest;
  first.requestId = current.requestId;
  auto second = first;
  second.microbatch = 1;
  second.endpointDigest = digest('2');
  current.dataflow.mustFetch = {first, second};
  NativeReadinessPredicateV3 ready;
  ready.mode = "ALL";
  ready.endpointDigests = {first.endpointDigest, second.endpointDigest};
  current.dataflow.waitFor = {ready};
  // Establish that the pre-existing full V3 path accepts this contract.
  current = parseProjection(nativeSelectionProjectionV3ToJson(current));
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(current);
  std::istringstream source(nativeFixedRoleAssignmentV1ToJson(*fixed));
  const auto restored = nativeFixedRoleAssignmentV1FromJson(source);
  const auto& flow = restored->executionTemplate()->dataflow;
  BOOST_REQUIRE_EQUAL(flow.mustFetch.size(), 2U);
  BOOST_CHECK_NE(flow.mustFetch[0].endpointDigest, flow.mustFetch[1].endpointDigest);
  BOOST_CHECK_EQUAL(flow.waitFor.front().endpointDigests[0], flow.mustFetch[0].endpointDigest);
  BOOST_CHECK_EQUAL(flow.waitFor.front().endpointDigests[1], flow.mustFetch[1].endpointDigest);
  BOOST_CHECK_EQUAL(restored->digest(), fixed->digest());
  std::istringstream invocation(nativeSelectionInvocationV1ToJson(current, *restored));
  const auto decoded = nativeSelectionInvocationV1FromJson(invocation, "S0R0", *restored);
  BOOST_CHECK_EQUAL(decoded.dataflow.mustFetch[0].microbatch, 0U);
  BOOST_CHECK_EQUAL(decoded.dataflow.mustFetch[1].microbatch, 1U);
  BOOST_CHECK_EQUAL(decoded.dataflow.mustFetch[0].endpointDigest, first.endpointDigest);
  BOOST_CHECK_EQUAL(decoded.dataflow.mustFetch[1].endpointDigest, second.endpointDigest);
  BOOST_CHECK_EQUAL(decoded.dataflow.mustFetch[0].producerNamespace, first.producerNamespace);
  BOOST_CHECK_EQUAL(decoded.dataflow.mustFetch[1].producerNamespace, second.producerNamespace);
  BOOST_CHECK_EQUAL(decoded.dataflow.mustFetch[0].requester, first.requester);
  BOOST_CHECK_NE(decoded.dataflow.mustFetch[0].producerNamespace, "/fixed-template");
  BOOST_CHECK_EQUAL(current.dataflow.mustFetch[0].producerNamespace, first.producerNamespace);
  BOOST_CHECK_EQUAL(decoded.fixedExecutionTemplateOwner.get(), restored->executionTemplate().get());
  current.dataflow.mustFetch[0].microbatch = 7;
  current.dataflow.mustFetch[1].microbatch = 8;
  BOOST_CHECK_EQUAL(nativeFixedRoleAssignmentV1FromProjection(current)->digest(), fixed->digest());
}

BOOST_AUTO_TEST_CASE(NativeFixedRoleSourceRoundTripAndServingLifetime)
{
  const auto projection = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
  const auto wire = nativeFixedRoleAssignmentV1ToJson(*fixed);
  const auto root = nativeParseJson(wire);
  BOOST_CHECK_EQUAL(root.size(), 7U);
  BOOST_CHECK_EQUAL(root.at("schema").get<std::string>(), "ndnsf-di-fixed-assignment-v1");
  BOOST_REQUIRE(root.contains("execution_template"));
  BOOST_CHECK_EQUAL(root.at("execution_template").at("dataflow").at("request_id").get<std::string>(),
                    "/fixed-template");
  auto nextRequest = projection;
  nextRequest.requestId = nextRequest.dataflow.requestId = "/request/next";
  const auto nextFixed = nativeFixedRoleAssignmentV1FromProjection(nextRequest);
  BOOST_CHECK_EQUAL(nextFixed->digest(), fixed->digest());
  for (const auto* field : {"request_id", "grant_name", "grant_digest", "group_capability", "deadline_ms"})
    BOOST_CHECK(!root.contains(field));
  const auto decode = [](const NativeJson& value) {
    std::istringstream input(nativeCanonicalJson(value));
    return nativeFixedRoleAssignmentV1FromJson(input);
  };
  const auto restored = decode(root);
  BOOST_CHECK_EQUAL(restored->provider(), fixed->provider());
  BOOST_CHECK_EQUAL(restored->digest(), fixed->digest());
  BOOST_CHECK(nativeSelectionRoleContractsEqualV3(*restored->roleOwner(), *fixed->roleOwner()));
  BOOST_REQUIRE(restored->executionTemplate());
  BOOST_CHECK_EQUAL(restored->executionTemplate()->dataflow.role, projection.executionRole.roleId);
  BOOST_CHECK_EQUAL(restored->executionTemplate()->dataflow.requestId, "/fixed-template");
  BOOST_CHECK_EQUAL(nativeFixedRoleAssignmentV1ToJson(*restored), wire);
  BOOST_CHECK_NE(restored->roleOwner().get(), fixed->roleOwner().get());
  BOOST_CHECK(restored->roleOwner()->expectedInputs.front().shape ==
              fixed->roleOwner()->expectedInputs.front().shape);
  auto symbolicProjection = projection;
  symbolicProjection.selectedRole.expectedInputs.front().shape[1] = std::string("4");
  symbolicProjection.assembly.expectedInputs.front().shape[1] = std::string("4");
  const auto symbolicFixed = nativeFixedRoleAssignmentV1FromProjection(symbolicProjection);
  const auto symbolicRestored = decode(nativeParseJson(nativeFixedRoleAssignmentV1ToJson(*symbolicFixed)));
  BOOST_CHECK(symbolicRestored->roleOwner()->expectedInputs.front().shape ==
              symbolicFixed->roleOwner()->expectedInputs.front().shape);
  BOOST_CHECK_NE(symbolicFixed->digest(), fixed->digest());
  auto bad = root;
  bad["provider"] = "/provider/foreign";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["selected_role"] = "foreign-role";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["digest"] = digest('f');
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["request_id"] = "/stale-request";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["role"]["unknown_fixed_field"] = 1;
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["execution_template"]["dataflow"]["request_id"] = "/stale-request";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["execution_template"]["unknown_fixed_field"] = 1;
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  bad = root;
  bad["schema_version"] = "1";
  BOOST_CHECK_THROW(decode(bad), std::invalid_argument);

  for (const auto version : {std::uint64_t{2}, std::uint64_t{4294967297}}) {
    bad = root;
    bad["schema_version"] = version;
    BOOST_CHECK_THROW(decode(bad), std::invalid_argument);
  }
  NativeFixedRoleAssignmentCache cache(1);
  cache.remember("/user", "/service", fixed);
  auto lease = std::make_shared<int>(1);
  std::weak_ptr<int> weakLease = lease;
  NativeFixedRoleSourceV1 source;
  source.plaintextDigest = nativePlanningDigest(wire);
  const auto sourceName = [&](const std::string& producer, const std::string& category,
                              const std::string& role, char protection) {
    return ndn::Name(producer).append("NDNSF-DI").append(category).append("model")
      .append(ndn_service_framework::makeNamingLabelComponent("fixture-model"))
      .append("ROLE").append(ndn_service_framework::makeNamingLabelComponent(role))
      .append(ndn_service_framework::makeNamingDigestComponent(source.plaintextDigest.substr(7)))
      .append("PROTECTED").append(ndn_service_framework::makeNamingDigestComponent(std::string(64, protection)))
      .append("DATA").toUri();
  };
  source.dataName = sourceName("/user", "assignment", "S0R0", 'a');
  source.plaintextSize = wire.size();
  source.servingLease = lease;
  auto pinned = cache.rememberSource("/user", "/service", *fixed, source);
  BOOST_CHECK_EQUAL(cache.source("/user", "/service", *fixed).get(), pinned.get());
  BOOST_CHECK(!cache.source("/other-user", "/service", *fixed));
  auto duplicate = source;
  duplicate.dataName = sourceName("/user", "assignment", "S0R0", 'b');
  BOOST_CHECK_EQUAL(cache.rememberSource("/user", "/service", *fixed, duplicate).get(), pinned.get());
  for (const auto& invalid : {sourceName("/foreign", "assignment", "S0R0", 'a'),
                              sourceName("/user", "input", "S0R0", 'a'),
                              sourceName("/user", "assignment", "S1R0", 'a')}) {
    auto rejected = source;
    rejected.dataName = invalid;
    BOOST_CHECK_THROW(nativeValidateFixedRoleSourceProducer(rejected, "/user", "S0R0"),
                      std::invalid_argument);
    BOOST_CHECK_THROW(cache.rememberSource("/user", "/service", *fixed, rejected),
                      std::invalid_argument);
    BOOST_CHECK_EQUAL(cache.source("/user", "/service", *fixed).get(), pinned.get());
  }
  auto wrongCommitment = source;
  wrongCommitment.plaintextDigest = digest('f');
  BOOST_CHECK_THROW(nativeValidateFixedRoleSourceProducer(wrongCommitment, "/user", "S0R0"),
                    std::invalid_argument);
  wrongCommitment.servingLease.reset();
  const auto invocation = nativeParseJson(nativeSelectionInvocationV1ToJson(projection, *fixed, pinned.get()));
  std::istringstream requestWire(nativeCanonicalJson(invocation));
  const auto runningRequest = nativeSelectionInvocationV1FromJson(requestWire, "S0R0", *fixed);
  BOOST_CHECK_EQUAL(runningRequest.fixedExecutionTemplateOwner.get(), fixed->executionTemplate().get());
  BOOST_CHECK_EQUAL(invocation.at("fixed_role_source").at("data_name").get<std::string>(), source.dataName);
  BOOST_CHECK_EQUAL(invocation.at("fixed_role_source").size(), 3U);
  duplicate.servingLease.reset();
  source.servingLease.reset();
  lease.reset();
  cache.clear();
  // Clearing shared reuse storage must not change an in-flight request.
  BOOST_CHECK_EQUAL(runningRequest.fixedRoleOwner.get(), fixed->roleOwner().get());
  BOOST_CHECK_EQUAL(runningRequest.fixedExecutionTemplateOwner.get(), fixed->executionTemplate().get());
  BOOST_CHECK_EQUAL(runningRequest.fixedRoleReference, fixed->digest());
  BOOST_CHECK(!cache.source("/user", "/service", *fixed));
  BOOST_CHECK(!weakLease.expired());
  pinned.reset();
  BOOST_CHECK(weakLease.expired());
  source.dataName = "relative-source";
  BOOST_CHECK_THROW(cache.rememberSource("/user", "/service", *fixed, source), std::invalid_argument);
  source.dataName = "/source";
  source.plaintextSize = (4U << 20) + 1;
  BOOST_CHECK_THROW(cache.rememberSource("/user", "/service", *fixed, source), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionPreservesNumericAndSymbolicDimensions)
{
  auto wire = projectionJson(1, {}, "CPU", {}, false, true);
  const std::string before = "\"shape\":[1,4]";
  const std::string after = "\"shape\":[1,\"4\"]";
  std::size_t position = 0;
  while ((position = wire.find(before, position)) != std::string::npos) {
    wire.replace(position, before.size(), after);
    position += after.size();
  }
  const auto parsed = parseProjection(wire);
  const auto& shape = parsed.assembly.expectedInputs.front().shape;
  BOOST_REQUIRE_EQUAL(shape.size(), 2U);
  BOOST_CHECK_EQUAL(std::get<std::int64_t>(shape.at(0)), 1);
  BOOST_CHECK_EQUAL(std::get<std::string>(shape.at(1)), "4");
  const auto encoded = nativeSelectionProjectionV3ToJson(parsed);
  const auto roundTrip = parseProjection(encoded);
  BOOST_CHECK(roundTrip.selectedRole.expectedInputs.front().shape == shape);
  BOOST_CHECK(roundTrip.assembly.expectedInputs.front().shape == shape);
  auto mismatched = parsed;
  mismatched.assembly.expectedInputs.front().shape[1] = std::int64_t{4};
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(mismatched), std::invalid_argument);
  // Equal text is not equal wire identity: roles and assembly must agree on type.
  wire.replace(wire.find(after), after.size(), before);
  BOOST_CHECK_THROW(parseProjection(wire), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeCanonicalIntegerFormattingPreservesBoundaryBytes)
{
  for (const auto value : {std::numeric_limits<std::int64_t>::min(),
                          std::int64_t{-1}, std::int64_t{0}, std::int64_t{1},
                          std::numeric_limits<std::int64_t>::max()}) {
    BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson(value)), std::to_string(value));
  }
  for (const auto value : {std::uint64_t{0}, std::uint64_t{1},
                          std::numeric_limits<std::uint64_t>::max()}) {
    BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson(value)), std::to_string(value));
  }
  const NativeJson value{{"unsigned", std::numeric_limits<std::uint64_t>::max()},
                        {"signed", std::numeric_limits<std::int64_t>::min()},
                        {"values", NativeJson::array({std::int64_t{-1}, std::uint64_t{0}, 1.0, -0.0})}};
  BOOST_CHECK_EQUAL(nativeCanonicalJson(value),
    "{\"signed\":-9223372036854775808,\"unsigned\":18446744073709551615,\"values\":[-1,0,1.0,-0.0]}");
  struct Grouped : std::numpunct<char> {
    char do_thousands_sep() const override { return ','; }
    std::string do_grouping() const override { return "\3"; }
  };
  struct RestoreLocale {
    std::locale previous = std::locale();
    ~RestoreLocale() { std::locale::global(previous); }
  } restore;
  const auto expected = nativeCanonicalJson(value);
  std::locale::global(std::locale(std::locale::classic(), new Grouped));
  BOOST_CHECK_EQUAL(nativeCanonicalJson(value), expected);
}

BOOST_AUTO_TEST_CASE(NativeGeneratedProjectionKeepsOwnedTypedShapes)
{
  auto source = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  const std::vector<std::variant<std::int64_t, std::string>> dimensions{
    std::numeric_limits<std::int64_t>::min(),
    std::numeric_limits<std::int64_t>::max(), std::string("4"),
    std::string("batch\"\\symbol")};
  source.selectedRole.expectedInputs.front().shape = dimensions;
  source.assembly.expectedInputs.front().shape = dimensions;
  const auto wire = nativeSelectionProjectionV3ToJson(source);
  const auto parsed = parseProjection(wire);
  BOOST_CHECK(parsed.selectedRole.expectedInputs.front().shape == dimensions);
  BOOST_CHECK(parsed.assembly.expectedInputs.front().shape == dimensions);
  BOOST_CHECK(source.selectedRole.expectedInputs.front().shape == dimensions);
  source.selectedRole.expectedInputs.front().shape.clear();
  BOOST_CHECK(parsed.selectedRole.expectedInputs.front().shape == dimensions);

  auto value = nativeParseJson(wire);
  // Parsing positive JSON integers changes signedness. This internal path
  // expects the generator's typed values, so restore both role values first
  // and prove the unchanged control succeeds before testing substitutions.
  value["roles"][0] = nativeAssemblyJson(parsed.selectedRole);
  value["assembly"] = nativeAssemblyJson(parsed.assembly);
  BOOST_REQUIRE_NO_THROW(detail::validateNativeSelectionProjectionV3Value(value, parsed));
  for (const auto& invalid : {NativeJson(true), NativeJson(1.0), NativeJson(nullptr),
                             NativeJson(std::numeric_limits<std::uint64_t>::max())}) {
    auto changed = value;
    changed["roles"][0]["expected_inputs"][0]["shape"][0] = invalid;
    BOOST_CHECK_THROW(detail::validateNativeSelectionProjectionV3Value(changed, parsed),
                      std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(NativeGeneratedProjectionEncoderCpuSample)
{
  const auto source = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  const auto expected = nativeSelectionProjectionV3ToJson(source);
  constexpr std::size_t iterations = 512;
  bool identical = true;
  const auto started = std::clock();
  BOOST_REQUIRE(started != std::clock_t(-1));
  for (std::size_t i = 0; i < iterations; ++i) {
    const auto wire = nativeSelectionProjectionV3ToJson(source);
    identical = (wire == expected) && identical;
  }
  const auto ended = std::clock();
  BOOST_REQUIRE(ended != std::clock_t(-1) && ended >= started);
  const auto elapsed = ended - started;
  BOOST_CHECK(identical);
  std::cout << "SPEC199_ENCODER_CPU_SAMPLE iterations=" << iterations
            << " process_cpu_ms=" << (1000.0 * elapsed / CLOCKS_PER_SEC) << '\n';
  std::cout << "SPEC199_ENCODER_WIRE_SAMPLE " << expected << '\n';
}

BOOST_AUTO_TEST_CASE(NativeGeneratedProjectionRejectsSemanticSubstitution)
{
  const auto source = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  BOOST_REQUIRE_NO_THROW(nativeSelectionProjectionV3ToJson(source));
  auto invalid = source;
  invalid.deadlineMs = 0;
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(invalid), std::invalid_argument);
  invalid = source;
  invalid.deviceBinding.offerDigest = digest('9');
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(invalid), std::invalid_argument);
  invalid = source;
  ++invalid.assembly.layerEnd;
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(invalid), std::invalid_argument);
  invalid = source;
  invalid.selectedRole.expectedInputs.front().dtype.clear();
  invalid.assembly.expectedInputs.front().dtype.clear();
  BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(invalid), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeGeneratedProjectionPreservesShapesWithNonClassicLocale)
{
  struct Comma final : std::numpunct<char> {
    char do_decimal_point() const override { return ','; }
  };
  struct RestoreLocale {
    std::locale previous = std::locale();
    ~RestoreLocale() { std::locale::global(previous); }
  } restore;
  auto source = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  source.selectedRole.expectedInputs.front().shape[1] = std::string("4");
  source.assembly.expectedInputs.front().shape[1] = std::string("4");
  const auto expected = nativeSelectionProjectionV3ToJson(source);
  std::locale::global(std::locale(std::locale::classic(), new Comma));
  const auto wire = nativeSelectionProjectionV3ToJson(source);
  BOOST_CHECK_EQUAL(wire, expected);
  const auto parsed = parseProjection(wire);
  BOOST_CHECK(parsed.selectedRole.expectedInputs.front().shape ==
              source.selectedRole.expectedInputs.front().shape);
  BOOST_CHECK(parsed.assembly.expectedInputs.front().shape ==
              source.assembly.expectedInputs.front().shape);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionRejectsNonIntegerDimensions)
{
  for (const auto& shape : {"[true,4]", "[1.0,4]", "[null,4]", "[18446744073709551615,4]"}) {
    auto wire = projectionJson(1, {}, "CPU", {}, false, true);
    const std::string before = "\"shape\":[1,4]";
    const std::string after = std::string("\"shape\":") + shape;
    std::size_t position = 0;
    while ((position = wire.find(before, position)) != std::string::npos) {
      wire.replace(position, before.size(), after);
      position += after.size();
    }
    BOOST_CHECK_THROW(parseProjection(wire), std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionRejectsWrongPlanOrAttempt)
{
  BOOST_CHECK_THROW(parseProjection(projectionJson(2)), std::invalid_argument);
  BOOST_CHECK_THROW(parseProjection(projectionJson(1, digest('9'))),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionRejectsExecutionAssemblySubstitution)
{
  auto wire = projectionJson();
  const auto execution = wire.find("\"execution_role\"");
  BOOST_REQUIRE_NE(execution, std::string::npos);
  const auto layerEnd = wire.find("\"layer_end\":4", execution);
  BOOST_REQUIRE_NE(layerEnd, std::string::npos);
  wire.replace(layerEnd, std::string("\"layer_end\":4").size(),
               "\"layer_end\":5");
  BOOST_CHECK_THROW(parseProjection(wire), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionRejectsInvalidCpuAndDeviceBindings)
{
  BOOST_CHECK_THROW(parseProjection(projectionJson(1, {}, "CPU", "cuda:0")),
                    std::invalid_argument);
  BOOST_CHECK_THROW(parseProjection(projectionJson(1, {}, "SINGLE_DEVICE")),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionSetAcceptsExactAcyclicEndpointCover)
{
  const auto values = validProjectionSet();
  BOOST_CHECK_NO_THROW(validateNativeSelectionProjectionSetV3(values));
}

BOOST_AUTO_TEST_CASE(NativeV3RuntimeEdgesComeOnlyFromSealedRoleDataflow)
{
  auto values = validProjectionSet();
  values[0].plan.dependencies.push_back(NativeDependencySpec{
    {"unrelated"}, {"other"}, "legacy-scope", "/legacy",
    "/legacy/{sessionId}"});
  const auto source = roleSpecFromSelectionProjectionV3(
    values[0], values[0].provider);
  BOOST_REQUIRE_EQUAL(source.outputs.size(), 1);
  BOOST_CHECK(source.inputs.empty());
  BOOST_CHECK(source.outputs.front().declaredByV3);
  BOOST_CHECK_EQUAL(source.outputs.front().scope, "group-0");
  BOOST_CHECK_EQUAL(source.outputs.front().manifestDataName,
                    tensorObjectManifestName(
                      values[0].dataflow.mayPublish.front()));
  BOOST_CHECK_EQUAL(source.outputs.front().maxSegments, 1);
  BOOST_CHECK_EQUAL(source.outputs.front().securityProfile, "NDNSF_DATA_V1");

  const auto sink = roleSpecFromSelectionProjectionV3(
    values[1], values[1].provider);
  BOOST_REQUIRE_EQUAL(sink.inputs.size(), 1);
  BOOST_CHECK(sink.outputs.empty());
  BOOST_CHECK(sink.inputs.front().declaredByV3);
  BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(
                      values[1], "/provider/wrong"),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3GenerationSelectsOnlySealedEpochEndpoints)
{
  auto values = validProjectionSet();
  for (auto& value : values) {
    value.generationContract.enabled = true;
    value.generationContract.maxGeneratedTokens = 1;
    value.generationContract.streamingOperationStride = 4;
  }
  values[0].dataflow.mayPublish.front().round = 1;
  values[1].dataflow.mustFetch.front().round = 1;
  auto finalEndpoint = values[0].dataflow.mayPublish.front();
  finalEndpoint.round = 5;
  // Explicit sealed fixture identities: this case tests selection, not the
  // trusted builder's canonical digest calculation.
  finalEndpoint.endpointDigest = digest('1');
  finalEndpoint.manifestDigest = digest('2');
  values[0].dataflow.mayPublish.push_back(finalEndpoint);
  values[1].dataflow.mustFetch.push_back(finalEndpoint);
  for (auto& value : values) certifyNamingFlow(value);
  finalEndpoint = values[0].dataflow.mayPublish.back();
  for (std::uint64_t epoch = 0; epoch != 2; ++epoch) {
    const auto source = roleSpecFromSelectionProjectionV3(values[0], values[0].provider, epoch);
    const auto sink = roleSpecFromSelectionProjectionV3(values[1], values[1].provider, epoch);
    BOOST_REQUIRE_EQUAL(source.outputs.size(), 1);
    BOOST_REQUIRE_EQUAL(sink.inputs.size(), 1);
    BOOST_CHECK_EQUAL(source.outputs[0].collectiveOperationIndex, 1 + 4 * epoch);
    BOOST_CHECK_EQUAL(source.outputs[0].plannedDataName, sink.inputs[0].plannedDataName);
    BOOST_CHECK_EQUAL(source.outputs[0].endpointDigest, sink.inputs[0].endpointDigest);
    BOOST_CHECK_EQUAL(source.outputs[0].manifestContractDigest, sink.inputs[0].manifestContractDigest);
  }
  const auto prefill = roleSpecFromSelectionProjectionV3(values[0], values[0].provider);
  const auto finalize = roleSpecFromSelectionProjectionV3(values[0], values[0].provider, 1);
  BOOST_CHECK_NE(prefill.outputs[0].plannedDataName, finalize.outputs[0].plannedDataName);
  BOOST_CHECK_NE(prefill.outputs[0].endpointDigest, finalize.outputs[0].endpointDigest);
  auto incomplete = values[0];
  incomplete.dataflow.mayPublish.pop_back();
  BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(incomplete, incomplete.provider, 0), std::invalid_argument);
  auto repeated = values[0];
  repeated.dataflow.mayPublish.push_back(finalEndpoint);
  BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(repeated, repeated.provider, 1), std::invalid_argument);
  BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(values[0], values[0].provider, 2), std::invalid_argument);
  values[0].generationContract.streamingOperationStride = 0;
  BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(values[0], values[0].provider, 0), std::invalid_argument);
  values[0].generationContract.enabled = false;
  BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(values[0], values[0].provider, 1), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3SelectionRoleFactoryReusesValidatedGenerationContract)
{
  auto values = validProjectionSet();
  for (auto& value : values) {
    value.generationContract.enabled = true;
    value.generationContract.maxGeneratedTokens = 1;
    value.generationContract.streamingOperationStride = 4;
  }
  values[0].dataflow.mayPublish.front().round = 1;
  values[1].dataflow.mustFetch.front().round = 1;
  auto finalEndpoint = values[0].dataflow.mayPublish.front();
  finalEndpoint.round = 5;
  finalEndpoint.endpointDigest = digest('1');
  finalEndpoint.manifestDigest = digest('2');
  values[0].dataflow.mayPublish.push_back(finalEndpoint);
  values[1].dataflow.mustFetch.push_back(finalEndpoint);
  for (auto& value : values) certifyNamingFlow(value);

  std::vector<std::uint64_t> preparedRounds;
  NativeSelectionProjectionRoleFactory factory(values[0], values[0].provider,
    [&] (const RoleSpec& spec) { preparedRounds.push_back(spec.outputs.at(0).round); });
  auto statistics = makeNativeWorkStatistics();
  BOOST_REQUIRE(statistics);
  const std::weak_ptr<NativeWorkStatistics> statisticsOwner = statistics;
  const auto factoryPrefill = factory(0, statistics);
  const auto factoryFinalize = factory(1, statistics);
  BOOST_TEST(preparedRounds == std::vector<std::uint64_t>{5}, boost::test_tools::per_element());
  const auto work = statistics->snapshot();
  BOOST_REQUIRE(work.complete);
  BOOST_CHECK_EQUAL(work.activeSpans, 0U);
  BOOST_REQUIRE(work.phases.count("epoch-role-factory-lock"));
  BOOST_REQUIRE(work.phases.count("epoch-role-factory-decode"));
  BOOST_CHECK(work.phases.at("epoch-role-factory-lock").kind == NativeWorkKind::WAIT);
  BOOST_CHECK(work.phases.at("epoch-role-factory-decode").kind == NativeWorkKind::LOCAL);
  BOOST_CHECK_EQUAL(work.phases.at("epoch-role-factory-lock").calls, 2U);
  BOOST_CHECK_EQUAL(work.phases.at("epoch-role-factory-decode").calls, 2U);
  statistics.reset();
  BOOST_CHECK(statisticsOwner.expired());
  const auto directPrefill = roleSpecFromSelectionProjectionV3(
    values[0], values[0].provider, 0);
  const auto directFinalize = roleSpecFromSelectionProjectionV3(
    values[0], values[0].provider, 1);

  BOOST_REQUIRE_EQUAL(factoryPrefill.outputs.size(), 1);
  BOOST_REQUIRE_EQUAL(factoryFinalize.outputs.size(), 1);
  BOOST_CHECK_EQUAL(factoryPrefill.outputs[0].plannedDataName,
                    directPrefill.outputs[0].plannedDataName);
  BOOST_CHECK_EQUAL(factoryPrefill.outputs[0].endpointDigest,
                    directPrefill.outputs[0].endpointDigest);
  BOOST_CHECK_EQUAL(factoryFinalize.outputs[0].plannedDataName,
                    directFinalize.outputs[0].plannedDataName);
  BOOST_CHECK_EQUAL(factoryFinalize.outputs[0].endpointDigest,
                    directFinalize.outputs[0].endpointDigest);
  BOOST_CHECK_NE(factoryPrefill.outputs[0].plannedDataName,
                 factoryFinalize.outputs[0].plannedDataName);
}

BOOST_AUTO_TEST_CASE(NativeV3SelectionRoleFactoryReplaysOutOfOrderEpochsWithoutCache)
{
  auto values = validProjectionSet();
  for (auto& value : values) {
    value.generationContract.enabled = true;
    value.generationContract.maxGeneratedTokens = 1;
    value.generationContract.streamingOperationStride = 4;
  }
  values[0].dataflow.mayPublish.front().round = 1;
  values[1].dataflow.mustFetch.front().round = 1;
  auto finalEndpoint = values[0].dataflow.mayPublish.front();
  finalEndpoint.round = 5;
  finalEndpoint.endpointDigest = digest('1');
  finalEndpoint.manifestDigest = digest('2');
  values[0].dataflow.mayPublish.push_back(finalEndpoint);
  values[1].dataflow.mustFetch.push_back(finalEndpoint);
  for (auto& value : values) certifyNamingFlow(value);
  // A non-empty step template makes the shared owned-steps pointer observable.
  NativeExecutionStepSpec step;
  step.stepId = "step-0";
  step.unitId = values[0].dataflow.role;
  step.operation = "CALL_SUBGRAPH";
  step.artifactEntry = "entry-0";
  values[0].plan.steps.push_back(std::move(step));
  values[0].plan.roles = {values[0].dataflow.role};
  values[0].plan.tensorDegree = 2;
  values[0].plan.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V1;

  const auto checkDirect = [&] (const RoleSpec& actual, std::uint64_t epoch) {
    const auto direct = roleSpecFromSelectionProjectionV3(
      values[0], values[0].provider, epoch);
    BOOST_REQUIRE_EQUAL(direct.outputs.size(), 1U);
    BOOST_REQUIRE_EQUAL(actual.outputs.size(), direct.outputs.size());
    BOOST_REQUIRE_EQUAL(actual.inputs.size(), direct.inputs.size());
    for (std::size_t i = 0; i != actual.outputs.size(); ++i) {
      BOOST_CHECK_EQUAL(actual.outputs[i].plannedDataName,
                        direct.outputs[i].plannedDataName);
      BOOST_CHECK_EQUAL(actual.outputs[i].endpointDigest,
                        direct.outputs[i].endpointDigest);
    }
    for (std::size_t i = 0; i != actual.inputs.size(); ++i) {
      BOOST_CHECK_EQUAL(actual.inputs[i].plannedDataName,
                        direct.inputs[i].plannedDataName);
      BOOST_CHECK_EQUAL(actual.inputs[i].endpointDigest,
                        direct.inputs[i].endpointDigest);
    }
  };

  std::vector<std::uint64_t> preparedRounds;
  NativeSelectionProjectionRoleFactory factory(values[0], values[0].provider,
    [&] (const RoleSpec& spec) { preparedRounds.push_back(spec.outputs.at(0).round); });
  auto statistics = makeNativeWorkStatistics();
  BOOST_REQUIRE(statistics);

  // The first request is out of order. It still performs the one-time epoch-zero
  // validation and shares that step template with the requested epoch.
  const auto firstFinalize = factory(1, statistics);
  // Epoch two is outside the sealed bound, so this repeat is uncached and must
  // re-materialize through the same exact path instead of being rejected.
  const auto repeatedFinalize = factory(1, statistics);
  BOOST_CHECK(firstFinalize.steps == repeatedFinalize.steps);
  checkDirect(firstFinalize, 1);
  checkDirect(repeatedFinalize, 1);

  const auto prefill = factory(0, statistics);
  BOOST_CHECK(prefill.steps == firstFinalize.steps);
  checkDirect(prefill, 0);
  // The epoch-one prefetch stays the single pending slot. This repeat must not
  // wait for that unrelated epoch or launch a second worker.
  const auto repeatedPrefill = factory(0, statistics);
  BOOST_CHECK(repeatedPrefill.steps == prefill.steps);
  checkDirect(repeatedPrefill, 0);
  // This call consumes the prefetched epoch-one RoleSpec without a deep copy.
  const auto prefetchedFinalize = factory(1, statistics);
  BOOST_CHECK(prefetchedFinalize.steps == prefill.steps);
  checkDirect(prefetchedFinalize, 1);
  BOOST_TEST(preparedRounds == std::vector<std::uint64_t>{5},
             boost::test_tools::per_element());

  const auto work = statistics->snapshot();
  BOOST_REQUIRE(work.complete);
  BOOST_CHECK_EQUAL(work.activeSpans, 0U);
  BOOST_REQUIRE(work.phases.count("epoch-role-factory-lock"));
  BOOST_REQUIRE(work.phases.count("epoch-role-factory-decode"));
  BOOST_REQUIRE(work.phases.count("epoch-role-factory-prefetch"));
  BOOST_CHECK(work.phases.at("epoch-role-factory-lock").kind == NativeWorkKind::WAIT);
  BOOST_CHECK(work.phases.at("epoch-role-factory-decode").kind == NativeWorkKind::LOCAL);
  BOOST_CHECK(work.phases.at("epoch-role-factory-prefetch").kind == NativeWorkKind::WAIT);
  BOOST_CHECK_EQUAL(work.phases.at("epoch-role-factory-lock").calls, 5U);
  BOOST_CHECK_EQUAL(work.phases.at("epoch-role-factory-decode").calls, 5U);
  BOOST_CHECK_EQUAL(work.phases.at("epoch-role-factory-prefetch").calls, 1U);
}

BOOST_AUTO_TEST_CASE(NativeV3SelectionRoleFactoryFallsBackAfterFailedPrefetch)
{
  auto values = validProjectionSet();
  for (auto& value : values) {
    value.generationContract.enabled = true;
    value.generationContract.maxGeneratedTokens = 1;
    value.generationContract.streamingOperationStride = 4;
  }
  values[0].dataflow.mayPublish.front().round = 1;
  values[1].dataflow.mustFetch.front().round = 1;
  auto finalEndpoint = values[0].dataflow.mayPublish.front();
  finalEndpoint.round = 5;
  finalEndpoint.endpointDigest = digest('1');
  finalEndpoint.manifestDigest = digest('2');
  values[0].dataflow.mayPublish.push_back(finalEndpoint);
  values[1].dataflow.mustFetch.push_back(finalEndpoint);
  for (auto& value : values) certifyNamingFlow(value);

  std::vector<std::uint64_t> preparedRounds;
  NativeSelectionProjectionRoleFactory factory(values[0], values[0].provider,
    [&] (const RoleSpec& spec) {
      preparedRounds.push_back(spec.outputs.at(0).round);
      throw std::runtime_error("injected prefetch preparation failure");
    });
  auto statistics = makeNativeWorkStatistics();
  BOOST_REQUIRE(statistics);

  const auto prefill = factory(0, statistics);
  // The prefetched epoch-one future carries this preparation failure. A match
  // must discard it and re-materialize epoch one synchronously.
  const auto finalize = factory(1, statistics);
  const auto directPrefill = roleSpecFromSelectionProjectionV3(
    values[0], values[0].provider, 0);
  const auto directFinalize = roleSpecFromSelectionProjectionV3(
    values[0], values[0].provider, 1);
  BOOST_TEST(preparedRounds == std::vector<std::uint64_t>{5},
             boost::test_tools::per_element());
  BOOST_REQUIRE_EQUAL(directPrefill.outputs.size(), 1U);
  BOOST_REQUIRE_EQUAL(directFinalize.outputs.size(), 1U);
  BOOST_REQUIRE_EQUAL(prefill.outputs.size(), directPrefill.outputs.size());
  BOOST_REQUIRE_EQUAL(finalize.outputs.size(), directFinalize.outputs.size());
  BOOST_CHECK_EQUAL(prefill.outputs[0].plannedDataName,
                    directPrefill.outputs[0].plannedDataName);
  BOOST_CHECK_EQUAL(prefill.outputs[0].endpointDigest,
                    directPrefill.outputs[0].endpointDigest);
  BOOST_CHECK_EQUAL(finalize.outputs[0].plannedDataName,
                    directFinalize.outputs[0].plannedDataName);
  BOOST_CHECK_EQUAL(finalize.outputs[0].endpointDigest,
                    directFinalize.outputs[0].endpointDigest);

  const auto work = statistics->snapshot();
  BOOST_REQUIRE(work.complete);
  BOOST_REQUIRE(work.phases.count("epoch-role-factory-prefetch"));
  BOOST_CHECK_EQUAL(work.phases.at("epoch-role-factory-prefetch").calls, 1U);

  // The fallback repeats the exact sealed projection, not a retained copy.
  const auto repeated = factory(1, statistics);
  BOOST_REQUIRE_EQUAL(repeated.outputs.size(), directFinalize.outputs.size());
  BOOST_CHECK_EQUAL(repeated.outputs[0].plannedDataName,
                    directFinalize.outputs[0].plannedDataName);
  BOOST_CHECK_EQUAL(repeated.outputs[0].endpointDigest,
                    directFinalize.outputs[0].endpointDigest);
  // A genuinely out-of-bounds epoch still rejects rather than being accepted
  // because a speculative failure was ignored.
  BOOST_CHECK_THROW(factory(2, statistics), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionSeparatesMultiplePipelineTensors)
{
  auto source = projection("/provider/0", "S0R0", false);
  auto sink = projection("/provider/1", "S1R0", true);
  auto first = endpoint("S0R0", "S1R0", digest('f'));
  auto second = endpoint("S0R0", "S1R0", digest('1'));
  second.tensorId = "activation-2";
  certifyNamingEndpoint(first); certifyNamingEndpoint(second);
  source.dataflow.mayPublish = {first, second};
  sink.dataflow.mustFetch = {first, second};

  const auto sourceSpec = roleSpecFromSelectionProjectionV3(source, source.provider);
  const auto sinkSpec = roleSpecFromSelectionProjectionV3(sink, sink.provider);
  BOOST_REQUIRE_EQUAL(sourceSpec.outputs.size(), 2);
  BOOST_REQUIRE_EQUAL(sinkSpec.inputs.size(), 2);
  BOOST_CHECK_NE(sourceSpec.outputs[0].scope, sourceSpec.outputs[1].scope);
  BOOST_CHECK_EQUAL(sourceSpec.outputs[0].scope, sinkSpec.inputs[0].scope);
  BOOST_CHECK_EQUAL(sourceSpec.outputs[1].scope, sinkSpec.inputs[1].scope);
  BOOST_CHECK_EQUAL(sourceSpec.outputs[0].transportScope, first.groupId);
  BOOST_CHECK_EQUAL(sinkSpec.inputs[1].transportScope, second.groupId);
}

BOOST_AUTO_TEST_CASE(SegmentManifestGeometrySurvivesFullAndCompactInvocation)
{
  auto current = parseProjection(projectionJson());
  auto pair = endpoint("S1R0", "S0R0", digest('1'));
  pair.requestId = current.requestId;
  pair.planDigest = current.planDigest;
  pair.segmentCount = 2;
  pair.segmentManifest = TensorSegmentManifestGeometry{2, 7000, false, 7017};
  certifyNamingEndpoint(pair);
  current.dataflow.mustFetch = {pair};
  NativeReadinessPredicateV3 ready;
  ready.mode = "ALL";
  ready.endpointDigests = {pair.endpointDigest};
  current.dataflow.waitFor = {ready};
  const auto wire = nativeSelectionProjectionV3ToJson(current);
  current = parseProjection(wire);
  BOOST_REQUIRE_EQUAL(current.dataflow.mustFetch.size(), 1U);
  BOOST_CHECK(current.dataflow.mustFetch.front().segmentManifest == pair.segmentManifest);
  current.fixedProviderByRole = {{"S0R0", current.provider}, {"S1R0", pair.producerNamespace}};
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(current);
  const auto compact = nativeSelectionInvocationV1ToJson(current, *fixed);
  std::istringstream stream(compact);
  const auto decoded = nativeSelectionInvocationV1FromJson(stream, "S0R0", *fixed);
  BOOST_REQUIRE_EQUAL(decoded.dataflow.mustFetch.size(), 1U);
  BOOST_CHECK(decoded.dataflow.mustFetch.front().segmentManifest == pair.segmentManifest);
  for (const auto& input : {wire, compact}) {
    auto invalid = input;
    const auto key = invalid.find("\"member_bytes\"");
    BOOST_REQUIRE_NE(key, std::string::npos);
    const auto at = invalid.find("7017", key);
    BOOST_REQUIRE_NE(at, std::string::npos);
    invalid.replace(at, 4, "7000");
    if (input == wire) {
      BOOST_CHECK_THROW(parseProjection(invalid), std::invalid_argument);
    }
    else {
      std::istringstream bad(invalid);
      BOOST_CHECK_THROW(nativeSelectionInvocationV1FromJson(bad, "S0R0", *fixed),
                        std::invalid_argument);
    }
  }
}

BOOST_AUTO_TEST_CASE(SegmentManifestGeometryBindsTensorNameAndObject)
{
  auto legacy = endpoint("S0R0", "S1R0", digest('a'));
  legacy.segmentCount = 1024;
  certifyNamingEndpoint(legacy);
  auto manifest = legacy;
  manifest.segmentManifest = TensorSegmentManifestGeometry{937, 7000};
  certifyNamingEndpoint(manifest);
  BOOST_CHECK(!nativeEndpointJson(legacy).contains("segment_manifest_v1"));
  const auto geometry = nativeEndpointJson(manifest).at("segment_manifest_v1");
  BOOST_CHECK_EQUAL(geometry.at("source_segments").get<uint32_t>(), 937U);
  BOOST_CHECK_EQUAL(geometry.at("segment_payload_bytes").get<uint32_t>(), 7000U);
  BOOST_CHECK(!geometry.contains("max_source_segments"));
  // Fixed geometry keeps its exact historical two-field serialization.
  BOOST_CHECK_EQUAL(nativeCanonicalJson(geometry),
    "{\"segment_payload_bytes\":7000,\"source_segments\":937}");
  BOOST_CHECK_NE(tensorObjectNamePrefix(manifest), tensorObjectNamePrefix(legacy));
  BOOST_CHECK_NE(computeTensorExecutionObjectDigest(manifest),
                 computeTensorExecutionObjectDigest(legacy));
  BOOST_CHECK_NE(manifest.endpointDigest, legacy.endpointDigest);

  auto pair = manifest;
  pair.segmentManifest->memberBytes = 936 * 7000 + 1;
  certifyNamingEndpoint(pair);
  BOOST_CHECK_EQUAL(nativeEndpointJson(pair).at("segment_manifest_v1")
                      .at("member_bytes").get<uint64_t>(), 936 * 7000 + 1);
  BOOST_CHECK_NE(tensorObjectNamePrefix(pair), tensorObjectNamePrefix(manifest));
  BOOST_CHECK_NE(computeTensorExecutionObjectDigest(pair),
                 computeTensorExecutionObjectDigest(manifest));
  auto invalidPair = pair;
  invalidPair.segmentManifest->memberBytes--;
  BOOST_CHECK_THROW(tensorObjectNamePrefix(invalidPair), std::invalid_argument);
  invalidPair = pair;
  invalidPair.segmentManifest->discoverSourceSegments = true;
  BOOST_CHECK_THROW(tensorObjectNamePrefix(invalidPair), std::invalid_argument);
  invalidPair = pair;
  invalidPair.consumerRoles.push_back("S2R0");
  BOOST_CHECK_THROW(tensorObjectNamePrefix(invalidPair), std::invalid_argument);

  auto bounded = manifest;
  bounded.segmentManifest->discoverSourceSegments = true;
  certifyNamingEndpoint(bounded);
  const auto boundedGeometry =
    nativeEndpointJson(bounded).at("segment_manifest_v1");
  BOOST_CHECK_EQUAL(
    boundedGeometry.at("max_source_segments").get<uint32_t>(), 937U);
  BOOST_CHECK_EQUAL(
    boundedGeometry.at("segment_payload_bytes").get<uint32_t>(), 7000U);
  BOOST_CHECK(!boundedGeometry.contains("source_segments"));
  BOOST_CHECK_NE(nativeCanonicalJson(boundedGeometry),
                 nativeCanonicalJson(geometry));
  BOOST_CHECK_NE(tensorObjectNamePrefix(bounded),
                 tensorObjectNamePrefix(manifest));
  BOOST_CHECK_NE(computeTensorExecutionObjectDigest(bounded),
                 computeTensorExecutionObjectDigest(manifest));
  BOOST_CHECK_NE(bounded.endpointDigest, manifest.endpointDigest);

  auto invalidBounded = bounded;
  invalidBounded.segmentManifest->sourceSegments = 1;
  BOOST_CHECK_THROW(tensorObjectNamePrefix(invalidBounded), std::invalid_argument);
  invalidBounded = bounded;
  invalidBounded.segmentManifest->sourceSegments = 4097;
  BOOST_CHECK_THROW(tensorObjectNamePrefix(invalidBounded), std::invalid_argument);
  invalidBounded = bounded;
  invalidBounded.segmentManifest->segmentPayloadBytes = 0;
  BOOST_CHECK_THROW(tensorObjectNamePrefix(invalidBounded), std::invalid_argument);
  auto differentlyChunked = manifest;
  differentlyChunked.segmentManifest->segmentPayloadBytes = 6999;
  certifyNamingEndpoint(differentlyChunked);
  BOOST_CHECK_NE(tensorObjectNamePrefix(manifest), tensorObjectNamePrefix(differentlyChunked));
  BOOST_CHECK_NE(computeTensorExecutionObjectDigest(manifest),
                 computeTensorExecutionObjectDigest(differentlyChunked));
  auto invalid = manifest;
  invalid.inlineFirstSegment = true;
  BOOST_CHECK_THROW(tensorObjectNamePrefix(invalid), std::invalid_argument);
  invalid = manifest;
  invalid.namingOperationStride = 56;
  BOOST_CHECK_THROW(tensorObjectNamePrefix(invalid), std::invalid_argument);
  invalid = manifest;
  invalid.segmentCount = 936;
  BOOST_CHECK_THROW(tensorObjectNamePrefix(invalid), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeTensorEndpointUsesOneExactManifestAndSegmentGrammar)
{
  auto value = endpoint("S0R0", "S1R0", digest('f'));
  value.producerNamespace = "/provider/0";
  value.requester = "/requester/app";
  value.requestId = "request/1";
  value.segmentCount = 2;
  auto identity = nativeEndpointJson(value);
  identity.erase("endpoint_digest"); identity.erase("consumer_role");
  value.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));
  const auto prefix = tensorObjectNamePrefix(value);
  const ndn::Name parsed(prefix);
  BOOST_REQUIRE_EQUAL(parsed.size(), 22U);
  BOOST_CHECK(ndn::Name("/provider/0").isPrefixOf(parsed));
  BOOST_CHECK(parsed.get(2) == ndn::name::Component("NDNSF-DI"));
  BOOST_CHECK(parsed.get(3) == ndn::name::Component("tensor"));
  BOOST_CHECK(parsed.get(4) == ndn::name::Component("REQUEST"));
  BOOST_CHECK(parsed.get(5) == ndn_service_framework::makeNamingLabelComponent("/8=request/8=1"));
  BOOST_CHECK(parsed.get(7) == ndn::name::Component("1"));
  BOOST_CHECK(parsed.get(9) == ndn::name::Component("0"));
  BOOST_CHECK(parsed.get(11) == ndn_service_framework::makeNamingLabelComponent("S0R0"));
  BOOST_CHECK(ndn::Name(tensorObjectManifestName(value)) == ndn::Name(prefix).append("MANIFEST"));
  BOOST_CHECK(ndn::Name(tensorObjectSegmentName(value, 0)) == ndn::Name(prefix).append("DATA").appendSegment(0));
  BOOST_CHECK(ndn::Name(tensorObjectSegmentName(value, 1)) == ndn::Name(prefix).append("DATA").appendSegment(1));
  BOOST_CHECK_THROW(tensorObjectSegmentName(value, 2), std::out_of_range);

  const auto verifySize = [] (const ndn::Name& base) {
    const ProjectedTensorName projected(base);
    for (const auto index : {0ULL, 255ULL, 256ULL, 65535ULL, 65536ULL, 4294967296ULL}) {
      ndn::Name expected(base);
      expected.append("DATA").appendSegment(index);
      BOOST_CHECK_EQUAL(projected.segmentWireSize(index), expected.wireEncode().size());
      BOOST_CHECK(makeTensorSegmentDataName(base, index) == expected);
    }
  };
  verifySize(parsed);
  // With a one-byte segment, the Name value straddles the 252/253 TLV boundary.
  for (const auto length : {241U, 242U}) {
    ndn::Name base;
    base.append(ndn::name::Component(std::string(length, 'x')));
    verifySize(base);
  }
  ndn::Name full;
  full.append(ndn::name::Component(std::string(1016, 'x')));
  BOOST_REQUIRE_EQUAL(full.wireEncode().size(), 1024U);
  const ProjectedTensorName projected(full);
  BOOST_CHECK_THROW(projected.segmentWireSize(0), std::length_error);
  BOOST_CHECK_THROW(makeTensorSegmentDataName(full, 0), std::length_error);
}

BOOST_AUTO_TEST_CASE(NativeTensorEndpointDigestMatchesCanonicalSelectionFields)
{
  const auto check = [] (NativeTensorEndpointV3 value) {
    NativePlanProjectionBuilder::certifyEndpoint(value);
    auto identity = nativeEndpointJson(value);
    identity.erase("endpoint_digest");
    identity.erase("consumer_role");
    identity.erase("dependency_id");
    BOOST_CHECK_EQUAL(value.endpointDigest, nativePlanningDigest(nativeCanonicalJson(identity)));
  };
  auto base = endpoint("S0R0", "S0R1", digest('a'));
  check(base);
  base.dependencyId = "local-only";
  base.namingCapabilityDigest = digest('f');
  base.publicRequestId = "quoted\\\"中";
  base.bundleTensorNames = {"one", std::string("a\0b", 3), "中文"};
  base.namingOperationStride = 128;
  base.namingStepId = "ATTN";
  base.namingPortId = "partial";
  base.namingLayerEnd = 64;
  base.consumerRoles = {"S0R1", "S0R2", "S0R3"};
  base.segmentCount = 128;
  base.operation = "TENSOR_PARTIAL";
  base.segmentManifest = TensorSegmentManifestGeometry{92, 7168, false, 655360};
  base.continuationSegmentManifest = TensorSegmentManifestGeometry{3, 7168, false, 20480};
  for (const auto sequence : {0U, 1U, 32U})
    check(NativePlanProjectionBuilder::deriveGenerationEndpoint(base, {33, 128}, sequence));

  auto sliced = endpoint("S0R0", "S0R1", digest('a'));
  sliced.prefillTokenCount = 257;
  sliced.segmentManifest = TensorSegmentManifestGeometry{32, 7000, true};
  sliced.prefillTailSegmentManifest = TensorSegmentManifestGeometry{2, 7000};
  check(sliced);

  auto legacy = endpoint("S0R0", "S0R1", digest('a'));
  legacy.inlineFirstSegment = true;
  legacy.prefetchBundleBytes = 7001;
  legacy.prefetchSegmentBytes = 7000;
  legacy.round = std::numeric_limits<std::uint64_t>::max();
  check(legacy);
}

BOOST_AUTO_TEST_CASE(NativePlanningDigestPreservesBinaryInput)
{
  const std::uint8_t binary[] = {0, 128, 255, 0};
  BOOST_CHECK_EQUAL(nativePlanningDigest(binary, sizeof(binary)),
    "sha256:8233fa52c030218cf2dfaeba9adb96645f22cc83766d412166335a2d49fc73bb");
  BOOST_CHECK_EQUAL(nativePlanningDigest(nullptr, 0),
    "sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  BOOST_CHECK_THROW(nativePlanningDigest(nullptr, 1), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeTensorC04WireGoldensBindCompleteEndpointAndSignedStride)
{
  auto value = endpoint(std::string(80, 'r'), "sink", digest('f'));
  value.requestId = "/request/54=%00/50=%01%00";
  value.round = 9; value.namingOperationStride = 4;
  value.producerRank = 2; value.microbatch = 3;
  value.segmentCount = 512; value.tensorId = std::string(96, 't');
  value.bundleTensorNames = {"α", "hidden"};
  certifyNamingEndpoint(value);
  BOOST_CHECK_EQUAL(value.endpointDigest,
    "sha256:1592bea674cefe6332119e31b6d04c42a2acd24512dbfeda48b2969c0f465a20");
  BOOST_CHECK_EQUAL(computeTensorExecutionObjectDigest(value),
    "75044022a4a034031e2376d29fe686349867beac1b314767bd547ef6aa210364");
  const auto raw = [](const std::string& text) {
    return ndn::name::Component(ndn::tlv::GenericNameComponent, text.begin(), text.end());
  };
  // Independently assembled components and C01 transcript digests for both
  // abbreviated labels and the tensor representation, including its framing.
  ndn::Name expected("/provider/0/NDNSF-DI/tensor/REQUEST");
  expected.append(raw("name=/8=request/54=%00/50=%01%00"));
  expected.append("ATTEMPT").append("1").append("ROUND").append("2");
  expected.append("POSITION").append(raw("name=" + std::string(64, 'r') + "~85778127ccafaad8"));
  expected.append("OP").append("PIPELINE").append("INDEX").append("1");
  expected.append("RANK").append("2").append("BATCH").append("3");
  expected.append(raw("name=" + std::string(64, 't') + "~c89f1da59a276cac"));
  // The legacy fixture now commits the segment bound, canonical bundle
  // names and the non-inline rule in C01 fields 20 through 22.
  const std::string key = "4f6281bd61cab2c9d031263b7390617eb20ce76b9651e9aae9bcf95582ea766f";
  std::vector<std::uint8_t> keyBytes;
  for (std::size_t i = 0; i < key.size(); i += 2)
    keyBytes.push_back(static_cast<std::uint8_t>(std::stoul(key.substr(i, 2), nullptr, 16)));
  expected.append(ndn::name::Component(ndn::tlv::GenericNameComponent, keyBytes.begin(), keyBytes.end()));
  const auto actual = ndn::Name(tensorObjectNamePrefix(value));
  BOOST_CHECK(actual.wireEncode() == expected.wireEncode());
  BOOST_CHECK(ndn::Name(tensorObjectManifestName(value)).wireEncode() == ndn::Name(expected).append("MANIFEST").wireEncode());
  for (const auto index : {0U, 256U})
    BOOST_CHECK(ndn::Name(tensorObjectSegmentName(value, index)).wireEncode() == ndn::Name(expected).append("DATA").appendSegment(index).wireEncode());
  auto altered = value; altered.endpointDigest = digest('0');
  BOOST_CHECK_THROW(tensorObjectNamePrefix(altered), std::invalid_argument);
  altered = value; altered.namingOperationStride = 8;
  BOOST_CHECK_THROW(tensorObjectNamePrefix(altered), std::invalid_argument);
  altered = value; altered.producerRole.back() = 's'; certifyNamingEndpoint(altered);
  BOOST_CHECK(ndn::Name(tensorObjectNamePrefix(altered)) != actual);
  altered = value; altered.tensorId.back() = 'u'; certifyNamingEndpoint(altered);
  BOOST_CHECK(ndn::Name(tensorObjectNamePrefix(altered)) != actual);
  auto protectedEndpoint = value;
  protectedEndpoint.namingCapabilityDigest = digest('1');
  certifyNamingEndpoint(protectedEndpoint);
  auto changedCapability = protectedEndpoint;
  changedCapability.namingCapabilityDigest = digest('2');
  certifyNamingEndpoint(changedCapability);
  const ndn::Name protectedName(tensorObjectNamePrefix(protectedEndpoint));
  const ndn::Name changedName(tensorObjectNamePrefix(changedCapability));
  BOOST_CHECK(protectedName.getPrefix(-1) == changedName.getPrefix(-1));
  BOOST_CHECK(protectedName[-1] != changedName[-1]);
  auto localTuning = protectedEndpoint;
  ++localTuning.noProgressDeadlineMs;
  certifyNamingEndpoint(localTuning);
  BOOST_CHECK(ndn::Name(tensorObjectNamePrefix(localTuning)) == protectedName);
  const auto hexWire = [](const ndn::Name& name) {
    std::ostringstream out; out << std::hex << std::setfill('0');
    for (const auto byte : name.wireEncode()) out << std::setw(2) << static_cast<unsigned>(byte);
    return out.str();
  };
  if (const auto path = std::getenv("SPEC201_TENSOR_RECORDS")) {
    NativeJson record{{"endpoint", nativeEndpointJson(value)},
      {"prefix_wire", hexWire(actual)}, {"manifest_wire", hexWire(ndn::Name(tensorObjectManifestName(value)))},
      {"segment0_wire", hexWire(ndn::Name(tensorObjectSegmentName(value, 0)))},
      {"segment256_wire", hexWire(ndn::Name(tensorObjectSegmentName(value, 256)))},
      {"execution_object_digest", computeTensorExecutionObjectDigest(value)}};
    std::ofstream output(path); BOOST_REQUIRE(output.good());
    output << nativeCanonicalJson(record) << '\n'; BOOST_REQUIRE(output.good());
  }
}

BOOST_AUTO_TEST_CASE(TensorObjectManifestCodecRoundTripsAndRejectsMutation)
{
  TensorObjectManifestV1 value;
  value.capabilityDigest = digest('1');
  value.epochKeyId = "epoch-key";
  value.requester = "/requester/app";
  value.requestId = "request/1";
  value.attemptId = "1";
  value.planDigest = digest('2');
  value.groupId = "group-1";
  value.epoch = "epoch-1";
  value.operationIndex = 3;
  value.round = 2;
  value.operationKind = "ALL_REDUCE";
  value.producerRole = "S1R0";
  value.producerRank = 0;
  value.consumerRoles = {"S1R1"};
  value.microbatch = 4;
  value.sourceLayoutDigest = digest('3');
  value.targetLayoutDigest = digest('4');
  value.tensorId = "hidden";
  value.tensorDigest = digest('5');
  value.contentDigest = digest('6');
  value.totalBytes = 14;
  value.segmentSize = 7;
  value.segmentCount = 2;
  value.orderedSegmentDigests = {digest('7'), digest('8')};
  value.createdAtMs = 1;
  value.noProgressMs = 500;
  value.hardDeadlineMs = 5000;
  value.endpointDigest = digest('9');
  value.manifestContractDigest = digest('a');
  value.producerSignature = {1, 2, 3, 4};
  value.objectManifestDigest = value.digest();

  const auto wire = encodeTensorObjectManifest(value);
  const auto decoded = decodeTensorObjectManifest(wire);
  BOOST_CHECK_EQUAL(decoded.objectManifestDigest, value.objectManifestDigest);
  BOOST_CHECK_EQUAL_COLLECTIONS(decoded.consumerRoles.begin(),
                                decoded.consumerRoles.end(),
                                value.consumerRoles.begin(),
                                value.consumerRoles.end());

  auto corrupted = wire;
  corrupted.back() ^= 0x01;
  BOOST_CHECK_THROW(decodeTensorObjectManifest(corrupted),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(TensorObjectManifestLegacyCodecPreservesManySegments)
{
  TensorObjectManifestV1 value;
  value.capabilityDigest = digest('1');
  value.epochKeyId = "epoch-key";
  value.requester = "/requester/app";
  value.requestId = "request/1";
  value.attemptId = "1";
  value.planDigest = digest('2');
  value.groupId = "group-1";
  value.epoch = "epoch-1";
  value.operationKind = "PIPELINE";
  value.producerRole = "BackboneNeck";
  value.consumerRoles = {"DetectShard0"};
  value.sourceLayoutDigest = digest('3');
  value.targetLayoutDigest = digest('4');
  value.tensorId = "/model/model.16/cv2/act/Mul_output_0";
  value.tensorDigest = digest('5');
  value.contentDigest = digest('6');
  value.totalBytes = 235 * 7000;
  value.segmentSize = 7000;
  value.segmentCount = 235;
  value.orderedSegmentDigests.assign(235, digest('7'));
  value.createdAtMs = 1;
  value.noProgressMs = 10000;
  value.hardDeadlineMs = 30000;
  value.endpointDigest = digest('8');
  value.manifestContractDigest = digest('9');
  value.producerSignature.assign(64, 0x42);
  value.objectManifestDigest = value.digest();

  const auto wire = encodeTensorObjectManifest(value);
  // The legacy representation remains decodable, but large manifests use
  // ContextCompact on the network (Spec181 exact-tensor-wire contract).
  const auto decoded = decodeTensorObjectManifest(wire);
  BOOST_CHECK(!decoded.compactContextRequired);
  BOOST_CHECK_EQUAL(decoded.digest(), value.digest());
  BOOST_CHECK_EQUAL_COLLECTIONS(decoded.producerSignature.begin(),
                                decoded.producerSignature.end(),
                                value.producerSignature.begin(),
                                value.producerSignature.end());
  BOOST_CHECK_EQUAL(decoded.segmentCount, value.segmentCount);
  BOOST_CHECK_EQUAL_COLLECTIONS(decoded.orderedSegmentDigests.begin(),
                                decoded.orderedSegmentDigests.end(),
                                value.orderedSegmentDigests.begin(),
                                value.orderedSegmentDigests.end());
}

BOOST_AUTO_TEST_CASE(TensorObjectManifestContextCompactFitsAndRoundTrips)
{
  TensorObjectManifestV1 value;
  value.capabilityDigest = digest('1');
  value.epochKeyId = "epoch-key";
  value.requester = "/requester/app";
  value.requestId = "request/1";
  value.attemptId = "1";
  value.planDigest = digest('2');
  value.groupId = "group-1";
  value.epoch = "1";
  value.operationKind = "PIPELINE";
  value.producerRole = "BackboneNeck";
  value.consumerRoles = {"DetectShard0"};
  value.sourceLayoutDigest = digest('3');
  value.targetLayoutDigest = digest('4');
  value.tensorId = "/model/model.16/cv2/act/Mul_output_0";
  value.tensorDigest = digest('5');
  value.contentDigest = digest('6');
  value.totalBytes = 235 * 7400;
  value.segmentSize = 7400;
  value.segmentCount = 235;
  value.orderedSegmentDigests.assign(235, digest('7'));
  value.createdAtMs = 1;
  value.noProgressMs = 10000;
  value.hardDeadlineMs = 30000;
  value.endpointDigest = digest('8');
  value.manifestContractDigest = digest('9');
  value.producerSignature.assign(64, 0x42);
  value.objectManifestDigest = value.digest();

  const auto wire = encodeTensorObjectManifestContextCompact(value);
  BOOST_CHECK_LT(wire.size(), ndn::MAX_NDN_PACKET_SIZE);
  const auto decoded = decodeTensorObjectManifest(wire);
  BOOST_CHECK(decoded.compactContextRequired);
  BOOST_CHECK_EQUAL(decoded.contentDigest, value.contentDigest);
  BOOST_CHECK_EQUAL(decoded.totalBytes, value.totalBytes);
  BOOST_CHECK_EQUAL(decoded.segmentCount, value.segmentCount);
  std::vector<std::uint8_t> digestCommitmentInput;
  for (const auto& digest : value.orderedSegmentDigests) {
    digestCommitmentInput.insert(digestCommitmentInput.end(),
                                 digest.begin(), digest.end());
  }
  BOOST_CHECK_EQUAL(decoded.compactSegmentDigestCommitment,
                    sha256TensorBytes(digestCommitmentInput));
  BOOST_CHECK(decoded.orderedSegmentDigests.empty());

  const auto restoreContext = [&value](TensorObjectManifestV1 compact) {
    compact.capabilityDigest = value.capabilityDigest;
    compact.epochKeyId = value.epochKeyId;
    compact.requester = value.requester;
    compact.requestId = value.requestId;
    compact.attemptId = value.attemptId;
    compact.planDigest = value.planDigest;
    compact.groupId = value.groupId;
    compact.epoch = value.epoch;
    compact.operationIndex = value.operationIndex;
    compact.round = value.round;
    compact.operationKind = value.operationKind;
    compact.producerRole = value.producerRole;
    compact.producerRank = value.producerRank;
    compact.consumerRoles = value.consumerRoles;
    compact.microbatch = value.microbatch;
    compact.sourceLayoutDigest = value.sourceLayoutDigest;
    compact.targetLayoutDigest = value.targetLayoutDigest;
    compact.tensorId = value.tensorId;
    compact.tensorDigest = value.tensorDigest;
    compact.orderedSegmentDigests = value.orderedSegmentDigests;
    compact.noProgressMs = value.noProgressMs;
    compact.hardDeadlineMs = value.hardDeadlineMs;
    compact.endpointDigest = value.endpointDigest;
    compact.manifestContractDigest = value.manifestContractDigest;
    compact.unpackedBytes = value.unpackedBytes;
    return compact;
  };

  const auto expectedSigningBytes = value.signingBytes();
  auto completed = restoreContext(decoded);
  const auto completedSigningBytes = completed.completeCompactContext();
  BOOST_CHECK(!completed.compactContextRequired);
  BOOST_CHECK_EQUAL(completed.objectManifestDigest, value.objectManifestDigest);
  BOOST_CHECK_EQUAL(completed.objectManifestDigest,
                    sha256TensorBytes(completedSigningBytes));
  BOOST_CHECK_EQUAL_COLLECTIONS(completedSigningBytes.begin(),
                                completedSigningBytes.end(),
                                expectedSigningBytes.begin(),
                                expectedSigningBytes.end());
  BOOST_CHECK_THROW(completed.completeCompactContext(), std::logic_error);

  auto suppliedDigest = restoreContext(decoded);
  suppliedDigest.objectManifestDigest = value.objectManifestDigest;
  const auto suppliedCommitment = suppliedDigest.compactSegmentDigestCommitment;
  const auto suppliedSegments = suppliedDigest.orderedSegmentDigests;
  BOOST_CHECK_THROW(suppliedDigest.completeCompactContext(), std::invalid_argument);
  BOOST_CHECK(suppliedDigest.compactContextRequired);
  BOOST_CHECK_EQUAL(suppliedDigest.objectManifestDigest, value.objectManifestDigest);
  BOOST_CHECK_EQUAL(suppliedDigest.compactSegmentDigestCommitment, suppliedCommitment);
  BOOST_CHECK_EQUAL_COLLECTIONS(suppliedDigest.orderedSegmentDigests.begin(),
                                suppliedDigest.orderedSegmentDigests.end(),
                                suppliedSegments.begin(),
                                suppliedSegments.end());

  auto invalid = restoreContext(decoded);
  invalid.consumerRoles.push_back(invalid.consumerRoles.front());
  const auto invalidCommitment = invalid.compactSegmentDigestCommitment;
  const auto invalidSegments = invalid.orderedSegmentDigests;
  BOOST_CHECK_THROW(invalid.completeCompactContext(), std::invalid_argument);
  BOOST_CHECK(invalid.compactContextRequired);
  BOOST_CHECK(invalid.objectManifestDigest.empty());
  BOOST_CHECK_EQUAL(invalid.compactSegmentDigestCommitment, invalidCommitment);
  BOOST_CHECK_EQUAL_COLLECTIONS(invalid.orderedSegmentDigests.begin(),
                                invalid.orderedSegmentDigests.end(),
                                invalidSegments.begin(),
                                invalidSegments.end());

  auto invalidCompactCommitment = restoreContext(decoded);
  invalidCompactCommitment.compactSegmentDigestCommitment.clear();
  BOOST_CHECK_THROW(invalidCompactCommitment.completeCompactContext(), std::invalid_argument);
  BOOST_CHECK(invalidCompactCommitment.compactContextRequired);
  BOOST_CHECK(invalidCompactCommitment.objectManifestDigest.empty());

  auto unrestored = decoded;
  BOOST_CHECK_THROW(unrestored.completeCompactContext(), std::invalid_argument);
  BOOST_CHECK(unrestored.compactContextRequired);
  BOOST_CHECK(unrestored.objectManifestDigest.empty());
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionSetAllowsProviderColocationButRejectsDuplicateRole)
{
  auto duplicateProvider = validProjectionSet();
  duplicateProvider[1].provider = duplicateProvider[0].provider;
  BOOST_CHECK_NO_THROW(validateNativeSelectionProjectionSetV3(duplicateProvider));

  auto duplicateRole = validProjectionSet();
  duplicateRole[1].selectedRole.selectedRole = "S0R0";
  duplicateRole[1].executionRole.roleId = "S0R0";
  duplicateRole[1].dataflow.role = "S0R0";
  BOOST_CHECK_THROW(validateNativeSelectionProjectionSetV3(duplicateRole),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionSetRejectsMissingEndpointOwner)
{
  auto values = validProjectionSet();
  values[1].dataflow.mustFetch.front().endpointDigest = digest('8');
  BOOST_CHECK_THROW(validateNativeSelectionProjectionSetV3(values),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeV3ProjectionSetRejectsCycleAndMultipleTerminalOwners)
{
  auto cycle = validProjectionSet();
  const auto reverse = endpoint("S1R0", "S0R0", digest('7'));
  cycle[1].dataflow.mayPublish.push_back(reverse);
  cycle[0].dataflow.mustFetch.push_back(reverse);
  BOOST_CHECK_THROW(validateNativeSelectionProjectionSetV3(cycle),
                    std::invalid_argument);

  auto terminal = validProjectionSet();
  terminal[0].dataflow.terminalResponseOwner = true;
  BOOST_CHECK_THROW(validateNativeSelectionProjectionSetV3(terminal),
                    std::invalid_argument);
}

namespace {
// Structural wire fixture only; source semantic/rebind oracles are separate.
NativeSelectionProjectionV3
automaticProjection()
{
  auto value = parseProjection(projectionJson(1, {}, "CPU", {}, false, true));
  value.selectedRole.automaticContractDigest = digest('2');
  value.selectedRole.recipeDigest = nativePlanningDigest(
    canonicalNativeOnnxRecipeJson(value.selectedRole));
  value.assembly = value.selectedRole;
  NativeAutomaticShapeSeed seed;
  seed.contractDigest = digest('2'); seed.bindingDigest = digest('3');
  seed.budgetDigest = digest('4'); seed.envelopeDigest = digest('5');
  seed.maxContext = 16; seed.inputShapes.emplace("graph/x", std::vector<std::int64_t>{1, 4});
  value.automaticShapeSeed = seed;
  return value;
}
}

BOOST_AUTO_TEST_SUITE(Spec233AutomaticSelection)

BOOST_AUTO_TEST_CASE(CompleteAliasAndFixedInvocationsRetainCurrentSeed)
{
  auto projection = automaticProjection();
  const auto full = nativeSelectionProjectionV3ToJson(projection);
  const auto fullRoot = nativeParseJson(full);
  BOOST_CHECK(fullRoot.at("schema") == "ndnsf-di-selection-v4");
  BOOST_CHECK(fullRoot.at("schema_version") == 4);
  BOOST_CHECK(fullRoot.at("automatic_shape_seed") ==
    nativeAutomaticShapeSeedToJson(*projection.automaticShapeSeed));
  const auto decoded = parseProjection(full);
  BOOST_CHECK_EQUAL(decoded.assemblyContract().automaticContractDigest, digest('2'));
  BOOST_CHECK_EQUAL(nativeSelectionProjectionV3ToJson(decoded), full);
  projection.compactAssembly = true;
  const auto alias = nativeParseJson(nativeSelectionProjectionV3ToJson(projection));
  BOOST_CHECK(alias.at("assembly_same_as_role") == true);
  BOOST_CHECK(!alias.contains("assembly"));
  BOOST_CHECK_EQUAL(parseProjection(nativeCanonicalJson(alias)).automaticShapeSeed->envelopeDigest,
                    digest('5'));
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
  const auto fixedWire = nativeFixedRoleAssignmentV1ToJson(*fixed);
  const auto fixedRoot = nativeParseJson(fixedWire);
  BOOST_CHECK(fixedRoot.at("schema") == "ndnsf-di-fixed-assignment-v2");
  BOOST_CHECK(fixedRoot.at("schema_version") == 2);
  BOOST_CHECK(!fixedRoot.contains("automatic_shape_seed"));
  std::istringstream fixedInput(fixedWire);
  const auto restored = nativeFixedRoleAssignmentV1FromJson(fixedInput);
  BOOST_CHECK_EQUAL(restored->digest(), fixed->digest());
  for (const bool compact : {false, true}) {
    const auto wire = compact ? nativeSelectionInvocationV2ToJson(projection, *restored)
                              : nativeSelectionInvocationV1ToJson(projection, *restored);
    const auto root = nativeParseJson(wire);
    BOOST_CHECK(root.at("schema") == "ndnsf-di-selection-invocation-v4");
    BOOST_CHECK(root.at("schema_version") == 4);
    BOOST_CHECK(root.at("binding_encoding") == (compact ? "compact" : "explicit"));
    std::istringstream input(wire);
    const auto current = nativeSelectionInvocationV1FromJson(input, "S0R0", *restored);
    BOOST_CHECK_EQUAL(current.fixedRoleOwner.get(), restored->roleOwner().get());
    BOOST_CHECK_EQUAL(current.automaticShapeSeed->contractDigest, digest('2'));
    const ndn::Buffer payload(wire.begin(), wire.end());
    BOOST_CHECK_NO_THROW(parseNativeProviderAssignmentFields(payload, "S0R0", &current));
  }
  // Fixed identity contains source/role interfaces, never this request's seed.
  projection.automaticShapeSeed->maxContext = 32;
  projection.automaticShapeSeed->bindingDigest = digest('6');
  projection.automaticShapeSeed->budgetDigest = digest('7');
  projection.automaticShapeSeed->envelopeDigest = digest('8');
  BOOST_CHECK_EQUAL(nativeFixedRoleAssignmentV1FromProjection(projection)->digest(), fixed->digest());
  std::istringstream currentInput(nativeSelectionInvocationV1ToJson(projection, *restored));
  const auto current = nativeSelectionInvocationV1FromJson(currentInput, "S0R0", *restored);
  BOOST_CHECK_EQUAL(current.automaticShapeSeed->maxContext, 32);
  BOOST_CHECK_EQUAL(current.automaticShapeSeed->envelopeDigest, digest('8'));
}

BOOST_AUTO_TEST_CASE(RejectsDowngradeMissingSeedsAndContractOnlyRecipeTamper)
{
  const auto projection = automaticProjection();
  const auto original = nativeParseJson(nativeSelectionProjectionV3ToJson(projection));
  for (int failure = 0; failure != 10; ++failure) {
    auto value = original;
    if (failure == 0) { value["schema"] = "ndnsf-di-selection-v3"; value["schema_version"] = 3; }
    if (failure == 1) value.erase("automatic_shape_seed");
    if (failure == 2) value["automatic_shape_seed"]["contractDigest"] = digest('9');
    if (failure == 3) value["roles"][0]["automatic_contract_digest"] = digest('9');
    if (failure == 4) value["assembly"]["automatic_contract_digest"] = digest('9');
    if (failure == 5) value["schema_version"] = 4.0;
    if (failure == 6) value["binding_encoding"] = "explicit";
    if (failure == 7) value["automatic_shape_seed"]["maxNewTokens"] = 1;
    if (failure == 8) {
      value["schema"] = "ndnsf-di-selection-v3"; value["schema_version"] = 3;
      value.erase("automatic_shape_seed");
    }
    if (failure == 9) {
      value["schema"] = "ndnsf-di-selection-v3"; value["schema_version"] = 3;
      value.erase("automatic_shape_seed");
      value["roles"][0]["automatic_contract_digest"] = "";
      value["assembly"]["automatic_contract_digest"] = "";
    }
    BOOST_CHECK_THROW(parseProjection(nativeCanonicalJson(value)), std::exception);
  }
  auto changed = projection;
  changed.selectedRole.automaticContractDigest = digest('9');
  changed.assembly = changed.selectedRole;
  changed.automaticShapeSeed->contractDigest = digest('9');
  BOOST_CHECK_THROW(validateNativeAutomaticSelectionBinding(changed), std::invalid_argument);
  BOOST_CHECK(!nativeSelectionRoleContractsEqualExceptCertificatesV3(
    projection.selectedRole, changed.selectedRole, true, true));
  NativeCanonicalOnnxAssemblerOptions options;
  // Invalid metadata must fail before any cache or source read, even through
  // the direct cache entry, rather than just producing a cache miss.
  BOOST_CHECK_THROW(tryLoadNativeCanonicalOnnxRoleFromCache({}, changed, options, {}, {}),
                    std::invalid_argument);
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
  const auto originalFixed = nativeParseJson(nativeFixedRoleAssignmentV1ToJson(*fixed));
  for (int failure = 0; failure != 3; ++failure) {
    auto value = originalFixed;
    if (failure == 0) { value["schema"] = "ndnsf-di-fixed-assignment-v1"; value["schema_version"] = 1; }
    if (failure == 1) value["role"].erase("automatic_contract_digest");
    if (failure == 2) value["role"]["automatic_contract_digest"] = digest('9');
    std::istringstream input(nativeCanonicalJson(value));
    BOOST_CHECK_THROW(nativeFixedRoleAssignmentV1FromJson(input), std::exception);
  }
}

BOOST_AUTO_TEST_CASE(InvocationChecksEncodingSeedAndValidatedOwnerBeforeUse)
{
  const auto projection = automaticProjection();
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
  const auto wire = nativeSelectionInvocationV1ToJson(projection, *fixed);
  const auto original = nativeParseJson(wire);
  std::istringstream input(wire);
  const auto checked = nativeSelectionInvocationV1FromJson(input, "S0R0", *fixed);
  for (int failure = 0; failure != 9; ++failure) {
    auto value = original;
    if (failure == 0) value.erase("binding_encoding");
    if (failure == 1) value["binding_encoding"] = "other";
    if (failure == 2) value["dataflow"]["endpoint_range"] = {{"epoch_count", 2}, {"operation_stride", 1}};
    if (failure == 3) value["dataflow"]["must_fetch"] = {{"common", NativeJson::object()},
                                                        {"entries", NativeJson::array()}};
    if (failure == 4) value.erase("automatic_shape_seed");
    if (failure == 5) { value["schema"] = "ndnsf-di-selection-invocation-v1"; value["schema_version"] = 1; }
    if (failure == 6) value["automatic_shape_seed"]["contractDigest"] = digest('9');
    if (failure == 7) value["automatic_shape_seed"]["envelopeDigest"] = digest('9');
    if (failure == 8) value["request_contract_digest"] = digest('8');
    const auto changedWire = nativeCanonicalJson(value);
    const ndn::Buffer payload(changedWire.begin(), changedWire.end());
    if (failure < 6) {
      BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(value), std::exception);
    }
    // The already-validated projection must not replace different wire metadata.
    BOOST_CHECK_THROW(parseNativeProviderAssignmentFields(payload, "S0R0", &checked), std::exception);
  }
}

BOOST_AUTO_TEST_CASE(RangeInvocationPreservesSeedAndRejectsExpandedOversize)
{
  auto projection = automaticProjection();
  const auto generation = parseProjection(streamingProjectionJson());
  projection.generationContract = generation.generationContract;
  projection.plan.dependencies = generation.plan.dependencies;
  projection.automaticShapeSeed->maxNewTokens = 8;
  projection.dataflow.endpointRange = NativeGenerationEndpointRangeV1{9, 1};
  // Use the maintained producer for fixture setup, not a partial digest copy.
  auto flow = nativeDataflowJson(projection.dataflow);
  flow.erase("dataflow_digest");
  projection.dataflow.dataflowDigest = nativePlanningDigest(nativeCanonicalJson(flow));
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
  const auto wire = nativeSelectionInvocationV3ToJson(projection, *fixed);
  auto root = nativeParseJson(wire);
  BOOST_CHECK(root.at("schema") == "ndnsf-di-selection-invocation-v4");
  BOOST_CHECK(root.at("binding_encoding") == "range");
  std::istringstream input(wire);
  const auto restored = nativeSelectionInvocationV1FromJson(input, "S0R0", *fixed);
  BOOST_REQUIRE(restored.dataflow.endpointRange);
  BOOST_CHECK_EQUAL(restored.dataflow.endpointRange->epochCount, 9);
  BOOST_CHECK_EQUAL(restored.automaticShapeSeed->maxNewTokens, 8);
  auto mixed = root; mixed["binding_encoding"] = "explicit";
  BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(mixed), std::invalid_argument);
  root["generation_contract"]["max_generated_tokens"] = 1025;
  root["automatic_shape_seed"]["maxNewTokens"] = 1025;
  root["automatic_shape_seed"]["maxContext"] = 4096;
  root["dataflow"]["endpoint_range"]["epoch_count"] = 1026;
  NativeJson endpoint{{"producer_namespace", "/provider/" + std::string(8000, 'a')},
    {"requester", "/requester"}, {"group_id", "group"}, {"group_epoch", "epoch"},
    {"microbatch", 0}, {"segment_count", 1}, {"manifest_digest", digest('a')},
    {"endpoint_digest", digest('b')}, {"no_progress_deadline_ms", 1000},
    {"hard_deadline_ms", 5000}};
  root["dataflow"]["may_publish"] = NativeJson::array({endpoint});
  BOOST_CHECK_LT(nativeCanonicalJson(root).size(), 4U << 20);
  BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(root), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(CompactObjectBindingsExpandWithoutLosingAutomaticMetadata)
{
  auto projection = automaticProjection();
  const auto generation = parseProjection(streamingProjectionJson());
  projection.generationContract = generation.generationContract;
  projection.plan.dependencies = generation.plan.dependencies;
  projection.automaticShapeSeed->maxNewTokens = 8;
  for (std::uint64_t epoch = 0; epoch != 9; ++epoch) {
    auto transfer = endpoint("S0R0", "S0R0", nativePlanningDigest(std::to_string(epoch)));
    transfer.consumerRoles = {"S0R0"}; transfer.requestId = projection.requestId;
    transfer.planDigest = projection.planDigest; transfer.round = epoch;
    transfer.namingOperationStride = 1;
    certifyNamingEndpoint(transfer);
    projection.dataflow.mustFetch.push_back(transfer);
    transfer.tensorId = "published-activation";
    certifyNamingEndpoint(transfer);
    projection.dataflow.mayPublish.push_back(transfer);
  }
  NativeReadinessPredicateV3 ready;
  ready.mode = "ALL"; ready.endpointDigests = {projection.dataflow.mustFetch.front().endpointDigest};
  projection.dataflow.waitFor = {ready};
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
  const auto explicitWire = nativeSelectionInvocationV1ToJson(projection, *fixed);
  const auto compactWire = nativeSelectionInvocationV2ToJson(projection, *fixed);
  const auto compact = nativeParseJson(compactWire);
  BOOST_CHECK(compact.at("dataflow").at("must_fetch").is_object());
  BOOST_CHECK(compact.at("binding_encoding") == "compact");
  BOOST_CHECK_LT(compactWire.size(), explicitWire.size());
  std::istringstream input(compactWire);
  const auto decoded = nativeSelectionInvocationV1FromJson(input, "S0R0", *fixed);
  BOOST_CHECK_EQUAL(decoded.dataflow.mustFetch.size(), 9);
  BOOST_CHECK_EQUAL(decoded.automaticShapeSeed->envelopeDigest, digest('5'));
  BOOST_CHECK_EQUAL(nativeSelectionInvocationV1ToJson(decoded, *fixed), explicitWire);
  auto wrongEncoding = compact; wrongEncoding["binding_encoding"] = "explicit";
  BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(wrongEncoding), std::exception);
}

BOOST_AUTO_TEST_CASE(OriginalRequestSeedAndModeAreCheckedBeforeBackendUse)
{
  auto projection = automaticProjection();
  projection.selectedRole.adapterId = "automatic-onnx";
  projection.executionRole.adapterId = projection.selectedRole.adapterId;
  projection.selectedRole.recipeDigest = nativePlanningDigest(
    canonicalNativeOnnxRecipeJson(projection.selectedRole));
  projection.assembly = projection.selectedRole;
  NativeJson request{{"schema", "ndnsf-di-request-envelope-v3"}, {"schema_version", 3},
    {"request_id", projection.requestId}, {"attempt", projection.attempt},
    {"task", {{"adapter", "automatic-onnx"}, {"generation_mode", "TOKEN_DIAGNOSTIC"}}},
    {"automatic_shape_seed", nativeAutomaticShapeSeedToJson(*projection.automaticShapeSeed)}};
  const auto wire = nativeCanonicalJson(request);
  projection.requestContractDigest = nativePlanningDigest(wire);
  BOOST_CHECK_NO_THROW(validateNativeAutomaticSelectionRequestBinding(wire, projection));
  const auto header = nativeParseJson(nativeSelectionProjectionV3ToJson(projection));
  BOOST_CHECK_NO_THROW(validateNativeAutomaticSelectionRequestBinding(wire, header));
  for (int failure = 0; failure != 8; ++failure) {
    auto value = request; auto selected = projection;
    if (failure == 0) value["automatic_shape_seed"]["envelopeDigest"] = digest('9');
    if (failure == 1) selected.automaticShapeSeed->envelopeDigest = digest('9');
    if (failure == 2) value["request_id"] = "/different";
    if (failure == 3) value["attempt"] = 2;
    if (failure == 4) value["task"]["generation_mode"] = "TOKEN_STREAMING";
    if (failure == 5) selected.automaticShapeSeed.reset();
    if (failure == 6) selected.requestContractDigest = digest('9');
    if (failure == 7) selected.selectedRole.adapterId = "legacy";
    BOOST_CHECK_THROW(validateNativeAutomaticSelectionRequestBinding(
      nativeCanonicalJson(value), selected), std::exception);
  }
  // This overload runs before fixed-role cache/source lookup, without a restored role.
  for (int failure = 0; failure != 9; ++failure) {
    auto selected = header;
    if (failure == 0) selected["automatic_shape_seed"]["envelopeDigest"] = digest('9');
    if (failure == 1) selected.erase("automatic_shape_seed");
    if (failure == 2) selected["request_contract_digest"] = digest('9');
    if (failure == 3) selected["request_id"] = "/different";
    if (failure == 4) selected["attempt"] = 2;
    if (failure == 5) selected["generation_contract"] = NativeJson::object();
    if (failure == 6) selected["schema"] = "ndnsf-di-selection-v3";
    if (failure == 7) selected["schema_version"] = 3;
    if (failure == 8) selected["schema_version"] = "4";
    BOOST_CHECK_THROW(validateNativeAutomaticSelectionRequestBinding(wire, selected), std::exception);
  }
  auto finalRequest = request;
  finalRequest["task"]["generation_mode"] = "TOKEN_FINAL";
  const auto finalWire = nativeCanonicalJson(finalRequest);
  auto finalSelection = projection;
  finalSelection.requestContractDigest = nativePlanningDigest(finalWire);
  finalSelection.generationContract.enabled = true;
  finalSelection.generationContract.mode = "TOKEN_FINAL";
  BOOST_CHECK_NO_THROW(validateNativeAutomaticSelectionRequestBinding(finalWire, finalSelection));
  finalSelection.generationContract.mode = "TOKEN_STREAMING";
  BOOST_CHECK_THROW(validateNativeAutomaticSelectionRequestBinding(finalWire, finalSelection),
                    std::invalid_argument);
  finalRequest.erase("automatic_shape_seed");
  finalRequest["schema"] = "ndnsf-di-request-envelope-v2";
  finalRequest["schema_version"] = 2;
  finalRequest["task"]["adapter"] = "qwen";
  const auto regularWire = nativeCanonicalJson(finalRequest);
  finalSelection.automaticShapeSeed.reset();
  finalSelection.requestContractDigest = nativePlanningDigest(regularWire);
  BOOST_CHECK_THROW(validateNativeAutomaticSelectionRequestBinding(regularWire, finalSelection),
                    std::invalid_argument);
  finalSelection.generationContract.mode = "TOKEN_FINAL";
  BOOST_CHECK_NO_THROW(validateNativeAutomaticSelectionRequestBinding(regularWire, finalSelection));
  finalSelection.generationContract.enabled = false;
  BOOST_CHECK_THROW(validateNativeAutomaticSelectionRequestBinding(regularWire, finalSelection),
                    std::invalid_argument);
  finalSelection.generationContract.enabled = true;
  finalSelection.requestContractDigest.clear();
  BOOST_CHECK_THROW(validateNativeAutomaticSelectionRequestBinding(regularWire, finalSelection),
                    std::invalid_argument);
  auto invocationHeader = header;
  invocationHeader["schema"] = "ndnsf-di-selection-invocation-v4";
  BOOST_CHECK_NO_THROW(validateNativeAutomaticSelectionRequestBinding(wire, invocationHeader));
  BOOST_CHECK_THROW(validateNativeAutomaticSelectionRequestBinding(
    R"({"dataName":"/outer/reference"})", header), std::exception);
  BOOST_CHECK_THROW(validateNativeAutomaticSelectionRequestBinding(
    R"({"schema":"ndnsf-di-request-envelope-v2"})", projection), std::exception);
  BOOST_CHECK_THROW(validateNativeAutomaticSelectionRequestBinding(
    R"({"dataName":"/outer/reference"})", projection), std::exception);
  const auto deep = std::string("{\"schema\":\"ndnsf-di-selection-v4\",\"x\":") +
    std::string(256, '[') + "0" + std::string(256, ']') + "}";
  BOOST_CHECK_THROW(parseProjection(deep), std::invalid_argument);
  const ndn::Buffer payload(deep.begin(), deep.end());
  BOOST_CHECK_THROW(parseNativeProviderAssignmentFields(payload, "S0R0"), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
