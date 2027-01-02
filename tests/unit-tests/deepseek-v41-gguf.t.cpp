#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-cache.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-supply.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-logits-runner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-strata-session.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-stage-runner.hpp"
#ifdef NDNSF_TEST_GGUF_CPU_EXPERT
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-expert.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-indexer.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-kv-compressor.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-layer.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-stage.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-swa.hpp"
#include "examples/onnx-kv-state-probe.hpp"
#include "tests/fixtures/owned-test-process.hpp"
#endif
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ModelPreparationCache.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderRunnerReuseCache.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeServiceManifest.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-generation-feedback.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-preparation.hpp"

#include <sstream>
#include <thread>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"
#include "tests/fixtures/spec273/gguf-fixture.hpp"
#include "tests/fixtures/native-dependency-bus.hpp"
#include "tests/fixtures/test-resource-paths.hpp"

#include <boost/test/unit_test.hpp>

#ifdef NDNSF_TEST_GGUF_CPU_EXPERT
#include <ggml-cpu.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <iterator>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace ndnsf::di::deepseek {
namespace {

class TempDirectory
{
public:
  TempDirectory()
    : m_path(std::filesystem::temp_directory_path() /
             ("ndnsf-gguf-" + std::to_string(std::chrono::steady_clock::now()
               .time_since_epoch().count())))
  {
    std::filesystem::create_directories(m_path);
  }

  ~TempDirectory()
  {
    std::error_code error;
    std::filesystem::remove_all(m_path, error);
  }

  TempDirectory(const TempDirectory&) = delete;
  TempDirectory& operator=(const TempDirectory&) = delete;

  std::filesystem::path
  path(const std::string& name) const
  {
    return m_path / name;
  }

private:
  std::filesystem::path m_path;
};

using ndnsf::test::deepseek::Bytes;
using ndnsf::test::deepseek::TensorSpec;
using ndnsf::test::deepseek::makePipelineMetadata;
using ndnsf::test::deepseek::makeShard;
using ndnsf::test::deepseek::writeFile;

const TensorSpec kGate{"blk.0.ffn_gate_exps.weight", {256, 2},
                       static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 0};
const TensorSpec kEngram{"blk.0.engram.weight", {32},
                         static_cast<std::uint32_t>(GgufTensorType::IQ4_NL), 256};

std::string
errorCode(const std::filesystem::path& path)
{
  try {
    nativeReadGgufShardIndex(path);
  } catch (const std::runtime_error& error) {
    return error.what();
  }
  return {};
}

BOOST_AUTO_TEST_SUITE(Spec273DeepSeekGguf)

BOOST_AUTO_TEST_CASE(FolderBackendsDoNotRequireInProcessGgml)
{
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  BOOST_CHECK(factory.hasBackend(GGUF_STRATA_CUDA_BACKEND));
  BOOST_CHECK(factory.hasBackend(GGUF_FOLDER_CPU_BACKEND));
  BOOST_CHECK(factory.hasBackend(GGUF_FOLDER_CUDA_BACKEND));
#ifdef NDNSF_TEST_GGUF_CPU_EXPERT
  BOOST_CHECK(factory.hasBackend(GGUF_CPU_STAGE_BACKEND));
  BOOST_CHECK(factory.hasBackend(GGUF_CUDA_STAGE_BACKEND));
#else
  BOOST_CHECK(!factory.hasBackend(GGUF_CPU_STAGE_BACKEND));
  BOOST_CHECK(!factory.hasBackend(GGUF_CUDA_STAGE_BACKEND));
#endif
}

BOOST_AUTO_TEST_CASE(PreparedGgufFolderPreservesSplitNamesAndRejectsChangedPayload)
{
  TempDirectory temp;
  const auto source = temp.path("download");
  std::filesystem::create_directory(source);
  const auto makeSplit = [](bool first) {
    Bytes bytes;
    bytes.raw("GGUF");
    bytes.u32(3);
    bytes.u64(1);
    bytes.u64(first ? 8 : 2);
    bytes.string("split.no");
    bytes.scalar(2, first ? 0 : 1);
    bytes.string("split.count");
    bytes.scalar(2, 2);
    if (first) {
      bytes.string("general.architecture");
      bytes.u32(8);
      bytes.string("qwen4exp");
      bytes.string("qwen4exp.block_count");
      bytes.scalar(4, 3);
      bytes.string("qwen4exp.nextn_predict_layers");
      bytes.scalar(4, 1);
      bytes.string("qwen4exp.context_length");
      bytes.scalar(4, 32);
      bytes.string("qwen4exp.hyper_connection.count");
      bytes.scalar(4, 4);
      bytes.string("tokenizer.ggml.eos_token_id");
      bytes.scalar(4, 1);
    }
    bytes.string(first ? "per_layer_token_embd.weight" : "token_embd.weight");
    bytes.u32(2);
    bytes.u64(2);
    bytes.u64(4);
    bytes.u32(0);
    bytes.u64(0);
    bytes.value.resize((bytes.value.size() + 31) / 32 * 32 + 8 * sizeof(float));
    return bytes.value;
  };
  const std::string first = "model-00001-of-00002.gguf";
  const std::string second = "model-00002-of-00002.gguf";
  writeFile(source / first, makeSplit(true));
  writeFile(source / second, makeSplit(false));
  NativeJson manifest{{"schema", GGUF_FOLDER_SCHEMA}, {"architecture", "qwen4exp"},
                      {"tokenizerDigest", nativePlanningDigest("folder-tokenizer")},
                      {"shards", NativeJson::array()}};
  for (const auto& name : {first, second}) {
    manifest["shards"].push_back({{"file", name}, {"bytes", std::filesystem::file_size(source / name)},
                                  {"digest", nativeGgufShardSha256(source / name)}});
  }
  const auto manifestPath = temp.path("manifest.json");
  std::ofstream(manifestPath) << manifest;
  const auto handle = prepareNativeGgufFolder(manifestPath, source, temp.path("cache"));
  const auto pin = handle.at("entryId").get<std::string>();
  const auto entry = std::filesystem::path(handle.at("directory").get<std::string>());
  const auto opened = openNativeGgufFolder(entry, pin, 4096, true);
  BOOST_REQUIRE_EQUAL(opened.shards.size(), 2);
  BOOST_CHECK_EQUAL(opened.layerCount, 2);
  BOOST_CHECK_EQUAL(opened.vocabSize, 4);
  BOOST_CHECK_EQUAL(opened.shards.front().path, (entry / first).string());
  BOOST_CHECK(std::filesystem::equivalent(entry / second, source / second));
  {
    const auto wire = nativeCanonicalJson(manifest);
    const auto rejected = temp.path("rejected-material");
    std::size_t transfers = 0;
    bool withdrawn = false;
    const auto transfer = [&] (const std::string& digest, const std::filesystem::path& destination,
                               const std::string&, std::uint64_t) {
      BOOST_CHECK_EQUAL(digest, pin);
      ++transfers;
      std::filesystem::copy_file(source / destination.filename(), destination);
      withdrawn = true;
    };
    BOOST_CHECK_EXCEPTION(stageNativeGgufFolder(wire, rejected, transfer,
      {nativePlanningDigest("wrong-source"), opened.sourceBytes, {}}), std::invalid_argument,
      [] (const auto& error) { return std::string_view(error.what()) ==
                                    "DI_GGUF_FOLDER_MANIFEST_DIGEST"; });
    BOOST_CHECK_EXCEPTION(stageNativeGgufFolder(wire, rejected, transfer,
      {pin, opened.sourceBytes - 1, {}}), std::invalid_argument,
      [] (const auto& error) { return std::string_view(error.what()) ==
                                    "DI_GGUF_FOLDER_SHARD_IDENTITY"; });
    BOOST_CHECK_EQUAL(transfers, 0);
    BOOST_CHECK(!std::filesystem::exists(rejected));

    const auto requireActive = [&] {
      if (withdrawn)
        throw std::runtime_error("fixture work revoked");
    };
    BOOST_CHECK_EXCEPTION(stageNativeGgufFolder(wire, rejected, transfer,
      {pin, opened.sourceBytes, requireActive}), std::runtime_error,
      [] (const auto& error) { return std::string_view(error.what()) == "fixture work revoked"; });
    BOOST_CHECK_EQUAL(transfers, 1);
    BOOST_CHECK(std::filesystem::is_empty(rejected));

    const auto retry = stageNativeGgufFolder(wire, rejected, transfer,
                                             {pin, opened.sourceBytes, {}});
    BOOST_CHECK_EQUAL(retry.at("sourceDigest").get<std::string>(), pin);
    BOOST_CHECK_EQUAL(transfers, 3);
    BOOST_CHECK(stageNativeGgufFolder(wire, rejected, transfer,
                                     {pin, opened.sourceBytes, {}}) == retry);
    BOOST_CHECK_EQUAL(transfers, 3);
  }
  auto pleLayout = opened;
  BOOST_CHECK_EQUAL(nativeGgufFolderPlePath(pleLayout), (entry / first).string());
  std::reverse(pleLayout.shards.begin(), pleLayout.shards.end());
  BOOST_CHECK_EQUAL(nativeGgufFolderPlePath(pleLayout), (entry / first).string());
  pleLayout.shards.erase(pleLayout.shards.begin());
  BOOST_CHECK_EQUAL(nativeGgufFolderPlePath(pleLayout), (entry / first).string());
  pleLayout.shards.push_back(opened.shards.front());
  BOOST_CHECK_EXCEPTION(nativeGgufFolderPlePath(pleLayout), std::invalid_argument,
    [] (const auto& error) { return std::string_view(error.what()) == "DI_GGUF_STRATA_PLE_AMBIGUOUS"; });
  pleLayout.shards = {opened.shards.back()};
  BOOST_CHECK_EXCEPTION(nativeGgufFolderPlePath(pleLayout), std::invalid_argument,
    [] (const auto& error) { return std::string_view(error.what()) == "DI_GGUF_STRATA_PLE_MISSING"; });
  BOOST_CHECK(prepareNativeGgufFolder(manifestPath, source, temp.path("cache")) == handle);
  const auto graph = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-gguf-folder-graph-v1"}, {"manifest", pin}}));
  auto model = fixture::completeModel({"fixture-gguf-folder", pin,
    nativePlanningDigest("folder-identity"), graph, "gguf", "float32", GGUF_FOLDER_ADAPTER, "1"});
  model.adapter.backends = {GGUF_FOLDER_CPU_BACKEND};
  const NativeRoleResourceRequirement resource{{GGUF_FOLDER_CPU_BACKEND}, 1, 0, 0, 0, 0, 1.0};
  const NativeJson catalog{{"schema", "ndnsf-di-native-request-catalog-v1"},
    {"input_format", "OPAQUE"}, {"max_payload_bytes", 4096},
    {"model", nativeParseJson(model.canonicalJson())},
    {"splitter", {{"kind", GGUF_FOLDER_SPLITTER}, {"roles", {"Whole"}},
      {"resources_by_role", {{"Whole", nativeParseJson(resource.canonicalJson())}}}}},
    {"source", {{"data_name", "/requester/model/folder/v=1"}, {"digest", pin},
      {"model_manifest_digest", pin}, {"canonical_graph_digest", graph},
      {"gguf_folder", entry.string()}}},
    {"recipe", {{"artifact_profile_digest", nativePlanningDigest("folder-profile")},
      {"backend_abi", "ndnsf-di-gguf-llama-folder-v1"}, {"quantization", "fixture"},
      {"protection_epoch", "protected-v1"}, {"context_tokens", std::uint64_t{16}}}}};
  const NativeAssemblyControl control{std::chrono::steady_clock::now() + std::chrono::seconds(10),
                                      [] {}, 4096, 4096};
  const auto prepared = NativeRequestCatalog::load(nativeCanonicalJson(catalog), {}, control);
  const auto& candidate = prepared.planningCache->candidates.at(0);
  BOOST_CHECK(candidate.candidate.executionPlan.dependencies.empty());
  auto chatCatalog = catalog;
  auto chatModel = model;
  chatModel.adapterId = GGUF_CHAT_ADAPTER;
  chatModel = fixture::completeModel(std::move(chatModel));
  chatModel.adapter.backends = {GGUF_CHAT_CPU_BACKEND};
  chatCatalog["model"] = nativeParseJson(chatModel.canonicalJson());
  chatCatalog["recipe"]["backend_abi"] = GGUF_CHAT_ABI;
  chatCatalog["splitter"]["resources_by_role"]["Whole"]["backends"] = {GGUF_CHAT_CPU_BACKEND};
  const auto chat = NativeRequestCatalog::load(nativeCanonicalJson(chatCatalog), {}, control);
  const auto& chatCandidate = chat.planningCache->candidates.at(0);
  BOOST_REQUIRE_EQUAL(chatCandidate.roles.size(), 1);
  BOOST_CHECK(chatCandidate.candidate.executionPlan.dependencies.empty());
  BOOST_CHECK(chatCandidate.candidate.roleStateInputsByRole.empty());
  BOOST_CHECK(chatCandidate.candidate.roleStateOutputsByRole.empty());
  const auto& chatRole = chatCandidate.roles.front();
  BOOST_CHECK_EQUAL(chatRole.ggufMaterialIndexDigest, pin);
  BOOST_CHECK_EQUAL(chatRole.artifactDigest, candidate.roles.front().artifactDigest);
  BOOST_CHECK_EQUAL(chatRole.layerBegin, 0);
  BOOST_CHECK_EQUAL(chatRole.layerEnd, opened.layerCount);
  BOOST_CHECK_EQUAL(chatRole.backend, GGUF_CHAT_CPU_BACKEND);
  BOOST_REQUIRE_EQUAL(chatRole.expectedInputs.size(), 1);
  BOOST_REQUIRE_EQUAL(chatRole.expectedOutputs.size(), 1);
  BOOST_CHECK_EQUAL(chatRole.expectedInputs.front().name, "chat_request");
  BOOST_CHECK_EQUAL(chatRole.expectedOutputs.front().name, "chat_response");
  const auto chatTemplate = chat.planningCache->validatedTemplate(
    *chat.preparation->modelRefFor(chat.model.descriptor), chat.cooperativeSplitter.get());
  BOOST_REQUIRE(chatTemplate);
  BOOST_CHECK(!chatTemplate->ggufGeneration());
  {
    const ndn::Name producer("/requester");
    const auto& sourceFree = nativeStoredModelConfigurationIdentity(nativeCanonicalJson(chatCatalog));
    BOOST_CHECK(!nativeParseJson(sourceFree).at("source").contains("gguf_folder"));
    std::map<ndn::Name, std::vector<std::uint8_t>> packets;
    NativeStoredModelPacketIo io;
    io.requireCurrent = [] {};
    io.commit = [&] (NativeStoredModelPacketIo::PacketWires wires, const std::string&) {
      for (auto& wire : wires) {
        const ndn::Data packet{ndn::Block(ndn::span<const std::uint8_t>(wire))};
        BOOST_CHECK(producer.isPrefixOf(packet.getName()));
        BOOST_CHECK(packets.emplace(packet.getName(), std::move(wire)).second);
      }
    };
    io.fetch = [&] (const std::vector<ndn::Name>& names) {
      NativeStoredModelPacketIo::PacketWires wires;
      for (const auto& name : names)
        wires.push_back(packets.at(name));
      return wires;
    };
    ndn::KeyChain keyChain("pib-memory:", "tpm-memory:");
    const auto published = nativePublishStoredPreparedModel(
      keyChain, producer, ndn::Name("/repo"), ndn::Name("/requester/model/gguf"), chat,
      nativeCanonicalJson(chatCatalog), io);
    const auto index = nativeLoadStoredModelCatalog(published.handle, io);
    BOOST_CHECK_EQUAL(index.objects().size(), 5);
    const auto decode = [&] (const std::string& id) {
      const auto raw = nativeReadStoredModelObject(published.handle, index, id, io);
      return nativeParseJson(std::string(raw.begin(), raw.end()));
    };
    BOOST_CHECK(nativeCanonicalJson(decode(index.catalogId())) == sourceFree);
    const auto business = decode(index.manifestId());
    BOOST_CHECK(business.at("schema") == STORED_GGUF_INDEX_SCHEMA);
    BOOST_CHECK(business.at("manifest") == manifest);
    const auto facts = decode("prepared-metadata");
    BOOST_CHECK(facts.at("sourceBytes") == opened.sourceBytes);
    BOOST_CHECK(facts.at("layerCount") == opened.layerCount);
    for (std::size_t number = 0; number != 2; ++number) {
      const auto id = "material-bundle-" + std::to_string(number);
      const auto& name = index.objects().at(id).object.name;
      const auto& file = number == 0 ? first : second;
      BOOST_CHECK(business.at("files").at(file) ==
                  NativeJson::array({name.toUri(ndn::name::UriFormat::CANONICAL)}));
      const auto bytes = nativeReadStoredModelObject(published.handle, index, id, io);
      BOOST_CHECK(bytes == makeSplit(number == 0));
    }
    auto metadataOnlyIo = io;
    metadataOnlyIo.commit = {};
    metadataOnlyIo.fetch = [&] (const std::vector<ndn::Name>& names) {
      for (const auto& name : names) {
        for (const auto& [id, object] : index.objects()) {
          if (id.compare(0, 16, "material-bundle-") == 0)
            BOOST_REQUIRE(!object.object.name.isPrefixOf(name));
        }
      }
      return io.fetch(names);
    };
    auto missingSource = chatCatalog;
    missingSource["source"]["gguf_folder"] = temp.path("absent-source").string();
    const auto restored = nativeOpenStoredPreparedModel(published.handle, metadataOnlyIo, control,
      NATIVE_REQUEST_CATALOG_MAX_BYTES, nativeCanonicalJson(missingSource));
    BOOST_CHECK(!restored.publication);
    BOOST_CHECK_EQUAL(restored.configurationJson, sourceFree);
    BOOST_CHECK_EQUAL(restored.catalog.model.canonicalSourceBytes, opened.sourceBytes);
    const auto& recovered = restored.catalog.planningCache->candidates.at(0);
    BOOST_CHECK_EQUAL(recovered.candidate.candidateDigest, chatCandidate.candidate.candidateDigest);
    BOOST_CHECK_EQUAL(recovered.roles.front().artifactDigest, chatRole.artifactDigest);
    const auto keyIndex = nativeBuildStoredGgufObjectKeyIndex(restored.objects);
    const auto nameOf = [&] (const std::string& id) {
      return restored.objects.objects().at(id).object.name.toUri(ndn::name::UriFormat::CANONICAL);
    };
    const std::set<std::string> expectedNames{
      nameOf("business-root"), nameOf("material-bundle-0"), nameOf("material-bundle-1")};
    BOOST_CHECK_EQUAL(keyIndex->ggufFolderIndexName, nameOf("business-root"));
    BOOST_CHECK(nativeSelectModelObjectKeyDataNames(*keyIndex, recovered.roles.front().nodeIndices)
                == expectedNames);
    BOOST_CHECK_THROW(nativeSelectModelObjectKeyDataNames(*keyIndex, {0}), std::invalid_argument);
    missingSource["recipe"]["context_tokens"] = std::uint64_t{8};
    BOOST_CHECK_EXCEPTION(nativeOpenStoredPreparedModel(published.handle, metadataOnlyIo, control,
        NATIVE_REQUEST_CATALOG_MAX_BYTES, nativeCanonicalJson(missingSource)), std::runtime_error,
      [] (const std::runtime_error& error) {
        return std::string_view(error.what()) == "DI_STORED_MODEL_LOCAL_POLICY_MISMATCH";
      });
  }
  auto invalidChatRole = chatRole;
  invalidChatRole.expectedOutputs.front().name = "logits";
  BOOST_CHECK_THROW(validateNativeAssembly(invalidChatRole), std::invalid_argument);
  const auto chatExecutable = temp.path("chat-sidecar");
  std::filesystem::copy_file(ndnsf::test::testFixturePath("llama-server/managed-chat.py"),
                             chatExecutable);
  std::filesystem::permissions(chatExecutable, std::filesystem::perms::owner_exec,
                               std::filesystem::perm_options::add);
  NativeSelectionProjectionV3 chatProjection;
  chatProjection.assembly = chatRole;
  chatProjection.plan = chatCandidate.candidate.executionPlan;
  chatProjection.planDigest = nativePlanningDigest("chat-plan");
  chatProjection.canonicalArtifactName = "/requester/model/folder/v=1";
  const auto noOnnx = [] () -> NativeModelRunnerSpec { throw std::logic_error("unexpected ONNX"); };
  const auto chatRuntimeFile = temp.path("chat-runtime.json");
  std::ofstream(chatRuntimeFile) << NativeJson{
    {"schema", "ndnsf-di-gguf-chat-runtime-v1"}, {"cache_root", temp.path("cache").string()},
    {"executable", chatExecutable.string()}, {"executable_digest", nativeGgufShardSha256(chatExecutable)},
    {"context_tokens", std::uint32_t{16}}};
  const auto chatDeployment = loadNativeGgufChatDeployment(chatRuntimeFile);
  auto wrongRuntime = chatDeployment;
  wrongRuntime.executableDigest = nativePlanningDigest("other binary");
  const auto chatPidFile = entry / "model-00001-of-00002.pid";
  const std::string verifiedModelName = "authority-verified-chat-model";
  BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(chatProjection, noOnnx, {}, {}, chatDeployment),
    std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "DI_GGUF_CHAT_SELECTION_MISMATCH";
    });
  BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(
    chatProjection, noOnnx, {}, {}, wrongRuntime, verifiedModelName),
    std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "DI_GGUF_CHAT_EXECUTABLE_MISMATCH";
    });
  BOOST_CHECK(!std::filesystem::exists(chatPidFile));
  const auto checkChatResult = [&] (NativeModelRunner& runner) {
    const auto prompt = nativeCanonicalJson(NativeJson{{"model", verifiedModelName},
      {"messages", NativeJson::array({{{"role", "user"}, {"content", "toy"}}})}});
    RoleExecutionContext ctx;
    ctx.inputsByScope.emplace("input", makeEncodedTensorBundle("input", {
      {"chat_request", TensorElementType::UInt8, {static_cast<std::int64_t>(prompt.size())},
       {prompt.begin(), prompt.end()}}}));
    const auto outputs = runner.run(ctx);
    const auto response = decodeTensorBundle(outputs.at("final-response").payload);
    BOOST_REQUIRE_EQUAL(response.size(), 1);
    const auto reply = nativeParseJson(std::string(response[0].payload.begin(),
                                                  response[0].payload.end()));
    BOOST_CHECK(reply.at("choices").at(0).at("message").at("content") == verifiedModelName);
  };
  {
    auto spec = prepareMaintainedNativeRole(
      chatProjection, noOnnx, {}, {}, chatDeployment, verifiedModelName);
    BOOST_CHECK(!validateNativePreparedRunnerSpec(chatProjection, spec));
    bindNativeRunnerPreparationContext(spec, chatProjection, {"/provider/test", "boot", 1, {}});
    RegistryNativeModelRunnerFactory factory;
    registerMaintainedNativeProviderBackends(factory, nullptr);
    factory.freeze();
    const auto runner = factory.create(spec);
    const auto evidence = runner->executionEvidenceSnapshot();
    BOOST_REQUIRE(evidence);
    BOOST_CHECK(!validateNativeProviderRuntimeReadiness(
      *evidence, chatRole.role, GGUF_CHAT_CPU_BACKEND, "cpu:0", chatRole.artifactDigest));
    BOOST_CHECK(validateNativeProviderRuntimeReadiness(
      *evidence, chatRole.role, GGUF_CHAT_CPU_BACKEND, "cpu:1", chatRole.artifactDigest));
    BOOST_CHECK(validateNativeProviderRuntimeReadiness(
      *evidence, chatRole.role, GGUF_CHAT_CPU_BACKEND, "cuda:0", chatRole.artifactDigest));
    checkChatResult(*runner);
  }
  int chatPid = 0;
  BOOST_REQUIRE(static_cast<bool>(std::ifstream(chatPidFile) >> chatPid));
  BOOST_CHECK(!std::filesystem::exists(std::filesystem::path("/proc") / std::to_string(chatPid)));
  {
    const ndn::Name producer("/requester");
    const ndn::Name publicationPrefix("/requester/model/toy");
    const NativeStoredModelReference publication{producer, ndn::Name("/repo"),
      ndn::Name(publicationPrefix).append("root"), nativePlanningDigest("toy-root")};
    const auto indexName = nativeStoredModelObjectName(publicationPrefix, "gguf-index");
    const auto firstChunk = nativeStoredModelObjectName(publicationPrefix, "gguf-first-0");
    const auto secondChunk = nativeStoredModelObjectName(publicationPrefix, "gguf-first-1");
    const auto lastChunk = nativeStoredModelObjectName(publicationPrefix, "gguf-second-0");
    const auto archiveIndex = nativeCanonicalJson(NativeJson{
      {"schema", STORED_GGUF_INDEX_SCHEMA}, {"manifest", manifest},
      {"files", {{first, {firstChunk.toUri(ndn::name::UriFormat::CANONICAL),
                          secondChunk.toUri(ndn::name::UriFormat::CANONICAL)}},
                 {second, {lastChunk.toUri(ndn::name::UriFormat::CANONICAL)}}}}});
    const std::vector<std::uint8_t> key(32, 19);
    auto selected = std::make_shared<NativeStoredModelObjectKeyLease>(
      publication, ndn::Name("/repo/retained"));
    auto incomplete = std::make_shared<NativeStoredModelObjectKeyLease>(
      publication, ndn::Name("/repo/retained"));
    std::map<ndn::Name, std::vector<std::uint8_t>> ciphertext;
    const auto seal = [&] (const ndn::Name& name, std::vector<std::uint8_t> data) {
      NativeStoredModelObject object;
      ciphertext.emplace(name, nativeSealStoredModelObject(key, producer, name, data, object));
      selected->add({object, 128}, nativeStoredModelObjectKey(key, producer, name));
      if (name != lastChunk)
        incomplete->add({object, 128}, nativeStoredModelObjectKey(key, producer, name));
    };
    seal(indexName, {archiveIndex.begin(), archiveIndex.end()});
    const auto firstFile = makeSplit(true);
    const auto splitAt = firstFile.begin() + 64;
    seal(firstChunk, {firstFile.begin(), splitAt});
    seal(secondChunk, {splitAt, firstFile.end()});
    seal(lastChunk, makeSplit(false));
    selected->finalize();
    incomplete->finalize();
    auto cold = chatDeployment;
    cold.cacheRoot = temp.path("cold-gguf");
    auto selectedChat = chatProjection;
    selectedChat.canonicalArtifactName = indexName.toUri();
    selectedChat.hasGrantBinding = true;
    selectedChat.storedModelObjectKeyLease = incomplete;
    std::vector<ndn::Name> reads;
    const NativeStoredObjectReader read = [&] (const ndn::Name& name) -> std::optional<ndn::Buffer> {
      reads.push_back(name);
      const auto bytes = selectedChat.storedModelObjectKeyLease->open(name, ciphertext.at(name));
      return ndn::Buffer(bytes.begin(), bytes.end());
    };
    BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(selectedChat, noOnnx, {}, [] {}, cold,
      verifiedModelName, "/requester", read), std::invalid_argument, [] (const auto& error) {
        return std::string_view(error.what()) == "DI_GGUF_STORED_CHUNK_NOT_ADMITTED";
      });
    BOOST_CHECK(reads == std::vector<ndn::Name>{indexName});
    BOOST_CHECK(!std::filesystem::exists(cold.cacheRoot));

    selectedChat.storedModelObjectKeyLease = selected;
    reads.clear();
    const auto revoke = [&] {
      if (reads.size() >= 2)
        throw std::runtime_error("fixture revoked stored GGUF");
    };
    BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(selectedChat, noOnnx, {}, revoke, cold,
      verifiedModelName, "/requester", read), std::runtime_error, [] (const auto& error) {
        return std::string_view(error.what()) == "fixture revoked stored GGUF";
      });
    BOOST_CHECK_EQUAL(reads.size(), 2);
    BOOST_CHECK(std::filesystem::is_empty(cold.cacheRoot));

    reads.clear();
    auto spec = prepareMaintainedNativeRole(selectedChat, noOnnx, {}, [] {}, cold,
                                            verifiedModelName, "/requester", read);
    const std::vector<ndn::Name> expectedReads{indexName, firstChunk, secondChunk, lastChunk};
    BOOST_CHECK(reads == expectedReads);
    BOOST_CHECK_EQUAL(nativeGgufShardSha256(spec.path),
                      manifest["shards"][0]["digest"].get<std::string>());
    bindNativeRunnerPreparationContext(spec, selectedChat, {"/provider/test", "boot", 1, {}});
    RegistryNativeModelRunnerFactory factory;
    registerMaintainedNativeProviderBackends(factory, nullptr);
    factory.freeze();
    auto runner = factory.create(spec);
    const std::filesystem::path staged(spec.path);
    spec = {};
    BOOST_CHECK(std::filesystem::is_regular_file(staged));
    checkChatResult(*runner);
    runner.reset();
    BOOST_CHECK(std::filesystem::is_empty(cold.cacheRoot));
  }
  NativeSelectionProjectionV3 projection;
  projection.assembly = candidate.roles.at(0);
  projection.canonicalArtifactName = "/requester/model/folder/v=1";
  projection.generationContract.enabled = true;
  projection.generationContract.tokenizerDigest =
    manifest.at("tokenizerDigest").get<std::string>();
  NativeModelRunnerSpec declared;
  declared.role = "Whole";
  declared.kind = "gguf";
  declared.backend = GGUF_FOLDER_CPU_BACKEND;
  declared.metadata = {{"ggufBackendAbi", projection.assembly.backendAbi},
    {"ggufModelManifestDigest", pin}, {"ggufMaterialIndexDigest", pin},
    {"ggufShardDirectory", entry.string()}, {"gguf_runner", "/installed/bin/gguf-runner"},
    {"gguf_context_tokens", "16"}, {"gguf_moe_cache_cpu_share_pct", "25"}};
  const auto onnx = []() -> NativeModelRunnerSpec { throw std::logic_error("unexpected ONNX"); };
  const auto deployments = nativeGgufPipelineDeployments({{"Whole", declared}});
  const auto local = prepareMaintainedNativeRole(projection, onnx, deployments);
  BOOST_REQUIRE(local.ggufPipelineMaterials);
  BOOST_CHECK(!validateNativePreparedRunnerSpec(projection, local));
  BOOST_CHECK_EQUAL(local.metadata.at("gguf_moe_cache_cpu_share_pct"), "25");
  BOOST_CHECK_EQUAL(local.ggufPipelineMaterials->shards.size(), 2);
  auto servingDeclared = declared;
  servingDeclared.metadata["gguf_keep_model_resident"] = "true";
  const auto servingDeployments = nativeGgufPipelineDeployments({{"Whole", servingDeclared}});
  const auto served = prepareMaintainedNativeRole(projection, onnx, servingDeployments);
  BOOST_REQUIRE(served.ggufPipelineMaterials);
  BOOST_CHECK(served.ggufPipelineMaterials->residentSlot != nullptr);
  BOOST_REQUIRE_EQUAL(served.ggufPipelineMaterials->shards.size(), 2);
  BOOST_REQUIRE_EQUAL(served.ggufPipelineMaterials->shardIdentities.size(), 2);
  BOOST_CHECK_EQUAL(served.ggufPipelineMaterials->shards[0].path,
                    local.ggufPipelineMaterials->shards[0].path);
  BOOST_CHECK_EQUAL(served.ggufPipelineMaterials->shards[1].path,
                    local.ggufPipelineMaterials->shards[1].path);
  BOOST_CHECK(served.ggufPipelineMaterials->shardIdentities[0] ==
              nativeGgufFileIdentity(entry / first));
  BOOST_CHECK(served.ggufPipelineMaterials->shardIdentities[1] ==
              nativeGgufFileIdentity(entry / second));
  std::uint32_t activeChecks = 0;
  BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(projection, onnx, servingDeployments,
    [&activeChecks] {
      if (++activeChecks == 3)
        throw std::runtime_error("fixture cancelled");
    }), std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "fixture cancelled";
    });
  auto splitCatalog = catalog;
  splitCatalog["splitter"]["roles"] = {"Front", "Back"};
  splitCatalog["splitter"]["cuts"] = {std::uint64_t{1}};
  const auto resourceJson = nativeParseJson(resource.canonicalJson());
  splitCatalog["splitter"]["resources_by_role"] = {{"Front", resourceJson},
                                                   {"Back", resourceJson}};
  splitCatalog["recipe"]["backend_abi"] = GGUF_FOLDER_RANGE_ABI;
  const auto pp = NativeRequestCatalog::load(nativeCanonicalJson(splitCatalog), {}, control);
  const auto& splitCandidate = pp.planningCache->candidates.at(0);
  BOOST_REQUIRE_EQUAL(splitCandidate.roles.size(), 2);
  const auto& front = splitCandidate.roles[0];
  const auto& back = splitCandidate.roles[1];
  BOOST_CHECK_EQUAL(front.layerEnd, 1);
  BOOST_CHECK_EQUAL(back.layerBegin, 1);
  BOOST_CHECK_EQUAL(back.layerEnd, 2);
  BOOST_CHECK_NE(front.artifactDigest, back.artifactDigest);
  BOOST_REQUIRE_EQUAL(splitCandidate.candidate.executionPlan.dependencies.size(), 1);
  const auto& dependency = splitCandidate.candidate.executionPlan.dependencies[0];
  BOOST_CHECK_EQUAL(dependency.objectNameTemplate,
    "{producerProvider}/NDNSF/DI/GgufFolder/Pipeline/"
    "{sessionId}/{producerRole}/{keyScope}/{sequence}");
  BOOST_CHECK(dependency.tensors == (std::vector<std::string>{"h.1", "position_ids.1", "input_ids.1"}));

  auto strataModel = model;
  strataModel.adapter.backends = {GGUF_STRATA_CUDA_BACKEND};
  const NativeRoleResourceRequirement strataResource{
    {GGUF_STRATA_CUDA_BACKEND}, 1, 0, 0, 0, 0, 1.0};
  auto strataCatalog = splitCatalog;
  strataCatalog["model"] = nativeParseJson(strataModel.canonicalJson());
  const auto strataResourceJson = nativeParseJson(strataResource.canonicalJson());
  strataCatalog["splitter"]["resources_by_role"] = {{"Front", strataResourceJson},
                                                     {"Back", strataResourceJson}};
  strataCatalog["recipe"]["backend_abi"] = GGUF_STRATA_RANGE_ABI;
  const auto strata = NativeRequestCatalog::load(nativeCanonicalJson(strataCatalog), {}, control);
  const auto& strataRoles = strata.planningCache->candidates.at(0).roles;
  BOOST_REQUIRE_EQUAL(strataRoles.size(), 2u);
  const auto geometry = nativeGgufStrataGeometry(opened);
  BOOST_CHECK_EQUAL(geometry.layerCount, 2u);
  BOOST_CHECK_EQUAL(geometry.embeddingWidth, 2u);
  BOOST_CHECK_EQUAL(geometry.prefillWidth, 8u);
  BOOST_CHECK_EQUAL(geometry.verifyWidth, 14u);
  const auto boundaryWidth = [] (const auto& ports,
                                 const std::string& name) -> std::optional<std::int64_t> {
    const auto found = std::find_if(ports.begin(), ports.end(),
      [&] (const auto& port) { return port.name == name; });
    if (found == ports.end() || found->shape.size() != 3)
      return std::nullopt;
    const auto* width = std::get_if<std::int64_t>(&found->shape.back());
    return width == nullptr ? std::nullopt : std::optional<std::int64_t>(*width);
  };
  const auto frontOutputWidth = boundaryWidth(strataRoles.front().expectedOutputs, "h.1");
  const auto backInputWidth = boundaryWidth(strataRoles.back().expectedInputs, "h.1");
  const auto backLogitsWidth = boundaryWidth(strataRoles.back().expectedOutputs, "logits");
  BOOST_REQUIRE(frontOutputWidth);
  BOOST_REQUIRE(backInputWidth);
  BOOST_REQUIRE(backLogitsWidth);
  BOOST_CHECK_EQUAL(*frontOutputWidth, std::int64_t{14});
  BOOST_CHECK_EQUAL(*backInputWidth, std::int64_t{14});
  BOOST_CHECK_EQUAL(*backLogitsWidth, std::int64_t{4});

  // A role-free Provider sees only its cache root until Selection chooses a range.
  const NativeStrataCache cache(entry.parent_path());
  const std::string engine = "toy engine";
  const NativeJson profile{{"schema", GGUF_STRATA_SCHEMA}, {"sourceDigest", pin},
    {"arguments", {"{root}/engine", "--max-context", "16", "--ple-gguf", "{ple}"}},
    {"files", {{{"path", "engine"}, {"bytes", engine.size()},
                {"digest", nativePlanningDigest(engine)}}}}};
  const auto profileWire = nativeCanonicalJson(profile);
  const auto profileId = nativePlanningDigest(profileWire);
  const auto runtime = cache.root / "profiles" / profileId.substr(7);
  std::filesystem::create_directories(runtime);
  std::ofstream(runtime / "profile.json") << profileWire;
  std::ofstream(runtime / "engine") << engine;
  for (const auto& stage : strataRoles) {
    auto selected = projection;
    selected.assembly = stage;
    selected.assembly.deviceSet = {"cuda:0"};
    selected.assembly.artifactProfileDigest = profileId;
    auto& generation = selected.generationContract;
    generation.maxGeneratedTokens = 2;
    generation.samplingMode = "Greedy";
    generation.samplingTemperature = 0;
    generation.samplingRepetitionPenalty = 1;
    generation.eosTokenIds = {opened.eosTokenId};
    const auto bound = cache.resolve(selected.assembly);
    BOOST_CHECK_EQUAL(bound.shardDirectory, entry);
    const auto prepared = prepareMaintainedNativeRole(
      selected, onnx, {{stage.selectedRole, bound}});
    BOOST_REQUIRE(prepared.ggufPipelineMaterials);
    const auto& material = *prepared.ggufPipelineMaterials;
    BOOST_REQUIRE(material.strata);
    BOOST_CHECK(material.residentSlot == cache.residentSlot);
    BOOST_CHECK_EQUAL(material.strata->contextTokens, 16);
    const auto& args = material.strata->arguments;
    BOOST_CHECK_EQUAL(requireStrataOption(args, "--ple-gguf"), (entry / first).string());
    BOOST_CHECK_EQUAL(requireStrataOption(args, "--ndnsf-stage-begin"),
                      std::to_string(stage.layerBegin));
    BOOST_CHECK_EQUAL(requireStrataOption(args, "--ndnsf-stage-end"),
                      std::to_string(stage.layerEnd));
    selected.assembly.artifactProfileDigest = "sha256:../outside";
    BOOST_CHECK_THROW(cache.resolve(selected.assembly), std::invalid_argument);
    selected.assembly = stage;
    selected.assembly.modelManifestDigest = nativePlanningDigest("other source");
    BOOST_CHECK_THROW(cache.resolve(selected.assembly), std::invalid_argument);
  }

  auto brokenSplit = splitCatalog;
  brokenSplit["splitter"]["cuts"] = {std::uint64_t{2}};
  BOOST_CHECK_THROW(NativeRequestCatalog::load(nativeCanonicalJson(brokenSplit), {}, control),
                    std::invalid_argument);
  auto wrongTokenizer = projection;
  wrongTokenizer.generationContract.tokenizerDigest = nativePlanningDigest("other-tokenizer");
  BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(wrongTokenizer, onnx, deployments),
    std::invalid_argument, [](const auto& error) {
      return std::string(error.what()) == "DI_GGUF_FOLDER_ROLE_BINDING";
    });
  {
    std::fstream changed(entry / second, std::ios::binary | std::ios::in | std::ios::out);
    changed.seekp(-1, std::ios::end);
    changed.put('x');
    BOOST_REQUIRE(changed.good());
  }
  BOOST_CHECK_EXCEPTION(openNativeGgufFolder(entry, pin, 4096, true), std::invalid_argument,
    [](const auto& error) { return std::string(error.what()) == "DI_GGUF_FOLDER_SHARD_DIGEST"; });
  BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(projection, onnx, servingDeployments),
    std::invalid_argument, [](const auto& error) {
      return std::string(error.what()) == "DI_GGUF_FOLDER_SHARD_DIGEST";
    });
}

