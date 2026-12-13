/* -*- Mode: C++; c-file-style: "gnu"; indent-tabs-mode:nil -*- */

#include "tests/fixtures/native-worker-location.hpp"
#include "tests/boost-test.hpp"
#include "tests/fixtures/test-resource-paths.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/Provider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Runtime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/RuntimeTestAccess.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionEvidence.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactPolicyAuthority.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalOnnxAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedArtifactStore.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxAssemblyWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderArtifactCache.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedProvider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProtectedRuntime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-capability.hpp"
#include "ndnsf-integration-fixture.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/NDNSFMessages.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"

#include <boost/test/unit_test.hpp>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/util/segmenter.hpp>
#include <ndn-cxx/util/sha256.hpp>
#include <ndn-cxx/util/scope.hpp>
#include <ndn-cxx/util/io.hpp>

#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <algorithm>
#include <exception>
#include <future>
#include <iterator>
#include <mutex>
#include <atomic>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <utility>
#include <vector>

using namespace ndnsf::di;
using namespace ndn_service_framework;

namespace {

class ScopedEnvironmentVariable
{
public:
  ScopedEnvironmentVariable(const char* name, const char* value)
    : m_name(name)
  {
    if (const char* previous = std::getenv(name); previous != nullptr) {
      m_previous = previous;
      m_hadPrevious = true;
    }
    if (::setenv(m_name.c_str(), value, 1) != 0)
      throw std::runtime_error("cannot set provider test environment variable");
  }

  ScopedEnvironmentVariable(const ScopedEnvironmentVariable&) = delete;
  ScopedEnvironmentVariable& operator=(const ScopedEnvironmentVariable&) = delete;

  ~ScopedEnvironmentVariable() noexcept
  {
    if (m_hadPrevious)
      (void)::setenv(m_name.c_str(), m_previous.c_str(), 1);
    else
      (void)::unsetenv(m_name.c_str());
  }

private:
  std::string m_name;
  std::string m_previous;
  bool m_hadPrevious = false;
};

std::filesystem::path
trustSchema()
{
  // Parsing uses public test material; runtime actor cases pass their owned trust explicitly.
  return ndnsf::test::testFixturePath("config-trust.conf");
}

ProviderConfig
makeConfig(const std::string& providerName = "/spec185/provider",
           const std::string& serviceName = "/Inference/DiProvider",
           const std::string& artifactCacheDir = {},
           const std::filesystem::path& configuredTrust = {})
{
  const auto trust = (configuredTrust.empty() ? trustSchema() : configuredTrust).string();
  std::vector<std::string> values{
    "provider", "--provider", providerName, "--group", "/spec185/group",
    "--controller", "/spec185/controller", "--trust-schema", trust,
    "--service", serviceName, "--role", "/Backbone",
    "--workers", "1"};
  if (!artifactCacheDir.empty()) {
    values.push_back("--artifact-cache-dir");
    values.push_back(artifactCacheDir);
  }
  std::vector<const char*> argv;
  argv.reserve(values.size());
  for (const auto& value : values)
    argv.push_back(value.c_str());
  return ProviderConfig::fromCommandLine(static_cast<int>(argv.size()), argv.data());
}

enum class ProviderOracleMode { NORMAL, WRONG_READINESS_KIND, NONTERMINAL, WRONG_FINAL_SCOPE };

std::shared_ptr<NativeModelRunnerFactory>
makeProviderOracleRunnerFactory(std::shared_ptr<std::atomic<unsigned>> runs,
                                ProviderOracleMode mode)
{
  auto factory = std::make_shared<RegistryNativeModelRunnerFactory>();
  factory->registerBackend(
    "onnxruntime",
    [runs, mode] (const NativeModelRunnerSpec& spec) {
      const bool reportPostprocess = mode == ProviderOracleMode::WRONG_READINESS_KIND;
      ExecutionEvidence evidence;
      evidence.providerName = spec.metadata.at("provider");
      evidence.providerBootId = spec.metadata.at("boot");
      evidence.evidenceEpoch = 1;
      evidence.runnerKind = reportPostprocess ? RunnerKind::NativeYoloPostprocess :
                                                RunnerKind::OnnxRuntimeCpu;
      evidence.realCompute = !reportPostprocess;
      evidence.deviceKind = "cpu";
      evidence.deviceId = "0";
      evidence.deviceIds = {"0"};
      evidence.runtimeVersion = "di-provider-oracle";
      evidence.modelDigest = spec.metadata.at("artifact");
      evidence.planDigest = spec.metadata.at("plan");
      evidence.artifactDigests[spec.role] = spec.metadata.at("artifact");
      evidence.roles = {spec.role};
      evidence.loadCompleted = !reportPostprocess;
      evidence.warmupCompleted = !reportPostprocess;
      evidence.createdAtMs = 1;
      evidence.validate();
      return makeNativeModelRunner(
        [runs, mode] (const RoleExecutionContext&) {
          runs->fetch_add(1, std::memory_order_relaxed);
          const std::string response = "di-provider-response";
          const std::string scope = mode == ProviderOracleMode::WRONG_FINAL_SCOPE ?
            "unrelated-leaf" : "final-response";
          return std::map<std::string, TensorBundle>{
            {scope, TensorBundle{
              scope,
              std::vector<std::uint8_t>(response.begin(), response.end()),
              1, response.size()}}};
        },
        std::move(evidence));
    });
  return factory;
}

using EvpKey = std::shared_ptr<EVP_PKEY>;

EvpKey
makeEd25519Key(char seed)
{
  const std::string raw(32, seed);
  return EvpKey(EVP_PKEY_new_raw_private_key(
    EVP_PKEY_ED25519, nullptr,
    reinterpret_cast<const unsigned char*>(raw.data()), raw.size()), EVP_PKEY_free);
}

std::string
publicKeyBytes(const EvpKey& key)
{
  std::string raw(32, '\0');
  std::size_t size = raw.size();
  if (!key || EVP_PKEY_get_raw_public_key(
        key.get(), reinterpret_cast<unsigned char*>(raw.data()), &size) != 1 || size != 32)
    throw std::runtime_error("provider test key extraction failed");
  return raw;
}

EvpKey
publicKey(const EvpKey& privateKey)
{
  const auto raw = publicKeyBytes(privateKey);
  return EvpKey(EVP_PKEY_new_raw_public_key(
    EVP_PKEY_ED25519, nullptr,
    reinterpret_cast<const unsigned char*>(raw.data()), raw.size()), EVP_PKEY_free);
}

std::filesystem::path
providerAssemblyFixture()
{
  // Resolved from the declared fixture root rather than from the current directory. The previous
  // form searched the working directory and two parents, which found the checkout on this machine
  // and nothing elsewhere -- and would have found a different `tests/fixtures` first if one existed
  // closer to the working directory.
  try {
    return ndnsf::test::testFixturePath(
      "spec175/tiny-causal-lm-v1/two-role/role-0.onnx");
  }
  catch (const std::exception&) {
    return {};
  }
}

std::vector<std::uint8_t>
providerAssemblyRead(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(input),
                                   std::istreambuf_iterator<char>());
}

NativeOnnxIdentity
providerAssemblySourceIdentity(const std::vector<std::uint8_t>& source)
{
  NativeCanonicalSource canonicalSource;
  canonicalSource.modelBytes = source;
  const NativeAssemblyControl control{
    std::chrono::steady_clock::now() + std::chrono::seconds(30), [] {},
    1 << 20, 1 << 20};
  return canonicalOnnxSourceIdentity(canonicalSource, control);
}

struct ProviderRequestProbeState
{
  std::mutex mutex;
  bool requestPublished = false;
  bool selectionSeen = false;
  bool responseSeen = false;
  bool terminal = false;
  std::string failure;
  std::string providerFailure;
  std::string responseFailure;
};

std::string
providerAssemblyDigest(const std::vector<std::uint8_t>& bytes)
{
  ndn::util::Sha256 hash;
  hash.update(ndn::span<const std::uint8_t>(bytes.data(), bytes.size()));
  auto value = hash.toString();
  std::transform(value.begin(), value.end(), value.begin(), [] (unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return "sha256:" + value;
}

std::string
zeroDigest(char value)
{
  return "sha256:" + std::string(64, value);
}

NativeOnnxWorkerLocation
providerAssemblyWorker()
{
  return ndnsf::test::testNativeWorkerLocation();
}

NativeSelectionProjectionV3
makeProviderAssemblyProjection(const std::string& rootDigest,
                               const std::string& profileDigest,
                               const std::string& graphDigest,
                               const std::string& initializerDigest)
{
  NativeSelectionProjectionV3 projection;
  projection.provider = "/spec185/provider/assembler";
  projection.requestId = "/spec185/provider/assembler-request";
  projection.canonicalArtifactName = "/spec185/provider/assembler/root";
  projection.plan.serviceName = "/LLM/Qwen";
  projection.plan.modelName = "spec175-tiny-causal-lm-v1";
  projection.planDigest = std::string("sha256:") + std::string(64, 'd');
  projection.deadlineMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()) + 60'000;
  auto& role = projection.assembly;
  role.role = "/LLM/Pipeline/Stage/0";
  role.selectedRole = role.role;
  role.rank = 0;
  role.layerBegin = 0;
  role.layerEnd = 2;
  role.backend = "onnxruntime";
  role.adapterId = "onnx";
  role.adapterVersion = "1";
  role.deviceSet = {"cpu"};
  role.artifactDigest = std::string("sha256:") + std::string(64, 'c');
  role.roleKind = "PIPELINE_RANGE";
  role.modelManifestDigest = rootDigest;
  role.artifactProfileDigest = profileDigest;
  role.graphDigest = graphDigest;
  role.canonicalInitializerDigest = initializerDigest;
  role.adapterDescriptorDigest = std::string("sha256:") + std::string(64, '1');
  role.assemblerDescriptorDigest = std::string("sha256:") + std::string(64, '2');
  role.backendAbi = "onnxruntime-cpu-v1";
  for (std::uint64_t index = 0; index < 21; ++index)
    role.nodeIndices.push_back(index);
  role.expectedInputs = {
    {"input_ids", "int64", {"1", "sequence"}},
    {"attention_kv_in", "float32", {"2", "8"}},
    {"recurrent_state_in", "float32", {"2", "8"}},
    {"convolution_state_in", "float32", {"2", "8"}}};
  role.expectedOutputs = {
    {"hidden_out", "float32", {"1", "sequence", "8"}},
    {"attention_kv_out", "float32", {"2", "8"}},
    {"recurrent_state_out", "float32", {"2", "8"}},
    {"convolution_state_out", "float32", {"2", "8"}}};
  role.precision = "float32";
  role.quantization = "none";
  role.layout = "native";
  role.padding = "none";
  role.maxSourceBytes = 1024 * 1024;
  role.maxAssembledBytes = 1024 * 1024;
  role.maxNodes = 64;
  const auto canonicalRecipe = canonicalNativeOnnxRecipeJson(role);
  role.recipeDigest = providerAssemblyDigest(
    std::vector<std::uint8_t>(canonicalRecipe.begin(), canonicalRecipe.end()));
  projection.selectedRole = role;
  projection.plan.roles = {role.role};
  projection.executionRole.roleId = role.role;
  projection.executionRole.stageId = role.role;
  projection.executionRole.rank = role.rank;
  projection.executionRole.layerBegin = role.layerBegin;
  projection.executionRole.layerEnd = role.layerEnd;
  projection.executionRole.backend = role.backend;
  projection.executionRole.adapterId = role.adapterId;
  projection.executionRole.adapterVersion = role.adapterVersion;
  projection.dataflow.requestId = projection.requestId;
  projection.dataflow.attempt = projection.attempt;
  projection.dataflow.planDigest = projection.planDigest;
  projection.dataflow.role = role.role;
  projection.dataflow.terminalResponseOwner = true;
  projection.dataflow.dataflowDigest = graphDigest;
  projection.deviceBinding.mode = "SINGLE_DEVICE";
  projection.deviceBinding.provider = projection.provider;
  projection.deviceBinding.role = role.role;
  projection.deviceBinding.offerScopedDeviceHandle = "cpu";
  projection.deviceBinding.offerDigest = projection.planDigest;
  projection.deviceBinding.topologyProfileDigest = projection.planDigest;
  projection.deviceBinding.resourceSnapshotDigest = projection.planDigest;
  projection.deviceBinding.resourceSequence = 1;
  projection.deviceBinding.sharingPolicy = "exclusive";
  return projection;
}

std::string
providerProjection(const ndn::Name& provider,
                   const ndn::Name& requestId,
                   const std::string& planDigest,
                   const std::string& artifactDigest,
                   const std::string& protectionEpoch = "plaintext-v1",
                   const std::string& grantName = {},
                   const std::string& grantDigest = {},
                   bool terminalResponseOwner = true)
{
  NativeSelectionProjectionV3 projection;
  projection.provider = provider.toUri();
  projection.requestId = requestId.toUri();
  projection.attempt = 1;
  projection.planCoreDigest = planDigest;
  projection.planDigest = planDigest;
  projection.ackClosedDigest = planDigest;
  projection.offerDigest = planDigest;
  projection.securityPolicySnapshotDigest = planDigest;
  projection.deadlineMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()) + 60'000;
  // This single-role fixture has no inter-Provider dependency or group.
  projection.groupCapabilityV1.clear();
  projection.plan.version = 3;
  projection.plan.executionPolicy = "DATA_DRIVEN_V2";
  projection.plan.roles = {"/Backbone"};
  projection.hasGrantBinding = !grantName.empty() || !grantDigest.empty();
  projection.grantName = grantName;
  projection.grantDigest = grantDigest;
  auto fillRole = [&] (NativeSelectionRoleV3& role) {
    role.role = "/Backbone";
    role.selectedRole = "/Backbone";
    role.rank = 0;
    role.layerBegin = 0;
    role.layerEnd = 1;
    role.backend = "onnxruntime";
    role.deviceSet = {"cpu"};
    role.artifactDigest = artifactDigest;
    role.recipeDigest = planDigest;
    role.roleKind = "PIPELINE_RANGE";
    role.adapterId = "onnx";
    role.adapterVersion = "1";
    role.modelManifestDigest = planDigest;
    role.artifactProfileDigest = planDigest;
    role.graphDigest = planDigest;
    role.canonicalInitializerDigest = planDigest;
    role.adapterDescriptorDigest = planDigest;
    role.assemblerDescriptorDigest = planDigest;
    role.backendAbi = "onnxruntime-cpu-v1";
    role.nodeIndices = {0};
    role.expectedInputs = {{"input_ids", "bytes", {"1"}}};
    role.expectedOutputs = {{"output", "bytes", {"1"}}};
    role.precision = "float32";
    role.quantization = "none";
    role.layout = "native";
    role.padding = "none";
    role.maxSourceBytes = 1024;
    role.maxAssembledBytes = 1024;
    role.maxNodes = 1;
    role.protectionEpoch = protectionEpoch;
  };
  fillRole(projection.selectedRole);
  projection.assembly = projection.selectedRole;
  projection.executionRole.roleId = "/Backbone";
  projection.executionRole.stageId = "/Backbone";
  projection.executionRole.rank = 0;
  projection.executionRole.layerBegin = 0;
  projection.executionRole.layerEnd = 1;
  projection.executionRole.backend = "onnxruntime";
  projection.executionRole.adapterId = "onnx";
  projection.executionRole.adapterVersion = "1";
  projection.dataflow.requestId = projection.requestId;
  projection.dataflow.attempt = projection.attempt;
  projection.dataflow.planDigest = projection.planDigest;
  projection.dataflow.role = "/Backbone";
  projection.dataflow.terminalResponseOwner = terminalResponseOwner;
  projection.dataflow.dataflowDigest = planDigest;
  projection.deviceBinding.mode = "SINGLE_DEVICE";
  projection.deviceBinding.provider = projection.provider;
  projection.deviceBinding.role = "/Backbone";
  projection.deviceBinding.offerScopedDeviceHandle = "cpu";
  projection.deviceBinding.offerDigest = planDigest;
  projection.deviceBinding.topologyProfileDigest = planDigest;
  projection.deviceBinding.resourceSnapshotDigest = planDigest;
  projection.deviceBinding.resourceSequence = 1;
  projection.deviceBinding.sharingPolicy = "exclusive";
  return nativeSelectionProjectionV3ToJson(projection);
}

struct ProviderHybridPublication
{
  HybridMessageKey key;
  ndn::Buffer wire;
};

ProviderHybridPublication
makeProviderPublication(const ndn::Name& messageName,
                        const ndn::Name& serviceName,
                        const ndn::Name& requestId,
                        const ndn::Name& senderPrefix,
                        const std::string& messageType,
                        const ndn::Buffer& plaintext)
{
  HybridMessageCrypto crypto;
  HybridCryptoCounters counters;
  const auto key = crypto.getOrCreateSendKey(
    serviceName, senderPrefix,
    hybridAccessAttributeForName(messageName, serviceName),
    messageType, counters);
  const auto associatedData = hybridAssociatedData(
    messageName, messageType, requestId, serviceName, senderPrefix,
    key.keyId, key.epochId);
  const auto encrypted = hybridAesGcmEncrypt(
    key.key, ndn::span<const std::uint8_t>(plaintext.data(), plaintext.size()),
    ndn::span<const std::uint8_t>(associatedData.data(), associatedData.size()));
  HybridMessageEnvelope envelope;
  envelope.setKeyId(key.keyId);
  envelope.setEpochId(key.epochId);
  envelope.setMessageType(messageType);
  envelope.setNonce(encrypted.nonce);
  envelope.setCipherText(encrypted.ciphertext);
  envelope.setAuthTag(encrypted.tag);
  const auto wire = envelope.WireEncode();
  return {key, ndn::Buffer(wire.data(), wire.size())};
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiProviderAssembly)