BOOST_AUTO_TEST_CASE(StrataGeometryDerivesFromQwen4FolderFacts)
{
  NativeGgufFolder folder;
  folder.architecture = "qwen4exp";
  folder.layerCount = 6;
  folder.embeddingWidth = 8;
  folder.residualStreams = 4;
  const auto geometry = nativeGgufStrataGeometry(folder);
  BOOST_CHECK_EQUAL(geometry.layerCount, 6u);
  BOOST_CHECK_EQUAL(geometry.embeddingWidth, 8u);
  BOOST_CHECK_EQUAL(geometry.prefillWidth, 32u);
  BOOST_CHECK_EQUAL(geometry.verifyWidth, 44u);

  const auto rejects = [&] (auto change) {
    auto wrong = folder;
    change(wrong);
    BOOST_CHECK_EXCEPTION(nativeGgufStrataGeometry(wrong), std::invalid_argument,
      [] (const auto& error) {
        return std::string_view(error.what()) == "DI_GGUF_STRATA_GEOMETRY";
      });
  };
  rejects([] (auto& value) { value.architecture = "llama"; });
  rejects([] (auto& value) { value.residualStreams = 2; });
  rejects([] (auto& value) { value.layerCount = 0; });
  rejects([] (auto& value) { value.embeddingWidth = 0; });
  rejects([] (auto& value) { value.embeddingWidth = 16385; });
}

BOOST_AUTO_TEST_CASE(IndexValidatesTypesShapesOffsetsAndMetadata)
{
  TempDirectory directory;
  const auto path = directory.path("model-00001-of-00006.gguf");
  writeFile(path, makeShard({kGate, kEngram}, true));

  const auto index = nativeReadGgufShardIndex(path);
  BOOST_CHECK_EQUAL(index.version, 3u);
  BOOST_CHECK_EQUAL(index.alignment, 32u);
  BOOST_CHECK_EQUAL(index.tensors.size(), 2u);
  BOOST_CHECK_EQUAL(index.metadata.at("general.alignment"), "32");
  BOOST_CHECK_EQUAL(index.metadata.at("split.no"), "0");
  BOOST_CHECK_EQUAL(index.metadata.at("tokenizer.ggml.tokens"), "<array>");
  BOOST_CHECK_GT(index.dataOffset, 0u);
  BOOST_CHECK_EQUAL(index.dataOffset, index.fileSize - 512);
  BOOST_CHECK_EQUAL(index.tensors[0].name, kGate.name);
  BOOST_CHECK_EQUAL(static_cast<std::uint32_t>(index.tensors[0].type),
                    static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS));
  BOOST_CHECK_EQUAL(index.tensors[0].dataBytes, 132u);
  BOOST_CHECK_EQUAL(index.tensors[0].absoluteOffset, index.dataOffset);
  BOOST_CHECK_EQUAL(index.tensors[1].name, kEngram.name);
  BOOST_CHECK_EQUAL(static_cast<std::uint32_t>(index.tensors[1].type),
                    static_cast<std::uint32_t>(GgufTensorType::IQ4_NL));
  BOOST_CHECK_EQUAL(index.tensors[1].dataBytes, 18u);
  BOOST_CHECK_EQUAL(index.tensors[1].absoluteOffset, index.dataOffset + 256);
  BOOST_CHECK_EQUAL(index.fileSize, std::filesystem::file_size(path));
  BOOST_CHECK_EQUAL(nativeGgufTensorBytes(GgufTensorType::IQ2_XXS, {256, 2}), 132u);
  BOOST_CHECK_EQUAL(nativeGgufTensorBytes(GgufTensorType::IQ4_NL, {32}), 18u);
}

BOOST_AUTO_TEST_CASE(IndexAcceptsMetadataOnlyShardWithoutAlignmentPadding)
{
  TempDirectory directory;
  const auto path = directory.path("metadata-only.gguf");
  // Metadata-only shards have zero tensors and may end before the alignment
  // padding of the tensor-info table; the aligned data offset can exceed EOF
  // by up to alignment-1 bytes.
  Bytes bytes;
  bytes.raw("GGUF");
  bytes.u32(3);
  bytes.u64(0);
  bytes.u64(2);
  bytes.string("general.alignment");
  bytes.scalar(4, 32);
  bytes.string("split.no");
  bytes.scalar(4, 0);
  const auto headerBytes = bytes.value.size();
  while (bytes.value.size() % 32 != 0)
    bytes.value.push_back(0);
  BOOST_REQUIRE_GT(bytes.value.size(), headerBytes);
  bytes.value.resize(headerBytes);
  writeFile(path, bytes.value);

  const auto index = nativeReadGgufShardIndex(path);
  BOOST_CHECK(index.tensors.empty());
  BOOST_CHECK_EQUAL(index.fileSize, headerBytes);
  BOOST_CHECK_EQUAL(index.dataOffset, headerBytes);
  BOOST_CHECK_EQUAL(index.dataOffset, index.fileSize);

  // A non-empty shard whose aligned data offset exceeds EOF must still fail.
  const auto unexpected = directory.path("truncated-payload.gguf");
  auto truncated = makeShard({kGate}, false, 3, 0);
  BOOST_REQUIRE_EQUAL(truncated.size() % 32, 0u);
  truncated.resize(truncated.size() - 1);
  writeFile(unexpected, truncated);
  BOOST_CHECK_EQUAL(errorCode(unexpected).rfind("GGUF_DATA_OFFSET", 0), 0u);
}

BOOST_AUTO_TEST_CASE(IndexReadsAdditionalPackedTensorTypes)
{
  TempDirectory directory;
  const auto path = directory.path("packed.gguf");
  for (const auto& [id, block, bytes, name] :
       std::array<std::tuple<std::uint32_t, std::uint64_t, std::uint64_t, const char*>, 14>{{
         {34, 256, 54, "TQ1_0"}, {35, 256, 66, "TQ2_0"}, {39, 32, 17, "MXFP4"},
         {40, 64, 36, "NVFP4"}, {41, 128, 18, "Q1_0"},
         // Q1_M tensor types present in the frozen 1214 census.
         {8, 32, 34, "Q8_0"}, {13, 256, 176, "Q5_K"}, {14, 256, 210, "Q6_K"},
         {16, 256, 66, "IQ2_XXS"}, {17, 256, 74, "IQ2_XS"},
         {19, 256, 50, "IQ1_S"}, {20, 32, 18, "IQ4_NL"},
         {22, 256, 82, "IQ2_S"}, {29, 256, 56, "IQ1_M"}}}) {
    writeFile(path, makeShard({{"toy.weight", {block, 2}, id, 0}}));
    const auto index = nativeReadGgufShardIndex(path);
    BOOST_REQUIRE_EQUAL(index.tensors.size(), 1u);
    BOOST_CHECK_EQUAL(nativeGgufTensorTypeName(index.tensors.front().type), name);
    BOOST_CHECK_EQUAL(index.tensors.front().dataBytes, 2 * bytes);
  }
}

BOOST_AUTO_TEST_CASE(IndexRejectsMalformedHeadersAndBounds)
{
  TempDirectory directory;
  const auto write = [&](const std::string& name, std::vector<std::uint8_t> bytes) {
    const auto path = directory.path(name);
    writeFile(path, std::move(bytes));
    return path;
  };

  auto badMagic = makeShard({kGate});
  badMagic[0] = 'X';
  BOOST_CHECK_EQUAL(errorCode(write("magic.gguf", badMagic)).rfind("GGUF_MAGIC", 0), 0u);

  BOOST_CHECK_EQUAL(errorCode(write("version.gguf", makeShard({kGate}, false, 2)))
                      .rfind("GGUF_VERSION", 0), 0u);

  BOOST_CHECK_EQUAL(errorCode(write("type.gguf", makeShard({{kGate.name, {256},
                     999, 0}}))).rfind("GGUF_TENSOR_TYPE_UNSUPPORTED", 0), 0u);

  BOOST_CHECK_EQUAL(errorCode(write("bounds.gguf", makeShard({{kGate.name, {256, 2},
                     static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 1024}})))
                      .rfind("GGUF_TENSOR_BOUNDS", 0), 0u);

  BOOST_CHECK_EQUAL(errorCode(write("align.gguf", makeShard({{kGate.name, {256, 2},
                     static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 1}})))
                      .rfind("GGUF_TENSOR_ALIGNMENT", 0), 0u);

  BOOST_CHECK_EQUAL(errorCode(write("duplicate.gguf", makeShard({kGate, kGate})))
                      .rfind("GGUF_TENSOR_DUPLICATE", 0), 0u);

  auto hugeCount = makeShard({kGate});
  const std::uint64_t huge = 1'000'000;
  for (unsigned index = 0; index < 8; ++index)
    hugeCount[8 + index] = static_cast<std::uint8_t>(huge >> (8 * index));
  BOOST_CHECK_EQUAL(errorCode(write("huge-count.gguf", std::move(hugeCount)))
                      .rfind("GGUF_TENSOR_COUNT", 0), 0u);

  auto truncated = makeShard({kGate});
  truncated.resize(12);
  BOOST_CHECK_EQUAL(errorCode(write("truncated.gguf", std::move(truncated)))
                      .rfind("GGUF_TRUNCATED", 0), 0u);

  BOOST_CHECK_EQUAL(errorCode(write("duplicate-metadata.gguf",
                     makeShard({kGate}, false, 3, 512, true)))
                      .rfind("GGUF_METADATA_DUPLICATE", 0), 0u);

  BOOST_CHECK_EQUAL(errorCode(write("overlap.gguf", makeShard({
                     {kGate.name, {256, 2}, static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 0},
                     {"blk.0.other", {32}, static_cast<std::uint32_t>(GgufTensorType::IQ4_NL), 32}})))
                      .rfind("GGUF_TENSOR_OVERLAP", 0), 0u);
}

BOOST_AUTO_TEST_CASE(MaterialIndexIsCanonicalAndBindsShardDigest)
{
  TempDirectory directory;
  const auto path = directory.path("model-00001-of-00006.gguf");
  writeFile(path, makeShard({kGate, kEngram}));
  const auto json = nativeGgufMaterialIndexJson({path});
  const auto document = ndnsf::di::nativeParseJson(json);
  BOOST_CHECK_EQUAL(document.at("schema").get<std::string>(),
                    "ndnsf-di-gguf-material-index-v2");
  BOOST_CHECK_EQUAL(document.at("blockBytes").get<std::uint64_t>(), 1024u * 1024u);
  BOOST_REQUIRE_EQUAL(document.at("shards").size(), 1u);
  const auto& shard = document.at("shards").at(0);
  BOOST_CHECK_EQUAL(shard.at("path").get<std::string>(), path.string());
  BOOST_CHECK_EQUAL(shard.at("bytes").get<std::uint64_t>(),
                    std::filesystem::file_size(path));
  BOOST_CHECK_EQUAL(shard.at("sha256").get<std::string>().rfind("sha256:", 0), 0u);
  BOOST_CHECK_EQUAL(shard.at("sha256").get<std::string>().size(), 71u);
  BOOST_REQUIRE_EQUAL(shard.at("blockDigests").size(), 1u);
  BOOST_CHECK(shard.at("blockDigests").at(0) == shard.at("sha256"));
  BOOST_REQUIRE_EQUAL(shard.at("tensors").size(), 2u);
  BOOST_CHECK_EQUAL(shard.at("tensors").at(0).at("type").get<std::string>(), "IQ2_XXS");
  BOOST_CHECK_EQUAL(shard.at("tensors").at(0).at("bytes").get<std::uint64_t>(), 132u);
  BOOST_CHECK_THROW(nativeGgufMaterialIndexJson({path, path}), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(TensorRolesAreGroupedWithoutInferringExecution)
{
  TempDirectory directory;
  const auto path = directory.path("roles.gguf");
  writeFile(path, makeShard({
    {"token_embd.weight", {256}, static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 0},
    {"blk.0.attn_q.weight", {256}, static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 256},
    {"blk.0.ffn_gate_exps.weight", {256}, static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 512},
    {"blk.1.engram.weight", {32}, static_cast<std::uint32_t>(GgufTensorType::IQ4_NL), 768},
    {"output_norm.weight", {256}, static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 1024},
  }, false, 3, 2048));
  const auto index = nativeReadGgufShardIndex(path);
  const auto roles = nativeClassifyGgufTensors(index);
  BOOST_REQUIRE_EQUAL(roles.size(), 5u);
  bool fixedEmbedding = false;
  bool dense = false;
  bool routed = false;
  bool engram = false;
  bool finalNorm = false;
  for (const auto& role : roles) {
    if (role.role == "fixed.embedding") fixedEmbedding = role.kind == GgufTensorRoleKind::FIXED;
    if (role.role == "layer.0.dense") dense = role.kind == GgufTensorRoleKind::LAYER_DENSE;
    if (role.role == "layer.0.routed_experts")
      routed = role.kind == GgufTensorRoleKind::ROUTED_EXPERT;
    if (role.role == "layer.1.engram") engram = role.kind == GgufTensorRoleKind::ENGRAM;
    if (role.role == "fixed.final_norm") finalNorm = role.kind == GgufTensorRoleKind::FIXED;
  }
  BOOST_CHECK(fixedEmbedding);
  BOOST_CHECK(dense);
  BOOST_CHECK(routed);
  BOOST_CHECK(engram);
  BOOST_CHECK(finalNorm);
  const auto document = ndnsf::di::nativeParseJson(nativeGgufMaterialIndexJson({path}));
  BOOST_CHECK_GE(document.at("shards").at(0).at("roles").size(), 5u);
}

BOOST_AUTO_TEST_CASE(TensorRangeReaderIsBounded)
{
  TempDirectory directory;
  const auto path = directory.path("range.gguf");
  writeFile(path, makeShard({kGate, kEngram}));
  const auto index = nativeReadGgufShardIndex(path);
  const auto first = index.tensors[0];
  {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    BOOST_REQUIRE(file);
    file.seekp(static_cast<std::streamoff>(first.absoluteOffset));
    const std::string payload = "range-payload";
    file.write(payload.data(), static_cast<std::streamsize>(payload.size()));
  }
  const auto bytes = nativeReadGgufTensorRange(path, index, first.name, 0, 13);
  BOOST_CHECK_EQUAL(std::string(bytes.begin(), bytes.end()), "range-payload");
  BOOST_CHECK_THROW(nativeReadGgufTensorRange(path, index, first.name,
                     first.dataBytes - 1, 2), std::runtime_error);
  BOOST_CHECK_THROW(nativeReadGgufTensorRange(path, index, "missing", 0, 1),
                    std::runtime_error);
}

BOOST_AUTO_TEST_CASE(RoleClosureValidatesAllLayersAndEngram)
{
  TempDirectory directory;
  std::vector<TensorSpec> tensors;
  std::uint64_t offset = 0;
  const auto add = [&](const std::string& name, GgufTensorType type,
                       std::vector<std::uint64_t> shape) {
    tensors.push_back({name, std::move(shape), static_cast<std::uint32_t>(type), offset});
    offset += nativeGgufTensorBytes(type, tensors.back().shape);
    offset = (offset + 31) / 32 * 32;
  };
  add("token_embd.weight", GgufTensorType::IQ2_XXS, {256});
  add("output.weight", GgufTensorType::IQ2_XXS, {256});
  add("output_norm.weight", GgufTensorType::F32, {256});
  add("per_layer_token_embd.weight", GgufTensorType::IQ4_NL, {32});
  for (std::uint64_t layer = 0; layer < 40; ++layer) {
    add("blk." + std::to_string(layer) + ".attn_q.weight",
        GgufTensorType::IQ2_XXS, {256});
    add("blk." + std::to_string(layer) + ".ffn_gate_exps.weight",
        GgufTensorType::IQ2_XXS, {256});
    add("blk." + std::to_string(layer) + ".ffn_gate_shexp.weight",
        GgufTensorType::IQ2_XXS, {256});
    if (layer == 1 || layer == 14)
      add("blk." + std::to_string(layer) + ".engram_gate.weight",
          GgufTensorType::IQ2_XXS, {256});
  }
  const auto path = directory.path("roles-full.gguf");
  writeFile(path, makeShard(tensors, false, 3, offset, false, 40));
  const auto document = ndnsf::di::nativeParseJson(
    nativeGgufRoleMaterialIndexJson({path}));
  BOOST_CHECK_EQUAL(document.at("blockCount").get<std::uint64_t>(), 40u);
  BOOST_CHECK_EQUAL(document.at("shardCount").get<std::uint64_t>(), 1u);
  BOOST_CHECK_GE(document.at("roles").size(), 126u);

  const auto duplicate = directory.path("roles-duplicate.gguf");
  writeFile(duplicate, makeShard({tensors.front()}, false, 3, 96));
  BOOST_CHECK_EXCEPTION(nativeGgufRoleMaterialIndexJson({path, duplicate}),
    std::runtime_error, [](const std::runtime_error& error) {
      return std::string(error.what()).rfind("GGUF_ROLE_TENSOR_DUPLICATE", 0) == 0;
    });

  // Drop one layer's routed-expert tensor and require closure to fail.
  std::vector<TensorSpec> incomplete;
  for (const auto& tensor : tensors)
    if (tensor.name != "blk.7.ffn_gate_exps.weight")
      incomplete.push_back(tensor);
  const auto broken = directory.path("roles-broken.gguf");
  writeFile(broken, makeShard(incomplete, false, 3, offset, false, 40));
  BOOST_CHECK_EXCEPTION(nativeGgufRoleMaterialIndexJson({broken}),
    std::runtime_error, [](const std::runtime_error& error) {
      return std::string(error.what()).rfind("GGUF_ROLE_CLOSURE_MISSING", 0) == 0;
    });

  auto extra = tensors;
  extra.push_back({"blk.40.attn_q.weight", {256},
                   static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), offset});
  const auto extraPath = directory.path("roles-extra.gguf");
  writeFile(extraPath, makeShard(extra, false, 3, offset + 256, false, 40));
  BOOST_CHECK_EXCEPTION(nativeGgufRoleMaterialIndexJson({extraPath}),
    std::runtime_error, [](const std::runtime_error& error) {
      return std::string(error.what()).rfind("GGUF_ROLE_LAYER_OUT_OF_RANGE", 0) == 0;
    });

  const auto indexFile = directory.path("material-index.json");
  const auto roleFile = directory.path("role-materials.json");
  const auto inventory = nativeGgufMaterialIndexJson({path});
  const auto identity = ndnsf::di::nativePlanningDigest(inventory);
  std::ofstream(indexFile) << inventory;
  std::ofstream(roleFile) << nativeGgufRoleMaterialsFromIndex(indexFile);
  const auto stage = directory.path("staged");
  std::filesystem::create_directory(stage);
  const auto stagedShard = stage / path.filename();
  std::filesystem::rename(path, stagedShard);
  const auto reopened = nativeOpenPinnedGgufRoleMaterialIndexFile(indexFile, roleFile,
                                                                 identity, stage);
  BOOST_REQUIRE_EQUAL(reopened.size(), 1u);
  BOOST_CHECK_EQUAL(reopened.front().path, stagedShard.string());
  const auto bytes = nativeReadGgufTensorRange(stagedShard, reopened.front(),
                                              tensors.front().name, 0, 1);
  BOOST_REQUIRE_EQUAL(bytes.size(), 1u);
  BOOST_CHECK_EQUAL(bytes[0], 0u);

  const auto replaced = directory.path("outside-stage.gguf");
  std::filesystem::rename(stagedShard, replaced);
  std::filesystem::create_symlink(replaced, stagedShard);
  BOOST_CHECK_EXCEPTION(nativeOpenPinnedGgufRoleMaterialIndexFile(indexFile, roleFile,
                                                                  identity, stage),
    std::runtime_error, [](const std::runtime_error& error) {
      return std::string(error.what()).rfind("GGUF_OPEN_FAILED", 0) == 0;
    });

  const auto duplicateDirectory = directory.path("duplicate");
  std::filesystem::create_directory(duplicateDirectory);
  const auto sameName = duplicateDirectory / path.filename();
  writeFile(path, makeShard(tensors, false, 3, offset, false, 40));
  writeFile(sameName, makeShard({kGate}));
  const auto ambiguous = nativeGgufMaterialIndexJson({path, sameName});
  std::ofstream(indexFile) << ambiguous;
  BOOST_CHECK_EXCEPTION(nativeOpenPinnedGgufRoleMaterialIndexFile(
    indexFile, roleFile, ndnsf::di::nativePlanningDigest(ambiguous), stage),
    std::runtime_error, [](const std::runtime_error& error) {
      return std::string(error.what()).rfind("GGUF_SHARD_FILENAME_DUPLICATE", 0) == 0;
    });
}

BOOST_AUTO_TEST_CASE(PinnedMaterialReopensOnlyTheRequestedRoleShards)
{
  TempDirectory directory;
  const auto fixed = directory.path("fixed.gguf");
  const auto layers = directory.path("layers.gguf");
  writeFile(fixed, makeShard({{"token_embd.weight", {32}, 20, 0},
                              {"output.weight", {32}, 20, 32},
                              {"output_norm.weight", {32}, 0, 64},
                              {"per_layer_token_embd.weight", {32}, 20, 192}}));
  writeFile(layers, makeShard({kGate, kEngram,
                               {"blk.0.attn_q.weight", {32}, 20, 288},
                               {"blk.0.ffn_gate_shexp.weight", {32}, 20, 320}},
                              false, 3, 512, false, 1));
  const auto indexFile = directory.path("material-index.json");
  const auto roleFile = directory.path("role-materials.json");
  const auto inventory = nativeGgufMaterialIndexJson({fixed, layers});
  const auto identity = ndnsf::di::nativePlanningDigest(inventory);
  std::ofstream(indexFile) << inventory;
  std::ofstream(roleFile) << nativeGgufRoleMaterialsFromIndex(indexFile);

  const auto stage = directory.path("staged");
  std::filesystem::create_directory(stage);
  const auto localFixed = stage / fixed.filename();
  std::filesystem::rename(fixed, localFixed);
  std::filesystem::remove(layers);

  const auto selected = nativeOpenPinnedGgufRoleMaterialIndexFile(
    indexFile, roleFile, identity, stage, {"fixed.embedding"});
  BOOST_REQUIRE_EQUAL(selected.size(), 1u);
  BOOST_CHECK_EQUAL(selected.front().path, localFixed.string());
  BOOST_REQUIRE_EQUAL(selected.front().tensors.size(), 1u);
  BOOST_CHECK_EQUAL(selected.front().tensors.front().name, "token_embd.weight");
  BOOST_CHECK_EQUAL(nativeReadGgufTensorRange(localFixed, selected.front(),
                                             "token_embd.weight", 0, 1).front(), 0u);
  const auto errorIs = [](const std::string& code) {
    return [code](const std::runtime_error& error) {
      return std::string(error.what()).rfind(code, 0) == 0;
    };
  };
  BOOST_CHECK_EXCEPTION(nativeReadGgufTensorRange(localFixed, selected.front(),
                                                 "output.weight", 0, 1),
    std::runtime_error, errorIs("GGUF_TENSOR_NOT_FOUND"));
  BOOST_CHECK_EXCEPTION(nativeOpenPinnedGgufRoleMaterialIndexFile(
    indexFile, roleFile, identity, stage, {"fixed.embedding", "layer.0.routed_experts"}),
    std::runtime_error, errorIs("GGUF_OPEN_FAILED"));
  BOOST_CHECK_EXCEPTION(nativeOpenPinnedGgufRoleMaterialIndexFile(
    indexFile, roleFile, identity, stage, {"fixed.unknown"}),
    std::runtime_error, errorIs("GGUF_MATERIAL_ROLE_UNKNOWN"));
  BOOST_CHECK_EXCEPTION(nativeOpenPinnedGgufRoleMaterialIndexFile(
    indexFile, roleFile, identity, stage, {"fixed.embedding", "fixed.embedding"}),
    std::runtime_error, errorIs("GGUF_MATERIAL_ROLE_DUPLICATE"));

  writeFile(localFixed, makeShard({{"token_embd.weight", {32}, 20, 0},
                                   {"output.weight", {32}, 20, 32},
                                   {"output_norm.weight", {32}, 0, 64},
                                   {"per_layer_token_embd.weight", {32}, 20, 224}}));
  BOOST_CHECK_EXCEPTION(nativeOpenPinnedGgufRoleMaterialIndexFile(
    indexFile, roleFile, identity, stage, {"fixed.embedding"}),
    std::runtime_error, errorIs("GGUF_INDEX_MISMATCH"));
}

BOOST_AUTO_TEST_CASE(PinnedPipelineMaterialBindsStageGeometryAndTensorContracts)
{
  TempDirectory directory;
  const auto first = directory.path("first.gguf");
  const auto last = directory.path("last.gguf");
  const auto engram = directory.path("engram.gguf");
  const auto metadata = directory.path("metadata.gguf");
  writeFile(metadata, makePipelineMetadata({1, 1}, {0, 1}, {0, 1}));
  writeFile(first, makeShard({kGate, {"blk.0.attn_q.weight", {32}, 20, 160},
                              {"blk.0.ffn_gate_shexp.weight", {32}, 20, 192},
                              {"token_embd.weight", {32}, 20, 224}}));
  writeFile(last, makeShard({{"blk.1.ffn_gate_exps.weight", {256, 2}, 16, 0},
                             {"blk.1.engram_gate.weight", {32}, 20, 160},
                             {"blk.1.attn_q.weight", {32}, 20, 192},
                             {"blk.1.ffn_gate_shexp.weight", {32}, 20, 224},
                             {"output_norm.weight", {32}, 0, 256},
                             {"output.weight", {32}, 20, 384}}));
  writeFile(engram, makeShard({{"per_layer_token_embd.weight", {32, 2}, 20, 0}}));
  const auto indexFile = directory.path("material-index.json");
  const auto roleFile = directory.path("role-materials.json");
  const auto inventory = nativeGgufMaterialIndexJson({first, last, engram, metadata});
  const auto identity = ndnsf::di::nativePlanningDigest(inventory);
  std::ofstream(indexFile) << inventory;
  std::ofstream(roleFile) << nativeGgufRoleMaterialsFromIndex(indexFile);

  const auto stage = directory.path("staged");
  std::filesystem::create_directory(stage);
  std::filesystem::rename(first, stage / first.filename());
  std::filesystem::rename(last, stage / last.filename());

  NativeSelectionRoleV3 role;
  role.adapterId = "deepseek-v41";
  role.adapterVersion = "1";
  role.roleKind = "PIPELINE_RANGE";
  role.role = role.selectedRole = "prefill-stage0";
  role.layerEnd = 1;
  role.backendAbi = "gguf-moe-fixture-v1";
  role.ggufMaterialIndexDigest = identity;
  role.graphDigest = ndnsf::di::nativePlanningDigest("two-stage-text-graph");
  role.recipeDigest = ndnsf::di::nativePlanningDigest("fixture-recipe");
  role.expectedInputs = {{"input_ids", "int64", {std::int64_t{1}}}};
  role.expectedOutputs = {{"hidden", "float32", {std::int64_t{32}}}};
  const auto firstPlan = nativePlanGgufPipelineRoleMaterial(indexFile, roleFile, identity, role);
  const std::vector<std::string> firstGroups = {"fixed.embedding", "layer.0.dense",
    "layer.0.routed_experts", "layer.0.shared_expert"};
  BOOST_CHECK(firstPlan.materialRoles == firstGroups);
  const std::vector<std::string> firstShards = {"first.gguf", "metadata.gguf"};
  BOOST_CHECK(firstPlan.shardBasenames == firstShards);
  role.artifactDigest = firstPlan.artifactDigest;
  BOOST_CHECK_THROW(nativeOpenGgufPipelineRoleMaterial(indexFile, roleFile, identity, stage, role),
                    std::runtime_error);
  std::filesystem::rename(metadata, stage / metadata.filename());
  const auto firstOpen = nativeOpenGgufPipelineRoleMaterial(indexFile, roleFile, identity,
                                                           stage, role);
  BOOST_REQUIRE_EQUAL(firstOpen.size(), 2u);
  BOOST_CHECK_EQUAL(firstOpen.front().tensors.size(), 4u);
  BOOST_CHECK(firstOpen.back().tensors.empty());
  BOOST_CHECK_EQUAL(firstOpen.back().path, (stage / metadata.filename()).string());

  auto lastRole = role;
  lastRole.role = lastRole.selectedRole = "prefill-stage1";
  lastRole.layerBegin = 1;
  lastRole.layerEnd = 2;
  lastRole.expectedInputs = role.expectedOutputs;
  lastRole.expectedOutputs = {{"logits", "float32", {std::int64_t{32}}}};
  const auto lastPlan = nativePlanGgufPipelineRoleMaterial(indexFile, roleFile, identity, lastRole);
  const std::vector<std::string> lastGroups = {"fixed.engram", "fixed.final_norm", "fixed.output",
    "layer.1.dense", "layer.1.engram", "layer.1.routed_experts", "layer.1.shared_expert"};
  BOOST_CHECK(lastPlan.materialRoles == lastGroups);
  const std::vector<std::string> lastShards = {"engram.gguf", "last.gguf", "metadata.gguf"};
  BOOST_CHECK(lastPlan.shardBasenames == lastShards);
  BOOST_CHECK_NE(firstPlan.artifactDigest, lastPlan.artifactDigest);

  const auto errorIs = [](const std::string& code) {
    return [code](const std::runtime_error& error) {
      return std::string(error.what()).rfind(code, 0) == 0;
    };
  };
  role.maxSourceBytes = firstPlan.sourceBytes;
  const auto cancelledDestination = directory.path("cancelled-stage");
  unsigned checks = 0;
  BOOST_CHECK_EXCEPTION(nativeStageGgufPipelineRoleMaterial(indexFile, roleFile, identity, stage,
    cancelledDestination, role, 0, [&] {
      if (++checks == 4)
        throw std::runtime_error("fixture staging cancelled");
    }), std::runtime_error, errorIs("fixture staging cancelled"));
  BOOST_CHECK(!std::filesystem::exists(cancelledDestination));
  BOOST_CHECK(std::none_of(std::filesystem::directory_iterator(cancelledDestination.parent_path()),
    std::filesystem::directory_iterator{}, [](const auto& entry) {
      return entry.path().filename().string().rfind(".gguf-stage-", 0) == 0;
    }));
  BOOST_CHECK_EXCEPTION(nativeOpenGgufPipelineRoleMaterial(indexFile, roleFile, identity,
                                                           stage, lastRole),
    std::runtime_error, errorIs("GGUF_PIPELINE_ROLE_ARTIFACT_MISMATCH"));
  auto wrongIndexRole = lastRole;
  wrongIndexRole.ggufMaterialIndexDigest = nativePlanningDigest("different-local-inventory");
  BOOST_CHECK_EXCEPTION(nativeOpenGgufPipelineRoleMaterial(indexFile, roleFile, identity,
                                                           stage, wrongIndexRole),
    std::runtime_error, errorIs("GGUF_PIPELINE_ROLE_INDEX_MISMATCH"));
  lastRole.artifactDigest = lastPlan.artifactDigest;
  BOOST_CHECK_EXCEPTION(nativeOpenGgufPipelineRoleMaterial(indexFile, roleFile, identity,
                                                           stage, lastRole),
    std::runtime_error, errorIs("GGUF_OPEN_FAILED"));
  std::filesystem::rename(engram, stage / engram.filename());
  BOOST_CHECK_EQUAL(nativeOpenGgufPipelineRoleMaterial(indexFile, roleFile, identity,
                                                       stage, lastRole).size(), 3u);

  lastRole.expectedInputs.front().dtype = "float16";
  BOOST_CHECK_EXCEPTION(nativeOpenGgufPipelineRoleMaterial(indexFile, roleFile, identity,
                                                           stage, lastRole),
    std::runtime_error, errorIs("GGUF_PIPELINE_ROLE_ARTIFACT_MISMATCH"));
  lastRole.rank = 1;
  BOOST_CHECK_EXCEPTION(nativePlanGgufPipelineRoleMaterial(indexFile, roleFile, identity, lastRole),
    std::runtime_error, errorIs("GGUF_PIPELINE_ROLE_CONTRACT"));

  role.backend = "deepseek-v41-gguf-cpu";
  role.artifactProfileDigest = nativePlanningDigest("fixture-profile");
  role.adapterDescriptorDigest = nativePlanningDigest("fixture-adapter");
  role.modelManifestDigest = nativePlanningDigest("fixture-model-root");
  role.maxSourceBytes = 4096;
  NativeSelectionProjectionV3 projection;
  projection.canonicalArtifactName = "/requester/model/fixture";
  projection.assembly = role;
  const NativeJson artifact = {{"role", role.selectedRole}, {"kind", "gguf"},
    {"backend", role.backend}, {"metadata", {{"ggufBackendAbi", role.backendAbi},
      {"ggufModelManifestDigest", role.modelManifestDigest}, {"ggufMaterialIndexDigest", identity},
      {"ggufMaterialIndex", indexFile.string()}, {"ggufRoleIndex", roleFile.string()},
      {"ggufShardDirectory", stage.string()}}}};
  const NativeJson manifest = {{"services", {{{"name", "/inference"}, {"artifacts", {artifact}}}}}};
  std::istringstream manifestInput(nativeCanonicalJson(manifest));
  const auto deployments = nativeGgufPipelineDeployments(
    nativeModelRunnerSpecsByRoleForServiceManifestFromJson(manifestInput, "/inference"));
  const auto onnx = [] () -> NativeModelRunnerSpec { throw std::logic_error("unexpected ONNX"); };
  auto spec = prepareMaintainedNativeRole(projection, onnx, deployments);
  BOOST_REQUIRE(spec.ggufPipelineMaterials);
  BOOST_CHECK_EQUAL(spec.ggufPipelineMaterials->shards.size(), 2u);
  bindNativeRunnerPreparationContext(spec, projection, {"/provider", "boot", 1, "/tmp"});
  BOOST_CHECK_EQUAL(spec.metadata.at("evidence.artifactDigest"), role.artifactDigest);
  BOOST_CHECK(!validateNativePreparedRunnerSpec(projection, spec));
  BOOST_CHECK(validateNativePreparedRunnerSpec(projection, NativeModelRunnerSpec{}));

  auto cudaProjection = projection;
  auto& cudaRole = cudaProjection.assembly;
  cudaRole.backend = "deepseek-v41-gguf-cuda";
  cudaRole.backendAbi = "ndnsf-deepseek-v41-gguf-cuda-experts-v2";
  cudaRole.deviceSet = {"cuda:3"};
  cudaRole.requiredDeviceMemoryMb = 4;
  cudaRole.artifactDigest = nativePlanGgufPipelineRoleMaterial(indexFile, roleFile, identity,
                                                            cudaRole).artifactDigest;
  auto cudaManifest = manifest;
  auto& cudaArtifact = cudaManifest["services"][0]["artifacts"][0];
  cudaArtifact["backend"] = cudaRole.backend;
  cudaArtifact["metadata"]["ggufBackendAbi"] = cudaRole.backendAbi;
  cudaArtifact["metadata"]["ggufCpuLimits"] = "fixture host budget";
  const auto cudaDeployments = [&] {
    std::istringstream input(nativeCanonicalJson(cudaManifest));
    return nativeGgufPipelineDeployments(
      nativeModelRunnerSpecsByRoleForServiceManifestFromJson(input, "/inference"));
  };
  BOOST_CHECK_EXCEPTION(cudaDeployments(), std::invalid_argument, [](const auto& error) {
    return std::string(error.what()) == "DI_GGUF_DEPLOYMENT_FIELD_MISSING: ggufCudaLimits";
  });
  const std::string cudaCaps = R"({"weight_bytes":1048576,"graph_bytes":1048576})";
  cudaArtifact["metadata"]["ggufCudaLimits"] = cudaCaps;
  const auto cudaSpec = prepareMaintainedNativeRole(cudaProjection, onnx, cudaDeployments());
  BOOST_REQUIRE(cudaSpec.ggufPipelineMaterials);
  BOOST_CHECK(!validateNativePreparedRunnerSpec(cudaProjection, cudaSpec));
  BOOST_CHECK_EQUAL(cudaSpec.metadata.at("ggufCudaLimits"), cudaCaps);
  BOOST_CHECK_EQUAL(cudaSpec.ggufPipelineMaterials->contract->deviceSet.at(0), "cuda:3");

  auto mismatched = projection;
  mismatched.assembly.modelManifestDigest = nativePlanningDigest("wrong-model-root");
  BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(mismatched, onnx, deployments),
    std::runtime_error, errorIs("DI_GGUF_DEPLOYMENT_IDENTITY_MISMATCH"));
  auto overBudget = projection;
  overBudget.assembly.maxSourceBytes = 1;
  BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(overBudget, onnx, deployments),
    std::runtime_error, errorIs("DI_GGUF_PIPELINE_SOURCE_BUDGET"));
  BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(projection, onnx, deployments, [] {
    throw std::runtime_error("fixture cancelled");
  }), std::runtime_error, errorIs("fixture cancelled"));

  // Re-seal a different graph where stage 1 depends on compressed KV owned by stage 0.
  const auto stagedMetadata = stage / metadata.filename();
  writeFile(stagedMetadata, makePipelineMetadata({1, 1}, {0}, {0, 1}));
  const auto openRangeInventory = nativeGgufMaterialIndexJson(
    {stage / first.filename(), stage / last.filename(), stage / engram.filename(), stagedMetadata});
  const auto openRangeIdentity = nativePlanningDigest(openRangeInventory);
  std::ofstream(indexFile) << openRangeInventory;
  std::ofstream(roleFile) << nativeGgufRoleMaterialsFromIndex(indexFile);
  auto openRange = projection;
  openRange.assembly.layerBegin = 1;
  openRange.assembly.layerEnd = 2;
  openRange.assembly.ggufMaterialIndexDigest = openRangeIdentity;
  openRange.assembly.artifactDigest = nativePlanGgufPipelineRoleMaterial(
    indexFile, roleFile, openRangeIdentity, openRange.assembly).artifactDigest;
  auto openRangeDeployments = deployments;
  openRangeDeployments.at(role.selectedRole).materialIndexDigest = openRangeIdentity;
  BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(openRange, onnx, openRangeDeployments),
    std::runtime_error, errorIs("GGUF_PIPELINE_GRAPH_OPEN_RANGE: compressed KV 0 -> 1"));
}