BOOST_AUTO_TEST_CASE(ActorInputsCannotFallBackToDefaultIdentities)
{
  const auto parse = [] (const std::vector<std::string>& values) {
    std::vector<const char*> argv;
    for (const auto& value : values)
      argv.push_back(value.c_str());
    return ProviderConfig::fromCommandLine(static_cast<int>(argv.size()), argv.data());
  };
  const std::vector<std::string> valid{
    "provider", "--provider", "/tenant-a/actors/provider", "--group", "/tenant-a/sync",
    "--controller", "/tenant-a/actors/controller", "--trust-schema", trustSchema().string(),
    "--service", "/Inference/Explicit"};
  BOOST_CHECK(parse(valid).valid());
  auto other = valid;
  other[2] = "/tenant-b/actors/provider";
  other[4] = "/tenant-b/sync";
  other[6] = "/tenant-b/actors/controller";
  BOOST_CHECK(!parse(valid).equivalent(parse(other)));
  for (const auto* option : {"--provider", "--group", "--controller"}) {
    auto missing = valid;
    auto position = std::find(missing.begin(), missing.end(), option);
    missing.erase(position, position + 2);
    BOOST_CHECK_EXCEPTION(parse(missing), std::invalid_argument,
      [option] (const std::invalid_argument& error) {
        return std::string(error.what()).find(std::string(option).substr(2)) != std::string::npos;
      });
    auto root = valid;
    *std::next(std::find(root.begin(), root.end(), option)) = "/";
    BOOST_CHECK_THROW(parse(root), std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(ForeignControllerCertificateCannotStartCacheOrWorkers)
{
  auto pattern = (std::filesystem::temp_directory_path() / "spec241-provider-XXXXXX").string();
  const auto* directory = ::mkdtemp(pattern.data());
  BOOST_REQUIRE(directory != nullptr);
  const std::filesystem::path root(directory);
  const auto cleanup = ndn::make_scope_exit([root] {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  });
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto identity = keys.createIdentity(ndn::Name("/foreign/controller"));
  const auto certificate = root / "foreign.cert";
  ndn::io::save(identity.getDefaultKey().getDefaultCertificate(), certificate.string());
  const auto cache = root / "must-not-be-created" / "cache";
  const std::vector<std::string> values{
    "provider", "--provider", "/tenant/actors/provider", "--group", "/tenant/sync",
    "--controller", "/tenant/actors/controller", "--controller-cert", certificate.string(),
    "--trust-schema", trustSchema().string(), "--service", "/Inference/Explicit",
    "--artifact-cache-dir", cache.string()};
  std::vector<const char*> argv;
  for (const auto& value : values)
    argv.push_back(value.c_str());
  const auto config = ProviderConfig::fromCommandLine(static_cast<int>(argv.size()), argv.data());
  BOOST_CHECK_EXCEPTION(Runtime::open(config), DiError,
    [] (const DiError& error) {
      return error.code() == "INVALID_RUNTIME_CONFIGURATION" && error.boundary() == "provider" &&
             std::string(error.what()).find("controller certificate") != std::string::npos;
    });
  BOOST_CHECK(!std::filesystem::exists(cache.parent_path()));
}

BOOST_AUTO_TEST_CASE(ProviderConfigUsesOneValidatedCppGrammar)
{
  const auto config = makeConfig();
  BOOST_REQUIRE(config.valid());

  const auto path = std::filesystem::temp_directory_path() /
                    "di-provider-launch-test.json";
  {
    std::ofstream output(path);
    output << "{\n"
              "  \"schema\": \"ndnsf-di-native-provider-launch-v1\",\n"
              "  \"arguments\": [\n"
              "    \"--provider\", \"/spec185/file-provider\",\n"
              "    \"--group\", \"/spec185/group\",\n"
              "    \"--controller\", \"/spec185/controller\",\n"
              "    \"--trust-schema\", \"" << trustSchema().string() << "\",\n"
              "    \"--service\", \"/Inference/DiProvider\",\n"
              "    \"--role\", \"/Backbone\"\n"
              "  ],\n"
              "  \"cache\": {\"max_artifact_entries\": 2}\n"
              "}\n";
  }
  const auto fileConfig = ProviderConfig::fromFile(path);
  BOOST_CHECK(fileConfig.valid());
  std::filesystem::remove(path);

  {
    std::ofstream output(path);
    output << "{\"schema\":\"ndnsf-di-native-provider-launch-v1\","
              "\"arguments\":[],\"unexpected\":true}";
  }
  BOOST_CHECK_EXCEPTION(ProviderConfig::fromFile(path), std::invalid_argument,
                        [](const std::invalid_argument& error) {
                          return std::string(error.what()).find("unknown top-level") !=
                                 std::string::npos;
                        });
  std::filesystem::remove(path);
}

BOOST_AUTO_TEST_CASE(ProviderOnlyRuntimeServesAndDrainsNativeRegistration)
{
  // Runtime::open(ProviderConfig) still validates the production launch
  // grammar, but the unopened Provider owner is replaced before serve() with
  // the same borrowed-face fixture used by the authenticated assembly tests.
  // This keeps the public Provider-only Runtime path under test without
  // making the selector depend on an external NFD daemon.
  ScopedEnvironmentVariable allowLocalController(
    "NDNSF_SPEC185_ALLOW_LOCAL_CONTROLLER", "1");
  ndn_service_framework::test::BootstrapProfile profile;
  profile.groupPrefix = ndn::Name("/spec185/group");
  profile.syncPrefix = ndn::Name("/spec185/provider-only/sync");
  profile.userNode = ndn::Name("/spec185/provider-only/user");
  profile.providerNode = ndn::Name("/spec185/provider-only/provider");
  profile.userIdentity = ndn::Name("/spec185/user");
  profile.providerIdentity = ndn::Name("/spec185/provider");
  profile.attributeAuthority = ndn::Name("/spec185/aa");
  profile.serviceName = ndn::Name("/Inference/DiProvider");
  profile.providerRoles = {"/Backbone"};
  profile.providerFacesHaveDedicatedIoWorkers = true;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  environment.enableProviderProductionIngressForTest();
  const auto pinnedTrust = std::filesystem::path(environment.profile().trustSchemaPath);
  const auto config = makeConfig("/spec185/provider", "/Inference/DiProvider", {}, pinnedTrust);
  auto runtime = Runtime::open(config);
  BOOST_REQUIRE(runtime);
  const auto providerIdentity = environment.keyChain().getPib().getIdentity(
    environment.provider().getName());
  const auto providerCertificate = providerIdentity.getDefaultKey().getDefaultCertificate();
  auto inProcessProvider = Provider::fromServiceProviderForTest(
    environment.providerFace(), environment.provider(), environment.keyChain(),
    providerCertificate, providerCertificate, config,
    std::make_shared<RegistryNativeModelRunnerFactory>(), {}, {});
  ndnsf::di::detail::RuntimeTestAccess::bindProviderOnlyFixture(
    runtime, std::move(inProcessProvider));

  BOOST_CHECK_EXCEPTION(runtime->user(), DiError,
                        [](const DiError& error) {
                          return error.code() == "ROLE_UNAVAILABLE" &&
                                 error.boundary() == "user";
                        });

  auto provider = runtime->provider();
  BOOST_REQUIRE(provider.valid());
  const auto beforeSelection = provider.counters();
  BOOST_CHECK_EQUAL(beforeSelection.sourceFetches, 0U);
  BOOST_CHECK_EQUAL(beforeSelection.assemblies, 0U);
  BOOST_CHECK_EQUAL(beforeSelection.runnersCreated, 0U);
  auto conflicting = makeConfig("/spec185/other-provider", "/Inference/DiProvider", {},
                                pinnedTrust);
  BOOST_CHECK_EXCEPTION(runtime->provider(conflicting), DiError,
                        [](const DiError& error) {
                          return error.code() == "CONFIG_CONFLICT" &&
                                 error.boundary() == "provider";
                        });
  const ServiceDefinition definition{
    "/Inference/DiProvider", {"/Backbone"}};
  auto registration = provider.serve(definition);
  BOOST_REQUIRE(registration.valid());
  BOOST_CHECK(!registration.closed());
  BOOST_CHECK_EQUAL(registration.serviceName(), definition.serviceName);

  BOOST_CHECK_EXCEPTION(provider.serve(definition), DiError,
                        [](const DiError& error) {
                          return error.code() == "SERVICE_ALREADY_REGISTERED" &&
                                 error.boundary() == "provider";
                         });
  BOOST_CHECK_EXCEPTION(provider.serve({definition.serviceName, {"/OtherRole"}}),
                        DiError,
                        [](const DiError& error) {
                          return error.code() == "INVALID_ARGUMENT" &&
                                 error.boundary() == "provider" &&
                                 std::string(error.what()).find("allow-list") !=
                                 std::string::npos;
                        });

  bool callbackCalled = false;
  bool drained = false;
  std::mutex callbackMutex;
  std::condition_variable callbackCondition;
  auto drainSubscription = provider.drainAsync(std::chrono::milliseconds(100),
                      [&callbackCalled, &drained, &callbackMutex, &callbackCondition](
                        std::exception_ptr error, bool result) {
                        {
                          std::lock_guard<std::mutex> lock(callbackMutex);
                          callbackCalled = true;
                          drained = error == nullptr && result;
                        }
                        callbackCondition.notify_all();
                      });
  std::unique_lock<std::mutex> callbackLock(callbackMutex);
  BOOST_REQUIRE(callbackCondition.wait_for(
    callbackLock, std::chrono::seconds(2), [&callbackCalled] { return callbackCalled; }));
  (void)drainSubscription;
  BOOST_CHECK(callbackCalled);
  BOOST_CHECK(drained);
  const auto afterDrain = provider.counters();
  BOOST_CHECK_EQUAL(afterDrain.sourceFetches, 0U);
  BOOST_CHECK_EQUAL(afterDrain.assemblies, 0U);
  BOOST_CHECK_EQUAL(afterDrain.runnersCreated, 0U);
  BOOST_CHECK(registration.closed());
  // Provider-only close() is an admission fence; drain() is the bounded
  // lifecycle fence that joins the owned Face worker before the selector
  // exits.  The process qualification runs this fixture under LeakSanitizer.
  BOOST_REQUIRE(runtime->drain(std::chrono::seconds(2)));
}

// Keep the real Provider::serve -> authenticated Selection -> runner path in
// the Spec188 selector as well as the older Di regression suite.  The
// body remains shared so this task cannot accidentally replace the production
// ingress with a direct assembler-only fixture.
BOOST_AUTO_TEST_SUITE(Spec188ProviderReferenceAssembly)

class ProviderOwnershipProbe : public ServiceProvider
{
public:
  static std::weak_ptr<MessageValidator>
  messageValidator(const ServiceProvider& provider)
  {
    return provider.*(&ProviderOwnershipProbe::validator);
  }
};

static std::weak_ptr<MessageValidator>
runAuthenticatedProviderAssignmentCase(bool useFixedReferences,
                                                   bool restartHandler = false,
                                                   bool includeStoredKeyTable = false,
                                                   ProviderOracleMode mode = ProviderOracleMode::NORMAL,
                                                   bool multipart = false)
{
  // This C++ ingress fixture uses the production Provider::serve path.  The
  // only test seam injects an already-bootstrapped Core owner and a
  // deterministic runner factory; Selection, registration, preparation and
  // Response still traverse the production CollaborationContext.
  ndn_service_framework::test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/DiProviderOracle");
  profile.providerRoles = {"/Backbone"};
  profile.deferBridgeDelivery = true;
  profile.providerFacesHaveDedicatedIoWorkers = true;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  environment.user().setUseTokens(false);
  environment.provider().setUseTokens(false);
  const auto validatorLifetime = ProviderOwnershipProbe::messageValidator(environment.provider());

  const auto serviceName = environment.profile().serviceName;
  const auto providerName = environment.provider().getName();
  const auto requesterName = environment.user().getName();
  auto requestId = ndn::Name("/di-provider-positive");
  const NativeJson fixtureModel{{"schema", "spec201-fixed-source-oracle-model"},
                               {"modelName", "provider-fixed-source-oracle"}};
  const auto planDigest = nativePlanningDigest(nativeCanonicalJson(fixtureModel));
  const auto artifactDigest = std::string("sha256:") + std::string(64, 'b');
  const auto bootId = environment.provider().getProviderBootEpoch();
  const auto protectionEpoch = std::string("di-provider-protected-v1");
  const auto authorityPrivate = makeEd25519Key('a');
  const auto requesterPrivate = makeEd25519Key('b');
  const auto recipientPrivate = makeEd25519Key('c');
  NativeGrantIssuerConfig issuerConfig;
  issuerConfig.authorityIdentity = "/spec185/authority";
  issuerConfig.requesterIdentity = requesterName.toUri();
  issuerConfig.protectionEpoch = protectionEpoch;
  issuerConfig.keyId = "di-provider-grant";
  issuerConfig.authorityPrivateKey = authorityPrivate;
  issuerConfig.requesterPublicKey = publicKey(requesterPrivate);
  issuerConfig.allowedModelManifests = {planDigest};
  issuerConfig.recipientPublicKeys.emplace(providerName.toUri(), publicKey(recipientPrivate));
  issuerConfig.contentKey = [] (const std::string&, const std::string&) {
    return std::vector<std::uint8_t>(32, 0x42);
  };
  NativeSignedGrantRequest grantRequest;
  grantRequest.providerIdentity = providerName.toUri();
  grantRequest.requesterIdentity = requesterName.toUri();
  grantRequest.requestId = requestId.toUri();
  grantRequest.attempt = 1;
  grantRequest.planCoreDigest = planDigest;
  grantRequest.grantViewDigest = planDigest;
  grantRequest.modelManifestDigest = planDigest;
  grantRequest.protectionEpoch = protectionEpoch;
  grantRequest.issuedAtMs = 1;
  const auto nowMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  const auto issuedGrant = NativeArtifactGrantIssuer(issuerConfig).issue(
    grantRequest.sign(*requesterPrivate), nowMs, nowMs + 60'000);
  auto assignmentProjection = providerProjection(
    providerName, requestId, planDigest, artifactDigest, protectionEpoch,
    issuedGrant.grantName, issuedGrant.grantDigest, mode != ProviderOracleMode::NONTERMINAL);

  auto grantWires = std::make_shared<std::map<std::string, std::string>>();
  auto grantWiresMutex = std::make_shared<std::mutex>();
  grantWires->emplace(issuedGrant.grantName, issuedGrant.wireJson);
  auto verifiedRoleOwners = std::make_shared<std::vector<std::shared_ptr<const NativeSelectionRoleV3>>>();
  auto verifiedRoleOwnersMutex = std::make_shared<std::mutex>();

  struct StoredReadState
  {
    std::mutex mutex;
    std::map<std::string, std::pair<ndn::Name, std::vector<std::uint8_t>>> expectedByRequest;
    std::map<ndn::Name, std::shared_ptr<const ndn::Data>> packets;
    std::atomic<unsigned> attempts{0};
    std::atomic<unsigned> successes{0};
    std::atomic<unsigned> servedSegments{0};
    std::atomic<unsigned> wrongForwardingHints{0};
  };
  const auto storedReads = std::make_shared<StoredReadState>();
  ndn::ScopedInterestFilterHandle storedServing = environment.userFace().setInterestFilter(
    ndn::Name("/spec222/model-owner"),
    [storedReads, face = &environment.userFace()] (const ndn::InterestFilter&,
                                                  const ndn::Interest& interest) {
      std::shared_ptr<const ndn::Data> packet;
      {
        std::lock_guard<std::mutex> lock(storedReads->mutex);
        const auto found = storedReads->packets.find(interest.getName());
        if (found != storedReads->packets.end())
          packet = found->second;
      }
      if (packet) {
        const auto hints = interest.getForwardingHint();
        if (hints.size() != 1 || hints[0] != ndn::Name("/spec222/repo-provider"))
          storedReads->wrongForwardingHints.fetch_add(1, std::memory_order_relaxed);
        storedReads->servedSegments.fetch_add(1, std::memory_order_relaxed);
        face->put(*packet);
      }
    });
  auto runs = std::make_shared<std::atomic<unsigned>>(0);
  auto preparationFactory =
    [planDigest, artifactDigest, bootId, storedReads, multipart] (
      ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
      const NativeSelectionProjectionV3& projection,
      const std::shared_ptr<ProtectedRuntime>& protectedRuntime) {
      if (!protectedRuntime ||
          protectedRuntime->state() != ProtectedRuntimeState::GrantVerified ||
          projection.provider != projection.deviceBinding.provider)
        throw std::runtime_error("provider oracle preparation binding mismatch");
      if (projection.storedModelObjectKeyLease) {
        std::pair<ndn::Name, std::vector<std::uint8_t>> expected;
        {
          std::lock_guard<std::mutex> lock(storedReads->mutex);
          expected = storedReads->expectedByRequest.at(projection.requestId);
        }
        storedReads->attempts.fetch_add(1, std::memory_order_relaxed);
        if (multipart) {
          const auto unassigned = nativeStoredModelObjectName(
            ndn::Name("/spec222/model-owner/parts/selected"), "unused-model-payload");
          BOOST_CHECK(!projection.storedModelObjectKeyLease->contains(unassigned));
        }
        std::optional<ndn::Buffer> opened;
        try {
          opened = nativeFetchAndOpenStoredModelObjectCurrent(ctx,
            *projection.storedModelObjectKeyLease, expected.first, ctx.assignment().workDeadline);
        }
        catch (const std::exception& error) {
          throw std::runtime_error(std::string("SPEC222_STORED_OBJECT_REJECTED: ") + error.what());
        }
        if (!opened || std::vector<std::uint8_t>(opened->begin(), opened->end()) != expected.second)
          throw std::runtime_error("SPEC222_STORED_OBJECT_REJECTED: packet/ciphertext admission");
        storedReads->successes.fetch_add(1, std::memory_order_relaxed);
      }
      NativeModelRunnerSpec spec;
      spec.role = "/Backbone";
      spec.kind = "onnx-model";
      spec.backend = "onnxruntime";
      spec.path = "/spec185/provider/model.onnx";
      const auto& assembly = projection.assemblyContract();
      // Production preparation must accept the referenced Selection too;
      // reconstruct only the test oracle for the unchanged legacy digest.
      auto legacyProjection = projection;
      legacyProjection.compactAssembly = false;
      BOOST_CHECK_EQUAL(nativeAssemblyDigestFromValidatedProjection(projection),
        nativeAssemblyDigestFromCanonicalProjection(
          nativeSelectionProjectionV3ToJson(legacyProjection)));
      // Keep the deterministic runner factory's seam metadata alongside the
      // production validator identity fields.  The seam reads these values
      // with at(), so omission would turn a valid assembly into an exception.
      spec.metadata["provider"] = projection.provider;
      spec.metadata["boot"] = bootId;
      spec.metadata["plan"] = planDigest;
      spec.metadata["artifact"] = artifactDigest;
      spec.metadata["fragmentDigest"] = assembly.artifactDigest;
      spec.metadata["recipeDigest"] = assembly.recipeDigest;
      spec.metadata["modelManifestDigest"] = assembly.modelManifestDigest;
      spec.metadata["artifactProfileDigest"] = assembly.artifactProfileDigest;
      spec.metadata["graphDigest"] = assembly.graphDigest;
      spec.metadata["canonicalInitializerDigest"] =
        assembly.canonicalInitializerDigest;
      spec.metadata["adapterDescriptorDigest"] = assembly.adapterDescriptorDigest;
      spec.metadata["assemblerDescriptorDigest"] = assembly.assemblerDescriptorDigest;
      spec.metadata["backendAbi"] = assembly.backendAbi;
      spec.metadata["precision"] = assembly.precision;
      spec.metadata["quantization"] = assembly.quantization;
      spec.metadata["layout"] = assembly.layout;
      spec.metadata["padding"] = assembly.padding;
      spec.metadata["maxSourceBytes"] = std::to_string(assembly.maxSourceBytes);
      spec.metadata["maxAssembledBytes"] = std::to_string(assembly.maxAssembledBytes);
      spec.metadata["maxNodes"] = std::to_string(assembly.maxNodes);
      return spec;
    };
  const auto providerIdentity = environment.keyChain().getPib().getIdentity(providerName);
  const auto providerCertificate = providerIdentity.getDefaultKey().getDefaultCertificate();
  struct StoredAssignmentFixture
  {
    std::shared_ptr<NativeModelObjectKeyIndexV1> index;
    NativeStoredModelHandle handle;
    ndn::Name payloadName;
    std::vector<std::uint8_t> plaintext;
    NativeStoredModelBundleReceipts receipts;
    std::map<ndn::Name, std::vector<std::uint8_t>> partWires;
    std::set<ndn::Name> partIndexNames;
  };
  const auto storedModelDigest = nativePlanningDigest("spec222-stored-key-fixture");
  std::map<int, StoredAssignmentFixture> storedFixtures;
  const auto storedFixture = [&] (int fault) -> StoredAssignmentFixture& {
    const auto existing = storedFixtures.find(fault);
    if (existing != storedFixtures.end())
      return existing->second;
    BOOST_REQUIRE(fault >= 0 && fault <= 3 && storedFixtures.size() < 4);
    StoredAssignmentFixture fixture;
    fixture.index = std::make_shared<NativeModelObjectKeyIndexV1>();
    const ndn::Name producer("/spec222/model-owner");
    const auto prefix = ndn::Name(producer).append("STORED-MODEL").appendVersion(100 + fault);
    fixture.handle.producer = producer;
    fixture.handle.repository = ndn::Name("/spec222/repo");
    fixture.handle.rootName = ndn::Name(prefix).append("root");
    fixture.handle.rootWireDigest = nativePlanningDigest(prefix.toUri());
    fixture.handle.masterKey.assign(32, 0x42);
    fixture.index->storedPublication = NativeStoredModelReference{producer,
      fixture.handle.repository, fixture.handle.rootName, fixture.handle.rootWireDigest};
    fixture.plaintext.resize(multipart ? 14'000 : 10'000);
    for (std::size_t i = 0; i < fixture.plaintext.size(); ++i)
      fixture.plaintext[i] = static_cast<std::uint8_t>(i % 251);
    ndn::Segmenter segmenter(environment.keyChain(), ndn::security::signingWithSha256());
    const std::vector<std::uint8_t> metadataPlaintext{'m'};
    const auto addObject = [&] (const std::string& id, bool payload) {
      NativeStoredModelIndexedObject indexed;
      const auto name = nativeStoredModelObjectName(prefix, id);
      const auto& plaintext = payload ? fixture.plaintext : metadataPlaintext;
      auto ciphertext = nativeSealStoredModelObject(fixture.handle.masterKey, producer,
        name, plaintext, indexed.object);
      indexed.segmentBytes = 4096;
      if (payload && (fault == 2 || fault == 3)) {
        ciphertext.back() ^= 1;
        if (fault == 3)
          indexed.object.ciphertextDigest = nativePlanningDigest(ciphertext.data(), ciphertext.size());
      }
      auto packets = segmenter.segment(ciphertext, name, indexed.segmentBytes,
        ndn::time::milliseconds::zero());
      if (payload) {
        BOOST_REQUIRE_EQUAL(ciphertext.size(), 10'028U);
        BOOST_REQUIRE_EQUAL(packets.size(), 3U);
        if (fault == 1) {
          const auto& original = packets.front()->getSignatureValue();
          std::vector<std::uint8_t> damaged(original.value_begin(), original.value_end());
          BOOST_REQUIRE_EQUAL(damaged.size(), 32U);
          damaged.front() ^= 1;
          packets.front()->setSignatureValue(
            ndn::span<const std::uint8_t>(damaged.data(), damaged.size()));
          BOOST_REQUIRE(!ndn::security::verifySignature(*packets.front(),
            std::optional<ndn::security::Certificate>{}));
        }
        else {
          BOOST_REQUIRE(ndn::security::verifySignature(*packets.front(),
            std::optional<ndn::security::Certificate>{}));
        }
        fixture.payloadName = name;
        fixture.index->templatePayloadIds.insert(id);
        fixture.index->payloadIdsByDataName[name.toUri(ndn::name::UriFormat::CANONICAL)].insert(id);
        fixture.index->payloadIdsByNode[0].insert(id);
      }
      else {
        fixture.index->providerAssemblyMetadataNames.insert(
          name.toUri(ndn::name::UriFormat::CANONICAL));
      }
      fixture.index->storedObjectsByName.emplace(
        name.toUri(ndn::name::UriFormat::CANONICAL), indexed);
      std::lock_guard<std::mutex> lock(storedReads->mutex);
      for (const auto& packet : packets)
        BOOST_REQUIRE(storedReads->packets.emplace(packet->getName(), packet).second);
    };
    for (const auto& id : {"business-root", "material-manifest", "material-receipt"})
      addObject(id, false);
    if (!multipart) {
      addObject("fixture-model-payload", true);
    }
    else {
      BOOST_REQUIRE_EQUAL(fault, 0);
      fixture.index->deferredStoredBundles = true;
      const auto partPrefix = ndn::Name(producer).append("parts").append("selected");
      NativeStoredModelPacketIo port;
      port.requireCurrent = [] {};
      port.commit = [&](auto wires, const std::string&) {
        for (auto& wire : wires) {
          const ndn::Data packet{ndn::Block(ndn::span<const std::uint8_t>(wire))};
          fixture.partWires.emplace(packet.getName(), std::move(wire));
        }
      };
      port.fetch = [&](const auto& names) {
        NativeStoredModelPacketIo::PacketWires wires;
        for (const auto& name : names)
          wires.push_back(fixture.partWires.at(name));
        return wires;
      };
      const std::vector<NativeStoredModelInput> inputs{
        {"fixture-model-payload", fixture.plaintext}, {"unused-model-payload", {'u'}}};
      std::size_t position = 0;
      const auto weight = nativePublishStoredModel(environment.keyChain(), producer,
        fixture.handle.repository, partPrefix, storedModelDigest, inputs.front().id,
        inputs.back().id, [&]() -> std::optional<NativeStoredModelInput> {
          if (position == inputs.size()) return std::nullopt;
          return inputs.at(position++);
        }, port);
      NativeStoredModelPartReference selected;
      selected.partId = "1";
      selected.publication = weight.handle;
      selected.masterKey = weight.handle.masterKey;
      fixture.handle.parts.push_back(std::move(selected));
      auto unselected = fixture.handle.parts.front();
      unselected.partId = "2";
      unselected.publication.rootName = ndn::Name(producer).append("parts").append("unselected")
        .append("root");
      unselected.publication.rootWireDigest = nativePlanningDigest("unselected-part");
      fixture.handle.parts.push_back(std::move(unselected));
      const auto index = nativeLoadStoredModelCatalog(weight.handle, port);
      for (const auto& [id, indexed] : index.objects()) {
        fixture.receipts.emplace(indexed.object.name.toUri(ndn::name::UriFormat::CANONICAL),
          NativeStoredModelBundleReceipt{"1", indexed.object.plaintextDigest,
                                         indexed.object.plaintextBytes});
      }
      fixture.payloadName = index.objects().at(inputs.front().id).object.name;
      const auto payloadUri = fixture.payloadName.toUri(ndn::name::UriFormat::CANONICAL);
      fixture.index->templatePayloadIds.insert(inputs.front().id);
      fixture.index->payloadIdsByDataName[payloadUri].insert(inputs.front().id);
      fixture.index->payloadIdsByNode[0].insert(inputs.front().id);
      const auto unusedUri = index.objects().at(inputs.back().id).object.name.toUri(
        ndn::name::UriFormat::CANONICAL);
      fixture.index->payloadIdsByDataName[unusedUri].insert(inputs.back().id);
      fixture.index->payloadIdsByNode[1].insert(inputs.back().id);
      const auto foreignName = nativeStoredModelObjectName(
        fixture.handle.parts.back().publication.rootName.getPrefix(-1), "foreign-model-payload");
      const auto foreignUri = foreignName.toUri(ndn::name::UriFormat::CANONICAL);
      fixture.receipts.emplace(foreignUri,
        NativeStoredModelBundleReceipt{"2", nativePlanningDigest("foreign"), 7});
      fixture.index->payloadIdsByDataName[foreignUri].insert("foreign-model-payload");
      fixture.index->payloadIdsByNode[2].insert("foreign-model-payload");
      for (const auto& [name, wire] : fixture.partWires) {
        if (!fixture.payloadName.isPrefixOf(name) &&
            !index.objects().at(inputs.back().id).object.name.isPrefixOf(name)) {
          fixture.partIndexNames.insert(name);
          continue;
        }
        auto packet = std::make_shared<ndn::Data>(ndn::Block(ndn::span<const std::uint8_t>(wire)));
        std::lock_guard<std::mutex> lock(storedReads->mutex);
        BOOST_REQUIRE(storedReads->packets.emplace(name, std::move(packet)).second);
      }
    }
    return storedFixtures.emplace(fault, std::move(fixture)).first->second;
  };
  const auto attachStoredKeyTable = [&] (const std::string& fullWire,
                                         bool useWrongRecipientKey,
                                         bool injectPublisherFailure = false,
                                         int objectFault = 0,
                                         bool useWrongObjectKey = false,
                                         int peerTableCase = 0,
                                         bool missingSelectedPart = false) {
    std::istringstream projectionInput(fullWire);
    auto projection = nativeSelectionProjectionV3FromJson(projectionInput, "/Backbone");
    projection.plan.modelName = "spec222-stored-key-fixture";
    const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
    BOOST_REQUIRE(fixed);
    projection.modelKeyPath = NativeModelPathFacts{"fixture-llm", "0.6b", "int4", "test-r1"};

    const auto& fixture = storedFixture(objectFault);
    NativeArtifactBinding artifacts;
    artifacts.modelObjectKeyIndex = fixture.index;
    auto handle = fixture.handle;
    if (useWrongObjectKey) {
      auto& key = multipart ? handle.parts.front().masterKey : handle.masterKey;
      key.front() ^= 1;
    }
    {
      std::lock_guard<std::mutex> lock(storedReads->mutex);
      BOOST_REQUIRE(storedReads->expectedByRequest.size() < 16);
      storedReads->expectedByRequest[projection.requestId] = {fixture.payloadName, fixture.plaintext};
    }

    const auto certificatePublicKey = useWrongRecipientKey
      ? environment.keyChain().getPib().getIdentity(requesterName)
          .getDefaultKey().getDefaultCertificate().getPublicKey()
      : providerCertificate.getPublicKey();
    const auto certificatePublicKeyDigest = nativePlanningDigest(
      std::string(reinterpret_cast<const char*>(providerCertificate.getPublicKey().data()),
                  providerCertificate.getPublicKey().size()));
    NativeRecipientKeyMaterialV1 recipient;
    recipient.certificateName = providerCertificate.getName();
    recipient.publicKeyDigest = certificatePublicKeyDigest;
    recipient.publicKey.assign(certificatePublicKey.begin(), certificatePublicKey.end());

    const auto now = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    const auto expiresAtMs = std::min(projection.deadlineMs, now + 30'000);
    const auto context = nativeModelObjectKeyContext(projection, requesterName, serviceName,
      bootId, recipient.certificateName, recipient.publicKeyDigest, expiresAtMs, now);
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    NativeRequestControl control{projection.requestId, projection.attempt,
      std::chrono::steady_clock::now() + std::chrono::seconds(10),
      [cancelled] { return cancelled->load(std::memory_order_relaxed); }};
    auto user = std::shared_ptr<ServiceUser>(&environment.user(), [] (ServiceUser*) {});
    std::packaged_task<ndn_service_framework::LargeDataPublishResult()> publishTask(
      [&] {
        if (injectPublisherFailure)
          throw std::runtime_error("spec222 publisher worker failure");
        if (peerTableCase != 0) {
          // Independent protocol peer: first prove its valid table interoperates,
          // then mutate the admitted table without changing its recipient capsules.
          const auto& publication = *fixture.index->storedPublication;
          const NativeJson publicationJson{
            {"producer", publication.producer.toUri(ndn::name::UriFormat::CANONICAL)},
            {"repository", publication.repository.toUri(ndn::name::UriFormat::CANONICAL)},
            {"rootName", publication.rootName.toUri(ndn::name::UriFormat::CANONICAL)},
            {"rootWireDigest", publication.rootWireDigest}};
          NativeJson retrieval{{"forwardingHint",
            ndn::Name("/spec222/repo-provider").toUri(ndn::name::UriFormat::CANONICAL)}};
          std::vector<const NativeStoredModelIndexedObject*> ordered;
          for (const auto& item : fixture.index->storedObjectsByName)
            ordered.push_back(&item.second);
          std::sort(ordered.begin(), ordered.end(), [] (const auto* left, const auto* right) {
            const auto& a = left->object.name.wireEncode();
            const auto& b = right->object.name.wireEncode();
            return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
          });
          NativeJson rows = NativeJson::array();
          for (const auto* indexed : ordered) {
            const auto& object = indexed->object;
            const NativeJson objectJson{
              {"name", object.name.toUri(ndn::name::UriFormat::CANONICAL)},
              {"plaintextDigest", object.plaintextDigest},
              {"ciphertextDigest", object.ciphertextDigest},
              {"plaintextBytes", object.plaintextBytes},
              {"ciphertextBytes", object.ciphertextBytes},
              {"segmentBytes", indexed->segmentBytes}};
            const auto aad = nativeCanonicalJson(NativeJson{
              {"schema", "ndnsf-di-stored-model-object-key-aad-v1"},
              {"context", context}, {"publication", publicationJson},
              {"object", objectJson}, {"retrieval", retrieval}});
            auto key = nativeStoredModelObjectKey(handle.masterKey, publication.producer,
                                                   object.name);
            struct KeyWiper
            {
              std::vector<std::uint8_t>& key;
              ~KeyWiper()
              {
                OPENSSL_cleanse(key.data(), key.size());
              }
            } keyWiper{key};
            const auto capsule = ndn_service_framework::encryptRecipientAssignment(
              ndn::span<const std::uint8_t>(key.data(), key.size()),
              ndn::span<const std::uint8_t>(recipient.publicKey.data(), recipient.publicKey.size()),
              providerName, recipient.certificateName,
              ndn::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(aad.data()),
                                           aad.size()));
            if (peerTableCase != 2 || object.name != fixture.payloadName) {
              NativeJson row{{"object", objectJson}, {"capsule", capsule.getFields()}};
              // A v2 table must never accept capsules authenticated with the v1 AAD.
              if (multipart)
                row["part"] = {{"partId", "0"}, {"rootName", publicationJson.at("rootName")},
                               {"rootWireDigest", publication.rootWireDigest}};
              rows.push_back(std::move(row));
            }
          }
          if (peerTableCase == 4)
            std::reverse(rows.begin(), rows.end());
          if (peerTableCase == 5)
            retrieval["forwardingHint"] = ndn::Name("/spec222/other-repo-provider").toUri(
              ndn::name::UriFormat::CANONICAL);
          NativeJson table{{"schema", multipart ? "ndnsf-di-stored-model-object-keys-v2"
                                                : "ndnsf-di-stored-model-object-keys-v1"},
            {"context", context}, {"publication", publicationJson},
            {"objects", std::move(rows)}, {"retrieval", retrieval}};
          if (peerTableCase == 3) {
            table["publication"]["rootName"] = ndn::Name(publication.rootName).append("other")
              .toUri(ndn::name::UriFormat::CANONICAL);
            table["publication"]["rootWireDigest"] = "sha256:" + std::string(64, 'f');
          }
          if (peerTableCase == 6)
            table.erase("retrieval");
          const auto wire = nativeCanonicalJson(table);
          ndn_service_framework::PreparedServiceRequest request;
          request.serviceName = serviceName;
          request.requestId = ndn::Name(projection.requestId);
          ndn_service_framework::LargeDataPublishOptions options;
          options.contentName = nativeCapsuleContentName(projection, *fixed, true);
          return user->publishEncryptedLargeDataFromWorker(request,
            std::vector<std::uint8_t>(wire.begin(), wire.end()), "di-stored-model-object-keys",
            ndn::DEFAULT_FRESHNESS_PERIOD, options, [control] { control.requireActive(); });
        }
        NativeStoredModelPacketIo partIo;
        partIo.requireCurrent = [&] { control.requireActive(); };
        partIo.fetch = [&](const auto& names) {
          NativeStoredModelPacketIo::PacketWires wires;
          for (const auto& name : names) {
            if (fixture.partIndexNames.count(name) != 1)
              throw std::runtime_error("read outside selected part index");
            if (missingSelectedPart && name == handle.parts.front().publication.rootName)
              throw std::runtime_error("selected part root is absent");
            wires.push_back(fixture.partWires.at(name));
          }
          return wires;
        };
        const NativeStoredModelPartAccess partAccess{fixture.receipts, partIo, storedModelDigest};
        return nativePublishStoredModelObjectKeys(user,
          serviceName.toUri(ndn::name::UriFormat::CANONICAL), artifacts, handle,
          ndn::Name("/spec222/repo-provider"), projection, *fixed, recipient, bootId,
          expiresAtMs, control, multipart ? &partAccess : nullptr);
      });
    auto publishResult = publishTask.get_future();
    std::thread publisher(std::move(publishTask));
    const auto publicationReady = [&] {
      return publishResult.wait_for(std::chrono::milliseconds(0)) ==
        std::future_status::ready;
    };
    std::exception_ptr pumpFailure;
    while (!publicationReady()) {
      if (std::chrono::steady_clock::now() >= control.deadline)
        cancelled->store(true, std::memory_order_relaxed);
      try {
        environment.pumpUntil(publicationReady);
      }
      catch (...) {
        if (!pumpFailure)
          pumpFailure = std::current_exception();
        cancelled->store(true, std::memory_order_relaxed);
        environment.userFace().getIoContext().restart();
      }
    }
    publisher.join();
    if (pumpFailure)
      std::rethrow_exception(pumpFailure);
    const auto publication = publishResult.get();
    BOOST_REQUIRE(publication.success);
    auto reference = NativeJson{
      {"schema", "ndnsf-di-stored-model-object-keys-reference-v1"},
      {"dataName", publication.encryptedDataName.toUri(ndn::name::UriFormat::CANONICAL)},
      {"plaintextDigest", publication.contentDigest},
      {"plaintextBytes", publication.plaintextSize},
      {"context", context}};
    auto wire = nativeParseJson(fullWire);
    wire["model_object_keys"] = std::move(reference);
    wire["model_key_path"] = {"fixture-llm", "0.6b", "int4", "test-r1"};
    return nativeCanonicalJson(wire);
  };
  const auto makeFacade = [&] {
    return Provider::fromServiceProviderForTest(
    environment.providerFace(), environment.provider(), environment.keyChain(),
    providerCertificate, providerCertificate,
      makeConfig(providerName.toUri(), serviceName.toUri()),
    makeProviderOracleRunnerFactory(runs, mode), preparationFactory,
    [grantWires, grantWiresMutex, verifiedRoleOwners, verifiedRoleOwnersMutex,
     authorityPublic = publicKeyBytes(authorityPrivate),
     recipientSeed = std::string(32, 'c'), protectionEpoch, bootId,
     verificationTimeMs = nowMs] (
      ndn_service_framework::ServiceProvider::CollaborationContext& context,
      const NativeSelectionProjectionV3& projection,
      const std::shared_ptr<ProviderGroupCoordinator>&,
      const std::shared_ptr<NativeWorkStatistics>&) {
      ProtectedRuntimeBindingV1 binding;
      binding.provider = projection.provider;
      binding.role = projection.executionRole.roleId;
      binding.requestId = projection.requestId;
      binding.attempt = projection.attempt;
      binding.planCoreDigest = projection.planCoreDigest;
      binding.planDigest = projection.planDigest;
      binding.securityPolicySnapshotDigest = projection.securityPolicySnapshotDigest;
      binding.protectionEpoch = protectionEpoch;
      binding.grantName = projection.grantName;
      binding.grantDigest = projection.grantDigest;
      binding.providerBootId = bootId;
      binding.fencingToken = ndnsf::di::nativeProtectedFencingToken(
        projection, bootId, {});
      binding.expiresAtMs = projection.deadlineMs;
      NativeProtectedGrantConfig grantConfig;
      grantConfig.publicationIdentity = context.requesterName().toUri(ndn::name::UriFormat::CANONICAL);
      grantConfig.authorityIdentity = "/spec185/authority";
      grantConfig.authorityPublicKeyRaw = authorityPublic;
      grantConfig.recipientKey = {
        NativeRecipientKey::Kind::Ed25519Seed, recipientSeed};
      grantConfig.modelManifestDigest = projection.selectedRoleContract().modelManifestDigest;
      grantConfig.fetchGrant = [grantWires, grantWiresMutex] (const std::string& name) {
        std::lock_guard<std::mutex> lock(*grantWiresMutex);
        return grantWires->at(name);
      };
      auto runtime = std::make_shared<ProtectedRuntime>(binding, std::move(grantConfig));
      runtime->verifyGrant(binding, verificationTimeMs);
      {
        std::lock_guard<std::mutex> lock(*verifiedRoleOwnersMutex);
        verifiedRoleOwners->push_back(projection.fixedRoleOwner);
      }
      return runtime;
    });
  };
  auto facade = makeFacade();
  environment.enableProductionIngressForTest();
  auto registration = facade.serve({serviceName.toUri(), {"/Backbone"}});
  const auto stopFacade = ndn::make_scope_exit([&] {
    registration.close();
    facade.stop();
    (void)facade.drain(std::chrono::seconds(2));
  });
  environment.provider().markHybridResponseKeyWrappedForTest(serviceName);
  const auto ackKey = environment.provider().prepareHybridSendKeyForTest(
    serviceName, "ACK");
  const auto responseKey = environment.provider().prepareHybridSendKeyForTest(
    serviceName, "RESPONSE");
  environment.user().cacheHybridReceiveKeyForTest(
    ackKey.keyId, ackKey.epochId, ackKey.key);
  environment.user().cacheHybridReceiveKeyForTest(
    responseKey.keyId, responseKey.epochId, responseKey.key);
  const auto selectionKey = environment.user().prepareHybridSendKeyForTest(
    serviceName, "SELECTION");
  environment.provider().cacheHybridReceiveKeyForTest(
    selectionKey.keyId, selectionKey.epochId, selectionKey.key);

  NativeFixedRoleAssignmentCache userFixedRoles;
  std::atomic<unsigned> fixedSourceInterests{0};
  std::atomic<unsigned> roleSourceInterests{0};
  std::atomic<unsigned> modelKeyTableInterests{0};
  unsigned fixedSourcePublications = 0;
  const auto fixedSourcePrefix = ndn::Name(requesterName).append("NDNSF-DI").append("assignment");
  const auto capsulePrefix = ndn::Name(requesterName).append("NDNSF-DI").append("key-capsule");
  auto modelKeyTablePrefix = requesterName;
  modelKeyTablePrefix.append("NDNSF").append("LARGE-DATA");
  const ndn::signal::ScopedConnection sourceInterestObserver = environment.providerFace().onSendInterest.connect(
    [&fixedSourceInterests, &roleSourceInterests, &modelKeyTableInterests,
     &fixedSourcePrefix, &modelKeyTablePrefix, &capsulePrefix] (
        const ndn::Interest& interest) {
      const auto& name = interest.getName();
      if (fixedSourcePrefix.isPrefixOf(name)) {
        fixedSourceInterests.fetch_add(1, std::memory_order_relaxed);
        if (std::find(name.begin(), name.end(), ndn::name::Component("role")) != name.end() ||
            std::find(name.begin(), name.end(), ndn::name::Component("ROLE")) != name.end())
          roleSourceInterests.fetch_add(1, std::memory_order_relaxed);
      }
      if (modelKeyTablePrefix.isPrefixOf(name) || capsulePrefix.isPrefixOf(name))
        modelKeyTableInterests.fetch_add(1, std::memory_order_relaxed);
    });
  const auto referenceAssignment = [&] (const std::string& fullWire) {
    if (!useFixedReferences) return fullWire;
    std::istringstream input(fullWire);
    auto projection = nativeSelectionProjectionV3FromJson(input, "/Backbone");
    // Selection wire omits the local execution-plan model label. Bind the
    // declared fixture model through the same manifest identity as its grant.
    BOOST_REQUIRE_EQUAL(projection.selectedRoleContract().modelManifestDigest, planDigest);
    projection.plan.modelName = fixtureModel.at("modelName").get<std::string>();
    auto fixed = userFixedRoles.findMatching(requesterName.toUri(), serviceName.toUri(), projection);
    if (!fixed) fixed = userFixedRoles.remember(requesterName.toUri(), serviceName.toUri(),
      nativeFixedRoleAssignmentV1FromProjection(projection));
    auto source = userFixedRoles.source(requesterName.toUri(), serviceName.toUri(), *fixed);
    if (!source) {
      PreparedServiceRequest publicationContext;
      publicationContext.serviceName = serviceName;
      publicationContext.requestId = ndn::Name(projection.requestId);
      const auto sourceWire = nativeFixedRoleAssignmentV1ToJson(*fixed);
      const auto key = environment.user().prepareHybridSendKeyForTest(serviceName, "REQUEST-LARGE");
      environment.provider().cacheHybridReceiveKeyForTest(key.keyId, key.epochId, key.key);
      LargeDataPublishOptions publicationOptions;
      publicationOptions.contentName = nativeFixedRoleSourceContentName(projection, *fixed);
      const auto publication = environment.user().publishEncryptedLargeData(publicationContext,
        std::vector<std::uint8_t>(sourceWire.begin(), sourceWire.end()), "spec200-fixed-role",
        ndn::DEFAULT_FRESHNESS_PERIOD, true, publicationOptions);
      BOOST_REQUIRE(publication.success);
      const auto expectedLogical = ndn::Name(fixedSourcePrefix)
        .append("generic-onnx").append("unspecified").append("none")
        .append("revision").append("unspecified").append("role")
        .append(ndn_service_framework::makeNamingLabelComponent("/Backbone")).append("rep");
      const auto& sourceName = publication.encryptedDataName;
      BOOST_REQUIRE_EQUAL(sourceName.size(), expectedLogical.size() + 2);
      BOOST_CHECK_EQUAL(sourceName.getPrefix(-2), expectedLogical);
      BOOST_CHECK_EQUAL(sourceName.at(-2).type(), ndn::tlv::GenericNameComponent);
      BOOST_CHECK_EQUAL(sourceName.at(-2).value_size(), 32U);
      BOOST_CHECK_EQUAL(sourceName.at(-1), ndn::name::Component("DATA"));
      BOOST_REQUIRE(publication.servingLease);
      ++fixedSourcePublications;
      source = userFixedRoles.rememberSource(requesterName.toUri(), serviceName.toUri(), *fixed,
        NativeFixedRoleSourceV1{publication.encryptedDataName.toUri(), nativePlanningDigest(sourceWire),
          sourceWire.size(), publication.servingLease});
    }
    return nativeSelectionInvocationV2ToJson(projection, *fixed, source.get());
  };
  assignmentProjection = referenceAssignment(assignmentProjection);
  if (includeStoredKeyTable) {
    BOOST_CHECK_EXCEPTION(attachStoredKeyTable(assignmentProjection, false, true),
      std::runtime_error, [] (const std::runtime_error& error) {
        return std::string(error.what()) == "spec222 publisher worker failure";
      });
    if (multipart) {
      BOOST_CHECK_EXCEPTION(attachStoredKeyTable(assignmentProjection, false, false, 0, false,
                            0, true), std::runtime_error, [] (const std::runtime_error& error) {
        return std::string_view(error.what()) == "DI_MODEL_OBJECT_PART_UNAVAILABLE: 1";
      });
    }
    assignmentProjection = attachStoredKeyTable(assignmentProjection, false);
  }

  auto probe = std::make_shared<ProviderRequestProbeState>();
  std::mutex probeRegistryMutex;
  std::map<std::string, std::shared_ptr<ProviderRequestProbeState>> probeRegistry;
  const auto registerProbe = [&] (const ndn::Name& id,
                                  const std::shared_ptr<ProviderRequestProbeState>& state) {
    std::lock_guard<std::mutex> lock(probeRegistryMutex);
    probeRegistry[id.toUri()] = state;
  };
  const auto lookupProbe = [&] (const ndn::Name& id) {
    std::lock_guard<std::mutex> lock(probeRegistryMutex);
    const auto found = probeRegistry.find(id.toUri());
    return found == probeRegistry.end() ?
      std::shared_ptr<ProviderRequestProbeState>() : found->second;
  };
  // User timeout callbacks may omit the Provider's rejection reason. Observe
  // the real status query and read the matching authoritative Core snapshot.
  const ndn::signal::ScopedConnection statusObserver = environment.userFace().onSendInterest.connect(
    [&, lookupProbe] (const ndn::Interest& interest) {
      const auto query = parseSelectionStatusQueryName(interest, providerName);
      if (!query || query->providerName != providerName || query->serviceName != serviceName)
        return;
      const auto status = environment.provider().getSelectionExecutionStatus(query->selectionDigest);
      if (!status || status->state != SelectionExecutionState::Failed)
        return;
      if (const auto state = lookupProbe(status->requestId)) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->providerFailure = status->message;
      }
    });
  const auto probeDone = [] (const std::shared_ptr<ProviderRequestProbeState>& state) {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->terminal;
  };
  const auto probeFailure = [] (const std::shared_ptr<ProviderRequestProbeState>& state) {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->failure;
  };
  const auto probeRequestPublished = [] (const std::shared_ptr<ProviderRequestProbeState>& state) {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->requestPublished;
  };
  const auto probeSelectionSeen = [] (const std::shared_ptr<ProviderRequestProbeState>& state) {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->selectionSeen;
  };
  const auto probeResponseSeen = [] (const std::shared_ptr<ProviderRequestProbeState>& state) {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->responseSeen;
  };
  const auto pumpProbeTerminal = [&] (const std::shared_ptr<ProviderRequestProbeState>& state) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (!probeDone(state) && std::chrono::steady_clock::now() < deadline)
      environment.pumpUntil([&] { return probeDone(state); });
    BOOST_REQUIRE_MESSAGE(probeDone(state), "provider request did not reach a terminal callback");
  };
  registerProbe(requestId, probe);
  environment.user().setRequestPublisher(
    [&, lookupProbe] (const ndn::Name& requestIdForPublish,
         const ndn::Name& requestName,
         const std::vector<ndn::Name>& providers,
         const ndn::Name&, const ndn_service_framework::RequestMessage& request, std::size_t) {
      const auto requestProbe = lookupProbe(requestIdForPublish);
      if (!requestProbe)
        return;
      if (providers.size() != 1U) {
        std::lock_guard<std::mutex> lock(requestProbe->mutex);
        requestProbe->failure = "request publisher provider set mismatch";
        return;
      }
      const auto requestBlock = request.WireEncode();
      auto publication = makeProviderPublication(
        requestName, serviceName, requestIdForPublish, requesterName, "REQUEST",
        ndn::Buffer(requestBlock.data(), requestBlock.size()));
      environment.provider().cacheHybridReceiveKeyForTest(
        publication.key.keyId, publication.key.epochId, publication.key.key);
      environment.userPubSub().publish(
        requestName,
        ndn::span<const std::uint8_t>(publication.wire.data(), publication.wire.size()));
      {
        std::lock_guard<std::mutex> lock(requestProbe->mutex);
        requestProbe->requestPublished = true;
      }
    });
  environment.userPubSub().subscribeToProducer(
    environment.profile().providerNode,
    [&, serviceName] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      if (const auto ack = ndn_service_framework::parseRequestAckNameV2(publication.name)) {
        if (ack->serviceName == serviceName) {
          ndn::Block ackBlock(publication.data);
          environment.user().handleRequestAckByName(publication.name, ackBlock);
        }
        return;
      }
      // Response publications remain on ServiceUser's registered OnResponse
      // subscription, which performs the production HybridMessageEnvelope
      // decryption before dispatching the RequestService callback.
    }, true);

  ndn_service_framework::RequestMessage request;
  const std::string requestPayload = "provider-input";
  ndn::Buffer requestPayloadBuffer(
    reinterpret_cast<const std::uint8_t*>(requestPayload.data()),
    requestPayload.size());
  request.setPayload(requestPayloadBuffer, requestPayloadBuffer.size());
  request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());
  const auto requestIdForCall = requestId;
  const auto assignmentProjectionForCall = assignmentProjection;
  environment.user().RequestService(
    std::vector<ndn::Name>{providerName}, serviceName, request, 200,
    ndn_service_framework::ServiceUser::AckCandidatesHandler(
      [&, probe, requestIdForCall, assignmentProjectionForCall] (
          const std::vector<ndn_service_framework::AckSelectionCandidate>& candidates) {
        if (candidates.size() != 1U || candidates.front().providerName != providerName) {
          std::lock_guard<std::mutex> lock(probe->mutex);
          probe->failure = "authenticated ACK candidate set mismatch";
          return std::vector<ndn_service_framework::AckSelectionCandidate>{};
        }
        {
          std::lock_guard<std::mutex> lock(probe->mutex);
          probe->selectionSeen = true;
        }
        ndn_service_framework::CollaborationAssignmentEnvelope assignmentEnvelope;
        assignmentEnvelope.role = "/Backbone";
        assignmentEnvelope.assignedArtifact = ndn::Name("/spec185/provider/oracle");
        assignmentEnvelope.opaquePayload = ndn::Buffer(
          reinterpret_cast<const std::uint8_t*>(assignmentProjectionForCall.data()),
          assignmentProjectionForCall.size());
        if (!environment.user().setSelectionAssignmentPayloadForRequest(
              requestIdForCall, providerName,
              ndn_service_framework::encodeCollaborationAssignmentEnvelope(assignmentEnvelope))) {
          std::lock_guard<std::mutex> lock(probe->mutex);
          probe->failure = "authenticated assignment payload rejected";
          return std::vector<ndn_service_framework::AckSelectionCandidate>{};
        }
        return candidates;
      }),
    4000,
    [probe] (const ndn::Name&) {
      std::lock_guard<std::mutex> lock(probe->mutex);
      if (probe->failure.empty()) probe->failure = "request timed out";
      probe->terminal = true;
    },
    [probe] (const ndn_service_framework::ResponseMessage& response) {
      std::lock_guard<std::mutex> lock(probe->mutex);
      if (!response.getStatus() && probe->failure.empty())
        probe->failure = response.getErrorInfo();
      probe->responseSeen = response.getStatus();
      probe->terminal = true;
    }, ndn_service_framework::tlv::FirstResponding, requestIdForCall);

  pumpProbeTerminal(probe);
  BOOST_CHECK(probeRequestPublished(probe));
  BOOST_CHECK(probeSelectionSeen(probe));
  const auto positiveFailure = probeFailure(probe);
  if (mode != ProviderOracleMode::NORMAL) {
    const auto expectedFailure = mode == ProviderOracleMode::WRONG_READINESS_KIND ?
      "DI_RUNTIME_RUNNER_KIND_MISMATCH" : mode == ProviderOracleMode::WRONG_FINAL_SCOPE ?
      "DI_FINAL_RESPONSE_MISSING" : "request timed out";
    BOOST_CHECK_MESSAGE(positiveFailure.find(expectedFailure) != std::string::npos,
                        positiveFailure);
    BOOST_CHECK(!probeResponseSeen(probe));
    BOOST_CHECK_EQUAL(runs->load(std::memory_order_relaxed),
                      mode == ProviderOracleMode::WRONG_READINESS_KIND ? 0U : 1U);
    registration.close();
    facade.stop();
    BOOST_REQUIRE(facade.drain(std::chrono::milliseconds(2000)));
    return validatorLifetime;
  }
  BOOST_CHECK_MESSAGE(positiveFailure.empty(), positiveFailure);
  BOOST_CHECK(probeResponseSeen(probe));
  BOOST_CHECK_EQUAL(runs->load(std::memory_order_relaxed), 1U);
  if (includeStoredKeyTable) {
    BOOST_CHECK_GT(modelKeyTableInterests.load(std::memory_order_relaxed), 0U);
    BOOST_CHECK_EQUAL(storedReads->attempts.load(std::memory_order_relaxed), 1U);
    BOOST_CHECK_EQUAL(storedReads->successes.load(std::memory_order_relaxed), 1U);
    BOOST_CHECK_EQUAL(storedReads->servedSegments.load(std::memory_order_relaxed), 3U);
    BOOST_CHECK_EQUAL(storedReads->wrongForwardingHints.load(std::memory_order_relaxed), 0U);
  }
  auto counters = facade.counters();
  BOOST_CHECK_EQUAL(counters.sourceFetches, 0U);
  BOOST_CHECK_EQUAL(counters.assemblies, 1U);
  BOOST_CHECK_EQUAL(counters.runnersCreated, 1U);

  // The same production ingress is exercised with authenticated Selection
  // substitutions.  Invalid fixed bindings and stored-key scope must fail
  // before preparation/runner creation, leaving positive counters unchanged.
  const std::vector<int> fixedMutations = restartHandler
    ? std::vector<int>{-1, -2, -3, 0, 1, 4, 2, 3, 5, 6, 7, 8, 9, 10}
    : std::vector<int>{-1, 0, 1, 4, 2, 3, 5, 6, 7, 8, 9, 10};
  auto mutations = useFixedReferences ? fixedMutations
    : std::vector<int>{0, 1, 2, 11, 12, 13, 14};
  if (multipart) {
    mutations = {15, 19, 31};
  }
  else if (includeStoredKeyTable) {
    mutations.insert(mutations.begin(), -5);
    mutations.insert(mutations.begin(), -4);
    for (const auto mutation : {15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30})
      mutations.push_back(mutation);
  }
  unsigned expectedRuns = 1;
  unsigned warmSourceInterests = fixedSourceInterests.load(std::memory_order_relaxed);
  if (useFixedReferences) {
    BOOST_CHECK_EQUAL(fixedSourcePublications, 1U);
    BOOST_CHECK_GT(warmSourceInterests, 0U);
  }
  for (const auto mutation : mutations) {
    if (mutation == -2) {
      // Retire the production registration and drain its in-flight work.
      // Keep User's source/cache owner and the bootstrapped Core transport;
      // the fresh facade must recover its missing fixed token through I/O.
      registration.close();
      BOOST_REQUIRE(registration.closed());
      facade.stop();
      BOOST_REQUIRE(facade.drain(std::chrono::milliseconds(2000)));
      facade = makeFacade();
      registration = facade.serve({serviceName.toUri(), {"/Backbone"}});
      BOOST_CHECK_EQUAL(facade.counters().runnersCreated, 0U);
    }
    // Keep the request ID in one NDN name component.  RequestService uses
    // the final component boundary when deriving the service name; an
    // appended component would be interpreted as a service suffix.
    requestId = ndn::Name("/di-provider-reject-" + std::to_string(mutation));
    const auto requestIdForCall = requestId;
    const auto releaseExpected = ndn::make_scope_exit([&] {
      std::lock_guard<std::mutex> lock(storedReads->mutex);
      storedReads->expectedByRequest.erase(requestIdForCall.toUri());
    });
    const auto projectionProvider = mutation == 0
      ? ndn::Name("/spec185/other-provider") : providerName;
    const auto projectionEpoch = (mutation == 1 || mutation == 4)
      ? std::string("di-other-epoch") : protectionEpoch;
    const auto projectionGrantDigest = mutation == 2
      ? std::string("sha256:") + std::string(64, 'e') : issuedGrant.grantDigest;
    assignmentProjection = providerProjection(
      projectionProvider, requestId, planDigest, artifactDigest,
      projectionEpoch, issuedGrant.grantName, projectionGrantDigest);
    if (mutation < 0 || (mutation >= 11 && mutation <= 31)) {
      auto warmGrantRequest = grantRequest;
      warmGrantRequest.requestId = requestId.toUri();
      const auto warmGrant = NativeArtifactGrantIssuer(issuerConfig).issue(
        warmGrantRequest.sign(*requesterPrivate), nowMs, nowMs + 60'000);
      {
        std::lock_guard<std::mutex> lock(*grantWiresMutex);
        grantWires->emplace(warmGrant.grantName, warmGrant.wireJson);
      }
      assignmentProjection = providerProjection(providerName, requestId, planDigest, artifactDigest,
        protectionEpoch, warmGrant.grantName, warmGrant.grantDigest);
    }
    assignmentProjection = referenceAssignment(assignmentProjection);
    if (mutation >= 11 && mutation <= 14) {
      std::istringstream projectionInput(assignmentProjection);
      auto projection = nativeSelectionProjectionV3FromJson(projectionInput, "/Backbone");
      const auto contextNowMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
      const auto recipientCertificate = providerCertificate.getName();
      const auto recipientKeyDigest = std::string("sha256:") + std::string(64, 'c');
      auto keyTableName = requesterName;
      keyTableName.append("NDNSF").append("LARGE-DATA").append("di-key-table");
      auto context = nativeModelObjectKeyContext(
        projection, requesterName, serviceName, bootId,
        recipientCertificate, recipientKeyDigest, projection.deadlineMs, contextNowMs);
      if (mutation == 11)
        context["providerBootId"] = bootId + "-wrong";
      if (mutation == 12)
        context["attempt"] = projection.attempt + 1;
      if (mutation == 14)
        context["recipientCertificate"] = "/foreign/KEY/offer/ID-CERT/0";
      if (mutation == 13)
        keyTableName = ndn::Name("/foreign/provider/NDNSF/LARGE-DATA/di-key-table");
      auto withWrongContext = nativeParseJson(assignmentProjection);
      withWrongContext["model_object_keys"] = NativeJson{
        {"schema", "ndnsf-di-stored-model-object-keys-reference-v1"},
        {"dataName", keyTableName.toUri()},
        {"plaintextDigest", std::string("sha256:") + std::string(64, 'c')},
        {"plaintextBytes", 1024U},
        {"context", context}};
      assignmentProjection = nativeCanonicalJson(withWrongContext);
    }
    if (mutation == 15)
      assignmentProjection = attachStoredKeyTable(assignmentProjection, true);
    if (mutation == -4 || (mutation >= 16 && mutation <= 18))
      assignmentProjection = attachStoredKeyTable(assignmentProjection, false, false,
        mutation == -4 ? 0 : mutation - 15);
    if (mutation == 19)
      assignmentProjection = attachStoredKeyTable(assignmentProjection, false, false, 0, true);
    if (mutation == -5 || (mutation >= 20 && mutation <= 24))
      assignmentProjection = attachStoredKeyTable(assignmentProjection, false, false, 0, false,
        mutation == -5 ? 1 : mutation - 18);
    if (mutation == 31)
      assignmentProjection = attachStoredKeyTable(assignmentProjection, false, false, 0, false, 7);
    if (mutation == 25 || mutation == 26) {
      auto withWrongName = nativeParseJson(attachStoredKeyTable(assignmentProjection, false));
      auto& table = withWrongName.at("model_object_keys");
      const ndn::Name name(table.at("dataName").get<std::string>());
      BOOST_REQUIRE_GE(name.size(), 14U);
      const auto offset = name.size() - 14;
      const auto index = offset + (mutation == 25 ? 2 : 10);
      const auto replacement = mutation == 25 ? ndn::name::Component("different-model")
        : ndn_service_framework::makeNamingLabelComponent(std::string(64, '0'));
      table["dataName"] = name.getPrefix(index).append(replacement)
        .append(name.getSubName(index + 1)).toUri(ndn::name::UriFormat::CANONICAL);
      assignmentProjection = nativeCanonicalJson(withWrongName);
    }
    if (mutation == 27) {
      auto withExpiredScope = nativeParseJson(attachStoredKeyTable(assignmentProjection, false));
      withExpiredScope.at("model_object_keys").at("context")["expiresAtMs"] = std::uint64_t{1};
      assignmentProjection = nativeCanonicalJson(withExpiredScope);
    }
    if (mutation == 28 || mutation == 29) {
      auto wrongKind = nativeParseJson(attachStoredKeyTable(assignmentProjection, false));
      auto& table = wrongKind.at("model_object_keys");
      const ndn::Name name(table.at("dataName").get<std::string>());
      const auto offset = requesterName.size();
      BOOST_REQUIRE_EQUAL(name.size(), offset + 14);
      const auto replacement = mutation == 28
        ? ndn::Name(name.getPrefix(offset + 8)).append("canonical")
            .append(name.getSubName(offset + 9))
        : ndn::Name(name.getPrefix(offset + 1)).append("assignment")
            .append(name.getSubName(offset + 2, 5)).append("role")
            .append(ndn::name::Component("name=/Backbone")).append(name.getSubName(offset + 11));
      table["dataName"] = replacement.toUri(ndn::name::UriFormat::CANONICAL);
      assignmentProjection = nativeCanonicalJson(wrongKind);
    }
    if (mutation == 30) {
      auto wrongPath = nativeParseJson(attachStoredKeyTable(assignmentProjection, false));
      wrongPath.at("model_key_path").at(3) = "different-revision";
      assignmentProjection = nativeCanonicalJson(wrongPath);
    }
    if (mutation == 3) {
      auto expired = nativeParseJson(assignmentProjection);
      expired["deadline_ms"] = nowMs - 1;
      expired["fixed_role_ref"] = "sha256:" + std::string(64, 'f');
      // Force a missing reference so the zero-I/O assertion covers fallback.
      assignmentProjection = nativeCanonicalJson(expired);
    }
    if (mutation == 5) {
      auto mixed = nativeParseJson(assignmentProjection);
      mixed["execution_role"]["backend"] = "CPU";
      mixed["fixed_role_ref"] = "sha256:" + std::string(64, 'f');
      assignmentProjection = nativeCanonicalJson(mixed);
    }
    if (mutation == 6) {
      auto mixed = nativeParseJson(assignmentProjection);
      mixed["dataflow"]["role"] = "/Backbone";
      mixed["fixed_role_ref"] = "sha256:" + std::string(64, 'f');
      assignmentProjection = nativeCanonicalJson(mixed);
    }
    if (mutation >= 7 && mutation <= 10) {
      auto mixed = nativeParseJson(assignmentProjection);
      mixed["fixed_role_ref"] = "sha256:" + std::string(64, 'f');
      auto& source = mixed["fixed_role_source"];
      const ndn::Name original(source.at("data_name").get<std::string>());
      const auto offset = requesterName.size();
      if (mutation == 7)
        source["data_name"] = ndn::Name("/foreign/user").append(original.getSubName(offset)).toUri();
      if (mutation == 8)
        source["data_name"] = original.getPrefix(offset + 1).append("input")
          .append(original.getSubName(offset + 2)).toUri();
      if (mutation == 9)
        source["data_name"] = original.getPrefix(offset + 8)
          .append(ndn_service_framework::makeNamingLabelComponent("wrong-role"))
          .append(original.getSubName(offset + 9)).toUri();
      if (mutation == 10)
        source["plaintext_digest"] = "sha256:" + std::string(64, 'f');
      assignmentProjection = nativeCanonicalJson(mixed);
    }
    const auto sourceInterestsBefore = fixedSourceInterests.load(std::memory_order_relaxed);
    const auto roleSourceInterestsBefore = roleSourceInterests.load(std::memory_order_relaxed);
    const auto modelKeyTableInterestsBefore =
      modelKeyTableInterests.load(std::memory_order_relaxed);
    const auto storedReadAttemptsBefore = storedReads->attempts.load(std::memory_order_relaxed);
    const auto storedSegmentsBefore = storedReads->servedSegments.load(std::memory_order_relaxed);
    const auto assignmentProjectionForCall = assignmentProjection;
    probe = std::make_shared<ProviderRequestProbeState>();
    registerProbe(requestIdForCall, probe);
    ndn_service_framework::RequestMessage rejectedRequest;
    ndn::Buffer rejectedPayloadBuffer(
      reinterpret_cast<const std::uint8_t*>(requestPayload.data()),
      requestPayload.size());
    rejectedRequest.setPayload(rejectedPayloadBuffer, rejectedPayloadBuffer.size());
    rejectedRequest.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());
    environment.user().RequestService(
      std::vector<ndn::Name>{providerName}, serviceName, rejectedRequest, 200,
      ndn_service_framework::ServiceUser::AckCandidatesHandler(
        [&, probe, requestIdForCall, assignmentProjectionForCall] (
          const std::vector<ndn_service_framework::AckSelectionCandidate>& candidates) {
          if (candidates.size() != 1U || candidates.front().providerName != providerName) {
            std::lock_guard<std::mutex> lock(probe->mutex);
            probe->failure = "rejection ACK candidate set mismatch";
            return std::vector<ndn_service_framework::AckSelectionCandidate>{};
          }
          {
            std::lock_guard<std::mutex> lock(probe->mutex);
            probe->selectionSeen = true;
          }
          ndn_service_framework::CollaborationAssignmentEnvelope assignmentEnvelope;
          assignmentEnvelope.role = "/Backbone";
          assignmentEnvelope.assignedArtifact = ndn::Name("/spec185/provider/oracle");
          assignmentEnvelope.opaquePayload = ndn::Buffer(
            reinterpret_cast<const std::uint8_t*>(assignmentProjectionForCall.data()),
            assignmentProjectionForCall.size());
          if (!environment.user().setSelectionAssignmentPayloadForRequest(
                requestIdForCall, providerName,
                ndn_service_framework::encodeCollaborationAssignmentEnvelope(
                  assignmentEnvelope))) {
            std::lock_guard<std::mutex> lock(probe->mutex);
            probe->failure = "rejection assignment payload rejected";
            return std::vector<ndn_service_framework::AckSelectionCandidate>{};
          }
          return candidates;
        }),
      useFixedReferences ? 4000 : 500,
      [probe] (const ndn::Name&) {
        std::lock_guard<std::mutex> lock(probe->mutex);
        if (probe->failure.empty()) probe->failure = "request timed out";
        probe->terminal = true;
      },
      [probe] (const ndn_service_framework::ResponseMessage& response) {
        std::lock_guard<std::mutex> lock(probe->mutex);
        if (!response.getStatus()) {
          probe->responseFailure = response.getErrorInfo();
          if (probe->failure.empty()) probe->failure = probe->responseFailure;
        }
        probe->responseSeen = response.getStatus();
        probe->terminal = true;
      }, ndn_service_framework::tlv::FirstResponding, requestIdForCall);
    pumpProbeTerminal(probe);
    BOOST_CHECK(probeRequestPublished(probe));
    BOOST_CHECK(probeSelectionSeen(probe));
    const auto rejectionFailure = probeFailure(probe);
    if (includeStoredKeyTable && (mutation == -4 || mutation == -5)) {
      BOOST_CHECK_MESSAGE(rejectionFailure.empty(), rejectionFailure);
      BOOST_CHECK(probeResponseSeen(probe));
      BOOST_CHECK_EQUAL(storedReads->attempts.load(std::memory_order_relaxed),
                        storedReadAttemptsBefore);
      BOOST_CHECK_EQUAL(storedReads->servedSegments.load(std::memory_order_relaxed),
                        storedSegmentsBefore);
      ++expectedRuns;
      BOOST_CHECK_EQUAL(runs->load(std::memory_order_relaxed), expectedRuns);
      BOOST_CHECK_EQUAL(facade.counters().assemblies, 1U);
      BOOST_CHECK_EQUAL(facade.counters().runnersCreated, 1U);
      continue;
    }
    if (mutation < 0) {
      BOOST_CHECK_MESSAGE(rejectionFailure.empty(), rejectionFailure);
      BOOST_CHECK(probeResponseSeen(probe));
      BOOST_CHECK_EQUAL(fixedSourcePublications, 1U);
      if (mutation == -2) {
        BOOST_CHECK_GT(fixedSourceInterests.load(std::memory_order_relaxed), warmSourceInterests);
        warmSourceInterests = fixedSourceInterests.load(std::memory_order_relaxed);
      }
      else {
        BOOST_CHECK_EQUAL(fixedSourceInterests.load(std::memory_order_relaxed), warmSourceInterests);
      }
      {
        std::lock_guard<std::mutex> lock(*verifiedRoleOwnersMutex);
        const auto expectedOwners = mutation == -1 ? 2U : mutation == -2 ? 3U : 4U;
        BOOST_REQUIRE_EQUAL(verifiedRoleOwners->size(), expectedOwners);
        BOOST_REQUIRE(verifiedRoleOwners->at(0));
        if (mutation == -2) {
          BOOST_REQUIRE(verifiedRoleOwners->at(2));
          BOOST_CHECK_NE(verifiedRoleOwners->at(0).get(), verifiedRoleOwners->at(2).get());
          BOOST_CHECK(nativeSelectionRoleContractsEqualV3(
            *verifiedRoleOwners->at(0), *verifiedRoleOwners->at(2)));
        }
        else if (mutation == -3) {
          BOOST_CHECK_EQUAL(verifiedRoleOwners->at(2).get(), verifiedRoleOwners->at(3).get());
        }
        else {
          BOOST_CHECK_EQUAL(verifiedRoleOwners->at(0).get(), verifiedRoleOwners->at(1).get());
        }
      }
      ++expectedRuns;
      BOOST_CHECK_EQUAL(runs->load(std::memory_order_relaxed), expectedRuns);
      counters = facade.counters();
      BOOST_CHECK_EQUAL(counters.assemblies, 1U);
      BOOST_CHECK_EQUAL(counters.runnersCreated, 1U);
      continue;
    }
    BOOST_CHECK_MESSAGE(!rejectionFailure.empty(), rejectionFailure);
    if (useFixedReferences && (mutation == 1 || mutation == 4 || mutation == 3 ||
        mutation == 5 || mutation == 6 || (mutation >= 7 && mutation <= 10) ||
        (mutation >= 11 && mutation <= 14))) {
      // A prompt rejection Response ends the request before its scheduled
      // status query. Otherwise retain the independent Core status oracle.
      environment.pumpUntil([&] {
        std::lock_guard<std::mutex> lock(probe->mutex);
        return !probe->providerFailure.empty() || !probe->responseFailure.empty();
      });
    }
    std::string providerFailure;
    {
      std::lock_guard<std::mutex> lock(probe->mutex);
      providerFailure = probe->providerFailure.empty()
        ? probe->responseFailure : probe->providerFailure;
    }
    if (mutation == 3) {
      BOOST_CHECK_MESSAGE(providerFailure.find("fixed invocation has expired before source lookup") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_EQUAL(fixedSourceInterests.load(std::memory_order_relaxed), sourceInterestsBefore);
    }
    if (mutation == 5) {
      BOOST_CHECK_MESSAGE(providerFailure.find("fixed invocation ingress identity is invalid") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_EQUAL(fixedSourceInterests.load(std::memory_order_relaxed), sourceInterestsBefore);
    }
    if (mutation == 6) {
      BOOST_CHECK_MESSAGE(providerFailure.find("invocation bindings contain a fixed or unknown field") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_EQUAL(fixedSourceInterests.load(std::memory_order_relaxed), sourceInterestsBefore);
    }
    if (mutation >= 7 && mutation <= 9) {
      BOOST_CHECK_MESSAGE(providerFailure.find("fixed source Producer, role or plaintext name commitment mismatch") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_EQUAL(roleSourceInterests.load(std::memory_order_relaxed), roleSourceInterestsBefore);
    }
    if (mutation == 10) {
      BOOST_CHECK_MESSAGE(providerFailure.find("fixed source fetch or plaintext commitment failed") !=
                            std::string::npos, providerFailure);
      BOOST_CHECK_GT(roleSourceInterests.load(std::memory_order_relaxed), roleSourceInterestsBefore);
    }
    if (mutation == 11 || mutation == 12 || mutation == 14 || mutation == 27 || mutation == 30) {
      BOOST_CHECK_MESSAGE(providerFailure.find("DI_MODEL_OBJECT_KEYS_INVALID") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_EQUAL(fixedSourceInterests.load(std::memory_order_relaxed), sourceInterestsBefore);
      BOOST_CHECK_EQUAL(roleSourceInterests.load(std::memory_order_relaxed), roleSourceInterestsBefore);
      BOOST_CHECK_EQUAL(modelKeyTableInterests.load(std::memory_order_relaxed),
                        modelKeyTableInterestsBefore);
      BOOST_CHECK_EQUAL(storedReads->attempts.load(std::memory_order_relaxed),
                        storedReadAttemptsBefore);
    }
    if (mutation == 13) {
      BOOST_CHECK_MESSAGE(providerFailure.find("capsule table Producer mismatch") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_EQUAL(modelKeyTableInterests.load(std::memory_order_relaxed),
                        modelKeyTableInterestsBefore);
    }
    if (mutation == 15) {
      BOOST_CHECK_MESSAGE(providerFailure.find("DI_MODEL_OBJECT_KEYS_INVALID") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_GT(modelKeyTableInterests.load(std::memory_order_relaxed),
                     modelKeyTableInterestsBefore);
      // A rejected recipient capsule must not fetch or open stored model payloads.
      BOOST_CHECK_EQUAL(storedReads->attempts.load(std::memory_order_relaxed),
                        storedReadAttemptsBefore);
      BOOST_CHECK_EQUAL(storedReads->servedSegments.load(std::memory_order_relaxed),
                        storedSegmentsBefore);
    }
    if (mutation >= 16 && mutation <= 19) {
      BOOST_CHECK_MESSAGE(providerFailure.find("SPEC222_STORED_OBJECT_REJECTED") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_EQUAL(storedReads->attempts.load(std::memory_order_relaxed),
                        storedReadAttemptsBefore + 1);
      BOOST_CHECK_EQUAL(storedReads->successes.load(std::memory_order_relaxed), 1U);
      BOOST_CHECK_GT(storedReads->servedSegments.load(std::memory_order_relaxed),
                     storedSegmentsBefore);
    }
    if (mutation == 19) {
      BOOST_CHECK_MESSAGE(providerFailure.find("failed AEAD authentication") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_EQUAL(storedReads->servedSegments.load(std::memory_order_relaxed),
                        storedSegmentsBefore + 3);
    }
    if (mutation == 20) {
      BOOST_CHECK_MESSAGE(providerFailure.find("SPEC222_STORED_OBJECT_REJECTED") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_EQUAL(storedReads->attempts.load(std::memory_order_relaxed),
                        storedReadAttemptsBefore + 1);
      BOOST_CHECK_EQUAL(storedReads->servedSegments.load(std::memory_order_relaxed),
                        storedSegmentsBefore);
    }
    if ((mutation >= 21 && mutation <= 24) || mutation == 31) {
      BOOST_CHECK_MESSAGE(providerFailure.find("DI_MODEL_OBJECT_KEYS_INVALID") != std::string::npos,
                          "Provider: " + providerFailure + "; User: " + rejectionFailure);
      BOOST_CHECK_GT(modelKeyTableInterests.load(std::memory_order_relaxed),
                     modelKeyTableInterestsBefore);
      BOOST_CHECK_EQUAL(storedReads->attempts.load(std::memory_order_relaxed),
                        storedReadAttemptsBefore);
      BOOST_CHECK_EQUAL(storedReads->servedSegments.load(std::memory_order_relaxed),
                        storedSegmentsBefore);
    }
    if (mutation == 25 || mutation == 26) {
      BOOST_CHECK_MESSAGE(providerFailure.find("capsule table name differs from the current model or use") !=
                            std::string::npos, providerFailure);
      BOOST_CHECK_EQUAL(modelKeyTableInterests.load(std::memory_order_relaxed), modelKeyTableInterestsBefore);
      BOOST_CHECK_EQUAL(storedReads->attempts.load(std::memory_order_relaxed), storedReadAttemptsBefore);
    }
    if (mutation == 28 || mutation == 29) {
      BOOST_CHECK_MESSAGE(providerFailure.find("capsule table name does not match its source kind") !=
                            std::string::npos, providerFailure);
      BOOST_CHECK_EQUAL(modelKeyTableInterests.load(std::memory_order_relaxed),
                        modelKeyTableInterestsBefore);
      BOOST_CHECK_EQUAL(fixedSourceInterests.load(std::memory_order_relaxed), sourceInterestsBefore);
      BOOST_CHECK_EQUAL(storedReads->attempts.load(std::memory_order_relaxed), storedReadAttemptsBefore);
    }
    if (useFixedReferences && (mutation == 1 || mutation == 4)) {
      BOOST_CHECK_MESSAGE(providerFailure.find("DI_PROTECTED_GRANT_REJECTED") != std::string::npos,
                          providerFailure);
      // The second rejection has the same fixed digest. It must fetch again:
      // failed authorization must never install the temporary recovered token.
      BOOST_CHECK_GT(fixedSourceInterests.load(std::memory_order_relaxed), sourceInterestsBefore);
    }
    const auto rejectedCounters = facade.counters();
    BOOST_CHECK_EQUAL(rejectedCounters.assemblies, counters.assemblies);
    BOOST_CHECK_EQUAL(rejectedCounters.runnersCreated, counters.runnersCreated);
    BOOST_CHECK_EQUAL(runs->load(std::memory_order_relaxed), expectedRuns);
  }

  registration.close();
  BOOST_CHECK(registration.closed());
  // Stop raises the Provider admission fence before the bounded drain.  This
  // is the public lifecycle sequence used when the native Face is owned by
  // the caller's integration environment.
  facade.stop();
  BOOST_REQUIRE(facade.drain(std::chrono::milliseconds(2000)));
  return validatorLifetime;
}

BOOST_AUTO_TEST_CASE(AuthenticatedSelectionRunsProviderAssemblyRunnerAndResponse)
{
  runAuthenticatedProviderAssignmentCase(false);
}

BOOST_AUTO_TEST_CASE(AuthenticatedModelSelectionRejectsPostprocessReadyEvidence)
{
  runAuthenticatedProviderAssignmentCase(
    false, false, false, ProviderOracleMode::WRONG_READINESS_KIND);
}

BOOST_AUTO_TEST_CASE(AuthenticatedNonterminalRoleCannotAnswerWithItsLocalLeaf)
{
  runAuthenticatedProviderAssignmentCase(false, false, false, ProviderOracleMode::NONTERMINAL);
}

BOOST_AUTO_TEST_CASE(AuthenticatedTerminalRoleRequiresTheConfiguredResponseScope)
{
  runAuthenticatedProviderAssignmentCase(
    false, false, false, ProviderOracleMode::WRONG_FINAL_SCOPE);
}

BOOST_AUTO_TEST_CASE(AuthenticatedSelectionAdmitsStoredModelKeysAndRejectsWrongCapsuleKey)
{
  const auto validator = runAuthenticatedProviderAssignmentCase(false, false, true);
  // Exact-fetch callbacks retain the configured validator. It must expire
  // after the real Face/Provider environment drains, including failed reads.
  BOOST_CHECK(validator.expired());
}

BOOST_AUTO_TEST_CASE(AuthenticatedSelectionUsesOnlySelectedMultipartIndexesAndKeys)
{
  const auto validator = runAuthenticatedProviderAssignmentCase(false, false, true,
    ProviderOracleMode::NORMAL, true);
  BOOST_CHECK(validator.expired());
}

BOOST_AUTO_TEST_CASE(FixedRoleSourceMissThenWarmHitUsesSameProviderObject)
{
  runAuthenticatedProviderAssignmentCase(true);
}

BOOST_AUTO_TEST_CASE(FixedRoleSourceRecoversAfterHandlerRestartWithCurrentGrant)
{
  runAuthenticatedProviderAssignmentCase(true, true);
}

BOOST_AUTO_TEST_CASE(ProductionAssemblerFetchesCanonicalSourceAfterSelection)
{
  const auto fixture = providerAssemblyFixture();
  BOOST_REQUIRE(!fixture.empty());
  const auto source = providerAssemblyRead(fixture);
  BOOST_REQUIRE(!source.empty());
  const auto sourceDigest = providerAssemblyDigest(source);
  const auto profileDigest = std::string("sha256:") + std::string(64, 'b');
  const auto sourceIdentity = providerAssemblySourceIdentity(source);
  const auto sourceName = ndn::Name("/spec185/provider/assembler/source");
  const auto rootName = ndn::Name("/spec185/provider/assembler/root");
  const auto rootText = std::string(
    "{\"artifactProfileDigest\":\"") + profileDigest +
    "\",\"metadata\":{\"canonicalSourceBytes\":" +
    std::to_string(source.size()) +
    ",\"canonicalSourceDataName\":\"" + sourceName.toUri() +
    "\",\"canonicalSourceDigest\":\"" + sourceDigest +
    "\"},\"modelIdentityDigest\":\"" +
    std::string("sha256:") + std::string(64, 'a') +
    "\",\"modelName\":\"spec175-tiny-causal-lm-v1\","
    "\"schema\":\"ndnsf-di-canonical-model-manifest-v1\","
    "\"state\":\"ACTIVE\"}";
  const std::vector<std::uint8_t> rootPayload(rootText.begin(), rootText.end());
  const auto rootDigest = providerAssemblyDigest(rootPayload);
  auto projection = makeProviderAssemblyProjection(
    rootDigest, profileDigest, sourceIdentity.graphDigest,
    sourceIdentity.initializerDigest);
  projection.canonicalArtifactName = rootName.toUri();
  std::atomic<unsigned> rootFetches{0};
  std::atomic<unsigned> sourceFetches{0};
  NativeCanonicalOnnxFetchers fetchers;
  fetchers.getArtifact = [&] (const ndn::Name& name) -> std::optional<ndn::Buffer> {
    if (name != rootName)
      return std::nullopt;
    rootFetches.fetch_add(1, std::memory_order_relaxed);
    return ndn::Buffer(rootPayload.data(), rootPayload.size());
  };
  fetchers.fetchEncryptedLargeData = [&] (
      const ndn::Name& name, const ndn::Name& service) -> std::optional<ndn::Buffer> {
    if (name != sourceName || service != ndn::Name("/LLM/Qwen"))
      return std::nullopt;
    sourceFetches.fetch_add(1, std::memory_order_relaxed);
    return ndn::Buffer(source.data(), source.size());
  };
  NativeCanonicalOnnxAssemblerOptions options;
  options.cacheDir = (std::filesystem::temp_directory_path() /
                      "di-provider-production-assembler").string();
  std::error_code cleanupError;
  std::filesystem::remove_all(options.cacheDir, cleanupError);
  options.providerIdentity = projection.provider;
  options.workerLocation = providerAssemblyWorker();
  options.signManifest = [] (const std::string& manifest) {
    return "di-provider-signature-" + providerAssemblyDigest(
      std::vector<std::uint8_t>(manifest.begin(), manifest.end()));
  };
  const auto prepared = prepareNativeCanonicalOnnxRole(fetchers, projection, options);
  BOOST_CHECK(std::filesystem::is_regular_file(prepared.path));
  BOOST_CHECK_EQUAL(rootFetches.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(sourceFetches.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(prepared.metadata.at("assembledFrom"),
                    "canonical-root-post-selection");
  BOOST_CHECK_EQUAL(prepared.metadata.at("modelManifestDigest"), rootDigest);
  BOOST_CHECK(!prepared.metadata.at("assembledModelDigest").empty());

  const auto sharedModel = std::filesystem::path(options.cacheDir) /
    "assembled-content" / prepared.metadata.at("assembledModelDigest").substr(7) /
    "model.onnx";
  BOOST_REQUIRE(std::filesystem::is_regular_file(sharedModel));
  BOOST_CHECK(std::filesystem::equivalent(sharedModel, prepared.path));

  // A new protected transport reference changes the certified root and recipe,
  // but identical validated model bytes still occupy the same physical file.
  auto secondRootText = rootText;
  const auto sourcePosition = secondRootText.find(sourceName.toUri());
  BOOST_REQUIRE(sourcePosition != std::string::npos);
  const auto secondSourceName = ndn::Name(sourceName).append("new-protection");
  secondRootText.replace(sourcePosition, sourceName.toUri().size(), secondSourceName.toUri());
  const std::vector<std::uint8_t> secondRoot(secondRootText.begin(), secondRootText.end());
  auto secondProjection = makeProviderAssemblyProjection(
    providerAssemblyDigest(secondRoot), profileDigest, sourceIdentity.graphDigest,
    sourceIdentity.initializerDigest);
  const auto secondRootName = ndn::Name(rootName).append("new-protection");
  secondProjection.canonicalArtifactName = secondRootName.toUri();
  auto secondFetchers = fetchers;
  secondFetchers.getArtifact = [=] (const ndn::Name& name) -> std::optional<ndn::Buffer> {
    if (name != secondRootName) return std::nullopt;
    return ndn::Buffer(secondRoot.data(), secondRoot.size());
  };
  secondFetchers.fetchEncryptedLargeData = [=] (
      const ndn::Name& name, const ndn::Name& service) -> std::optional<ndn::Buffer> {
    if (name != secondSourceName || service != ndn::Name("/LLM/Qwen"))
      return std::nullopt;
    return ndn::Buffer(source.data(), source.size());
  };
  const auto secondPrepared = prepareNativeCanonicalOnnxRole(
    secondFetchers, secondProjection, options);
  BOOST_CHECK_NE(prepared.path, secondPrepared.path);
  BOOST_CHECK_NE(prepared.metadata.at("modelManifestDigest"),
                 secondPrepared.metadata.at("modelManifestDigest"));
  BOOST_CHECK(std::filesystem::equivalent(prepared.path, secondPrepared.path));
  BOOST_CHECK(std::filesystem::equivalent(sharedModel, secondPrepared.path));

  auto concurrentOptions = options;
  concurrentOptions.cacheDir += "-shared-processes";
  std::filesystem::remove_all(concurrentOptions.cacheDir, cleanupError);
  const auto child = ::fork();
  BOOST_REQUIRE(child >= 0);
  if (child == 0) {
    try {
      prepareNativeCanonicalOnnxRole(fetchers, projection, concurrentOptions);
      ::_exit(0);
    }
    catch (...) { ::_exit(1); }
  }
  NativeModelRunnerSpec concurrentPrepared;
  try {
    concurrentPrepared = prepareNativeCanonicalOnnxRole(
      secondFetchers, secondProjection, concurrentOptions);
  }
  catch (...) {
    int childStatus = 0;
    while (::waitpid(child, &childStatus, 0) < 0 && errno == EINTR) {}
    throw;
  }
  int childStatus = 0;
  pid_t waited;
  do { waited = ::waitpid(child, &childStatus, 0); } while (waited < 0 && errno == EINTR);
  BOOST_REQUIRE_EQUAL(waited, child);
  BOOST_REQUIRE(WIFEXITED(childStatus));
  BOOST_REQUIRE_EQUAL(WEXITSTATUS(childStatus), 0);
  unsigned sharedPaths = 0;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(concurrentOptions.cacheDir)) {
    if (entry.path().filename() == "model.onnx") {
      BOOST_CHECK(std::filesystem::equivalent(entry.path(), concurrentPrepared.path));
      ++sharedPaths;
    }
  }
  BOOST_CHECK_EQUAL(sharedPaths, 3U);

  auto symlinkOptions = options;
  symlinkOptions.cacheDir += "-shared-symlink";
  std::filesystem::remove_all(symlinkOptions.cacheDir, cleanupError);
  std::filesystem::create_directories(symlinkOptions.cacheDir);
  std::filesystem::create_directory_symlink(
    std::filesystem::path(options.cacheDir) / "assembled-content",
    std::filesystem::path(symlinkOptions.cacheDir) / "assembled-content");
  BOOST_CHECK_EXCEPTION(
    prepareNativeCanonicalOnnxRole(fetchers, projection, symlinkOptions),
    std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()).find("SHARED_CACHE_PATH_INVALID") != std::string::npos;
    });

  {
    std::ofstream corrupt(sharedModel, std::ios::binary | std::ios::trunc);
    corrupt << "corrupted shared model";
  }
  BOOST_CHECK_THROW(
    prepareNativeCanonicalOnnxRole(secondFetchers, secondProjection, options),
    std::runtime_error);

  const auto missingCacheDir = options.cacheDir + "-missing-source";
  std::filesystem::remove_all(missingCacheDir, cleanupError);
  auto missingSource = fetchers;
  missingSource.fetchEncryptedLargeData = [] (
      const ndn::Name&, const ndn::Name&) -> std::optional<ndn::Buffer> {
    return std::nullopt;
  };
  auto missingOptions = options;
  missingOptions.cacheDir = missingCacheDir;
  BOOST_CHECK_EXCEPTION(
    prepareNativeCanonicalOnnxRole(missingSource, projection, missingOptions),
    std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()).find("DI_CANONICAL_SOURCE_UNAVAILABLE") !=
             std::string::npos;
    });
  std::filesystem::remove_all(missingCacheDir, cleanupError);
  std::filesystem::remove_all(options.cacheDir, cleanupError);
}

BOOST_AUTO_TEST_CASE(EntryReadinessRequiresEveryChildOnTheSameBackendAndDevice)
{
  class ObservedChild final : public NativeModelRunner
  {
  public:
    std::optional<ExecutionEvidence> observation;

    std::optional<ExecutionEvidence> executionEvidenceSnapshot() const override
    {
      return observation;
    }

    std::map<std::string, TensorBundle> run(const RoleExecutionContext&) override
    {
      return {};
    }
  };
  auto first = std::make_shared<ObservedChild>();
  auto second = std::make_shared<ObservedChild>();
  ExecutionEvidence evidence;
  evidence.runnerKind = RunnerKind::OnnxRuntimeCpu;
  evidence.deviceKind = "cpu";
  evidence.deviceId = "0";
  evidence.realCompute = true;
  evidence.loadCompleted = true;
  evidence.warmupCompleted = true;
  const auto digest = "sha256:" + std::string(64, 'a');
  first->observation = evidence;
  first->observation->roles = {"first"};
  first->observation->artifactDigests = {{"first", digest}};
  NativeEntryRunner runner(
    {{"first", "unit", {"input"}, {"output"}}, {"second", "unit", {"input"}, {"output"}}},
    [&] (const NativeModelRunnerSpec& spec) { return spec.role == "first" ? first : second; },
    [] (const NativeSubgraphEntryContract& entry) {
      NativeModelRunnerSpec spec;
      spec.role = entry.entryId;
      return spec;
    });
  BOOST_CHECK(!runner.executionEvidenceSnapshot());
  second->observation = evidence;
  second->observation->roles = {"second"};
  second->observation->artifactDigests = {{"second", digest}};
  second->observation->deviceId = "1";
  BOOST_CHECK(!runner.executionEvidenceSnapshot());
  second->observation->deviceId = "0";
  second->observation->warmupCompleted = false;
  BOOST_CHECK(!runner.executionEvidenceSnapshot());
  second->observation->warmupSkippedUnrankedInput = true;
  const auto ready = runner.executionEvidenceSnapshot();
  BOOST_REQUIRE(ready);
  BOOST_CHECK_EQUAL(ready->artifactDigests.at("unit"), digest);
  BOOST_CHECK(ready->warmupSkippedUnrankedInput);
  second->observation->cpuFallbackUsed = true;
  BOOST_CHECK(!runner.executionEvidenceSnapshot());
}

BOOST_AUTO_TEST_CASE(ProviderArtifactCachePublishesMeasuredLoadForAssembledArtifacts)
{
  ProviderArtifactCache cache(ProviderArtifactCacheConfig{128 * 1024, 1,
                                                           std::chrono::milliseconds(2000)});
  const auto digest = [] (char fill) { return "sha256:" + std::string(64, fill); };
  NativeSelectionProjectionV3 projection;
  projection.provider = "/spec185/provider/load-observation";
  projection.requestId = "/spec185/provider/load-observation-request";
  projection.assembly.selectedRole = "/Backbone";
  projection.assembly.artifactDigest = digest('a');
  projection.assembly.modelManifestDigest = digest('b');
  projection.assembly.graphDigest = digest('c');
  projection.assembly.backend = "onnxruntime-cpu";
  projection.assembly.protectionEpoch = "epoch-1";
  projection.assembly.recipeDigest = digest('3');
  projection.assembly.backendAbi = "onnxruntime-cpu-v1";
  projection.assembly.precision = "float32";
  projection.assembly.quantization = "none";
  projection.assembly.maxSourceBytes = 8;
  projection.assembly.maxAssembledBytes = 8;
  NativeRequestControl control;
  control.requestId = projection.requestId;
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  const auto makeArtifact = [] (const NativeRequestControl&) {
    auto artifact = std::make_shared<PreparedProviderArtifact>();
    artifact->encryptedObjectName = "ciphertext/object";
    artifact->ciphertextDigest = "sha256:" + std::string(64, 'd');
    // The residency query only answers for the production artifact format.
    artifact->formatVersion = "ndnsf-di-native-assembled-artifact-v1";
    artifact->canonicalMetadataJson = "{\"schema\":\"test\"}";
    artifact->ciphertextBytes = 8;
    auto runner = std::make_shared<NativeModelRunnerSpec>();
    runner->role = "/Backbone";
    runner->kind = "immutable-template";
    return ProviderArtifactCache::BuildResult{std::move(artifact), std::move(runner)};
  };
  ProviderArtifactKey key;
  key.sourceDigest = digest('1');
  key.canonicalRootName = projection.canonicalArtifactName;
  key.canonicalRootDigest = projection.assembly.modelManifestDigest;
  key.canonicalGraphDigest = digest('2');
  key.role = "/Backbone";
  key.recipeDigest = projection.assembly.recipeDigest;
  key.backendAbi = "onnxruntime-cpu-v1";
  key.device = "cpu";
  key.precision = "float32";
  key.quantization = "none";
  key.layoutDigest = digest('4');
  key.artifactProfile = digest('5');
  key.securityDomain = projection.securityPolicySnapshotDigest;
  key.protectionEpoch = "epoch-1";
  key.protectionIdentity = projection.provider;
  auto lease = cache.acquireWithRunner(key, projection, control, makeArtifact);
  BOOST_REQUIRE(lease);

  NativeProviderResidencyIdentityV4 identity{
    projection.assembly.artifactDigest, projection.assembly.modelManifestDigest,
    projection.assembly.graphDigest, "/Backbone", 0, "onnxruntime-cpu", "epoch-1", {}};
  BOOST_REQUIRE(identity.isValid());
  const auto candidate = identity.candidateArtifact();
  const std::uint64_t capturedAtMs = 2'000'000;
  const std::uint64_t expiresAtMs = 2'100'000;

  // Without a measurement the row must stay unknown, so placement keeps its
  // documented fallback instead of pricing an unmeasured load.
  auto observed = cache.queryPlacementResidencyV4({candidate}, "boot-a",
                                                  capturedAtMs, expiresAtMs);
  BOOST_REQUIRE(observed.complete);
  BOOST_REQUIRE_EQUAL(observed.rows.size(), 1U);
  BOOST_CHECK_EQUAL(observed.rows.front().at("state").get<std::string>(), "ASSEMBLED");
  BOOST_CHECK(observed.rows.front().at("estimated_load_ms").is_null());

  cache.recordLoadObservation(identity, 12.5, capturedAtMs - 100'000, true);
  observed = cache.queryPlacementResidencyV4({candidate}, "boot-a",
                                             capturedAtMs, expiresAtMs);
  BOOST_REQUIRE_EQUAL(observed.rows.size(), 1U);
  BOOST_CHECK_CLOSE(observed.rows.front().at("estimated_load_ms").get<double>(), 12.5, 1e-9);

  // A creation that loaded nothing must not reprice the next load.
  cache.recordLoadObservation(identity, 0.4, capturedAtMs - 1'000, false);
  observed = cache.queryPlacementResidencyV4({candidate}, "boot-a",
                                             capturedAtMs, expiresAtMs);
  BOOST_REQUIRE_EQUAL(observed.rows.size(), 1U);
  BOOST_CHECK_CLOSE(observed.rows.front().at("estimated_load_ms").get<double>(), 12.5, 1e-9);

  // An observation older than the load-observation window is unknown again.
  cache.recordLoadObservation(identity, 7.0, capturedAtMs - 1'000'000, true);
  observed = cache.queryPlacementResidencyV4({candidate}, "boot-a",
                                             capturedAtMs, expiresAtMs);
  BOOST_REQUIRE_EQUAL(observed.rows.size(), 1U);
  BOOST_CHECK(observed.rows.front().at("estimated_load_ms").is_null());

  BOOST_CHECK_THROW(cache.recordLoadObservation(identity, -1.0, capturedAtMs, true),
                    std::invalid_argument);
  BOOST_CHECK_THROW(cache.recordLoadObservation(identity, 1.0, 0, true),
                    std::invalid_argument);
  NativeProviderResidencyIdentityV4 invalidIdentity = identity;
  invalidIdentity.artifactDigest = "not-a-digest";
  BOOST_CHECK_THROW(cache.recordLoadObservation(invalidIdentity, 1.0, capturedAtMs, true),
                    std::invalid_argument);
  lease = ProviderArtifactLease{};
}

BOOST_AUTO_TEST_CASE(ProviderArtifactCachePinsEvictsAndSeparatesIdentity)
{
  ProviderArtifactCache cache(ProviderArtifactCacheConfig{128 * 1024, 1,
                                                           std::chrono::milliseconds(2000)});
  NativeSelectionProjectionV3 projection;
  projection.provider = "/spec185/provider/cache";
  projection.requestId = "/spec185/provider/cache-request";
  projection.assembly.selectedRole = "/Backbone";
  projection.assembly.recipeDigest = "sha256:" + std::string(64, '3');
  projection.assembly.backendAbi = "onnxruntime-cpu-v1";
  projection.assembly.precision = "float32";
  projection.assembly.quantization = "none";
  projection.assembly.protectionEpoch = "epoch-1";
  projection.assembly.maxSourceBytes = 8;
  projection.assembly.maxAssembledBytes = 8;
  NativeRequestControl control;
  control.requestId = projection.requestId;
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  std::atomic<unsigned> builds{0};
  const auto makeArtifact = [&] (const NativeRequestControl&) {
    builds.fetch_add(1, std::memory_order_relaxed);
    auto artifact = std::make_shared<PreparedProviderArtifact>();
    artifact->encryptedObjectName = "ciphertext/object";
    artifact->ciphertextDigest = "sha256:" + std::string(64, 'a');
    artifact->formatVersion = "test-v1";
    artifact->canonicalMetadataJson = "{\"schema\":\"test\"}";
    artifact->ciphertextBytes = 8;
    auto runner = std::make_shared<NativeModelRunnerSpec>();
    runner->role = "/Backbone";
    runner->kind = "immutable-template";
    return ProviderArtifactCache::BuildResult{std::move(artifact), std::move(runner)};
  };
  ProviderArtifactKey key;
  key.sourceDigest = "sha256:" + std::string(64, '1');
  key.canonicalGraphDigest = "sha256:" + std::string(64, '2');
  key.role = "/Backbone";
  key.recipeDigest = projection.assembly.recipeDigest;
  key.backendAbi = "onnxruntime-cpu-v1";
  key.device = "cpu";
  key.precision = "float32";
  key.quantization = "none";
  key.layoutDigest = "sha256:" + std::string(64, '4');
  key.artifactProfile = "sha256:" + std::string(64, '5');
  key.securityDomain = projection.securityPolicySnapshotDigest;
  key.protectionEpoch = "epoch-1";
  key.protectionIdentity = projection.provider;
  auto differentStoredKey = key;
  differentStoredKey.storedModelIdentity = "sha256:" + std::string(64, 'f');
  BOOST_CHECK_NE(key.canonicalKey(), differentStoredKey.canonicalKey());

  auto first = cache.acquireWithRunner(key, projection, control, makeArtifact);
  BOOST_REQUIRE(first);
  BOOST_CHECK(!first.cacheHit());
  auto second = cache.acquireWithRunner(key, projection, control, makeArtifact);
  BOOST_REQUIRE(second);
  BOOST_CHECK(second.cacheHit());
  BOOST_CHECK_EQUAL(builds.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 2U);
  BOOST_CHECK(second.runnerSpec());
  BOOST_CHECK_EQUAL(second.runnerSpec()->role, "/Backbone");

  auto otherRole = key;
  otherRole.role = "/Head";
  auto otherProjection = projection;
  otherProjection.assembly.selectedRole = "/Head";
  BOOST_CHECK_EXCEPTION(cache.acquireWithRunner(otherRole, otherProjection, control, makeArtifact),
                        std::runtime_error,
                        [] (const std::runtime_error& error) {
                          return std::string(error.what()).find("CACHE_BUDGET_EXCEEDED") !=
                                 std::string::npos;
                        });
  second = {};
  first = {};
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 0U);
  auto replacement = cache.acquireWithRunner(otherRole, otherProjection, control, makeArtifact);
  BOOST_REQUIRE(replacement);
  BOOST_CHECK(!replacement.cacheHit());
  BOOST_CHECK_EQUAL(builds.load(std::memory_order_relaxed), 2U);
  replacement = {};
  auto stepped = projection;
  NativeExecutionStepSpec step;
  step.stepId = "only-step";
  step.unitId = key.role;
  step.operation = "CALL_SUBGRAPH";
  step.artifactEntry = "first-entry";
  stepped.plan.steps = {step};
  auto firstStep = cache.acquireWithRunner(key, stepped, control, makeArtifact);
  BOOST_REQUIRE(firstStep);
  BOOST_CHECK(!firstStep.cacheHit());
  firstStep = {};
  auto sameStep = cache.acquireWithRunner(key, stepped, control, makeArtifact);
  BOOST_REQUIRE(sameStep);
  BOOST_CHECK(sameStep.cacheHit());
  sameStep = {};
  stepped.plan.steps.front().artifactEntry = "second-entry";
  auto secondStep = cache.acquireWithRunner(key, stepped, control, makeArtifact);
  BOOST_REQUIRE(secondStep);
  // artifactEntry is a plan-owned rebinding target: the cache keeps one
  // immutable artifact and the current plan supplies the entry id, so changing
  // only that id must still hit (nativeRoleStepContractDigest clears it).
  BOOST_CHECK(secondStep.cacheHit());
  secondStep = {};
  cache.invalidate(key, stepped);
  auto invalidatedStep = cache.acquireWithRunner(key, stepped, control, makeArtifact);
  BOOST_REQUIRE(invalidatedStep);
  BOOST_CHECK(!invalidatedStep.cacheHit());
  invalidatedStep = {};
  cache.stop();
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 0U);
  BOOST_CHECK_EXCEPTION(cache.acquireWithRunner(key, projection, control, makeArtifact),
                        std::runtime_error,
                        [] (const std::runtime_error& error) {
                          return std::string(error.what()).find("RUNTIME_CLOSED") !=
                                 std::string::npos;
                        });
}

BOOST_AUTO_TEST_CASE(StoredModelObjectKeyLeaseAuthenticatesAndBindsCacheIdentity)
{
  const ndn::Name producer("/spec222/model-owner");
  NativeStoredModelReference publication{producer, ndn::Name("/spec222/repo"),
    ndn::Name("/spec222/model-owner/publication/root"),
    "sha256:" + std::string(64, 'a')};
  const ndn::Name objectName("/spec222/model-owner/publication/objects/model");
  const std::vector<std::uint8_t> masterKey(32, 0x42);
  const std::vector<std::uint8_t> plaintext{'m', 'o', 'd', 'e', 'l'};
  NativeStoredModelObject object;
  const auto ciphertext = nativeSealStoredModelObject(
    masterKey, producer, objectName, plaintext, object);
  const NativeStoredModelIndexedObject indexed{object, 4096};

  NativeStoredModelObjectKeyLease correct(publication, ndn::Name("/spec222/repo-provider"));
  BOOST_CHECK_EQUAL(correct.forwardingHint(), ndn::Name("/spec222/repo-provider"));
  BOOST_CHECK_THROW(NativeStoredModelObjectKeyLease(publication, ndn::Name{}),
                    std::invalid_argument);
  BOOST_CHECK_THROW(NativeStoredModelObjectKeyLease(publication, publication.producer),
                    std::invalid_argument);
  correct.add(indexed, nativeStoredModelObjectKey(masterKey, producer, objectName));
  correct.finalize();
  BOOST_CHECK(correct.contains(objectName));
  BOOST_CHECK_EQUAL(correct.cacheIdentity().size(), 71U);
  BOOST_CHECK_EQUAL(correct.cacheIdentity().substr(0, 7), "sha256:");
  BOOST_CHECK(correct.open(objectName, ciphertext) == plaintext);

  NativeStoredModelObjectKeyLease wrongKey(publication, ndn::Name("/spec222/repo-provider"));
  wrongKey.add(indexed, std::vector<std::uint8_t>(32, 0x24));
  wrongKey.finalize();
  BOOST_CHECK_NE(wrongKey.cacheIdentity(), correct.cacheIdentity());
  BOOST_CHECK_THROW(wrongKey.open(objectName, ciphertext), std::runtime_error);

  auto corrupted = ciphertext;
  corrupted.back() ^= 1;
  BOOST_CHECK_THROW(correct.open(objectName, corrupted), std::runtime_error);

  auto differentRoot = publication;
  differentRoot.rootWireDigest = "sha256:" + std::string(64, 'b');
  NativeStoredModelObjectKeyLease differentPublication(differentRoot,
    ndn::Name("/spec222/repo-provider"));
  differentPublication.add(indexed,
    nativeStoredModelObjectKey(masterKey, producer, objectName));
  differentPublication.finalize();
  BOOST_CHECK_NE(differentPublication.cacheIdentity(), correct.cacheIdentity());
}

BOOST_AUTO_TEST_CASE(StoredModelKeyFingerprintUsesBinaryNameOrderAndCompleteCommitments)
{
  const ndn::Name producer("/spec222/model-owner");
  const NativeStoredModelReference publication{producer, ndn::Name("/spec222/repo"),
    ndn::Name("/spec222/model-owner/publication/root"), zeroDigest('a')};
  const NativeStoredModelIndexedObject shortName{
    {ndn::Name("/spec222/model-owner/b"), zeroDigest('1'), zeroDigest('2'), 5, 33}, 4096};
  const NativeStoredModelIndexedObject longName{
    {ndn::Name("/spec222/model-owner/aa"), zeroDigest('3'), zeroDigest('4'), 6, 34}, 4096};
  const std::vector<std::uint8_t> shortKey(32, 0x42);
  const std::vector<std::uint8_t> longKey(32, 0x43);
  BOOST_REQUIRE(longName.object.name.toUri() < shortName.object.name.toUri());
  const auto& shortWire = shortName.object.name.wireEncode();
  const auto& longWire = longName.object.name.wireEncode();
  BOOST_REQUIRE(std::vector<std::uint8_t>(shortWire.begin(), shortWire.end()) <
    std::vector<std::uint8_t>(longWire.begin(), longWire.end()));

  NativeStoredModelObjectKeyLease lease(publication, ndn::Name("/spec222/repo-provider"));
  lease.add(longName, longKey);
  lease.add(shortName, shortKey);
  lease.finalize();
  const auto expectedRow = [] (const NativeStoredModelIndexedObject& indexed,
                               const std::vector<std::uint8_t>& key) {
    return NativeJson{{"name", indexed.object.name.toUri(ndn::name::UriFormat::CANONICAL)},
      {"plaintextDigest", indexed.object.plaintextDigest},
      {"ciphertextDigest", indexed.object.ciphertextDigest},
      {"plaintextBytes", indexed.object.plaintextBytes},
      {"ciphertextBytes", indexed.object.ciphertextBytes},
      {"segmentBytes", indexed.segmentBytes}, {"keyDigest", providerAssemblyDigest(key)}};
  };
  // The explicit short-then-long sequence is the wire order, opposite to URI order.
  const auto expected = NativeJson{{"schema", "ndnsf-di-stored-model-cache-identity-v1"},
    {"publication", NativeJson{
      {"producer", publication.producer.toUri(ndn::name::UriFormat::CANONICAL)},
      {"repository", publication.repository.toUri(ndn::name::UriFormat::CANONICAL)},
      {"rootName", publication.rootName.toUri(ndn::name::UriFormat::CANONICAL)},
      {"rootWireDigest", publication.rootWireDigest}}},
    {"objects", NativeJson::array({expectedRow(shortName, shortKey),
                                 expectedRow(longName, longKey)})}};
  BOOST_CHECK_EQUAL(lease.cacheIdentity(), nativePlanningDigest(nativeCanonicalJson(expected)));
  NativeStoredModelObjectKeyLease reverse(publication, ndn::Name("/spec222/repo-provider/other"));
  reverse.add(shortName, shortKey);
  reverse.add(longName, longKey);
  reverse.finalize();
  BOOST_CHECK_EQUAL(reverse.cacheIdentity(), lease.cacheIdentity());
  for (int mutation = 0; mutation < 2; ++mutation) {
    auto changed = shortName;
    if (mutation == 0) {
      ++changed.object.plaintextBytes;
      ++changed.object.ciphertextBytes;
    }
    else {
      changed.segmentBytes = 2048;
    }
    NativeStoredModelObjectKeyLease different(publication, ndn::Name("/spec222/repo-provider"));
    different.add(changed, shortKey);
    different.add(longName, longKey);
    different.finalize();
    BOOST_CHECK_NE(different.cacheIdentity(), lease.cacheIdentity());
  }
}

BOOST_AUTO_TEST_CASE(ProviderArtifactKeyBuilderCarriesStoredAdmissionIdentity)
{
  NativeSelectionProjectionV3 projection;
  projection.provider = "/spec222/provider";
  projection.canonicalArtifactName = "/spec222/repo/root";
  projection.securityPolicySnapshotDigest = "sha256:" + std::string(64, 'a');
  projection.storedModelCacheIdentity = "sha256:" + std::string(64, 'b');
  auto& role = projection.assembly;
  role.modelManifestDigest = "sha256:" + std::string(64, 'c');
  role.canonicalInitializerDigest = "sha256:" + std::string(64, 'd');
  role.graphDigest = "sha256:" + std::string(64, 'e');
  role.selectedRole = "/Backbone";
  role.artifactDigest = "sha256:" + std::string(64, 'f');
  role.recipeDigest = "sha256:" + std::string(64, '1');
  role.backendAbi = "onnxruntime-cpu-v1";
  role.deviceSet = {"cpu"};
  role.precision = "float32";
  role.quantization = "none";
  role.layout = "canonical";
  role.artifactProfileDigest = "sha256:" + std::string(64, '2');
  role.protectionEpoch = "epoch-1";

  const auto key = nativeProviderArtifactKey(projection, projection.provider,
    projection.canonicalArtifactName, role.modelManifestDigest);
  BOOST_CHECK_EQUAL(key.storedModelIdentity, projection.storedModelCacheIdentity);

  auto otherProjection = projection;
  otherProjection.storedModelCacheIdentity = "sha256:" + std::string(64, '3');
  const auto otherKey = nativeProviderArtifactKey(otherProjection, projection.provider,
    otherProjection.canonicalArtifactName, role.modelManifestDigest);
  BOOST_CHECK_NE(key.canonicalKey(), otherKey.canonicalKey());

  auto ordinaryProjection = projection;
  ordinaryProjection.storedModelCacheIdentity.clear();
  const auto ordinaryKey = nativeProviderArtifactKey(ordinaryProjection,
    projection.provider, ordinaryProjection.canonicalArtifactName,
    role.modelManifestDigest);
  BOOST_CHECK(ordinaryKey.storedModelIdentity.empty());
  BOOST_CHECK_NE(key.canonicalKey(), ordinaryKey.canonicalKey());
}

BOOST_AUTO_TEST_CASE(StoredModelKeyTableCountLimitRejectsBeforePublication)
{
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment;
  environment.bootstrap();
  const ndn::Name producer("/spec222/model-owner");
  const ndn::Name repository("/spec222/repo");
  const ndn::Name rootName("/spec222/model-owner/publication/root");
  const auto digest = std::string("sha256:") + std::string(64, 'a');
  auto index = std::make_shared<NativeModelObjectKeyIndexV1>();
  index->storedPublication = NativeStoredModelReference{
    producer, repository, rootName, digest};
  const std::vector<ndn::Name> metadataNames{
    rootName,
    ndn::Name("/spec222/model-owner/publication/manifest"),
    ndn::Name("/spec222/model-owner/publication/receipt")};
  const auto addObject = [&] (const ndn::Name& name) {
    NativeStoredModelIndexedObject indexed;
    indexed.object.name = name;
    indexed.object.plaintextDigest = digest;
    indexed.object.ciphertextDigest = digest;
    indexed.object.plaintextBytes = 1;
    indexed.object.ciphertextBytes = 29;
    indexed.segmentBytes = 4096;
    index->storedObjectsByName.emplace(
      name.toUri(ndn::name::UriFormat::CANONICAL), std::move(indexed));
  };
  for (const auto& name : metadataNames) {
    const auto canonical = name.toUri(ndn::name::UriFormat::CANONICAL);
    index->providerAssemblyMetadataNames.insert(canonical);
    addObject(name);
  }
  index->templatePayloadIds.insert("bundle-0");
  for (std::uint64_t number = 0; number < 4094; ++number) {
    const auto payload = "bundle-" + std::to_string(number);
    const auto name = ndn::Name("/spec222/model-owner/publication/objects")
      .append(payload);
    const auto canonical = name.toUri(ndn::name::UriFormat::CANONICAL);
    index->payloadIdsByDataName[canonical].insert(payload);
    index->payloadIdsByNode[0].insert(payload);
    addObject(name);
  }
  BOOST_REQUIRE_EQUAL(nativeSelectModelObjectKeyDataNames(*index, {0}).size(), 4097U);

  const ndn::Name provider = environment.provider().getName();
  const ndn::Name requestId("/spec222/key-table-bound");
  const auto projectionWire = providerProjection(provider, requestId, digest, digest,
    "spec222-protected-v1", "/spec222/grant/key-table-bound", digest);
  std::istringstream projectionInput(projectionWire);
  auto projection = nativeSelectionProjectionV3FromJson(projectionInput, "/Backbone");
  projection.plan.modelName = "key-table-bound-model";
  const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
  BOOST_REQUIRE(fixed);

  NativeArtifactBinding artifacts;
  artifacts.modelObjectKeyIndex = index;
  NativeStoredModelHandle handle;
  handle.producer = producer;
  handle.repository = repository;
  handle.rootName = rootName;
  handle.rootWireDigest = digest;
  handle.masterKey.assign(32, 0x42);
  auto user = std::shared_ptr<ServiceUser>(&environment.user(), [] (ServiceUser*) {});
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  NativeRequestControl control{requestId.toUri(), 1,
    std::chrono::steady_clock::now() + std::chrono::seconds(10),
    [cancelled] { return cancelled->load(std::memory_order_relaxed); }};
  const auto contentName = nativeCapsuleContentName(projection, *fixed, true);
  const auto expectedName = contentName.contentPrefix(
    environment.user().getName(), digest.substr(7));
  const auto expectedDataPrefix = expectedName;
  std::atomic<unsigned> publications{0};
  const auto publicationObserver = environment.userFace().onSendData.connect(
    [&] (const ndn::Data& data) {
      if (expectedDataPrefix.isPrefixOf(data.getName()))
        publications.fetch_add(1, std::memory_order_relaxed);
    });

  NativeRecipientKeyMaterialV1 recipient;
  recipient.certificateName = ndn::Name("/spec222/provider/KEY/offer/ID-CERT/0");
  recipient.publicKeyDigest = digest;
  recipient.publicKey.assign(32, 0);
  BOOST_CHECK_EXCEPTION(nativePublishStoredModelObjectKeys(user,
    "/Inference/Spec222StoredKeyTable", artifacts, handle, ndn::Name("/spec222/repo-provider"),
    projection, *fixed,
    recipient, "spec222-provider-boot", projection.deadlineMs - 1, control),
    std::invalid_argument, [] (const std::invalid_argument& error) {
      return std::string(error.what()) == "DI_MODEL_OBJECT_KEYS_INVALID";
    });
  BOOST_CHECK_EQUAL(publications.load(std::memory_order_relaxed), 0U);

  // Calibrate only fixed-size capsule fields; random hex values and AAD hashes
  // do not change JSON length. Row bytes fit exactly, but the complete table
  // must exceed the cap once its context, retrieval and array framing are added.
  const auto certificate = environment.keyChain().getPib().getIdentity(provider)
    .getDefaultKey().getDefaultCertificate();
  const auto publicKey = certificate.getPublicKey();
  recipient.certificateName = certificate.getName();
  recipient.publicKey.assign(publicKey.begin(), publicKey.end());
  recipient.publicKeyDigest = nativePlanningDigest(publicKey.data(), publicKey.size());
  const std::vector<std::uint8_t> calibrationKey(32, 0x42);
  const auto capsule = ndn_service_framework::encryptRecipientAssignment(
    ndn::span<const std::uint8_t>(calibrationKey.data(), calibrationKey.size()),
    ndn::span<const std::uint8_t>(publicKey.data(), publicKey.size()),
    provider, recipient.certificateName, {});
  const auto rowSize = [&] (const ndn::Name& name) {
    return nativeCanonicalJson(NativeJson{
      {"object", NativeJson{
        {"name", name.toUri(ndn::name::UriFormat::CANONICAL)},
        {"plaintextDigest", digest}, {"ciphertextDigest", digest},
        {"plaintextBytes", 1}, {"ciphertextBytes", 29}, {"segmentBytes", 4096}}},
      {"capsule", capsule.getFields()}}).size();
  };
  index->storedObjectsByName.clear();
  index->payloadIdsByDataName.clear();
  index->payloadIdsByNode.clear();
  std::size_t baseRowBytes = 0;
  for (const auto& name : metadataNames) {
    addObject(name);
    baseRowBytes += rowSize(name);
  }
  constexpr std::size_t PAYLOAD_COUNT = 2000;
  constexpr std::size_t TABLE_CAP = 4U << 20;
  const ndn::Name objectPrefix("/spec222/model-owner/publication/objects");
  for (std::size_t i = 0; i < PAYLOAD_COUNT; ++i)
    baseRowBytes += rowSize(ndn::Name(objectPrefix).append("bundle-" + std::to_string(i)));
  BOOST_REQUIRE_LT(baseRowBytes, TABLE_CAP);
  const auto paddingBytes = TABLE_CAP - baseRowBytes;
  std::size_t actualRowBytes = 0;
  ndn::Name longestObjectName;
  std::size_t longestNameBytes = 0;
  for (const auto& name : metadataNames)
    actualRowBytes += rowSize(name);
  for (std::size_t i = 0; i < PAYLOAD_COUNT; ++i) {
    const auto payload = "bundle-" + std::to_string(i);
    const auto padding = paddingBytes / PAYLOAD_COUNT + (i < paddingBytes % PAYLOAD_COUNT ? 1 : 0);
    const auto name = ndn::Name(objectPrefix).append(payload + std::string(padding, 'x'));
    const auto canonical = name.toUri(ndn::name::UriFormat::CANONICAL);
    BOOST_REQUIRE_LE(canonical.size(), 4096U);
    if (canonical.size() > longestNameBytes) {
      longestNameBytes = canonical.size();
      longestObjectName = name;
    }
    addObject(name);
    index->payloadIdsByDataName[canonical].insert(payload);
    index->payloadIdsByNode[0].insert(payload);
    actualRowBytes += rowSize(name);
  }
  BOOST_REQUIRE_EQUAL(actualRowBytes, TABLE_CAP);
  BOOST_REQUIRE_EQUAL(nativeStoredModelObjectKey(handle.masterKey, producer,
                                                longestObjectName).size(), 32U);
  BOOST_REQUIRE_EQUAL(nativeSelectModelObjectKeyDataNames(*index, {0}).size(), PAYLOAD_COUNT + 3);
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  BOOST_CHECK_EXCEPTION(nativePublishStoredModelObjectKeys(user,
    "/Inference/Spec222StoredKeyTable", artifacts, handle, ndn::Name("/spec222/repo-provider"),
    projection, *fixed, recipient, "spec222-provider-boot", projection.deadlineMs - 1, control),
    std::invalid_argument, [] (const std::invalid_argument& error) {
      return std::string(error.what()) == "DI_MODEL_OBJECT_KEYS_TABLE_TOO_LARGE";
    });
  BOOST_CHECK_EQUAL(publications.load(std::memory_order_relaxed), 0U);
}

BOOST_AUTO_TEST_CASE(StoredModelObjectKeySelectionFollowsAssignedBundleClosure)
{
  const ndn::Name producer("/spec222/model-owner");
  const auto canonicalName = [] (const std::string& name) {
    return ndn::Name(name).toUri(ndn::name::UriFormat::CANONICAL);
  };
  NativeModelObjectKeyIndexV1 index;
  index.storedPublication = NativeStoredModelReference{producer,
    ndn::Name("/spec222/repo"), ndn::Name("/spec222/model-owner/publication/root"),
    "sha256:" + std::string(64, 'a')};
  const std::string root = canonicalName("/spec222/model-owner/publication/root");
  const std::string manifest = canonicalName(
    "/spec222/model-owner/publication/material-manifest");
  const std::string receipt = canonicalName(
    "/spec222/model-owner/publication/material-receipt");
  const std::string prepared = canonicalName(
    "/spec222/model-owner/publication/prepared-metadata");
  const std::string catalog = canonicalName("/spec222/model-owner/publication/catalog");
  const std::string bundleA = canonicalName(
    "/spec222/model-owner/publication/objects/bundle-a");
  const std::string bundleB = canonicalName(
    "/spec222/model-owner/publication/objects/bundle-b");
  const std::string bundleC = canonicalName(
    "/spec222/model-owner/publication/objects/bundle-c");
  index.providerAssemblyMetadataNames = {root, manifest, receipt};
  index.nonProviderObjectNames = {prepared, catalog};
  index.templatePayloadIds = {"shared-initializer"};
  index.payloadIdsByDataName = {{bundleA, {"shared-initializer"}},
    {bundleB, {"node-a"}}, {bundleC, {"node-b"}}};
  index.payloadIdsByNode = {{4, {"node-a"}}, {7, {"node-b"}}};
  for (const auto& name : {root, manifest, receipt, prepared, catalog,
                           bundleA, bundleB, bundleC}) {
    NativeStoredModelIndexedObject object;
    object.object.name = ndn::Name(name);
    object.object.plaintextDigest = "sha256:" + std::string(64, '1');
    object.object.ciphertextDigest = "sha256:" + std::string(64, '2');
    object.object.plaintextBytes = 1;
    object.object.ciphertextBytes = 29;
    object.segmentBytes = 4096;
    index.storedObjectsByName.emplace(name, std::move(object));
  }

  const auto selected = nativeSelectModelObjectKeyDataNames(index, {4});
  BOOST_CHECK_EQUAL(selected.size(), 5U);
  BOOST_CHECK(selected.count(root) == 1);
  BOOST_CHECK(selected.count(manifest) == 1);
  BOOST_CHECK(selected.count(receipt) == 1);
  BOOST_CHECK(selected.count(bundleA) == 1);
  BOOST_CHECK(selected.count(bundleB) == 1);
  BOOST_CHECK(selected.count(bundleC) == 0);
  BOOST_CHECK(selected.count(prepared) == 0);
  BOOST_CHECK(selected.count(catalog) == 0);

  auto crossingBundle = index;
  crossingBundle.payloadIdsByDataName.erase(bundleC);
  crossingBundle.payloadIdsByDataName[bundleA].insert("node-b");
  BOOST_CHECK_THROW(nativeSelectModelObjectKeyDataNames(crossingBundle, {4}),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(StoredModelKeyTableReferencesSurviveSelectionRoundTrip)
{
  const auto digest = "sha256:" + std::string(64, 'a');
  const auto context = NativeJson{{"schema", "ndnsf-di-model-object-key-context-v1"},
    {"requestId", "/spec222/request"}, {"attempt", 1}};
  for (const auto* schema : {"ndnsf-di-model-object-keys-reference-v1",
                             "ndnsf-di-stored-model-object-keys-reference-v1"}) {
    const auto source = providerProjection(ndn::Name("/spec222/provider"),
      ndn::Name("/spec222/request"), digest, digest);
    std::istringstream sourceStream(source);
    auto projection = nativeSelectionProjectionV3FromJson(sourceStream, "/Backbone");
    projection.modelObjectKeys = NativeJson{{"schema", schema},
      {"dataName", "/spec222/model-owner/NDNSF/LARGE-DATA/table"},
      {"plaintextDigest", digest}, {"plaintextBytes", 1024}, {"context", context}};
    const auto wire = nativeSelectionProjectionV3ToJson(projection);
    std::istringstream input(wire);
    const auto decoded = nativeSelectionProjectionV3FromJson(
      input, projection.assembly.selectedRole);
    BOOST_REQUIRE(decoded.modelObjectKeys);
    BOOST_CHECK_EQUAL(nativeCanonicalJson(*decoded.modelObjectKeys),
                      nativeCanonicalJson(*projection.modelObjectKeys));
  }
}

BOOST_AUTO_TEST_CASE(ProtectedArtifactCacheColdHitBindsGrantAndRetainsCiphertext)
{
  ProviderArtifactCache cache(ProviderArtifactCacheConfig{128 * 1024, 2,
                                                           std::chrono::milliseconds(2000)});
  NativeSelectionProjectionV3 projection;
  projection.provider = "/spec185/provider/protected-cache";
  projection.requestId = "/spec185/provider/protected-cache-request";
  projection.hasGrantBinding = true;
  projection.grantName = "/spec185/grant/epoch-1";
  projection.grantDigest = "sha256:" + std::string(64, 'a');
  projection.canonicalArtifactName = "/spec185/protected/root";
  projection.assembly.selectedRole = "/Backbone";
  projection.assembly.modelManifestDigest = "sha256:" + std::string(64, 'b');
  projection.assembly.recipeDigest = "sha256:" + std::string(64, 'c');
  projection.assembly.backendAbi = "onnxruntime-cpu-v1";
  projection.assembly.precision = "float32";
  projection.assembly.quantization = "none";
  projection.assembly.protectionEpoch = "epoch-1";
  projection.assembly.maxSourceBytes = 8;
  projection.assembly.maxAssembledBytes = 8;
  projection.deadlineMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()) + 60'000;
  NativeRequestControl control;
  control.requestId = projection.requestId;
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  ProviderArtifactKey key;
  key.sourceDigest = "sha256:" + std::string(64, 'd');
  key.canonicalSourceName = "/spec185/protected/source";
  key.canonicalRootName = projection.canonicalArtifactName;
  key.canonicalRootDigest = projection.assembly.modelManifestDigest;
  key.canonicalGraphDigest = "sha256:" + std::string(64, 'e');
  key.role = projection.assembly.selectedRole;
  key.recipeDigest = projection.assembly.recipeDigest;
  key.backendAbi = projection.assembly.backendAbi;
  key.device = "cpu";
  key.precision = projection.assembly.precision;
  key.quantization = projection.assembly.quantization;
  key.protectionEpoch = projection.assembly.protectionEpoch;
  key.protectionIdentity = projection.provider + "|" + projection.grantName + "|" +
    projection.grantDigest;
  std::atomic<unsigned> builds{0};
  const auto build = [&] (const NativeRequestControl&) {
    builds.fetch_add(1, std::memory_order_relaxed);
    auto artifact = std::make_shared<PreparedProviderArtifact>();
    artifact->encryptedObjectName = "protected-ciphertext";
    artifact->ciphertextDigest = "sha256:" + std::string(64, 'f');
    artifact->formatVersion = "test-protected-v1";
    artifact->canonicalMetadataJson = "{\"schema\":\"protected\"}";
    artifact->ciphertext = std::make_shared<const std::vector<std::uint8_t>>(
      std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6, 7, 8});
    artifact->ciphertextBytes = artifact->ciphertext->size();
    auto runner = std::make_shared<NativeModelRunnerSpec>();
    runner->role = projection.assembly.selectedRole;
    runner->kind = "protected-template";
    runner->backend = projection.assembly.backend;
    runner->path = "/must-not-be-cached/plaintext.onnx";
    return ProviderArtifactCache::BuildResult{std::move(artifact), std::move(runner)};
  };
  auto cold = cache.acquireWithRunner(key, projection, control, build);
  BOOST_REQUIRE(cold);
  BOOST_CHECK(!cold.cacheHit());
  BOOST_CHECK(cold->ciphertext);
  auto hot = cache.acquireWithRunner(key, projection, control, build);
  BOOST_REQUIRE(hot);
  BOOST_CHECK(hot.cacheHit());
  BOOST_CHECK(hot.runnerSpec());
  BOOST_CHECK(hot.runnerSpec()->path.empty());
  BOOST_CHECK_EQUAL(builds.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(cache.counters().templateHits, 1U);

  auto wrongGrant = projection;
  wrongGrant.grantDigest = "sha256:" + std::string(64, '1');
  BOOST_CHECK_EXCEPTION(cache.acquireWithRunner(key, wrongGrant, control, build),
                        std::runtime_error,
                        [] (const std::runtime_error& error) {
                          return std::string(error.what()).find("KEY_MISMATCH") !=
                                 std::string::npos;
                        });
  auto nextEpoch = projection;
  nextEpoch.assembly.protectionEpoch = "epoch-2";
  auto nextKey = key;
  nextKey.protectionEpoch = "epoch-2";
  auto next = cache.acquireWithRunner(nextKey, nextEpoch, control, build);
  BOOST_REQUIRE(next);
  BOOST_CHECK(!next.cacheHit());
  BOOST_CHECK_EQUAL(builds.load(std::memory_order_relaxed), 2U);
  hot = {};
  cold = {};
  next = {};
  cache.stop();
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 0U);
}

BOOST_AUTO_TEST_CASE(ProtectedArtifactCacheSeparatesIndependentGrantIdentities)
{
  const auto grantOne = std::string("sha256:") + std::string(64, 'a');
  const auto grantTwo = std::string("sha256:") + std::string(64, 'b');
  std::istringstream projectionInput(providerProjection(
    ndn::Name("/spec185/provider/cache-grant"),
    ndn::Name("/spec185/provider/cache-grant-request"),
    std::string("sha256:") + std::string(64, '1'),
    std::string("sha256:") + std::string(64, '2'),
    "epoch-1", "/spec185/grant/one", grantOne));
  auto projection = nativeSelectionProjectionV3FromJson(projectionInput, "/Backbone");
  projection.canonicalArtifactName = "/spec185/cache-grant/root";

  ProviderArtifactCache cache(ProviderArtifactCacheConfig{128 * 1024, 3,
                                                           std::chrono::milliseconds(2000)});
  NativeRequestControl control;
  control.requestId = projection.requestId;
  control.attempt = projection.attempt;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  ProviderArtifactKey key;
  key.sourceDigest = "sha256:" + std::string(64, '3');
  key.canonicalSourceName = "/spec185/cache-grant/source";
  key.canonicalRootName = projection.canonicalArtifactName;
  key.canonicalRootDigest = projection.assembly.modelManifestDigest;
  key.canonicalGraphDigest = projection.assembly.graphDigest;
  key.role = projection.assembly.selectedRole;
  key.candidateDigest = projection.offerDigest;
  key.recipeDigest = projection.assembly.recipeDigest;
  key.backendAbi = projection.assembly.backendAbi;
  key.device = "cpu";
  key.precision = projection.assembly.precision;
  key.quantization = projection.assembly.quantization;
  key.layoutDigest = projection.assembly.layout;
  key.artifactProfile = projection.assembly.artifactProfileDigest;
  key.securityDomain = projection.securityPolicySnapshotDigest;
  key.protectionEpoch = projection.assembly.protectionEpoch;
  key.protectionIdentity = projection.provider + "|" + projection.grantName + "|" +
                           projection.grantDigest;
  std::atomic<unsigned> builds{0};
  const auto build = [&] (const NativeRequestControl&) {
    builds.fetch_add(1, std::memory_order_relaxed);
    auto artifact = std::make_shared<PreparedProviderArtifact>();
    artifact->encryptedObjectName = "protected-ciphertext";
    artifact->ciphertextDigest = "sha256:" + std::string(64, 'c');
    artifact->formatVersion = "test-protected-v1";
    artifact->canonicalMetadataJson = "{\"schema\":\"protected\"}";
    artifact->ciphertextBytes = 8;
    auto runner = std::make_shared<NativeModelRunnerSpec>();
    runner->role = projection.assembly.selectedRole;
    runner->kind = "protected-template";
    return ProviderArtifactCache::BuildResult{std::move(artifact), std::move(runner)};
  };

  auto first = cache.acquireWithRunner(key, projection, control, build);
  BOOST_REQUIRE(first);
  BOOST_CHECK(!first.cacheHit());
  auto sameGrant = cache.acquireWithRunner(key, projection, control, build);
  BOOST_REQUIRE(sameGrant);
  BOOST_CHECK(sameGrant.cacheHit());

  auto independent = projection;
  independent.grantName = "/spec185/grant/two";
  independent.grantDigest = grantTwo;
  auto independentKey = key;
  independentKey.protectionIdentity = independent.provider + "|" + independent.grantName +
                                      "|" + independent.grantDigest;
  auto second = cache.acquireWithRunner(independentKey, independent, control, build);
  BOOST_REQUIRE(second);
  BOOST_CHECK(!second.cacheHit());
  BOOST_CHECK_EQUAL(builds.load(std::memory_order_relaxed), 2U);
  BOOST_CHECK_EQUAL(cache.counters().templateHits, 1U);

  second = {};
  sameGrant = {};
  first = {};
  cache.stop();
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 0U);
}

BOOST_AUTO_TEST_CASE(ProductionAssemblerCacheColdHitUsesExactArtifact)
{
  const auto fixture = providerAssemblyFixture();
  BOOST_REQUIRE(!fixture.empty());
  const auto source = providerAssemblyRead(fixture);
  BOOST_REQUIRE(!source.empty());
  const auto sourceDigest = providerAssemblyDigest(source);
  const auto profileDigest = std::string("sha256:") + std::string(64, 'b');
  const auto sourceIdentity = providerAssemblySourceIdentity(source);
  const auto sourceName = ndn::Name("/spec185/provider/cache/source");
  const auto rootName = ndn::Name("/spec185/provider/cache/root");
  const auto rootText = std::string(
    "{\"artifactProfileDigest\":\"") + profileDigest +
    "\",\"metadata\":{\"canonicalSourceBytes\":" +
    std::to_string(source.size()) +
    ",\"canonicalSourceDataName\":\"" + sourceName.toUri() +
    "\",\"canonicalSourceDigest\":\"" + sourceDigest +
    "\"},\"modelIdentityDigest\":\"" +
    std::string("sha256:") + std::string(64, 'a') +
    "\",\"modelName\":\"spec175-tiny-causal-lm-v1\","
    "\"schema\":\"ndnsf-di-canonical-model-manifest-v1\","
    "\"state\":\"ACTIVE\"}";
  const std::vector<std::uint8_t> rootPayload(rootText.begin(), rootText.end());
  auto projection = makeProviderAssemblyProjection(
    providerAssemblyDigest(rootPayload), profileDigest, sourceIdentity.graphDigest,
    sourceIdentity.initializerDigest);
  projection.canonicalArtifactName = rootName.toUri();
  const auto cacheDir = (std::filesystem::temp_directory_path() /
                         "di-provider-assembler-cache").string();
  std::error_code cleanupError;
  std::filesystem::remove_all(cacheDir, cleanupError);
  NativeCanonicalOnnxFetchers fetchers;
  std::atomic<unsigned> sourceFetches{0};
  fetchers.getArtifact = [rootName, rootPayload] (const ndn::Name& name)
    -> std::optional<ndn::Buffer> {
    if (name != rootName)
      return std::nullopt;
    return ndn::Buffer(rootPayload.data(), rootPayload.size());
  };
  fetchers.fetchEncryptedLargeData = [sourceName, source, &sourceFetches] (
      const ndn::Name& name, const ndn::Name& service)
    -> std::optional<ndn::Buffer> {
    if (name != sourceName || service != ndn::Name("/LLM/Qwen"))
      return std::nullopt;
    sourceFetches.fetch_add(1, std::memory_order_relaxed);
    return ndn::Buffer(source.data(), source.size());
  };
  NativeCanonicalOnnxAssemblerOptions options;
  options.cacheDir = cacheDir;
  options.providerIdentity = projection.provider;
  options.workerLocation = providerAssemblyWorker();
  options.signManifest = [] (const std::string&) { return std::string("fixture-signature-v1"); };
  ProviderArtifactCache cache(ProviderArtifactCacheConfig{8ULL * 1024 * 1024, 2,
                                                           std::chrono::milliseconds(30000)});
  NativeRequestControl control;
  control.requestId = projection.requestId;
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  ProviderArtifactKey key;
  key.sourceDigest = sourceDigest;
  key.canonicalSourceName = sourceName.toUri();
  key.canonicalRootName = projection.canonicalArtifactName;
  key.canonicalRootDigest = projection.assembly.modelManifestDigest;
  key.initializerDigest = projection.assembly.canonicalInitializerDigest;
  key.canonicalGraphDigest = projection.assembly.graphDigest;
  key.role = projection.assembly.selectedRole;
  key.candidateDigest = projection.offerDigest;
  key.recipeDigest = projection.assembly.recipeDigest;
  key.backendAbi = projection.assembly.backendAbi;
  key.device = "cpu";
  key.precision = projection.assembly.precision;
  key.quantization = projection.assembly.quantization;
  key.layoutDigest = projection.assembly.layout;
  key.artifactProfile = projection.assembly.artifactProfileDigest;
  key.protectionEpoch = projection.assembly.protectionEpoch;
  key.protectionIdentity = projection.provider;
  std::atomic<unsigned> builds{0};
  const auto build = [&] (const NativeRequestControl&) {
    builds.fetch_add(1, std::memory_order_relaxed);
    auto built = prepareNativeCanonicalOnnxRole(fetchers, projection, options);
    auto artifact = std::make_shared<PreparedProviderArtifact>();
    artifact->encryptedObjectName = "local-immutable-assembled-artifact";
    artifact->ciphertextDigest = built.metadata.at("assembledModelDigest");
    artifact->formatVersion = "ndnsf-di-native-assembled-artifact-v1";
    artifact->canonicalMetadataJson = "{\"schema\":\"ndnsf-di-provider-artifact-v1\"}";
    artifact->ciphertextBytes = std::filesystem::file_size(built.path);
    return ProviderArtifactCache::BuildResult{
      std::move(artifact), std::make_shared<const NativeModelRunnerSpec>(std::move(built))};
  };
  auto cold = cache.acquireWithRunner(key, projection, control, build);
  BOOST_REQUIRE(cold);
  BOOST_CHECK(!cold.cacheHit());
  auto hot = cache.acquireWithRunner(key, projection, control, build);
  BOOST_REQUIRE(hot);
  BOOST_CHECK(hot.cacheHit());
  BOOST_CHECK_EQUAL(builds.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(sourceFetches.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK(cold.runnerSpec());
  BOOST_CHECK(hot.runnerSpec());
  BOOST_CHECK(hot.runnerSpec()->path.empty());
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 2U);
  hot = {};
  cold = {};
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 0U);
  std::filesystem::remove_all(cacheDir, cleanupError);
}

BOOST_AUTO_TEST_CASE(ProductionAssemblerCacheScansStableRootAndVerifiesFileDigest)
{
  auto projection = makeProviderAssemblyProjection(
    zeroDigest('a'), zeroDigest('b'), zeroDigest('c'), zeroDigest('d'));
  projection.plan.modelName = "spec189-cache-fixture";
  projection.assembly.artifactDigest = zeroDigest('e');
  projection.assembly.protectionEpoch = "plaintext-v1";
  projection.assembly.recipeDigest = nativePlanningDigest(
    canonicalNativeOnnxRecipeJson(projection.assembly));
  projection.selectedRole = projection.assembly;

  const auto root = std::filesystem::temp_directory_path() /
                    "spec189-stable-provider-cache";
  std::error_code cleanupError;
  std::filesystem::remove_all(root, cleanupError);
  const std::vector<std::uint8_t> modelBytes{'c', 'a', 'c', 'h', 'e', 'd'};
  const auto modelDigest = providerAssemblyDigest(modelBytes);
  const auto roleDirectory = root / "assembled" / "_LLM_Pipeline_Stage_0" /
                             projection.assembly.recipeDigest.substr(7);
  std::filesystem::create_directories(roleDirectory);
  std::ofstream(roleDirectory / "model.onnx", std::ios::binary)
    .write(reinterpret_cast<const char*>(modelBytes.data()),
           static_cast<std::streamsize>(modelBytes.size()));
  std::ofstream(roleDirectory / "manifest.json")
    << "{\"schema\":\"ndnsf-di-assembled-onnx-v1\",\"assembledModelDigest\":\"" << modelDigest
    << "\",\"modelName\":\"" << projection.plan.modelName
    << "\",\"modelDigest\":\"" << zeroDigest('4')
    << "\",\"canonicalSourceDigest\":\"" << zeroDigest('3')
    << "\",\"recipeDigest\":\"" << projection.assembly.recipeDigest
    << "\",\"modelManifestDigest\":\"" << projection.assembly.modelManifestDigest
    << "\",\"graphDigest\":\"" << projection.assembly.graphDigest
    << "\",\"canonicalInitializerDigest\":\""
    << projection.assembly.canonicalInitializerDigest
    << "\",\"artifactProfileDigest\":\""
    << projection.assembly.artifactProfileDigest
    << "\",\"role\":\"" << projection.assembly.selectedRole
    << "\",\"roleKind\":\"" << projection.assembly.roleKind
    << "\",\"adapterDescriptorDigest\":\""
    << projection.assembly.adapterDescriptorDigest
    << "\",\"assemblerDescriptorDigest\":\""
    << projection.assembly.assemblerDescriptorDigest
    << "\",\"backendAbi\":\"" << projection.assembly.backendAbi
    << "\",\"precision\":\"" << projection.assembly.precision
    << "\",\"quantization\":\"" << projection.assembly.quantization
    << "\",\"layout\":\"" << projection.assembly.layout
    << "\",\"padding\":\"" << projection.assembly.padding << "\"}";
  NativeCanonicalOnnxAssemblerOptions options;
  options.cacheDir = root.string();
  options.providerIdentity = projection.provider;
  options.verifyCachedArtifactDigest = true;
  std::string progressPhase;
  options.reportProgress = [&progressPhase] (const std::string& phase, double) {
    progressPhase = phase;
  };
  const auto loaded = tryLoadNativeCanonicalOnnxRoleFromCache(projection, options);
  BOOST_REQUIRE(loaded);
  BOOST_CHECK_EQUAL(loaded->path, (roleDirectory / "model.onnx").string());
  BOOST_CHECK_EQUAL(loaded->metadata.at("assembledModelDigest"), modelDigest);
  BOOST_CHECK_EQUAL(loaded->metadata.at("assembledFrom"),
                    "canonical-root-post-selection-cache");
  BOOST_CHECK_EQUAL(progressPhase, "CACHE_HIT");

  auto republished = projection;
  NativeJson currentRoot = {
    {"schema", "ndnsf-di-canonical-model-manifest-v1"}, {"state", "ACTIVE"},
    {"modelName", projection.plan.modelName}, {"modelIdentityDigest", zeroDigest('4')},
    {"artifactProfileDigest", projection.assembly.artifactProfileDigest},
    {"metadata", {{"canonicalSourceDigest", zeroDigest('3')}, {"canonicalSourceBytes", 128}}}};
  auto rootWire = nativeCanonicalJson(currentRoot);
  NativeCanonicalOnnxFetchers cacheFetchers;
  cacheFetchers.getArtifact = [&] (const ndn::Name& name) -> std::optional<ndn::Buffer> {
    if (name != ndn::Name(republished.canonicalArtifactName))
      return std::nullopt;
    return ndn::Buffer(rootWire.data(), rootWire.size());
  };
  republished.assembly.modelManifestDigest = nativePlanningDigest(rootWire);
  republished.assembly.recipeDigest = nativePlanningDigest(
    canonicalNativeOnnxRecipeJson(republished.assembly));
  republished.selectedRole = republished.assembly;
  BOOST_REQUIRE_NE(republished.assembly.recipeDigest, projection.assembly.recipeDigest);
  BOOST_CHECK(!tryLoadNativeCanonicalOnnxRoleFromCache(republished, options));
  const auto rebound = tryLoadNativeCanonicalOnnxRoleFromCache(
    cacheFetchers, republished, options);
  BOOST_REQUIRE(rebound);
  BOOST_CHECK_EQUAL(rebound->path, loaded->path);
  BOOST_CHECK_EQUAL(rebound->metadata.at("recipeDigest"), republished.assembly.recipeDigest);
  BOOST_CHECK_EQUAL(rebound->metadata.at("modelManifestDigest"),
                    republished.assembly.modelManifestDigest);
  BOOST_CHECK_EQUAL(rebound->metadata.at("assembledModelDigest"), modelDigest);

  auto changedNodes = republished;
  changedNodes.assembly.nodeIndices.pop_back();
  changedNodes.assembly.recipeDigest = nativePlanningDigest(
    canonicalNativeOnnxRecipeJson(changedNodes.assembly));
  changedNodes.selectedRole = changedNodes.assembly;
  BOOST_CHECK(!tryLoadNativeCanonicalOnnxRoleFromCache(cacheFetchers, changedNodes, options));
  auto changedInputs = republished;
  changedInputs.assembly.expectedInputs.front().name = "foreign_input";
  changedInputs.assembly.recipeDigest = nativePlanningDigest(
    canonicalNativeOnnxRecipeJson(changedInputs.assembly));
  changedInputs.selectedRole = changedInputs.assembly;
  BOOST_CHECK(!tryLoadNativeCanonicalOnnxRoleFromCache(cacheFetchers, changedInputs, options));
  auto changedProfile = republished;
  changedProfile.assembly.artifactProfileDigest = zeroDigest('1');
  auto newRoot = currentRoot;
  newRoot["artifactProfileDigest"] = changedProfile.assembly.artifactProfileDigest;
  rootWire = nativeCanonicalJson(newRoot);
  changedProfile.assembly.modelManifestDigest = nativePlanningDigest(rootWire);
  changedProfile.assembly.recipeDigest = nativePlanningDigest(
    canonicalNativeOnnxRecipeJson(changedProfile.assembly));
  changedProfile.selectedRole = changedProfile.assembly;
  BOOST_CHECK(!tryLoadNativeCanonicalOnnxRoleFromCache(cacheFetchers, changedProfile, options));
  const auto checkRoot = [&] (const NativeJson& root) {
    rootWire = nativeCanonicalJson(root);
    auto bound = republished;
    bound.assembly.modelManifestDigest = nativePlanningDigest(rootWire);
    bound.assembly.recipeDigest = nativePlanningDigest(
      canonicalNativeOnnxRecipeJson(bound.assembly));
    bound.selectedRole = bound.assembly;
    return tryLoadNativeCanonicalOnnxRoleFromCache(cacheFetchers, bound, options);
  };
  newRoot = currentRoot;
  newRoot["state"] = "RETIRED";
  BOOST_CHECK_THROW(checkRoot(newRoot), std::runtime_error);
  newRoot = currentRoot;
  newRoot["artifactProfileDigest"] = zeroDigest('1');
  BOOST_CHECK_THROW(checkRoot(newRoot), std::runtime_error);
  newRoot = currentRoot;
  newRoot["metadata"]["canonicalSourceBytes"] = 0;
  BOOST_CHECK_THROW(checkRoot(newRoot), std::runtime_error);
  newRoot = currentRoot;
  newRoot["modelIdentityDigest"] = zeroDigest('5');
  BOOST_CHECK(!checkRoot(newRoot));
  newRoot = currentRoot;
  newRoot["metadata"]["canonicalSourceDigest"] = zeroDigest('6');
  BOOST_CHECK(!checkRoot(newRoot));
  BOOST_CHECK_THROW(
    tryLoadNativeCanonicalOnnxRoleFromCache(cacheFetchers, republished, options),
    std::runtime_error);
  BOOST_REQUIRE(checkRoot(currentRoot));
  BOOST_CHECK(std::filesystem::exists(roleDirectory));

  std::ofstream(roleDirectory / "model.onnx", std::ios::binary | std::ios::trunc)
    << "tampered";
  options.verifyCachedArtifactDigest = false;
  BOOST_CHECK(!tryLoadNativeCanonicalOnnxRoleFromCache(cacheFetchers, republished, options));
  BOOST_CHECK(std::filesystem::exists(roleDirectory));
  options.verifyCachedArtifactDigest = true;
  BOOST_CHECK(!tryLoadNativeCanonicalOnnxRoleFromCache(projection, options));
  BOOST_CHECK(!std::filesystem::exists(roleDirectory));
  const auto partialDirectory = roleDirectory.parent_path() / "partial-publication";
  std::filesystem::create_directories(partialDirectory);
  std::ofstream(partialDirectory / "manifest.json") << "{unfinished";
  BOOST_CHECK(!tryLoadNativeCanonicalOnnxRoleFromCache(cacheFetchers, republished, options));
  BOOST_CHECK(std::filesystem::exists(partialDirectory));
  std::filesystem::remove_all(root, cleanupError);
}

BOOST_AUTO_TEST_CASE(ProtectedAssembledCacheRequiresAuthorizedRuntime)
{
  auto projection = makeProviderAssemblyProjection(
    zeroDigest('a'), zeroDigest('b'), zeroDigest('c'), zeroDigest('d'));
  projection.assembly.protectionEpoch = "spec189-protected-v1";

  NativeCanonicalOnnxAssemblerOptions options;
  options.cacheDir = (std::filesystem::temp_directory_path() /
                      "spec189-protected-cache-runtime-guard").string();
  options.cacheCompatibilitySourceDir = options.cacheDir;
  options.providerIdentity = projection.provider;

  BOOST_CHECK_THROW(
    tryLoadNativeCanonicalOnnxRoleFromCache(projection, options),
    std::runtime_error);
}

BOOST_AUTO_TEST_CASE(ProtectedAssembledCacheUsesStablePlaintextAfterNewAuthorization)
{
  if (const char* child = std::getenv("NDNSF_SPEC190_PROTECTED_EXEC_CHILD");
      child != nullptr && std::string(child) == "1") {
    const char* rawRoot = std::getenv("NDNSF_SPEC190_PROTECTED_EXEC_ROOT");
    BOOST_REQUIRE(rawRoot != nullptr);
    const std::filesystem::path root(rawRoot);
    const auto readText = [] (const std::filesystem::path& path) {
      std::ifstream input(path, std::ios::binary);
      return std::string(std::istreambuf_iterator<char>(input),
                         std::istreambuf_iterator<char>());
    };
    const auto readBytes = [&] (const std::filesystem::path& path) {
      const auto value = readText(path);
      return std::vector<std::uint8_t>(value.begin(), value.end());
    };

    std::istringstream projectionInput(readText(root / "projection.json"));
    auto childProjection = nativeSelectionProjectionV3FromJson(
      projectionInput, "/LLM/Pipeline/Stage/0");
    // Production obtains this name from the authenticated assignment envelope.
    childProjection.canonicalArtifactName = readText(root / "assigned-artifact");
    const auto providerBootId = readText(root / "provider-boot-id");
    const auto now = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());

    ProtectedRuntimeBindingV1 binding;
    binding.provider = childProjection.provider;
    binding.role = childProjection.executionRole.roleId;
    binding.requestId = childProjection.requestId;
    binding.attempt = childProjection.attempt;
    binding.planCoreDigest = childProjection.planCoreDigest;
    binding.planDigest = childProjection.planDigest;
    binding.securityPolicySnapshotDigest = childProjection.securityPolicySnapshotDigest;
    binding.protectionEpoch = childProjection.selectedRole.protectionEpoch;
    binding.grantName = childProjection.grantName;
    binding.grantDigest = childProjection.grantDigest;
    binding.providerBootId = providerBootId;
    binding.fencingToken = nativeProtectedFencingToken(
      childProjection, providerBootId, {});
    binding.expiresAtMs = childProjection.deadlineMs;

    NativeProtectedGrantConfig grantConfig;
    grantConfig.publicationIdentity = readText(root / "requester-identity");
    grantConfig.authorityIdentity = readText(root / "authority-identity");
    grantConfig.authorityPublicKeyRaw = readText(root / "authority-public-key");
    const auto recipientSeed = readBytes(root / "recipient-seed");
    grantConfig.recipientKey = {
      NativeRecipientKey::Kind::Ed25519Seed,
      std::string(recipientSeed.begin(), recipientSeed.end())};
    grantConfig.modelManifestDigest =
      childProjection.selectedRoleContract().modelManifestDigest;
    const auto grantWire = readText(root / "grant.wire.json");
    grantConfig.fetchGrant = [grantWire] (const std::string&) {
      return grantWire;
    };
    auto runtime = std::make_shared<ProtectedRuntime>(
      binding, std::move(grantConfig));
    runtime->verifyGrant(binding, now);

    NativeCanonicalOnnxAssemblerOptions options;
    options.cacheDir = readText(root / "cache-dir");
    options.providerIdentity = childProjection.provider;
    options.roleAssemblySpecDigest = readText(root / "role-assembly-spec-digest");
    options.protectedRuntime = runtime;
    NativeCanonicalOnnxFetchers cacheFetchers;
    cacheFetchers.getArtifact = [&] (const ndn::Name& name) -> std::optional<ndn::Buffer> {
      if (name != ndn::Name(childProjection.canonicalArtifactName))
        return std::nullopt;
      const auto wire = readText(root / "root.json");
      return ndn::Buffer(wire.data(), wire.size());
    };
    const auto hot = tryLoadNativeCanonicalOnnxRoleFromCache(
      cacheFetchers, childProjection, options, readText(root / "source-name"),
      readText(root / "source-digest"));
    BOOST_REQUIRE(hot);
    BOOST_REQUIRE(!hot->path.empty());
    BOOST_CHECK(hot->path.find(readText(root / "cache-dir") + "/assembled/") == 0);
    BOOST_CHECK_EQUAL(hot->metadata.at("protectedCacheHit"), "true");
    BOOST_CHECK_EQUAL(hot->metadata.at("protectedArtifactPersistent"), "true");
    BOOST_CHECK_EQUAL(hot->metadata.at("protectedPlaintextPersistent"), "true");

    const auto plaintext = providerAssemblyRead(hot->path);
    BOOST_CHECK_EQUAL(providerAssemblyDigest(plaintext),
                      hot->metadata.at("assembledModelDigest"));
    BOOST_CHECK_EQUAL(hot->metadata.at("modelManifestDigest"),
                      childProjection.assemblyContract().modelManifestDigest);
    BOOST_CHECK_EQUAL(hot->metadata.at("recipeDigest"),
                      childProjection.assemblyContract().recipeDigest);
    auto expiredProjection = childProjection;
    expiredProjection.deadlineMs = 1;
    BOOST_CHECK_THROW(
      tryLoadNativeCanonicalOnnxRoleFromCache(cacheFetchers, expiredProjection, options),
      std::runtime_error);
    options.shouldCancel = [] { return true; };
    BOOST_CHECK_THROW(
      tryLoadNativeCanonicalOnnxRoleFromCache(cacheFetchers, childProjection, options),
      std::runtime_error);
    options.shouldCancel = {};
    runtime->complete();
    BOOST_CHECK_THROW(
      tryLoadNativeCanonicalOnnxRoleFromCache(cacheFetchers, childProjection, options),
      std::runtime_error);
    std::ofstream(root / "child-success")
      << providerBootId << "\n" << childProjection.grantDigest << "\n"
      << hot->metadata.at("assembledModelDigest") << "\n";
    return;
  }

  const auto fixture = providerAssemblyFixture();
  BOOST_REQUIRE(!fixture.empty());
  const auto source = providerAssemblyRead(fixture);
  BOOST_REQUIRE(!source.empty());
  const auto sourceDigest = providerAssemblyDigest(source);
  const auto profileDigest = zeroDigest('b');
  const auto sourceIdentity = providerAssemblySourceIdentity(source);
  const auto sourceName = ndn::Name("/spec190/provider/protected/source");
  const auto rootName = ndn::Name("/spec190/provider/protected/root");
  const auto rootText = std::string(
    "{\"artifactProfileDigest\":\"") + profileDigest +
    "\",\"metadata\":{\"canonicalSourceBytes\":" +
    std::to_string(source.size()) +
    ",\"canonicalSourceDataName\":\"" + sourceName.toUri() +
    "\",\"canonicalSourceDigest\":\"" + sourceDigest +
    "\"},\"modelIdentityDigest\":\"" + zeroDigest('a') +
    "\",\"modelName\":\"spec190-protected-fixture\","
    "\"schema\":\"ndnsf-di-canonical-model-manifest-v1\","
    "\"state\":\"ACTIVE\"}";
  const std::vector<std::uint8_t> rootPayload(rootText.begin(), rootText.end());
  const auto rootDigest = providerAssemblyDigest(rootPayload);
  auto projection = makeProviderAssemblyProjection(
    rootDigest, profileDigest, sourceIdentity.graphDigest,
    sourceIdentity.initializerDigest);
  projection.canonicalArtifactName = rootName.toUri();
  projection.attempt = 1;
  projection.dataflow.attempt = projection.attempt;
  const auto protectionEpoch = std::string("spec190-protected-v1");
  projection.assembly.protectionEpoch = protectionEpoch;
  projection.selectedRole = projection.assembly;
  const auto recipe = canonicalNativeOnnxRecipeJson(projection.assembly);
  projection.assembly.recipeDigest = providerAssemblyDigest(
    std::vector<std::uint8_t>(recipe.begin(), recipe.end()));
  projection.selectedRole.recipeDigest = projection.assembly.recipeDigest;
  projection.planCoreDigest = projection.planDigest;
  projection.ackClosedDigest = projection.planDigest;
  projection.offerDigest = projection.planDigest;
  projection.securityPolicySnapshotDigest = projection.planDigest;

  const auto requesterIdentity = std::string("/spec190/requester");
  const auto authorityPrivate = makeEd25519Key('a');
  const auto requesterPrivate = makeEd25519Key('b');
  const auto recipientPrivate = makeEd25519Key('c');
  const auto recipientSeed = std::string(32, 'c');
  NativeGrantIssuerConfig issuerConfig;
  issuerConfig.authorityIdentity = "/spec190/authority";
  issuerConfig.requesterIdentity = requesterIdentity;
  issuerConfig.protectionEpoch = protectionEpoch;
  issuerConfig.keyId = "spec190-protected-key";
  issuerConfig.authorityPrivateKey = authorityPrivate;
  issuerConfig.requesterPublicKey = publicKey(requesterPrivate);
  issuerConfig.allowedModelManifests = {rootDigest};
  issuerConfig.recipientPublicKeys.emplace(projection.provider, publicKey(recipientPrivate));
  issuerConfig.contentKey = [] (const std::string&, const std::string&) {
    return std::vector<std::uint8_t>(32, 0x42);
  };
  NativeSignedGrantRequest grantRequest;
  grantRequest.providerIdentity = projection.provider;
  grantRequest.requesterIdentity = requesterIdentity;
  grantRequest.requestId = projection.requestId;
  grantRequest.attempt = projection.attempt;
  grantRequest.planCoreDigest = projection.planCoreDigest;
  grantRequest.grantViewDigest = projection.planDigest;
  grantRequest.modelManifestDigest = rootDigest;
  grantRequest.protectionEpoch = protectionEpoch;
  grantRequest.issuedAtMs = 1;
  const auto now = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  const auto issuedGrant = NativeArtifactGrantIssuer(issuerConfig).issue(
    grantRequest.sign(*requesterPrivate), now, now + 60'000);
  projection.hasGrantBinding = true;
  projection.grantName = issuedGrant.grantName;
  projection.grantDigest = issuedGrant.grantDigest;

  const auto roleAssemblySpecDigest = zeroDigest('e');
  const auto providerBootId = std::string("spec190-protected-boot");
  const auto makeRuntime = [&] {
    ProtectedRuntimeBindingV1 binding;
    binding.provider = projection.provider;
    binding.role = projection.executionRole.roleId;
    binding.requestId = projection.requestId;
    binding.attempt = projection.attempt;
    binding.planCoreDigest = projection.planCoreDigest;
    binding.planDigest = projection.planDigest;
    binding.securityPolicySnapshotDigest = projection.securityPolicySnapshotDigest;
    binding.protectionEpoch = protectionEpoch;
    binding.grantName = projection.grantName;
    binding.grantDigest = projection.grantDigest;
    binding.providerBootId = providerBootId;
    binding.fencingToken = nativeProtectedFencingToken(projection, providerBootId, {});
    binding.expiresAtMs = projection.deadlineMs;
    NativeProtectedGrantConfig grantConfig;
    grantConfig.publicationIdentity = issuerConfig.requesterIdentity;
    grantConfig.authorityIdentity = issuerConfig.authorityIdentity;
    grantConfig.authorityPublicKeyRaw = publicKeyBytes(authorityPrivate);
    grantConfig.recipientKey = {NativeRecipientKey::Kind::Ed25519Seed, recipientSeed};
    grantConfig.modelManifestDigest = rootDigest;
    grantConfig.fetchGrant = [wire = issuedGrant.wireJson] (const std::string&) {
      return wire;
    };
    auto runtime = std::make_shared<ProtectedRuntime>(binding, std::move(grantConfig));
    runtime->verifyGrant(binding, now);
    return runtime;
  };

  const auto cacheDir = (std::filesystem::temp_directory_path() /
                         "spec190-protected-assembled-cache").string();
  std::error_code cleanupError;
  std::filesystem::remove_all(cacheDir, cleanupError);
  std::atomic<unsigned> rootFetches{0};
  std::atomic<unsigned> sourceFetches{0};
  NativeCanonicalOnnxFetchers fetchers;
  fetchers.getArtifact = [rootName, rootPayload, &rootFetches] (const ndn::Name& name)
    -> std::optional<ndn::Buffer> {
    if (name != rootName)
      return std::nullopt;
    rootFetches.fetch_add(1, std::memory_order_relaxed);
    return ndn::Buffer(rootPayload.data(), rootPayload.size());
  };
  fetchers.fetchEncryptedLargeData = [sourceName, source, &sourceFetches] (
      const ndn::Name& name, const ndn::Name& service)
    -> std::optional<ndn::Buffer> {
    if (name != sourceName || service != ndn::Name("/LLM/Qwen"))
      return std::nullopt;
    sourceFetches.fetch_add(1, std::memory_order_relaxed);
    return ndn::Buffer(source.data(), source.size());
  };
  NativeCanonicalOnnxAssemblerOptions options;
  options.cacheDir = cacheDir;
  options.providerIdentity = projection.provider;
  options.roleAssemblySpecDigest = roleAssemblySpecDigest;
  options.workerLocation = providerAssemblyWorker();
  options.signManifest = [] (const std::string&) {
    return std::string("spec190-protected-signature-v1");
  };
  options.protectedRuntime = makeRuntime();
  const auto cold = prepareNativeCanonicalOnnxRole(fetchers, projection, options);
  BOOST_REQUIRE(std::filesystem::is_regular_file(cold.path));
  BOOST_CHECK_EQUAL(rootFetches.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(sourceFetches.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(cold.metadata.at("protectedArtifactPersistent"), "true");
  BOOST_CHECK_EQUAL(cold.metadata.at("protectedPlaintextPersistent"), "true");
  BOOST_CHECK_EQUAL(cold.metadata.at("protectedCacheHit"), "false");
  BOOST_CHECK(cold.path.find(cacheDir + "/assembled/") == 0);
  BOOST_CHECK(std::filesystem::is_regular_file(cold.path));
  BOOST_CHECK_EQUAL(
    providerAssemblyDigest(providerAssemblyRead(cold.path)),
    cold.metadata.at("assembledModelDigest"));
  options.protectedRuntime->complete();

  options.protectedRuntime = makeRuntime();
  auto hot = tryLoadNativeCanonicalOnnxRoleFromCache(
    projection, options, sourceName.toUri(), sourceDigest);
  BOOST_REQUIRE(hot);
  BOOST_REQUIRE(!hot->path.empty());
  BOOST_CHECK_EQUAL(hot->path, cold.path);
  BOOST_CHECK_EQUAL(hot->metadata.at("protectedCacheHit"), "true");
  BOOST_CHECK_EQUAL(hot->metadata.at("protectedArtifactPersistent"), "true");
  BOOST_CHECK_EQUAL(hot->metadata.at("protectedPlaintextPersistent"), "true");
  BOOST_CHECK_EQUAL(rootFetches.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(sourceFetches.load(std::memory_order_relaxed), 1U);

  const auto plaintext = providerAssemblyRead(hot->path);
  BOOST_CHECK_EQUAL(providerAssemblyDigest(plaintext),
                    hot->metadata.at("assembledModelDigest"));
  options.protectedRuntime->complete();

  // A new Provider boot must be able to use the immutable plaintext with a
  // newly issued grant.  The child receives only the current Selection/grant
  // fixture and non-secret cache identity; it does not inherit the parent
  // ProtectedRuntime, content key, plaintext, or request/session KV.
  auto childProjection = projection;
  childProjection.requestId = "/spec190/provider/protected/exec-child";
  childProjection.dataflow.requestId = childProjection.requestId;
  childProjection.canonicalArtifactName = rootName.toUri() + "/republished";
  auto republishedRoot = NativeJson::parse(rootText);
  republishedRoot["metadata"]["canonicalSourceDataName"] =
    sourceName.toUri() + "/republished";
  childProjection.assembly.modelManifestDigest =
    nativePlanningDigest(nativeCanonicalJson(republishedRoot));
  childProjection.assembly.recipeDigest = nativePlanningDigest(
    canonicalNativeOnnxRecipeJson(childProjection.assembly));
  childProjection.selectedRole = childProjection.assembly;
  const auto childNow = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  childProjection.deadlineMs = childNow + 60'000;
  auto childGrantRequest = grantRequest;
  childGrantRequest.requestId = childProjection.requestId;
  childGrantRequest.modelManifestDigest = childProjection.assembly.modelManifestDigest;
  childGrantRequest.issuedAtMs = 1;
  auto childIssuerConfig = issuerConfig;
  childIssuerConfig.allowedModelManifests = {childProjection.assembly.modelManifestDigest};
  const auto childGrant = NativeArtifactGrantIssuer(childIssuerConfig).issue(
    childGrantRequest.sign(*requesterPrivate), childNow, childNow + 60'000);
  childProjection.grantName = childGrant.grantName;
  childProjection.grantDigest = childGrant.grantDigest;

  const auto execRoot = std::filesystem::path(cacheDir + "-exec");
  std::filesystem::remove_all(execRoot, cleanupError);
  std::filesystem::create_directories(execRoot);
  std::filesystem::permissions(
    execRoot, std::filesystem::perms::owner_all,
    std::filesystem::perm_options::replace);
  const auto writeText = [] (const std::filesystem::path& path,
                             const std::string& value) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
      throw std::runtime_error("cannot create protected exec fixture file");
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
    if (!output.good())
      throw std::runtime_error("cannot write protected exec fixture file");
  };
  writeText(execRoot / "projection.json",
            nativeSelectionProjectionV3ToJson(childProjection));
  writeText(execRoot / "root.json", nativeCanonicalJson(republishedRoot));
  writeText(execRoot / "assigned-artifact", childProjection.canonicalArtifactName);
  writeText(execRoot / "provider-boot-id", "spec190-protected-boot-after-exec");
  writeText(execRoot / "cache-dir", cacheDir);
  writeText(execRoot / "role-assembly-spec-digest", roleAssemblySpecDigest);
  writeText(execRoot / "source-name", sourceName.toUri());
  writeText(execRoot / "source-digest", sourceDigest);
  writeText(execRoot / "requester-identity", issuerConfig.requesterIdentity);
  writeText(execRoot / "authority-identity", issuerConfig.authorityIdentity);
  writeText(execRoot / "authority-public-key", publicKeyBytes(authorityPrivate));
  writeText(execRoot / "recipient-seed", recipientSeed);
  writeText(execRoot / "grant.wire.json", childGrant.wireJson);

  ScopedEnvironmentVariable childMode(
    "NDNSF_SPEC190_PROTECTED_EXEC_CHILD", "1");
  ScopedEnvironmentVariable childRoot(
    "NDNSF_SPEC190_PROTECTED_EXEC_ROOT", execRoot.string().c_str());
  const auto executable = boost::unit_test::framework::master_test_suite().argv[0];
  BOOST_REQUIRE(executable != nullptr);
  const auto child = ::fork();
  BOOST_REQUIRE(child >= 0);
  if (child == 0) {
    ::execl(executable, executable,
            "--run_test=DiProviderAssembly/Spec188ProviderReferenceAssembly/ProtectedAssembledCacheUsesStablePlaintextAfterNewAuthorization",
            "--log_level=error", static_cast<char*>(nullptr));
    ::_exit(127);
  }
  int status = 0;
  while (::waitpid(child, &status, 0) < 0) {
    if (errno != EINTR)
      BOOST_FAIL("waitpid failed for protected assembled exec child");
  }
  BOOST_REQUIRE(WIFEXITED(status));
  BOOST_REQUIRE_EQUAL(WEXITSTATUS(status), 0);
  BOOST_CHECK(std::filesystem::is_regular_file(execRoot / "child-success"));
  std::filesystem::remove_all(execRoot, cleanupError);

  // Keep the root key unchanged while replacing only a weight key. The new
  // admission must not reuse the previously assembled plaintext on disk.
  const auto storedProjection = [&] (std::uint8_t weightKey,
                                     const std::string& publicationRootDigest) {
    NativeStoredModelReference publication{ndn::Name("/spec190/provider/protected"),
      ndn::Name("/spec222/repo"),
      ndn::Name("/spec190/provider/protected/publication-root"), publicationRootDigest};
    auto lease = std::make_shared<NativeStoredModelObjectKeyLease>(publication,
      ndn::Name("/spec222/repo-provider"));
    const auto add = [&] (const ndn::Name& name, const std::vector<std::uint8_t>& bytes,
                           std::uint8_t keyByte) {
      NativeStoredModelIndexedObject object;
      object.object = {name, providerAssemblyDigest(bytes), zeroDigest('9'),
        bytes.size(), bytes.size() + 28};
      object.segmentBytes = 4096;
      lease->add(std::move(object), std::vector<std::uint8_t>(32, keyByte));
    };
    add(rootName, rootPayload, 0x42);
    add(sourceName, source, weightKey);
    lease->finalize();
    auto stored = projection;
    stored.storedModelObjectKeyLease = std::move(lease);
    stored.storedModelCacheIdentity = stored.storedModelObjectKeyLease->cacheIdentity();
    return stored;
  };
  const auto storedOptions = [&] (const NativeSelectionProjectionV3& stored) {
    auto bound = options;
    bound.cacheDir = cacheDir;
    bound.roleAssemblySpecDigest = roleAssemblySpecDigest;
    bound.protectedRuntime = makeRuntime();
    nativeBindStoredModelAssemblyCache(stored, bound);
    return bound;
  };
  const auto admitted = storedProjection(0x43, zeroDigest('7'));
  auto storedColdOptions = storedOptions(admitted);
  const auto storedCold = prepareNativeCanonicalOnnxRole(fetchers, admitted, storedColdOptions);
  BOOST_REQUIRE(std::filesystem::is_regular_file(storedCold.path));
  const auto storedFetches = sourceFetches.load(std::memory_order_relaxed);
  storedColdOptions.protectedRuntime->complete();
  auto storedWarmOptions = storedOptions(admitted);
  const auto storedWarm = tryLoadNativeCanonicalOnnxRoleFromCache(
    fetchers, admitted, storedWarmOptions);
  BOOST_REQUIRE(storedWarm);
  BOOST_CHECK_EQUAL(storedWarm->path, storedCold.path);
  BOOST_CHECK_EQUAL(sourceFetches.load(std::memory_order_relaxed), storedFetches);
  storedWarmOptions.protectedRuntime->complete();

  for (const auto& replaced : {storedProjection(0x44, zeroDigest('7')),
                               storedProjection(0x43, zeroDigest('8'))}) {
    auto replacedOptions = storedOptions(replaced);
    BOOST_CHECK_NE(replacedOptions.roleAssemblySpecDigest,
                   storedColdOptions.roleAssemblySpecDigest);
    BOOST_CHECK(!tryLoadNativeCanonicalOnnxRoleFromCache(fetchers, replaced, replacedOptions));
    auto rejectingFetchers = fetchers;
    rejectingFetchers.fetchEncryptedLargeData = [] (const ndn::Name&, const ndn::Name&)
      -> std::optional<ndn::Buffer> {
      throw std::runtime_error("stored weight key rejected");
    };
    BOOST_CHECK_EXCEPTION(
      prepareNativeCanonicalOnnxRole(rejectingFetchers, replaced, replacedOptions),
      std::runtime_error, [] (const std::runtime_error& error) {
        return std::string(error.what()) == "stored weight key rejected";
      });
    replacedOptions.protectedRuntime->cancel("stored cache negative complete");
  }
  auto missingLease = admitted;
  missingLease.storedModelObjectKeyLease.reset();
  BOOST_CHECK_THROW(storedOptions(missingLease), std::runtime_error);
  auto missingIdentity = admitted;
  missingIdentity.storedModelCacheIdentity.clear();
  BOOST_CHECK_THROW(storedOptions(missingIdentity), std::runtime_error);
  auto mismatchedIdentity = admitted;
  mismatchedIdentity.storedModelCacheIdentity = zeroDigest('6');
  BOOST_CHECK_THROW(storedOptions(mismatchedIdentity), std::runtime_error);
  std::filesystem::remove_all(cacheDir, cleanupError);
}

BOOST_AUTO_TEST_CASE(ProtectedSelectionBindingRejectsProviderEpochAndGrantSubstitution)
{
  const auto planDigest = std::string("sha256:") + std::string(64, 'a');
  const auto grantDigest = std::string("sha256:") + std::string(64, 'd');
  const auto text = providerProjection(
    ndn::Name("/spec185/provider"), ndn::Name("/spec185/request"),
    planDigest, std::string("sha256:") + std::string(64, 'b'),
    "di-provider-protected-v1", "/spec185/grants/one", grantDigest);
  std::istringstream input(text);
  const auto projection = nativeSelectionProjectionV3FromJson(input, "/Backbone");

  ProtectedRuntimeBindingV1 binding;
  binding.provider = projection.provider;
  binding.role = projection.executionRole.roleId;
  binding.requestId = projection.requestId;
  binding.attempt = projection.attempt;
  binding.planCoreDigest = projection.planCoreDigest;
  binding.planDigest = projection.planDigest;
  binding.securityPolicySnapshotDigest = projection.securityPolicySnapshotDigest;
  binding.protectionEpoch = projection.selectedRole.protectionEpoch;
  binding.grantName = projection.grantName;
  binding.grantDigest = projection.grantDigest;
  binding.providerBootId = "di-provider-boot";
  binding.fencingToken = nativeProtectedFencingToken(
    projection, binding.providerBootId, {});
  binding.expiresAtMs = projection.deadlineMs;
  ProtectedRuntime runtime(binding);

  auto expectMismatch = [&] (const NativeSelectionProjectionV3& candidate) {
    const auto error = validateProtectedRuntimeBinding(
      candidate, runtime, {}, binding.providerBootId, binding.fencingToken);
    BOOST_REQUIRE(error);
    BOOST_CHECK_EQUAL(*error, "DI_PROTECTED_RUNTIME_BINDING_MISMATCH");
  };
  auto wrongProvider = projection;
  wrongProvider.provider = "/spec185/other-provider";
  expectMismatch(wrongProvider);
  auto wrongEpoch = projection;
  wrongEpoch.selectedRole.protectionEpoch = "di-other-epoch";
  expectMismatch(wrongEpoch);
  auto wrongGrant = projection;
  wrongGrant.grantDigest = std::string("sha256:") + std::string(64, 'e');
  expectMismatch(wrongGrant);
}

BOOST_AUTO_TEST_CASE(ProductionProtectedProviderCacheReusesStableCiphertextAcrossIndependentGrants)
{
  auto pattern = (std::filesystem::temp_directory_path() /
    "ndnsf-di-protected-cache-XXXXXX").string();
  std::vector<char> directoryPattern(pattern.begin(), pattern.end());
  directoryPattern.push_back('\0');
  const auto directory = ::mkdtemp(directoryPattern.data());
  BOOST_REQUIRE(directory != nullptr);
  struct CacheDirectory
  {
    std::filesystem::path path;
    ~CacheDirectory()
    {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } cacheDirectory{directory};
  // This fixture deliberately leaves RunnerPreparationFactory empty so the
  // Provider facade executes its production canonical-root/source assembler
  // and ProviderArtifactCache path.  The runner itself remains a deterministic
  // C++ oracle so this selector measures preparation and cache behavior without
  // requiring a local ONNX Runtime model execution.
  ndn_service_framework::test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/DiProviderCache");
  profile.providerRoles = {"/Backbone"};
  profile.deferBridgeDelivery = true;
  profile.providerFacesHaveDedicatedIoWorkers = true;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  environment.user().setUseTokens(false);
  environment.provider().setUseTokens(false);

  const auto serviceName = environment.profile().serviceName;
  const auto providerName = environment.provider().getName();
  const auto requesterName = environment.user().getName();
  const auto authorityPrivate = makeEd25519Key('p');
  const auto requesterPrivate = makeEd25519Key('q');
  const auto recipientPrivate = makeEd25519Key('r');
  const auto providerBootId = environment.provider().getProviderBootEpoch();
  const auto protectionEpoch = std::string("di-provider-cache-protected-v1");

  const auto fixture = providerAssemblyFixture();
  BOOST_REQUIRE(!fixture.empty());
  const auto source = providerAssemblyRead(fixture);
  BOOST_REQUIRE(!source.empty());
  const auto sourceDigest = providerAssemblyDigest(source);
  const auto sourceIdentity = providerAssemblySourceIdentity(source);
  const auto profileDigest = std::string("sha256:") + std::string(64, 'b');
  const auto rootName = ndn::Name("/spec185/provider/cache/root");
  const auto assignmentKey = environment.user().prepareHybridSendKeyForTest(
    serviceName, "REQUEST-LARGE");
  environment.provider().cacheHybridReceiveKeyForTest(
    assignmentKey.keyId, assignmentKey.epochId, assignmentKey.key);
  const auto publicationContext = environment.user().prepareServiceRequest(serviceName.toUri());
  std::vector<ndn_service_framework::LargeDataPublishResult> publications;
  publications.reserve(3);
  // This thread owns User Face; reuse Core naming, signing, crypto and serving.
  const auto publishLarge = [&] (const std::string& label,
                                 const std::vector<std::uint8_t>& payload) {
    BOOST_REQUIRE(publications.size() < 3U);
    auto published = environment.user().publishEncryptedLargeData(
      publicationContext, payload, label, ndn::time::milliseconds(60000), true);
    BOOST_REQUIRE_MESSAGE(published.success, published.errorMessage);
    BOOST_REQUIRE(published.servingLease);
    BOOST_REQUIRE(requesterName.isPrefixOf(published.encryptedDataName));
    const auto name = published.encryptedDataName;
    publications.push_back(std::move(published));
    return name;
  };
  const auto sourceName = publishLarge("di-provider-cache-source", source);
  const auto rootText = std::string(
    "{\"artifactProfileDigest\":\"") + profileDigest +
    "\",\"metadata\":{\"canonicalSourceBytes\":" +
    std::to_string(source.size()) +
    ",\"canonicalSourceDataName\":\"" + sourceName.toUri() +
    "\",\"canonicalSourceDigest\":\"" + sourceDigest +
    "\"},\"modelIdentityDigest\":\"sha256:" + std::string(64, 'a') +
    "\",\"modelName\":\"spec175-tiny-causal-lm-v1\","
    "\"schema\":\"ndnsf-di-canonical-model-manifest-v1\",\"state\":\"ACTIVE\"}";
  const std::vector<std::uint8_t> rootPayload(rootText.begin(), rootText.end());
  const auto rootDigest = providerAssemblyDigest(rootPayload);

  struct IssuedGrant
  {
    NativeKeyGrant grant;
    std::uint64_t verificationTimeMs = 0;
  };
  NativeGrantIssuerConfig issuerConfig;
  issuerConfig.authorityIdentity = "/spec185/cache-authority";
  issuerConfig.requesterIdentity = requesterName.toUri();
  issuerConfig.protectionEpoch = protectionEpoch;
  issuerConfig.keyId = "di-provider-cache-grant";
  issuerConfig.authorityPrivateKey = authorityPrivate;
  issuerConfig.requesterPublicKey = publicKey(requesterPrivate);
  issuerConfig.allowedModelManifests = {rootDigest};
  issuerConfig.recipientPublicKeys.emplace(providerName.toUri(), publicKey(recipientPrivate));
  issuerConfig.contentKey = [] (const std::string&, const std::string&) {
    return std::vector<std::uint8_t>(32, 0x52);
  };
  const auto issueGrant = [&] (const ndn::Name& requestId) {
    NativeSignedGrantRequest request;
    request.providerIdentity = providerName.toUri();
    request.requesterIdentity = requesterName.toUri();
    request.requestId = requestId.toUri();
    request.attempt = 1;
    request.planCoreDigest = rootDigest;
    request.grantViewDigest = rootDigest;
    request.modelManifestDigest = rootDigest;
    request.protectionEpoch = protectionEpoch;
    request.issuedAtMs = 1;
    const auto now = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    return IssuedGrant{NativeArtifactGrantIssuer(issuerConfig).issue(
      request.sign(*requesterPrivate), now, now + 60000), now};
  };

  const auto requestOne = ndn::Name("/di-provider-cache-one");
  const auto requestTwo = ndn::Name("/di-provider-cache-two");
  const auto firstGrant = issueGrant(requestOne);
  const auto independentGrant = issueGrant(requestTwo);
  BOOST_REQUIRE_NE(firstGrant.grant.grantDigest, independentGrant.grant.grantDigest);
  auto grantWires = std::make_shared<std::map<std::string, std::string>>();
  (*grantWires)[firstGrant.grant.grantDigest] = firstGrant.grant.wireJson;
  (*grantWires)[independentGrant.grant.grantDigest] = independentGrant.grant.wireJson;

  auto runnerRuns = std::make_shared<std::atomic<unsigned>>(0);
  auto runnerFactory = std::make_shared<RegistryNativeModelRunnerFactory>();
  runnerFactory->registerBackend(
    "onnxruntime",
    [runnerRuns] (const NativeModelRunnerSpec& spec) {
      ExecutionEvidence evidence;
      evidence.providerName = spec.metadata.at("evidence.providerName");
      evidence.providerBootId = spec.metadata.at("evidence.providerBootId");
      evidence.evidenceEpoch = 1;
      evidence.runnerKind = RunnerKind::OnnxRuntimeCpu;
      evidence.realCompute = true;
      evidence.deviceKind = "cpu";
      evidence.deviceId = "0";
      evidence.deviceIds = {"0"};
      evidence.runtimeVersion = "di-provider-cache-oracle";
      evidence.modelDigest = spec.metadata.at("evidence.modelDigest");
      evidence.planDigest = spec.metadata.at("evidence.planDigest");
      evidence.artifactDigests[spec.role] = spec.metadata.at("evidence.artifactDigest");
      evidence.roles = {spec.role};
      evidence.loadCompleted = true;
      evidence.warmupCompleted = true;
      evidence.createdAtMs = 1;
      evidence.validate();
      return makeNativeModelRunner(
        [runnerRuns] (const RoleExecutionContext&) {
          runnerRuns->fetch_add(1, std::memory_order_relaxed);
          const std::string response = "di-provider-cache-response";
          return std::map<std::string, TensorBundle>{{
            "final-response", TensorBundle{
              "final-response",
              std::vector<std::uint8_t>(response.begin(), response.end()),
              1, response.size()}}};
        }, std::move(evidence));
    });

  const auto providerIdentity = environment.keyChain().getPib().getIdentity(providerName);
  const auto providerCertificate = providerIdentity.getDefaultKey().getDefaultCertificate();
  auto protectedRuntimeFactory =
    [grantWires, authorityPublic = publicKeyBytes(authorityPrivate),
     recipientSeed = std::string(32, 'r'), protectionEpoch, providerBootId] (
      ndn_service_framework::ServiceProvider::CollaborationContext& context,
      const NativeSelectionProjectionV3& projection,
      const std::shared_ptr<ProviderGroupCoordinator>&,
      const std::shared_ptr<NativeWorkStatistics>&) {
      const auto grant = grantWires->find(projection.grantDigest);
      if (grant == grantWires->end())
        throw std::runtime_error("provider cache test grant is not registered");
      ProtectedRuntimeBindingV1 binding;
      binding.provider = projection.provider;
      binding.role = projection.executionRole.roleId;
      binding.requestId = projection.requestId;
      binding.attempt = projection.attempt;
      binding.planCoreDigest = projection.planCoreDigest;
      binding.planDigest = projection.planDigest;
      binding.securityPolicySnapshotDigest = projection.securityPolicySnapshotDigest;
      binding.protectionEpoch = protectionEpoch;
      binding.grantName = projection.grantName;
      binding.grantDigest = projection.grantDigest;
      binding.providerBootId = providerBootId;
      binding.fencingToken = nativeProtectedFencingToken(projection, providerBootId, {});
      binding.expiresAtMs = projection.deadlineMs;
      NativeProtectedGrantConfig grantConfig;
      grantConfig.publicationIdentity = context.requesterName().toUri(ndn::name::UriFormat::CANONICAL);
      grantConfig.authorityIdentity = "/spec185/cache-authority";
      grantConfig.authorityPublicKeyRaw = authorityPublic;
      grantConfig.recipientKey = {NativeRecipientKey::Kind::Ed25519Seed, recipientSeed};
      grantConfig.modelManifestDigest = projection.selectedRoleContract().modelManifestDigest;
      grantConfig.fetchGrant = [wire = grant->second] (const std::string&) { return wire; };
      auto runtime = std::make_shared<ProtectedRuntime>(binding, std::move(grantConfig));
      runtime->verifyGrant(binding, static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count()));
      return runtime;
    };

  auto facade = Provider::fromServiceProviderForTest(
    environment.providerFace(), environment.provider(), environment.keyChain(),
    providerCertificate, providerCertificate,
    makeConfig(providerName.toUri(), serviceName.toUri(), cacheDirectory.path.string()),
    runnerFactory, {}, std::move(protectedRuntimeFactory));
  environment.enableProductionIngressForTest();
  auto registration = facade.serve({serviceName.toUri(), {"/Backbone"}});
  environment.provider().markHybridResponseKeyWrappedForTest(serviceName);
  const auto ackKey = environment.provider().prepareHybridSendKeyForTest(serviceName, "ACK");
  const auto responseKey = environment.provider().prepareHybridSendKeyForTest(serviceName, "RESPONSE");
  environment.user().cacheHybridReceiveKeyForTest(ackKey.keyId, ackKey.epochId, ackKey.key);
  environment.user().cacheHybridReceiveKeyForTest(responseKey.keyId, responseKey.epochId, responseKey.key);
  const auto selectionKey = environment.user().prepareHybridSendKeyForTest(serviceName, "SELECTION");
  environment.provider().cacheHybridReceiveKeyForTest(selectionKey.keyId, selectionKey.epochId, selectionKey.key);
  struct Probe
  {
    std::mutex mutex;
    bool published = false;
    bool selected = false;
    bool response = false;
    bool terminal = false;
    std::string failure;
    std::string providerFailure;
  };
  std::mutex probeMutex;
  std::map<std::string, std::shared_ptr<Probe>> probes;
  const ndn::signal::ScopedConnection statusObserver = environment.userFace().onSendInterest.connect(
    [&] (const ndn::Interest& interest) {
      const auto query = parseSelectionStatusQueryName(interest, providerName);
      if (!query || query->providerName != providerName || query->serviceName != serviceName) return;
      const auto status = environment.provider().getSelectionExecutionStatus(query->selectionDigest);
      if (!status || status->state != SelectionExecutionState::Failed) return;
      std::lock_guard<std::mutex> registryLock(probeMutex);
      const auto found = probes.find(status->requestId.toUri());
      if (found == probes.end()) return;
      std::lock_guard<std::mutex> stateLock(found->second->mutex);
      found->second->providerFailure = status->message;
    });
  environment.user().setRequestPublisher(
    [&] (const ndn::Name& requestId,
         const ndn::Name& requestName,
         const std::vector<ndn::Name>& providers,
         const ndn::Name&, const ndn_service_framework::RequestMessage& request, std::size_t) {
      std::shared_ptr<Probe> probe;
      {
        std::lock_guard<std::mutex> lock(probeMutex);
        const auto it = probes.find(requestId.toUri());
        if (it == probes.end()) return;
        probe = it->second;
      }
      if (providers.size() != 1U) {
        std::lock_guard<std::mutex> lock(probe->mutex);
        probe->failure = "provider cache request provider set mismatch";
        return;
      }
      const auto block = request.WireEncode();
      const auto publication = makeProviderPublication(
        requestName, serviceName, requestId, requesterName, "REQUEST",
        ndn::Buffer(block.data(), block.size()));
      environment.provider().cacheHybridReceiveKeyForTest(
        publication.key.keyId, publication.key.epochId, publication.key.key);
      environment.userPubSub().publish(
        requestName,
        ndn::span<const std::uint8_t>(publication.wire.data(), publication.wire.size()));
      std::lock_guard<std::mutex> lock(probe->mutex);
      probe->published = true;
    });
  environment.userPubSub().subscribeToProducer(
    environment.profile().providerNode,
    [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      if (const auto ack = parseRequestAckNameV2(publication.name)) {
        if (ack->serviceName == serviceName) {
          ndn::Block block(publication.data);
          environment.user().handleRequestAckByName(publication.name, block);
        }
      }
    }, true);

  const auto makeProjection = [&] (const ndn::Name& requestId,
                                   const NativeKeyGrant& grant) {
    auto projection = makeProviderAssemblyProjection(
      rootDigest, profileDigest, sourceIdentity.graphDigest,
      sourceIdentity.initializerDigest);
    projection.provider = providerName.toUri();
    projection.requestId = requestId.toUri();
    projection.attempt = 1;
    projection.plan.serviceName = serviceName.toUri();
    projection.planDigest = rootDigest;
    projection.planCoreDigest = rootDigest;
    projection.ackClosedDigest = rootDigest;
    projection.offerDigest = rootDigest;
    projection.securityPolicySnapshotDigest = rootDigest;
    // This single-role assignment has no cross-Provider endpoints.
    projection.groupCapabilityV1.clear();
    projection.hasGrantBinding = true;
    projection.grantName = grant.grantName;
    projection.grantDigest = grant.grantDigest;
    projection.assembly.role = "/Backbone";
    projection.assembly.selectedRole = "/Backbone";
    projection.assembly.protectionEpoch = protectionEpoch;
    projection.selectedRole = projection.assembly;
    projection.executionRole.roleId = "/Backbone";
    projection.executionRole.stageId = "/Backbone";
    projection.dataflow.requestId = requestId.toUri();
    projection.dataflow.attempt = projection.attempt;
    projection.dataflow.planDigest = rootDigest;
    projection.dataflow.role = "/Backbone";
    projection.deviceBinding.provider = providerName.toUri();
    projection.deviceBinding.role = "/Backbone";
    projection.deviceBinding.offerDigest = rootDigest;
    projection.plan.roles = {"/Backbone"};
    projection.assembly.recipeDigest.clear();
    const auto recipe = canonicalNativeOnnxRecipeJson(projection.assembly);
    projection.assembly.recipeDigest = providerAssemblyDigest(
      std::vector<std::uint8_t>(recipe.begin(), recipe.end()));
    projection.selectedRole.recipeDigest = projection.assembly.recipeDigest;
    return projection;
  };

  const auto runRequest = [&] (const ndn::Name& requestId,
                               const IssuedGrant& issued,
                               unsigned expectedAssemblies,
                               unsigned expectedSourceFetches,
                               unsigned expectedTemplateHits,
                               unsigned expectedRunners) {
    auto projection = makeProjection(requestId, issued.grant);
    const auto projectionText = nativeSelectionProjectionV3ToJson(projection);
    BOOST_TEST_MESSAGE("protected-cache assignment bytes=" << projectionText.size());
    const auto rootDataName = publishLarge(
      "di-provider-cache-root-" + std::to_string(publications.size()), rootPayload);
    auto probe = std::make_shared<Probe>();
    {
      std::lock_guard<std::mutex> lock(probeMutex);
      probes[requestId.toUri()] = probe;
    }
    ndn_service_framework::RequestMessage request;
    const std::string payload = "provider-cache-input";
    ndn::Buffer payloadBuffer(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
    request.setPayload(payloadBuffer, payloadBuffer.size());
    request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());
    environment.user().RequestService(
      std::vector<ndn::Name>{providerName}, serviceName, request, 200,
      ndn_service_framework::ServiceUser::AckCandidatesHandler(
        [&, probe, requestId, projectionText, rootDataName] (
          const std::vector<ndn_service_framework::AckSelectionCandidate>& candidates) {
          if (candidates.size() != 1U || candidates.front().providerName != providerName) {
            std::lock_guard<std::mutex> lock(probe->mutex);
            probe->failure = "provider cache ACK candidate mismatch";
            return std::vector<ndn_service_framework::AckSelectionCandidate>{};
          }
          ndn_service_framework::CollaborationAssignmentEnvelope envelope;
          envelope.role = "/Backbone";
          envelope.assignedArtifact = rootName;
          envelope.artifactDataName = rootDataName;
          envelope.opaquePayload = ndn::Buffer(
            reinterpret_cast<const std::uint8_t*>(projectionText.data()), projectionText.size());
          if (!environment.user().setSelectionAssignmentPayloadForRequest(
                requestId, providerName,
                ndn_service_framework::encodeCollaborationAssignmentEnvelope(envelope))) {
            std::lock_guard<std::mutex> lock(probe->mutex);
            probe->failure = "provider cache assignment rejected";
            return std::vector<ndn_service_framework::AckSelectionCandidate>{};
          }
          std::lock_guard<std::mutex> lock(probe->mutex);
          probe->selected = true;
          return candidates;
        }),
      4000,
      [probe] (const ndn::Name&) {
        std::lock_guard<std::mutex> lock(probe->mutex);
        if (probe->failure.empty()) probe->failure = "provider cache request timed out";
        probe->terminal = true;
      },
      [probe] (const ndn_service_framework::ResponseMessage& response) {
        std::lock_guard<std::mutex> lock(probe->mutex);
        if (!response.getStatus() && probe->failure.empty())
          probe->failure = response.getErrorInfo();
        probe->response = response.getStatus();
        probe->terminal = true;
      }, ndn_service_framework::tlv::FirstResponding, requestId);
    const auto isTerminal = [&] {
      std::lock_guard<std::mutex> lock(probe->mutex);
      return probe->terminal;
    };
    // Each pump is bounded to about one second; allow the actual four-second
    // request budget to expire before removing this request's diagnostic state.
    for (unsigned poll = 0; poll < 5 && !isTerminal(); ++poll)
      environment.pumpUntil(isTerminal);
    BOOST_REQUIRE_MESSAGE(isTerminal(), "provider cache request did not reach a terminal state");
    environment.pumpUntil([&] {
      std::lock_guard<std::mutex> lock(probe->mutex);
      if (!probe->response) return !probe->providerFailure.empty() || !probe->failure.empty();
      const auto counters = facade.counters();
      return counters.assemblies == expectedAssemblies &&
             counters.sourceFetches == expectedSourceFetches &&
             counters.templateHits == expectedTemplateHits &&
             counters.runnersCreated == expectedRunners;
    });
    {
      std::lock_guard<std::mutex> lock(probe->mutex);
      BOOST_CHECK(probe->published);
      BOOST_CHECK(probe->selected);
      BOOST_CHECK_MESSAGE(probe->response, "Provider rejection: " << probe->providerFailure);
      BOOST_CHECK_MESSAGE(probe->failure.empty(), probe->failure);
    }
    {
      std::lock_guard<std::mutex> lock(probeMutex);
      probes.erase(requestId.toUri());
    }
  };

  {
    const auto firstProjection = makeProjection(requestOne, firstGrant.grant);
    const auto secondProjection = makeProjection(requestTwo, independentGrant.grant);
    BOOST_REQUIRE(firstProjection.hasGrantBinding);
    BOOST_REQUIRE(secondProjection.hasGrantBinding);
    BOOST_REQUIRE_NE(firstProjection.grantDigest, secondProjection.grantDigest);
    BOOST_REQUIRE_NE(firstProjection.grantName, secondProjection.grantName);
    const auto firstWire = nativeSelectionProjectionV3ToJson(firstProjection);
    const auto secondWire = nativeSelectionProjectionV3ToJson(secondProjection);
    std::istringstream firstInput(firstWire);
    std::istringstream secondInput(secondWire);
    const auto parsedFirst = nativeSelectionProjectionV3FromJson(firstInput, "/Backbone");
    const auto parsedSecond = nativeSelectionProjectionV3FromJson(secondInput, "/Backbone");
    BOOST_REQUIRE(parsedFirst.hasGrantBinding);
    BOOST_REQUIRE(parsedSecond.hasGrantBinding);
    BOOST_REQUIRE_NE(parsedFirst.grantDigest, parsedSecond.grantDigest);
  }

  // Grant verification remains request-bound. The current production order
  // checks the live-runner cache before the immutable Provider artifact
  // template, so the second independent grant reuses the admitted runner
  // instead of creating a second runner or reaching templateHits. The direct
  // ProviderArtifactCache selectors cover the lower template layer separately.
  runRequest(requestOne, firstGrant, 1, 1, 0, 1);
  runRequest(requestTwo, independentGrant, 1, 1, 0, 1);
  BOOST_CHECK_EQUAL(runnerRuns->load(std::memory_order_relaxed), 2U);
  const auto counters = facade.counters();
  BOOST_CHECK_EQUAL(counters.sourceFetches, 1U);
  BOOST_CHECK_EQUAL(counters.assemblies, 1U);
  // Grant verification remains per request, while the live runner is reused
  // across independent grants after the current Selection and residency
  // checks. The artifact-template hit remains a separate lower-layer test.
  BOOST_CHECK_EQUAL(counters.templateHits, 0U);
  BOOST_CHECK_EQUAL(counters.runnersCreated, 1U);
  registration.close();
  facade.stop();
  BOOST_REQUIRE(facade.drain(std::chrono::milliseconds(2000)));
}

BOOST_AUTO_TEST_CASE(NoAuthenticatedSelectionDoesNotFetchOrAssemble)
{
  ProviderArtifactCache cache(ProviderArtifactCacheConfig{
    1024 * 1024, 2, std::chrono::milliseconds(2000)});
  NativeSelectionProjectionV3 projection;
  NativeRequestControl control;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  std::atomic<unsigned> fetches{0};
  std::atomic<unsigned> assemblies{0};
  ProviderArtifactKey key;
  const auto builder = [&] (const NativeRequestControl&) {
    fetches.fetch_add(1, std::memory_order_relaxed);
    assemblies.fetch_add(1, std::memory_order_relaxed);
    auto artifact = std::make_shared<PreparedProviderArtifact>();
    artifact->encryptedObjectName = "must-not-be-built";
    artifact->ciphertextDigest = zeroDigest('a');
    artifact->formatVersion = "spec188-test-v1";
    artifact->canonicalMetadataJson = "{}";
    artifact->ciphertextBytes = 1;
    return ProviderArtifactCache::BuildResult{std::move(artifact), {}};
  };

  // ProviderArtifactCache rejects an unbound request before invoking the
  // fetch/assembly builder.  This is the native no-Selection gate; a caller
  // cannot turn a missing authenticated projection into a source fetch.
  BOOST_CHECK_EXCEPTION(
    cache.acquireWithRunner(key, projection, control, builder),
    std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()).find("authenticated projection") !=
             std::string::npos;
    });
  BOOST_CHECK_EQUAL(fetches.load(std::memory_order_relaxed), 0U);
  BOOST_CHECK_EQUAL(assemblies.load(std::memory_order_relaxed), 0U);
  cache.stop();
}

BOOST_AUTO_TEST_CASE(AuthenticatedSelectionFetchesAndVerifiesBeforeAssembly)
{
  const auto fixture = providerAssemblyFixture();
  BOOST_REQUIRE(!fixture.empty());
  const auto source = providerAssemblyRead(fixture);
  BOOST_REQUIRE(!source.empty());
  const auto sourceDigest = providerAssemblyDigest(source);
  const auto profileDigest = std::string("sha256:") + std::string(64, 'b');
  const auto sourceIdentity = providerAssemblySourceIdentity(source);
  const auto sourceName = ndn::Name("/spec188/provider/source");
  const auto rootName = ndn::Name("/spec188/provider/root");
  const auto rootText = std::string(
    "{\"artifactProfileDigest\":\"") + profileDigest +
    "\",\"metadata\":{\"canonicalSourceBytes\":" +
    std::to_string(source.size()) +
    ",\"canonicalSourceDataName\":\"" + sourceName.toUri() +
    "\",\"canonicalSourceDigest\":\"" + sourceDigest +
    "\"},\"modelIdentityDigest\":\"" + zeroDigest('a') +
    "\",\"modelName\":\"spec175-tiny-causal-lm-v1\","
    "\"schema\":\"ndnsf-di-canonical-model-manifest-v1\","
    "\"state\":\"ACTIVE\"}";
  const std::vector<std::uint8_t> rootPayload(rootText.begin(), rootText.end());
  auto projection = makeProviderAssemblyProjection(
    providerAssemblyDigest(rootPayload), profileDigest,
    sourceIdentity.graphDigest, sourceIdentity.initializerDigest);
  projection.canonicalArtifactName = rootName.toUri();

  std::atomic<unsigned> rootFetches{0};
  std::atomic<unsigned> sourceFetches{0};
  NativeCanonicalOnnxFetchers fetchers;
  fetchers.getArtifact = [&] (const ndn::Name& name)
    -> std::optional<ndn::Buffer> {
    if (name != rootName)
      return std::nullopt;
    rootFetches.fetch_add(1, std::memory_order_relaxed);
    return ndn::Buffer(rootPayload.data(), rootPayload.size());
  };
  fetchers.fetchEncryptedLargeData = [&] (
      const ndn::Name& name, const ndn::Name& service)
    -> std::optional<ndn::Buffer> {
    if (name != sourceName || service != ndn::Name("/LLM/Qwen"))
      return std::nullopt;
    sourceFetches.fetch_add(1, std::memory_order_relaxed);
    return ndn::Buffer(source.data(), source.size());
  };
  NativeCanonicalOnnxAssemblerOptions options;
  options.cacheDir = (std::filesystem::temp_directory_path() /
                      "spec188-provider-reference-assembly").string();
  options.providerIdentity = projection.provider;
  options.workerLocation = providerAssemblyWorker();
  options.signManifest = [] (const std::string& manifest) {
    return std::string("spec188-provider-signature-") +
      providerAssemblyDigest(std::vector<std::uint8_t>(manifest.begin(), manifest.end()));
  };
  std::error_code cleanupError;
  std::filesystem::remove_all(options.cacheDir, cleanupError);

  const auto prepared = prepareNativeCanonicalOnnxRole(fetchers, projection, options);
  BOOST_REQUIRE(std::filesystem::is_regular_file(prepared.path));
  BOOST_CHECK_EQUAL(rootFetches.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(sourceFetches.load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(prepared.metadata.at("modelManifestDigest"),
                   projection.assembly.modelManifestDigest);
  BOOST_CHECK_EQUAL(prepared.metadata.at("assembledFrom"),
                    "canonical-root-post-selection");

  auto tampered = fetchers;
  tampered.fetchEncryptedLargeData = [source, sourceName] (
      const ndn::Name& name, const ndn::Name& service)
    -> std::optional<ndn::Buffer> {
    if (name != sourceName || service != ndn::Name("/LLM/Qwen"))
      return std::nullopt;
    auto mutated = source;
    mutated.front() ^= 0x01;
    return ndn::Buffer(mutated.data(), mutated.size());
  };
  BOOST_CHECK_EXCEPTION(
    prepareNativeCanonicalOnnxRole(tampered, projection, options),
    std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()).find("SOURCE_DIGEST_MISMATCH") !=
             std::string::npos;
    });
  std::filesystem::remove_all(options.cacheDir, cleanupError);
}

BOOST_AUTO_TEST_CASE(SelectionIdentityChangesRejectProviderArtifactReuse)
{
  auto projection = makeProviderAssemblyProjection(
    zeroDigest('a'), zeroDigest('b'), zeroDigest('c'), zeroDigest('d'));
  projection.canonicalArtifactName = "/spec188/provider/root";
  projection.assembly.selectedRole = "/Backbone";
  projection.assembly.role = "/Backbone";
  projection.assembly.recipeDigest = zeroDigest('e');
  projection.assembly.backendAbi = "onnxruntime-cpu-v1";
  projection.assembly.precision = "float32";
  projection.assembly.quantization = "none";
  projection.assembly.protectionEpoch = "epoch-1";
  projection.assembly.maxSourceBytes = 8;
  projection.assembly.maxAssembledBytes = 8;
  projection.requestId = "/spec188/provider/request";
  NativeRequestControl control;
  control.requestId = projection.requestId;
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);

  ProviderArtifactKey key;
  key.canonicalRootName = projection.canonicalArtifactName;
  key.canonicalRootDigest = projection.assembly.modelManifestDigest;
  key.role = projection.assembly.selectedRole;
  key.recipeDigest = projection.assembly.recipeDigest;
  key.backendAbi = projection.assembly.backendAbi;
  key.precision = projection.assembly.precision;
  key.quantization = projection.assembly.quantization;
  key.protectionEpoch = projection.assembly.protectionEpoch;
  key.protectionIdentity = projection.provider;
  key.sourceDigest = zeroDigest('f');

  const auto builder = [] (const NativeRequestControl&) {
    auto artifact = std::make_shared<PreparedProviderArtifact>();
    artifact->encryptedObjectName = "spec188-artifact";
    artifact->ciphertextDigest = zeroDigest('1');
    artifact->formatVersion = "spec188-test-v1";
    artifact->canonicalMetadataJson = "{}";
    artifact->ciphertextBytes = 1;
    return ProviderArtifactCache::BuildResult{std::move(artifact), {}};
  };
  ProviderArtifactCache cache(ProviderArtifactCacheConfig{
    1024 * 1024, 2, std::chrono::milliseconds(2000)});
  auto lease = cache.acquireWithRunner(key, projection, control, builder);
  BOOST_REQUIRE(lease);

  auto changed = projection;
  changed.assembly.recipeDigest = zeroDigest('6');
  BOOST_CHECK_EXCEPTION(
    cache.acquireWithRunner(key, changed, control, builder),
    std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()).find("KEY_MISMATCH") != std::string::npos;
    });
  changed = projection;
  changed.assembly.protectionEpoch = "epoch-2";
  BOOST_CHECK_EXCEPTION(
    cache.acquireWithRunner(key, changed, control, builder),
    std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()).find("KEY_MISMATCH") != std::string::npos;
    });
  lease = {};
  cache.stop();
}

BOOST_AUTO_TEST_CASE(ProviderArtifactCacheStopCancelsInFlightBuild)
{
  auto projection = makeProviderAssemblyProjection(
    zeroDigest('a'), zeroDigest('b'), zeroDigest('c'), zeroDigest('d'));
  projection.canonicalArtifactName = "/spec188/provider/lifecycle/root";
  projection.requestId = "/spec188/provider/lifecycle/request";
  NativeRequestControl control;
  control.requestId = projection.requestId;
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);

  ProviderArtifactKey key;
  key.sourceDigest = zeroDigest('e');
  key.canonicalSourceName = "/spec188/provider/lifecycle/source";
  key.canonicalRootName = projection.canonicalArtifactName;
  key.canonicalRootDigest = projection.assembly.modelManifestDigest;
  key.canonicalGraphDigest = projection.assembly.graphDigest;
  key.role = projection.assembly.selectedRole;
  key.recipeDigest = projection.assembly.recipeDigest;
  key.backendAbi = projection.assembly.backendAbi;
  key.device = "cpu";
  key.precision = projection.assembly.precision;
  key.quantization = projection.assembly.quantization;
  key.protectionEpoch = projection.assembly.protectionEpoch;
  key.protectionIdentity = projection.provider;

  ProviderArtifactCache cache(ProviderArtifactCacheConfig{
    4 * 1024 * 1024, 2, std::chrono::milliseconds(5000)});
  // Revoking the only waiter must retire its flight without stopping the
  // cache. The next same-key acquire below must still become a creator.
  bool revoked = false;
  auto withdrawn = control;
  withdrawn.cancelled = [&] { return revoked; };
  BOOST_CHECK_EXCEPTION(
    cache.acquireWithRunner(key, projection, withdrawn,
      [&] (const NativeRequestControl& job) -> ProviderArtifactCache::BuildResult {
        BOOST_REQUIRE(!job.cancelled());
        revoked = true;
        BOOST_REQUIRE(job.cancelled());
        throw std::runtime_error("withdrawn during assembly");
      }),
    std::runtime_error, [] (const auto& error) {
      return std::string(error.what()).find("withdrawn during assembly") != std::string::npos;
    });
  BOOST_CHECK(revoked);
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 0U);
  std::mutex gateMutex;
  std::condition_variable gateCondition;
  bool builderStarted = false;
  std::string failure;
  std::thread creator([&] {
    try {
      (void)cache.acquireWithRunner(
        key, projection, control,
        [&] (const NativeRequestControl& request) {
          {
            std::lock_guard<std::mutex> lock(gateMutex);
            builderStarted = true;
          }
          gateCondition.notify_all();
          std::unique_lock<std::mutex> lock(gateMutex);
          gateCondition.wait(lock, [&] {
            return request.cancelled && request.cancelled();
          });
          throw std::runtime_error("DI_PROVIDER_ARTIFACT_CANCELLED: stop fence");
          return ProviderArtifactCache::BuildResult{};
        });
    }
    catch (const std::exception& error) {
      std::lock_guard<std::mutex> lock(gateMutex);
      failure = error.what();
    }
  });
  bool started = false;
  {
    std::unique_lock<std::mutex> lock(gateMutex);
    started = gateCondition.wait_for(
      lock, std::chrono::seconds(2), [&] { return builderStarted; });
  }

  // stop() is the shared cancellation fence.  Wake the fixture only after
  // the cache has published its stopped state; the creator must then leave
  // without publishing an entry or retaining a lease.
  cache.stop();
  gateCondition.notify_all();
  creator.join();
  BOOST_REQUIRE(started);
  BOOST_CHECK_MESSAGE(
    failure.find("DI_PROVIDER_ARTIFACT_CANCELLED") != std::string::npos ||
      failure.find("RUNTIME_CLOSED") != std::string::npos,
    failure);
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 0U);
  BOOST_CHECK_EXCEPTION(
    cache.acquireWithRunner(key, projection, control,
      [] (const NativeRequestControl&) {
        return ProviderArtifactCache::BuildResult{};
      }),
    std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()).find("RUNTIME_CLOSED") !=
             std::string::npos;
    });
}

BOOST_AUTO_TEST_CASE(ProviderArtifactCacheStopPreservesActiveLeaseUntilRelease)
{
  auto projection = makeProviderAssemblyProjection(
    zeroDigest('a'), zeroDigest('b'), zeroDigest('c'), zeroDigest('d'));
  projection.canonicalArtifactName = "/spec188/provider/lifecycle/lease-root";
  projection.requestId = "/spec188/provider/lifecycle/lease-request";
  NativeRequestControl control;
  control.requestId = projection.requestId;
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);

  ProviderArtifactKey key;
  key.sourceDigest = zeroDigest('e');
  key.canonicalSourceName = "/spec188/provider/lifecycle/lease-source";
  key.canonicalRootName = projection.canonicalArtifactName;
  key.canonicalRootDigest = projection.assembly.modelManifestDigest;
  key.canonicalGraphDigest = projection.assembly.graphDigest;
  key.role = projection.assembly.selectedRole;
  key.recipeDigest = projection.assembly.recipeDigest;
  key.backendAbi = projection.assembly.backendAbi;
  key.device = "cpu";
  key.precision = projection.assembly.precision;
  key.quantization = projection.assembly.quantization;
  key.protectionEpoch = projection.assembly.protectionEpoch;
  key.protectionIdentity = projection.provider;

  ProviderArtifactCache cache(ProviderArtifactCacheConfig{
    4 * 1024 * 1024, 2, std::chrono::milliseconds(2000)});
  auto lease = cache.acquireWithRunner(
    key, projection, control,
    [] (const NativeRequestControl&) {
      auto artifact = std::make_shared<PreparedProviderArtifact>();
      artifact->encryptedObjectName = "spec188-lifecycle-artifact";
      artifact->ciphertextDigest = zeroDigest('f');
      artifact->formatVersion = "spec188-test-v1";
      artifact->canonicalMetadataJson = "{}";
      artifact->ciphertextBytes = 1;
      return ProviderArtifactCache::BuildResult{std::move(artifact), {}};
    });
  BOOST_REQUIRE(lease);
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 1U);

  // A stop fence may evict idle entries, but an active request lease keeps its
  // immutable artifact alive until the request releases it.
  cache.stop();
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 1U);
  BOOST_CHECK(lease);
  lease = {};
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 0U);
}