BOOST_AUTO_TEST_CASE(PinnedPipelineGraphRejectsCarriedStateAndModifiedArrayBytes)
{
  TempDirectory directory;
  const auto metadata = directory.path("metadata.gguf");
  const auto indexFile = directory.path("material-index.json");
  const auto bytes = makePipelineMetadata({2, 2, 1, 1, 1, 0, 0, 0}, {0, 2, 4}, {0, 2, 4}, 2, 5);
  writeFile(metadata, bytes);
  const auto inventory = nativeGgufMaterialIndexJson({metadata});
  const auto identity = nativePlanningDigest(inventory);
  std::ofstream(indexFile) << inventory;

  const auto graph = nativeReadPinnedGgufPipelineGraph(indexFile, identity, metadata.parent_path());
  BOOST_REQUIRE_EQUAL(graph.layers.size(), 5u);
  BOOST_CHECK_EQUAL(graph.hiddenSize, 32u);
  BOOST_CHECK_EQUAL(graph.hiddenStreams, 2u);
  BOOST_CHECK_EQUAL(graph.layers.at(4).kvSource.value(), 4u);
  BOOST_CHECK_EQUAL(graph.layers.at(4).candidateSource.value(), 2u);
  BOOST_CHECK_NO_THROW(graph.requireClosedRange(0, 2));
  BOOST_CHECK_NO_THROW(graph.requireClosedRange(2, 5));

  const auto errorIs = [](const std::string& code) {
    return [code](const std::runtime_error& error) {
      return std::string(error.what()).rfind(code, 0) == 0;
    };
  };
  BOOST_CHECK_EXCEPTION(graph.requireClosedRange(1, 5), std::runtime_error,
    errorIs("GGUF_PIPELINE_GRAPH_OPEN_RANGE: compressed KV 0 -> 1"));
  BOOST_CHECK_EXCEPTION(graph.requireClosedRange(4, 5), std::runtime_error,
    errorIs("GGUF_PIPELINE_GRAPH_OPEN_RANGE: candidate selection 2 -> 4"));

  // The scalar inventory and array lengths are unchanged. Only the sealed block can
  // detect the edit to the array payload.
  writeFile(metadata, makePipelineMetadata({2, 1, 1, 1, 1, 0, 0, 0}, {0, 2, 4}, {0, 2, 4}, 2, 5));
  BOOST_CHECK_EXCEPTION(
    nativeReadPinnedGgufPipelineGraph(indexFile, identity, metadata.parent_path()),
    std::runtime_error, errorIs("GGUF_BLOCK_DIGEST_MISMATCH"));
  const auto invalidInventory = nativeGgufMaterialIndexJson({metadata});
  std::ofstream(indexFile) << invalidInventory;
  BOOST_CHECK_EXCEPTION(nativeReadPinnedGgufPipelineGraph(
    indexFile, nativePlanningDigest(invalidInventory), metadata.parent_path()),
    std::runtime_error, errorIs("GGUF_PIPELINE_GRAPH_SOURCE: 1"));
}

BOOST_AUTO_TEST_CASE(RequestCatalogSealsGgufStagesUsingOnlyThePinnedMetadataShard)
{
  using namespace ndnsf::di;
  TempDirectory directory;
  const auto metadata = directory.path("metadata.gguf");
  const auto weights = directory.path("weights.gguf");
  writeFile(metadata, makePipelineMetadata({2, 2, 1, 0}, {0, 2}, {0, 2}, -1, 3));
  std::vector<TensorSpec> tensors;
  std::uint64_t offset = 0;
  for (unsigned layer = 0; layer < 3; ++layer) {
    const auto prefix = "blk." + std::to_string(layer) + ".";
    for (const auto* name : {"attn_q.weight", "ffn_gate_exps.weight", "ffn_gate_shexp.weight"}) {
      tensors.push_back({prefix + name, {32}, 20, offset});
      offset += 32;
    }
  }
  tensors.insert(tensors.end(), {
    {"token_embd.weight", {32, 16}, 20, offset},
    {"output.weight", {32, 16}, 20, offset + 288},
    {"output_norm.weight", {32}, 0, offset + 576},
    {"per_layer_token_embd.weight", {32, 2}, 20, offset + 704},
    {"blk.0.engram_gate.weight", {32}, 20, offset + 768}});
  writeFile(weights, makeShard(tensors, false, 3, offset + 800));
  const auto indexFile = directory.path("material-index.json");
  const auto roleFile = directory.path("role-materials.json");
  const auto sealed = nativeGgufMaterialIndexJson({metadata, weights});
  std::ofstream(indexFile) << sealed;
  std::ofstream(roleFile) << nativeGgufRoleMaterialsFromIndex(indexFile);
  const auto indexDigest = nativePlanningDigest(sealed);
  const auto metadataDirectory = directory.path("metadata-only");
  std::filesystem::create_directory(metadataDirectory);
  std::filesystem::rename(metadata, metadataDirectory / metadata.filename());
  const auto weightBytes = std::filesystem::file_size(weights);
  std::filesystem::rename(weights, directory.path("unstaged-weights.gguf"));

  const auto graphDigest = nativeGgufPipelineGraphDigest(indexDigest);
  const auto manifest = nativePlanningDigest("fixture-authority-manifest");
  auto model = fixture::completeModel({"fixture-gguf", indexDigest,
    nativePlanningDigest("fixture-semantics"), graphDigest, "gguf", "float32", "deepseek-v41", "1"});
  model.adapter.backends = {"deepseek-v41-gguf-cpu"};
  const NativeRoleResourceRequirement resource{{"deepseek-v41-gguf-cpu"}, 1, 0, 0, 0, 0, 1.0};
  NativeJson config = {{"schema", "ndnsf-di-native-request-catalog-v1"},
    {"model", nativeParseJson(model.canonicalJson())},
    {"source", {{"digest", indexDigest}, {"data_name", "/fixture/model/metadata/v=1"},
      {"model_manifest_digest", manifest}, {"canonical_graph_digest", graphDigest},
      {"gguf_material_index", indexFile.string()}, {"gguf_role_index", roleFile.string()},
      {"gguf_metadata_directory", metadataDirectory.string()}}},
    {"splitter", {{"kind", "DEEPSEEK_V41_GGUF"}, {"roles", {"Stage0", "Stage1"}},
      {"cuts", {2}}, {"resources_by_role", {{"Stage0", nativeParseJson(resource.canonicalJson())},
        {"Stage1", nativeParseJson(resource.canonicalJson())}}}}},
    {"recipe", {{"artifact_profile_digest", nativePlanningDigest("fixture-profile")},
      {"backend_abi", "gguf-fixture-v1"}, {"quantization", "IQ2_XXS"},
      {"protection_epoch", "protected-v1"}}},
    {"input_format", "OPAQUE"}, {"max_payload_bytes", 4096}};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  const NativeAssemblyControl control{deadline, [] {}, 1 << 20, 1 << 20};
  const auto load = [&] { return NativeRequestCatalog::load(nativeCanonicalJson(config), {}, control); };
  const auto catalog = load();
  BOOST_REQUIRE(catalog.planningCache);
  BOOST_REQUIRE_EQUAL(catalog.planningCache->candidates.size(), 1u);
  const auto& prepared = catalog.planningCache->candidates.front();
  BOOST_REQUIRE_EQUAL(prepared.roles.size(), 2u);
  BOOST_CHECK_EQUAL(prepared.roles.front().layerEnd, 2u);
  BOOST_CHECK_EQUAL(prepared.roles.back().layerBegin, 2u);
  BOOST_CHECK_EQUAL(prepared.roles.back().layerEnd, 3u);
  BOOST_CHECK_EQUAL(prepared.roles.back().maxSourceBytes,
                    weightBytes + catalog.model.canonicalSourceBytes);
  const std::vector<std::string> frontier = {"h.2", "pre_mix.2", "position_ids.2", "input_ids.2"};
  BOOST_CHECK(prepared.candidate.executionPlan.dependencies.front().tensors == frontier);
  BOOST_CHECK_EQUAL(prepared.candidate.executionPlan.dependencies.front().operationKind, "PIPELINE");
  const auto state = deepSeekV41PreparedStateContract(prepared.candidate, prepared.roles);
  const std::vector<std::string> stateInputs{"gguf_state_in.0", "gguf_state_in.2"};
  const std::vector<std::string> stateOutputs{"gguf_state_out.0", "gguf_state_out.2"};
  BOOST_CHECK(state.stateInputNames == stateInputs);
  BOOST_CHECK(state.stateOutputNames == stateOutputs);
  BOOST_CHECK_EQUAL(state.stateSuccessorMap,
                    "gguf_state_in.0=gguf_state_out.0,gguf_state_in.2=gguf_state_out.2");
  for (const auto& role : prepared.roles) {
    BOOST_CHECK_EQUAL(role.expectedInputs.back().dtype, "uint8");
    BOOST_CHECK_EQUAL(std::get<std::int64_t>(role.expectedOutputs.back().shape.at(0)),
                      GGUF_STATE_HANDLE_BYTES);
    const auto restored = nativeSelectionRoleV3FromJson(nativeSelectionRoleV3ToJson(role),
                                                        role.selectedRole);
    BOOST_CHECK(nativeSelectionRoleContractsEqualV3(restored, role));
  }
  const NativeProviderAssignment assignment{{{"Stage0", "/provider/a"}, {"Stage1", "/provider/b"}}};
  const auto consumer = roleSpecFor(prepared.candidate.executionPlan, "Stage1", "fixture-session",
                                   assignment, "/provider/b", 4);
  BOOST_REQUIRE_EQUAL(consumer.inputs.size(), 1u);
  BOOST_CHECK_EQUAL(consumer.inputs.front().plannedDataName,
    "/provider/a/NDNSF/DI/DeepSeekV41/Pipeline/fixture-session/Stage0/gguf-stage-2/4");
  BOOST_CHECK_EQUAL(std::get<std::int64_t>(prepared.roles.back().expectedOutputs.front().shape.back()),
                    16);
  BOOST_CHECK_EQUAL(nativePlanGgufPipelineRoleMaterial(indexFile, roleFile, indexDigest,
    prepared.roles.front()).artifactDigest, prepared.roles.front().artifactDigest);
  const auto preparation = catalog.preparation->makePreparation({}, "/inference");
  const NativeRequestControl request{"/fixture/request", 1, deadline, {}};
  NativeRolePlacementProposalV3 proposal;
  proposal.context = {request.requestId, request.attempt, "/inference",
    model.intentDigest(), graphDigest, 2000000000000ULL};
  proposal.ackClosedDigest = nativePlanningDigest("fixture-ack");
  proposal.strategy = prepared.candidate.splitter;
  proposal.roles = preparation->prepareRoles(catalog.model, prepared.candidate, request);
  proposal.providerByRole = {{"Stage0", "/provider/a"}, {"Stage1", "/provider/b"}};
  proposal.offerDigestByProvider = {{"/provider/a", nativePlanningDigest("offer-a")},
                                   {"/provider/b", nativePlanningDigest("offer-b")}};
  const auto binding = preparation->ensureArtifacts(catalog.model, prepared.candidate, proposal,
                                                    request);
  BOOST_CHECK(!binding.artifactPrefetchRequired);
  BOOST_CHECK_EQUAL(binding.manifestDigest, manifest);
  BOOST_CHECK_EQUAL(binding.artifactNameByRole.at("Stage1"), catalog.model.canonicalSourceName);
  BOOST_CHECK_EQUAL(binding.artifactDigestByRole.at("Stage1"), prepared.roles.back().artifactDigest);

  auto mixed = config;
  auto mixedModel = model;
  mixedModel.adapter.backends.push_back("deepseek-v41-gguf-cuda");
  mixed["model"] = nativeParseJson(mixedModel.canonicalJson());
  const NativeRoleResourceRequirement cudaResource{
    {"deepseek-v41-gguf-cuda"}, 4U << 20, 2U << 20, 0, 0, 0, 1.0};
  mixed["splitter"]["resources_by_role"]["Stage1"] =
    nativeParseJson(cudaResource.canonicalJson());
  mixed["recipe"].erase("backend_abi");
  mixed["recipe"]["backend_abi_by_role"] = {
    {"Stage0", "ndnsf-deepseek-v41-gguf-cpu-v1"},
    {"Stage1", "ndnsf-deepseek-v41-gguf-cuda-experts-v2"}};
  const auto loadMixed = [&] {
    return NativeRequestCatalog::load(nativeCanonicalJson(mixed), {}, control);
  };
  const auto mixedCatalog = loadMixed();
  const auto& mixedRoles = mixedCatalog.planningCache->candidates.front().roles;
  BOOST_REQUIRE_EQUAL(mixedRoles.size(), 2u);
  BOOST_CHECK_EQUAL(mixedRoles.front().backendAbi, "ndnsf-deepseek-v41-gguf-cpu-v1");
  BOOST_CHECK_EQUAL(mixedRoles.back().backend, "deepseek-v41-gguf-cuda");
  BOOST_CHECK_EQUAL(mixedRoles.back().backendAbi, "ndnsf-deepseek-v41-gguf-cuda-experts-v2");
  BOOST_CHECK_EQUAL(mixedRoles.back().requiredDeviceMemoryMb, 6u);
  BOOST_CHECK(mixedRoles.back().deviceSet.empty());
  BOOST_CHECK_EQUAL(nativePlanGgufPipelineRoleMaterial(indexFile, roleFile, indexDigest,
    mixedRoles.back()).artifactDigest, mixedRoles.back().artifactDigest);
  mixed["recipe"]["backend_abi_by_role"].erase("Stage1");
  BOOST_CHECK_EXCEPTION(loadMixed(), std::runtime_error, [](const auto& error) {
    return std::string(error.what()).find("GGUF_PIPELINE_CATALOG_BACKEND_ABI") == 0;
  });

  const auto ownedModel = catalog.preparation->modelRefFor(model);
  const auto owned = catalog.planningCache->validatedTemplate(*ownedModel,
                                                               catalog.cooperativeSplitter.get());
  BOOST_REQUIRE(owned && owned->ggufGeneration());
  BOOST_CHECK_EQUAL(owned->ggufGeneration()->maxContextTokens, 32u);
  BOOST_CHECK_EQUAL(owned->ggufGeneration()->vocabularySize, 16u);

  std::ifstream offerFile(ndnsf::test::testFixturePath("spec182/signed-offer-oracle.json"));
  BOOST_REQUIRE(offerFile);
  const auto offer = NativeJson::parse(offerFile);
  NativeOfferAdmission admission(offer.at("policy").dump(),
    {{offer.at("key_id").get<std::string>(), offer.at("public_pem").get<std::string>()}},
    offer.at("candidate").get<std::string>());
  NativeRequestRuntime runtime;
  runtime.contract = {"/inference", model.adapter.tasks.front(), model.adapterId,
    model.adapter.descriptorDigest(), nativePlanningDigest("composition"),
    nativePlanningDigest("task"), "TOKEN_STREAMING", nativePlanningDigest("tokenizer")};
  runtime.planningCache = catalog.planningCache;
  NativePreSplitFirstPlacement placement;
  ndn_service_framework::CollaborationAckClosure closure;
  closure.requestId = ndn::Name(request.requestId);
  closure.digest = nativePlanningDigest("fixture-ack");
  const std::string generationId(32, '1');
  auto applicationOptions = NativeJson{{"useCache", true}, {"outputMode", "TOKEN_STREAMING"},
    {"maxNewTokens", 2}, {"eosTokenIds", {1}}, {"tokenizerDigest", runtime.contract.tokenizerDigest}};
  const auto decodeGeneration = [&] {
    const auto json = nativeCanonicalJson(applicationOptions);
    return nativeGenerationFromOptions({json.begin(), json.end()}, generationId, true);
  };
  const auto generation = decodeGeneration();
  BOOST_CHECK(generation.stateInputNames.empty());
  BOOST_CHECK(generation.stateOutputNames.empty());
  applicationOptions["stateSuccessorMap"] = state.stateSuccessorMap;
  BOOST_CHECK_THROW(decodeGeneration(), std::invalid_argument);
  applicationOptions.erase("stateSuccessorMap");
  const auto plan = [&](const NativeGenerationExecutionContractV1& contract,
                        const std::vector<std::int64_t>& ids, const std::string& expected) {
    NamedTensor input;
    input.name = "input_ids";
    input.elementType = TensorElementType::Int64;
    input.shape = {1, static_cast<std::int64_t>(ids.size())};
    input.payload.resize(ids.size() * sizeof(std::int64_t));
    std::memcpy(input.payload.data(), ids.data(), input.payload.size());
    NativeApplicationInput application;
    application.taskName = runtime.contract.taskName;
    application.inputSchemaDigest = model.adapter.inputSchemaDigest;
    application.optionsSchemaDigest = model.adapter.optionsSchemaDigest;
    application.payload = encodeTensorBundle({std::move(input)});
    constexpr std::uint64_t WIRE_DEADLINE_MS = 2000000000000ULL;
    const auto encoded = encodeNativeRequestEnvelope(model, application, runtime.contract,
      request.requestId, request.attempt, WIRE_DEADLINE_MS);
    NativeRequestOptions options;
    options.stream.emplace();
    options.generation = contract;
    BOOST_CHECK_EXCEPTION(planNativeRequestCooperative(runtime, options, *ownedModel, encoded,
      *catalog.cooperativeSplitter, placement, *preparation, admission, closure, request, WIRE_DEADLINE_MS,
      nullptr, nullptr, nullptr), std::invalid_argument,
      [&](const auto& error) { return std::string_view(error.what()).find(expected) !=
                                    std::string_view::npos; });
  };
  // The valid request reaches the next gate. This fixture has no grant client.
  plan(generation, {0, 15}, "native request runtime/ACK binding is incomplete");
  // A warm request advertises last turn's layout only for residency queries.
  // Its generation facts must still come from the original sealed catalog.
  auto previous = prepared;
  previous.candidate.candidateDigest = nativePlanningDigest("previous-cut");
  runtime.includePreviousLayout(previous);
  BOOST_REQUIRE_EQUAL(runtime.residencyCandidates().candidates.size(), 2u);
  BOOST_CHECK_EQUAL(runtime.residencyCandidates().candidates.back().candidate.candidateDigest,
                    previous.candidate.candidateDigest);
  BOOST_CHECK(!runtime.residencyCandidates().validatedTemplate(*ownedModel,
                                                               catalog.cooperativeSplitter.get()));
  BOOST_REQUIRE(runtime.planningCache == catalog.planningCache);
  BOOST_CHECK_EQUAL(runtime.planningCache->candidates.size(), 1u);
  plan(generation, {0, 15}, "native request runtime/ACK binding is incomplete");
  auto altered = generation;
  altered.stateInputNames = stateInputs;
  plan(altered, {0, 15}, "DI_GGUF_GENERATION_STATE_FROM_CATALOG");
  altered = generation;
  altered.eosTokenIds = {2};
  plan(altered, {0, 15}, "request EOS list differs from the frozen stop contract");
  plan(generation, {16}, "outside the frozen vocabulary bound 16");
  plan(generation, std::vector<std::int64_t>(31, 2),
       "prefill plus generation budget exceeds the frozen context limit 32");
  runtime.planningCache = std::make_shared<NativePreparedPlanningCache>(*catalog.planningCache);
  plan(generation, {0, 15}, "DI_GGUF_GENERATION_REQUIRES_PREPARED_MODEL");

  PreparationSpec preparationSpec;
  preparationSpec.key = "fixture";
  preparationSpec.baseDirectory = metadataDirectory;
  preparationSpec.taskName = "task";
  preparationSpec.taskContractDigest = nativePlanningDigest("task");
  preparationSpec.inputLayoutDigest = nativePlanningDigest("layout");
  preparationSpec.maxSourceBytes = 1 << 20;
  // The local path must be admissible even when the unused ORT budget would
  // exceed the entire preparation cache.
  preparationSpec.maxAssembledBytes = 1ULL << 30;
  const auto freeze = [&] {
    NativeJson configuration{{"schema", "ndnsf-di-native-requester-v1"}, {"catalog", config},
      {"request", {{"service", "/inference"}, {"task", preparationSpec.taskName},
        {"task_descriptor_digest", preparationSpec.taskContractDigest},
        {"input_layout_digest", preparationSpec.inputLayoutDigest}}},
      {"limits", {{"max_source_bytes", preparationSpec.maxSourceBytes},
        {"max_assembled_bytes", preparationSpec.maxAssembledBytes}}}};
    preparationSpec.configurationJson = nativeCanonicalJson(configuration);
    preparationSpec.configurationDigest = nativePlanningDigest(preparationSpec.configurationJson);
    preparationSpec.catalogConfigurationJson = nativeCanonicalJson(config);
  };
  freeze();
  unsigned repoCalls = 0;
  preparationSpec.lookupPrepared = [&](const auto&, auto)
    -> std::optional<NativePreparedCanonicalPublication> {
    ++repoCalls;
    throw std::logic_error("GGUF must skip reusable publication lookup");
  };
  preparationSpec.loadSource = [&](const auto&, auto) -> NativeCanonicalSource {
    ++repoCalls;
    throw std::logic_error("GGUF must skip model loading");
  };
  preparationSpec.preparePublication = [&](const auto&, const auto&, const auto&)
    -> NativePreparedCanonicalPublication {
    ++repoCalls;
    throw std::logic_error("GGUF must skip model publication");
  };
  std::vector<PreparationSpec::MemorySnapshot> samples;
  preparationSpec.memoryObserver = [&](const auto& snapshot) { samples.push_back(snapshot); };
  ModelPreparationCache cache(8 << 20, 4, std::chrono::seconds(10));
  const auto cold = cache.prepare(preparationSpec, CachePolicy::UseOrFetch);
  const auto warm = cache.prepare(preparationSpec, CachePolicy::UseOrFetch);
  BOOST_CHECK_EQUAL(cold.receipt().manifestDigest, manifest);
  BOOST_CHECK_EQUAL(warm.receipt().preparationKeyDigest, cold.receipt().preparationKeyDigest);
  BOOST_CHECK_EQUAL(cache.parseCount(), 1u);
  BOOST_REQUIRE_EQUAL(samples.size(), 1u);
  BOOST_CHECK_EQUAL(samples.front().ortPreparationBudgetBytes, 0u);
  BOOST_CHECK_EQUAL(samples.front().exportCount, 0u);
  BOOST_CHECK_EQUAL(samples.front().storeCount, 0u);
  BOOST_CHECK_EQUAL(repoCalls, 0u);

  preparationSpec.maxSourceBytes = std::filesystem::file_size(indexFile) +
    std::filesystem::file_size(roleFile) + catalog.model.canonicalSourceBytes - 1;
  freeze();
  BOOST_CHECK_EXCEPTION(cache.prepare(preparationSpec, CachePolicy::UseOrFetch),
    std::runtime_error, [](const auto& error) {
      return std::string(error.what()).find("GGUF_PIPELINE_CATALOG_SOURCE_BUDGET") !=
             std::string::npos;
    });
  BOOST_CHECK_EQUAL(cache.entryCount(), 1u);
  BOOST_CHECK_EQUAL(repoCalls, 0u);

  auto splitConfig = config["splitter"];
  config["splitter"]["cuts"] = NativeJson::array();
  config["splitter"]["roles"] = {"Full"};
  config["splitter"]["resources_by_role"] = {{"Full", nativeParseJson(resource.canonicalJson())}};
  const auto full = load();
  BOOST_CHECK_EQUAL(full.model.graph.graphDigest, catalog.model.graph.graphDigest);
  BOOST_CHECK(full.model.graph.legalCutEdges == catalog.model.graph.legalCutEdges);
  BOOST_CHECK_EQUAL(full.model.graph.edges.size(), 8u);

  config["splitter"] = std::move(splitConfig);
  config["splitter"]["cuts"] = {1};
  BOOST_CHECK_EXCEPTION(load(), std::runtime_error, [](const auto& error) {
    return std::string(error.what()).find("GGUF_PIPELINE_GRAPH_OPEN_RANGE") == 0;
  });
}