BOOST_AUTO_TEST_CASE(MemoryLifecycleAlternatesModelsAndReclaimsEvictedArtifacts)
{
  // This is a native owner probe: every artifact carries a custom deleter so
  // the assertion observes actual immutable source destruction instead of
  // inferring cleanup from cache counters alone.
  std::atomic<unsigned> destroyed{0};
  std::atomic<unsigned> builds{0};
  ProviderArtifactCache cache(ProviderArtifactCacheConfig{
    4 * 1024 * 1024, 1, std::chrono::milliseconds(2000)});

  auto makeIdentity = [] (char tag) {
    auto projection = makeProviderAssemblyProjection(
      zeroDigest(tag), zeroDigest('b'), zeroDigest('c'), zeroDigest('d'));
    projection.canonicalArtifactName =
      "/spec188/provider/memory/root-" + std::string(1, tag);
    projection.requestId =
      "/spec188/provider/memory/request-" + std::string(1, tag);
    ProviderArtifactKey key;
    key.sourceDigest = zeroDigest('e');
    key.canonicalSourceName =
      "/spec188/provider/memory/source-" + std::string(1, tag);
    key.canonicalRootName = projection.canonicalArtifactName;
    key.canonicalRootDigest = projection.assembly.modelManifestDigest;
    key.canonicalGraphDigest = projection.assembly.graphDigest;
    key.role = projection.assembly.selectedRole;
    key.recipeDigest = projection.assembly.recipeDigest;
    key.backendAbi = projection.assembly.backendAbi;
    key.device = "cpu";
    key.precision = projection.assembly.precision;
    key.quantization = projection.assembly.quantization;
    key.protectionEpoch = projection.assembly.protectionEpoch;
    key.protectionIdentity = projection.provider;
    return std::make_pair(std::move(projection), std::move(key));
  };

  auto acquire = [&] (char tag) {
    auto identity = makeIdentity(tag);
    NativeRequestControl control;
    control.requestId = identity.first.requestId;
    control.attempt = 1;
    control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    return cache.acquireWithRunner(
      identity.second, identity.first, control,
      [&destroyed, &builds, tag] (const NativeRequestControl&) {
        builds.fetch_add(1, std::memory_order_relaxed);
        auto bytes = std::shared_ptr<const std::vector<std::uint8_t>>(
          new std::vector<std::uint8_t>(64 * 1024, static_cast<std::uint8_t>(tag)),
          [&destroyed] (const std::vector<std::uint8_t>* value) {
            destroyed.fetch_add(1, std::memory_order_relaxed);
            delete value;
          });
        auto artifact = std::make_shared<PreparedProviderArtifact>();
        artifact->encryptedObjectName = "spec188-memory-artifact-" + std::string(1, tag);
        artifact->ciphertextDigest = zeroDigest(tag);
        artifact->formatVersion = "spec188-memory-v1";
        artifact->canonicalMetadataJson = "{}";
        artifact->ciphertextBytes = bytes->size();
        artifact->ciphertext = std::move(bytes);
        return ProviderArtifactCache::BuildResult{std::move(artifact), {}};
      });
  };

  auto first = acquire('a');
  BOOST_REQUIRE(first);
  first = {};
  auto second = acquire('b');
  BOOST_REQUIRE(second);
  BOOST_CHECK_EQUAL(destroyed.load(std::memory_order_relaxed), 1U);
  second = {};
  auto third = acquire('c');
  BOOST_REQUIRE(third);
  BOOST_CHECK_EQUAL(destroyed.load(std::memory_order_relaxed), 2U);
  BOOST_CHECK_EQUAL(builds.load(std::memory_order_relaxed), 3U);
  third = {};
  cache.stop();
  BOOST_CHECK_EQUAL(destroyed.load(std::memory_order_relaxed), 3U);
  BOOST_CHECK_EQUAL(cache.counters().activeLeases, 0U);
}

BOOST_AUTO_TEST_CASE(ProviderArtifactCacheEvictsDiskBackedProtectedDescriptor)
{
  const auto root = std::filesystem::temp_directory_path() /
                    "spec189-disk-backed-provider-cache";
  std::error_code cleanupError;
  std::filesystem::remove_all(root, cleanupError);
  std::filesystem::create_directories(root);

  auto makeIdentity = [] (char tag) {
    auto projection = makeProviderAssemblyProjection(
      zeroDigest(tag), zeroDigest('b'), zeroDigest('c'), zeroDigest('d'));
    projection.canonicalArtifactName =
      "/spec189/provider/disk/root-" + std::string(1, tag);
    projection.requestId =
      "/spec189/provider/disk/request-" + std::string(1, tag);
    ProviderArtifactKey key;
    key.sourceDigest = zeroDigest('e');
    key.canonicalSourceName =
      "/spec189/provider/disk/source-" + std::string(1, tag);
    key.canonicalRootName = projection.canonicalArtifactName;
    key.canonicalRootDigest = projection.assembly.modelManifestDigest;
    key.canonicalGraphDigest = projection.assembly.graphDigest;
    key.role = projection.assembly.selectedRole;
    key.recipeDigest = projection.assembly.recipeDigest;
    key.backendAbi = projection.assembly.backendAbi;
    key.device = "cpu";
    key.precision = projection.assembly.precision;
    key.quantization = projection.assembly.quantization;
    key.protectionEpoch = projection.assembly.protectionEpoch;
    key.protectionIdentity = projection.provider;
    return std::make_pair(std::move(projection), std::move(key));
  };

  ProviderArtifactCache cache(ProviderArtifactCacheConfig{
    4 * 1024 * 1024, 1, std::chrono::milliseconds(2000)});
  auto first = makeIdentity('a');
  NativeRequestControl firstControl;
  firstControl.requestId = first.first.requestId;
  firstControl.attempt = 1;
  firstControl.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  const auto firstPath = root / "a" / "model.onnx.cipher";
  std::filesystem::create_directories(firstPath.parent_path());
  std::ofstream(firstPath, std::ios::binary) << "cipher-a";
  std::atomic<unsigned> cleanups{0};
  auto build = [&] (const std::filesystem::path& path, char tag) {
    auto artifact = std::make_shared<PreparedProviderArtifact>();
    artifact->encryptedObjectName = "disk-backed";
    artifact->ciphertextDigest = zeroDigest(tag);
    artifact->formatVersion = "spec189-disk-backed-v1";
    artifact->canonicalMetadataJson = "{}";
    artifact->ciphertextBytes = std::filesystem::file_size(path);
    auto runner = std::make_shared<NativeModelRunnerSpec>();
    runner->role = "/LLM/Pipeline/Stage/0";
    runner->kind = "protected-template";
    runner->backend = "onnxruntime";
    runner->metadata["encryptedArtifactPath"] = path.string();
    return ProviderArtifactCache::BuildResult{
      std::move(artifact), std::move(runner), [&cleanups, path] {
        ++cleanups;
        std::error_code ignored;
        std::filesystem::remove_all(path.parent_path(), ignored);
      }};
  };
  auto lease = cache.acquireWithRunner(
    first.second, first.first, firstControl,
    [&] (const NativeRequestControl&) { return build(firstPath, 'a'); });
  BOOST_REQUIRE(lease);
  lease = {};

  auto second = makeIdentity('b');
  NativeRequestControl secondControl = firstControl;
  secondControl.requestId = second.first.requestId;
  const auto secondPath = root / "b" / "model.onnx.cipher";
  std::filesystem::create_directories(secondPath.parent_path());
  std::ofstream(secondPath, std::ios::binary) << "cipher-b";
  auto secondLease = cache.acquireWithRunner(
    second.second, second.first, secondControl,
    [&] (const NativeRequestControl&) { return build(secondPath, 'b'); });
  BOOST_REQUIRE(secondLease);
  BOOST_CHECK_EQUAL(cleanups.load(), 1U);
  BOOST_CHECK(!std::filesystem::exists(firstPath));
  secondLease = {};
  cache.stop();
  BOOST_CHECK_EQUAL(cleanups.load(), 2U);
  BOOST_CHECK(!std::filesystem::exists(secondPath));
}