BOOST_AUTO_TEST_CASE(RoutedExpertSlicesUseTheStackedLastDimension)
{
  TempDirectory directory;
  const auto path = directory.path("experts.gguf");
  writeFile(path, makeShard({{"blk.0.ffn_gate_exps.weight", {256, 2, 4},
                             static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 0}},
                            false, 3, 1024));
  const auto index = nativeReadGgufShardIndex(path);
  const auto first = nativeGgufRoutedExpertSlice(index,
    "blk.0.ffn_gate_exps.weight", 0);
  BOOST_CHECK_EQUAL(first.expertCount, 4u);
  BOOST_CHECK_EQUAL(first.bytes, 132u);
  BOOST_CHECK_EQUAL(first.absoluteOffset, index.dataOffset);
  const auto last = nativeGgufRoutedExpertSlice(index,
    "blk.0.ffn_gate_exps.weight", 3);
  BOOST_CHECK_EQUAL(last.absoluteOffset, index.dataOffset + 396);
  BOOST_CHECK_THROW(nativeGgufRoutedExpertSlice(index,
    "blk.0.ffn_gate_exps.weight", 4), std::runtime_error);
  BOOST_CHECK_THROW(nativeGgufRoutedExpertSlice(index,
    "blk.0.attn_q.weight", 0), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(ExpertCacheEvictsOnlyUnleasedSlices)
{
  TempDirectory directory;
  const auto path = directory.path("cache.gguf");
  writeFile(path, makeShard({{"blk.0.ffn_gate_exps.weight", {256, 2, 4},
                             static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 0}},
                            false, 3, 1024));
  const auto index = nativeReadGgufShardIndex(path);
  {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    BOOST_REQUIRE(file);
    for (std::uint64_t expert = 0; expert < 4; ++expert) {
      file.seekp(static_cast<std::streamoff>(index.dataOffset + expert * 132));
      const auto fill = static_cast<char>('A' + expert);
      file.write(&fill, 1);
    }
  }
  GgufExpertCache cache(path, index, 300);
  const auto first = cache.acquire("blk.0.ffn_gate_exps.weight", 0);
  BOOST_CHECK_EQUAL((*first)[0], 'A');
  auto second = cache.acquire("blk.0.ffn_gate_exps.weight", 1);
  BOOST_CHECK_EQUAL((*second)[0], 'B');
  BOOST_CHECK_EQUAL(cache.stats().misses, 2u);
  const auto hit = cache.acquire("blk.0.ffn_gate_exps.weight", 0);
  BOOST_CHECK_EQUAL(hit, first);
  BOOST_CHECK_EQUAL(cache.stats().hits, 1u);
  second.reset();
  const auto third = cache.acquire("blk.0.ffn_gate_exps.weight", 2);
  BOOST_CHECK_EQUAL((*third)[0], 'C');
  BOOST_CHECK_EQUAL((*first)[0], 'A');
  BOOST_CHECK(cache.stats().evictions >= 1u);
  BOOST_CHECK_LE(cache.stats().bytesResident, 300u);
}

BOOST_AUTO_TEST_CASE(MoeGeometryAndExpertRangesComeFromMetadata)
{
  TempDirectory directory;
  const auto path = directory.path("geometry.gguf");
  writeFile(path, makeShard({kGate}, false, 3, 512, false, 40, 384, 6, 1, 5120, 2304));
  const auto index = nativeReadGgufShardIndex(path);
  const auto geometry = nativeGgufMoeGeometry(index);
  BOOST_CHECK_EQUAL(geometry.blockCount, 40u);
  BOOST_CHECK_EQUAL(geometry.expertCount, 384u);
  BOOST_CHECK_EQUAL(geometry.topK, 6u);
  BOOST_CHECK_EQUAL(geometry.sharedExpertCount, 1u);
  BOOST_CHECK_EQUAL(geometry.hiddenSize, 5120u);
  BOOST_CHECK_EQUAL(geometry.expertIntermediateSize, 2304u);
  for (const auto degree : {1u, 2u, 4u, 8u}) {
    const auto ranges = nativeGgufExpertRanges(geometry, degree);
    BOOST_REQUIRE_EQUAL(ranges.size(), degree);
    BOOST_CHECK_EQUAL(ranges.front().begin, 0u);
    BOOST_CHECK_EQUAL(ranges.back().end, 384u);
    for (std::size_t rank = 1; rank < ranges.size(); ++rank)
      BOOST_CHECK_EQUAL(ranges[rank].begin, ranges[rank - 1].end);
  }
  BOOST_CHECK_THROW(nativeGgufExpertRanges(geometry, 5), std::runtime_error);
}

#ifdef NDNSF_TEST_GGUF_CPU_EXPERT
BOOST_AUTO_TEST_CASE(CpuExpertRunsThePinnedTripletFromColdAndCachedWeights)
{
  TempDirectory directory;
  const auto metadata = directory.path("metadata.gguf");
  const auto weights = directory.path("weights.gguf");
  writeFile(metadata, makePipelineMetadata({0}, {}, {}, -1, 1, true));
  constexpr std::size_t WIDTH = 32;
  constexpr std::size_t STRIDE = WIDTH * WIDTH * sizeof(float);
  std::vector<TensorSpec> tensors{
    {"blk.0.ffn_gate_exps.weight", {WIDTH, WIDTH, 2}, 0, 0},
    {"blk.0.ffn_up_exps.weight", {WIDTH, WIDTH, 2}, 0, 2 * STRIDE},
    {"blk.0.ffn_down_exps.weight", {WIDTH, WIDTH, 2}, 0, 4 * STRIDE},
    {"blk.0.ffn_gate_shexp.weight", {WIDTH, WIDTH}, 0, 6 * STRIDE},
    {"blk.0.ffn_up_shexp.weight", {WIDTH, WIDTH}, 0, 7 * STRIDE},
    {"blk.0.ffn_down_shexp.weight", {WIDTH, WIDTH}, 0, 8 * STRIDE},
    {"blk.0.ffn_gate_inp.weight", {WIDTH, 2}, 0, 9 * STRIDE},
    {"blk.0.exp_probs_b.bias", {2}, 0, 9 * STRIDE + 2 * WIDTH * sizeof(float)}};
  const std::array<std::size_t, 2> mixOffset{10 * STRIDE, 14 * STRIDE};
  for (std::size_t i = 0; i < mixOffset.size(); ++i) {
    const std::string side = i == 0 ? "attn" : "ffn";
    const std::string prefix = "blk.0.hc_" + side;
    const auto fn = mixOffset[i];
    tensors.push_back({prefix + "_fn.weight", {4 * WIDTH, 24}, 0, fn});
    tensors.push_back({prefix + "_scale.weight", {3}, 0, fn + 3 * STRIDE});
    tensors.push_back({prefix + "_base.weight", {24}, 0, fn + 3 * STRIDE + 32});
    tensors.push_back({"blk.0." + side + "_norm.weight", {WIDTH}, 0, fn + 3 * STRIDE + 128});
  }
  constexpr std::size_t DATA = 18 * STRIDE;
  std::vector<std::uint8_t> bytes = makeShard(tensors, false, 3, DATA);
  const auto base = bytes.size() - DATA;
  const auto store = [&](std::size_t offset, float value) {
    std::memcpy(bytes.data() + base + offset, &value, sizeof(value));
  };
  const std::array<float, 3> scaling{2.0f, -3.0f, 4.0f};
  const std::array<float, 3> sharedScaling{1.0f, 2.0f, 3.0f};
  for (std::size_t i = 0; i < scaling.size(); ++i) {
    for (std::size_t row = 0; row < WIDTH; ++row) {
      // Only expert 1 has nonzero diagonals.
      const auto diagonal = (row * WIDTH + row) * sizeof(float);
      store((2 * i + 1) * STRIDE + diagonal, scaling[i]);
      store((6 + i) * STRIDE + diagonal, sharedScaling[i]);
    }
  }
  store(9 * STRIDE, 0.5f);
  store(9 * STRIDE + WIDTH * sizeof(float), -0.5f);
  store(9 * STRIDE + (2 * WIDTH + 1) * sizeof(float), 0.25f);
  for (const auto fn : mixOffset) {
    for (std::size_t col = 0; col < WIDTH; ++col)
      store(fn + 3 * STRIDE + 128 + col * sizeof(float), 1.0f);
  }
  for (std::size_t stream = 0; stream < 4; ++stream)
    store(mixOffset.back() + 3 * STRIDE + 32 + stream * sizeof(float), 1.0f);
  writeFile(weights, bytes);
  const auto index = directory.path("index.json");
  const auto inventory = nativeGgufMaterialIndexJson({metadata, weights});
  std::ofstream(index) << inventory;
  const auto pin = nativePlanningDigest(inventory);
  auto role = std::make_shared<NativeSelectionRoleV3>();
  role->layerEnd = 1;
  role->adapterId = "deepseek-v41";
  role->ggufMaterialIndexDigest = pin;
  auto material = std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
    role, nativeOpenPinnedGgufMaterialIndexFile(index, pin)});
  GgufCpuExpert runner(material, 4 * STRIDE, 2 << 20, 2);
  std::vector<float> input(2 * WIDTH, -2.0f);
  input[1] = 7.0f;
  input[WIDTH] = 2.0f;
  input[WIDTH + 3] = 2.0f;
  const auto cold = runner.run(0, 1, input, GgufExpertTier::NVME);
  const auto host = runner.run(0, 1, input, GgufExpertTier::HOST);
  BOOST_REQUIRE_EQUAL(cold.size(), input.size());
  BOOST_CHECK(cold == host);
  for (std::size_t i = 0; i < input.size(); ++i) {
    const auto value = static_cast<double>(input[i]);
    const auto gate = std::min(10.0, 2.0 * value);
    const auto up = std::clamp(-3.0 * value, -10.0, 10.0);
    BOOST_CHECK_SMALL(static_cast<double>(cold[i]) - 4.0 * gate / (1 + std::exp(-gate)) * up,
                      1e-4);
  }
  const auto rejects = [](const char* reason) {
    return [reason](const std::exception& error) { return error.what() == std::string(reason); };
  };
  GgufCpuExpert layer(material, 8 * STRIDE, 2 << 20, 2);
  NativeWorkStatistics directStatistics;
  const auto whole = layer.runMoe(0, input, GgufExpertTier::NVME, {}, {}, &directStatistics);
  const auto direct = directStatistics.snapshot();
  BOOST_REQUIRE(direct.complete);
  BOOST_CHECK_EQUAL(direct.counts.at("gguf.routedWeightFilePayloadBytes"), 6 * STRIDE);
  BOOST_CHECK_EQUAL(direct.counts.at("gguf.layer.0.hostSliceMisses"), 0U);
  NativeWorkStatistics hostStatistics;
  BOOST_CHECK(whole.output == layer.runMoe(0, input, GgufExpertTier::HOST, {}, {},
                                          &hostStatistics).output);
  BOOST_CHECK(whole.output == layer.runMoe(0, input, GgufExpertTier::HOST, {}, {},
                                          &hostStatistics).output);
  const auto ram = hostStatistics.snapshot();
  BOOST_REQUIRE(ram.complete);
  BOOST_CHECK_EQUAL(ram.counts.at("gguf.layer.0.hostSliceHits"), 6U);
  BOOST_CHECK_EQUAL(ram.counts.at("gguf.layer.0.hostSliceMisses"), 6U);
  BOOST_CHECK_EQUAL(ram.counts.at("gguf.routedWeightFilePayloadBytes"), 6 * STRIDE);
  const auto makeBackend = [](std::uint64_t weightBytes, std::uint64_t graphBytes) {
    return GgufExpertBackend{
      std::shared_ptr<ggml_backend>(ggml_backend_cpu_init(), ggml_backend_free),
      weightBytes, graphBytes};
  };
  GgufCpuExpert backendLayer(material, 8 * STRIDE, 2 << 20, 2,
                            makeBackend(16 * STRIDE, 1 << 20));
  NativeWorkStatistics deviceStatistics;
  const auto backendMoe = backendLayer.runMoe(0, input, GgufExpertTier::NVME, {}, {},
                                              &deviceStatistics);
  BOOST_CHECK(backendMoe.output == whole.output);
  BOOST_CHECK(backendLayer.runMoe(0, input, GgufExpertTier::HOST, {}, {},
                                  &deviceStatistics).output == whole.output);
  const auto device = deviceStatistics.snapshot();
  BOOST_REQUIRE(device.complete);
  BOOST_CHECK_EQUAL(device.counts.at("gguf.layer.0.deviceTripletHits"), 2U);
  BOOST_CHECK_EQUAL(device.counts.at("gguf.layer.0.deviceTripletMisses"), 2U);
  BOOST_CHECK_EQUAL(device.counts.at("gguf.layer.0.hostSliceMisses"), 0U);
  BOOST_CHECK_EQUAL(device.counts.at("gguf.routedWeightFilePayloadBytes"), 6 * STRIDE);
  const auto projectionsBytes = 12 * input.size() * sizeof(float);
  BOOST_CHECK_EQUAL(device.counts.at("gguf.hostToDeviceBytes"), 6 * STRIDE + projectionsBytes);
  BOOST_CHECK_EQUAL(device.counts.at("gguf.deviceToHostBytes"), projectionsBytes);
  BOOST_CHECK_GE(device.counts.at("gguf.managedDeviceWeightPeakBytes"), 6 * STRIDE);
  BOOST_CHECK_GT(device.counts.at("gguf.managedDeviceGraphPeakBytes"), 0U);
  BOOST_REQUIRE_EQUAL(backendMoe.routes.size(), whole.routes.size());
  for (std::size_t i = 0; i < whole.routes.size(); ++i) {
    BOOST_CHECK(backendMoe.routes[i].expertIds == whole.routes[i].expertIds);
    BOOST_CHECK(backendMoe.routes[i].weights == whole.routes[i].weights);
  }
  GgufCpuExpert weightLimited(material, 4 * STRIDE, 2 << 20, 2, makeBackend(1, 1 << 20));
  BOOST_CHECK_EXCEPTION(weightLimited.run(0, 1, input, GgufExpertTier::NVME),
    std::runtime_error, rejects("GGUF_EXPERT_BACKEND_WEIGHT_BUDGET"));
  GgufCpuExpert graphLimited(material, 4 * STRIDE, 2 << 20, 2, makeBackend(16 * STRIDE, 1));
  BOOST_CHECK_EXCEPTION(graphLimited.run(0, 1, input, GgufExpertTier::NVME),
    std::runtime_error, rejects("GGUF_EXPERT_BACKEND_GRAPH_BUDGET"));
  GgufCpuExpert oneResident(material, 4 * STRIDE, 2 << 20, 2, makeBackend(4 * STRIDE, 1 << 20));
  BOOST_CHECK(oneResident.run(0, 1, input, GgufExpertTier::NVME) == cold);
  BOOST_CHECK_EXCEPTION(makeGgufCudaExpertBackend(std::numeric_limits<std::uint32_t>::max(),
    1 << 20, 1 << 20), std::runtime_error, rejects("GGUF_CUDA_EXPERT_DEVICE_UNAVAILABLE"));
  BOOST_REQUIRE_EQUAL(whole.routes.size(), 2);
  const std::vector<std::uint64_t> lowScore{1, 0}, highScore{0, 1};
  BOOST_CHECK(whole.routes[0].expertIds == lowScore);
  BOOST_CHECK(whole.routes[1].expertIds == highScore);
  for (std::size_t token = 0; token < 2; ++token) {
    const auto routerInput = double(input[token * WIDTH]);
    const auto a = std::sqrt(std::log1p(std::exp(0.5 * routerInput)));
    const auto b = std::sqrt(std::log1p(std::exp(-0.5 * routerInput)));
    const auto routedWeight = 1.5 * b / (a + b);
    BOOST_CHECK_SMALL(double(whole.routes[token].weights[token]) - routedWeight, 1e-6);
    for (std::size_t col = 0; col < WIDTH; ++col) {
      const auto index = token * WIDTH + col;
      const auto x = double(input[index]);
      const auto gate = std::min(4.0, x);
      const auto shared = 3.0 * (gate / (1.0 + std::exp(-gate))) * std::clamp(2 * x, -4., 4.);
      BOOST_CHECK_SMALL(double(whole.output[index]) - (shared + routedWeight * cold[index]), 1e-4);
    }
  }
  int routeCalls = 0;
  BOOST_CHECK_EXCEPTION(layer.runMoe(0, input, GgufExpertTier::HOST, [&] {
    if (++routeCalls == 3)
      throw std::runtime_error("test cancel during routing");
  }), std::runtime_error, rejects("test cancel during routing"));
  BOOST_CHECK(layer.runMoe(0, input, GgufExpertTier::HOST).output == whole.output);
  int guardCalls = 0;
  BOOST_CHECK_EXCEPTION(runner.run(0, 1, input, GgufExpertTier::HOST, [&] {
    if (++guardCalls == 6)
      throw std::runtime_error("test cancel during compute");
  }), std::runtime_error, rejects("test cancel during compute"));
  BOOST_CHECK(runner.run(0, 1, input, GgufExpertTier::HOST) == host);
  BOOST_CHECK_EXCEPTION(runner.run(1, 1, input, GgufExpertTier::HOST), std::invalid_argument,
                        rejects("GGUF_CPU_EXPERT_LAYER"));
  BOOST_CHECK_EXCEPTION(runner.run(0, 2, input, GgufExpertTier::HOST), std::invalid_argument,
                        rejects("GGUF_CPU_EXPERT_SELECTION"));
  GgufCpuExpert limited(material, 4 * STRIDE, 1 << 20, 1);
  BOOST_CHECK_EXCEPTION(limited.run(0, 1, input, GgufExpertTier::NVME), std::runtime_error,
                        rejects("GGUF_CPU_EXPERT_WORKSPACE"));
  GgufCpuDecoderLayer decoder(material, 8 * STRIDE, 2 << 20, 2 << 20, 2);
  GgufDecoderLayerState initial{std::vector<float>(4 * WIDTH, -2.0f), {}};
  std::fill_n(initial.hidden.begin(), WIDTH, 2.0f);
  const auto preAttention = [&](const auto& rows) {
    BOOST_REQUIRE_EQUAL(rows.size(), WIDTH);
    for (const auto value : rows)
      BOOST_CHECK_EQUAL(value, 1.0f); // Global layer zero collapses stream zero.
    return std::vector<float>(WIDTH, 0.0f);
  };
  const auto next = decoder.run(0, initial, GgufExpertTier::HOST, preAttention);
  BOOST_REQUIRE_EQUAL(next.hidden.size(), initial.hidden.size());
  BOOST_REQUIRE_EQUAL(next.preMix.size(), 4u);
  // The next layer receives FFN pre-mix. The attention half has zero pre logits.
  for (const auto value : next.preMix)
    BOOST_CHECK_SMALL(double(value) - (1.0 / (1.0 + std::exp(-1.0)) + 1e-6), 1e-7);
  BOOST_CHECK_EXCEPTION(decoder.run(0, next, GgufExpertTier::HOST, preAttention),
                        std::invalid_argument, rejects("GGUF_CPU_LAYER_PRE_MIX"));
  BOOST_CHECK_EXCEPTION(decoder.run(0, initial, GgufExpertTier::HOST, [](const auto&) {
    return std::vector<float>{0.0f};
  }), std::invalid_argument, rejects("GGUF_CPU_LAYER_ATTENTION_SHAPE"));

  const auto engramMetadata = directory.path("engram-metadata.gguf");
  const auto engramWeights = directory.path("engram-weights.gguf");
  writeFile(engramMetadata, makePipelineMetadata({0}, {}, {}, -1, 1, true, true));
  const std::vector<TensorSpec> engramTensors{
    {"blk.0.engram_kv.weight", {WIDTH, 5 * WIDTH}, 0, 0},
    {"blk.0.engram_gate.weight", {WIDTH, 4}, 0, 5 * STRIDE},
    {GGUF_ENGRAM_TABLE, {WIDTH, 7}, 20, 6 * STRIDE}};
  constexpr std::size_t ENGRAM_DATA = 6 * STRIDE + 7 * 18;
  auto memory = makeShard(engramTensors, false, 3, ENGRAM_DATA);
  const auto payload = memory.size() - ENGRAM_DATA;
  const float valueProjection = 1.0f;
  std::memcpy(memory.data() + payload + 4 * STRIDE, &valueProjection, sizeof(valueProjection));
  // Each row uses the same IQ4_NL scale. Row 3 decodes to 13; the rest to 1.
  for (std::size_t row = 0; row < 7; ++row) {
    const auto start = payload + 6 * STRIDE + row * 18;
    memory[start + 1] = 0x3c;
    std::fill_n(memory.begin() + start + 2, 16, row == 3 ? 0x99 : 0x88);
  }
  writeFile(engramWeights, memory);
  const auto engramIndex = directory.path("engram-index.json");
  const auto engramInventory = nativeGgufMaterialIndexJson({engramMetadata, weights, engramWeights});
  std::ofstream(engramIndex) << engramInventory;
  const auto engramPin = nativePlanningDigest(engramInventory);
  auto engramRole = std::make_shared<NativeSelectionRoleV3>(*role);
  engramRole->ggufMaterialIndexDigest = engramPin;
  auto engramMaterial = std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
    engramRole, nativeOpenPinnedGgufMaterialIndexFile(engramIndex, engramPin)});
  GgufCpuEngram engram(engramMaterial, 2 << 20, 2);
  const std::vector<std::uint32_t> tokens{1}, empty, prior{2};
  const GgufTextTokenChunk firstChunk{0, tokens, empty};
  const auto augmented = engram.run(0, initial.hidden, firstChunk);
  const auto afterPrior = engram.run(0, initial.hidden, {1, tokens, prior});
  BOOST_REQUIRE_EQUAL(augmented.size(), initial.hidden.size());
  BOOST_CHECK_NE(augmented[0], afterPrior[0]);
  BOOST_CHECK_EQUAL(augmented[1], initial.hidden[1]);
  BOOST_CHECK_EXCEPTION(engram.run(0, initial.hidden, {1, tokens, empty}),
                        std::invalid_argument, rejects("GGUF_CPU_ENGRAM_TOKEN_HISTORY"));
  GgufCpuDecoderLayer withEngram(engramMaterial, 8 * STRIDE, 2 << 20, 2 << 20, 2);
  BOOST_CHECK_EXCEPTION(withEngram.run(0, initial, GgufExpertTier::HOST, preAttention),
                        std::invalid_argument, rejects("GGUF_CPU_LAYER_ENGRAM_TOKENS"));
  const auto zeroAttention = [](const auto& rows) { return std::vector<float>(rows.size()); };
  const auto result = withEngram.run(0, initial, GgufExpertTier::HOST, zeroAttention, {},
                                     &firstChunk);
  const auto expected = decoder.run(0, {augmented, {}}, GgufExpertTier::HOST, zeroAttention);
  BOOST_CHECK(result.hidden == expected.hidden);
  BOOST_CHECK(result.preMix == expected.preMix);
  bytes.back() ^= 1;
  writeFile(weights, bytes);
  BOOST_CHECK(oneResident.run(0, 1, input, GgufExpertTier::NVME) == cold);
  bytes.back() ^= 1;
  writeFile(weights, bytes);
  const auto replacement = oneResident.run(0, 0, input, GgufExpertTier::NVME);
  BOOST_CHECK(std::all_of(replacement.begin(), replacement.end(), [](auto value) {
    return value == 0;
  }));
  bytes.back() ^= 1;
  writeFile(weights, bytes);
  BOOST_CHECK_EXCEPTION(oneResident.run(0, 1, input, GgufExpertTier::NVME), std::runtime_error,
    [](const auto& error) { return std::string(error.what()).find("GGUF_BLOCK_DIGEST_MISMATCH") == 0; });
  BOOST_CHECK_EXCEPTION(runner.run(0, 1, input, GgufExpertTier::NVME), std::runtime_error,
    [](const auto& error) { return std::string(error.what()).find("GGUF_BLOCK_DIGEST_MISMATCH") == 0; });
  BOOST_CHECK_EXCEPTION(layer.runMoe(0, input, GgufExpertTier::NVME), std::runtime_error,
    [](const auto& error) { return std::string(error.what()).find("GGUF_BLOCK_DIGEST_MISMATCH") == 0; });
}

BOOST_AUTO_TEST_CASE(CpuExpertRunsPackedTripletsFromNvmeAndHost)
{
  // Q8_0 contains 8 blocks per 256-wide row; the K/IQ types contain one super-block per row.
  constexpr std::size_t WIDTH = 256;
  constexpr std::size_t EXPERTS = 2;
  struct Packing
  {
    GgufTensorType type;
    std::array<float, 3> routed;
  };
  const std::array<Packing, 10> packings{{
    {GgufTensorType::Q8_0, {1.0f, 2.0f, 3.0f}},
    {GgufTensorType::Q4_K, {1.0f, 2.0f, 3.0f}},
    {GgufTensorType::Q5_K, {1.0f, 2.0f, 3.0f}},
    {GgufTensorType::Q6_K, {2.0f, 3.0f, 1.0f}},
    {GgufTensorType::IQ1_S, {1.0f, 2.0f, 1.0f}},
    {GgufTensorType::IQ1_M, {1.0f, 2.0f, 1.0f}},
    {GgufTensorType::IQ2_XXS, {2.0f, 1.0f, 2.0f}},
    {GgufTensorType::IQ2_XS, {1.0f, 2.0f, 1.0f}},
    {GgufTensorType::IQ2_S, {2.0f, 1.0f, 2.0f}},
    // Not mapped by the CPU expert; must be rejected before compute.
    {GgufTensorType::IQ4_NL, {1.0f, 1.0f, 1.0f}},
  }};
  std::optional<std::vector<float>> previous;
  for (const auto& pack : packings) {
    TempDirectory directory;
    const auto metadata = directory.path("metadata.gguf");
    const auto weights = directory.path("weights.gguf");
    auto metadataBytes = makePipelineMetadata({0}, {}, {}, -1, 1, true);
    const std::string metadataText(metadataBytes.begin(), metadataBytes.end());
    const auto patchMetadata = [&](const std::string& key, std::uint32_t value) {
      const auto found = metadataText.find("deepseek41." + key);
      BOOST_REQUIRE(found != std::string::npos);
      // The key string is followed by its metadata type then the u32 value.
      const auto at = found + std::string("deepseek41." + key).size() +
                      sizeof(std::uint32_t);
      for (unsigned byte = 0; byte < 4; ++byte)
        metadataBytes[at + byte] = static_cast<std::uint8_t>(value >> (8 * byte));
    };
    patchMetadata("embedding_length", WIDTH);
    patchMetadata("expert_feed_forward_length", WIDTH);
    writeFile(metadata, metadataBytes);

    const auto blockBytes = nativeGgufTypeBlockBytes(pack.type);
    const auto blockElements = nativeGgufTypeBlockElements(pack.type);
    const auto blocksPerRow = WIDTH / blockElements;
    const auto rowBytes = blockBytes * blocksPerRow;
    const auto sharedBytes = rowBytes * WIDTH;
    const auto routedBytes = sharedBytes * EXPERTS;
    const auto routerBytes = WIDTH * EXPERTS * sizeof(std::uint16_t);
    const auto biasBytes = EXPERTS * sizeof(float);
    const auto sharedGate = 3 * routedBytes;
    const auto sharedUp = sharedGate + sharedBytes;
    const auto sharedDown = sharedUp + sharedBytes;
    const auto router = sharedDown + sharedBytes;
    const auto bias = router + routerBytes;
    const auto dataBytes = bias + biasBytes;
    const auto routedType = static_cast<std::uint32_t>(pack.type);
    const std::vector<std::uint64_t> routedShape{WIDTH, WIDTH, EXPERTS};
    const std::vector<std::uint64_t> sharedShape{WIDTH, WIDTH};
    const std::vector<TensorSpec> tensors{
      {"blk.0.ffn_gate_exps.weight", routedShape, routedType, 0},
      {"blk.0.ffn_up_exps.weight", routedShape, routedType, routedBytes},
      {"blk.0.ffn_down_exps.weight", routedShape, routedType, 2 * routedBytes},
      {"blk.0.ffn_gate_shexp.weight", sharedShape, routedType, sharedGate},
      {"blk.0.ffn_up_shexp.weight", sharedShape, routedType, sharedUp},
      {"blk.0.ffn_down_shexp.weight", sharedShape, routedType, sharedDown},
      {"blk.0.ffn_gate_inp.weight", {WIDTH, EXPERTS},
       static_cast<std::uint32_t>(GgufTensorType::BF16), router},
      {"blk.0.exp_probs_b.bias", {EXPERTS},
       static_cast<std::uint32_t>(GgufTensorType::F32), bias}};
    auto bytes = makeShard(tensors, false, 3, dataBytes);
    const auto base = bytes.size() - dataBytes;
    const std::vector<float> imatrix(WIDTH, 1.0f);
    // The constant value fills one block; K and IQ types use one block per row,
    // Q8_0 uses eight blocks per row.  Q8_0 stores an exact FP16 scale and int8
    // codes; IQ1_S/IQ2_S are produced by the maintained ggml quantizer.
    const auto writeBlock = [&](std::uint64_t offset, float value) {
      const auto at = base + offset;
      if (pack.type == GgufTensorType::Q8_0) {
        const auto half = ggml_fp32_to_fp16(1.0f);
        std::memcpy(bytes.data() + at, &half, sizeof(half));
        const auto code = static_cast<std::int8_t>(value);
        for (std::size_t index = 0; index < 32; ++index)
          bytes[at + 2 + index] = static_cast<std::uint8_t>(code);
      }
      else if (pack.type == GgufTensorType::Q4_K) {
        const auto half = ggml_fp32_to_fp16(value);
        const auto zero = ggml_fp32_to_fp16(0.0f);
        std::memcpy(bytes.data() + at, &half, sizeof(half));
        std::memcpy(bytes.data() + at + 2, &zero, sizeof(zero));
        const std::array<std::uint8_t, 12> scales{1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1};
        for (std::size_t index = 0; index < scales.size(); ++index)
          bytes[at + 4 + index] = scales[index];
        for (std::size_t index = 0; index < 128; ++index)
          bytes[at + 16 + index] = 0x11;
      }
      else if (pack.type == GgufTensorType::Q6_K) {
        const auto half = ggml_fp32_to_fp16(value);
        for (std::size_t index = 0; index < 128; ++index)
          bytes[at + index] = 0x11;
        for (std::size_t index = 0; index < 64; ++index)
          bytes[at + 128 + index] = 0xAA;
        for (std::size_t index = 0; index < 16; ++index)
          bytes[at + 192 + index] = 0x01;
        std::memcpy(bytes.data() + at + 208, &half, sizeof(half));
      }
      else {
        std::vector<float> source(blockElements, value);
        const auto written = ggml_quantize_chunk(static_cast<ggml_type>(pack.type),
                                                 source.data(), bytes.data() + at,
                                                 0, 1, blockElements, imatrix.data());
        BOOST_REQUIRE_EQUAL(written, blockBytes);
      }
    };
    const auto writeRows = [&](std::uint64_t offset, std::size_t rows, float value) {
      for (std::size_t row = 0; row < rows; ++row)
        for (std::size_t block = 0; block < blocksPerRow; ++block)
          writeBlock(offset + row * rowBytes + block * blockBytes, value);
    };
    writeRows(0, EXPERTS * WIDTH, pack.routed[0]);
    writeRows(routedBytes, EXPERTS * WIDTH, pack.routed[1]);
    writeRows(2 * routedBytes, EXPERTS * WIDTH, pack.routed[2]);
    writeRows(sharedGate, WIDTH, 1.0f);
    writeRows(sharedUp, WIDTH, 1.0f);
    writeRows(sharedDown, WIDTH, 1.0f);
    if (pack.type == GgufTensorType::IQ4_NL) {
      writeFile(weights, bytes);
      const auto index = directory.path("index.json");
      const auto inventory = nativeGgufMaterialIndexJson({metadata, weights});
      std::ofstream(index) << inventory;
      const auto pin = nativePlanningDigest(inventory);
      auto role = std::make_shared<NativeSelectionRoleV3>();
      role->layerEnd = 1;
      role->adapterId = "deepseek-v41";
      role->ggufMaterialIndexDigest = pin;
      auto material = std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
        role, nativeOpenPinnedGgufMaterialIndexFile(index, pin)});
      const std::vector<float> input(WIDTH, 0.005f);
      bool rejected = false;
      try {
        GgufCpuExpert runner(material, 12 * sharedBytes, 8 << 20, 2);
        (void) runner.run(0, 0, input, GgufExpertTier::NVME);
      }
      catch (const std::invalid_argument& error) {
        rejected = std::string(error.what()).rfind("GGUF_CPU_EXPERT_TYPE", 0) == 0;
      }
      BOOST_CHECK(rejected);
      continue;
    }
    std::array<float, 3> expectedRouted = pack.routed;
    const bool exactManualBlock = pack.type == GgufTensorType::Q8_0 ||
      pack.type == GgufTensorType::Q4_K || pack.type == GgufTensorType::Q6_K;
    if (!exactManualBlock) {
      const auto traits = ggml_get_type_traits(static_cast<ggml_type>(pack.type));
      std::vector<float> dequantized(WIDTH);
      for (std::size_t matrix = 0; matrix < expectedRouted.size(); ++matrix) {
        traits->to_float(bytes.data() + base + matrix * routedBytes,
                         dequantized.data(), WIDTH);
        // IQ2_XXS rows are not constant: the constant activation contracts
        // against the row mean.  The other types are constant by construction.
        double mean = 0.0;
        for (const auto value : dequantized)
          mean += value;
        expectedRouted[matrix] = static_cast<float>(mean / WIDTH);
      }
    }
    writeFile(weights, bytes);

    const auto index = directory.path("index.json");
    const auto inventory = nativeGgufMaterialIndexJson({metadata, weights});
    std::ofstream(index) << inventory;
    const auto pin = nativePlanningDigest(inventory);
    auto role = std::make_shared<NativeSelectionRoleV3>();
    role->layerEnd = 1;
    role->adapterId = "deepseek-v41";
    role->ggufMaterialIndexDigest = pin;
    auto material = std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
      role, nativeOpenPinnedGgufMaterialIndexFile(index, pin)});
    GgufCpuExpert runner(material, 12 * sharedBytes, 8 << 20, 2);
    const std::vector<float> input(WIDTH, 0.005f);
    const auto cold = runner.run(0, 0, input, GgufExpertTier::NVME);
    const auto host = runner.run(0, 0, input, GgufExpertTier::HOST);
    BOOST_REQUIRE_EQUAL(cold.size(), input.size());
    BOOST_CHECK(cold == host);
    BOOST_CHECK_NE(cold.front(), 0.0f);
    // Constant operands make the Q8_K activation rounding exact, so the
    // analytical silu(scale * sum) result can be compared tightly.
    const auto sum = static_cast<double>(input.front()) * WIDTH;
    const auto gate = static_cast<double>(expectedRouted[0]) * sum;
    const auto up = static_cast<double>(expectedRouted[1]) * sum;
    BOOST_REQUIRE(std::abs(gate) < 10.0);
    BOOST_REQUIRE(std::abs(up) < 10.0);
    const auto expected = static_cast<double>(expectedRouted[2]) * WIDTH *
      gate / (1.0 + std::exp(-gate)) * up;
    const auto tolerance = (pack.type == GgufTensorType::Q4_K ||
                            pack.type == GgufTensorType::Q6_K ? 1e-5 : 5e-3) *
                           (1.0 + std::abs(expected));
    for (const auto value : cold)
      BOOST_CHECK_SMALL(static_cast<double>(value) - expected, tolerance);

    // K-quant rows use the Q8_K activation ABI on the optional host backend;
    // Q8_0/IQ rows use their own vec_dot activation type and cover the default
    // NVMe/Host expert path above.
    if (pack.type == GgufTensorType::Q4_K || pack.type == GgufTensorType::Q6_K) {
      GgufCpuExpert accelerated(material, 12 * sharedBytes, 8 << 20, 2,
        GgufExpertBackend{
          std::shared_ptr<ggml_backend>(ggml_backend_cpu_init(), ggml_backend_free),
          12 * sharedBytes, 8 << 20});
      const auto device = accelerated.run(0, 0, input, GgufExpertTier::NVME);
      BOOST_REQUIRE_EQUAL(device.size(), cold.size());
      for (std::size_t index = 0; index < device.size(); ++index)
        BOOST_CHECK_SMALL(static_cast<double>(device[index]) - cold[index], tolerance);
    }

    if (previous) {
      BOOST_REQUIRE_EQUAL(previous->size(), cold.size());
      BOOST_CHECK(*previous != cold);
    }
    previous = cold;
  }
}

// Zero queries give every visible row equal weight. The two sinks add 1 and 2
// to the denominators. Only the first two output coordinates have nonzero weights.
static std::shared_ptr<const GgufPipelineMaterials>
makeTwoHeadMaterial(const TempDirectory& directory, std::vector<std::uint8_t>& bytes,
                    std::uint32_t contextLength, std::uint32_t window)
{
  const auto weights = directory.path("weights.gguf");
  const auto metadata = directory.path("metadata.gguf");
  writeFile(metadata, makePipelineMetadata({0, 1}, {1}, {1}, -1, {}, true, false,
                                           true, false, contextLength, window));
  const std::vector<TensorSpec> tensors{
    {"blk.0.attn_q_a.weight", {32, 8}, 0, 0},
    {"blk.0.attn_q_a_norm.weight", {8}, 0, 1024},
    {"blk.0.attn_q_b.weight", {8, 64}, 0, 1056},
    {"blk.0.attn_kv.weight", {32, 32}, 0, 3104},
    {"blk.0.attn_kv_a_norm.weight", {32}, 0, 7200},
    {"blk.0.attn_sinks.weight", {2}, 0, 7328},
    {"blk.0.attn_output_a.weight", {32, 16}, 0, 7360},
    {"blk.0.attn_output_b.weight", {16, 32}, 0, 9408}};
  constexpr std::size_t DATA_BYTES = 11456;
  bytes = makeShard(tensors, false, 3, DATA_BYTES);
  const auto store = [&](std::size_t tensor, std::size_t item, float value) {
    std::memcpy(bytes.data() + bytes.size() - DATA_BYTES + tensors[tensor].offset +
                item * sizeof(float), &value, sizeof(value));
  };
  for (std::size_t row = 0; row < 32; ++row) {
    store(3, 32 * row + row, 1.0f);
    store(4, row, 1.0f);
  }
  store(5, 1, std::log(2.0f));
  store(6, 0, 1.0f);
  store(6, 32 * 8, 1.0f);
  store(7, 0, 1.0f);
  store(7, 16 + 8, 1.0f);
  writeFile(weights, bytes);
  const auto inventory = nativeGgufMaterialIndexJson({metadata, weights});
  const auto index = directory.path("index.json");
  std::ofstream(index) << inventory;
  const auto pin = nativePlanningDigest(inventory);
  auto role = std::make_shared<NativeSelectionRoleV3>();
  role->layerEnd = 2;
  role->ggufMaterialIndexDigest = pin;
  return std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
    role, nativeOpenPinnedGgufMaterialIndexFile(index, pin)});
}

BOOST_AUTO_TEST_CASE(CpuSlidingWindowKeepsOnlyCausalRowsAndDoesNotMutatePriorState)
{
  TempDirectory directory;
  const auto weights = directory.path("weights.gguf");
  std::vector<std::uint8_t> bytes;
  const auto material = makeTwoHeadMaterial(directory, bytes, 32, 3);
  GgufCpuSwa swa(material, 4U << 20, 2);
  const std::vector<float> positive(32, 1.0f), negative(32, -1.0f);
  auto four = positive;
  four.insert(four.end(), positive.begin(), positive.end());
  four.insert(four.end(), negative.begin(), negative.end());
  four.insert(four.end(), negative.begin(), negative.end());
  const auto all = swa.run(0, 0, four, {});
  const auto prefill = swa.run(0, 0, std::vector<float>(four.begin(), four.begin() + 96), {});
  BOOST_REQUIRE_EQUAL(all.output.size(), four.size());
  BOOST_CHECK_EQUAL(prefill.nextState.nextPosition(), 3u);
  BOOST_CHECK_EQUAL(prefill.nextState.retainedRows(), 2u);
  const auto isError = [](const std::string& expected) {
    return [expected](const std::exception& error) { return error.what() == expected; };
  };
  BOOST_CHECK_EXCEPTION(swa.run(0, 4, negative, prefill.nextState), std::invalid_argument,
                        isError("GGUF_CPU_SWA_STATE"));
  GgufCpuSwa differentMaterial(std::make_shared<const GgufPipelineMaterials>(*material),
                               4U << 20, 2);
  BOOST_CHECK_EXCEPTION(differentMaterial.run(0, 3, negative, prefill.nextState),
                        std::invalid_argument, isError("GGUF_CPU_SWA_STATE"));
  BOOST_CHECK_EXCEPTION(swa.run(1, 0, positive, {}), std::invalid_argument,
                        isError("GGUF_CPU_SWA_LAYER"));
  GgufCpuSwa undersized(material, 1024, 2);
  BOOST_CHECK_EXCEPTION(undersized.run(0, 0, positive, {}), std::runtime_error,
                        isError("GGUF_CPU_SWA_WORKSPACE"));
  int calls = 0;
  BOOST_CHECK_EXCEPTION(swa.run(0, 3, negative, prefill.nextState, [&] {
    if (++calls == 13)
      throw std::runtime_error("cancel attention");
  }), std::runtime_error, isError("cancel attention"));
  BOOST_CHECK_EQUAL(prefill.nextState.nextPosition(), 3u);
  bytes.back() ^= 1;
  writeFile(weights, bytes);
  BOOST_CHECK_EXCEPTION(swa.run(0, 3, negative, prefill.nextState), std::runtime_error,
    [](const auto& error) { return std::string(error.what()).find("GGUF_BLOCK_DIGEST_MISMATCH") == 0; });
  bytes.back() ^= 1;
  writeFile(weights, bytes);
  const auto decode = swa.run(0, 3, negative, prefill.nextState);
  BOOST_CHECK_EQUAL(decode.nextState.nextPosition(), 4u);
  BOOST_CHECK_EQUAL(decode.nextState.retainedRows(), 2u);
  const std::array<float, 4> sum{1.0f, 2.0f, 1.0f, -1.0f};
  for (std::size_t token = 0; token < sum.size(); ++token) {
    const auto rows = std::min<std::size_t>(token + 1, 3);
    BOOST_CHECK_SMALL(all.output[32 * token] - sum[token] / (rows + 1), 1e-5f);
    BOOST_CHECK_SMALL(all.output[32 * token + 1] - sum[token] / (rows + 2), 1e-5f);
    for (std::size_t col = 0; col < 32; ++col) {
      const auto part = token < 3 ? prefill.output[32 * token + col] : decode.output[col];
      BOOST_CHECK_SMALL(all.output[32 * token + col] - part, 1e-6f);
    }
  }
}

BOOST_AUTO_TEST_CASE(CpuSlidingWindowDropsFirstRowAtPosition129)
{
  TempDirectory directory;
  constexpr std::size_t WIDTH = 32;
  constexpr std::size_t ROWS = 130;
  constexpr std::size_t WINDOW = 128;
  constexpr std::size_t PREFILL = WINDOW - 1;
  std::vector<std::uint8_t> bytes;
  const auto material = makeTwoHeadMaterial(directory, bytes, 256, WINDOW);
  GgufCpuSwa swa(material, 4U << 20, 2);

  std::vector<float> original;
  original.reserve(ROWS * WIDTH);
  // Rows 1-64 are +1 and the remaining rows are -1 (1-based row numbering).
  for (std::size_t row = 0; row < ROWS; ++row)
    original.insert(original.end(), WIDTH, row < 64 ? 1.0f : -1.0f);
  auto changed = original;
  std::fill_n(changed.begin(), WIDTH, -1.0f);

  const auto expected = [&](const std::vector<float>& input) {
    std::vector<double> values(input.size(), 0.0);
    for (std::size_t token = 0; token < ROWS; ++token) {
      const auto visible = std::min<std::size_t>(token + 1, WINDOW);
      double signs = 0.0;
      for (std::size_t row = token + 1 - visible; row <= token; ++row)
        signs += input[row * WIDTH];
      values[token * WIDTH] = signs / (visible + 1);
      values[token * WIDTH + 1] = signs / (visible + 2);
    }
    return values;
  };
  const auto report = [&](const char* label, const GgufSwaResult& result) {
    const auto offset = result.output.size() - WIDTH;
    BOOST_TEST_MESSAGE(label << " nextPosition=" << result.nextState.nextPosition()
                       << " retainedRows=" << result.nextState.retainedRows()
                       << " coord0=" << result.output[offset]
                       << " coord1=" << result.output[offset + 1]);
  };
  const auto isStateError = [](const std::exception& error) {
    return std::string(error.what()) == "GGUF_CPU_SWA_STATE";
  };

  std::vector<float> originalOutput;
  std::vector<float> changedOutput;
  const auto verify = [&](const char* label, const std::vector<float>& input,
                          std::vector<float>& result) {
    const auto whole = swa.run(0, 0, input, {});
    BOOST_REQUIRE_EQUAL(whole.output.size(), input.size());
    BOOST_CHECK_EQUAL(whole.nextState.nextPosition(), ROWS);
    BOOST_CHECK_EQUAL(whole.nextState.retainedRows(), WINDOW - 1);
    const auto wanted = expected(input);
    for (std::size_t index = 0; index < whole.output.size(); ++index)
      BOOST_CHECK_SMALL(static_cast<double>(whole.output[index]) - wanted[index], 1e-5);

    const auto prefill = swa.run(0, 0,
      std::vector<float>(input.begin(), input.begin() + PREFILL * WIDTH), {});
    BOOST_CHECK_EQUAL(prefill.nextState.nextPosition(), PREFILL);
    BOOST_CHECK_EQUAL(prefill.nextState.retainedRows(), PREFILL);
    BOOST_REQUIRE_EQUAL(prefill.output.size(), PREFILL * WIDTH);
    report(label, prefill);
    auto state = prefill.nextState;
    std::vector<float> incremental = prefill.output;
    for (std::size_t next = PREFILL; next < ROWS; ++next) {
      const std::vector<float> row(input.begin() + next * WIDTH,
                                   input.begin() + (next + 1) * WIDTH);
      BOOST_CHECK_EXCEPTION(swa.run(0, next + 1, row, state), std::invalid_argument,
                            isStateError);
      BOOST_CHECK_EQUAL(state.nextPosition(), next);
      BOOST_CHECK_EQUAL(state.retainedRows(), WINDOW - 1);
      const auto step = swa.run(0, next, row, state);
      BOOST_CHECK_EQUAL(step.nextState.nextPosition(), next + 1);
      BOOST_CHECK_EQUAL(step.nextState.retainedRows(), WINDOW - 1);
      incremental.insert(incremental.end(), step.output.begin(), step.output.end());
      state = step.nextState;
      BOOST_REQUIRE_EQUAL(step.output.size(), WIDTH);
      report(label, step);
    }
    BOOST_REQUIRE_EQUAL(incremental.size(), whole.output.size());
    for (std::size_t index = 0; index < incremental.size(); ++index) {
      BOOST_CHECK_SMALL(static_cast<double>(incremental[index]) - wanted[index], 1e-5);
      BOOST_CHECK_SMALL(whole.output[index] - incremental[index], 1e-6f);
    }
    result = whole.output;
  };

  verify("original", original, originalOutput);
  verify("changed-first-row", changed, changedOutput);

  // The first row is visible through row 128 (1-based) and evicted at row 129.
  for (std::size_t col = 0; col < 2; ++col) {
    BOOST_CHECK_GT(std::abs(originalOutput[127 * WIDTH + col] -
                            changedOutput[127 * WIDTH + col]), 1e-3f);
  }
  for (std::size_t col = 0; col < WIDTH; ++col) {
    BOOST_CHECK_SMALL(originalOutput[128 * WIDTH + col] -
                      changedOutput[128 * WIDTH + col], 1e-6f);
  }
}