BOOST_AUTO_TEST_CASE(ProviderArtifactCacheDefersCleanupForStoppedActiveLease)
{
  auto projection = makeProviderAssemblyProjection(
    zeroDigest('a'), zeroDigest('b'), zeroDigest('c'), zeroDigest('d'));
  projection.canonicalArtifactName = "/spec189/provider/deferred/root";
  projection.requestId = "/spec189/provider/deferred/request";
  ProviderArtifactKey key;
  key.sourceDigest = zeroDigest('e');
  key.canonicalSourceName = "/spec189/provider/deferred/source";
  key.canonicalRootName = projection.canonicalArtifactName;
  key.canonicalRootDigest = projection.assembly.modelManifestDigest;
  key.canonicalGraphDigest = projection.assembly.graphDigest;
  key.role = projection.assembly.selectedRole;
  key.recipeDigest = projection.assembly.recipeDigest;
  key.backendAbi = projection.assembly.backendAbi;
  key.device = "cpu";
  key.precision = projection.assembly.precision;
  key.quantization = projection.assembly.quantization;
  key.protectionEpoch = projection.assembly.protectionEpoch;
  key.protectionIdentity = projection.provider;
  NativeRequestControl control;
  control.requestId = projection.requestId;
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);

  const auto path = std::filesystem::temp_directory_path() /
                    "spec189-deferred-cleanup" / "model.onnx.cipher";
  std::error_code ignored;
  std::filesystem::remove_all(path.parent_path(), ignored);
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << "ciphertext";
  unsigned cleanups = 0;
  ProviderArtifactCache cache;
  auto lease = cache.acquireWithRunner(
    key, projection, control,
    [&] (const NativeRequestControl&) {
      auto artifact = std::make_shared<PreparedProviderArtifact>();
      artifact->encryptedObjectName = "deferred";
      artifact->ciphertextDigest = zeroDigest('f');
      artifact->formatVersion = "spec189-deferred-v1";
      artifact->canonicalMetadataJson = "{}";
      artifact->ciphertextBytes = std::filesystem::file_size(path);
      auto runner = std::make_shared<NativeModelRunnerSpec>();
      runner->metadata["encryptedArtifactPath"] = path.string();
      return ProviderArtifactCache::BuildResult{
        std::move(artifact), std::move(runner), [&] {
          ++cleanups;
          std::error_code error;
          std::filesystem::remove_all(path.parent_path(), error);
        }};
    });
  BOOST_REQUIRE(lease);
  cache.stop();
  BOOST_CHECK(std::filesystem::exists(path));
  lease = {};
  BOOST_CHECK_EQUAL(cleanups, 1U);
  BOOST_CHECK(!std::filesystem::exists(path));

  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << "ciphertext-again";
  ProviderArtifactCache cache2;
  auto lease2 = cache2.acquireWithRunner(
    key, projection, control,
    [&] (const NativeRequestControl&) {
      auto artifact = std::make_shared<PreparedProviderArtifact>();
      artifact->encryptedObjectName = "invalidated";
      artifact->ciphertextDigest = zeroDigest('f');
      artifact->formatVersion = "spec189-deferred-v1";
      artifact->canonicalMetadataJson = "{}";
      artifact->ciphertextBytes = std::filesystem::file_size(path);
      auto runner = std::make_shared<NativeModelRunnerSpec>();
      runner->metadata["encryptedArtifactPath"] = path.string();
      return ProviderArtifactCache::BuildResult{
        std::move(artifact), std::move(runner), [&] {
          ++cleanups;
          std::error_code error;
          std::filesystem::remove_all(path.parent_path(), error);
        }};
    });
  cache2.invalidate(key);
  BOOST_CHECK(std::filesystem::exists(path));

  // An invalidated generation must not be returned to a new request while
  // its old lease is still active.  The replacement build gets a distinct
  // immutable path; the old path remains pinned until lease2 is released.
  const auto replacementPath = std::filesystem::temp_directory_path() /
                               "spec189-deferred-cleanup-replacement" /
                               "model.onnx.cipher";
  std::filesystem::remove_all(replacementPath.parent_path(), ignored);
  std::filesystem::create_directories(replacementPath.parent_path());
  std::ofstream(replacementPath, std::ios::binary) << "replacement";
  NativeRequestControl replacementControl = control;
  replacementControl.requestId = projection.requestId + "/replacement";
  unsigned replacementBuilds = 0;
  auto replacementLease = cache2.acquireWithRunner(
    key, projection, replacementControl,
    [&] (const NativeRequestControl&) {
      ++replacementBuilds;
      auto artifact = std::make_shared<PreparedProviderArtifact>();
      artifact->encryptedObjectName = "replacement";
      artifact->ciphertextDigest = zeroDigest('f');
      artifact->formatVersion = "spec189-deferred-v1";
      artifact->canonicalMetadataJson = "{}";
      artifact->ciphertextBytes = std::filesystem::file_size(replacementPath);
      auto runner = std::make_shared<NativeModelRunnerSpec>();
      runner->metadata["encryptedArtifactPath"] = replacementPath.string();
      return ProviderArtifactCache::BuildResult{
        std::move(artifact), std::move(runner), [&] {
          ++cleanups;
          std::error_code error;
          std::filesystem::remove_all(replacementPath.parent_path(), error);
        }};
    });
  BOOST_REQUIRE(replacementLease);
  BOOST_CHECK_EQUAL(replacementBuilds, 1U);
  BOOST_CHECK(std::filesystem::exists(path));
  BOOST_CHECK(std::filesystem::exists(replacementPath));
  replacementLease = {};
  lease2 = {};
  cache2.stop();
  BOOST_CHECK_EQUAL(cleanups, 3U);
  BOOST_CHECK(!std::filesystem::exists(path));
BOOST_CHECK(!std::filesystem::exists(replacementPath));
}

BOOST_AUTO_TEST_CASE(ProtectedPlaintextCacheReusesAndErasesLeasedModel)
{
  const auto root = std::filesystem::temp_directory_path() /
    ("spec190-protected-plaintext-cache-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove_all(root, ignored);
  NativeProtectedPlaintextCache cache(root, 2);
  NativeProtectedPlaintextCacheKey key;
  key.encryptedArtifactDigest = zeroDigest('a');
  key.modelManifestDigest = zeroDigest('b');
  key.graphDigest = zeroDigest('c');
  key.initializerDigest = zeroDigest('d');
  key.role = "/role/P0";
  key.recipeDigest = zeroDigest('e');
  key.backendAbi = "onnxruntime-cpu";
  key.roleAssemblySpecDigest = zeroDigest('f');
  key.keyReferenceDigest = zeroDigest('0');
  NativeRequestControl control;
  control.requestId = "/spec190/cache/request";
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  unsigned builds = 0;
  const auto build = [&] (const std::filesystem::path& path) {
    ++builds;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << "tiny-onnx";
  };
  auto first = cache.acquire(key, control, 1024, build);
  BOOST_REQUIRE(first);
  BOOST_CHECK(!first.cacheHit());
  const auto cachedPath = first.path();
  BOOST_CHECK(std::filesystem::is_regular_file(cachedPath));
  auto second = cache.acquire(key, control, 1024, build);
  BOOST_REQUIRE(second);
  BOOST_CHECK(second.cacheHit());
  BOOST_CHECK_EQUAL(second.path().string(), cachedPath.string());
  BOOST_CHECK_EQUAL(builds, 1U);
  second = {};
  BOOST_CHECK(std::filesystem::exists(cachedPath));
  cache.stop();
  BOOST_CHECK(std::filesystem::exists(cachedPath));
  first = {};
  BOOST_CHECK(!std::filesystem::exists(cachedPath));
  std::filesystem::remove_all(root, ignored);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE_END()