BOOST_AUTO_TEST_CASE(CpuKvCompressorPairsRowsAcrossChunksAndRejectsWrongState)
{
  TempDirectory directory;
  const auto metadata = directory.path("metadata.gguf");
  const auto weights = directory.path("weights.gguf");
  writeFile(metadata, makePipelineMetadata({2, 2, 1}, {0, 2}, {0, 2}, -1, {},
                                            true, false, true, true));
  std::vector<TensorSpec> tensors;
  constexpr std::size_t WIDTH = 32;
  constexpr std::size_t MATRIX_BYTES = WIDTH * WIDTH * sizeof(float);
  constexpr std::size_t VECTOR_BYTES = WIDTH * sizeof(float);
  std::size_t dataBytes = 0;
  const auto addTensor = [&](std::size_t layer, const char* name, bool matrix) {
    auto shape = matrix ? std::vector<std::uint64_t>{WIDTH, WIDTH} :
                          std::vector<std::uint64_t>{WIDTH};
    tensors.push_back({"blk." + std::to_string(layer) + "." + name + ".weight", shape, 0,
                       dataBytes});
    dataBytes += matrix ? MATRIX_BYTES : VECTOR_BYTES;
  };
  for (const auto layer : {0, 2}) {
    addTensor(layer, "attn_compressor_kv", true);
    addTensor(layer, "attn_compressor_norm", false);
    addTensor(layer, "indexer.attn_k", true);
    addTensor(layer, "indexer.k_norm", false);
  }
  addTensor(0, "attn_compressor_gate", true);
  auto raw = makeShard(tensors, false, 3, dataBytes);
  const auto set = [&](std::size_t index, std::size_t element, float value) {
    std::memcpy(raw.data() + raw.size() - dataBytes + tensors[index].offset +
                element * sizeof(float), &value, sizeof(value));
  };
  for (std::size_t index = 0; index + 1 < tensors.size(); ++index) {
    for (std::size_t col = 0; col < WIDTH; ++col)
      set(index, tensors[index].shape.size() == 1 ? col : col * (WIDTH + 1), 1.0f);
  }
  set(tensors.size() - 1, 0, std::log(3.0f) * 0.5f);
  writeFile(weights, raw);
  const auto inventory = nativeGgufMaterialIndexJson({metadata, weights});
  const auto index = directory.path("index.json");
  std::ofstream(index) << inventory;
  const auto pin = nativePlanningDigest(inventory);
  auto role = std::make_shared<NativeSelectionRoleV3>();
  role->layerEnd = 3;
  role->ggufMaterialIndexDigest = pin;
  const auto material = std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
    role, nativeOpenPinnedGgufMaterialIndexFile(index, pin)});
  GgufCpuKvCompressor compressor(material, 4U << 20, 2);
  std::vector<float> even(WIDTH), odd(WIDTH);
  even[0] = even[1] = 1.0f;
  odd[0] = -1.0f;
  odd[1] = 1.0f;
  auto pair = even;
  pair.insert(pair.end(), odd.begin(), odd.end());
  const auto first = compressor.run(0, 0, even, {});
  BOOST_CHECK(first.rows.empty());
  BOOST_CHECK_EQUAL(first.nextState.nextPosition(), 1u);
  const auto expectedError = [](const std::string& text) {
    return [text](const std::exception& error) { return error.what() == text; };
  };
  BOOST_CHECK_EXCEPTION(compressor.run(1, 0, even, {}), std::invalid_argument,
                        expectedError("GGUF_CPU_KV_COMPRESSOR_NOT_OWNER"));
  BOOST_CHECK_EXCEPTION(compressor.run(2, 1, odd, first.nextState), std::invalid_argument,
                        expectedError("GGUF_CPU_KV_COMPRESSOR_STATE"));
  BOOST_CHECK_EXCEPTION(compressor.run(0, 2, odd, first.nextState), std::invalid_argument,
                        expectedError("GGUF_CPU_KV_COMPRESSOR_STATE"));
  int calls = 0;
  BOOST_CHECK_EXCEPTION(compressor.run(0, 1, odd, first.nextState, [&] {
    if (++calls == 5)
      throw std::runtime_error("stop compression");
  }), std::runtime_error, expectedError("stop compression"));
  BOOST_CHECK_EQUAL(first.nextState.nextPosition(), 1u);

  const auto whole = compressor.run(0, 0, pair, {});
  const auto continued = compressor.run(0, 1, odd, first.nextState);
  BOOST_CHECK_EQUAL(continued.firstRow, 0u);
  BOOST_REQUIRE_EQUAL(continued.rowWidth, 2 * WIDTH);
  BOOST_REQUIRE_EQUAL(continued.rows.size(), 2 * WIDTH);
  BOOST_CHECK(continued.rows == whole.rows);
  BOOST_CHECK_EQUAL(continued.nextState.nextPosition(), 2u);
  // The first dimension mixes [1,-1] with weights [3/4,1/4].
  // RMS weights and the index projection are the identity in this fixture.
  BOOST_CHECK_EQUAL(continued.rows[0], 0x410Fu); // FP16(0.5 / sqrt(1.25 / 32))
  BOOST_CHECK_EQUAL(continued.rows[32], continued.rows[0]);
  const auto ones = compressor.run(2, 0, pair, {});
  BOOST_REQUIRE_EQUAL(ones.rows.size(), 4 * WIDTH);
  BOOST_CHECK_EQUAL(ones.rows[0], 0x4400u); // FP16(1 / sqrt(2 / 32))
  BOOST_CHECK_EQUAL(ones.rows[64], 0xC400u);
  const auto subsequent = compressor.run(0, 2, pair, continued.nextState);
  BOOST_CHECK_EQUAL(subsequent.firstRow, 1u);
  BOOST_CHECK_EQUAL(subsequent.nextState.nextPosition(), 4u);
}

BOOST_AUTO_TEST_CASE(CpuIndexerPinsNewestBlockAndRefinesOnlyVisibleCandidates)
{
  TempDirectory directory;
  const auto metadata = directory.path("metadata.gguf");
  const auto weights = directory.path("weights.gguf");
  writeFile(metadata, makePipelineMetadata({1, 1, 1}, {0}, {0, 2}, 0, {},
                                            true, false, true, true));
  const std::vector<TensorSpec> tensors{
    {"blk.0.indexer.attn_q_b.weight", {8, 64}, 0, 0},
    {"blk.0.indexer.proj.weight", {32, 2}, 0, 2048},
    {"blk.2.indexer.attn_q_b.weight", {8, 64}, 0, 2304},
    {"blk.2.indexer.proj.weight", {32, 2}, 0, 4352}};
  constexpr std::size_t DATA_BYTES = 4608;
  auto data = makeShard(tensors, false, 3, DATA_BYTES);
  for (std::size_t i = 0; i < tensors.size(); ++i) {
    const float weight = i == 2 ? -1.0f : 1.0f;
    std::memcpy(data.data() + data.size() - DATA_BYTES + tensors[i].offset, &weight, sizeof(weight));
  }
  writeFile(weights, data);
  const auto index = directory.path("index.json");
  const auto inventory = nativeGgufMaterialIndexJson({metadata, weights});
  std::ofstream(index) << inventory;
  const auto pin = nativePlanningDigest(inventory);
  auto role = std::make_shared<NativeSelectionRoleV3>();
  role->layerEnd = 3;
  role->ggufMaterialIndexDigest = pin;
  const auto material = std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
    role, nativeOpenPinnedGgufMaterialIndexFile(index, pin)});
  GgufCpuIndexer indexer(material, 4U << 20, 2);
  const std::vector<float> input(64, 1.0f), qr(16, 1.0f);
  std::vector<std::uint16_t> rows(18 * 64);
  for (std::size_t row = 0; row < 18; ++row) {
    rows[row * 64] = 0x5640; // Latent is outside the index key view.
    rows[row * 64 + 32] = 0x3c00;
  }
  for (const auto row : {0u, 1u, 2u})
    rows[row * 64 + 32] = 0x4500; // +5, tied score at the row cutoff.
  rows[3 * 64 + 32] = 0xc200; // -3
  rows[8 * 64 + 32] = 0x4400; // +4
  rows[9 * 64 + 32] = 0xcc00; // -16, attractive to refinement but excluded by the source.
  rows[16 * 64 + 32] = 0xc400; // -4
  rows[17 * 64 + 32] = 0xc900; // -10, invisible to the first query.
  const auto coarse = indexer.run(0, 16, input, qr, 0, rows);
  const GgufIndexSelection::TokenRows expectedCoarse{{0, 1}, {0, 1}};
  const GgufIndexSelection::TokenRows expectedBlocks{{0, 2}, {0, 2}};
  BOOST_CHECK(coarse.rows() == expectedCoarse);
  BOOST_CHECK(coarse.candidateBlocks() == expectedBlocks);
  BOOST_CHECK(indexer.resolve(1, 16, 2, coarse) == expectedCoarse);
  const auto refined = indexer.run(2, 16, input, qr, 0, rows, &coarse);
  const GgufIndexSelection::TokenRows expectedRefined{{3, 16}, {16, 17}};
  BOOST_CHECK(refined.rows() == expectedRefined);
  BOOST_CHECK(refined.candidateBlocks().empty());

  const auto isError = [](const std::string& value) {
    return [value](const std::exception& error) { return error.what() == value; };
  };
  BOOST_CHECK_EXCEPTION(indexer.run(1, 16, input, qr, 0, rows), std::invalid_argument,
                        isError("GGUF_CPU_INDEXER_NOT_WRITER"));
  BOOST_CHECK_EXCEPTION(indexer.run(2, 16, input, qr, 1, rows, &coarse), std::invalid_argument,
                        isError("GGUF_CPU_INDEXER_KV_OWNER"));
  BOOST_CHECK_EXCEPTION(indexer.run(2, 16, input, qr, 0, rows, &refined), std::invalid_argument,
                        isError("GGUF_CPU_INDEXER_CANDIDATE"));
  BOOST_CHECK_EXCEPTION(indexer.run(2, 16, input, qr, 0, rows), std::invalid_argument,
                        isError("GGUF_CPU_INDEXER_CANDIDATE"));
  BOOST_CHECK_EXCEPTION(indexer.resolve(1, 15, 2, coarse), std::invalid_argument,
                        isError("GGUF_CPU_INDEXER_SELECTION"));
  BOOST_CHECK_EXCEPTION(indexer.resolve(1, 16, 2, refined), std::invalid_argument,
                        isError("GGUF_CPU_INDEXER_SELECTION"));
  rows.pop_back();
  BOOST_CHECK_EXCEPTION(indexer.run(0, 16, input, qr, 0, rows), std::invalid_argument,
                        isError("GGUF_CPU_INDEXER_KV_ROWS"));
}

BOOST_AUTO_TEST_CASE(CpuAttentionCombinesWindowAndCompressedRowsUsingOneSoftmax)
{
  TempDirectory directory;
  const auto metadata = directory.path("metadata.gguf");
  const auto weights = directory.path("weights.gguf");
  writeFile(metadata, makePipelineMetadata({2, 2}, {0}, {0}, -1, {}, true, false, true, true));
  std::vector<TensorSpec> tensors;
  constexpr std::size_t WIDTH = 32;
  std::size_t dataBytes = 0;
  const auto add = [&](const std::string& name, std::vector<std::uint64_t> shape) {
    const auto elements = std::accumulate(shape.begin(), shape.end(), std::uint64_t{1},
                                          std::multiplies<>{});
    tensors.push_back({name + ".weight", std::move(shape), 0, dataBytes});
    dataBytes += (elements * sizeof(float) + 31) / 32 * 32;
  };
  for (const auto layer : {0, 1}) {
    const auto prefix = "blk." + std::to_string(layer) + ".attn_";
    add(prefix + "q_a", {32, 8});
    add(prefix + "q_a_norm", {8});
    add(prefix + "q_b", {8, 64});
    add(prefix + "kv", {32, 32});
    add(prefix + "kv_a_norm", {32});
    add(prefix + "sinks", {2});
    add(prefix + "output_a", {32, 16});
    add(prefix + "output_b", {16, 32});
  }
  add("blk.0.indexer.attn_q_b", {8, 64});
  add("blk.0.indexer.proj", {32, 2});
  auto bytes = makeShard(tensors, false, 3, dataBytes);
  const auto store = [&](std::size_t tensor, std::size_t item, float value) {
    std::memcpy(bytes.data() + bytes.size() - dataBytes + tensors[tensor].offset +
                item * sizeof(float), &value, sizeof(value));
  };
  for (const auto offset : {0, 8}) {
    for (std::size_t row = 0; row < WIDTH; ++row) {
      store(offset + 3, WIDTH * row + row, 1.0f);
      store(offset + 4, row, 1.0f);
    }
    store(offset + 5, 1, std::log(2.0f));
    store(offset + 6, 0, 1.0f);
    store(offset + 6, WIDTH * 8, 1.0f);
    store(offset + 7, 0, 1.0f);
    store(offset + 7, 16 + 8, 1.0f);
  }
  writeFile(weights, bytes);
  const auto inventory = nativeGgufMaterialIndexJson({metadata, weights});
  const auto index = directory.path("index.json");
  std::ofstream(index) << inventory;
  const auto pin = nativePlanningDigest(inventory);
  auto role = std::make_shared<NativeSelectionRoleV3>();
  role->layerEnd = 2;
  role->ggufMaterialIndexDigest = pin;
  const auto material = std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
    role, nativeOpenPinnedGgufMaterialIndexFile(index, pin)});
  GgufCpuSwa attention(material, 4U << 20, 2, 4U << 20);
  const std::vector<float> positive(WIDTH, 1.0f), negative(WIDTH, -1.0f);
  auto inputs = positive;
  inputs.insert(inputs.end(), negative.begin(), negative.end());
  std::vector<std::uint16_t> packed(2 * WIDTH);
  packed[0] = 0x4400; // Compressed latent gives 4. Index key is zero.
  const GgufCompressedAttentionChunk compressed{0, packed};
  const auto result = attention.run(0, 0, inputs, {}, {}, &compressed);
  BOOST_REQUIRE(result.indexSelection);
  BOOST_CHECK(result.indexSelection->rows() == (GgufIndexSelection::TokenRows{{}, {0}}));
  BOOST_CHECK_SMALL(result.output[0] - 0.5f, 1e-5f);
  BOOST_CHECK_SMALL(result.output[1] - 1.0f/3.0f, 1e-5f);
  BOOST_CHECK_SMALL(result.output[WIDTH] - 1.0f, 1e-5f);
  BOOST_CHECK_SMALL(result.output[WIDTH + 1] - 0.8f, 1e-5f);
  BOOST_CHECK_EQUAL(result.nextState.retainedRows(), 2u);
  const GgufCompressedAttentionChunk shared{0, packed, &*result.indexSelection};
  const auto sharedResult = attention.run(1, 0, inputs, {}, {}, &shared);
  BOOST_CHECK(!sharedResult.indexSelection);
  BOOST_CHECK(sharedResult.output == result.output);

  const std::vector<std::uint16_t> empty;
  const GgufCompressedAttentionChunk incomplete{0, empty};
  const auto first = attention.run(0, 0, positive, {}, {}, &incomplete);
  const auto resumed = attention.run(0, 1, negative, first.nextState, {}, &compressed);
  BOOST_CHECK_EQUAL(resumed.nextState.nextPosition(), 2u);
  BOOST_CHECK(std::equal(first.output.begin(), first.output.end(), result.output.begin()));
  BOOST_CHECK(std::equal(resumed.output.begin(), resumed.output.end(), result.output.begin() + WIDTH));

  std::vector<std::uint16_t> threeRows(3 * 2 * WIDTH);
  threeRows[0] = 0x4400;          // +4, selected.
  threeRows[2 * WIDTH] = 0x4800; // +8, selected.
  threeRows[4 * WIDTH] = 0x6400; // +1024, tied score and outside top-k.
  const GgufCompressedAttentionChunk clipped{0, threeRows};
  const auto six = attention.run(0, 0, std::vector<float>(6 * WIDTH, 1.f), {}, {}, &clipped);
  BOOST_REQUIRE(six.indexSelection);
  BOOST_CHECK(six.indexSelection->rows().back() == (std::vector<std::uint32_t>{0, 1}));
  BOOST_CHECK_SMALL(six.output[5 * WIDTH] - 2.5f, 1e-5f);
  BOOST_CHECK_SMALL(six.output[5 * WIDTH + 1] - 15.0f/7.0f, 1e-5f);

  const auto isError = [](const std::string& value) {
    return [value](const std::exception& error) { return error.what() == value; };
  };
  BOOST_CHECK_EXCEPTION(attention.run(1, 0, inputs, {}, {}, &compressed), std::invalid_argument,
                        isError("GGUF_CPU_SWA_INDEX_REQUIRED"));
  BOOST_CHECK_EXCEPTION(attention.run(0, 1, negative, first.nextState, {}, &incomplete),
                        std::invalid_argument, isError("GGUF_CPU_SWA_COMPRESSED_ROWS"));
  packed[0] = 0x7e00;
  BOOST_CHECK_EXCEPTION(attention.run(0, 1, negative, first.nextState, {}, &compressed),
                        std::runtime_error, isError("GGUF_CPU_SWA_NUMERICS"));
  BOOST_CHECK_EQUAL(first.nextState.nextPosition(), 1u);

  // Keep the same projections. The first head gives unit weight to each visible
  // raw row, each selected compressed row and one zero-valued sink.
  const auto longMaterial = [&](std::uint32_t topK) {
    const auto name = std::to_string(topK);
    const auto header = directory.path(name + ".gguf");
    writeFile(header, makePipelineMetadata({2, 2}, {0}, {0}, -1, {}, true, false,
                                           true, true, 256, 128, topK));
    const auto manifest = nativeGgufMaterialIndexJson({header, weights});
    const auto path = directory.path(name + ".json");
    std::ofstream(path) << manifest;
    auto contract = std::make_shared<NativeSelectionRoleV3>();
    contract->layerEnd = 2;
    contract->ggufMaterialIndexDigest = nativePlanningDigest(manifest);
    return std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
      contract, nativeOpenPinnedGgufMaterialIndexFile(path, contract->ggufMaterialIndexDigest),
      {}, {}, {}});
  };
  constexpr std::size_t ROW_WIDTH = 2 * WIDTH;
  const std::vector<float> prompt(127 * WIDTH, 1.0f);
  std::vector<std::uint16_t> rows(63 * ROW_WIDTH);
  for (std::size_t row = 0; row < 63; ++row)
    rows[row * ROW_WIDTH] = 0x2400; // +1/64
  const GgufCompressedAttentionChunk chunk{0, rows};

  // The 1214 profile can select every compressed row at this length. A shared
  // 127-query batch preserves the small additions after the recent rows.
  GgufCpuSwa full(longMaterial(512), 16U << 20, 6, 4U << 20);
  const auto prefill = full.run(0, 0, prompt, {}, {}, &chunk);
  BOOST_REQUIRE_EQUAL(prefill.output.size(), prompt.size());
  BOOST_TEST_MESSAGE("127 queries: " << std::setprecision(10) << prefill.output[126 * WIDTH]);
  BOOST_CHECK_SMALL(prefill.output[126 * WIDTH] - (127.0 + 63.0 / 64.0) / 191.0, 1e-6);
  rows.resize(64 * ROW_WIDTH);
  rows[63 * ROW_WIDTH] = 0x2400;
  const auto at128 = full.run(0, 127, positive, prefill.nextState, {}, &chunk);
  const auto at129 = full.run(0, 128, positive, at128.nextState, {}, &chunk);
  const auto fresh = full.run(0, 0, std::vector<float>(129 * WIDTH, 1.0f), {}, {}, &chunk);
  BOOST_CHECK_SMALL(at128.output.at(0) - 129.0 / 193.0, 1e-6);
  BOOST_CHECK_SMALL(at129.output.at(0) - 129.0 / 193.0, 1e-6);
  BOOST_CHECK_SMALL(fresh.output.at(128 * WIDTH) - 129.0 / 193.0, 1e-6);

  // Six threads split 512 slots into chunks of 86. After the first eviction,
  // shifting row 86 into slot 85 rounds 1/16 away in the first partial sum.
  rows.assign(64 * ROW_WIDTH, 0);
  std::vector<float> splitInputs(129 * WIDTH);
  for (std::size_t token = 0; token < 129; ++token) {
    const float value = token == 0 ? -1.f : token <= 85 ? 2.f : token == 86 ? 1.f / 16 : 0.f;
    splitInputs[token * WIDTH] = value;
    std::fill_n(splitInputs.begin() + token * WIDTH + 1, WIDTH - 1,
                std::sqrt((WIDTH - value * value) / (WIDTH - 1)));
  }
  const auto last = splitInputs.begin() + 128 * WIDTH;
  const auto before = full.run(0, 0, {splitInputs.begin(), last}, {}, {}, &chunk);
  const auto after = full.run(0, 128, {last, splitInputs.end()}, before.nextState, {}, &chunk);
  const auto all = full.run(0, 0, splitInputs, {}, {}, &chunk);
  BOOST_TEST_MESSAGE("First eviction: " << std::setprecision(10) << after.output.at(0));
  BOOST_CHECK_SMALL(before.output.at(127 * WIDTH) - (169.0 + 1.0 / 16.0) / 193.0, 1e-6);
  BOOST_CHECK_SMALL(after.output.at(0) - (170.0 + 1.0 / 16.0) / 193.0, 1e-6);
  BOOST_CHECK_SMALL(all.output.at(128 * WIDTH) - (170.0 + 1.0 / 16.0) / 193.0, 1e-6);

  // Shared storage must not expose later rows to earlier queries or selected
  // rows to other queries. With top-k two, tied scores keep the first two.
  GgufCpuSwa sparse(longMaterial(2), 16U << 20, 6, 4U << 20);
  for (std::size_t row = 0; row < 64; ++row)
    rows[row * ROW_WIDTH] = row < 2 ? 0x2400 : 0x6400; // +1/64 or +1024
  const auto limited = sparse.run(0, 0, std::vector<float>(128 * WIDTH, 1.f), {}, {}, &chunk);
  for (std::size_t n = 1; n <= 128; ++n) {
    const auto count = std::min<std::size_t>(n / 2, 2);
    const auto expected = (n + count / 64.0) / (n + count + 1);
    BOOST_CHECK_SMALL(limited.output.at((n - 1) * WIDTH) - expected, 1e-6);
  }
  // A single query gathers just two compressed slots. In the resulting
  // 258-slot half-precision sum, the two small additions round away.
  const auto one = sparse.run(0, 128, positive, limited.nextState, {}, &chunk);
  BOOST_CHECK_SMALL(one.output.at(0) - 128.0 / 131.0, 1e-6);
}

BOOST_AUTO_TEST_CASE(CpuStageRunsClosedRangesAndRollsBackAfterOutputFailure)
{
  TempDirectory directory;
  const auto metadata = directory.path("metadata.gguf");
  const auto weights = directory.path("weights.gguf");
  const auto output = directory.path("output.gguf");
  auto headBytes = ndnsf::test::deepseek::writeGgufStageFixture(metadata, weights, output);
  constexpr auto WIDTH = ndnsf::test::deepseek::GGUF_STAGE_FIXTURE_WIDTH;
  const auto index = directory.path("index.json");
  const auto inventory = nativeGgufMaterialIndexJson({metadata, weights, output});
  std::ofstream(index) << inventory;
  const auto pin = nativePlanningDigest(inventory);
  const auto material = [&](std::uint64_t begin, std::uint64_t end) {
    auto role = std::make_shared<NativeSelectionRoleV3>();
    role->adapterId = "deepseek-v41";
    role->layerBegin = begin;
    role->layerEnd = end;
    role->ggufMaterialIndexDigest = pin;
    return std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
      role, nativeOpenPinnedGgufMaterialIndexFile(index, pin)});
  };
  GgufCpuStageLimits limits{8, 1U << 20, 1U << 20, 4U << 20, 4U << 20,
                            4U << 20, 4U << 20, 4U << 20, 4U << 20, 2};
  const auto whole = material(0, 3);
  GgufCpuStage full(whole, limits), retry(whole, limits);
  GgufCpuStage first(material(0, 2), limits), last(material(2, 3), limits);
  const auto all = full.run(0, {0, 1, 2}, {});
  const auto expected = ndnsf::test::deepseek::ggufStageFixtureLogits();
  BOOST_REQUIRE_EQUAL(all.logits.size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i)
    BOOST_CHECK_SMALL(all.logits[i] - expected[i], 1e-5f);

  GgufCpuStage backendStage(whole, limits, GgufExpertBackend{
    std::shared_ptr<ggml_backend>(ggml_backend_cpu_init(), ggml_backend_free),
    1U << 20, 1U << 20});
  const auto backendPrefill = backendStage.run(0, {0}, {});
  const auto backendDecode = backendStage.run(1, {1, 2}, {});
  BOOST_REQUIRE_EQUAL(backendPrefill.logits.size(), 3u);
  BOOST_REQUIRE_EQUAL(backendDecode.logits.size(), 6u);
  BOOST_CHECK(std::equal(backendPrefill.logits.begin(), backendPrefill.logits.end(),
                         all.logits.begin()));
  BOOST_CHECK(std::equal(backendDecode.logits.begin(), backendDecode.logits.end(),
                         all.logits.begin() + 3));

  const auto prefill = retry.run(0, {0}, {});
  headBytes.back() ^= 1;
  writeFile(output, headBytes);
  BOOST_CHECK_EXCEPTION(retry.run(1, {1}, {}), std::runtime_error, [](const auto& error) {
    return std::string(error.what()).find("GGUF_BLOCK_DIGEST_MISMATCH") == 0;
  });
  headBytes.back() ^= 1;
  writeFile(output, headBytes);
  const auto decoded = retry.run(1, {1, 2}, {});
  BOOST_CHECK(std::equal(prefill.logits.begin(), prefill.logits.end(), all.logits.begin()));
  BOOST_CHECK(std::equal(decoded.logits.begin(), decoded.logits.end(), all.logits.begin() + 3));
  BOOST_CHECK_THROW(retry.run(1, {1, 2}, {}), std::invalid_argument);

  for (std::uint32_t id = 0; id < 3; ++id) {
    auto outgoing = first.run(id, {id}, {});
    BOOST_CHECK_EQUAL(outgoing.boundary.hidden.size(), 4 * WIDTH);
    BOOST_CHECK_EQUAL(outgoing.boundary.preMix.size(), 4u);
    const auto final = last.run(id, {id}, std::move(outgoing.boundary));
    BOOST_CHECK(std::equal(final.logits.begin(), final.logits.end(), all.logits.begin() + id * 3));
  }
  GgufCpuStage packRetry(whole, limits);
  BOOST_CHECK_THROW(packRetry.run(0, {0}, {}, {}, [](const auto&) {
    throw std::runtime_error("fixture output packing failed");
  }), std::runtime_error);
  const auto packedRetry = packRetry.run(0, {0, 1, 2}, {});
  BOOST_CHECK(packedRetry.logits == all.logits);

  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  const auto plan = nativePlanningDigest("cpu-stage-plan");
  const auto create = [&](std::uint64_t begin, std::uint64_t end, const std::string& roleName) {
    const auto stored = material(begin, end);
    auto role = std::make_shared<NativeSelectionRoleV3>(*stored->contract);
    role->selectedRole = role->role = roleName;
    role->backend = GGUF_CPU_STAGE_BACKEND;
    role->backendAbi = GGUF_CPU_STAGE_ABI;
    role->modelManifestDigest = nativePlanningDigest("cpu-stage-model");
    role->artifactDigest = nativePlanningDigest("cpu-stage-" + roleName);
    const auto width = static_cast<std::int64_t>(WIDTH);
    if (begin != 0)
      role->expectedInputs = {{"h.2", "float32", {std::string("tokens"), 4L, width}}};
    role->expectedOutputs = end == 3 ? std::vector<NativeAssemblyTensorContractV3>{
      {"logits", "float32", {1L, std::string("tokens"), 3L}}} :
      std::vector<NativeAssemblyTensorContractV3>{
        {"h.2", "float32", {std::string("tokens"), 4L, width}}};
    const auto [stateIn, stateOut] = ggufPipelineStatePorts(begin);
    role->expectedInputs.push_back({stateIn.name, stateIn.dtype, stateIn.shape});
    role->expectedOutputs.push_back({stateOut.name, stateOut.dtype, stateOut.shape});
    NativeModelRunnerSpec spec;
    spec.role = roleName;
    spec.backend = role->backend;
    spec.kind = "gguf";
    spec.ggufPipelineMaterials = std::make_shared<const GgufPipelineMaterials>(
      GgufPipelineMaterials{role, stored->shards});
    NativeSelectionProjectionV3 projection;
    projection.planDigest = plan;
    projection.assembly = *role;
    bindNativeRunnerPreparationContext(spec, projection, {"/provider", "boot", 1, "/tmp"});
    BOOST_CHECK_THROW(factory.create(spec), std::invalid_argument);
    spec.metadata[GGUF_CPU_LIMITS_METADATA] = nativeCanonicalJson(NativeJson{
      {"context_tokens", 8}, {"state_bytes", 1U << 20}, {"host_expert_cache_bytes", 1U << 20},
      {"expert_workspace_bytes", 4U << 20}, {"layer_workspace_bytes", 4U << 20},
      {"attention_workspace_bytes", 4U << 20}, {"index_workspace_bytes", 4U << 20},
      {"compressor_workspace_bytes", 4U << 20}, {"edge_workspace_bytes", 4U << 20},
      {"threads", 2}, {"expert_tier", "host"}});
    auto runner = factory.create(spec);
    BOOST_REQUIRE(runner);
    BOOST_REQUIRE(runner->executionEvidence());
    const auto& evidence = *runner->executionEvidence();
    BOOST_CHECK(!validateNativeProviderRuntimeReadiness(evidence, roleName, role->backend,
                                                         "cpu", role->artifactDigest));
    BOOST_CHECK(validateNativeProviderRuntimeReadiness(evidence, roleName, "onnxruntime-cpu",
                                                        "cpu", role->artifactDigest));
    BOOST_CHECK(runnerKindFromString(toString(evidence.runnerKind)) == RunnerKind::NativeGgufCpu);
    if (begin == 0) {
      const auto errorIs = [](const std::string& reason) {
        return [reason](const std::exception& error) { return error.what() == reason; };
      };
      auto cudaRole = std::make_shared<NativeSelectionRoleV3>(*role);
      cudaRole->backend = spec.backend = GGUF_CUDA_STAGE_BACKEND;
      cudaRole->backendAbi = GGUF_CUDA_STAGE_ABI;
      spec.ggufPipelineMaterials = std::make_shared<const GgufPipelineMaterials>(
        GgufPipelineMaterials{cudaRole, stored->shards});
      BOOST_CHECK_EXCEPTION(factory.create(spec), std::invalid_argument,
                            errorIs("GGUF_CUDA_RUNNER_DEVICE"));
      cudaRole->deviceSet = {"cuda:4294967295"};
      BOOST_CHECK_EXCEPTION(factory.create(spec), std::invalid_argument,
                            errorIs("GGUF_CUDA_RUNNER_LIMITS"));
      spec.metadata[GGUF_CUDA_LIMITS_METADATA] = R"({"weight_bytes":1048576,"graph_bytes":1048576})";
      cudaRole->requiredDeviceMemoryMb = 1;
      BOOST_CHECK_EXCEPTION(factory.create(spec), std::invalid_argument,
                            errorIs("GGUF_CUDA_RUNNER_DEVICE_BUDGET"));
      cudaRole->requiredDeviceMemoryMb = 2;
      BOOST_CHECK_EXCEPTION(factory.create(spec), std::runtime_error,
                            errorIs("GGUF_CUDA_EXPERT_DEVICE_UNAVAILABLE"));

      // Exercise readiness admission separately from device execution.
      auto cudaEvidence = evidence;
      cudaEvidence.runnerKind = RunnerKind::NativeGgufCuda;
      cudaEvidence.deviceKind = "cuda";
      cudaEvidence.deviceId = "3";
      cudaEvidence.deviceIds = {"3"};
      cudaEvidence.runtimeVersion = GGUF_CUDA_STAGE_ABI;
      BOOST_CHECK(runnerKindFromString(toString(cudaEvidence.runnerKind)) == RunnerKind::NativeGgufCuda);
      BOOST_CHECK(!validateNativeProviderRuntimeReadiness(cudaEvidence, roleName,
        GGUF_CUDA_STAGE_BACKEND, "cuda:3", role->artifactDigest));
      BOOST_CHECK(validateNativeProviderRuntimeReadiness(cudaEvidence, roleName,
        GGUF_CUDA_STAGE_BACKEND, "cuda:1", role->artifactDigest) == "DI_RUNTIME_DEVICE_MISMATCH");
      BOOST_CHECK(validateNativeProviderRuntimeReadiness(cudaEvidence, roleName,
        "onnxruntime-cuda", "cuda:3", role->artifactDigest) == "DI_RUNTIME_CUDA_REQUIRED");
    }
    NativeProviderRunnerReuseCache reuse(1);
    reuse.publish(projection, "/provider", "boot", nullptr, runner);
    BOOST_CHECK(!reuse.lookup(projection, "/provider", "boot", nullptr));
    return runner;
  };
  const auto ingress = create(0, 2, "Ingress");
  const auto egress = create(2, 3, "Egress");
  const std::string stateScope = "__ndnsf_provider_decode_state";
  const auto putMarker = [&](RoleExecutionContext& ctx, const NativeOpaqueStateHandleV1& state,
                             std::uint32_t layer) {
    ctx.inputsByScope[stateScope] = makeEncodedTensorBundle(stateScope, {{
      "gguf_state_in." + std::to_string(layer), TensorElementType::UInt8,
      {static_cast<std::int64_t>(state.token.size())}, {state.token.begin(), state.token.end()}}});
  };
  std::optional<NativeOpaqueStateHandleV1> ingressState;
  std::optional<NativeOpaqueStateHandleV1> egressState;
  for (std::int64_t id = 0; id < 3; ++id) {
    RoleExecutionContext ctx;
    ctx.role = "Ingress";
    ctx.sessionId = "session";
    ctx.providerBootId = "boot";
    ctx.requestId = "request";
    ctx.attemptEpoch = 1;
    ctx.inferenceEpoch = id;
    ctx.streamingStateExecution = true;
    ctx.generationInputTokenCount = 1;
    ctx.generationLineage.emplace();
    auto& lineage = *ctx.generationLineage;
    lineage.requestId = ctx.requestId;
    lineage.attemptEpoch = ctx.attemptEpoch;
    lineage.planDigest = plan;
    lineage.generationId = "generation";
    lineage.streamEpoch = 1;
    lineage.inferenceEpoch = id;
    lineage.transitionKind = id == 0 ? GenerationEpochLineageV1::PREFILL
                                     : GenerationEpochLineageV1::DECODE;
    lineage.logicalPrefixTokenCount = id + 1;
    lineage.logicalPrefixDigest = nativePlanningDigest("prefix-" + std::to_string(id));
    lineage.positionDigest = nativePlanningDigest("position-" + std::to_string(id));
    NamedTensor token{"input_ids", TensorElementType::Int64, {1, 1},
                      std::vector<std::uint8_t>(sizeof(id))};
    std::memcpy(token.payload.data(), &id, sizeof(id));
    ctx.inputsByScope["input"] = makeEncodedTensorBundle("input", {std::move(token)});
    if (ingressState) {
      auto wrong = *ingressState;
      wrong.token.back() = 'X';
      putMarker(ctx, wrong, 0);
      BOOST_CHECK_THROW(ingress->run(ctx), std::invalid_argument);
      putMarker(ctx, *ingressState, 0);
    }
    auto intermediate = ingress->run(ctx);
    ingressState = ingress->stateHandleSnapshot(ctx.sessionId);
    BOOST_REQUIRE(ingressState);
    BOOST_CHECK_EQUAL(ingressState->stateInferenceEpoch, id);
    BOOST_CHECK_EQUAL(ingressState->token.size(), GGUF_STATE_HANDLE_BYTES);
    ctx.role = "Egress";
    ctx.inputsByScope = std::move(intermediate);
    if (egressState)
      putMarker(ctx, *egressState, 2);
    auto outputs = egress->run(ctx);
    egressState = egress->stateHandleSnapshot(ctx.sessionId);
    BOOST_REQUIRE(egressState);
    const auto logits = decodeTensorBundleViews(outputs.at("logits"));
    BOOST_REQUIRE_EQUAL(logits.size(), 1u);
    BOOST_REQUIRE_EQUAL(logits.front().payload.size(), 3 * sizeof(float));
    BOOST_CHECK_EQUAL(std::memcmp(logits.front().payload.data(), all.logits.data() + id * 3,
                                  3 * sizeof(float)), 0);
    BOOST_CHECK_THROW(egress->run(ctx), std::invalid_argument);
    BOOST_CHECK(egress->executionEvidenceSnapshot()->executionCompleted);
  }
  egress->releaseSessionState("wrong-session");
  BOOST_CHECK(egress->stateHandleSnapshot("session"));
  egress->releaseSessionState("session");
  BOOST_CHECK(!egress->stateHandleSnapshot("session"));

  auto bus = std::make_shared<tests::PartialBus>();
  auto io = std::make_shared<tests::CancellableBusDependencyIo>(bus);
  NativeProviderRuntime ingressRuntime(1);
  NativeProviderRuntime egressRuntime(1);
  NativeExecutionPlan pipeline;
  pipeline.roles = {"Ingress", "Egress"};
  pipeline.dependencies.emplace_back(std::vector<std::string>{"Ingress"},
    std::vector<std::string>{"Egress"}, "gguf-stage-2", "/ndnsf-di",
    "{producerProvider}/Stage/{sessionId}/{sequence}", 0, 0,
    std::vector<std::string>{"h.2", "pre_mix.2", "position_ids.2", "input_ids.2"});
  pipeline.dependencies.back().operationKind = "PIPELINE";
  NativeProviderAssignment assignment{{{"Ingress", "/provider"}, {"Egress", "/provider"}}};
  bindNativeGenerationFeedback(pipeline, {"Egress", {"Ingress"}}, "input_ids",
                               "/gguf/epoch-request", 1, assignment.providerByRole);
  const auto configure = [&](NativeProviderRuntime& runtime, std::string role,
                             std::uint32_t begin, std::uint32_t end) {
    NativeEpochCoordinatorConfig config{runtime, pipeline, assignment, io};
    config.sessionId = "gguf-epoch-session";
    config.requestId = "/gguf/epoch-request";
    config.lineagePlanDigest = plan;
    config.role = role;
    config.localProvider = "/provider";
    config.maxEpochs = 3;
    config.eosTokenIds = {1};
    config.executionDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    config.positionPolicyDigest = nativePlanningDigest("position");
    config.samplingDigest = nativePlanningDigest("greedy");
    const auto [stateIn, stateOut] = ggufPipelineStatePorts(begin);
    config.stateInputNames = {stateIn.name};
    config.stateOutputNames = {stateOut.name};
    DecodeStateIdentityV1 binding;
    binding.modelDigest = nativePlanningDigest("model");
    binding.graphSemanticDigest = nativePlanningDigest("graph");
    binding.artifactDigest = nativePlanningDigest("artifact");
    binding.adapterDigest = nativePlanningDigest("adapter");
    binding.tokenizerDigest = nativePlanningDigest("tokenizer");
    binding.runnerDigest = nativePlanningDigest("runner");
    binding.roleName = role;
    binding.roleSplitDigest = nativePlanningDigest(role);
    binding.layerBegin = begin;
    binding.layerEnd = end;
    binding.prefixDigest = nativePlanningDigest("prefix");
    binding.prefixTokenCount = 1;
    binding.positionDigest = config.positionPolicyDigest;
    binding.precision = "fp32";
    binding.layoutDigest = nativePlanningDigest("layout");
    binding.stateSchemaDigest = nativePlanningDigest("state");
    binding.stateComponentDigests = {nativePlanningDigest(stateIn.name)};
    binding.runtimeAbiDigest = nativePlanningDigest(GGUF_CPU_STAGE_ABI);
    binding.securityDomainDigest = nativePlanningDigest("domain");
    binding.providerIdentity = config.localProvider;
    binding.providerBootId = "boot";
    binding.cacheEpoch = 1;
    binding.requestId = config.requestId;
    binding.attemptEpoch = config.attemptEpoch;
    binding.generationId = "gguf-generation";
    binding.validate();
    config.stateIdentityTemplate = std::move(binding);
    return config;
  };
  auto left = configure(ingressRuntime, "Ingress", 0, 2);
  auto right = configure(egressRuntime, "Egress", 2, 3);
  const auto leftRunner = create(0, 2, "Ingress");
  const auto rightRunner = create(2, 3, "Egress");
  left.prepareRunner = [leftRunner] { return leftRunner; };
  right.prepareRunner = [rightRunner] { return rightRunner; };
  const std::int64_t prompt = 2;
  NamedTensor initial{"input_ids", TensorElementType::Int64, {1, 1},
                      std::vector<std::uint8_t>(sizeof(prompt))};
  std::memcpy(initial.payload.data(), &prompt, sizeof(prompt));
  left.initialInputs["prompt"] = makeEncodedTensorBundle("prompt", {std::move(initial)});
  std::vector<NativeJson> events;
  right.eventSink = [&](const auto& payload) {
    events.push_back(nativeParseJson(std::string(payload.begin(), payload.end())));
    return true;
  };
  std::vector<std::vector<std::uint8_t>> epochLogits;
  right.resultObserver = [&](const auto&, const ProviderRoleResult& result) {
    const auto logits = decodeTensorBundleViews(result.outputsByScope.at("logits"));
    epochLogits.emplace_back(logits.at(0).payload.begin(), logits.at(0).payload.end());
  };
  const auto run = [bus](NativeEpochCoordinatorConfig config) {
    try {
      return runNativeEpochCoordinator(std::move(config));
    }
    catch (...) {
      bus->cancel(std::current_exception());
      throw;
    }
  };
  auto leftFuture = std::async(std::launch::async, [&, left = std::move(left)]() mutable {
    return run(std::move(left));
  });
  const auto rightResult = run(std::move(right));
  const auto leftResult = leftFuture.get();
  BOOST_CHECK(leftResult.stoppedByUpstream);
  BOOST_CHECK(!leftResult.finalPayload);
  BOOST_REQUIRE(rightResult.finalPayload);
  BOOST_CHECK_EQUAL(leftResult.epochsExecuted, 3u);
  BOOST_CHECK_EQUAL(rightResult.epochsExecuted, 3u);
  BOOST_REQUIRE_EQUAL(events.size(), 3u);
  for (std::size_t epoch = 0; epoch < events.size(); ++epoch) {
    BOOST_CHECK_EQUAL(events[epoch].at("tokenId").get<std::int64_t>(), 0);
    BOOST_CHECK_EQUAL(events[epoch].at("tokenEpoch").get<std::size_t>(), epoch + 1);
  }
  const auto final = nativeParseJson(
    std::string(rightResult.finalPayload->begin(), rightResult.finalPayload->end()));
  BOOST_CHECK(final.at("tokenIds") == NativeJson::array({0, 0, 0}));
  BOOST_REQUIRE_EQUAL(epochLogits.size(), 3u);
  for (std::size_t epoch = 0; epoch < epochLogits.size(); ++epoch) {
    BOOST_REQUIRE_EQUAL(epochLogits[epoch].size(), 3 * sizeof(float));
    const auto id = epoch == 0 ? 2 : 0;
    BOOST_CHECK_EQUAL(std::memcmp(epochLogits[epoch].data(), all.logits.data() + id * 3,
                                  3 * sizeof(float)), 0);
  }
  BOOST_CHECK(!leftRunner->stateHandleSnapshot("gguf-epoch-session"));
  BOOST_CHECK(!rightRunner->stateHandleSnapshot("gguf-epoch-session"));

  limits.stateBytes = 1;
  BOOST_CHECK_EXCEPTION(GgufCpuStage(whole, limits), std::runtime_error, [](const auto& error) {
    return std::string(error.what()) == "GGUF_CPU_STAGE_STATE_BUDGET";
  });
}

BOOST_AUTO_TEST_CASE(CpuStageRunsQ8_0EdgesAgainstF32Fixture)
{
  constexpr auto WIDTH = ndnsf::test::deepseek::GGUF_STAGE_FIXTURE_WIDTH;
  TempDirectory directory;
  const auto metadata = directory.path("metadata.gguf");
  const auto f32Weights = directory.path("weights-f32.gguf");
  const auto f32Output = directory.path("output-f32.gguf");
  ndnsf::test::deepseek::writeGgufStageFixture(metadata, f32Weights, f32Output);
  const auto q8Weights = directory.path("weights-q8.gguf");
  const auto q8Output = directory.path("output-q8.gguf");
  ndnsf::test::deepseek::writeGgufStageFixture(
    metadata, q8Weights, q8Output, ndnsf::test::deepseek::GgufStageEdgePacking::Q8_0);

  const auto q8BlockBytes = nativeGgufTypeBlockBytes(GgufTensorType::Q8_0);
  BOOST_CHECK_EQUAL(q8BlockBytes, 34u);
  const auto q8WeightIndex = nativeReadGgufShardIndex(q8Weights);
  const auto q8OutputIndex = nativeReadGgufShardIndex(q8Output);
  const auto embedding = std::find_if(q8WeightIndex.tensors.begin(), q8WeightIndex.tensors.end(),
    [](const auto& tensor) { return tensor.name == "token_embd.weight"; });
  BOOST_REQUIRE(embedding != q8WeightIndex.tensors.end());
  BOOST_CHECK(embedding->type == GgufTensorType::Q8_0);
  BOOST_CHECK(embedding->shape == (std::vector<std::uint64_t>{WIDTH, 3}));
  BOOST_CHECK_EQUAL(embedding->dataBytes, 3 * q8BlockBytes);
  const auto head = std::find_if(q8OutputIndex.tensors.begin(), q8OutputIndex.tensors.end(),
    [](const auto& tensor) { return tensor.name == "output.weight"; });
  BOOST_REQUIRE(head != q8OutputIndex.tensors.end());
  BOOST_CHECK(head->type == GgufTensorType::Q8_0);
  BOOST_CHECK(head->shape == (std::vector<std::uint64_t>{WIDTH, 3}));
  BOOST_CHECK_EQUAL(head->dataBytes, 3 * q8BlockBytes);
  const auto norm = std::find_if(q8OutputIndex.tensors.begin(), q8OutputIndex.tensors.end(),
    [](const auto& tensor) { return tensor.name == "output_norm.weight"; });
  BOOST_REQUIRE(norm != q8OutputIndex.tensors.end());
  BOOST_CHECK(norm->type == GgufTensorType::F32);
  BOOST_CHECK_EQUAL(norm->dataBytes, WIDTH * sizeof(float));

  const auto makeMaterial = [&](const std::filesystem::path& weights,
                                const std::filesystem::path& output,
                                const std::filesystem::path& index) {
    const auto inventory = nativeGgufMaterialIndexJson({metadata, weights, output});
    std::ofstream(index) << inventory;
    const auto pin = nativePlanningDigest(inventory);
    auto role = std::make_shared<NativeSelectionRoleV3>();
    role->adapterId = "deepseek-v41";
    role->layerBegin = 0;
    role->layerEnd = 3;
    role->ggufMaterialIndexDigest = pin;
    return std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
      role, nativeOpenPinnedGgufMaterialIndexFile(index, pin)});
  };
  GgufCpuStageLimits limits{8, 1U << 20, 1U << 20, 4U << 20, 4U << 20,
                            4U << 20, 4U << 20, 4U << 20, 4U << 20, 2};
  const auto f32Material = makeMaterial(f32Weights, f32Output, directory.path("index-f32.json"));
  const auto q8Material = makeMaterial(q8Weights, q8Output, directory.path("index-q8.json"));
  GgufCpuStage f32Stage(f32Material, limits);
  GgufCpuStage q8Stage(q8Material, limits);
  const auto reference = f32Stage.run(0, {0, 1, 2}, {});
  const auto quantized = q8Stage.run(0, {0, 1, 2}, {});
  const auto expected = ndnsf::test::deepseek::ggufStageFixtureLogits();
  // Q8_0 MatMul also quantizes each activation row. Both fixture peaks use
  // FP16 scale exponent -5 after division by 127, with a 2^-15 scale step.
  const auto roundedPeak = [] (double peak) {
    constexpr double scaleStepsPerUnit = 32768.0;
    return 127.0 * std::round(peak * scaleStepsPerUnit / 127.0) / scaleStepsPerUnit;
  };
  const auto a = roundedPeak(std::sqrt(32.0));
  const auto b = roundedPeak(4.0);
  const std::array<double, 9> q8Expected{a, 0, -a, 0, a, a, b, -b, -2 * b};
  BOOST_REQUIRE_EQUAL(reference.logits.size(), expected.size());
  BOOST_REQUIRE_EQUAL(quantized.logits.size(), q8Expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    BOOST_CHECK_SMALL(reference.logits[i] - expected[i], 1e-5f);
    BOOST_CHECK_SMALL(quantized.logits[i] - q8Expected[i], 1e-5);
  }
}

using ndnsf::test::deepseek::GgufStageSignal;

std::array<float, 3>
expectedStageScores(GgufStageSignal signal, const std::vector<std::uint32_t>& tokens,
                    std::size_t row)
{
  if (signal == GgufStageSignal::WindowMarker)
    return ndnsf::test::deepseek::ggufWindowMarkerLogits(tokens, row);
  const auto scores = ndnsf::test::deepseek::ggufStageFixtureLogits();
  const auto offset = 3 * tokens.at(row);
  return {scores.at(offset), scores.at(offset + 1), scores.at(offset + 2)};
}


// Check every stored value, including diagnostics that carry no pass threshold.
void
checkBlockRecord(const std::filesystem::path& file, NativeJson original)
{
  GgufBlockReader capture(file);
  const auto& tensors = capture.tensors();
  auto& record = original.at("record");
  auto& gguf = record.at("gguf");
  std::size_t count = 0;
  const auto check = [&](const std::string& name, const NativeJson& tensor, const char* type) {
    const auto& meta = tensors.at(name);
    BOOST_REQUIRE(meta.at("dtype") == tensor.at(type));
    BOOST_REQUIRE(meta.at("shape") == tensor.at("shape"));
    const auto bytes = capture.readRows(name, 0, tensor.at("shape").front().get<std::size_t>());
    const auto same = [&](const auto& values) {
      BOOST_REQUIRE_EQUAL(bytes.size(), values.size() * sizeof(values.front()));
      BOOST_CHECK_EQUAL(std::memcmp(bytes.data(), values.data(), bytes.size()), 0);
    };
    if (tensor.at(type) == "int32")
      same(tensor.at("values").get<std::vector<std::int32_t>>());
    else
      same(tensor.at("values").get<std::vector<float>>());
    ++count;
  };
  for (const auto& [name, tensor] : gguf.at("layerTensors").items())
    check(name, tensor, "dtype");
  for (const auto& tensor : record.at("logits"))
    check(tensor.at("inputName").get<std::string>(), tensor, "elementType");
  BOOST_CHECK_EQUAL(count, tensors.size());
  gguf.erase("layerTensors");
  record.erase("logits");
  original["schema"] = "ndnsf-di-gguf-provider-blocks-v1";
  BOOST_CHECK(capture.document() == original);
  BOOST_TEST_MESSAGE("block record " << record.at("role") << " epoch="
                     << record.at("inferenceEpoch") << " tensors=" << count
                     << " bytes=" << capture.size());
}

// Build each reference solely from the input IDs and the known fixture weights.
void
checkStagePrefixes(const TempDirectory& directory, std::vector<std::uint32_t> prefix,
                   const NativeJson& final, const std::string& request,
                   GgufStageSignal signal, const std::string& fixture,
                   std::vector<NativeJson>* baseline, bool blocks)
{
  const auto write = [](const auto& path, const NativeJson& doc) {
    std::ofstream out(path);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out << doc;
    out.close();
  };
  const auto model = nativePlanningDigest(fixture + "-model");
  const auto revision = nativePlanningDigest(fixture + "-fixture").substr(7, 40);
  const auto ref = directory.path("reference");
  const NativeJson frozen{{"context", 256}, {"eosToken", 1}, {"cut", 2}};
  auto policy = frozen;
  policy.update(NativeJson{
    {"schema", "ndnsf-di-gguf-pp-oracle-v1"}, {"referenceMode", "full-prefix"},
    {"modelDigest", model}, {"sourceRevision", revision},
    {"tokenizerDigest", nativePlanningDigest("tokenizer")}, {"promptTokens", prefix},
    {"maxNewTokens", 3}, {"minNewTokens", 3}, {"vocabularySize", 3},
    {"hiddenSize", 32}, {"layerCount", 3}, {"stateAbsoluteTolerance", 1e-3},
    {"logitsAbsoluteTolerance", 1e-3},
    {"participants", {{{"provider", "/A"},
                       {"artifactDigest", nativePlanningDigest(fixture + "-Stage0")}},
                      {{"provider", "/B"},
                       {"artifactDigest", nativePlanningDigest(fixture + "-Stage1")}}}},
    {"layerOracle", {{"expertCount", 2}, {"topK", 2}, {"engramLayers", {0}},
                     {"engramHeads", 1}, {"engramHeadWidth", 32}, {"engramRowCount", 7},
                     {"routeWeightAbsoluteTolerance", 1e-4},
                     {"sharedExpertAbsoluteTolerance", 1e-4},
                     {"engramRowsAbsoluteTolerance", 1e-4},
                     {"engramOutputAbsoluteTolerance", 1e-4}}}});
  if (blocks) {
    policy["captureFormat"] = "blocks-v1";
    policy["positionPolicyDigest"] = nativePlanningDigest("position");
  }
  write(directory.path("policy"), policy);
  write(directory.path("final"), final);
  for (std::size_t epoch = 0; epoch < 3; ++epoch) {
    const auto rows = prefix.size();
    const auto current = epoch == 0 ? rows : 1;
    for (const bool left : {true, false}) {
      const auto file = directory.path(left ? "left" : "right") /
                        (std::to_string(epoch) + (blocks ? ".ggcap" : ".json"));
      if (blocks) {
        checkBlockRecord(file, baseline->at(2 * epoch + (left ? 0 : 1)));
        continue;
      }
      std::ifstream input(file);
      BOOST_REQUIRE_MESSAGE(input.good(), file);
      const auto doc = NativeJson::parse(input);
      if (baseline)
        baseline->push_back(doc);
      const auto& record = doc.at("record");
      BOOST_REQUIRE(record.at("inferenceEpoch") == epoch);
      const auto& tensors = record.at("gguf").at("layerTensors");
      BOOST_REQUIRE_EQUAL(tensors.size(), left ? 13u : 4u);
      std::size_t count = 0;
      for (const auto& tensor : tensors) {
        BOOST_REQUIRE(tensor.at("shape").front() == current);
        count += tensor.at("values").size();
      }
      BOOST_CHECK_EQUAL(count, current * (left ? 361 : 68));
      std::size_t outputs = 0;
      for (const auto& tensor : record.at("logits"))
        outputs += tensor.at("values").size();
      BOOST_CHECK_EQUAL(outputs, left ? current * 132 : 3);
      BOOST_TEST_MESSAGE("captured " << record.at("role") << " epoch=" << epoch
                         << " rows=" << current << " tensors=" << tensors.size()
                         << " elements=" << count << " outputs=" << outputs
                         << " bytes=" << std::filesystem::file_size(file));
    }
    const auto path = ref / ("prefix-" + std::to_string(epoch));
    std::filesystem::create_directories(blocks ? path : path / "layers");
    const auto scores = expectedStageScores(signal, prefix, rows - 1);
    const auto best = std::max_element(scores.begin(), scores.end());
    const auto chosen = std::distance(scores.begin(), best);
    auto complete = frozen;
    complete.update(NativeJson{{"promptTokens", prefix}, {"maxNewTokens", 1},
                               {"generatedTokens", {chosen}}});
    write(path / "complete.json", complete);
    std::vector<float> hidden(rows * 4 * 32);
    std::vector<int> experts;
    std::vector<int> table;
    for (std::size_t i = 0; i < rows; ++i) {
      for (int stream = 0; stream < 4; ++stream) {
        const auto offset = (i * 4 + stream) * 32;
        hidden[offset] = 1;
        hidden[offset + 1] = prefix[i] == 2 ? -1 : 0;
      }
      experts.insert(experts.end(), {0, 1});
      const auto previous = i ? prefix[i - 1] : 0;
      table.push_back(((3 * prefix[i]) ^ (5 * previous)) % 7);
    }
    NativeJson layers = NativeJson::object();
    const auto add = [&](const std::string& name, const char* type,
                         NativeJson shape, const auto& values) {
      layers[name] = {{"dtype", type}, {"shape", shape}, {"values", values}};
    };
    for (int layer = 0; layer < 3; ++layer) {
      const auto suffix = "-" + std::to_string(layer);
      add("ffn_moe_topk" + suffix, "int32", {rows, 2}, experts);
      add("ffn_moe_weights_scaled" + suffix, "float32", {rows, 2},
          std::vector<float>(rows * 2, 0.75f));
      add("ffn_shexp" + suffix, "float32", {rows, 32}, std::vector<float>(rows * 32));
    }
    add("engram_ids-0", "int32", {rows, 1}, table);
    add("engram_rows-0", "float32", {rows, 1, 32}, std::vector<float>(rows * 32));
    add("engram_out-0", "float32", {rows, 4, 32}, hidden);
    NativeJson ids;
    for (const auto& name : {"h.2", "pre_mix.2"}) {
      NativeJson shape = {rows, 4};
      if (name[0] == 'h')
        shape.push_back(32);
      ids[name] = {{"role", "Stage0"}, {"rank", 0}, {"epoch", 0},
                   {"dtype", "float32"}, {"shape", shape}};
    }
    const NativeJson states{{"h.2", hidden},
                            {"pre_mix.2", std::vector<float>(rows * 4, 0.500001f)}};
    if (blocks) {
      GgufBlockWriter writer;
      const auto put = [&](const std::string& name, const NativeJson& shape, const auto& values,
                           const char* type) {
        writer.appendBytes(name, type, shape.get<std::vector<std::int64_t>>(), values.data(),
                           values.size() * sizeof(values.front()));
      };
      for (const auto& [name, item] : layers.items()) {
        const auto& data = item.at("values");
        if (item.at("dtype") == "int32")
          put(name, item.at("shape"), data.get<std::vector<std::int32_t>>(), "int32");
        else
          put(name, item.at("shape"), data.get<std::vector<float>>(), "float32");
      }
      for (const auto& [name, item] : states.items())
        put(name, ids.at(name).at("shape"), item.get<std::vector<float>>(), "float32");
      put("logits", {1, 1, 3}, scores, "float32");
      writer.publish(path / "epoch-0.ggcap",
        {{"schema", "ndnsf-di-gguf-reference-blocks-v1"}, {"modelDigest", model},
         {"sourceRevision", revision}, {"stateIdentities", ids}, {"epoch", 0}, {"token", chosen}},
        MAX_COMPLETE_KV_CAPTURE_REQUEST_BYTES);
    }
    else {
      write(path / "layers/epoch-0.json",
            {{"schema", "ndnsf-di-gguf-layer-oracle-v1"}, {"modelDigest", model},
             {"sourceRevision", revision}, {"epoch", 0}, {"tensors", layers}});
      write(path / "epoch-0.json", {{"schema", "ndnsf-di-deepseek-v41-oracle-capture-v3"},
            {"modelDigest", model}, {"sourceRevision", revision}, {"stateIdentities", ids},
            {"rounds", {{{"tokens", {chosen}}, {"logits", scores},
                         {"states", states}}}}});
    }
    prefix.push_back(static_cast<std::uint32_t>(chosen));
  }

  const auto* installed = std::getenv("NDNSF_TEST_RUNTIME_PREFIX");
  const auto exe = installed ? std::filesystem::path(installed) / "bin/ndnsf-di-gguf-compare"
                             : ndnsf::test::testBinaryPath("ndnsf-di-gguf-compare");
  BOOST_REQUIRE(exe.is_absolute());
  const auto compare = [&](const char* label, int matched, const std::string& reason) {
    const auto out = directory.path(label);
    const auto status = ndn_service_framework::test::runOwnedTestProcess(exe,
      {exe, directory.path("policy"), ref, directory.path("left"), directory.path("right"),
       directory.path("final"), request}, {}, std::chrono::seconds(15), out);
    std::ifstream in(out);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    BOOST_TEST_MESSAGE(label << " status=" << status << " " << text);
    BOOST_REQUIRE_EQUAL(status, reason.empty() ? 0 : 1);
    const auto result = NativeJson::parse(text);
    BOOST_CHECK(result.at("matched") == reason.empty());
    BOOST_CHECK(result.at("matchedEpochs") == matched);
    BOOST_CHECK(result.at("reason").get<std::string>().find(reason) != std::string::npos);
  };
  compare("analytical", 3, {});
  if (blocks) {
    const auto original = policy;
    policy["positionPolicyDigest"] = nativePlanningDigest("different-position");
    write(directory.path("policy"), policy);
    compare("wrong-position", 0, "position digest differs from the frozen policy");
    write(directory.path("policy"), original);
    compare("restored", 3, {});
    return;
  }
  const auto last = ref / "prefix-2/layers/epoch-0.json";
  std::ifstream input(last);
  const auto original = NativeJson::parse(input);
  auto changed = original;
  auto& ids = changed["tensors"]["engram_ids-0"]["values"];
  ids.at(0) = (ids.at(0).get<int>() + 1) % 7;
  write(last, changed);
  compare("early-index", 2, "layer integer differs: engram_ids-0 at 0");
  ids.erase(ids.begin());
  write(last, changed);
  compare("missing-row", 2, "layer tensor values are incomplete: engram_ids-0");
  write(last, original);
  compare("restored", 3, {});
}

void
runStageAcrossWindow(std::optional<std::size_t> marker, std::vector<NativeJson>* baseline = nullptr)
{
  const bool blocks = baseline && !baseline->empty();
  const auto signal = marker ? GgufStageSignal::WindowMarker : GgufStageSignal::Residual;
  const std::string fixture = marker ? "window-marker" : "cpu-stage";
  const std::string label = marker ? "marker-" + std::to_string(*marker) : "full-prefix";
  const auto request = "/gguf/" + label + "-request";
  const auto session = "gguf-" + label + "-session";
  TempDirectory directory;
  const auto metadata = directory.path("metadata.gguf");
  const auto weights = directory.path("weights.gguf");
  const auto output = directory.path("output.gguf");
  ndnsf::test::deepseek::writeGgufStageFixture(
    metadata, weights, output, ndnsf::test::deepseek::GgufStageEdgePacking::F32, signal);
  writeFile(metadata, makePipelineMetadata({2, 2, 0}, {0}, {0}, -1, {}, true, true, true,
                                           true, 256, 128));
  constexpr auto WIDTH = ndnsf::test::deepseek::GGUF_STAGE_FIXTURE_WIDTH;
  const auto index = directory.path("index.json");
  const auto inventory = nativeGgufMaterialIndexJson({metadata, weights, output});
  std::ofstream(index) << inventory;
  const auto pin = nativePlanningDigest(inventory);
  const auto material = [&](std::uint64_t begin, std::uint64_t end) {
    auto role = std::make_shared<NativeSelectionRoleV3>();
    role->adapterId = "deepseek-v41";
    role->layerBegin = begin;
    role->layerEnd = end;
    role->ggufMaterialIndexDigest = pin;
    return std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
      role, nativeOpenPinnedGgufMaterialIndexFile(index, pin), {}, {}, {}});
  };
  GgufCpuStageLimits limits{256, 1U << 20, 1U << 20, 4U << 20, 4U << 20,
                            4U << 20, 4U << 20, 4U << 20, 4U << 20, 2};
  std::vector<std::int64_t> prompt(127);
  if (marker)
    prompt.at(*marker) = 2;
  else {
    for (std::size_t i = 0; i < prompt.size(); ++i)
      prompt[i] = i % 2 == 0 ? 2 : 0;
  }
  std::vector<std::uint32_t> tokens(prompt.begin(), prompt.end());
  // A shared plane fits the original 4 MiB limit. The verified reads alone
  // need 2 MiB, leaving nothing for the attention graph at that limit.
  auto insufficient = limits;
  insufficient.attentionWorkspaceBytes = 2U << 20;
  GgufCpuStage shortBudget(material(0, 3), insufficient);
  BOOST_CHECK_EXCEPTION(shortBudget.run(0, tokens, {}), std::runtime_error,
    [](const auto& error) { return std::string(error.what()) == "GGUF_CPU_SWA_WORKSPACE"; });
  const auto left = directory.path("left");
  const auto right = directory.path("right");
  const std::string leftProvider = "/A";
  const std::string rightProvider = "/B";
  OnnxKvStateProbe leftProbe(left, leftProvider, true, "h.2,pre_mix.2",
                             MAX_COMPLETE_KV_CAPTURE_REQUEST_BYTES);
  OnnxKvStateProbe rightProbe(right, rightProvider, true, "logits",
                              MAX_COMPLETE_KV_CAPTURE_REQUEST_BYTES);

  const auto modelDigest = nativePlanningDigest(fixture + "-model");
  const auto artifactDigest = [&](const std::string& role) {
    return nativePlanningDigest(fixture + "-" + role);
  };
  const auto plan = nativePlanningDigest(label + "-plan");
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  const auto create = [&](std::uint64_t begin, std::uint64_t end,
                          const std::string& roleName, const std::string& provider) {
    const auto stored = material(begin, end);
    auto role = std::make_shared<NativeSelectionRoleV3>(*stored->contract);
    role->selectedRole = role->role = roleName;
    role->backend = GGUF_CPU_STAGE_BACKEND;
    role->backendAbi = GGUF_CPU_STAGE_ABI;
    role->modelManifestDigest = modelDigest;
    role->artifactDigest = artifactDigest(roleName);
    const auto width = static_cast<std::int64_t>(WIDTH);
    if (begin != 0)
      role->expectedInputs = {{"h.2", "float32", {std::string("tokens"), 4L, width}}};
    if (end == 3)
      role->expectedOutputs = {{"logits", "float32", {1L, std::string("tokens"), 3L}}};
    else
      role->expectedOutputs = {{"h.2", "float32", {std::string("tokens"), 4L, width}}};
    const auto [stateIn, stateOut] = ggufPipelineStatePorts(begin);
    role->expectedInputs.push_back({stateIn.name, stateIn.dtype, stateIn.shape});
    role->expectedOutputs.push_back({stateOut.name, stateOut.dtype, stateOut.shape});
    NativeModelRunnerSpec spec;
    spec.role = roleName;
    spec.backend = role->backend;
    spec.kind = "gguf";
    spec.ggufPipelineMaterials = std::make_shared<const GgufPipelineMaterials>(
      GgufPipelineMaterials{role, stored->shards, {}, {}, {}});
    NativeSelectionProjectionV3 projection;
    projection.planDigest = plan;
    projection.assembly = *role;
    bindNativeRunnerPreparationContext(spec, projection, {provider, "boot", 1, "/tmp"});
    spec.metadata[GGUF_CPU_LIMITS_METADATA] = nativeCanonicalJson(NativeJson{
      {"context_tokens", limits.contextTokens}, {"state_bytes", limits.stateBytes},
      {"host_expert_cache_bytes", limits.hostExpertCacheBytes},
      {"expert_workspace_bytes", limits.expertWorkspaceBytes},
      {"layer_workspace_bytes", limits.layerWorkspaceBytes},
      {"attention_workspace_bytes", limits.attentionWorkspaceBytes},
      {"index_workspace_bytes", limits.indexWorkspaceBytes},
      {"compressor_workspace_bytes", limits.compressorWorkspaceBytes},
      {"edge_workspace_bytes", limits.edgeWorkspaceBytes},
      {"threads", limits.threads}, {"expert_tier", "host"}});
    auto runner = factory.create(spec);
    BOOST_REQUIRE(runner);
    return runner;
  };
  const auto leftRunner = create(0, 2, "Stage0", leftProvider);
  const auto rightRunner = create(2, 3, "Stage1", rightProvider);

  auto bus = std::make_shared<tests::PartialBus>();
  auto io = std::make_shared<tests::CancellableBusDependencyIo>(bus);
  NativeProviderRuntime leftRuntime(1);
  NativeProviderRuntime rightRuntime(1);
  NativeExecutionPlan pipeline;
  pipeline.roles = {"Stage0", "Stage1"};
  pipeline.dependencies.emplace_back(std::vector<std::string>{"Stage0"},
    std::vector<std::string>{"Stage1"}, "gguf-stage-2", "/ndnsf-di",
    "{producerProvider}/Stage/{sessionId}/{sequence}", 0, 0,
    std::vector<std::string>{"h.2", "pre_mix.2", "position_ids.2", "input_ids.2"});
  pipeline.dependencies.back().operationKind = "PIPELINE";
  NativeProviderAssignment assignment{{{"Stage0", leftProvider}, {"Stage1", rightProvider}}};
  bindNativeGenerationFeedback(pipeline, {"Stage1", {"Stage0"}}, "input_ids",
                               request, 1,
                               assignment.providerByRole);
  const auto configure = [&](NativeProviderRuntime& runtime, const std::string& role,
                             std::uint32_t begin, std::uint32_t end,
                             const std::string& provider) {
    NativeEpochCoordinatorConfig config{runtime, pipeline, assignment, io};
    config.sessionId = session;
    config.requestId = request;
    config.lineagePlanDigest = plan;
    config.role = role;
    config.localProvider = provider;
    config.maxEpochs = 3;
    if (blocks)
      config.ggufBlockCaptureBytes = MAX_COMPLETE_KV_CAPTURE_REQUEST_BYTES;
    config.eosTokenIds = {1};
    config.executionDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    config.positionPolicyDigest = nativePlanningDigest("position");
    config.samplingDigest = nativePlanningDigest("greedy");
    const auto [stateIn, stateOut] = ggufPipelineStatePorts(begin);
    config.stateInputNames = {stateIn.name};
    config.stateOutputNames = {stateOut.name};
    DecodeStateIdentityV1 binding;
    binding.modelDigest = modelDigest;
    binding.graphSemanticDigest = nativePlanningDigest(
      marker ? "marker-graph" : "full-prefix-graph");
    binding.artifactDigest = artifactDigest(role);
    binding.adapterDigest = nativePlanningDigest("adapter");
    binding.tokenizerDigest = nativePlanningDigest("tokenizer");
    binding.runnerDigest = nativePlanningDigest("runner");
    binding.roleName = role;
    binding.roleSplitDigest = nativePlanningDigest(role);
    binding.layerBegin = begin;
    binding.layerEnd = end;
    binding.prefixDigest = nativePlanningDigest("prefix");
    binding.prefixTokenCount = 1;
    binding.positionDigest = config.positionPolicyDigest;
    binding.precision = "fp32";
    binding.layoutDigest = nativePlanningDigest("layout");
    binding.stateSchemaDigest = nativePlanningDigest("state");
    binding.stateComponentDigests = {nativePlanningDigest(stateIn.name)};
    binding.runtimeAbiDigest = nativePlanningDigest(GGUF_CPU_STAGE_ABI);
    binding.securityDomainDigest = nativePlanningDigest("domain");
    binding.providerIdentity = provider;
    binding.providerBootId = "boot";
    binding.cacheEpoch = 1;
    binding.requestId = config.requestId;
    binding.attemptEpoch = config.attemptEpoch;
    binding.generationId = label + "-generation";
    binding.validate();
    config.stateIdentityTemplate = std::move(binding);
    return config;
  };
  auto leftConfig = configure(leftRuntime, "Stage0", 0, 2, leftProvider);
  auto rightConfig = configure(rightRuntime, "Stage1", 2, 3, rightProvider);
  leftConfig.prepareRunner = [leftRunner] { return leftRunner; };
  rightConfig.prepareRunner = [rightRunner] { return rightRunner; };
  std::exception_ptr leftObservationError;
  std::exception_ptr rightObservationError;
  const auto observe = [](OnnxKvStateProbe& probe, std::exception_ptr& failure) {
    return [&](const RoleSpec& role, const ProviderRoleResult& result,
               std::optional<std::int64_t> token) {
      try {
        probe.recordGgufEpoch(role, result, token);
      }
      catch (...) {
        if (!failure)
          failure = std::current_exception();
      }
    };
  };
  leftConfig.committedEpochObserver = observe(leftProbe, leftObservationError);
  rightConfig.committedEpochObserver = observe(rightProbe, rightObservationError);
  NamedTensor initial{"input_ids", TensorElementType::Int64,
                      {1, static_cast<std::int64_t>(prompt.size())},
                      std::vector<std::uint8_t>(prompt.size() * sizeof(std::int64_t))};
  std::memcpy(initial.payload.data(), prompt.data(), prompt.size() * sizeof(std::int64_t));
  leftConfig.initialInputs["prompt"] = makeEncodedTensorBundle("prompt", {std::move(initial)});
  std::vector<NativeJson> events;
  rightConfig.eventSink = [&](const auto& payload) {
    events.push_back(nativeParseJson(std::string(payload.begin(), payload.end())));
    return true;
  };
  const auto run = [bus](NativeEpochCoordinatorConfig config) {
    try {
      return runNativeEpochCoordinator(std::move(config));
    }
    catch (...) {
      bus->cancel(std::current_exception());
      throw;
    }
  };
  auto leftFuture = std::async(std::launch::async, [&, config = std::move(leftConfig)]() mutable {
    return run(std::move(config));
  });
  const auto rightResult = run(std::move(rightConfig));
  const auto leftResult = leftFuture.get();
  // The coordinator deliberately swallows observation faults after commit, so
  // the test must retain and rethrow the probe's exception explicitly.
  if (leftObservationError || rightObservationError)
    std::rethrow_exception(leftObservationError ? leftObservationError
                                                : rightObservationError);
  BOOST_CHECK(leftResult.stoppedByUpstream);
  BOOST_CHECK(!leftResult.finalPayload);
  BOOST_CHECK_EQUAL(leftResult.epochsExecuted, 3u);
  BOOST_REQUIRE(rightResult.finalPayload);
  BOOST_CHECK_EQUAL(rightResult.epochsExecuted, 3u);
  BOOST_REQUIRE_EQUAL(events.size(), 3u);
  // Only a marker in the first position leaves the window at length 129.
  const std::array<int, 3> delivered{0, 0, marker && *marker == 0 ? 2 : 0};
  for (std::size_t epoch = 0; epoch < events.size(); ++epoch) {
    BOOST_REQUIRE_EQUAL(events[epoch].at("tokenId").get<std::int64_t>(), delivered[epoch]);
    BOOST_CHECK_EQUAL(events[epoch].at("tokenEpoch").get<std::size_t>(), epoch + 1);
  }
  const auto final = nativeParseJson(
    std::string(rightResult.finalPayload->begin(), rightResult.finalPayload->end()));
  BOOST_REQUIRE(final.at("tokenIds") == NativeJson(delivered));
  for (std::size_t epoch = 0; epoch < events.size(); ++epoch) {
    // Rebuild from the prompt and only the tokens actually delivered so far.
    GgufCpuStage full(material(0, 3), limits);
    const auto prediction = full.run(0, tokens, {});
    BOOST_REQUIRE_EQUAL(prediction.logits.size(), tokens.size() * 3);
    float maxError = 0;
    for (std::size_t row = 0; row < tokens.size(); ++row) {
      const auto expected = expectedStageScores(signal, tokens, row);
      for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto error = prediction.logits[3 * row + i] - expected[i];
        BOOST_CHECK_SMALL(error, (marker ? 1e-3f : 1e-5f));
        maxError = std::max(maxError, std::abs(error));
      }
    }
    const auto last = prediction.logits.end() - 3;
    BOOST_CHECK_EQUAL(std::distance(last, std::max_element(last, prediction.logits.end())),
                      delivered[epoch]);
    BOOST_TEST_MESSAGE("recomputed rows=" << tokens.size() << " scores="
                       << prediction.logits.size() << " maxError=" << maxError);
    tokens.push_back(events[epoch].at("tokenId").get<std::uint32_t>());
  }
  checkStagePrefixes(directory, {prompt.begin(), prompt.end()}, final, request, signal,
                     fixture, baseline, blocks);
  BOOST_CHECK(!leftRunner->stateHandleSnapshot(session));
  BOOST_CHECK(!rightRunner->stateHandleSnapshot(session));
}

BOOST_AUTO_TEST_CASE(CpuStageCapturesWindowInBlocks)
{
  std::vector<NativeJson> baseline;
  runStageAcrossWindow(0, &baseline);
  BOOST_REQUIRE_EQUAL(baseline.size(), 6u);
  runStageAcrossWindow(0, &baseline);
}

BOOST_AUTO_TEST_CASE(CpuStageCapturesFullPrefixAcrossWindow)
{
  runStageAcrossWindow(std::nullopt);
}

BOOST_AUTO_TEST_CASE(CpuStageEvictsFirstMarkerAtPosition129)
{
  runStageAcrossWindow(0);
}

BOOST_AUTO_TEST_CASE(CpuStageKeepsSecondMarkerAtPosition129)
{
  runStageAcrossWindow(1);
}
#endif

BOOST_AUTO_TEST_CASE(GgufLogitsRunnerTranslatesTokenInputsAndLogits)
{
  struct FakeBackend final : GgufLogitsBackend
  {
    std::vector<std::int64_t> seen;
    std::vector<float> logits(const std::vector<std::int64_t>& tokens) override
    {
      seen = tokens;
      return {0.1f, 0.2f, 0.7f};
    }
  };
  auto backend = std::make_shared<FakeBackend>();
  GgufLogitsRunner runner(backend);
  NamedTensor input;
  input.name = "input_ids";
  input.elementType = TensorElementType::Int64;
  input.shape = {3};
  input.payload.resize(3 * sizeof(std::int64_t));
  const std::int64_t tokens[] = {7, 8, 9};
  std::memcpy(input.payload.data(), tokens, sizeof(tokens));
  RoleExecutionContext context;
  TensorBundle bundle;
  bundle.name = "input_ids";
  bundle.payload = encodeTensorBundle({input});
  bundle.expectedBytes = bundle.payload.size();
  context.inputsByScope["tokens"] = bundle;
  const auto outputs = runner.run(context);
  BOOST_REQUIRE_EQUAL(outputs.count("logits"), 1u);
  const auto decodedOutput = decodeTensorBundle(outputs.at("logits").payload);
  BOOST_REQUIRE_EQUAL(decodedOutput.size(), 1u);
  BOOST_CHECK_EQUAL(decodedOutput[0].shape.at(0), 3);
  const auto* values = reinterpret_cast<const float*>(decodedOutput[0].payload.data());
  BOOST_CHECK_CLOSE(values[2], 0.7f, 0.001f);
  BOOST_CHECK_EQUAL(backend->seen.size(), 3u);
  BOOST_CHECK_EQUAL(backend->seen[1], 8);

  RoleExecutionContext empty;
  BOOST_CHECK_THROW(runner.run(empty), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(ProcessBackendReadsLogitsFile)
{
  TempDirectory directory;
  const auto runner = directory.path("fake-runner.sh");
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << "#!/bin/sh\n"
              "out=\"\"\n"
              "while [ $# -gt 0 ]; do\n"
              "  if [ \"$1\" = \"--logits-out\" ]; then out=\"$2\"; fi\n"
              "  shift\n"
              "done\n"
              "[ -n \"$out\" ] || exit 3\n"
              "printf '\\000\\000\\200?\\000\\000\\000@\\000\\000@@' > \"$out\"\n";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  const auto model = directory.path("fake.gguf");
  writeFile(model, makeShard({kGate}));
  GgufProcessBackend backend(runner.string(), model.string(), 1, 0);
  const auto values = backend.logits({1, 2, 3});
  BOOST_REQUIRE_EQUAL(values.size(), 3u);
  BOOST_CHECK_CLOSE(values[0], 1.0f, 0.001f);
  BOOST_CHECK_CLOSE(values[1], 2.0f, 0.001f);
  BOOST_CHECK_CLOSE(values[2], 3.0f, 0.001f);
}

BOOST_AUTO_TEST_CASE(ProcessBackendRegistersInTheRunnerFactory)
{
  TempDirectory directory;
  const auto runnerPath = directory.path("fake-runner.sh");
  {
    std::ofstream script(runnerPath);
    BOOST_REQUIRE(script);
    script << "#!/bin/sh\n"
              "out=\"\"\n"
              "while [ $# -gt 0 ]; do\n"
              "  if [ \"$1\" = \"--logits-out\" ]; then out=\"$2\"; fi\n"
              "  shift\n"
              "done\n"
              "[ -n \"$out\" ] || exit 3\n"
              "printf '\\000\\000\\200?\\000\\000\\000@\\000\\000@@' > \"$out\"\n";
  }
  std::filesystem::permissions(runnerPath, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  const auto modelPath = directory.path("fake.gguf");
  writeFile(modelPath, makeShard({kGate}));
  RegistryNativeModelRunnerFactory factory;
  registerGgufProcessBackend(factory);
  NativeModelRunnerSpec spec;
  spec.backend = "gguf-llama-process";
  spec.metadata = {{"gguf_runner", runnerPath.string()},
                   {"gguf_model", modelPath.string()},
                   {"gguf_threads", "1"},
                   {"gguf_gpu_layers", "0"}};
  const auto runner = factory.create(spec);
  BOOST_REQUIRE(runner != nullptr);
  NamedTensor input;
  input.name = "input_ids";
  input.elementType = TensorElementType::Int64;
  input.shape = {3};
  input.payload.resize(3 * sizeof(std::int64_t));
  const std::int64_t tokens[] = {1, 2, 3};
  std::memcpy(input.payload.data(), tokens, sizeof(tokens));
  RoleExecutionContext context;
  TensorBundle bundle;
  bundle.name = "input_ids";
  bundle.payload = encodeTensorBundle({input});
  bundle.expectedBytes = bundle.payload.size();
  context.inputsByScope["tokens"] = bundle;
  const auto outputs = runner->run(context);
  BOOST_REQUIRE_EQUAL(outputs.count("logits"), 1u);
}

BOOST_AUTO_TEST_CASE(GgufBackendCanBeDescribedByAServiceManifest)
{
  std::istringstream manifest(R"({
    "services": [{
      "name": "/Spec273/Backbone",
      "artifacts": [{
        "role": "/Role/GGUF",
        "kind": "PIPELINE_RANGE",
        "backend": "gguf-llama-process",
        "path": "/tmp/model.gguf",
        "metadata": {
          "gguf_runner": "/tmp/ndnsf-di-gguf-runner",
          "gguf_model": "/tmp/model.gguf",
          "gguf_threads": "8",
          "token_input": "input_ids",
          "logits_output": "logits"
        }
      }]
    }]
  })");
  const auto specs = nativeModelRunnerSpecsForServiceManifestFromJson(
    manifest, "/Spec273/Backbone");
  BOOST_REQUIRE_EQUAL(specs.size(), 1u);
  BOOST_CHECK_EQUAL(specs[0].backend, "gguf-llama-process");
  BOOST_CHECK_EQUAL(specs[0].metadata.at("gguf_runner"), "/tmp/ndnsf-di-gguf-runner");
  BOOST_CHECK_EQUAL(specs[0].metadata.at("gguf_model"), "/tmp/model.gguf");
  BOOST_CHECK_EQUAL(specs[0].metadata.at("logits_output"), "logits");
}

BOOST_AUTO_TEST_CASE(GgufProcessBackendRejectsInvalidFactoryInputs)
{
  TempDirectory directory;
  RegistryNativeModelRunnerFactory factory;
  registerGgufProcessBackend(factory);
  NativeModelRunnerSpec missing;
  missing.backend = "gguf-llama-process";
  BOOST_CHECK_THROW(factory.create(missing), std::runtime_error);
  NativeModelRunnerSpec invalid;
  invalid.backend = "gguf-llama-process";
  invalid.metadata = {{"gguf_runner", directory.path("missing-runner").string()},
                      {"gguf_model", directory.path("missing-model").string()}};
  BOOST_CHECK_THROW(factory.create(invalid), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ServeBackendKeepsOneProtocolProcess)
{
  TempDirectory directory;
  const auto runner = directory.path("fake-server.py");
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << "#!/usr/bin/env python3\n"
              "import struct, sys\n"
              "for line in sys.stdin:\n"
              "    if not line.strip(): continue\n"
              "    sys.stdout.buffer.write(struct.pack('<I', 3))\n"
              "    sys.stdout.buffer.write(struct.pack('<3f', 1.0, 2.0, 3.0))\n"
              "    sys.stdout.buffer.flush()\n";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  const auto model = directory.path("fake.gguf");
  writeFile(model, makeShard({kGate}));
  GgufServeBackend backend(runner.string(), model.string(), 1, 0);
  const auto first = backend.logits({1, 2, 3});
  const auto second = backend.logits({4, 5});
  BOOST_REQUIRE_EQUAL(first.size(), 3u);
  BOOST_CHECK_CLOSE(first[2], 3.0f, 0.001f);
  BOOST_CHECK_EQUAL(second.size(), 3u);
}

BOOST_AUTO_TEST_CASE(ServeBackendRegistersInTheFactory)
{
  TempDirectory directory;
  const auto runnerPath = directory.path("fake-server.py");
  {
    std::ofstream script(runnerPath);
    BOOST_REQUIRE(script);
    script << "#!/usr/bin/env python3\n"
              "import struct, sys\n"
              "for line in sys.stdin:\n"
              "    if not line.strip(): continue\n"
              "    sys.stdout.buffer.write(struct.pack('<I', 3))\n"
              "    sys.stdout.buffer.write(struct.pack('<3f', 1.0, 2.0, 3.0))\n"
              "    sys.stdout.buffer.flush()\n";
  }
  std::filesystem::permissions(runnerPath, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  const auto modelPath = directory.path("fake.gguf");
  writeFile(modelPath, makeShard({kGate}));
  RegistryNativeModelRunnerFactory factory;
  registerGgufServeBackend(factory);
  NativeModelRunnerSpec spec;
  spec.backend = "gguf-llama-serve";
  spec.metadata = {{"gguf_runner", runnerPath.string()},
                   {"gguf_model", modelPath.string()},
                   {"gguf_threads", "1"},
                   {"gguf_gpu_layers", "0"}};
  const auto runner = factory.create(spec);
  BOOST_REQUIRE(runner != nullptr);
  NamedTensor input;
  input.name = "input_ids";
  input.elementType = TensorElementType::Int64;
  input.shape = {2};
  input.payload.resize(2 * sizeof(std::int64_t));
  const std::int64_t tokens[] = {1, 2};
  std::memcpy(input.payload.data(), tokens, sizeof(tokens));
  RoleExecutionContext context;
  TensorBundle bundle;
  bundle.name = "input_ids";
  bundle.payload = encodeTensorBundle({input});
  bundle.expectedBytes = bundle.payload.size();
  context.inputsByScope["tokens"] = bundle;
  BOOST_CHECK_EQUAL(runner->run(context).count("logits"), 1u);
}

BOOST_AUTO_TEST_CASE(ServeBackendMapsOffloadMetadataToArguments)
{
  TempDirectory directory;
  const auto modelPath = directory.path("fake.gguf");
  writeFile(modelPath, makeShard({kGate}));
  const auto serverPath = directory.path("argument-server.py");
  const auto argumentsPath = std::filesystem::path(serverPath.string() + ".args");
  {
    std::ofstream script(serverPath);
    BOOST_REQUIRE(script);
    script << "#!/usr/bin/env python3\n"
              "import struct, sys\n"
              "with open(sys.argv[0] + '.args', 'w') as output:\n"
              "    output.write('\\n'.join(sys.argv[1:]))\n"
              "for line in sys.stdin:\n"
              "    if not line.strip(): continue\n"
              "    sys.stdout.buffer.write(struct.pack('<I', 3))\n"
              "    sys.stdout.buffer.write(struct.pack('<3f', 1.0, 2.0, 3.0))\n"
              "    sys.stdout.buffer.flush()\n";
  }
  std::filesystem::permissions(serverPath, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  RegistryNativeModelRunnerFactory factory;
  registerGgufServeBackend(factory);
  NamedTensor input;
  input.name = "input_ids";
  input.elementType = TensorElementType::Int64;
  input.shape = {2};
  input.payload.resize(2 * sizeof(std::int64_t));
  const std::int64_t tokens[] = {1, 2};
  std::memcpy(input.payload.data(), tokens, sizeof(tokens));
  RoleExecutionContext context;
  TensorBundle bundle;
  bundle.name = "input_ids";
  bundle.payload = encodeTensorBundle({input});
  bundle.expectedBytes = bundle.payload.size();
  context.inputsByScope["tokens"] = bundle;
  const auto execute = [&](const NativeModelRunnerSpec& spec) {
    const auto runner = factory.create(spec);
    BOOST_REQUIRE(runner != nullptr);
    BOOST_CHECK_EQUAL(runner->run(context).count("logits"), 1u);
    std::ifstream argumentsFile(argumentsPath);
    BOOST_REQUIRE(argumentsFile);
    std::vector<std::string> arguments;
    std::string line;
    while (std::getline(argumentsFile, line))
      arguments.push_back(line);
    std::filesystem::remove(argumentsPath);
    return arguments;
  };
  NativeModelRunnerSpec spec;
  spec.backend = "gguf-llama-serve";
  spec.metadata = {{"gguf_runner", serverPath.string()},
                   {"gguf_model", modelPath.string()},
                   {"gguf_threads", "1"},
                   {"gguf_gpu_layers", "0"},
                   {"gguf_context", "8"}};
  bool plainCpuMoe = false;
  bool plainCache = false;
  bool plainCpuShare = false;
  for (const auto& argument : execute(spec)) {
    if (argument == "--cpu-moe") plainCpuMoe = true;
    if (argument == "--moe-cache-mib") plainCache = true;
    if (argument == "--moe-cache-cpu-share-pct") plainCpuShare = true;
  }
  BOOST_CHECK(!plainCpuMoe);
  BOOST_CHECK(!plainCache);
  BOOST_CHECK(!plainCpuShare);

  spec.metadata["gguf_gpu_layers"] = "1";
  spec.metadata["gguf_cpu_moe"] = "true";
  spec.metadata["gguf_moe_cache_mib"] = "64";
  bool offloadCpuMoe = false;
  bool offloadCache = false;
  bool offloadCpuShare = false;
  const auto offloadArguments = execute(spec);
  for (std::size_t index = 0; index < offloadArguments.size(); ++index) {
    if (offloadArguments[index] == "--cpu-moe") offloadCpuMoe = true;
    if (offloadArguments[index] == "--moe-cache-mib") {
      offloadCache = true;
      BOOST_REQUIRE(index + 1 < offloadArguments.size());
      BOOST_CHECK_EQUAL(offloadArguments[index + 1], "64");
    }
    if (offloadArguments[index] == "--moe-cache-cpu-share-pct")
      offloadCpuShare = true;
  }
  BOOST_CHECK(offloadCpuMoe);
  BOOST_CHECK(offloadCache);
  BOOST_CHECK(!offloadCpuShare);

  spec.metadata["gguf_moe_cache_cpu_share_pct"] = "25";
  bool shareArgument = false;
  const auto shareArguments = execute(spec);
  for (std::size_t index = 0; index < shareArguments.size(); ++index) {
    if (shareArguments[index] == "--moe-cache-cpu-share-pct") {
      shareArgument = true;
      BOOST_REQUIRE(index + 1 < shareArguments.size());
      BOOST_CHECK_EQUAL(shareArguments[index + 1], "25");
    }
  }
  BOOST_CHECK(shareArgument);

  auto invalidRange = spec;
  invalidRange.metadata["gguf_moe_cache_cpu_share_pct"] = "101";
  BOOST_CHECK_EXCEPTION(factory.create(invalidRange), std::runtime_error,
    [](const auto& error) {
      return std::string(error.what()) == "GGUF_SERVE_MOE_CACHE_CPU_SHARE_INVALID";
    });

  auto missingCache = spec;
  missingCache.metadata.erase("gguf_moe_cache_mib");
  BOOST_CHECK_EXCEPTION(factory.create(missingCache), std::runtime_error,
    [](const auto& error) {
      return std::string(error.what()) == "GGUF_SERVE_MOE_CACHE_CPU_SHARE_UNSUPPORTED";
    });

  BOOST_CHECK_EXCEPTION(
    GgufServeBackend(serverPath.string(), modelPath.string(), 1, 1, 8, 0, true, 0, 10),
    std::invalid_argument, [](const auto& error) {
      return std::string(error.what()) == "GGUF_SERVE_MOE_CACHE_CPU_SHARE_ARGUMENT";
    });
  BOOST_CHECK_EXCEPTION(
    GgufServeBackend(serverPath.string(), modelPath.string(), 1, 1, 8, 0, true, 64, 101),
    std::invalid_argument, [](const auto& error) {
      return std::string(error.what()) == "GGUF_SERVE_MOE_CACHE_CPU_SHARE_ARGUMENT";
    });
}

BOOST_AUTO_TEST_CASE(ServeBackendBoundsContextAndSurvivesSiblingDestruction)
{
  TempDirectory directory;
  const auto runner = directory.path("fake-server-context.py");
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << "#!/usr/bin/env python3\n"
              "import struct, sys\n"
              "for line in sys.stdin:\n"
              "    if not line.strip(): continue\n"
              "    sys.stdout.buffer.write(struct.pack('<I', 3))\n"
              "    sys.stdout.buffer.write(struct.pack('<3f', 1.0, 2.0, 3.0))\n"
              "    sys.stdout.buffer.flush()\n";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  const auto model = directory.path("fake.gguf");
  writeFile(model, makeShard({kGate}));
  auto first = std::make_unique<GgufServeBackend>(runner.string(), model.string(), 1, 0, 2);
  auto second = std::make_unique<GgufServeBackend>(runner.string(), model.string(), 1, 0, 4);
  BOOST_CHECK_THROW(first->logits({1, 2, 3}), std::runtime_error);
  BOOST_CHECK_EQUAL(first->logits({1, 2}).size(), 3u);
  first.reset();
  BOOST_CHECK_EQUAL(second->logits({1, 2, 3, 4}).size(), 3u);
}

BOOST_AUTO_TEST_CASE(BrokenServeBackendIsPoisonedAfterFirstFailure)
{
  TempDirectory directory;
  const auto runner = directory.path("dead-server.py");
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << "#!/usr/bin/env python3\n"
              "import sys\n"
              "sys.exit(0)\n";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  const auto model = directory.path("fake.gguf");
  writeFile(model, makeShard({kGate}));
  GgufServeBackend backend(runner.string(), model.string(), 1, 0, 4);
  BOOST_CHECK_THROW(backend.logits({1, 2}), std::runtime_error);
  BOOST_CHECK_THROW(backend.logits({3, 4}), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(ResidentServeSlotClearsAndIsolatesSequentialRequests)
{
  TempDirectory directory;
  const auto runner = directory.path("resident-server.py");
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << "#!/usr/bin/env python3\n"
              "import struct, sys\n"
              "out = sys.stdout.buffer\n"
              "out.write(b'GGUF')\n"
              "out.flush()\n"
              "active = False\n"
              "for line in sys.stdin:\n"
              "    command, _, value = line.strip().partition(' ')\n"
              "    if command == 'reset' and not active:\n"
              "        active = True\n"
              "        if value == '9': break\n"
              "        out.write(struct.pack('<If', 1, float(value)))\n"
              "    elif command == 'clear' and active:\n"
              "        active = False\n"
              "        out.write(struct.pack('<I', 0))\n"
              "        if '--report-resident-device-memory' in sys.argv:\n"
              "            out.write(struct.pack('<Q', 6743))\n"
              "    else: break\n"
              "    out.flush()\n";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec,
                               std::filesystem::perm_options::add);
  const auto model = directory.path("fake.gguf");
  writeFile(model, makeShard({kGate}));
  auto slot = std::make_shared<GgufResidentSlot>();
  GgufResidentIdentity identity;
  identity.recipeDigest = "original";
  const auto create = [&] {
    return std::make_unique<GgufServeBackend>(runner.string(), model.string(), 1, 0, 4,
                                             2000, true, 0, 0, true, -1);
  };

  auto first = slot->acquire(identity, create);
  const auto original = first->backend().instanceIdentity();
  BOOST_CHECK_EXCEPTION(slot->acquire(identity, create), std::runtime_error,
    [](const std::runtime_error& e) {
      return std::string_view(e.what()) == "DI_GGUF_RESIDENT_BUSY";
    });
  BOOST_CHECK_EQUAL(first->backend().advance({1}, true).at(0), 1.0F);
  first->releaseHealthy();
  BOOST_CHECK_THROW(first->backend(), std::logic_error);
  auto next = slot->acquire(identity, create);
  BOOST_CHECK_EQUAL(next->backend().instanceIdentity(), original);
  BOOST_CHECK_EQUAL(next->backend().advance({2}, true).at(0), 2.0F);
  next->releaseHealthy();

  identity.recipeDigest = "changed";
  auto changed = slot->acquire(identity, create);
  const auto replacement = changed->backend().instanceIdentity();
  BOOST_CHECK_NE(replacement, original);
  BOOST_CHECK_THROW(changed->backend().advance({9}, true), std::runtime_error);
  BOOST_CHECK_THROW(changed->releaseHealthy(), std::runtime_error);
  auto replacementLease = slot->acquire(identity, create);
  const auto replacementAfterFailure = replacementLease->backend().instanceIdentity();
  BOOST_CHECK_NE(replacementAfterFailure, replacement);
  replacementLease.reset();
  auto finalLease = slot->acquire(identity, create);
  BOOST_CHECK_NE(finalLease->backend().instanceIdentity(), replacementAfterFailure);
  BOOST_CHECK_EQUAL(finalLease->backend().advance({3}, true).at(0), 3.0F);
  finalLease->releaseHealthy();
  BOOST_CHECK(!slot->observeIdleDeviceMemory());

  identity.devices = {"cuda:0"};
  const auto createReporting = [&] {
    return std::make_unique<GgufServeBackend>(runner.string(), model.string(), 1, 1, 4,
                                             2000, true, 0, 0, true, 0, std::nullopt, true);
  };
  auto reporting = slot->acquire(identity, createReporting);
  BOOST_CHECK(!slot->observeIdleDeviceMemory());
  const auto reportedInstance = reporting->backend().instanceIdentity();
  BOOST_CHECK_EQUAL(reporting->backend().advance({4}, true).at(0), 4.0F);
  reporting->releaseHealthy();
  const auto observation = slot->observeIdleDeviceMemory();
  BOOST_REQUIRE(observation);
  BOOST_CHECK(observation->identity == identity);
  BOOST_CHECK_EQUAL(observation->runtimeGeneration, reportedInstance);
  BOOST_CHECK_EQUAL(observation->memoryMb, 6743u);
  auto reused = slot->acquire(identity, createReporting);
  BOOST_CHECK_EQUAL(reused->backend().instanceIdentity(), reportedInstance);
  BOOST_CHECK(!slot->observeIdleDeviceMemory());
  reused->poison();
  BOOST_CHECK(!slot->observeIdleDeviceMemory());
}

BOOST_AUTO_TEST_CASE(FolderPipelineCommitsOnlyAfterTheLastPrefillSlice)
{
  TempDirectory directory;
  const auto executable = directory.path("fake-range-runner.py");
  {
    std::ofstream script(executable);
    BOOST_REQUIRE(script);
    script << R"PY(#!/usr/bin/env python3
import struct, sys
incoming, outgoing = sys.stdin.buffer, sys.stdout.buffer
stage = int(sys.argv[sys.argv.index('--stage-layer-begin') + 1])
outgoing.write(b'GGUF')
outgoing.flush()
for expected, token in ((b'reset', 1), (b'append', 2)):
    command, value = incoming.readline().split()
    if command != expected or int(value) != token:
        sys.exit(1)
    if stage and incoming.read(32) != struct.pack('<8f', *([float(token)] * 8)):
        sys.exit(2)
    count = 3 if stage else 8
    outgoing.write(struct.pack('<I' + 'f' * count, count, *([float(token)] * count)))
    outgoing.flush()
)PY";
  }
  std::filesystem::permissions(executable, std::filesystem::perms::owner_exec,
                               std::filesystem::perm_options::add);
  const auto model = directory.path("fixture.gguf");
  writeFile(model, makeShard({kGate}));
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  const auto plan = nativePlanningDigest("prefill-chunk-plan");
  const auto create = [&](const std::string& roleName, std::uint64_t begin) {
    auto role = std::make_shared<NativeSelectionRoleV3>();
    role->selectedRole = role->role = roleName;
    role->backend = GGUF_FOLDER_CPU_BACKEND;
    role->backendAbi = GGUF_FOLDER_RANGE_ABI;
    role->layerBegin = begin;
    role->layerEnd = begin + 1;
    role->modelManifestDigest = nativePlanningDigest("prefill-chunk-model");
    role->artifactDigest = nativePlanningDigest(roleName);
    role->expectedOutputs = begin == 0 ? std::vector<NativeAssemblyTensorContractV3>{
      {"h.1", "float32", {std::string("tokens"), 4L, 2L}}} :
      std::vector<NativeAssemblyTensorContractV3>{{"logits", "float32", {1L, 1L, 3L}}};
    if (begin != 0)
      role->expectedInputs.push_back({"h.1", "float32", {std::string("tokens"), 4L, 2L}});
    const auto [input, output] = ggufPipelineStatePorts(begin);
    role->expectedInputs.push_back({input.name, input.dtype, input.shape});
    role->expectedOutputs.push_back({output.name, output.dtype, output.shape});
    NativeModelRunnerSpec spec;
    spec.role = roleName;
    spec.kind = "gguf";
    spec.backend = role->backend;
    spec.metadata = {{"gguf_runner", executable.string()}, {"gguf_context_tokens", "8"},
                     {"gguf_timeout_ms", "2000"}};
    spec.ggufPipelineMaterials = std::make_shared<const GgufPipelineMaterials>(
      GgufPipelineMaterials{role, {nativeReadGgufShardIndex(model)}});
    NativeSelectionProjectionV3 projection;
    projection.planDigest = plan;
    projection.assembly = *role;
    bindNativeRunnerPreparationContext(spec, projection, {"/provider", "boot", 1, "/tmp"});
    return factory.create(spec);
  };
  const auto front = create("Front", 0);
  const auto back = create("Back", 1);
  RoleExecutionContext ctx;
  ctx.sessionId = "session";
  ctx.providerBootId = "boot";
  ctx.requestId = "request";
  ctx.attemptEpoch = 1;
  ctx.streamingStateExecution = true;
  ctx.generationInputTokenCount = 2;
  ctx.generationLineage = GenerationEpochLineageV1{
    ctx.requestId, 1, plan, "generation", 1, 0, GenerationEpochLineageV1::PREFILL,
    nativePlanningDigest("prefix"), 2, nativePlanningDigest("position"), {}, {}, 0};
  for (std::int64_t tokenId : {1L, 2L}) {
    ctx.role = "Front";
    ctx.prefillChunk = PrefillChunkContext{static_cast<std::uint32_t>(tokenId - 1), 1};
    NamedTensor token{"input_ids", TensorElementType::Int64, {1, 1},
                      std::vector<std::uint8_t>(sizeof(tokenId))};
    std::memcpy(token.payload.data(), &tokenId, sizeof(tokenId));
    ctx.inputsByScope = {{"input", makeEncodedTensorBundle("input", {std::move(token)})}};
    auto boundary = front->run(ctx);
    BOOST_REQUIRE_EQUAL(boundary.count("gguf-stage-1"), 1u);
    BOOST_CHECK(boundary.at("gguf-stage-1").localTensors);
    BOOST_CHECK(boundary.at("gguf-stage-1").payload.empty());
    auto selected = selectTensorBundle("gguf-stage-1", boundary.at("gguf-stage-1"),
                                      {"h.1", "position_ids.1", "input_ids.1"});
    BOOST_REQUIRE(selected.localTensors);
    BOOST_CHECK(selected.payload.empty());
    BOOST_CHECK(boundary.at("gguf-stage-1").localTensors->tensors.front().payload.data() ==
                selected.localTensors->tensors.front().payload.data());
    boundary.clear();
    ctx.role = "Back";
    ctx.inputsByScope = {{"gguf-stage-1", std::move(selected)}};
    const auto result = back->run(ctx);
    for (const auto& runner : {front, back}) {
      BOOST_CHECK_EQUAL(runner->stateHandleSnapshot(ctx.sessionId).has_value(), tokenId == 2);
      BOOST_CHECK_EQUAL(runner->executionEvidenceSnapshot()->executionCompleted, tokenId == 2);
    }
    if (tokenId == 1)
      BOOST_CHECK(result.empty());
    else
      BOOST_CHECK_EQUAL(result.count("logits"), 1u);
  }
  BOOST_CHECK_EXCEPTION(back->run(ctx), std::invalid_argument, [](const auto& e) {
    return std::string_view(e.what()) == "GGUF_CPU_RUNNER_PREFILL_CHUNK_CONTEXT";
  });
  BOOST_CHECK(back->stateHandleSnapshot(ctx.sessionId));
}

BOOST_AUTO_TEST_CASE(StrataProfileBindsExecutableArgumentsAndPayload)
{
  TempDirectory fixture;
  const auto runner = fixture.path("engine");
  const auto manifest = fixture.path("strata.json");
  const auto source = nativePlanningDigest("source GGUF folder");
  const std::string payload = "test engine";
  std::ofstream(runner, std::ios::binary) << payload;
  NativeJson profile{{"schema", GGUF_STRATA_SCHEMA}, {"sourceDigest", source},
    {"arguments", {"{root}/engine", "--serve"}},
    {"files", {{{"path", "engine"}, {"bytes", payload.size()},
                {"digest", nativePlanningDigest(payload)}}}}};
  const auto writeProfile = [&] {
    std::ofstream(manifest) << nativeCanonicalJson(profile);
    return nativePlanningDigest(nativeCanonicalJson(profile));
  };
  const auto pinned = writeProfile();
  const auto verified = openNativeGgufStrataProfile(manifest, pinned, source, payload.size());
  BOOST_REQUIRE_EQUAL(verified.files.size(), 1);
  BOOST_REQUIRE_EQUAL(verified.arguments.size(), 2);
  BOOST_CHECK_EQUAL(verified.arguments.front(), runner.string());
  BOOST_CHECK_EQUAL(verified.arguments.back(), "--serve");
  BOOST_CHECK(verified.files.front() == nativeGgufFileIdentity(runner));
  BOOST_CHECK_THROW(openNativeGgufStrataProfile(manifest, pinned, source, payload.size() - 1),
                    std::invalid_argument);

  profile["arguments"][1] = "--other";
  const auto updated = writeProfile();
  BOOST_CHECK_EXCEPTION(openNativeGgufStrataProfile(manifest, pinned, source, payload.size()),
                        std::invalid_argument, [](const auto& error) {
    return std::string_view(error.what()) == "DI_GGUF_STRATA_PROFILE_IDENTITY";
  });
  std::ofstream(runner, std::ios::binary) << std::string(payload.size(), 'x');
  BOOST_CHECK_EXCEPTION(openNativeGgufStrataProfile(manifest, updated, source, payload.size()),
                        std::invalid_argument, [](const auto& error) {
    return std::string_view(error.what()) == "DI_GGUF_STRATA_PROFILE_FILE_DIGEST";
  });
}

BOOST_AUTO_TEST_CASE(StrataResidentSlotReusesClearedChildAndEvictsBrokenOne)
{
  auto slot = std::make_shared<GgufResidentSlot>();
  GgufResidentIdentity identity;
  identity.backend = GGUF_STRATA_CUDA_BACKEND;
  identity.artifactProfileDigest = nativePlanningDigest("strata test");
  unsigned launches = 0;
  const auto create = [&] {
    ++launches;
    return std::make_unique<GgufStrataSession>(
      std::vector<std::string>{"/bin/sh", "-c", R"SH(
        printf 'READY 4 stop\n'
        while IFS= read -r line; do
          case "$line" in
            'GEN 1 1') printf 'T 3\nDONE 1 1 0.0 0.0 length 0 0 0\n';;
            'GEN 1 2') printf 'T 7\n';;
            'STOP') printf 'DONE 0 1 0.0 0.0 cancel 0 0 0\n';;
            *) exit 4;;
          esac
        done
      )SH"}, 4, 4, std::chrono::seconds(2));
  };
  BOOST_CHECK_THROW(slot->acquireStrata(identity, [] {
    return std::unique_ptr<GgufStrataSession>{};
  }), std::runtime_error);
  auto lease = slot->acquireStrata(identity, create);
  BOOST_CHECK_THROW(lease->backend(), std::runtime_error);
  BOOST_CHECK_THROW(slot->acquireStrata(identity, create), std::runtime_error);
  lease->strataBackend().start({1}, 1);
  BOOST_REQUIRE(lease->strataBackend().next() == 3);
  BOOST_CHECK(!lease->strataBackend().next());
  lease->releaseHealthy();
  BOOST_CHECK(!slot->observeIdleDeviceMemory());
  identity.warmDeviceMemoryMb = 1024;
  lease = slot->acquireStrata(identity, create);
  BOOST_CHECK(!slot->observeIdleDeviceMemory());
  lease->releaseHealthy();
  const auto observation = slot->observeIdleDeviceMemory();
  BOOST_REQUIRE(observation);
  BOOST_CHECK_EQUAL(observation->memoryMb, 0u);
  BOOST_CHECK_EQUAL(observation->warmDeviceMemoryMb, 1024u);
  lease = slot->acquireStrata(identity, create);
  BOOST_CHECK_EQUAL(launches, 2);
  lease->strataBackend().start({2}, 1);
  BOOST_CHECK_THROW(lease->releaseHealthy(), std::runtime_error);
  lease = slot->acquireStrata(identity, create);
  BOOST_CHECK_EQUAL(launches, 3);
  lease->releaseHealthy();
}

BOOST_AUTO_TEST_CASE(StrataSessionDrainsCanceledTokensBeforeReuse)
{
  GgufStrataSession session({"/bin/sh", "-c", R"SH(
    printf 'INFO expert_slots=3\nREADY 4 stop\n'
    IFS= read -r line && [ "$line" = 'GEN 2 1,3' ] || exit 2
    printf 'RESUME 0\nPP 1 2 0.0 0.0\nREUSED 0\nT 6\n'
    IFS= read -r line && [ "$line" = 'STOP' ] || exit 3
    printf 'T 5\nDONE 2 2 0.0 0.0 cancel 0 0 0\n'
    IFS= read -r line && [ "$line" = 'GEN 1 2,4' ] || exit 4
    printf 'T 3\nDONE 1 2 0.0 0.0 length 0 0 0\n'
    while IFS= read -r line; do :; done
  )SH"}, 4, 7, std::chrono::seconds(2));

  BOOST_CHECK_EXCEPTION(session.start({1, 7}, 1), std::invalid_argument,
                        [] (const auto& error) {
                          return std::string_view(error.what()) == "GGUF_STRATA_INPUT";
                        });
  BOOST_CHECK_EXCEPTION(session.start({1, 3}, 3), std::invalid_argument,
                        [] (const auto& error) {
                          return std::string_view(error.what()) == "GGUF_STRATA_CONTEXT";
                        });
  session.start({1, 3}, 2);
  const auto first = session.next();
  BOOST_REQUIRE(first);
  BOOST_CHECK_EQUAL(*first, 6);
  session.stopAndDrain();

  session.start({2, 4}, 1);
  const auto recovered = session.next();
  BOOST_REQUIRE(recovered);
  BOOST_CHECK_EQUAL(*recovered, 3);
  BOOST_CHECK(!session.next());
}

BOOST_AUTO_TEST_CASE(StrataSessionAllowsBoundedCleanupAfterWholeGeneration)
{
  const auto closeAfterDone = [](std::chrono::milliseconds timeout) {
    GgufStrataSession session({"/bin/sh", "-c", R"SH(
      printf 'READY 4 stop\n'
      IFS= read -r line && [ "$line" = 'GEN 1 2' ] || exit 2
      printf 'T 3\nDONE 1 1 0.0 0.0 length 0 0 0\n'
      if IFS= read -r line; then exit 3; fi
      exec /bin/sleep 2.5
    )SH"}, 4, 7, timeout);
    session.start({2}, 1);
    const auto token = session.next();
    BOOST_REQUIRE(token);
    BOOST_CHECK_EQUAL(*token, 3);
    BOOST_REQUIRE(!session.next());
    const auto clean = session.close();
    BOOST_CHECK(!session.isUsable());
    return clean;
  };
  BOOST_CHECK(closeAfterDone(std::chrono::seconds(5)));
  BOOST_CHECK(!closeAfterDone(std::chrono::seconds(1)));
}

BOOST_AUTO_TEST_CASE(StrataSessionPoisonsMismatchedTerminalCount)
{
  GgufStrataSession session({"/bin/sh", "-c", R"SH(
    printf 'READY 4 stop\n'
    IFS= read -r line && [ "$line" = 'GEN 2 2' ] || exit 2
    printf 'T 3\nDONE 2 1 0.0 0.0 length 0 0 0\n'
    while IFS= read -r line; do :; done
  )SH"}, 4, 7, std::chrono::seconds(2));

  session.start({2}, 2);
  BOOST_REQUIRE(session.next());
  BOOST_CHECK_THROW(session.next(), std::exception);
  BOOST_CHECK_THROW(session.start({2}, 2), std::exception);
}

BOOST_AUTO_TEST_CASE(StrataSessionStopsBeforeFirstTokenAndCompletesEos)
{
  GgufStrataSession session({"/bin/sh", "-c", R"SH(
    printf 'READY 6 stop\n'
    IFS= read -r line && [ "$line" = 'GEN 3 2' ] || exit 2
    IFS= read -r line && [ "$line" = 'STOP' ] || exit 3
    printf 'DONE 0 1 0.0 0.0 cancel 0 0 0\n'
    IFS= read -r line && [ "$line" = 'GEN 3 4' ] || exit 4
    printf 'T 7\nDONE 1 1 0.0 0.0 stop 0 0 0\n'
    while IFS= read -r line; do :; done
  )SH"}, 6, 8, std::chrono::seconds(2));

  session.start({2}, 3);
  unsigned checks = 0;
  BOOST_CHECK_EXCEPTION(session.next([&] {
    if (++checks == 4)
      throw std::runtime_error("request canceled");
  }), std::runtime_error, [](const auto& error) {
    return std::string_view(error.what()) == "request canceled";
  });
  BOOST_REQUIRE(session.isUsable());
  session.stopAndDrain();
  session.start({4}, 3);
  const auto eos = session.next();
  BOOST_REQUIRE(eos);
  BOOST_CHECK_EQUAL(*eos, 7);
  BOOST_CHECK(!session.next());
}

BOOST_AUTO_TEST_CASE(StrataSessionRejectsUnadvertisedStop)
{
  BOOST_CHECK_THROW(
    GgufStrataSession({"/bin/sh", "-c", "printf 'READY 4 hold\\n'"}, 4, 7,
                    std::chrono::seconds(2)),
    std::exception);
}

BOOST_AUTO_TEST_CASE(StrataSessionTimeoutDespiteContinuousMetadata)
{
  GgufStrataSession session({"/bin/sh", "-c", R"SH(
    printf 'READY 4 stop\n'
    IFS= read -r line && [ "$line" = 'GEN 1 2' ] || exit 2
    while :; do printf 'INFO progress\n'; done
  )SH"}, 4, 7, std::chrono::milliseconds(200));

  session.start({2}, 1);
  BOOST_CHECK_EXCEPTION(session.next(), std::runtime_error, [] (const auto& error) {
    return std::string_view(error.what()) == "GGUF_STRATA_TIMEOUT";
  });
  BOOST_CHECK(!session.isUsable());
}

std::filesystem::path
writeStrataStageToy(const TempDirectory& directory, const std::string& name)
{
  const auto runner = directory.path(name);
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << R"PY(#!/usr/bin/env python3
import struct, sys
begin, end, total, prefill_width, verify_width, vocab, max_chunk = map(
    int, sys.argv[1:8])
out = sys.stdout.buffer
out.write(('NDNSF-STRATA-STAGE 1 {} {} {} {} {} {}\n'.format(
    begin, end, prefill_width, verify_width, vocab, max_chunk)).encode('ascii'))
out.flush()
incoming = sys.stdin.buffer
while True:
    line = incoming.readline()
    if not line:
        break
    fields = line.decode('ascii').strip().split(' ')
    if fields[0] == 'RESET':
        out.write(struct.pack('<I', 0))
        out.flush()
        continue
    prefill = fields[0] == 'PREFILL'
    count = int(fields[1])
    tokens = [int(value) for value in fields[2:]]
    assert count == len(tokens)
    assert 1 <= count <= max_chunk
    if not prefill:
        assert count == 1
    width = prefill_width if prefill else verify_width
    if begin != 0:
        expected = struct.pack(
            '<%df' % (count * width),
            *[float(token) for token in tokens for _ in range(width)])
        assert incoming.read(len(expected)) == expected
    if end == total:
        reply = 0 if prefill else vocab
    else:
        reply = count * width
    out.write(struct.pack('<I', reply))
    if reply:
        out.write(struct.pack('<%df' % reply,
                              *[float(value) for value in range(reply)]))
    out.flush()
)PY";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  return runner;
}

BOOST_AUTO_TEST_CASE(StrataChildKeepsOnlyDriverAllocationAndDeploymentBindings)
{
  const auto environment = strataChildEnvironment();
  const auto contains = [&] (const std::string& field) {
    return std::find(environment.begin(), environment.end(), field) != environment.end();
  };
  BOOST_CHECK(contains("STRATA_NO_ARENA_THP=1"));
  BOOST_CHECK(contains("STRATA_PREFILL_CPU_SHARE=0"));
  std::size_t expected = 2;
  for (const auto* name : {"LD_LIBRARY_PATH", "CUDA_VISIBLE_DEVICES", "CUDA_DEVICE_ORDER",
                           "CUDA_MPS_PIPE_DIRECTORY", "CUDA_MPS_ACTIVE_THREAD_PERCENTAGE",
                           "CUDA_MPS_PINNED_DEVICE_MEM_LIMIT", "NDNSF_DEPLOYMENT_ACTOR_ID",
                           "NDNSF_DEPLOYMENT_BOOT_ID", "NDNSF_DEPLOYMENT_CONFIG_SHA256"}) {
    if (const auto* value = std::getenv(name)) {
      BOOST_CHECK(contains(std::string(name) + "=" + value));
      ++expected;
    }
  }
  BOOST_CHECK_EQUAL(environment.size(), expected);
}

BOOST_AUTO_TEST_CASE(StrataStageDistinguishesEarlyExitFromTimeout)
{
  GgufStrataStageProtocol protocol;
  protocol.contextTokens = 4;
  protocol.timeoutMs = 2000;
  protocol.layers = {0, 1};
  protocol.totalLayers = 2;
  protocol.vocabularySize = 7;
  protocol.prefillWidth = 3;
  protocol.verifyWidth = 2;
  protocol.maxPrefillChunk = 2;
  BOOST_CHECK_EXCEPTION(GgufServeBackend({"/bin/false"}, protocol),
                        std::runtime_error, [] (const auto& error) {
    return std::string_view(error.what()) == "GGUF_STRATA_STAGE_EOF";
  });
}

BOOST_AUTO_TEST_CASE(StrataStageProtocolCarriesPrefillStepResetAndBoundaries)
{
  TempDirectory directory;
  const auto runner = writeStrataStageToy(directory, "strata-stage.py");
  const auto argv = [&] (std::uint32_t begin, std::uint32_t end,
                         std::uint32_t total, std::uint32_t prefillWidth,
                         std::uint32_t verifyWidth, std::uint32_t vocabulary,
                         std::uint32_t maxChunk) {
    return std::vector<std::string>{
      runner.string(), std::to_string(begin), std::to_string(end),
      std::to_string(total), std::to_string(prefillWidth),
      std::to_string(verifyWidth), std::to_string(vocabulary),
      std::to_string(maxChunk)};
  };

  GgufStrataStageProtocol leading;
  leading.contextTokens = 6;
  leading.timeoutMs = 2000;
  leading.layers = {0, 1};
  leading.totalLayers = 2;
  leading.vocabularySize = 7;
  leading.prefillWidth = 3;
  leading.verifyWidth = 2;
  leading.maxPrefillChunk = 2;
  GgufServeBackend front(argv(0, 1, 2, 3, 2, 7, 2), leading);
  BOOST_CHECK(front.isStrataStage());
  BOOST_CHECK(front.isLeadingStage());
  BOOST_CHECK(!front.isFinalStage());
  BOOST_CHECK(front.isRunning());
  front.clear();
  const auto first = front.advanceStrataStage({1, 2}, true);
  BOOST_REQUIRE_EQUAL(first.size(), 6u);
  BOOST_CHECK_EQUAL(first.front(), 0.0F);
  BOOST_CHECK_EQUAL(first.back(), 5.0F);
  const auto step = front.advanceStrataStage({3}, false);
  BOOST_REQUIRE_EQUAL(step.size(), 2u);
  BOOST_CHECK_EQUAL(step.front(), 0.0F);
  BOOST_CHECK_EQUAL(step.back(), 1.0F);
  front.clear();
  BOOST_CHECK_EQUAL(front.advanceStrataStage({1}, true).size(), 3u);
  BOOST_CHECK_THROW(front.logits({1}), std::invalid_argument);

  auto middleProtocol = leading;
  middleProtocol.layers = {1, 2};
  middleProtocol.totalLayers = 3;
  GgufServeBackend middle(argv(1, 2, 3, 3, 2, 7, 2), middleProtocol);
  BOOST_CHECK(!middle.isLeadingStage());
  BOOST_CHECK(!middle.isFinalStage());
  middle.clear();
  const std::vector<float> residual{1, 1, 1, 2, 2, 2};
  const auto middleReply = middle.advanceStrataStage({1, 2}, true, residual);
  BOOST_REQUIRE_EQUAL(middleReply.size(), 6u);
  BOOST_CHECK_EQUAL(middleReply.back(), 5.0F);
  middle.clear();
  std::vector<std::uint8_t> wire(residual.size() * sizeof(float));
  std::memcpy(wire.data(), residual.data(), wire.size());
  const auto wireReply = middle.advanceStrataStageFromResidualWire(
    {1, 2}, true, {wire.data(), wire.size()});
  BOOST_CHECK(wireReply == middleReply);

  auto finalProtocol = leading;
  finalProtocol.layers = {2, 3};
  finalProtocol.totalLayers = 3;
  GgufServeBackend last(argv(2, 3, 3, 3, 2, 7, 2), finalProtocol);
  BOOST_CHECK(!last.isLeadingStage());
  BOOST_CHECK(last.isFinalStage());
  last.clear();
  BOOST_CHECK(last.advanceStrataStage({1, 2}, true, residual).empty());
  const std::vector<float> stepResidual(2, 4);
  const auto logits = last.advanceStrataStage({4}, false, stepResidual);
  BOOST_REQUIRE_EQUAL(logits.size(), 7u);
  BOOST_CHECK_EQUAL(logits.front(), 0.0F);
  BOOST_CHECK_EQUAL(logits.back(), 6.0F);
}

BOOST_AUTO_TEST_CASE(StrataStageProtocolUsesDerivedGeometryAndRejectsMismatch)
{
  TempDirectory directory;
  const auto runner = writeStrataStageToy(directory, "strata-stage-derived.py");
  GgufStrataStageProtocol protocol;
  protocol.contextTokens = 16;
  protocol.timeoutMs = 2000;
  protocol.layers = {0, 2};
  protocol.totalLayers = 4;
  protocol.vocabularySize = 7;
  // A non-default decoder width of 2 gives 4*2 prefill and 4*2+2+4 verify.
  protocol.prefillWidth = 8;
  protocol.verifyWidth = 14;
  protocol.maxPrefillChunk = 2;
  GgufServeBackend front({runner.string(), "0", "2", "4", "8", "14", "7", "2"}, protocol);
  front.clear();
  const auto prefill = front.advanceStrataStage({1, 2}, true);
  BOOST_REQUIRE_EQUAL(prefill.size(), 2 * protocol.prefillWidth);
  BOOST_CHECK_EQUAL(prefill.front(), 0.0F);
  BOOST_CHECK_EQUAL(prefill.back(), 15.0F);
  const auto step = front.advanceStrataStage({3}, false);
  BOOST_REQUIRE_EQUAL(step.size(), protocol.verifyWidth);
  BOOST_CHECK_EQUAL(step.back(), 13.0F);

  auto finalProtocol = protocol;
  finalProtocol.layers = {2, 4};
  GgufServeBackend back({runner.string(), "2", "4", "4", "8", "14", "7", "2"}, finalProtocol);
  back.clear();
  std::vector<float> prefillResidual;
  for (const auto token : {1.0F, 2.0F})
    prefillResidual.insert(prefillResidual.end(), protocol.prefillWidth, token);
  BOOST_CHECK(back.advanceStrataStage({1, 2}, true, prefillResidual).empty());
  const std::vector<float> stepResidual(protocol.verifyWidth, 3.0F);
  const auto logits = back.advanceStrataStage({3}, false, stepResidual);
  BOOST_REQUIRE_EQUAL(logits.size(), protocol.vocabularySize);
  BOOST_CHECK_EQUAL(logits.front(), 0.0F);
  BOOST_CHECK_EQUAL(logits.back(), 6.0F);

  BOOST_CHECK_EXCEPTION(
    GgufServeBackend({runner.string(), "0", "2", "4", "8", "13", "7", "2"}, protocol),
    std::runtime_error, [] (const auto& error) {
      return std::string_view(error.what()) == "GGUF_STRATA_STAGE_READY";
    });
}

BOOST_AUTO_TEST_CASE(StrataStageProtocolRejectsLocalInputsAndPoisonsBadReply)
{
  TempDirectory directory;
  const auto runner = writeStrataStageToy(directory, "strata-stage-bounds.py");
  GgufStrataStageProtocol protocol;
  protocol.contextTokens = 4;
  protocol.timeoutMs = 2000;
  protocol.layers = {0, 1};
  protocol.totalLayers = 2;
  protocol.vocabularySize = 7;
  protocol.prefillWidth = 3;
  protocol.verifyWidth = 2;
  protocol.maxPrefillChunk = 2;
  const auto argv = [&] {
    return std::vector<std::string>{runner.string(), "0", "1", "2", "3",
                                    "2", "7", "2"};
  };
  GgufServeBackend backend(argv(), protocol);
  BOOST_CHECK_THROW(backend.advanceStrataStage({}, true), std::invalid_argument);
  BOOST_CHECK_THROW(backend.advanceStrataStage({1, 2, 3}, true),
                    std::invalid_argument);
  BOOST_CHECK_THROW(backend.advanceStrataStage({7}, false), std::invalid_argument);
  BOOST_CHECK_THROW(backend.advanceStrataStage({1}, false, {1.0F}),
                    std::invalid_argument);
  BOOST_CHECK_EQUAL(backend.advanceStrataStage({1, 2}, true).size(), 6u);
  BOOST_CHECK_EQUAL(backend.advanceStrataStage({3, 4}, true).size(), 6u);
  BOOST_CHECK_THROW(backend.advanceStrataStage({5}, true), std::invalid_argument);
  backend.clear();
  BOOST_CHECK_EQUAL(backend.advanceStrataStage({1}, true).size(), 3u);

  const auto brokenRunner = directory.path("strata-stage-bad-reply.py");
  {
    std::ofstream script(brokenRunner);
    BOOST_REQUIRE(script);
    script << R"PY(#!/usr/bin/env python3
import struct, sys
sys.stdout.buffer.write(b'NDNSF-STRATA-STAGE 1 0 1 3 2 7 2\n')
sys.stdout.buffer.flush()
sys.stdin.buffer.readline()
sys.stdout.buffer.write(struct.pack('<If', 1, 1.0))
sys.stdout.buffer.flush()
)PY";
  }
  std::filesystem::permissions(brokenRunner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  GgufServeBackend broken(
    {brokenRunner.string(), "0", "1", "2", "3", "2", "7", "2"}, protocol);
  BOOST_CHECK_EXCEPTION(broken.advanceStrataStage({1}, true),
                        std::runtime_error, [] (const auto& error) {
    return std::string_view(error.what()) == "GGUF_STRATA_STAGE_REPLY";
  });
  BOOST_CHECK_EXCEPTION(broken.advanceStrataStage({1}, true),
                        std::runtime_error, [] (const auto& error) {
    return std::string_view(error.what()) == "GGUF_SERVE_POISONED";
  });
  BOOST_CHECK_THROW(broken.clear(), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(StrataStageProtocolChecksReadinessAndAbsoluteArgv)
{
  TempDirectory directory;
  const auto runner = directory.path("strata-stage-mismatch.py");
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << R"PY(#!/usr/bin/env python3
import sys
sys.stdout.buffer.write(b'NDNSF-STRATA-STAGE 1 0 1 3 2 8 2\n')
sys.stdout.buffer.flush()
sys.stdin.buffer.read()
)PY";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  GgufStrataStageProtocol protocol;
  protocol.contextTokens = 4;
  protocol.timeoutMs = 2000;
  protocol.layers = {0, 1};
  protocol.totalLayers = 2;
  protocol.vocabularySize = 7;
  protocol.prefillWidth = 3;
  protocol.verifyWidth = 2;
  protocol.maxPrefillChunk = 2;
  const auto argv = std::vector<std::string>{
    runner.string(), "0", "1", "2", "3", "2", "7", "2"};
  BOOST_CHECK_EXCEPTION(
    GgufServeBackend(argv, protocol), std::runtime_error,
    [] (const auto& error) {
      return std::string_view(error.what()) == "GGUF_STRATA_STAGE_READY";
    });
  BOOST_CHECK_THROW(
    GgufServeBackend({"relative-stage", "0", "1", "2", "3", "2", "7", "2"},
                     protocol),
    std::invalid_argument);
  BOOST_CHECK_THROW(
    GgufServeBackend({directory.path("missing-stage").string(), "0", "1",
                      "2", "3", "2", "7", "2"}, protocol),
    std::invalid_argument);
  auto invalid = protocol;
  invalid.maxPrefillChunk = invalid.contextTokens + 1;
  BOOST_CHECK_THROW(GgufServeBackend(argv, invalid), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(StrataStageProtocolTimesOutAndPoisons)
{
  TempDirectory directory;
  const auto runner = directory.path("strata-stage-slow.py");
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << R"PY(#!/usr/bin/env python3
import sys, time
sys.stdout.buffer.write(b'NDNSF-STRATA-STAGE 1 0 1 3 2 7 2\n')
sys.stdout.buffer.flush()
sys.stdin.buffer.readline()
time.sleep(1.0)
)PY";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  GgufStrataStageProtocol protocol;
  protocol.contextTokens = 4;
  protocol.timeoutMs = 100;
  protocol.layers = {0, 1};
  protocol.totalLayers = 2;
  protocol.vocabularySize = 7;
  protocol.prefillWidth = 3;
  protocol.verifyWidth = 2;
  protocol.maxPrefillChunk = 2;
  GgufServeBackend backend(
    {runner.string(), "0", "1", "2", "3", "2", "7", "2"}, protocol);
  BOOST_CHECK_EXCEPTION(backend.advanceStrataStage({1}, true),
                        std::runtime_error, [] (const auto& error) {
    return std::string_view(error.what()) == "GGUF_STRATA_STAGE_TIMEOUT";
  });
  BOOST_CHECK_EXCEPTION(backend.advanceStrataStage({1}, true),
                        std::runtime_error, [] (const auto& error) {
    return std::string_view(error.what()) == "GGUF_SERVE_POISONED";
  });
  backend.cancel();
  BOOST_CHECK(!backend.isRunning());
}

BOOST_AUTO_TEST_CASE(HalfResponseServeBackendIsPoisoned)
{
  TempDirectory directory;
  const auto runner = directory.path("half-server.py");
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << "#!/usr/bin/env python3\n"
              "import sys, time\n"
              "sys.stdout.buffer.write(b'\\x02\\x00')\n"
              "sys.stdout.buffer.flush()\n"
              "time.sleep(0.3)\n"
              "sys.exit(0)\n";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  const auto model = directory.path("fake.gguf");
  writeFile(model, makeShard({kGate}));
  GgufServeBackend backend(runner.string(), model.string(), 1, 0, 4);
  try {
    backend.logits({1, 2});
    BOOST_ERROR("half response did not fail");
  } catch (const std::runtime_error& error) {
    BOOST_CHECK_EQUAL(std::string(error.what()), "GGUF_SERVE_COUNT");
  }
  try {
    backend.logits({3, 4});
    BOOST_ERROR("poisoned backend did not fail");
  } catch (const std::runtime_error& error) {
    BOOST_CHECK_EQUAL(std::string(error.what()), "GGUF_SERVE_POISONED");
  }
}

BOOST_AUTO_TEST_CASE(ServeBackendTimesOutAndPoisons)
{
  TempDirectory directory;
  const auto runner = directory.path("slow-server.py");
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << "#!/usr/bin/env python3\n"
              "import time\n"
              "time.sleep(1.0)\n";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  const auto model = directory.path("fake.gguf");
  writeFile(model, makeShard({kGate}));
  GgufServeBackend backend(runner.string(), model.string(), 1, 0, 4, 100);
  try {
    backend.logits({1});
    BOOST_ERROR("timeout was not reported");
  } catch (const std::runtime_error& error) {
    BOOST_CHECK_EQUAL(std::string(error.what()), "GGUF_SERVE_TIMEOUT");
  }
  BOOST_CHECK_THROW(backend.logits({2}), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(ConcurrentExpertAcquiresCoalesceToOneRead)
{
  TempDirectory directory;
  const auto path = directory.path("concurrent.gguf");
  writeFile(path, makeShard({{"blk.0.ffn_gate_exps.weight", {256, 2, 4},
                             static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 0}},
                            false, 3, 1024));
  const auto index = nativeReadGgufShardIndex(path);
  GgufExpertCache cache(path, index, 4096);
  std::vector<GgufExpertCache::Lease> leases(8);
  std::vector<std::thread> threads;
  for (std::size_t index = 0; index < leases.size(); ++index)
    threads.emplace_back([&, index] {
      leases[index] = cache.acquire("blk.0.ffn_gate_exps.weight", 0);
    });
  for (auto& thread : threads) thread.join();
  for (const auto& lease : leases) {
    BOOST_REQUIRE(lease != nullptr);
    BOOST_CHECK_EQUAL(lease->size(), 132u);
  }
  const auto stats = cache.stats();
  BOOST_CHECK_EQUAL(stats.misses, 1u);
  BOOST_CHECK_EQUAL(stats.hits, static_cast<std::uint64_t>(leases.size() - 1));
}

BOOST_AUTO_TEST_CASE(ExpertSupplyServesNvmeHostAndDeviceTiers)
{
  struct FakeDevice final : GgufExpertDevice
  {
    std::size_t uploads = 0;
    GgufExpertBytes upload(const std::vector<std::uint8_t>& bytes) override
    {
      ++uploads;
      return std::make_shared<const std::vector<std::uint8_t>>(bytes);
    }
  };
  TempDirectory directory;
  const auto path = directory.path("supply.gguf");
  writeFile(path, makeShard({{"blk.0.ffn_gate_exps.weight", {256, 2, 4},
                             static_cast<std::uint32_t>(GgufTensorType::IQ2_XXS), 0}},
                            false, 3, 1024));
  const auto index = nativeReadGgufShardIndex(path);
  {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    BOOST_REQUIRE(file);
    for (std::uint64_t expert = 0; expert < 4; ++expert) {
      file.seekp(static_cast<std::streamoff>(index.dataOffset + expert * 132));
      const auto fill = static_cast<char>('A' + expert);
      file.write(&fill, 1);
    }
  }
  GgufExpertCache cache(path, index, 4096);
  auto device = std::make_shared<FakeDevice>();
  GgufExpertSupply supply(path, index, cache, device);
  const auto nvme = supply.acquire("blk.0.ffn_gate_exps.weight", 1,
                                   GgufExpertTier::NVME);
  const auto host = supply.acquire("blk.0.ffn_gate_exps.weight", 1,
                                   GgufExpertTier::HOST);
  const auto deviceBytes = supply.acquire("blk.0.ffn_gate_exps.weight", 1,
                                          GgufExpertTier::DEVICE);
  BOOST_REQUIRE(nvme && host && deviceBytes);
  BOOST_CHECK_EQUAL((*nvme)[0], 'B');
  BOOST_CHECK_EQUAL_COLLECTIONS(nvme->begin(), nvme->end(),
                                host->begin(), host->end());
  BOOST_CHECK_EQUAL_COLLECTIONS(nvme->begin(), nvme->end(),
                                deviceBytes->begin(), deviceBytes->end());
  BOOST_CHECK_EQUAL(device->uploads, 1u);
}

BOOST_AUTO_TEST_CASE(ServeBackendCancelUnblocksARequest)
{
  TempDirectory directory;
  const auto runner = directory.path("sleep-server.py");
  {
    std::ofstream script(runner);
    BOOST_REQUIRE(script);
    script << "#!/usr/bin/env python3\n"
              "import time\n"
              "time.sleep(5.0)\n";
  }
  std::filesystem::permissions(runner, std::filesystem::perms::owner_exec |
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::add);
  const auto model = directory.path("fake.gguf");
  writeFile(model, makeShard({kGate}));
  GgufServeBackend backend(runner.string(), model.string(), 1, 0, 4, 0);
  std::exception_ptr failure;
  std::thread request([&] {
    try {
      backend.logits({1});
    } catch (...) {
      failure = std::current_exception();
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  backend.cancel();
  request.join();
  BOOST_CHECK(failure != nullptr);
  BOOST_CHECK_THROW(backend.logits({2}), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(MaterialIndexFileReopensAndRejectsTampering)
{
  TempDirectory directory;
  const auto shardPath = directory.path("model-00001-of-00006.gguf");
  writeFile(shardPath, makeShard({kGate, kEngram}));
  const auto indexPath = directory.path("material-index.json");
  const auto json = nativeGgufMaterialIndexJson({shardPath});
  std::ofstream(indexPath, std::ios::binary) << json;

  const auto reopened = nativeReadGgufMaterialIndexFile(indexPath);
  BOOST_REQUIRE_EQUAL(reopened.size(), 1u);
  BOOST_CHECK_EQUAL(reopened[0].tensors.size(), 2u);

  auto tampered = json;
  const auto bytePosition = tampered.find("\"bytes\":132");
  BOOST_REQUIRE(bytePosition != std::string::npos);
  tampered.replace(bytePosition, std::string("\"bytes\":132").size(), "\"bytes\":131");
  std::ofstream(indexPath, std::ios::binary | std::ios::trunc) << tampered;
  BOOST_CHECK_THROW(nativeReadGgufMaterialIndexFile(indexPath), std::runtime_error);

  // Restore a valid index, then change the shard bytes; its digest must fail.
  std::ofstream(indexPath, std::ios::binary | std::ios::trunc) << json;
  std::ofstream(shardPath, std::ios::binary | std::ios::app) << "x";
  BOOST_CHECK_THROW(nativeReadGgufMaterialIndexFile(indexPath), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(PinnedMaterialRejectsChangedBlocksWhenTheTensorIsRead)
{
  constexpr std::uint64_t blockBytes = 1 << 20;
  TempDirectory directory;
  const auto path = directory.path("weights.gguf");
  const auto manifest = directory.path("index.json");
  writeFile(path, makeShard({{"routed.weight", {blockBytes}, 0, 0}},
                            false, 3, 4 * blockBytes));
  const auto canonical = nativeGgufMaterialIndexJson({path});
  const auto pinned = ndnsf::di::nativePlanningDigest(canonical);
  std::ofstream(manifest) << canonical;

  auto legacy = ndnsf::di::nativeParseJson(canonical);
  legacy["schema"] = "ndnsf-di-gguf-material-index-v1";
  legacy.erase("blockBytes");
  legacy.at("shards").at(0).erase("blockDigests");
  const auto legacyText = ndnsf::di::nativeCanonicalJson(legacy);
  const auto legacyPath = directory.path("legacy.json");
  std::ofstream(legacyPath) << legacyText;
  BOOST_CHECK(nativeReadGgufMaterialIndexFile(legacyPath).front().blockDigests.empty());
  BOOST_CHECK_THROW(nativeOpenPinnedGgufMaterialIndexFile(
    legacyPath, ndnsf::di::nativePlanningDigest(legacyText)), std::runtime_error);

  const auto checked = nativeOpenPinnedGgufMaterialIndexFile(manifest, pinned);
  BOOST_REQUIRE_EQUAL(checked.size(), 1u);
  const auto& index = checked.front();
  BOOST_REQUIRE_GE(index.blockDigests.size(), 3u);
  const auto atBoundary = blockBytes - index.tensors.front().absoluteOffset - 1;
  const auto expected = nativeReadGgufTensorRange(path, nativeReadGgufShardIndex(path),
                                                "routed.weight", atBoundary, 2);
  const auto actual = nativeReadGgufTensorRange(path, index, "routed.weight", atBoundary, 2);
  BOOST_CHECK_EQUAL_COLLECTIONS(actual.begin(), actual.end(), expected.begin(), expected.end());

  std::fstream shard(path, std::ios::binary | std::ios::in | std::ios::out);
  shard.seekg(blockBytes);
  char byte = 0;
  shard.get(byte);
  shard.seekp(blockBytes);
  shard.put(byte ^ 1);
  shard.close();

  const auto reopened = nativeOpenPinnedGgufMaterialIndexFile(manifest, pinned);
  BOOST_REQUIRE_EQUAL(reopened.size(), 1u);
  BOOST_CHECK_EQUAL(nativeReadGgufTensorRange(path, reopened.front(),
                                             "routed.weight", atBoundary, 1).front(),
                    expected.front());
  BOOST_CHECK_EXCEPTION(nativeReadGgufTensorRange(path, reopened.front(),
                                                 "routed.weight", atBoundary, 2),
    std::runtime_error, [](const std::runtime_error& error) {
      return std::string(error.what()).rfind("GGUF_BLOCK_DIGEST_MISMATCH", 0) == 0;
    });
  BOOST_CHECK_THROW(nativeReadGgufMaterialIndexFile(manifest), std::runtime_error);

  auto modified = ndnsf::di::nativeParseJson(canonical);
  modified.at("shards").at(0).at("path") = "/missing/weights.gguf";
  std::ofstream(manifest) << ndnsf::di::nativeCanonicalJson(modified);
  BOOST_CHECK_EXCEPTION(nativeOpenPinnedGgufMaterialIndexFile(manifest, pinned),
    std::runtime_error, [](const std::runtime_error& error) {
      return std::string(error.what()).rfind("GGUF_INDEX_DIGEST_MISMATCH", 0) == 0;
    });
}

BOOST_AUTO_TEST_CASE(EngramIndexBindsMetadataAndResumesWithTheSameRows)
{
  TempDirectory directory;
  const auto shard = directory.path("metadata.gguf");
  const auto manifest = directory.path("index.json");
  Bytes header;
  header.raw("GGUF");
  header.u32(3);
  header.u64(0);
  header.u64(10);
  const auto scalar = [&](const std::string& key, std::uint32_t number) {
    header.string(key);
    header.scalar(4, number);
  };
  const auto array = [&](const std::string& key, std::uint32_t type,
                         std::initializer_list<std::uint64_t> values) {
    header.string(key);
    header.u32(9);
    header.u32(type);
    header.u64(values.size());
    for (const auto value : values) {
      if (type == 10)
        header.u64(value);
      else
        header.u32(static_cast<std::uint32_t>(value));
    }
  };
  scalar("deepseek41.block_count", 4);
  scalar("deepseek41.ple.ngram_size", 4);
  scalar("deepseek41.ple.heads_per_ngram", 1);
  scalar("deepseek41.embedding_length_per_layer_input", 32);
  scalar("deepseek41.engram.pad_token_id", 1);
  array("deepseek41.ple.layers", 4, {1, 3});
  array("deepseek41.ple.layer_multipliers", 10, {3, 5, 7, 11, 0x8000000000000017ULL, 17, 19, 23});
  array("deepseek41.ple.head_offsets", 10, {0, 11, 24, 41, 52, 65});
  array("deepseek41.ple.head_vocab_sizes", 10, {11, 13, 17, 11, 13, 17});
  array(GGUF_ENGRAM_TOKEN_MAP, 5, {0, 2, 7, 0xffffffff, 4});
  const auto lastMapValue = header.value.size() - 4;
  while (header.value.size() % 32 != 0)
    header.value.push_back(0);
  writeFile(shard, header.value);
  const auto json = nativeGgufMaterialIndexJson({shard});
  std::ofstream(manifest) << json;
  const auto pinned = nativeOpenPinnedGgufMaterialIndexFile(manifest, nativePlanningDigest(json));
  const auto index = nativeReadGgufEngramIndex(pinned.front());
  BOOST_CHECK_EQUAL(index.rowWidth(), 32u);
  BOOST_CHECK_EQUAL(index.requiredTableRows(), 82u);
  const std::vector<std::uint32_t> tokens = {2, 3, 4, 0};
  const std::vector<std::uint32_t> first = {9, 15, 31, 1, 13, 27, 6, 19, 37, 9, 11, 36};
  const std::vector<std::uint32_t> second = {48, 56, 77, 42, 55, 69, 46, 62, 81, 43, 59, 73};
  BOOST_CHECK(index.rowIds(1, tokens) == first);
  BOOST_CHECK(index.rowIds(3, tokens) == second);
  const std::vector<std::uint32_t> resumed(second.end() - 3, second.end());
  BOOST_CHECK(index.rowIds(3, {0}, {2, 3, 4}) == resumed);

  const auto errorIs = [](const std::string& code) {
    return [code](const std::runtime_error& error) {
      return std::string(error.what()).rfind(code, 0) == 0;
    };
  };
  BOOST_CHECK_EXCEPTION(index.rowIds(0, {2}), std::runtime_error, errorIs("GGUF_ENGRAM_LAYER"));
  BOOST_CHECK_EXCEPTION(index.rowIds(1, {9}), std::runtime_error,
    errorIs("GGUF_ENGRAM_TOKEN_RANGE"));
  BOOST_CHECK_EXCEPTION(index.rowIds(1, {2}, tokens), std::runtime_error,
    errorIs("GGUF_ENGRAM_HISTORY"));

  header.value[lastMapValue] ^= 1;
  writeFile(shard, header.value);
  BOOST_CHECK_EXCEPTION(nativeReadGgufEngramIndex(pinned.front()), std::runtime_error,
    errorIs("GGUF_BLOCK_DIGEST_MISMATCH"));
}

BOOST_AUTO_TEST_CASE(EngramRowsDecodeInRequestOrderAcrossAuthenticatedBlocks)
{
  constexpr std::size_t blockBytes = 1 << 20;
  constexpr std::size_t rowWidth = 64;
  constexpr std::size_t outputBudget = 3 * rowWidth * sizeof(float);
  TempDirectory directory;
  const auto shard = directory.path("engram.gguf");
  const auto manifest = directory.path("index.json");
  TensorSpec table{GGUF_ENGRAM_TABLE, {rowWidth, 2},
                   static_cast<std::uint32_t>(GgufTensorType::IQ4_NL), 0};
  const auto dataStart = makeShard({table}, false, 3, 0).size();
  table.offset = blockBytes - dataStart - 32;
  auto fixture = makeShard({table}, false, 3, blockBytes + 128);
  const auto firstRow = dataStart + table.offset;
  const auto block = [&](std::size_t offset, std::uint16_t scale, std::uint8_t packed) {
    fixture[offset] = static_cast<std::uint8_t>(scale);
    fixture[offset + 1] = static_cast<std::uint8_t>(scale >> 8);
    std::fill_n(fixture.begin() + offset + 2, 16, packed);
  };
  block(firstRow, 0x3c00, 0xf0);
  block(firstRow + 18, 0x3800, 0x89);
  block(firstRow + 36, 0xc000, 0x80);
  block(firstRow + 54, 0x0001, 0x1f);
  writeFile(shard, fixture);
  const auto seal = [&] {
    const auto json = nativeGgufMaterialIndexJson({shard});
    std::ofstream(manifest) << json;
    return nativeOpenPinnedGgufMaterialIndexFile(manifest, nativePlanningDigest(json)).front();
  };
  const auto verified = seal();
  const auto gathered = nativeReadGgufEngramRows(verified, {1, 0, 1}, outputBudget);
  std::vector<float> expected;
  for (const auto value : {254.f, -2.f, 113.f / (1 << 24), -104.f / (1 << 24),
                           -127.f, 113.f, 6.5f, 0.5f,
                           254.f, -2.f, 113.f / (1 << 24), -104.f / (1 << 24)})
    expected.insert(expected.end(), 16, value);
  BOOST_REQUIRE_EQUAL_COLLECTIONS(gathered.begin(), gathered.end(), expected.begin(), expected.end());

  const auto errorIs = [](const std::string& code) {
    return [code](const std::runtime_error& error) {
      return std::string(error.what()).rfind(code, 0) == 0;
    };
  };
  BOOST_CHECK_EXCEPTION(nativeReadGgufEngramRows(nativeReadGgufShardIndex(shard), {0}, outputBudget),
    std::runtime_error, errorIs("GGUF_ENGRAM_UNVERIFIED_SHARD"));
  BOOST_CHECK_EXCEPTION(nativeReadGgufEngramRows(verified, {2}, outputBudget),
    std::runtime_error, errorIs("GGUF_ENGRAM_ROW_RANGE"));
  BOOST_CHECK_EXCEPTION(nativeReadGgufEngramRows(verified, {0, 1, 0}, outputBudget - 1),
    std::runtime_error, errorIs("GGUF_ENGRAM_OUTPUT_BUDGET"));
  int checks = 0;
  BOOST_CHECK_EXCEPTION(nativeReadGgufEngramRows(verified, {0, 1}, outputBudget, [&] {
    if (++checks == 3) throw std::runtime_error("fixture cancelled");
  }), std::runtime_error, errorIs("fixture cancelled"));

  fixture[blockBytes] ^= 1;
  writeFile(shard, fixture);
  BOOST_CHECK_EXCEPTION(nativeReadGgufEngramRows(verified, {0}, outputBudget),
    std::runtime_error, errorIs("GGUF_BLOCK_DIGEST_MISMATCH"));
  fixture[blockBytes] ^= 1;
  block(firstRow + 18, 0x7c00, 0x89);
  writeFile(shard, fixture);
  BOOST_CHECK_EXCEPTION(nativeReadGgufEngramRows(seal(), {0}, outputBudget),
    std::runtime_error, errorIs("GGUF_ENGRAM_SCALE"));
}

BOOST_AUTO_TEST_CASE(TensorBytesRejectsNonBlockShapes)
{
  BOOST_CHECK_THROW(nativeGgufTensorBytes(GgufTensorType::IQ2_XXS, {128}),
                    std::runtime_error);
  BOOST_CHECK_THROW(nativeGgufTensorBytes(GgufTensorType::IQ4_NL, {31}),
                    std::runtime_error);
  BOOST_CHECK_EQUAL(nativeGgufTensorBytes(GgufTensorType::F32, {2, 3}), 24u);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace
} // namespace ndnsf::di::deepseek
