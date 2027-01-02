#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeRequestOptionsTransport.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/tensor-read-transport.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/llama/llama-cache-hint.hpp"
#include "ndn-service-framework/configured-actor-name.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/deployment-readiness.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/conflict-permit.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/execution-evidence-aggregation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactMaterializer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactPolicyAuthority.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactStaging.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalOnnxAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-kv-publication.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-source-transform.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-cancellation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedProvider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedArtifactStore.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV4.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/shared-model-source.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeStandaloneTokenizer.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeYoloMergeRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceProvider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderReadiness.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderSession.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeServiceManifest.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderArtifactCache.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderRunnerReuseCache.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeSessionCache.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/cuda-device-memory.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-logits-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/runtime-logging.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/statistics-file.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/work-statistics-json.hpp"
#include "onnx-kv-state-probe.hpp"
#include "provider-compute-benchmark.hpp"

#include "ndn-service-framework/detail/enrollment.hpp"
#include "ndn-service-framework/CertificatePublisher.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/ServiceProvider.hpp"
#include "ndn-service-framework/ServiceUser.hpp"
#include "ndnsf-distributed-repo/RepoTypes.hpp"
#include "ndn-service-framework/common.hpp"
#include "ndn-service-framework/controller-certificate.hpp"

#include <ndn-cxx/face.hpp>
#include <ndn-cxx/net/face-uri.hpp>
#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/key-params.hpp>
#include <ndn-cxx/security/validator-null.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/security/transform/base64-decode.hpp>
#include <ndn-cxx/security/transform/buffer-source.hpp>
#include <ndn-cxx/security/transform/stream-sink.hpp>
#include <ndn-cxx/util/segment-fetcher.hpp>
#include <ndn-cxx/util/sha256.hpp>
#include <ndn-cxx/util/io.hpp>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <chrono>
#include <csignal>
#include <cstring>
#include <cstdio>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include <unistd.h>

namespace {

using namespace ndnsf::di;
using ndnsf::di::detail::aggregateExecutionEvidence;

volatile std::sig_atomic_t g_shutdownRequested = 0;
volatile std::sig_atomic_t g_withdrawRequested = 0;

// Tokenizer decoding is provider-process immutable preparation.  Keep one
// digest-bound Rust tokenizer owner for all requests handled by this process;
// recreating it after every Selection needlessly occupies the critical path
// before protected-runtime preparation begins.
struct NativeGenerationDecoderCache
{
  std::mutex mutex;
  std::string digest;
  std::optional<NativeGenerationTextDecoders> decoders;
};

void
logProviderPreparationProgress(const NativeSelectionProjectionV3& projection,
                               const char* phase,
                               const char* detail = nullptr) noexcept
{
  try {
    std::ostringstream record;
    record << "NDNSF_DI_PROVIDER_PREPARATION phase="
           << (phase == nullptr ? "unknown" : phase)
           << " requestId=" << projection.requestId
           << " provider=" << projection.provider
           << " role=" << projection.assemblyContract().selectedRole
           << " detail=" << (detail == nullptr ? "" : detail);
    logRuntimeEvidence(record.str());
  }
  catch (...) {
    // Progress reporting must not fail preparation or bypass the shared sink.
  }
}

std::shared_ptr<ProtectedResidentAuthority>
makeProtectedResidentAuthority(
  const std::shared_ptr<OnnxRuntimeSessionCache>& sessionCache,
  const std::shared_ptr<NativeProviderRunnerReuseCache>& runnerCache)
{
  auto authority = std::make_shared<ProtectedResidentAuthority>();
  const std::weak_ptr<OnnxRuntimeSessionCache> weakSessionCache(sessionCache);
  const std::weak_ptr<NativeProviderRunnerReuseCache> weakRunnerCache(runnerCache);
  authority->setRetireCallback([weakSessionCache, weakRunnerCache] (
                                  const std::string& identity) {
    if (const auto cache = weakSessionCache.lock()) {
      cache->evict(identity);
    }
    if (const auto cache = weakRunnerCache.lock()) {
      cache->evictProtectedIdentity(identity);
    }
  });
  return authority;
}

ProtectedResidentIdentityV1
protectedResidentIdentityFor(const NativeSelectionProjectionV3& projection,
                             const ProtectedRuntime& runtime,
                             const std::string& providerBootId)
{
  ProtectedResidentIdentityV1 identity;
  identity.provider = projection.provider;
  identity.providerBootId = providerBootId;
  identity.role = projection.executionRole.roleId;
  identity.modelManifestDigest = projection.assemblyContract().modelManifestDigest;
  identity.graphDigest = projection.assemblyContract().graphDigest;
  identity.initializerDigest = projection.assemblyContract().canonicalInitializerDigest;
  identity.artifactDigest = projection.assemblyContract().artifactDigest;
  identity.recipeDigest = projection.assemblyContract().recipeDigest;
  identity.backend = projection.assemblyContract().backend;
  identity.backendAbi = projection.assemblyContract().backendAbi;
  identity.protectionEpoch = projection.selectedRoleContract().protectionEpoch;
  identity.planCoreDigest = projection.planCoreDigest;
  identity.planDigest = projection.planDigest;
  identity.securityPolicySnapshotDigest = projection.securityPolicySnapshotDigest;
  identity.grantDigest = projection.grantDigest;
  identity.fencingToken = runtime.binding().fencingToken;
  identity.revocationSequence = runtime.binding().revocationSequence;
  return identity;
}

void
requestShutdown(int)
{
  g_shutdownRequested = 1;
}

class PlaceholderDependencyIo final : public DependencyIo
{
public:
  std::future<TensorBundle>
  prefetchInput(const std::string&, const DependencyEdge& edge) final
  {
    throw std::logic_error("native provider check-only mode cannot fetch input: " +
                           edge.scope);
  }

  void
  publishOutput(const std::string&, const DependencyEdge&, const TensorBundle&) final
  {
    throw std::logic_error("native provider check-only mode cannot publish output");
  }
};

ProviderDiskMedia
parseProviderDiskMedia(const std::string& value);

struct Options
{
  std::string planPath;
  std::string manifestPath;
  std::string serviceName = "/AI/YOLO/2x2Inference";
  std::string providerName;
  std::string groupName;
  std::string controllerName;
  std::string trustSchema = "examples/trust-schema.conf";
  std::string bootstrapToken;
  std::string roles = "all";
  std::string artifactReferencesPath;
  std::string artifactCacheDir = "/tmp/ndnsf-di-native-artifacts";
  int artifactCacheMaxMiB = 8192;
  int exactPacketDiskMiB = 0;
  std::size_t tensorSegmentBytes = NativeProviderHandlerConfig{}.maxSegmentSize;
  // Each authenticated request keeps one resident per role, and a resident
  // holds its role template until the session ends. The default suits a few
  // requests; a longer session raises this explicitly.
  int artifactCacheEntries = 8;
  int runnerCacheEntries = 8;
  /** Explicit, opt-in load-time estimate in milliseconds per MiB of
   * ciphertext. Zero keeps the residency load cost unknown. */
  int loadEstimateMsPerMiB = 0;
  /** Same explicit opt-in for the assembly step of an acquisition. */
  int assemblyEstimateMsPerMiB = 0;
  /** Fixed session-establishment cost for an acquisition, in milliseconds. */
  int acquisitionSessionEstablishMs = 0;
  /** Conservative wait bound per queued item, in milliseconds. */
  int queueWaitBoundMsPerItem = 0;
  std::string cacheCompatibilitySourceDir;
  std::string sharedModelConfig;
  std::string ggufChatRuntimeConfig;
  std::string strataCacheRoot;
  // Sealed WAN denoise loop for the DiT role. It is part of the deployment
  // configuration, so a sampled run is reproducible from its configuration
  // identity rather than an operator environment variable.
  std::string wanDenoiseLoop;
  // Deployment-local standalone tokenizer.  It is deliberately configured
  // outside the Selection wire contract and bound to the authenticated
  // tokenizer digest only after Selection.
  std::string tokenizerJson;
  std::string statisticsFile;
  bool sampleKvStateValues = false;
  bool captureCompleteKvState = false;
  bool captureGgufBlocks = false;
  std::string captureLogitsOutput;
  // Optional comma-separated named-output capture list and a per-request bound
  // for complete KV capture. Zero means the built-in model-family default.
  std::uint64_t captureMaxRequestBytes = 0;
  std::string kvHandoffConfigPath;
  bool checkKvHandoffConfig = false;
  std::string repoServiceName = "/NDNSF/DistributedRepo";
  std::string repoProbeProvider;
  std::string experimentRepoProbe;
  int repoFetchTimeoutMs = 30000;
  // This is the complete post-Selection material-fetch plus native-worker
  // budget.  Keep it separate from dependency/readiness/control budgets.
  int assemblyTimeoutMs = 300000;
  int conversationRetentionMs = 300000;
  int repoAckTimeoutMs = 500;
  int repoPermissionWaitMs = 3000;
  int permissionWaitMs = 30000;
  std::size_t workers = 1;
  std::size_t handlerThreads = 4;
  std::size_t ackThreads = 2;
  bool compileTpOnnx = false;
  std::optional<int> runForMs;
  bool checkOnly = false;
  bool serve = false;
  bool selectionProvisioned = false;
  bool noServeCertificates = false;
  bool disableTokens = false;
  bool wiringCheckOnly = false;
  bool tracerDeterministicRunner = false;
  // Rollback-only check-mode switch.  A serving Provider must always use
  // request-scoped canonical assembly after Selection.
  bool allowPreassembledDiagnostic = false;
  bool enableAdmissionLease = false;
  bool allowSelectionGenerationOptions = false;
  NativeTensorAuthProfile tensorAuth = NATIVE_TENSOR_AUTH_PROFILES[0];
  bool segmentManifestEnabled = true;
  bool tensorOnDemand = false;
  ProviderBenchmark benchmark;
  std::uint32_t onnxCpuThreads = 1;
  bool requireExecutionLease = false;
  std::string conflictLeasePolicyPath;
  // Provider-local training configuration. Empty means this Provider serves no
  // training role and advertises no training capability.
  std::string trainingConfigPath;
  std::string executionPolicy;
  int admissionLeaseTtlMs = 60000;
  std::string selectionOfferKeyFile;
  std::string declaredCpuOps;
  // Spec 236: operator-declared resource caps. Zero keeps the quantity unknown.
  std::uint64_t limitCpuMillicores = 0;
  std::uint64_t limitMemoryMiB = 0;
  std::uint64_t limitDeviceMemoryMiB = 0;
  std::uint64_t limitDiskMiB = 0;
  std::uint64_t limitNicMbps = 0;
  std::string nicInterface;
  ProviderDiskMedia limitDiskMedia = ProviderDiskMedia::Unknown;
  std::string cudaArenaStrategy;
  std::string cudaGpuMemLimitMb;
  std::string offerBackend = "onnxruntime-cpu";
  std::vector<std::string> offerDevices;
  bool offerCanProvision = false;
  bool offerHasModel = false;
};

std::size_t
parseWorkers(const std::string& value, bool allowZero = false)
{
  std::size_t parsed = 0;
  const auto workers = static_cast<std::size_t>(std::stoul(value, &parsed));
  if (parsed != value.size() || value.find_first_not_of("0123456789") != std::string::npos ||
      (!allowZero && workers == 0)) {
    throw std::invalid_argument("invalid worker count: " + value);
  }
  return workers;
}

int
parsePositiveInt(const std::string& value, const std::string& optionName)
{
  const auto parsed = std::stoi(value);
  if (parsed <= 0) {
    throw std::invalid_argument(optionName + " must be greater than zero");
  }
  return parsed;
}

long long
epochMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string
sha256File(const std::string& path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input.good()) {
    throw std::runtime_error("cannot hash evidence file: " + path);
  }
  ndn::util::Sha256 digest;
  std::array<char, 65536> buffer{};
  while (input.good()) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto count = input.gcount();
    if (count > 0) {
      digest.update(ndn::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(buffer.data()), static_cast<std::size_t>(count)));
    }
  }
  auto hex = digest.toString();
  std::transform(hex.begin(), hex.end(), hex.begin(), [] (unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return "sha256:" + hex;
}

ndn::Buffer
textBuffer(const std::string& text)
{
  return ndn::Buffer(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
}

std::string
bufferText(const ndn::Buffer& payload)
{
  return std::string(reinterpret_cast<const char*>(payload.data()), payload.size());
}

struct NativeOfferSigner
{
  std::string keyId;
  std::function<std::string(const std::string&)> sign;
  std::shared_ptr<EVP_PKEY> key;
};

std::string
base64Encode(const std::vector<unsigned char>& value)
{
  if (value.empty()) {
    return {};
  }
  std::string output(4 * ((value.size() + 2) / 3), '\0');
  const auto size = EVP_EncodeBlock(
    reinterpret_cast<unsigned char*>(&output[0]), value.data(),
    static_cast<int>(value.size()));
  if (size < 0) {
    throw std::runtime_error("failed to base64-encode V3 Provider offer signature");
  }
  output.resize(static_cast<std::size_t>(size));
  return output;
}

NativeOfferSigner
loadNativeOfferSigner(const std::string& path)
{
  auto* rawBio = BIO_new_file(path.c_str(), "rb");
  if (rawBio == nullptr) {
    throw std::runtime_error("cannot open selection offer signing key: " + path);
  }
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(rawBio, &BIO_free);
  auto* rawKey = PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr);
  if (rawKey == nullptr) {
    throw std::runtime_error("invalid selection offer signing key: " + path);
  }
  std::shared_ptr<EVP_PKEY> key(rawKey, &EVP_PKEY_free);
  if (EVP_PKEY_base_id(key.get()) != EVP_PKEY_ED25519) {
    throw std::runtime_error("selection offer signing key must be Ed25519");
  }

  std::size_t publicSize = 0;
  if (EVP_PKEY_get_raw_public_key(key.get(), nullptr, &publicSize) != 1 ||
      publicSize == 0) {
    throw std::runtime_error("failed to derive selection offer public key");
  }
  std::vector<std::uint8_t> publicKey(publicSize);
  if (EVP_PKEY_get_raw_public_key(key.get(), publicKey.data(), &publicSize) != 1) {
    throw std::runtime_error("failed to read selection offer public key");
  }
  publicKey.resize(publicSize);
  ndn::util::Sha256 publicDigest;
  publicDigest.update(ndn::span<const std::uint8_t>(publicKey.data(), publicKey.size()));
  auto keyId = publicDigest.toString();
  std::transform(keyId.begin(), keyId.end(), keyId.begin(), [] (unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });

  NativeOfferSigner result;
  result.keyId = "sha256:" + keyId;
  result.key = key;
  result.sign = [key = std::move(key)] (const std::string& digest) {
    auto* rawContext = EVP_MD_CTX_new();
    if (rawContext == nullptr) {
      throw std::runtime_error("failed to allocate V3 Provider offer signer");
    }
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>
      context(rawContext, &EVP_MD_CTX_free);
    if (EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr, key.get()) != 1) {
      throw std::runtime_error("failed to initialize V3 Provider offer signer");
    }
    std::size_t signatureSize = 0;
    if (EVP_DigestSign(
          context.get(), nullptr, &signatureSize,
          reinterpret_cast<const unsigned char*>(digest.data()), digest.size()) != 1 ||
        signatureSize == 0) {
      throw std::runtime_error("failed to size V3 Provider offer signature");
    }
    std::vector<unsigned char> signature(signatureSize);
    if (EVP_DigestSign(
          context.get(), signature.data(), &signatureSize,
          reinterpret_cast<const unsigned char*>(digest.data()), digest.size()) != 1) {
      throw std::runtime_error("failed to sign V3 Provider offer");
    }
    signature.resize(signatureSize);
    return base64Encode(signature);
  };
  return result;
}

std::string
signNativeAssemblyManifest(ndn::KeyChain& keyChain,
                           const ndn::security::Certificate& providerCert,
                           const std::string& manifestBytes)
{
  ndn::Data signedManifest(ndn::Name("/NDNSF-DI/ASSEMBLY-MANIFEST"));
  signedManifest.setContent(ndn::span<const std::uint8_t>(
    reinterpret_cast<const std::uint8_t*>(manifestBytes.data()),
    manifestBytes.size()));
  keyChain.sign(
    signedManifest,
    ndn::security::signingByCertificate(providerCert));
  const auto signature = signedManifest.getSignatureValue();
  if (signature.value_size() == 0) {
    return {};
  }
  return ndn_service_framework::selectionGatedHex(
    ndn::span<const std::uint8_t>(
      signature.value_begin(), signature.value_size()));
}

std::string
nativeTracerLeaseId(const std::string& providerName)
{
  static std::atomic<std::uint64_t> counter{0};
  return "native-tracer-lease-" + std::to_string(epochMs()) + "-" +
         std::to_string(++counter) + "-" + std::to_string(std::hash<std::string>{}(providerName));
}

std::string
nativeTracerLeaseProof(const std::vector<std::string>& allowedRoles)
{
  if (allowedRoles.size() == 1) {
    return "role=" + allowedRoles.front();
  }
  return "";
}

std::vector<std::string>
splitCsv(const std::string& value)
{
  std::vector<std::string> items;
  std::stringstream input(value);
  std::string item;
  while (std::getline(input, item, ',')) {
    item.erase(item.begin(),
               std::find_if(item.begin(), item.end(), [] (unsigned char ch) {
                 return !std::isspace(ch);
               }));
    item.erase(std::find_if(item.rbegin(), item.rend(), [] (unsigned char ch) {
                 return !std::isspace(ch);
               }).base(),
               item.end());
    if (!item.empty()) {
      items.push_back(item);
    }
  }
  return items;
}

std::vector<std::string>
splitNames(const std::string& value)
{
  std::vector<std::string> names;
  std::stringstream input(value);
  std::string current;
  while (std::getline(input, current, ',')) {
    if (!current.empty()) {
      names.push_back(current);
    }
  }
  return names;
}

std::vector<std::string>
outputScopesFromMetadata(const NativeModelRunnerSpec& spec)
{
  std::vector<std::string> scopes;
  auto direct = spec.metadata.find("outputScope");
  if (direct != spec.metadata.end() && !direct->second.empty()) {
    scopes.push_back(direct->second);
  }
  for (std::size_t index = 0;; ++index) {
    auto found = spec.metadata.find("outputScope." + std::to_string(index));
    if (found == spec.metadata.end()) {
      break;
    }
    if (!found->second.empty()) {
      scopes.push_back(found->second);
    }
  }
  if (scopes.empty()) {
    scopes.push_back("final-response");
  }
  return scopes;
}

std::vector<std::uint8_t>
float32Payload(const std::vector<float>& values)
{
  std::vector<std::uint8_t> payload(values.size() * sizeof(float));
  std::memcpy(payload.data(), values.data(), payload.size());
  return payload;
}

double
metadataDoubleValue(const NativeModelRunnerSpec& spec,
                    const std::string& key,
                    double fallback = 0.0)
{
  const auto found = spec.metadata.find(key);
  if (found == spec.metadata.end() || found->second.empty()) {
    return fallback;
  }
  return std::stod(found->second);
}

std::shared_ptr<NativeModelRunner>
makeTracerDeterministicRunner(const NativeModelRunnerSpec& spec)
{
  return makeNativeModelRunner(
    [spec] (const RoleExecutionContext&) {
      const auto executionDelayMs = metadataDoubleValue(spec, "executionDelayMs");
      if (executionDelayMs > 0.0) {
        std::this_thread::sleep_for(
          std::chrono::duration<double, std::milli>(executionDelayMs));
      }
      auto outputNames = splitNames(spec.metadata.count("output_tensors") ?
                                    spec.metadata.at("output_tensors") : "");
      if (outputNames.empty()) {
        outputNames.push_back("output");
      }
      std::vector<NamedTensor> outputs;
      outputs.reserve(outputNames.size());
      std::vector<std::int64_t> outputShape{1, 1};
      if (spec.role == "/Backbone") {
        outputShape = {1, 16};
      }
      else if (spec.role.find("/Head/") != std::string::npos) {
        outputShape = {1, 8};
      }
      else if (spec.role == "/Merge") {
        outputShape = {1, 4};
      }
      float value = 1.0f;
      for (const auto& name : outputNames) {
        const auto elementCount = static_cast<std::size_t>(
          std::accumulate(outputShape.begin(), outputShape.end(), std::int64_t{1},
                          [] (std::int64_t total, std::int64_t dimension) {
                            return total * dimension;
                          }));
        std::vector<float> values(elementCount, value);
        outputs.push_back(makeFloat32Tensor(name, outputShape, float32Payload(values)));
        value += 1.0f;
      }
      const bool forceEncodedOutput =
        spec.metadata.find("forceOutputBundle") != spec.metadata.end();
      std::map<std::string, TensorBundle> byScope;
      for (const auto& scope : outputScopesFromMetadata(spec)) {
        if (outputs.size() == 1 && !forceEncodedOutput) {
          TensorBundle bundle;
          bundle.name = outputs.front().name;
          bundle.payload = outputs.front().payload;
          bundle.expectedBytes = bundle.payload.size();
          byScope.emplace(scope, std::move(bundle));
        }
        else {
          byScope.emplace(scope, makeEncodedTensorBundle(scope, outputs));
        }
      }
      return byScope;
    });
}

std::string
jsonEscape(const std::string& text)
{
  std::ostringstream output;
  for (const auto ch : text) {
    switch (ch) {
      case '\\':
        output << "\\\\";
        break;
      case '"':
        output << "\\\"";
        break;
      case '\n':
        output << "\\n";
        break;
      case '\r':
        output << "\\r";
        break;
      case '\t':
        output << "\\t";
        break;
      default:
        output << ch;
        break;
    }
  }
  return output.str();
}

std::vector<std::uint8_t>
decodeBase64Payload(const std::string& encoded)
{
  namespace transform = ndn::security::transform;
  std::stringstream output;
  transform::bufferSource(std::string_view(encoded)) >>
    transform::base64Decode() >>
    transform::streamSink(output);
  const auto decoded = output.str();
  return std::vector<std::uint8_t>(decoded.begin(), decoded.end());
}

std::vector<std::uint8_t>
decodeRepoFetchResponse(const ndn_service_framework::ResponseMessage& response)
{
  const auto buffer = response.getPayload();
  const std::string text(buffer.begin(), buffer.end());
  std::istringstream input(text);
  boost::property_tree::ptree root;
  boost::property_tree::read_json(input, root);
  return decodeBase64Payload(root.get<std::string>("payloadB64"));
}

struct RepoSegmentFetchPlan
{
  std::string dataName;
  std::vector<std::string> forwardingHints;
  std::size_t segmentCount = 0;
};

std::vector<std::string>
parseStringArray(const boost::property_tree::ptree& node, const std::string& key)
{
  std::vector<std::string> values;
  const auto child = node.get_child_optional(key);
  if (!child) {
    return values;
  }
  for (const auto& item : child.get()) {
    values.push_back(item.second.get_value<std::string>());
  }
  return values;
}

std::optional<RepoSegmentFetchPlan>
repoSegmentFetchPlanFromManifestJson(const std::string& manifestJson)
{
  if (manifestJson.empty()) {
    return std::nullopt;
  }
  std::istringstream input(manifestJson);
  boost::property_tree::ptree manifest;
  boost::property_tree::read_json(input, manifest);

  RepoSegmentFetchPlan plan;
  plan.segmentCount = manifest.get<std::size_t>("segmentCount", 0);
  const auto locations = manifest.get_child_optional("segmentLocations");
  if (locations) {
    for (const auto& item : locations.get()) {
      const auto& location = item.second;
      const auto dataName = location.get<std::string>("dataName", "");
      if (dataName.empty()) {
        continue;
      }
      const auto start = location.get<std::size_t>("start", 0);
      const auto end = location.get<std::size_t>("end", start);
      if (plan.segmentCount > 0 && start != 0 && end + 1 < plan.segmentCount) {
        continue;
      }
      plan.dataName = dataName;
      plan.forwardingHints = parseStringArray(location, "hints");
      const auto repoNode = location.get<std::string>("repoNode", "");
      if (plan.forwardingHints.empty() && !repoNode.empty() &&
          dataName.rfind(repoNode, 0) != 0) {
        plan.forwardingHints.push_back(repoNode);
      }
      return plan;
    }
  }

  const auto dataNames = parseStringArray(manifest, "replicaDataNames");
  if (!dataNames.empty()) {
    plan.dataName = dataNames.front();
    const auto replicaNodes = parseStringArray(manifest, "replicaNodes");
    if (!replicaNodes.empty() && plan.dataName.rfind(replicaNodes.front(), 0) != 0) {
      plan.forwardingHints.push_back(replicaNodes.front());
    }
    return plan;
  }
  return std::nullopt;
}

std::vector<std::uint8_t>
fetchSegmentedRepoObjectSync(ndn::Face& face,
                             const RepoSegmentFetchPlan& plan,
                             int timeoutMs)
{
  bool done = false;
  std::optional<std::string> error;
  std::vector<std::uint8_t> payload;

  ndn::Interest interest(ndn::Name(plan.dataName));
  interest.setCanBePrefix(true);
  interest.setMustBeFresh(false);
  interest.setInterestLifetime(ndn::time::milliseconds(4000));
  if (!plan.forwardingHints.empty()) {
    std::vector<ndn::Name> hints;
    hints.reserve(plan.forwardingHints.size());
    for (const auto& hint : plan.forwardingHints) {
      if (!hint.empty()) {
        hints.emplace_back(hint);
      }
    }
    interest.setForwardingHint(std::move(hints));
  }

  ndn::SegmentFetcher::Options fetchOptions;
  fetchOptions.probeLatestVersion = false;
  fetchOptions.useConstantCwnd = true;
  fetchOptions.initCwnd = 8.0;
  fetchOptions.maxTimeout = ndn::time::milliseconds(timeoutMs);
  fetchOptions.interestLifetime = ndn::time::milliseconds(4000);
  auto validator = std::make_shared<ndn::security::ValidatorNull>();
  auto fetcher = ndn::SegmentFetcher::start(face, interest, *validator, fetchOptions);
  fetcher->onComplete.connect(
    [&] (ndn::ConstBufferPtr buffer) {
      payload.assign(buffer->begin(), buffer->end());
      done = true;
    });
  fetcher->onError.connect(
    [&] (uint32_t code, const std::string& message) {
      error = "repo segmented fetch error " + std::to_string(code) + ": " + message;
      done = true;
    });

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs + 1000);
  while (!done && std::chrono::steady_clock::now() < deadline) {
    face.processEvents(ndn::time::milliseconds(10));
  }
  if (!done) {
    throw std::runtime_error("repo segmented fetch did not complete before local deadline for " +
                             plan.dataName);
  }
  if (error) {
    throw std::runtime_error(*error);
  }
  return payload;
}

ndn::security::Certificate
getOrCreateIdentity(ndn::KeyChain& keyChain, const ndn::Name& identity)
{
  try {
    return keyChain.getPib().getIdentity(identity).getDefaultKey().getDefaultCertificate();
  }
  catch (const std::exception&) {
    return keyChain.createIdentity(identity, ndn::RsaKeyParams(2048))
      .getDefaultKey().getDefaultCertificate();
  }
}

ndn::security::Certificate
loadControllerCertificate(const ndn::Name& controller,
                          ndn::KeyChain& keyChain)
{
  return ndn_service_framework::loadControllerCertificate(
    keyChain, controller, std::getenv("NDNSF_CONTROLLER_CERT_FILE"));
}

Options
parseArgs(int argc, char** argv)
{
  Options options;
  std::optional<bool> manifestOverride;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto readValue = [&] {
      if (i + 1 >= argc) {
        throw std::invalid_argument("missing value for " + arg);
      }
      return std::string(argv[++i]);
    };

    if (arg == "--compute-benchmark") {
      options.benchmark.suite = readValue();
    }
    else if (arg == "--compute-benchmark-digest") {
      options.benchmark.digest = readValue();
    }
    else if (arg == "--compute-benchmark-store") {
      options.benchmark.store = readValue();
    }
    else if (arg == "--plan") {
      options.planPath = readValue();
    }
    else if (arg == "--manifest") {
      options.manifestPath = readValue();
    }
    else if (arg == "--service") {
      options.serviceName = readValue();
    }
    else if (arg == "--provider") {
      options.providerName = readValue();
    }
    else if (arg == "--group") {
      options.groupName = readValue();
    }
    else if (arg == "--controller") {
      options.controllerName = readValue();
    }
    else if (arg == "--trust-schema") {
      options.trustSchema = readValue();
    }
    else if (arg == "--bootstrap-token") {
      options.bootstrapToken = readValue();
    }
    else if (arg == "--roles") {
      options.roles = readValue();
    }
    else if (arg == "--artifact-references") {
      options.artifactReferencesPath = readValue();
    }
    else if (arg == "--artifact-cache-dir") {
      options.artifactCacheDir = readValue();
    }
    else if (arg == "--artifact-cache-entries") {
      const auto value = readValue();
      options.artifactCacheEntries = parsePositiveInt(value, arg);
    }
    else if (arg == "--runner-cache-entries") {
      const auto value = readValue();
      options.runnerCacheEntries = value == "0" ? 0 : parsePositiveInt(value, arg);
    }
    else if (arg == "--load-estimate-ms-per-mib") {
      const auto value = readValue();
      options.loadEstimateMsPerMiB = value == "0" ? 0 : parsePositiveInt(value, arg);
    }
    else if (arg == "--queue-wait-bound-ms-per-item") {
      const auto value = readValue();
      options.queueWaitBoundMsPerItem = value == "0" ? 0 : parsePositiveInt(value, arg);
    }
    else if (arg == "--acquisition-session-establish-ms") {
      const auto value = readValue();
      options.acquisitionSessionEstablishMs = value == "0" ? 0 : parsePositiveInt(value, arg);
    }
    else if (arg == "--assembly-estimate-ms-per-mib") {
      const auto value = readValue();
      options.assemblyEstimateMsPerMiB = value == "0" ? 0 : parsePositiveInt(value, arg);
    }
    else if (arg == "--artifact-cache-max-mib") {
      const auto value = readValue();
      if (value.empty() || !std::all_of(value.begin(), value.end(), [] (unsigned char c) {
            return c >= '0' && c <= '9';
          }))
        throw std::invalid_argument(arg + " must be a positive integer in MiB");
      options.artifactCacheMaxMiB = parsePositiveInt(value, arg);
    }
    else if (arg == "--experiment-shared-model") {
      options.sharedModelConfig = readValue();
    }
    else if (arg == "--cache-compatibility-source-dir") {
      options.cacheCompatibilitySourceDir = readValue();
    }
    else if (arg == "--gguf-strata-cache-root") {
      options.strataCacheRoot = readValue();
    }
    else if (arg == "--gguf-chat-runtime-config") {
      options.ggufChatRuntimeConfig = readValue();
    }
    else if (arg == "--exact-packet-disk-mib") {
      options.exactPacketDiskMiB = parsePositiveInt(readValue(), arg);
      if (options.exactPacketDiskMiB > (128 << 10))
        throw std::invalid_argument(arg + " exceeds the Provider exact packet disk ceiling");
    }
    else if (arg == "--tensor-segment-bytes") {
      const auto value = readValue();
      if (value.empty() || !std::all_of(value.begin(), value.end(), [](unsigned char c) {
            return c >= '0' && c <= '9';
          }))
        throw std::invalid_argument(arg + " must be a positive integer in bytes");
      options.tensorSegmentBytes = parsePositiveInt(value, arg);
      if (options.tensorSegmentBytes > ndn::MAX_NDN_PACKET_SIZE)
        throw std::invalid_argument(arg + " exceeds the NDN packet ceiling");
    }
    else if (arg == "--tokenizer-json") {
      options.tokenizerJson = readValue();
    }
    else if (arg == "--kv-handoff-config") {
      options.kvHandoffConfigPath = readValue();
    }
    else if (arg == "--check-kv-handoff-config") {
      options.checkKvHandoffConfig = true;
    }
    else if (arg == "--statistics-file") {
      options.statisticsFile = readValue();
    }
    else if (arg == "--sample-kv-state-values") {
      options.sampleKvStateValues = true;
    }
    else if (arg == "--capture-complete-kv-state") {
      options.captureCompleteKvState = true;
    }
    else if (arg == "--capture-gguf-blocks") {
      options.captureGgufBlocks = true;
    }
    else if (arg == "--capture-logits-output") {
      options.captureLogitsOutput = readValue();
    }
    else if (arg == "--capture-max-request-bytes") {
      const auto value = readValue();
      if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument(arg + " must be a positive integer in bytes");
      options.captureMaxRequestBytes = std::stoull(value);
      if (options.captureMaxRequestBytes == 0 ||
          options.captureMaxRequestBytes > MAX_COMPLETE_KV_CAPTURE_BYTES)
        throw std::invalid_argument(arg + " exceeds the qualification byte ceiling");
    }
    else if (arg == "--repo-service") {
      options.repoServiceName = readValue();
    }
    else if (arg == "--repo-probe-provider") {
      options.repoProbeProvider = readValue();
    }
    else if (arg == "--experiment-repo-probe") {
      options.experimentRepoProbe = readValue();
      if (options.experimentRepoProbe != "request-only" &&
          options.experimentRepoProbe != "startup" && options.experimentRepoProbe != "periodic")
        throw std::invalid_argument("invalid Repo probe schedule");
    }
    else if (arg == "--repo-fetch-timeout-ms") {
      options.repoFetchTimeoutMs = parsePositiveInt(readValue(), "--repo-fetch-timeout-ms");
    }
    else if (arg == "--assembly-timeout-ms") {
      options.assemblyTimeoutMs = parsePositiveInt(readValue(), "--assembly-timeout-ms");
    }
    else if (arg == "--conversation-retention-ms") {
      const auto value = readValue();
      if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("--conversation-retention-ms must be an integer in [1,3600000]");
      options.conversationRetentionMs = parsePositiveInt(value, "--conversation-retention-ms");
      if (options.conversationRetentionMs > 3600000)
        throw std::invalid_argument("--conversation-retention-ms must be in [1,3600000]");
    }
    else if (arg == "--repo-ack-timeout-ms") {
      options.repoAckTimeoutMs = parsePositiveInt(readValue(), "--repo-ack-timeout-ms");
    }
    else if (arg == "--repo-permission-wait-ms") {
      options.repoPermissionWaitMs = parsePositiveInt(readValue(), "--repo-permission-wait-ms");
    }
    else if (arg == "--permission-wait-ms") {
      options.permissionWaitMs = parsePositiveInt(readValue(), "--permission-wait-ms");
    }
    else if (arg == "--workers") {
      options.workers = parseWorkers(readValue());
    }
    else if (arg == "--handler-threads") {
      options.handlerThreads = parseWorkers(readValue());
    }
    else if (arg == "--ack-threads") {
      options.ackThreads = parseWorkers(readValue(), true);
    }
    else if (arg == "--compile-tp-onnx") {
      options.compileTpOnnx = true;
    }
    else if (arg == "--check-only") {
      options.checkOnly = true;
    }
    else if (arg == "--serve") {
      options.serve = true;
    }
    else if (arg == "--run-for-ms") {
      options.runForMs = parsePositiveInt(readValue(), "--run-for-ms");
    }
    else if (arg == "--no-serve-certificates") {
      options.noServeCertificates = true;
    }
    else if (arg == "--disable-tokens") {
      options.disableTokens = true;
    }
    else if (arg == "--wiring-check-only") {
      options.wiringCheckOnly = true;
    }
    else if (arg == "--tracer-deterministic-runner") {
      options.tracerDeterministicRunner = true;
    }
    else if (arg == "--allow-preassembled-diagnostic") {
      options.allowPreassembledDiagnostic = true;
    }
    else if (arg == "--allow-selection-generation-options") {
      options.allowSelectionGenerationOptions = true;
    }
    else if (arg == "--tensor-auth") {
      const auto value = readValue();
      const auto found = std::find_if(std::begin(NATIVE_TENSOR_AUTH_PROFILES),
        std::end(NATIVE_TENSOR_AUTH_PROFILES), [&](const auto& item) { return value == item.name; });
      if (found == std::end(NATIVE_TENSOR_AUTH_PROFILES))
        throw std::invalid_argument("invalid --tensor-auth: " + value);
      options.tensorAuth = *found;
    }
    else if (arg == "--tensor-on-demand") {
      options.tensorOnDemand = true;
    }
    else if (arg == "--enable-segment-manifest") {
      manifestOverride = true;
    }
    else if (arg == "--disable-segment-manifest") {
      manifestOverride = false;
    }
    else if (arg == "--enable-admission-lease") {
      options.enableAdmissionLease = true;
    }
    else if (arg == "--require-execution-lease") {
      options.requireExecutionLease = true;
    }
    else if (arg == "--conflict-lease-policy") {
      options.conflictLeasePolicyPath = readValue();
    }
    else if (arg == "--training-config") {
      options.trainingConfigPath = readValue();
    }
    else if (arg == "--selection-provisioned") {
      options.selectionProvisioned = true;
    }
    else if (arg == "--execution-policy") {
      options.executionPolicy = readValue();
    }
    else if (arg == "--admission-lease-ttl-ms") {
      options.admissionLeaseTtlMs = parsePositiveInt(readValue(), "--admission-lease-ttl-ms");
    }
    else if (arg == "--selection-offer-key-file") {
      options.selectionOfferKeyFile = readValue();
    }
    else if (arg == "--declared-cpu-ops") {
      options.declaredCpuOps = readValue();
    }
    else if (arg == "--onnx-cpu-threads") {
      options.onnxCpuThreads = parsePositiveInt(readValue(), arg);
      if (options.onnxCpuThreads > 4096)
        throw std::invalid_argument("--onnx-cpu-threads exceeds the CPU budget ceiling");
    }
    else if (arg == "--limit-cpu-millicores") {
      options.limitCpuMillicores =
        parsePositiveInt(readValue(), "--limit-cpu-millicores");
    }
    else if (arg == "--limit-memory-mib") {
      options.limitMemoryMiB = parsePositiveInt(readValue(), "--limit-memory-mib");
    }
    else if (arg == "--limit-device-memory-mib") {
      options.limitDeviceMemoryMiB = parsePositiveInt(readValue(), "--limit-device-memory-mib");
    }
    else if (arg == "--limit-disk-mib") {
      options.limitDiskMiB = parsePositiveInt(readValue(), "--limit-disk-mib");
    }
    else if (arg == "--limit-nic-mbps") {
      options.limitNicMbps = parsePositiveInt(readValue(), "--limit-nic-mbps");
    }
    else if (arg == "--nic-interface") {
      options.nicInterface = readValue();
      if (!isProviderNetworkInterfaceName(options.nicInterface))
        throw std::invalid_argument("invalid --nic-interface");
    }
    else if (arg == "--disk-media") {
      options.limitDiskMedia = parseProviderDiskMedia(readValue());
    }
    else if (arg == "--cuda-arena-strategy") {
      options.cudaArenaStrategy = readValue();
    }
    else if (arg == "--cuda-gpu-mem-limit-mb") {
      options.cudaGpuMemLimitMb = readValue();
    }
    else if (arg == "--wan-denoise-loop") {
      options.wanDenoiseLoop = readValue();
    }
    else if (arg == "--offer-backend") {
      options.offerBackend = readValue();
    }
    else if (arg == "--offer-device") {
      options.offerDevices.push_back(readValue());
    }
    else if (arg == "--offer-can-provision") {
      options.offerCanProvision = true;
    }
    else if (arg == "--offer-has-model") {
      options.offerHasModel = true;
    }
    else {
      throw std::invalid_argument("unknown argument: " + arg);
    }
  }

  if (!options.experimentRepoProbe.empty() && (!options.serve || options.repoProbeProvider.empty()))
    throw std::invalid_argument("Repo probe experiment requires a serving Provider and Repo");
  if (!options.benchmark.suite.empty()) {
    if (options.checkOnly || options.serve != options.selectionProvisioned ||
        !options.planPath.empty() || !options.manifestPath.empty() ||
        options.benchmark.store.empty() || options.benchmark.digest.empty())
      throw std::invalid_argument("invalid compute benchmark mode or missing store/digest");
    if (!options.serve) return options;
  }
  else if (!options.benchmark.digest.empty() || !options.benchmark.store.empty()) {
    throw std::invalid_argument("benchmark options require --compute-benchmark");
  }
  if (options.selectionProvisioned) {
    if (!options.serve || options.checkOnly || options.selectionOfferKeyFile.empty() ||
        !options.planPath.empty() || !options.manifestPath.empty() ||
        options.roles != "all" || !options.tokenizerJson.empty() ||
        options.enableAdmissionLease || options.offerHasModel ||
        !options.kvHandoffConfigPath.empty() ||
        options.executionPolicy == "LEGACY_READY_SET_V1") {
      throw std::invalid_argument(
        "--selection-provisioned requires --serve and a signed offer without startup model roles");
    }
    options.offerCanProvision = true;
    options.requireExecutionLease = true;
  }
  else if (options.planPath.empty()) {
    throw std::invalid_argument("--plan is required");
  }
  if (!options.conflictLeasePolicyPath.empty() && !options.selectionProvisioned) {
    throw std::invalid_argument("--conflict-lease-policy requires --selection-provisioned");
  }
  if (!options.trainingConfigPath.empty() && !options.selectionProvisioned) {
    throw std::invalid_argument("--training-config requires --selection-provisioned");
  }
  if (!options.selectionProvisioned && options.manifestPath.empty()) {
    throw std::invalid_argument("--manifest is required");
  }
  if (!options.selectionProvisioned && options.tokenizerJson.empty()) {
    if (const char* tokenizer = std::getenv("NDNSF_DI_TOKENIZER_JSON");
        tokenizer != nullptr && *tokenizer != '\0') {
      options.tokenizerJson = tokenizer;
    }
  }
  if (options.wiringCheckOnly && !options.checkOnly) {
    throw std::invalid_argument("--wiring-check-only requires --check-only");
  }
  if (options.allowPreassembledDiagnostic && !options.checkOnly) {
    throw std::invalid_argument(
      "--allow-preassembled-diagnostic is restricted to --check-only");
  }
  if (!options.sharedModelConfig.empty() &&
      (!options.serve || !options.selectionProvisioned ||
       !std::filesystem::path(options.sharedModelConfig).is_absolute() ||
       !options.cacheCompatibilitySourceDir.empty())) {
    throw std::invalid_argument("experimental shared model requires Selection and no source override");
  }
  if (!options.cacheCompatibilitySourceDir.empty()) {
    if (!options.serve)
      throw std::invalid_argument(
        "--cache-compatibility-source-dir requires --serve");
    if (!std::filesystem::path(options.cacheCompatibilitySourceDir).is_absolute())
      throw std::invalid_argument(
        "--cache-compatibility-source-dir must be absolute");
  }
  if (!options.executionPolicy.empty() &&
      options.executionPolicy != "DATA_DRIVEN_V2" &&
      options.executionPolicy != "LEGACY_READY_SET_V1") {
    throw std::invalid_argument("unsupported --execution-policy");
  }
  if (options.executionPolicy == "LEGACY_READY_SET_V1" &&
      !options.requireExecutionLease) {
    throw std::invalid_argument(
      "LEGACY_READY_SET_V1 requires --require-execution-lease");
  }
  if (!options.selectionOfferKeyFile.empty() && options.offerBackend.empty()) {
    throw std::invalid_argument("--offer-backend must not be empty");
  }
  if ((!options.kvHandoffConfigPath.empty() && !options.serve) ||
      (options.checkKvHandoffConfig && options.kvHandoffConfigPath.empty()))
    throw std::invalid_argument("KV handoff configuration requires --serve and --kv-handoff-config");
  if (!options.declaredCpuOps.empty()) {
    const auto& value = options.declaredCpuOps;
    if (value.size() > 512)
      throw std::invalid_argument("--declared-cpu-ops is too long");
    std::size_t start = 0;
    while (start <= value.size()) {
      const auto end = value.find(',', start);
      const auto token = value.substr(start, end == std::string::npos
        ? std::string::npos : end - start);
      if (token.empty() ||
          token.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_")
            != std::string::npos)
        throw std::invalid_argument("invalid --declared-cpu-ops value");
      if (end == std::string::npos) break;
      start = end + 1;
    }
    // The provider worker builds runner specs from this process environment;
    // the deployment config digest owns the declaration identity.
    if (setenv("NDNSF_DI_DECLARED_CPU_OPS", value.c_str(), 1) != 0)
      throw std::runtime_error("cannot export declared CPU fallback ops");
  }
  if (!options.cudaArenaStrategy.empty()) {
    if (options.cudaArenaStrategy != "kSameAsRequested" &&
        options.cudaArenaStrategy != "kNextPowerOfTwo")
      throw std::invalid_argument("invalid --cuda-arena-strategy value");
    if (setenv("NDNSF_DI_CUDA_ARENA_STRATEGY", options.cudaArenaStrategy.c_str(), 1) != 0)
      throw std::runtime_error("cannot export CUDA arena strategy");
  }
  if (!options.cudaGpuMemLimitMb.empty()) {
    const auto& value = options.cudaGpuMemLimitMb;
    if (value.size() > 5 ||
        !std::all_of(value.begin(), value.end(),
                     [] (char ch) { return ch >= '0' && ch <= '9'; }) ||
        std::stoi(value) <= 0 || std::stoi(value) > 65536)
      throw std::invalid_argument("invalid --cuda-gpu-mem-limit-mb value");
    if (setenv("NDNSF_DI_CUDA_GPU_MEM_LIMIT_MB", value.c_str(), 1) != 0)
      throw std::runtime_error("cannot export CUDA GPU memory limit");
  }
  if (options.tensorAuth.signatureKeyType != ndn::KeyType::NONE && manifestOverride &&
      *manifestOverride != options.tensorAuth.useManifest)
    throw std::invalid_argument("segment manifest setting conflicts with --tensor-auth");
  options.segmentManifestEnabled = manifestOverride.value_or(options.tensorAuth.useManifest);
  return options;
}

Options
loadLocalProviderConfig(const std::string& path)
{
  constexpr std::size_t MaxConfigBytes = 64 * 1024;
  if (!std::filesystem::is_regular_file(path))
    throw std::invalid_argument("local Provider config must be a regular file");
  std::ifstream input(path, std::ios::binary);
  std::string wire(MaxConfigBytes + 1, '\0');
  input.read(wire.data(), static_cast<std::streamsize>(wire.size()));
  const auto length = static_cast<std::size_t>(input.gcount());
  if (!input.eof() || input.bad() || length == 0 || length > MaxConfigBytes)
    throw std::invalid_argument("local Provider config is unavailable or exceeds its size limit");
  wire.resize(length);
  const auto config = nativeParseJson(wire, 4);
  if (!config.is_object() || config.size() != 7 ||
      config.value("schema", std::string{}) != "ndnsf-di-local-provider-v1" ||
      !config.contains("arguments") || !config.at("arguments").is_array())
    throw std::invalid_argument("invalid local Provider config schema");

  const auto readString = [&](const char* key) {
    if (!config.contains(key) || !config.at(key).is_string())
      throw std::invalid_argument(std::string("local Provider config requires ") + key);
    auto value = config.at(key).get<std::string>();
    if (value.empty() || value.find('\0') != std::string::npos)
      throw std::invalid_argument(std::string("invalid local Provider config field ") + key);
    return value;
  };
  const auto readPath = [&](const char* key, bool directory = false) {
    const std::filesystem::path value(readString(key));
    const bool exists = directory ? std::filesystem::is_directory(value)
                                  : std::filesystem::is_regular_file(value);
    if (!value.is_absolute() || !exists)
      throw std::invalid_argument(std::string("invalid local Provider config path ") + key);
    return value.string();
  };
  const auto home = readPath("credential_home", true);
  const auto transport = readString("client_transport");
  const auto controllerCert = readPath("controller_certificate_file");
  const auto authorityHint = readPath("grant_authority_public_key_file");
  const auto recipientMap = readPath("recipient_key_map_file");

  // This file selects the existing role-free serving mode. Keep the same
  // parser and runtime admission as a Provider launched by deployment Ops.
  std::vector<std::string> arguments{"di-native-provider", "--serve", "--selection-provisioned"};
  for (const auto& arg : config.at("arguments")) {
    if (!arg.is_string())
      throw std::invalid_argument("local Provider config arguments must be strings");
    auto token = arg.get<std::string>();
    if (token.empty() || token.find('\0') != std::string::npos)
      throw std::invalid_argument("invalid local Provider config argument");
    arguments.push_back(std::move(token));
  }
  std::vector<char*> argv;
  for (auto& arg : arguments)
    argv.push_back(arg.data());
  auto options = parseArgs(static_cast<int>(argv.size()), argv.data());
  if (!options.cacheCompatibilitySourceDir.empty())
    throw std::invalid_argument("local Provider config must use Selection to resolve model material");

  const std::pair<const char*, std::string> environment[] = {
    {"HOME", home},
    {"NDN_CLIENT_TRANSPORT", transport},
    {"NDN_CLIENT_PIB", "pib-sqlite3:" + (std::filesystem::path(home) / ".ndn").string()},
    {"NDN_CLIENT_TPM", "tpm-file:"},
    {"NDNSF_CONTROLLER_CERT_FILE", controllerCert},
    {"SPEC181_GRANT_AUTHORITY_PUBLIC_KEY", authorityHint},
    {"SPEC181_PROVIDER_RECIPIENT_KEY_MAP", recipientMap},
  };
  for (const auto& entry : environment) {
    if (setenv(entry.first, entry.second.c_str(), 1) != 0)
      throw std::runtime_error("cannot configure local Provider process environment");
  }
  return options;
}

/**
 * Read the Provider-local training configuration.
 *
 * An empty path means this Provider serves no training role and advertises no
 * training capability. The file is bounded canonical JSON with a fixed schema.
 */
std::optional<NativeTrainingProviderConfig>
loadTrainingProviderConfig(const std::string& path)
{
  if (path.empty()) return std::nullopt;
  constexpr std::size_t MaxConfigBytes = 256 * 1024;
  if (!std::filesystem::is_regular_file(path))
    throw std::invalid_argument("training config must be a regular file");
  std::ifstream input(path, std::ios::binary);
  std::string wire(MaxConfigBytes + 1, '\0');
  input.read(wire.data(), static_cast<std::streamsize>(wire.size()));
  const auto length = static_cast<std::size_t>(input.gcount());
  if (!input.eof() || input.bad() || length == 0 || length > MaxConfigBytes)
    throw std::invalid_argument("training config is unavailable or exceeds its size limit");
  wire.resize(length);
  const auto config = nativeParseJson(wire, 8);
  if (!config.is_object() ||
      config.value("schema", std::string{}) != "ndnsf-di-local-training-config-v1")
    throw std::invalid_argument("invalid training config schema");
  // Only the snapshot fields are optional. Reject unknown fields.
  {
    static const std::array<const char*, 16> knownFields = {
      "schema", "shard_root", "save_dir", "max_shard_samples", "max_shard_bytes",
      "max_program_material_bytes", "shard_permissions", "program_material_dir",
      "save_quota_bytes", "save_validity_ms", "saver_identity", "producer_prefix",
      "decision_log_dir", "decision_request_validity_ms", "decision_replay_window_ms",
      "decision_max_records"};
    for (const auto& field : config.items()) {
      const auto known = std::any_of(knownFields.begin(), knownFields.end(),
        [&field] (const char* key) { return field.key() == key; });
      if (!known)
        throw std::invalid_argument("invalid training config field " + field.key());
    }
  }

  const auto readString = [&config] (const char* key) {
    if (!config.contains(key) || !config.at(key).is_string())
      throw std::invalid_argument(std::string("training config requires ") + key);
    const auto value = config.at(key).get<std::string>();
    if (value.empty() || value.find('\0') != std::string::npos)
      throw std::invalid_argument(std::string("invalid training config field ") + key);
    return value;
  };
  const auto readCount = [&config] (const char* key) {
    if (!config.contains(key) || !config.at(key).is_number_unsigned() ||
        config.at(key).get<std::uint64_t>() == 0)
      throw std::invalid_argument(std::string("training config requires a positive ") + key);
    return config.at(key).get<std::uint64_t>();
  };
  const auto readDirectory = [&readString] (const char* key) {
    const std::filesystem::path value(readString(key));
    if (!value.is_absolute() || !std::filesystem::is_directory(value))
      throw std::invalid_argument(std::string("invalid training config directory ") + key);
    return value;
  };
  const auto readUnsigned = [&config] (const char* key) {
    if (!config.contains(key) || !config.at(key).is_number_unsigned())
      throw std::invalid_argument(std::string("invalid training config field ") + key);
    return config.at(key).get<std::uint64_t>();
  };
  const auto countPresent = [&config] (const std::vector<const char*>& keys) {
    return static_cast<std::size_t>(std::count_if(keys.begin(), keys.end(),
      [&config] (const char* key) { return config.contains(key); }));
  };

  NativeTrainingProviderConfig training;
  training.shardRoot = readDirectory("shard_root");
  // Only the optional save group enables this reserved directory.
  const auto saveDir = readDirectory("save_dir");
  training.maxShardSamples = readCount("max_shard_samples");
  training.maxShardBytes = readCount("max_shard_bytes");
  training.maxProgramMaterialBytes = readCount("max_program_material_bytes");
  if (!config.contains("shard_permissions") || !config.at("shard_permissions").is_array() ||
      config.at("shard_permissions").empty())
    throw std::invalid_argument("training config requires shard_permissions");
  for (const auto& entry : config.at("shard_permissions")) {
    training.shardPermissions.push_back(
      NativeTrainingOfferGrantV1::fromCanonicalJson(nativeCanonicalJson(entry)));
  }
  const auto materialDir = readDirectory("program_material_dir");
  const auto materialLimit = training.maxProgramMaterialBytes;
  // Optional snapshot ports. The group is all-or-none: a snapshot may only be
  // saved when its quota, its validity and the Producer identity that publishes
  // it are all configured.
  {
    const std::vector<const char*> saveKeys = {
      "save_quota_bytes", "save_validity_ms", "saver_identity", "producer_prefix"};
    const auto present = countPresent(saveKeys);
    if (present != 0 && present != saveKeys.size())
      throw std::invalid_argument("training config snapshot fields are incomplete");
    if (present != 0) {
      training.checkpointDirectory = saveDir;
      training.checkpointQuotaBytes = readCount("save_quota_bytes");
      training.checkpointValidityMs = readCount("save_validity_ms");
      training.saverIdentity = readString("saver_identity");
      training.producerPrefix = readString("producer_prefix");
    }
  }
  // Every training role retains its decisions even when no snapshot is requested.
  training.decisionLogDirectory = readDirectory("decision_log_dir");
  training.decisionRequestValidityMs = readCount("decision_request_validity_ms");
  training.decisionReplayWindowMs = readUnsigned("decision_replay_window_ms");
  training.decisionMaxRecords = readCount("decision_max_records");
  training.validate();
  training.programMaterialSource = [materialDir, materialLimit]
    (const std::string& programDigest) {
    // The digest is validated by the caller; it names one immutable material.
    const std::filesystem::path file = materialDir / (programDigest + ".json");
    std::error_code error;
    const auto size = std::filesystem::file_size(file, error);
    if (error || size == 0 || size > materialLimit)
      throw std::invalid_argument("training program material is not staged locally or too large");
    std::ifstream material(file, std::ios::binary);
    std::string wire(static_cast<std::size_t>(size), '\0');
    material.read(wire.data(), static_cast<std::streamsize>(size));
    if (material.gcount() != static_cast<std::streamsize>(size))
      throw std::invalid_argument("training program material read is incomplete");
    return wire;
  };
  {
    std::ostringstream record;
    record << "NDNSF_DI_NATIVE_PROVIDER_TRAINING_CONFIG_READY"
           << " shardRoot=" << training.shardRoot.string()
           << " saveDir=" << saveDir.string()
           << " grants=" << training.shardPermissions.size();
    logRuntimeEvidence(record.str());
  }
  return training;
}

NativeExecutionPlan
loadPlan(const Options& options)
{
  std::ifstream input(options.planPath);
  if (!input.good()) {
    throw std::runtime_error("cannot open native execution plan: " + options.planPath);
  }
  return nativeExecutionPlanForServiceFromJson(input, options.serviceName);
}

std::map<std::string, NativeModelRunnerSpec>
loadManifestSpecs(const Options& options)
{
  std::ifstream input(options.manifestPath);
  if (!input.good()) {
    throw std::runtime_error("cannot open service manifest: " + options.manifestPath);
  }
  return nativeModelRunnerSpecsByRoleForServiceManifestFromJson(input, options.serviceName);
}

std::map<std::string, NativeModelRunnerSpec>
withExecutionEvidenceContext(std::map<std::string, NativeModelRunnerSpec> specs,
                             const Options& options,
                             const std::string& providerBootId,
                             std::uint64_t createdAtMs)
{
  const auto planDigest = sha256File(options.planPath);
  const auto manifestDigest = sha256File(options.manifestPath);
  const auto* profileRoot = std::getenv("NDNSF_DI_ORT_PROFILE_PREFIX");
  for (auto& item : specs) {
    auto& spec = item.second;
    spec.onnxCpuThreads = options.onnxCpuThreads;
    spec.metadata["evidence.providerName"] = options.providerName;
    spec.metadata["evidence.providerBootId"] = providerBootId;
    spec.metadata["evidence.epoch"] = "1";
    spec.metadata["evidence.createdAtMs"] = std::to_string(createdAtMs);
    spec.metadata["evidence.planDigest"] = planDigest;
    spec.metadata["evidence.modelDigest"] = manifestDigest;
    std::ifstream artifact(spec.path, std::ios::binary);
    spec.metadata["evidence.artifactDigest"] =
      spec.path.empty() || !artifact.good() ? manifestDigest : sha256File(spec.path);
    if (profileRoot != nullptr && *profileRoot != '\0') {
      auto provider = options.providerName;
      std::replace_if(provider.begin(), provider.end(), [] (unsigned char ch) {
        return !(std::isalnum(ch) || ch == '-' || ch == '_');
      }, '_');
      auto role = spec.role;
      std::replace_if(role.begin(), role.end(), [] (unsigned char ch) {
        return !(std::isalnum(ch) || ch == '-' || ch == '_');
      }, '_');
      spec.metadata["providerProfilePrefix"] = std::string(profileRoot) + "-" + provider + "-" + role;
    }
  }
  return specs;
}

std::map<std::string, NativeModelRunnerSpec>
materializeManifestSpecs(const Options& options,
                         const std::map<std::string, NativeModelRunnerSpec>& specs,
                         std::function<std::vector<std::uint8_t>(
                           const std::string&, const std::string&)> repoFetchFromManifest = {},
                         std::function<std::vector<std::uint8_t>(const std::string&)> repoFetch = {})
{
  if (options.artifactReferencesPath.empty()) {
    return specs;
  }
  std::ifstream input(options.artifactReferencesPath);
  if (!input.good()) {
    throw std::runtime_error("cannot open artifact references: " +
                             options.artifactReferencesPath);
  }
  NativeArtifactMaterializerOptions materializerOptions;
  materializerOptions.cacheDir = options.artifactCacheDir;
  materializerOptions.repoFetchFromManifest = std::move(repoFetchFromManifest);
  materializerOptions.repoFetch = std::move(repoFetch);
  auto materialized = materializeNativeModelArtifactsFromReferencesJson(
    specs,
    input,
    materializerOptions);
  {
    std::ostringstream record;
    record << "NDNSF_DI_NATIVE_PROVIDER_ARTIFACTS_MATERIALIZED"
             << " references=" << options.artifactReferencesPath
             << " cacheDir=" << options.artifactCacheDir
             << " repoFetchFromManifest=" << (materializerOptions.repoFetchFromManifest ? 1 : 0)
             << " repoFetch=" << (materializerOptions.repoFetch ? 1 : 0);
    logRuntimeEvidence(record.str());
  }
  return materialized;
}

bool
waitForUserPermission(ndn_service_framework::ServiceUser& user,
                      ndn::Face& face,
                      const ndn::Name& serviceName,
                      int timeoutMs)
{
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    for (const auto& entry : user.getAllowedServices()) {
      if (std::get<1>(entry) == serviceName.toUri()) {
        return true;
      }
    }
    face.processEvents(ndn::time::milliseconds(10));
  }
  return false;
}

std::vector<std::uint8_t>
fetchRepoObjectSync(ndn_service_framework::ServiceUser& user,
                    ndn::Face& face,
                    const ndn::Name& repoServiceName,
                    const std::string& objectName,
                    int ackTimeoutMs,
                    int timeoutMs)
{
  bool done = false;
  std::optional<std::string> error;
  std::vector<std::uint8_t> payload;
  const auto requestJson = std::string("{\"objectName\":\"") +
                           jsonEscape(objectName) +
                           "\",\"operation\":\"FETCH\"}";
  std::vector<std::uint8_t> requestPayload(requestJson.begin(), requestJson.end());
  auto request = ndn_service_framework::RequestMessage();
  auto buffer = ndn::Buffer(requestPayload.data(), requestPayload.size());
  request.setPayload(buffer, buffer.size());
  auto selector = ndn_service_framework::ServiceUser::makeAckSelectionHandler(
    ndn_service_framework::ServiceUser::AckSelectionStrategy::FirstRespondingSelection);
  user.RequestService(
    {},
    repoServiceName,
    request,
    ackTimeoutMs,
    std::move(selector),
    timeoutMs,
    [&] (const ndn::Name& requestId) {
      error = "repo fetch timeout for " + objectName + " requestId=" + requestId.toUri();
      done = true;
    },
    [&] (const ndn_service_framework::ResponseMessage& response) {
      payload = decodeRepoFetchResponse(response);
      done = true;
    },
    ndn_service_framework::tlv::FirstResponding);

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs + 1000);
  while (!done && std::chrono::steady_clock::now() < deadline) {
    face.processEvents(ndn::time::milliseconds(10));
  }
  if (!done) {
    throw std::runtime_error("repo fetch did not complete before local deadline for " +
                             objectName);
  }
  if (error) {
    throw std::runtime_error(*error);
  }
  return payload;
}

std::vector<NativeModelRunnerSpec>
orderedSpecs(const NativeExecutionPlan& plan,
             const std::map<std::string, NativeModelRunnerSpec>& specs,
             const std::vector<std::string>& roles)
{
  std::vector<NativeModelRunnerSpec> ordered;
  ordered.reserve(roles.size());
  for (const auto& role : roles) {
    if (std::find(plan.roles.begin(), plan.roles.end(), role) == plan.roles.end()) {
      throw std::runtime_error("runner role is not in native plan: " + role);
    }
    const auto found = specs.find(role);
    if (found == specs.end()) {
      throw std::runtime_error("service manifest missing artifact for role: " + role);
    }
    ordered.push_back(found->second);
  }
  return ordered;
}

NativeProviderAssignment
defaultAssignment(const NativeExecutionPlan& plan,
                  const std::string& providerName,
                  const std::vector<std::string>& allowedRoles)
{
  NativeProviderAssignment assignment;
  for (const auto& role : allowedRoles) {
    if (std::find(plan.roles.begin(), plan.roles.end(), role) == plan.roles.end()) {
      throw std::invalid_argument("provider assignment role is not in native plan: " + role);
    }
    assignment.providerByRole[role] = providerName;
  }
  return assignment;
}

std::vector<std::string>
allowedRolesForOptions(const NativeExecutionPlan& plan, const Options& options)
{
  if (options.roles == "all") {
    return plan.roles;
  }
  auto roles = splitCsv(options.roles);
  if (roles.empty()) {
    throw std::invalid_argument("--roles must be all or a comma-separated role list");
  }
  for (const auto& role : roles) {
    if (std::find(plan.roles.begin(), plan.roles.end(), role) == plan.roles.end()) {
      throw std::invalid_argument("--roles contains role not in plan: " + role);
    }
  }
  return roles;
}

std::string
joinRoles(const std::vector<std::string>& roles)
{
  std::ostringstream output;
  for (std::size_t i = 0; i < roles.size(); ++i) {
    if (i > 0) {
      output << ',';
    }
    output << roles[i];
  }
  return output.str();
}

void
printUsage(const char* program)
{
  std::cerr
    << "usage: " << program << " --config <local-provider.json>\n"
    << "       " << program << " (--plan <native-execution-plan.json> "
    << "--manifest <service-manifest.json> | --selection-provisioned) [--service <name>] "
    << "[--provider <identity>] [--workers <n>] (--check-only | --serve) "
    << "[--run-for-ms <ms>] "
    << "[--roles all|role,...] [--group <prefix>] [--controller <prefix>] "
    << "[--trust-schema <path>] [--bootstrap-token <token>] "
    << "[--artifact-references <json>] "
    << "[--artifact-cache-dir <dir>] [--repo-service <service>] "
    << "[--artifact-cache-max-mib <positive-MiB>] "
    << "[--exact-packet-disk-mib <positive-MiB>] "
    << "[--tensor-segment-bytes <positive-bytes>] "
    << "[--artifact-cache-entries <positive-count>] "
    << "[--runner-cache-entries <count>] "
    << "[--experiment-shared-model <config>] [--cache-compatibility-source-dir <verified-cache-dir>] "
    << "[--gguf-strata-cache-root <provider-local-directory>] "
    << "[--gguf-chat-runtime-config <provider-local-json>] "
    << "[--tokenizer-json <path>] "
    << "[--statistics-file <jsonl-path>] [--sample-kv-state-values | --capture-complete-kv-state] "
    << "[--capture-logits-output <name[,name...]>] "
    << "[--capture-max-request-bytes <positive-bytes>] "
    << "[--capture-gguf-blocks] "
    << "[--repo-fetch-timeout-ms <ms>] [--assembly-timeout-ms <ms>] "
    << "[--conversation-retention-ms <1..3600000>] "
    << "[--repo-ack-timeout-ms <ms>] "
    << "[--repo-permission-wait-ms <ms>] [--wiring-check-only] "
    << "[--permission-wait-ms <ms>] "
    << "[--kv-handoff-config <operator-json>] [--check-kv-handoff-config] "
    << "[--tracer-deterministic-runner] [--enable-admission-lease] [--disable-segment-manifest] "
    << "[--allow-preassembled-diagnostic] [--allow-selection-generation-options] "
    << "[--require-execution-lease] [--conflict-lease-policy <provider-local-json>] "
    << "[--training-config <provider-local-json>] "
    << "[--execution-policy DATA_DRIVEN_V2|LEGACY_READY_SET_V1] "
    << "[--admission-lease-ttl-ms <ms>] "
    << "[--selection-offer-key-file <ed25519.pem>] "
    << "[--compute-benchmark <suite-dir> --compute-benchmark-digest <sha256> "
    << "--compute-benchmark-store <private-dir>] "
    << "[--offer-backend <name>] [--offer-device <device>] "
    << "[--offer-can-provision] [--offer-has-model]\n"
    << "[--tensor-auth hmac-salt|rsa|ecdsa|rsa-manifest|ecdsa-manifest] "
    << "[--onnx-cpu-threads <1..4096>] [--tensor-on-demand] [--compile-tp-onnx] "
    << "[--limit-cpu-millicores <positive>] [--limit-memory-mib <positive-MiB>] "
    << "[--limit-device-memory-mib <positive-MiB>] "
    << "[--limit-disk-mib <positive-MiB>] [--limit-nic-mbps <positive>] "
    << "[--nic-interface <name>] [--disk-media ssd|nvme|hdd|network|memory]\n";
}

ProviderDiskMedia
parseProviderDiskMedia(const std::string& value)
{
  if (value.empty()) {
    return ProviderDiskMedia::Unknown;
  }
  if (value == "ssd") {
    return ProviderDiskMedia::Ssd;
  }
  if (value == "nvme") {
    return ProviderDiskMedia::Nvme;
  }
  if (value == "hdd") {
    return ProviderDiskMedia::Hdd;
  }
  if (value == "network") {
    return ProviderDiskMedia::Network;
  }
  if (value == "memory") {
    return ProviderDiskMedia::Memory;
  }
  throw std::invalid_argument(
    "--disk-media must be ssd, nvme, hdd, network or memory");
}

/**
 * Times each role's runner creation and records it against the artifact's
 * placement identity.
 *
 * An assembled artifact's residency row can only price its next load from a
 * real measurement; without one V4 keeps its documented fallback. This wrapper
 * adds no decision: it observes the preparation that already happens and hands
 * the duration to the artifact cache.
 */
class LoadObservingRunnerFactory final : public NativeModelRunnerFactory
{
public:
  LoadObservingRunnerFactory(std::shared_ptr<NativeModelRunnerFactory> inner,
                             std::shared_ptr<ProviderArtifactCache> artifactCache,
                             std::shared_ptr<OnnxRuntimeSessionCache> sessionCache)
    : m_inner(std::move(inner))
    , m_artifactCache(std::move(artifactCache))
    , m_sessionCache(std::move(sessionCache))
  {
  }

  std::shared_ptr<NativeModelRunner>
  create(const NativeModelRunnerSpec& spec) const override
  {
    const auto loadsBefore = m_sessionCache ? m_sessionCache->counters().loads : 0;
    const auto started = std::chrono::steady_clock::now();
    auto runner = m_inner->create(spec);
    const auto elapsedMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
    // Only a creation that actually loaded a session may price the next load:
    // a resident hit is not a load, and repricing from it would understate the
    // preparation an assembled artifact still owes.
    const bool coldLoad = !m_sessionCache ||
      m_sessionCache->counters().loads > loadsBefore;
    if (coldLoad && spec.residencyIdentity && spec.residencyIdentity->isValid()) {
      const auto observedAtMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
      m_artifactCache->recordLoadObservation(*spec.residencyIdentity, elapsedMs,
                                             observedAtMs, true);
    }
    return runner;
  }

private:
  std::shared_ptr<NativeModelRunnerFactory> m_inner;
  std::shared_ptr<ProviderArtifactCache> m_artifactCache;
  std::shared_ptr<OnnxRuntimeSessionCache> m_sessionCache;
};

} // namespace

int
main(int argc, char** argv)
{
  try {
    std::signal(SIGINT, requestShutdown);
    std::signal(SIGTERM, requestShutdown);
    std::signal(SIGUSR1, [](int) { g_withdrawRequested = 1; });
    const bool localConfig = argc > 1 && std::string_view(argv[1]) == "--config";
    if (localConfig && argc != 3)
      throw std::invalid_argument("--config requires one local Provider configuration file");
    auto options = localConfig ? loadLocalProviderConfig(argv[2]) : parseArgs(argc, argv);
    if (!options.benchmark.suite.empty()) {
      try {
        options.benchmark.run(options.offerBackend, options.offerDevices,
                              options.onnxCpuThreads, options.limitCpuMillicores,
                              options.limitMemoryMiB, options.limitDeviceMemoryMiB,
                              !options.serve, g_shutdownRequested);
      }
      catch (const std::exception& error) {
        options.benchmark.resourceLock.reset();
        if (!options.serve || g_shutdownRequested) throw;
        options.benchmark.result = {{"status", "UNKNOWN"}, {"error", error.what()}};
      }
      std::cout << "NDNSF_DI_COMPUTE_BENCHMARK " << options.benchmark.result.dump() << std::endl;
      if (!options.serve) return 0;
    }
    const bool dynamicStrata = options.selectionProvisioned &&
                               options.offerBackend == GGUF_STRATA_CUDA_BACKEND;
    if (dynamicStrata != !options.strataCacheRoot.empty())
      throw std::invalid_argument("selection-provisioned Strata requires --gguf-strata-cache-root");
    std::optional<NativeStrataCache> strataCache;
    if (dynamicStrata)
      strataCache.emplace(options.strataCacheRoot);
    const auto ggufChat = options.ggufChatRuntimeConfig.empty() ?
      std::optional<NativeGgufChatDeployment>{} :
      std::optional<NativeGgufChatDeployment>{
        loadNativeGgufChatDeployment(options.ggufChatRuntimeConfig)};
    if ((ggufChat && (!options.selectionProvisioned || options.offerBackend != GGUF_CHAT_CPU_BACKEND)) ||
        (!ggufChat && options.offerBackend == GGUF_CHAT_CPU_BACKEND))
      throw std::invalid_argument("GGUF chat runtime requires selection-provisioned CPU offers");
    if (options.serve) {
      ndn_service_framework::validateConfiguredActorName(ndn::Name(options.providerName), "provider");
      ndn_service_framework::validateConfiguredActorName(ndn::Name(options.groupName), "group");
      ndn_service_framework::validateConfiguredActorName(ndn::Name(options.controllerName), "controller");
    }
    std::shared_ptr<NativeSharedModelSource> sharedModelSource;
    if (!options.sharedModelConfig.empty()) {
      namespace fs = std::filesystem;
      const auto bytes = fs::file_size(options.sharedModelConfig);
      if (!bytes || bytes > 512 * 1024)
        throw std::invalid_argument("invalid experimental model source config size");
      if (fs::exists(options.artifactCacheDir) && !fs::is_empty(options.artifactCacheDir))
        throw std::invalid_argument("experimental role cache must start empty");
      std::ifstream input(options.sharedModelConfig, std::ios::binary);
      std::string wire(bytes, '\0');
      if (!input.read(wire.data(), bytes))
        throw std::invalid_argument("cannot read experimental model source config");
      sharedModelSource = std::make_shared<NativeSharedModelSource>(nativeParseJson(wire, 4));
    }
    std::optional<NativeJson> kvHandoff;
    if (!options.kvHandoffConfigPath.empty()) {
      std::error_code error;
      const auto bytes = std::filesystem::file_size(options.kvHandoffConfigPath, error);
      if (error || !bytes || bytes > 64 * 1024)
        throw std::invalid_argument("KV handoff config file is unavailable or exceeds bound");
      std::ifstream input(options.kvHandoffConfigPath, std::ios::binary);
      std::string wire(static_cast<std::size_t>(bytes), '\0');
      if (!input.read(wire.data(), static_cast<std::streamsize>(wire.size())))
        throw std::invalid_argument("KV handoff config file cannot be read");
      kvHandoff = nativeParseJson(wire);
      if (!kvHandoff->is_object() || kvHandoff->value("schema", std::string{}) !=
          "ndnsf-di-native-kv-handoff-v1")
        throw std::invalid_argument("KV handoff config schema is invalid");
    }
    ndnsf::di::detail::configureSynchronousLogging(std::clog);
    std::shared_ptr<ndnsf::di::detail::StatisticsFile> statisticsOutput;
    std::shared_ptr<ndnsf::di::detail::StatisticsFile> ackStatisticsOutput;
    if (!options.statisticsFile.empty()) {
      statisticsOutput = std::make_shared<ndnsf::di::detail::StatisticsFile>(options.statisticsFile);
      ackStatisticsOutput = std::make_shared<ndnsf::di::detail::StatisticsFile>(
        options.statisticsFile + ".ack.jsonl");
    }
    const auto staleAfter = std::chrono::milliseconds(std::max<std::int64_t>(
      10 * 60 * 1000,
      static_cast<std::int64_t>(options.assemblyTimeoutMs) + 60 * 1000));
    const auto removedStaging = cleanupNativeArtifactStaging(
      options.artifactCacheDir, staleAfter);
    {
      std::ostringstream record;
      record << "NDNSF_DI_PROVIDER_STAGING_GC removed=" << removedStaging
               << " cacheDir=" << options.artifactCacheDir;
      logRuntimeEvidence(record.str());
    }
    {
      std::ostringstream record;
      record << "NDNSF_DI_NATIVE_PROVIDER_START mode="
               << (options.serve ? "serve" : "check")
               << " service=" << options.serviceName
               << " identity=" << options.providerName
               << " roles=" << options.roles;
      logRuntimeEvidence(record.str());
    }
    if (!options.cacheCompatibilitySourceDir.empty()) {
      {
        std::ostringstream record;
        record << "NDNSF_DI_CACHE_COMPATIBILITY_CONFIG sourceDir="
                 << options.cacheCompatibilitySourceDir
                 << " repoFetch=skipped-after-selection";
        logRuntimeEvidence(record.str());
      }
    }
    if (options.checkOnly == options.serve) {
      throw std::invalid_argument(
        "exactly one of --check-only or --serve is required");
    }
    if (options.runForMs && !options.serve) {
      throw std::invalid_argument("--run-for-ms requires --serve");
    }

    const auto plan = options.selectionProvisioned ? NativeExecutionPlan{} : loadPlan(options);
    if (!options.executionPolicy.empty() &&
        options.executionPolicy != plan.executionPolicy) {
      throw std::invalid_argument(
        "--execution-policy does not match the sealed native plan");
    }
    if (plan.executionPolicy == "LEGACY_READY_SET_V1" &&
        !options.requireExecutionLease) {
      throw std::invalid_argument(
        "LEGACY_READY_SET_V1 plan requires --require-execution-lease");
    }
    const auto providerStartedAtMs = static_cast<std::uint64_t>(std::max<long long>(0, epochMs()));
    auto providerBootId = options.providerName + "@" + std::to_string(providerStartedAtMs);
    if (options.onnxCpuThreads > 1) {
      if (options.offerBackend != "onnxruntime" && options.offerBackend != "onnxruntime-cpu")
        throw std::invalid_argument("--onnx-cpu-threads requires an ONNX CPU backend");
      if (options.serve && !options.selectionProvisioned)
        throw std::invalid_argument("--onnx-cpu-threads requires --selection-provisioned");
      ProviderResourceProbeConfig probe;
      probe.providerName = options.providerName.empty() ? "/check" : options.providerName;
      probe.providerBootId = providerBootId;
      probe.limits.cpuMillicores = options.limitCpuMillicores;
      const auto available = LinuxProviderResourceProbe(probe).sample(std::chrono::milliseconds(1000));
      if (!available.isMeasured() ||
          available.effectiveCpuMillicores() < 1000ULL * options.onnxCpuThreads)
        throw std::invalid_argument("--onnx-cpu-threads exceeds effective CPU allocation");
    }
    std::map<std::string, NativeModelRunnerSpec> specs;
    if (!options.selectionProvisioned) {
      specs = withExecutionEvidenceContext(loadManifestSpecs(options), options,
                                            providerBootId, providerStartedAtMs);
    }
    const auto allowedRoles = allowedRolesForOptions(plan, options);
    const auto conflictLeasePolicy = options.conflictLeasePolicyPath.empty()
      ? nullptr : ndnsf::di::detail::loadConflictLeasePolicy(options.conflictLeasePolicyPath);
    // With no local training configuration this Provider serves no training
    // role and advertises no training capability.
    auto trainingConfig = loadTrainingProviderConfig(options.trainingConfigPath);
    if (conflictLeasePolicy && conflictLeasePolicy->advertiseResourceProof &&
        options.selectionOfferKeyFile.empty())
      throw std::invalid_argument("conflict resource proof requires a Provider offer signing key");
    std::shared_ptr<EVP_PKEY> conflictResourceKey;
    std::optional<NativeProviderOfferV3Config> nativeOfferConfig;
    if (!options.selectionOfferKeyFile.empty()) {
      auto signer = loadNativeOfferSigner(options.selectionOfferKeyFile);
      if (conflictLeasePolicy && conflictLeasePolicy->advertiseResourceProof)
        conflictResourceKey = signer.key;
      NativeProviderOfferV3Config config;
      config.provider = options.providerName;
      config.service = options.serviceName;
      config.bootEpoch = providerBootId;
      config.signerKeyId = std::move(signer.keyId);
      config.acceptedRoles = allowedRoles;
      config.backends = {options.offerBackend};
      config.onnxCpuThreads = options.onnxCpuThreads;
      config.devices = options.offerDevices;
      config.canProvision = options.offerCanProvision;
      config.hasModel = options.offerHasModel;
      // Declare what this binary actually runs. The worker implements the sealed step
      // template and the local partial SUM, so a plan that needs them must be able to find
      // a Provider that says so; an empty list refused every step plan at screening.
      config.capabilities = {NATIVE_STEP_PLAN_CAPABILITY_V1, NATIVE_STEP_PLAN_CAPABILITY_V2,
                             NATIVE_SUM_CAPABILITY_V1, NATIVE_TENSOR_SHARD_CAPABILITY_V1,
                             NATIVE_STORED_MODEL_PARTS_CAPABILITY,
                             // The worker lowers an admitted ONNX source transform
                             // into the derived role graph it executes.
                             NATIVE_SOURCE_TRANSFORM_CAPABILITY_V1,
                             NATIVE_FFN_PAIR_CAPABILITY_V1,
                             NATIVE_SOURCE_ENTRY_PROGRAM_CAPABILITY_V1,
                             NATIVE_SOURCE_ATTENTION_ENTRY_CAPABILITY_V1,
                             NATIVE_SOURCE_TENSOR_LAYOUT_CAPABILITY_V1};
      if (options.selectionProvisioned) {
        config.capabilities.emplace_back(NATIVE_SELECTION_ROLE_PREPARATION_V1);
        config.capabilities.emplace_back(NATIVE_EXECUTION_LEASE_CAPABILITY);
      }
      if (ggufChat && ggufChat->responseCache)
        config.capabilities.emplace_back(LLAMA_CACHE_HINT_CAPABILITY);
      if (conflictLeasePolicy) {
        config.capabilities.emplace_back(ndnsf::di::detail::NATIVE_CONFLICT_LEASE_CAPABILITY);
      }
      if (options.offerBackend == "onnxruntime" || options.offerBackend == "onnxruntime-cpu" ||
          options.offerBackend == "onnxruntime-cuda") {
        config.capabilities.emplace_back(NATIVE_ONNX_ENTRY_CAPABILITY_V1);
        config.capabilities.emplace_back(NATIVE_ONNX_STATEFUL_ENTRY_CAPABILITY_V1);
      }
      // Read scheduling must not change the reduction graph or multiply retained
      // publications by the number of consumers in the on-demand control.
      config.capabilities.emplace_back(NATIVE_SHARED_TP_PARTIAL_CAPABILITY_V1);
      config.capabilities.emplace_back(NATIVE_RECEIVING_STAGE_SUM_CAPABILITY_V1);
      config.capabilities.emplace_back(options.tensorAuth.capability);
      if (options.tensorAuth.signatureKeyType == ndn::KeyType::NONE &&
          options.segmentManifestEnabled && !options.tensorOnDemand) {
        config.capabilities.emplace_back(NATIVE_DIRECTIONAL_TENSOR_V1);
        config.capabilities.emplace_back(NATIVE_SHARED_TP_MEMBERS_V1);
      }
      config.tensorRetentionBytes = options.exactPacketDiskMiB
        ? static_cast<std::uint64_t>(options.exactPacketDiskMiB) << 20 : NATIVE_EXACT_MEMORY_BYTES;
      config.capabilities.emplace_back(ndnsf::di::detail::NATIVE_EXACT_RETENTION_SCOPE);
      if (options.offerBackend == "onnxruntime-cuda" && options.offerDevices.size() == 1)
        config.capabilities.push_back(NATIVE_RESIDENT_CONVERSATION_CUDA_V1);
      // Training is advertised only by a Provider that has a complete local
      // training configuration.
      if (trainingConfig) {
        config.capabilities.emplace_back(NATIVE_TRAINING_CAPABILITY_V1);
        // The manifest capability may already come from --tensor-auth, and the
        // offer validator rejects a duplicate list value.
        if (std::find(config.capabilities.begin(), config.capabilities.end(),
                      std::string("tensor-ecdsa-manifest-v1")) == config.capabilities.end())
          config.capabilities.emplace_back("tensor-ecdsa-manifest-v1");
        // The offer carries the same local training permissions the session and
        // shard source use; without them no training request can be admitted.
        config.trainingPermissions = trainingConfig->shardPermissions;
      }
      config.signDigest = std::move(signer.sign);
      nativeOfferConfig = std::move(config);
      {
        std::ostringstream record;
        record << "NDNSF_DI_NATIVE_PROVIDER_V3_OFFER_SIGNER_READY"
                 << " provider=" << options.providerName
                 << " keyId=" << nativeOfferConfig->signerKeyId
                 << " backend=" << options.offerBackend
                 << " devices=" << joinRoles(options.offerDevices);
        logRuntimeEvidence(record.str());
      }
    }
    if (options.serve) {
      if (plan.executionPolicy != "DATA_DRIVEN_V2") {
        throw std::invalid_argument(
          "serving requires DATA_DRIVEN_V2 post-Selection assembly");
      }
      if (!options.artifactReferencesPath.empty()) {
        throw std::invalid_argument(
          "serving rejects preassembled --artifact-references; use canonical "
          "artifact assignment");
      }
      for (const auto& item : specs) {
        if (!item.second.path.empty()) {
          throw std::invalid_argument(
            "serving rejects ready-made role artifact for " + item.first);
        }
      }
    }

    auto factory = std::make_shared<RegistryNativeModelRunnerFactory>();
    // The standalone Provider creates one runner per authenticated Selection.
    // Keep the ORT session cache owner-local but shared by every runner made
    // by this Provider, so resident sessions can be reused across turns.
    std::shared_ptr<OnnxRuntimeSessionCache> sessionCache;
    std::shared_ptr<NativeProviderRunnerReuseCache> runnerReuseCache;
    if (options.runnerCacheEntries > 0) {
      // A role's plan names a distinct artifact entry per layer — the Qwen
      // splitter emits ATTN and MLP for every layer plus one INIT and one HEAD —
      // and a runner keeps its session lease for its own lifetime. The cache
      // therefore has to cover the whole plan rather than one entry: with the
      // default of 1 the second lease finds no idle victim and fails with
      // DI_ONNX_SESSION_CACHE_CAPACITY before the first token, which is the
      // boundary the T002 run recorded.
      //
      // The plan's layer count is not known here (it comes from the admitted
      // catalog when the runner is built), so the bound is a floor sized for
      // multi-layer TP plans up to 36 layers (36 x 2 + INIT + HEAD = 74).
      // `--runner-cache-entries` raises it further when a deployment sets one.
      constexpr std::size_t kMinimumSubgraphSessions = 80;
      sessionCache = std::make_shared<OnnxRuntimeSessionCache>(
        OnnxRuntimeSessionCache::Config{
          std::chrono::milliseconds{120000},
          std::max(kMinimumSubgraphSessions,
                   static_cast<std::size_t>(std::max(1, options.runnerCacheEntries)))});
      runnerReuseCache = std::make_shared<NativeProviderRunnerReuseCache>(
        static_cast<std::size_t>(options.runnerCacheEntries),
        NativeProviderRunnerReuseCache::OutputBinding::RoleContract, options.onnxCpuThreads);
    }
    auto protectedResidentAuthority = makeProtectedResidentAuthority(
      sessionCache, runnerReuseCache);
    if (runnerReuseCache) runnerReuseCache->setAuthority(protectedResidentAuthority);
    auto protectedPlaintextCache = std::make_shared<NativeProtectedPlaintextCache>(
      options.artifactCacheDir, 8);
    auto persistentRecipeResidencyIndex =
      std::make_shared<NativePersistentRecipeResidencyIndex>(options.artifactCacheDir);
    ProviderArtifactCacheConfig artifactCacheConfig;
    // This is logical admission accounting for the signed assembly limits,
    // not a request to retain another model-sized buffer in the template
    // cache.  Qwen's maxSourceBytes + maxAssembledBytes exceeds 1 GiB.
    artifactCacheConfig.maxArtifactBytes =
      static_cast<std::uint64_t>(options.artifactCacheMaxMiB) << 20;
    artifactCacheConfig.maxArtifactEntries =
      static_cast<std::size_t>(options.artifactCacheEntries);
    artifactCacheConfig.assemblyJobTimeout =
      std::chrono::milliseconds(options.assemblyTimeoutMs);
    if (options.loadEstimateMsPerMiB > 0)
      artifactCacheConfig.loadEstimateMsPerCiphertextByte =
        static_cast<double>(options.loadEstimateMsPerMiB) / (1024.0 * 1024.0);
    if (options.acquisitionSessionEstablishMs > 0)
      artifactCacheConfig.acquisitionSessionEstablishMs =
        static_cast<double>(options.acquisitionSessionEstablishMs);
    if (options.assemblyEstimateMsPerMiB > 0)
      artifactCacheConfig.assemblyEstimateMsPerCiphertextByte =
        static_cast<double>(options.assemblyEstimateMsPerMiB) / (1024.0 * 1024.0);
    auto artifactCache = std::make_shared<ProviderArtifactCache>(artifactCacheConfig);
    std::shared_ptr<OnnxKvStateProbe> stateProbe;
    if (options.captureGgufBlocks &&
        (!options.captureCompleteKvState || options.captureLogitsOutput.empty() ||
         plan.modelFamily.rfind("deepseek", 0) != 0)) {
      throw std::invalid_argument("GGUF blocks require complete DeepSeek capture and outputs");
    }
    if (options.sampleKvStateValues && options.captureCompleteKvState)
      throw std::invalid_argument("choose one KV qualification mode");
    const bool sampleGeneration = options.sampleKvStateValues && options.captureLogitsOutput == "logits";
    if (!options.captureLogitsOutput.empty() && !options.captureCompleteKvState && !sampleGeneration)
      throw std::invalid_argument("logits qualification requires a compatible KV mode");
    if (options.captureMaxRequestBytes != 0 && !options.captureCompleteKvState)
      throw std::invalid_argument("request capture bound requires complete KV mode");
    if (options.sampleKvStateValues || options.captureCompleteKvState) {
      if (options.statisticsFile.empty() || options.wiringCheckOnly ||
          options.tracerDeterministicRunner)
        throw std::invalid_argument("KV qualification requires statistics and real ONNX execution");
      // The DeepSeek qualification capture is bounded per request by default;
      // other families retain their historical provider-wide capture bound.
      auto captureMaxRequestBytes = options.captureMaxRequestBytes;
      if (options.captureCompleteKvState && captureMaxRequestBytes == 0 &&
          plan.modelFamily.rfind("deepseek", 0) == 0)
        captureMaxRequestBytes = MAX_COMPLETE_KV_CAPTURE_REQUEST_BYTES;
      stateProbe = std::make_shared<OnnxKvStateProbe>(
        std::filesystem::absolute(options.statisticsFile +
          (options.captureCompleteKvState ? ".kv-complete" :
           sampleGeneration ? ".generation-samples" : ".kv-samples.json")),
        options.providerName, options.captureCompleteKvState, options.captureLogitsOutput,
        captureMaxRequestBytes);
    }
    registerMaintainedNativeProviderBackends(*factory, sessionCache, stateProbe,
                                             options.wanDenoiseLoop, options.onnxCpuThreads);
    if (options.wiringCheckOnly || options.tracerDeterministicRunner) {
      factory->registerBackend(
        "onnxruntime",
        [tracerDeterministicRunner = options.tracerDeterministicRunner]
        (const NativeModelRunnerSpec& spec) {
          if (tracerDeterministicRunner) {
            auto runner = makeTracerDeterministicRunner(spec);
            auto evidence = executionEvidenceFromRunnerSpec(
              spec, RunnerKind::SyntheticDelay, "deterministic-runner-v1", "synthetic");
            return makeNativeModelRunner(
              [runner] (const RoleExecutionContext& ctx) { return runner->run(ctx); },
              std::move(evidence));
          }
          auto evidence = executionEvidenceFromRunnerSpec(
            spec, RunnerKind::WiringOnly, "wiring-only-v1", "wiring");
          return makeNativeModelRunner(
            [] (const RoleExecutionContext&) {
              return std::map<std::string, TensorBundle>{};
            }, std::move(evidence));
        });
    }
    if (options.serve && nativeOfferConfig) {
      for (const auto& backend : nativeOfferConfig->backends) {
        if (!factory->hasBackend(backend)) {
          throw std::invalid_argument(
            "signed native offer requests unsupported backend: " + backend);
        }
      }
    }
    {
      std::ostringstream record;
      record << "NDNSF_DI_NATIVE_PROVIDER_BACKENDS_READY onnxruntime=1"
               << " wiringCheckOnly=" << (options.wiringCheckOnly ? 1 : 0)
               << " tracerDeterministicRunner="
               << (options.tracerDeterministicRunner ? 1 : 0);
      logRuntimeEvidence(record.str());
    }

    if (options.serve) {
      logRuntimeEvidence("NDNSF_DI_NATIVE_PROVIDER_FACE_CREATING");
      const auto ggufDeployments = nativeGgufPipelineDeployments(specs);
      ndn::Face face;
      ndn::KeyChain keyChain;
      logRuntimeEvidence("NDNSF_DI_NATIVE_PROVIDER_FACE_READY");

      const ndn::Name providerIdentity(options.providerName);
      const ndn::Name controllerIdentity(options.controllerName);
      ndn_service_framework::detail::checkEnrollmentOption(options.bootstrapToken);
      auto providerCert = getOrCreateIdentity(keyChain, providerIdentity);
      auto controllerCert = loadControllerCertificate(controllerIdentity, keyChain);
      if (!options.bootstrapToken.empty()) {
        providerCert = ndn_service_framework::detail::enroll(
          face, keyChain, controllerIdentity, providerIdentity,
          providerIdentity, options.bootstrapToken);
        {
          std::ostringstream record;
          record << "NDNSF_DI_NATIVE_PROVIDER_BOOTSTRAP_CERT_READY"
                   << " provider=" << options.providerName
                   << " certificate=" << providerCert.getName();
          logRuntimeEvidence(record.str());
        }
      }
      keyChain.setDefaultIdentity(keyChain.getPib().getIdentity(providerIdentity));
      {
        std::ostringstream record;
        record << "NDNSF_DI_NATIVE_PROVIDER_KEYCHAIN_READY providerCert="
                 << providerCert.getName()
                 << " controllerCert=" << controllerCert.getName();
        logRuntimeEvidence(record.str());
      }

      std::unique_ptr<ndn_service_framework::CertificatePublisher> certPublisher;
      if (!options.noServeCertificates) {
        logRuntimeEvidence("NDNSF_DI_NATIVE_PROVIDER_CERT_PUBLISHER_CREATING");
        certPublisher = std::make_unique<ndn_service_framework::CertificatePublisher>(
          face,
          keyChain,
          providerCert.getName());
        {
          std::ostringstream record;
          record << "NDNSF_DI_NATIVE_PROVIDER_CERT_PUBLISHER_READY prefix="
                   << certPublisher->getRegisteredPrefix();
          logRuntimeEvidence(record.str());
        }
      }

      logRuntimeEvidence("NDNSF_DI_NATIVE_PROVIDER_SERVICE_PROVIDER_CREATING");
      auto provider = std::make_shared<ndn_service_framework::ServiceProvider>(
        face,
        ndn::Name(options.groupName),
        providerCert,
        controllerCert,
        options.trustSchema);
      // The framework owns the Provider boot epoch carried by the ACK's
      // encrypted key offer.  Bind every DI offer, assignment, and evidence
      // record to that same epoch instead of inventing a second executable-
      // local identifier that the User must reject.
      providerBootId = provider->getProviderBootEpoch();
      if (!options.selectionProvisioned) {
        specs = withExecutionEvidenceContext(
          std::move(specs), options, providerBootId, providerStartedAtMs);
      }
      const auto tensorSegmentBytes = options.tensorSegmentBytes;
      const auto tensorRecipient =
        ndn_service_framework::getRsaEncryptionCertificateOrThrow(keyChain, providerCert);
      if (trainingConfig && !trainingConfig->checkpointDirectory.empty()) {
        if (trainingConfig->saverIdentity != providerIdentity.toUri() ||
            tensorRecipient.getIdentity() != providerIdentity || !tensorRecipient.isValid() ||
            !keyChain.getTpm().hasKey(tensorRecipient.getKeyName())) {
          throw std::invalid_argument("training saver requires the serving Provider's RSA key");
        }
        trainingConfig->checkpointKeys = NativeTrainingProviderConfig::CheckpointKeys{
          tensorRecipient, keyChain.getPib().getPibLocator(), keyChain.getTpm().getTpmLocator()};
      }
      if (options.tensorAuth.signatureKeyType == ndn::KeyType::EC) {
        const auto signer = provider->getSigningCertificateName();
        const auto key = ndn::security::extractKeyNameFromCertName(signer);
        if (keyChain.getPib().getIdentity(providerIdentity).getKey(key).getKeyType() != ndn::KeyType::EC)
          throw std::invalid_argument("--tensor-auth requires an ECDSA signing certificate");
      }
      logRuntimeEvidence(std::string("NDNSF_DI_TENSOR_AUTH_PROFILE ") + options.tensorAuth.name);
      const auto& recipientBlock = tensorRecipient.wireEncode();
      if (nativeOfferConfig) {
        std::vector<std::shared_ptr<deepseek::GgufResidentSlot>> slots;
        bool reportFolder = false;
        bool reportStrata = strataCache.has_value();
        if (strataCache)
          slots.push_back(strataCache->residentSlot);
        for (const auto& [role, deployment] : ggufDeployments) {
          if (deployment.reportResidentDeviceMemory) {
            slots.push_back(deployment.residentSlot);
            reportFolder |= deployment.backend == GGUF_FOLDER_CUDA_BACKEND;
            reportStrata |= deployment.backend == GGUF_STRATA_CUDA_BACKEND;
          }
        }
        if (!slots.empty()) {
          if (reportFolder)
            nativeOfferConfig->capabilities.emplace_back(NATIVE_GGUF_RESIDENT_DEVICE_MEMORY_V1);
          if (reportStrata)
            nativeOfferConfig->capabilities.emplace_back(NATIVE_GGUF_RESIDENT_WARM_DEVICE_MEMORY_V1);
          nativeOfferConfig->observeResidentDeviceMemory = [slots = std::move(slots)] {
            std::vector<NativeResidencyObservationV3> observations;
            for (const auto& slot : slots) {
              const auto observed = slot->observeIdleDeviceMemory();
              if (!observed)
                continue;
              const auto& identity = observed->identity;
              NativeResidencyObservationV3 row;
              row.artifactDigest = identity.artifactDigest;
              row.role = identity.role;
              row.rank = identity.rank;
              row.deviceSet = identity.devices;
              row.assemblySpecDigest = identity.recipeDigest;
              row.modelManifestDigest = identity.modelManifestDigest;
              row.artifactProfileDigest = identity.artifactProfileDigest;
              row.graphDigest = identity.graphDigest;
              row.backend = identity.backend;
              row.protectionEpoch = identity.protectionEpoch;
              row.runtimeGeneration = observed->runtimeGeneration;
              row.residentDeviceMemoryMb = observed->memoryMb;
              row.residentWarmDeviceMemoryMb = observed->warmDeviceMemoryMb;
              row.residentHostPrivateBytes = observed->privateHostBytes;
              observations.push_back(std::move(row));
            }
            return observations;
          };
        }
        nativeOfferConfig->bootEpoch = providerBootId;
      }
      logRuntimeEvidence("NDNSF_DI_NATIVE_PROVIDER_SERVICE_PROVIDER_READY");
      // Independent targeted registration: model permissions do not grant
      // access to this handler. Declared after provider so it closes first.
      auto networkProbeRegistration = provider->addScopedTargetedService(
        ndn::Name(ndn_service_framework::NETWORK_PROBE_SERVICE),
        ndnsf::di::makeNativePlacementMeasurementTargetedHandler(*provider));
      logRuntimeEvidence(
        std::string("NDNSF_DI_NETWORK_PROBE_REGISTERED service=") +
        ndn_service_framework::NETWORK_PROBE_SERVICE);
      provider->setUseTokens(!options.disableTokens);
      // The deployment owner supplies the local NFD socket. Other transports
      // use the registered service Face, which stays active between batches.
      if (const char* uri = std::getenv("NDN_CLIENT_TRANSPORT"); uri && *uri) {
        const ndn::FaceUri endpoint(uri);
        if (endpoint.getScheme() == "unix" && !endpoint.getPath().empty()) {
          ndn_service_framework::ServiceProvider::CollaborationReadFaces readFaces;
          for (auto& reader : readFaces) {
            auto socket = std::make_shared<ndnsf::di::detail::TensorReadTransport>(
              endpoint.getPath());
            reader = std::make_shared<ndn::Face>(socket, face.getIoContext(), keyChain);
          }
          provider->setCollaborationReadFaces(std::move(readFaces));
        }
      }
      provider->setHandlerThreads(options.handlerThreads);
      provider->setAckThreads(options.ackThreads);
      const bool shareCompletions = options.handlerThreads == 1 && options.ackThreads == 0;
      if (shareCompletions) {
        provider->enableHandlerForCollaborationCompletions();
      }
      {
        std::ostringstream record;
        record << "NDNSF_DI_NATIVE_PROVIDER_THREADS_READY handlerThreads="
                 << options.handlerThreads
                 << " ackThreads=" << options.ackThreads
                 << " asyncAckExecutor=" << (options.ackThreads == 0 ? "handler" : "dedicated")
                 << " collaborationCompletionExecutor=" << (shareCompletions ? "handler" : "fetch");
        logRuntimeEvidence(record.str());
      }

      auto provisioningState = std::make_shared<NativeProviderReadinessState>();
      auto capacitySnapshot = std::make_shared<
        NativeProviderReadinessState::CapacitySnapshotProvider>();
      auto capacitySnapshotMutex = std::make_shared<std::mutex>();
      ProviderResourceProbeConfig resourceConfig;
      resourceConfig.providerName = options.providerName;
      resourceConfig.providerBootId = providerBootId;
      resourceConfig.limits.cpuMillicores = options.limitCpuMillicores;
      resourceConfig.limits.hostMemoryBytes = options.limitMemoryMiB * 1024ULL * 1024ULL;
      resourceConfig.limits.diskBytes = options.limitDiskMiB * 1024ULL * 1024ULL;
      // Mbps is decimal: one million bits per second, i.e. 125,000 bytes per second.
      resourceConfig.limits.nicBytesPerSecond = options.limitNicMbps * 125000ULL;
      resourceConfig.networkInterface = options.nicInterface;
      resourceConfig.limits.diskMedia = options.limitDiskMedia;
      if (options.selectionProvisioned) {
        std::filesystem::create_directories(options.artifactCacheDir);
        resourceConfig.stagingDirectory = options.artifactCacheDir;
      }
      auto resourceProbe = std::make_shared<LinuxProviderResourceProbe>(resourceConfig);
      auto telemetryCollector = std::make_shared<NativeProviderTelemetryCollector>(
        resourceProbe,
        [capacitySnapshot, capacitySnapshotMutex] {
          std::lock_guard<std::mutex> lock(*capacitySnapshotMutex);
          return *capacitySnapshot ? (*capacitySnapshot)() : ProviderRoleWorkerSnapshot{};
        });
      auto stageServiceTimeObserver = std::make_shared<
        std::function<void(std::chrono::milliseconds)>>();
      auto executionEvidenceObserver = std::make_shared<
        std::function<void(const ExecutionEvidence&)>>();
      // spec182 CD-014: the shared NativeInferenceProvider host owns the
      // single fixed execution-lease entry, the host-wide shared lease
      // table, and one routed ExecutionLeaseService per served target.  The
      // collaboration registration below is installed by host->serve inside
      // the installTask; the main thread waits for that registration before
      // starting the event loop, so serve always lands on the Face event
      // thread or before the event loop starts (the Core scoped-registration
      // constraint), and the executable keeps exactly one registration path.
      auto providerHost = std::make_shared<ndnsf::di::NativeInferenceProvider>(
        provider, std::make_shared<ndnsf::di::NativeAdapterRegistry>());
      const auto leaseCharges = [weakHost = std::weak_ptr<NativeInferenceProvider>(providerHost)] {
        const auto host = weakHost.lock();
        if (!host)
          throw std::runtime_error("execution lease owner is closed");
        return host->activeLeaseCharges();
      };
      std::shared_ptr<const NativeLeaseDeviceSampler> executionDeviceSampler;
      if (nativeOfferConfig) {
        if (ackStatisticsOutput) {
          nativeOfferConfig->workObserver =
            [statisticsOutput = ackStatisticsOutput, providerName = options.providerName, providerBootId](
              const std::string& requestId, const NativeWorkStatisticsSnapshot& statistics) {
              const auto domain = nativeWorkClockDomain();
              statisticsOutput->write(nativeCanonicalJson(NativeJson{
                {"schema", "ndnsf-di-native-ack-statistics-v1"}, {"type", "ack-offer"},
                {"requestId", requestId}, {"provider", providerName},
                {"providerBootId", providerBootId},
                {"clockDomain", domain ? NativeJson(*domain) : NativeJson(nullptr)},
                {"workStatistics", detail::workStatisticsJsonValue(statistics)}}));
            };
        }
        const std::weak_ptr<NativeProviderTelemetryCollector> weakTelemetry = telemetryCollector;
        std::vector<std::shared_ptr<CudaDeviceMemoryQuery>> deviceQueries;
        const bool needsGpuResources = options.offerBackend.find("cuda") != std::string::npos ||
          std::any_of(options.offerDevices.begin(), options.offerDevices.end(),
            [] (const auto& device) { return device.rfind("cuda:", 0) == 0; });
        for (const auto& device : options.offerDevices) {
          if (!needsGpuResources) break;
          if (device.rfind("cuda:", 0) != 0)
            throw std::runtime_error("GPU_RESOURCE_DEVICE_INVALID");
          const auto text = device.substr(5);
          std::size_t consumed = 0;
          const auto ordinal = std::stoi(text, &consumed);
          if (consumed != text.size() || std::to_string(ordinal) != text)
            throw std::runtime_error("GPU_RESOURCE_DEVICE_INVALID");
          auto query = std::make_shared<CudaDeviceMemoryQuery>(ordinal);
          // Driver initialization belongs to readiness, outside the ACK deadline.
          query->prepare();
          deviceQueries.push_back(std::move(query));
        }
        const auto observeDevices =
          [weakTelemetry, deviceQueries = std::move(deviceQueries),
           limitMb = options.limitDeviceMemoryMiB] (
              std::uint64_t nowMs, const std::shared_ptr<NativeWorkStatistics>& statistics,
              bool waitForRecovery) {
            const auto telemetry = weakTelemetry.lock();
            if (!telemetry) throw std::runtime_error("GPU_RESOURCE_OWNER_CLOSED");
            const auto snapshot = telemetry->snapshot();
            NativeWorkScope collection(statistics, "gpu-resource-collection", NativeWorkKind::LOCAL);
            std::vector<NativeDeviceResourceObservationV3> resources;
            for (const auto& query : deviceQueries) {
              auto resource = query->query(nowMs,
                std::max<std::uint64_t>(1, snapshot.sequence), snapshot.capacity.activeWorkerCount,
                statistics, waitForRecovery);
              if (limitMb != 0) {
                resource.totalMemoryMb = std::min(resource.totalMemoryMb, limitMb);
                resource.freeMemoryMb = std::min(resource.freeMemoryMb, resource.totalMemoryMb);
              }
              resources.push_back(std::move(resource));
            }
            return resources;
          };
        nativeOfferConfig->observeResources = [observeDevices, leaseCharges] (
            std::uint64_t now, const std::shared_ptr<NativeWorkStatistics>& work) {
          auto devices = observeDevices(now, work, true);
          if (!devices.empty()) {
            for (const auto& charge : leaseCharges())
              for (auto& device : devices)
                charge.deductFrom(device);
          }
          return devices;
        };
        if (needsGpuResources) {
          executionDeviceSampler = std::make_shared<const NativeLeaseDeviceSampler>(
            [observeDevices] (std::uint64_t now) { return observeDevices(now, {}, false); });
        }
      }
      provisioningState->setTelemetrySnapshotProvider(
        [telemetryCollector] { return telemetryCollector->snapshot(); });

      ndnsf::di::NativeServiceRegistration nativeRegistration;
      ndnsf::di::NativeServiceDefinition nativeService;
      nativeService.serviceName = options.serviceName;
      nativeService.allowedRoles = allowedRoles;
      if (ggufChat)
        nativeService.llamaChatCache = ggufChat->responseCache;
      nativeService.conflictLeasePolicy = conflictLeasePolicy;
      nativeService.executionLeaseLimits = {
        resourceConfig.limits.hostMemoryBytes, resourceConfig.limits.diskBytes,
        {}, resourceConfig.limits.cpuMillicores, resourceConfig.limits.nicBytesPerSecond};
      nativeService.executionResourceProbe = resourceProbe;
      nativeService.executionDeviceSampler = std::move(executionDeviceSampler);
      std::shared_ptr<ndn_service_framework::ServiceUser> repoUser;
      std::optional<ndn::security::Certificate> repoSigningCert;
      if (kvHandoff || !options.repoProbeProvider.empty()) {
        const auto signer = provider->getSigningCertificateName();
        repoSigningCert = keyChain.getPib().getIdentity(providerIdentity)
          .getKey(ndn::security::extractKeyNameFromCertName(signer)).getCertificate(signer);
        repoUser = std::make_shared<ndn_service_framework::ServiceUser>(face,
          ndn::Name(options.groupName),
          tensorRecipient,
          *repoSigningCert, controllerCert, options.trustSchema, keyChain);
      }
      NativeWithdrawalOptionsV1 withdrawalOptions;
      bool withdrawProviderScope = false;
      std::chrono::milliseconds withdrawalSaveTimeout{120000};
      std::chrono::milliseconds withdrawalDrainTimeout{125000};
      if (kvHandoff) {
        const auto& value = *kvHandoff;
        const auto positive = [&](const char* key, std::uint64_t fallback, std::uint64_t maximum) {
          const auto found = value.find(key);
          if (found == value.end()) return fallback;
          if (!found->is_number_unsigned() || !found->get<std::uint64_t>() ||
              found->get<std::uint64_t>() > maximum)
            throw std::invalid_argument(std::string("invalid KV handoff limit: ") + key);
          return found->get<std::uint64_t>();
        };
        const auto scope = value.at("withdrawal_scope").get<std::string>();
        if (scope != "provider" && scope != "service")
          throw std::invalid_argument("KV withdrawal_scope must be provider or service");
        withdrawProviderScope = scope == "provider";
        nativeService.withdrawalPersistencePolicyId = value.at("policy_id").get<std::string>();
        if (nativeService.withdrawalPersistencePolicyId.empty() ||
            nativeService.withdrawalPersistencePolicyId.size() > 256)
          throw std::invalid_argument("KV handoff policy_id must be bounded and nonempty");
        withdrawalOptions.persistencePolicyId = nativeService.withdrawalPersistencePolicyId;
        const auto failurePolicy = value.value("failure_policy", std::string("abort"));
        if (failurePolicy != "abort" && failurePolicy != "force-unsaved")
          throw std::invalid_argument("KV failure_policy must be abort or force-unsaved");
        withdrawalOptions.failurePolicy = failurePolicy == "abort"
          ? NativeWithdrawalFailurePolicyV1::Abort : NativeWithdrawalFailurePolicyV1::ForceUnsaved;
        withdrawalOptions.maxConversations = positive("max_conversations", 32, 64);
        withdrawalSaveTimeout = std::chrono::milliseconds(positive("save_timeout_ms", 120000, 600000));
        withdrawalDrainTimeout = std::chrono::milliseconds(positive("drain_timeout_ms", 125000, 605000));
        if (withdrawalDrainTimeout < withdrawalSaveTimeout + std::chrono::seconds(5))
          throw std::invalid_argument("KV drain_timeout_ms must cover save_timeout_ms plus 5000ms");
        NativeConversationHandoffOwnerContextV1 contextTemplate;
        auto& policy = contextTemplate.policy;
        policy.enabled = true;
        policy.maxConcurrentEvents = positive("max_concurrent_events", 1, 16);
        policy.maxRolesPerEvent = allowedRoles.size();
        if (policy.maxRolesPerEvent == 0 || policy.maxRolesPerEvent > 64 ||
            policy.maxConcurrentEvents > 64 / policy.maxRolesPerEvent)
          throw std::invalid_argument("KV handoff concurrent role budget exceeds 64");
        policy.maxConcurrentRoleSlots = policy.maxRolesPerEvent * policy.maxConcurrentEvents;
        policy.maxPacketCountPerRole = positive("max_packets_per_role", 4096, 4096);
        policy.maxPacketSetWireBytesPerRole = positive("max_packet_wire_bytes_per_role",
          64ULL << 20, ndnsf_distributed_repo::REPO_USER_STORAGE_LIMIT_BYTES);
        policy.maxSaveDurationMs = withdrawalSaveTimeout.count();
        const auto multiply = [](std::uint64_t bytes, std::uint64_t count) {
          if (bytes > (std::uint64_t{1} << 40) / count)
            throw std::invalid_argument("KV handoff aggregate budget is too large");
          return bytes * count;
        };
        policy.maxAggregateBytes = multiply(policy.maxPacketSetWireBytesPerRole, policy.maxRolesPerEvent);
        policy.scratchRoot = (std::filesystem::absolute(options.kvHandoffConfigPath).parent_path() /
          value.at("scratch_root").get<std::string>() /
          ("producer-" + nativePlanningDigest(options.providerName).substr(7))).lexically_normal();
        std::error_code scratchError;
        const bool created = std::filesystem::create_directories(policy.scratchRoot, scratchError);
        if (scratchError || std::filesystem::is_symlink(std::filesystem::symlink_status(policy.scratchRoot)))
          throw std::invalid_argument("KV handoff scratch directory is unavailable");
        if (created) std::filesystem::permissions(policy.scratchRoot,
          std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
        contextTemplate.saveBatchLimits.maxEntries =
          withdrawalOptions.maxConversations * policy.maxRolesPerEvent;
        contextTemplate.saveBatchLimits.maxMetadataBytes = 4ULL << 20;
        contextTemplate.saveBatchLimits.maxTotalBytes = positive("max_withdrawal_bytes",
          ndnsf_distributed_repo::REPO_USER_STORAGE_LIMIT_BYTES,
          ndnsf_distributed_repo::REPO_USER_STORAGE_LIMIT_BYTES);
        withdrawalOptions.maxTotalBytes = contextTemplate.saveBatchLimits.maxTotalBytes;
        const auto& repo = value.at("repo");
        const NativeDurableStorageGrantRepoTargetV1 target{
          repo.at("repo_node").get<std::string>(), repo.at("provider_identity").get<std::string>(),
          repo.at("service_prefix").get<std::string>()};
        for (const auto& role : allowedRoles)
          contextTemplate.repoTargetByRole.emplace(role,
            NativeDurableStorageGrantRepoTargetV1{target.repoNode, target.providerIdentity, target.servicePrefix});
        const auto& configuredOwners = value.at("owner_certificates");
        if (!configuredOwners.is_array() || configuredOwners.empty() || configuredOwners.size() > 64)
          throw std::invalid_argument("KV handoff requires 1..64 pinned Owner certificates");
        std::map<ndn::Name, ndn::security::Certificate> owners;
        std::vector<ndn::Name> ownerIdentities;
        const auto configRoot = std::filesystem::absolute(options.kvHandoffConfigPath).parent_path();
        auto ownerIssuer = controllerCert;
        if (value.contains("owner_issuer_certificate")) {
          const auto issuerPath = configRoot / value.at("owner_issuer_certificate").get<std::string>();
          std::error_code issuerError;
          const auto issuerBytes = std::filesystem::file_size(issuerPath, issuerError);
          if (issuerError || issuerBytes == 0 || issuerBytes > 64 * 1024)
            throw std::invalid_argument("KV Owner issuer certificate is unavailable or exceeds bound");
          const auto issuer = ndn::io::load<ndn::security::Certificate>(issuerPath.string());
          if (!issuer || !issuer->getValidityPeriod().isValid())
            throw std::invalid_argument("KV Owner issuer trust pin is invalid");
          ownerIssuer = *issuer;
        }
        for (const auto& entry : configuredOwners) {
          const auto certificatePath = configRoot / entry.get<std::string>();
          std::error_code certificateError;
          const auto certificateBytes = std::filesystem::file_size(certificatePath, certificateError);
          if (certificateError || certificateBytes == 0 || certificateBytes > 64 * 1024)
            throw std::invalid_argument("KV Owner certificate is unavailable or exceeds bound");
          const auto certificate = ndn::io::load<ndn::security::Certificate>(certificatePath.string());
          if (!certificate || !ownerIssuer.getValidityPeriod().isValid() ||
              !certificate->getValidityPeriod().isValid() ||
              !ndn::security::verifySignature(*certificate, ownerIssuer) ||
              !owners.emplace(certificate->getIdentity(), *certificate).second)
            throw std::invalid_argument("KV Owner certificate does not match its unique identity and issuer trust pin");
          ownerIdentities.push_back(certificate->getIdentity());
        }
        const auto& signingCert = *repoSigningCert;
        contextTemplate.publication.storageWriter = repoUser;
        contextTemplate.publication.signingCertificate = signingCert;
        contextTemplate.publication.workspace = policy.scratchRoot;
        contextTemplate.publication.repoNode = target.repoNode;
        contextTemplate.publication.repoProvider = target.providerIdentity;
        contextTemplate.publication.repoServicePrefix = target.servicePrefix;
        contextTemplate.publication.maxStateBytes =
          positive("max_state_bytes", 128ULL << 20, 128ULL << 20);
        const auto limits = nativeKvPublicationLimits(contextTemplate.publication);
        const auto perRoleScratch = limits.first.portable.maxEncodedBytes +
          limits.second.maxWireBytes + policy.maxPacketSetWireBytesPerRole;
        policy.maxScratchBytesPerEvent = multiply(perRoleScratch, policy.maxRolesPerEvent);
        policy.scratchQuotaBytes = multiply(policy.maxScratchBytesPerEvent, policy.maxConcurrentEvents);
        nativeService.handoff =
          std::make_shared<const NativeProviderHandoffConfig>(contextTemplate.publication);
        nativeService.handoffOwnerContextResolver =
          [owners = std::move(owners), contextTemplate,
           ownerIssuer, service = ndn::Name(options.serviceName)](
              const ndn::Name& owner, const ndn::Name& requestedService, const std::string&) {
            const auto found = owners.find(owner);
            if (requestedService != service || found == owners.end() ||
                !found->second.getValidityPeriod().isValid() ||
                !ownerIssuer.getValidityPeriod().isValid() ||
                !ndn::security::verifySignature(found->second, ownerIssuer))
              throw std::invalid_argument("HANDOFF_OWNER_TRUST_PROFILE_MISMATCH");
            auto context = contextTemplate;
            context.ownerEncryptionCertificate = found->second;
            return context;
          };
        // Exercise the configured resolver before model work, using the same
        // validation as an authenticated Begin without taking a save fence.
        for (const auto& owner : ownerIdentities) {
          (void)resolveNativeConversationHandoffOwnerContextV1(
            nativeService.handoffOwnerContextResolver, owner,
            ndn::Name(options.serviceName), "startup-context-check");
        }
        logRuntimeEvidence("NDNSF_DI_HANDOFF_CONFIG_VALIDATED owners=" +
          std::to_string(ownerIdentities.size()) + " roles=" +
          std::to_string(allowedRoles.size()));
      }
      if (options.checkKvHandoffConfig) {
        std::cout << "NDNSF_DI_HANDOFF_CONFIG_CHECK_PASS" << std::endl;
        return 0;
      }
      const std::weak_ptr<ndn_service_framework::ServiceProvider> weakProvider = provider;
      auto makeBaseAckDecision =
        [rolesText = joinRoles(allowedRoles),
         allowedRoles,
         provisioningState,
         weakProvider,
         serviceName = ndn::Name(options.serviceName),
         providerName = ndn::Name(options.providerName),
         nativeOfferConfig,
         recipientWire = ndn_service_framework::selectionGatedHex(
           ndn::span<const uint8_t>(recipientBlock.data(), recipientBlock.size())),
         enableAdmissionLease = options.enableAdmissionLease,
         allowSelectionGenerationOptions = options.allowSelectionGenerationOptions,
         admissionLeaseTtlMs = options.admissionLeaseTtlMs](
          const ndn_service_framework::RequestMessage& request) {
          const auto provider = weakProvider.lock();
          if (!provider) {
            ndn_service_framework::ServiceProvider::AckDecision unavailable;
            unavailable.status = false;
            unavailable.message = "Provider is shutting down";
            return unavailable;
          }
          try {
            const auto payload = request.getPayload();
            (void)detail::requiresSelectionGenerationOptions(
              std::string(payload.begin(), payload.end()), allowSelectionGenerationOptions);
          }
          catch (const std::exception&) {
            ndn_service_framework::ServiceProvider::AckDecision rejected;
            rejected.status = false;
            rejected.message = "DI_REQUEST_OPTIONS_TRANSPORT_INVALID";
            return rejected;
          }
          bool issuedV3Offer = false;
          NativeProviderReadinessState::AcceptedPayloadFactory acceptedPayload;
          if (nativeOfferConfig) {
            acceptedPayload = [&request, &nativeOfferConfig, &issuedV3Offer, &recipientWire](
                const ndn_service_framework::ServiceProvider::AckDecision& admitted)
                -> std::optional<ndn_service_framework::ServiceProvider::AckDecision> {
              const auto requestPayload = request.getPayload();
              const auto nowMs = static_cast<std::uint64_t>(
                std::max<long long>(0, epochMs()));
              const bool includeRecipient = request.isInvocationV3() &&
                request.hasRequestCapabilities() &&
                request.getRequestCapabilities().hasField(NATIVE_TENSOR_RECIPIENT_V1) &&
                request.getRequestCapabilities().getField(NATIVE_TENSOR_RECIPIENT_V1) == "optional";
              const auto offer = issueNativeProviderOfferV3(
                std::vector<std::uint8_t>(requestPayload.begin(), requestPayload.end()),
                *nativeOfferConfig, nowMs, includeRecipient ? recipientWire : std::string{});
              if (!offer) return std::nullopt;
              issuedV3Offer = true;
              auto decision = admitted;
              decision.status = offer->status;
              decision.message = offer->message;
              decision.payload = textBuffer(offer->payload);
              decision.pendingStateTtlMs = offer->pendingStateTtlMs;
              return decision;
            };
          }
          ndn_service_framework::ServiceProvider::AckDecision decision;
          try {
            decision = provisioningState->makeAckDecision(
              rolesText, providerName, serviceName, acceptedPayload);
          }
          catch (const std::exception& error) {
            // Core turns an exception here into a negative decision and sends no
            // ACK for an invocation-V3 request, so without this record the
            // requester only sees a timeout.
            std::cerr << "NDNSF_DI_NATIVE_PROVIDER_ACK_DECISION_FAILED service="
                      << serviceName << " provider=" << providerName
                      << " what=" << error.what() << std::endl;
            throw;
          }
          // Update NDNSD meta with live capacity from this ACK decision
          if (decision.status) {
            auto payloadText = bufferText(decision.payload);
            provider->updateNdnsdMeta("roles", rolesText);
            provider->updateNdnsdMeta("runtimeStatus", "ready");
            // Parse semicolon-delimited key=value fields for capacity
            std::string current;
            for (char ch : payloadText) {
              if (ch == ';') {
                auto eq = current.find('=');
                if (eq != std::string::npos && eq > 0 && eq + 1 < current.size()) {
                  provider->updateNdnsdMeta(current.substr(0, eq), current.substr(eq + 1));
                }
                current.clear();
              } else {
                current.push_back(ch);
              }
            }
          }
          if (enableAdmissionLease && decision.status && !issuedV3Offer) {
            ndn_service_framework::ServiceProvider::GenericAdmissionLease lease;
            lease.leaseId = nativeTracerLeaseId(providerName.toUri());
            lease.providerName = providerName;
            lease.serviceName = serviceName;
            lease.expiresAtMs = static_cast<std::uint64_t>(
              std::max<long long>(0, epochMs() + admissionLeaseTtlMs));
            const auto proof = nativeTracerLeaseProof(allowedRoles);
            if (!proof.empty()) {
              lease.resourceBindingProof = textBuffer(proof);
            }
            provider->grantGenericAdmissionLease(lease);
            std::string payload = bufferText(decision.payload);
            if (!payload.empty() && payload.back() != ';') {
              payload.push_back(';');
            }
            payload += "leaseId=" + lease.leaseId + ";";
            payload += "leaseProvider=" + lease.providerName.toUri() + ";";
            payload += "leaseService=" + lease.serviceName.toUri() + ";";
            payload += "leaseExpiresAtMs=" + std::to_string(lease.expiresAtMs) + ";";
            if (!proof.empty()) {
              payload += "resourceBindingProof=" + proof + ";";
            }
            decision.payload = textBuffer(payload);
            {
              std::ostringstream record;
              record << "NDNSF_DI_NATIVE_PROVIDER_ADMISSION_LEASE_GRANTED"
                       << " provider=" << providerName
                       << " service=" << serviceName
                       << " leaseId=" << lease.leaseId
                       << " proof=" << (proof.empty() ? "-" : proof);
              logRuntimeEvidence(record.str());
            }
          }
          {
            std::ostringstream record;
            record << "NDNSF_DI_NATIVE_PROVIDER_ACK_DECISION"
                     << " provider=" << providerName
                     << " roles=" << rolesText
                     << " status=" << (decision.status ? 1 : 0)
                     << " message=\"" << decision.message << "\""
                     << " payload=\"" << bufferText(decision.payload) << "\"";
            logRuntimeEvidence(record.str());
          }
          return decision;
        };
      if (nativeOfferConfig) {
        NativeProviderOfferV4Config v4Config;
        v4Config.provider = nativeOfferConfig->provider;
        v4Config.service = nativeOfferConfig->service;
        v4Config.bootEpoch = nativeOfferConfig->bootEpoch;
        v4Config.segmentManifestEnabled = options.segmentManifestEnabled;
        if (!options.repoProbeProvider.empty()) {
          v4Config.repoProbeHistory = [
            weak = std::weak_ptr<ndn_service_framework::ServiceProvider>(provider),
            repo = ndn::Name(options.repoProbeProvider), providerBootId](
              const std::string& target, std::uint64_t now, std::uint64_t expires) {
            using ndn_service_framework::NetworkProbeTrain;
            std::vector<NativeJson> rows;
            const auto owner = weak.lock();
            if (!owner || repo.toUri() != target) return rows;
            constexpr auto train = NetworkProbeTrain::SHORT;
            const auto samples = owner->getCachedPeerProbeSamples({repo}, train);
            if (samples.size() != 2) return rows;
            for (const auto& [sample, expiry] : samples) {
              auto converted = makeNativeProviderLinkObservationsV4(
                {sample}, owner->getName().toUri(), providerBootId, {}, now,
                std::min(expires, expiry), train);
              if (converted.empty()) return std::vector<NativeJson>{};
              rows.push_back(std::move(converted.front()));
            }
            return rows;
          };
        }
        const auto& benchmark = options.benchmark.result;
        if (benchmark.contains("score_ms")) {
          const auto& env = benchmark.at("environment");
          const bool gpu = env.at("backend") == "onnxruntime-cuda";
          NativeJson row = {{"device", gpu ? "cuda:0" : "cpu"},
                            {"backend", env.at("backend")}, {"threads", env.at("threads")},
                            {"cpu_millicores", env.at("cpu_millicores")}};
          if (gpu)
            row["device_digest"] = nativePlanningDigest(
              "cuda:" + benchmark.at("uuid").get<std::string>());
          for (const auto* field : {"measurement_id", "config_digest", "suite_digest",
                                    "measured_at_ms", "expires_at_ms", "score_ms"})
            row[field] = benchmark.at(field);
          for (const auto& part : benchmark.at("cases"))
            row["parts_ms"].push_back(part.at("elapsed_ms"));
          v4Config.computeBenchmarks.push_back(std::move(row));
        }
        if (options.queueWaitBoundMsPerItem > 0)
          v4Config.queueWaitBoundMsPerItem =
            static_cast<double>(options.queueWaitBoundMsPerItem);
        v4Config.signerKeyId = nativeOfferConfig->signerKeyId;
        v4Config.signDigest = nativeOfferConfig->signDigest;
        v4Config.publishOfferObject =
          [weakProvider = std::weak_ptr<ndn_service_framework::ServiceProvider>(provider),
           localProvider = options.providerName] (const std::string& offerWire) {
            const auto owner = weakProvider.lock();
            if (!owner)
              return std::string{};
            try {
              const auto name = makeNativeProviderOfferV4ObjectName(
                localProvider, offerWire);
              const ndn::Buffer payload(
                reinterpret_cast<const std::uint8_t*>(offerWire.data()), offerWire.size());
              if (!owner->publishProviderExactData(ndn::Name(name), payload, 60000))
                return std::string{};
              return name;
            }
            catch (const std::exception&) {
              return std::string{};
            }
          };
        nativeService.asyncAckHandler = makeNativeProviderObservationAckHandlerV4(
          makeBaseAckDecision, std::move(v4Config),
          [telemetryCollector, leaseCharges] {
            auto sample = telemetryCollector->snapshot();
            for (const auto& charge : leaseCharges())
              charge.deductFrom(sample.resources);
            return sample;
          },
          [sharedModelSource, offeredBackend = options.offerBackend,
           offeredDevices = options.offerDevices,
           weakArtifactCache = std::weak_ptr<ProviderArtifactCache>(artifactCache),
           weakRunnerCache = std::weak_ptr<NativeProviderRunnerReuseCache>(runnerReuseCache),
           weakSessionCache = std::weak_ptr<OnnxRuntimeSessionCache>(sessionCache),
           weakPlaintextCache = std::weak_ptr<NativeProtectedPlaintextCache>(
             protectedPlaintextCache),
           weakPersistentRecipeIndex =
             std::weak_ptr<NativePersistentRecipeResidencyIndex>(
               persistentRecipeResidencyIndex)](
              const std::vector<NativeJson>& candidateArtifacts,
              const std::string& processEpoch,
              const std::uint64_t capturedAtMs,
              const std::uint64_t expiresAtMs) {
            const auto artifactCache = weakArtifactCache.lock();
            const auto runnerCache = weakRunnerCache.lock();
            const auto sessionCache = weakSessionCache.lock();
            const auto plaintextCache = weakPlaintextCache.lock();
            const auto persistentIndex = weakPersistentRecipeIndex.lock();
            auto snapshot = queryNativeProviderResidencyOwnersV4(
              candidateArtifacts, processEpoch, capturedAtMs, expiresAtMs,
              artifactCache.get(), runnerCache.get(), sessionCache.get(),
              plaintextCache.get(), persistentIndex.get(), offeredBackend, offeredDevices);
            if (sharedModelSource)
              sharedModelSource->apply(snapshot);
            return snapshot;
          },
          [weakProvider = std::weak_ptr<ndn_service_framework::ServiceProvider>(provider),
           localProvider = options.providerName, providerBootId](
              const NativeJson& envelope, const NativeProviderTelemetrySnapshot& telemetry,
              std::uint64_t nowMs, std::uint64_t offerExpiresAtMs) {
            std::vector<NativeJson> rows;
            const auto owner = weakProvider.lock();
            // Observation only: name which guard keeps cached directed samples
            // out of the offer, so a run can tell "no cached sample" from
            // "sample rejected". No row, offer or decision changes.
            const auto reject = [&] (const char* reason) {
              logRuntimeEvidence("NDNSF_DI_CACHED_LINK_REJECT provider=" + localProvider +
                " reason=" + reason);
              return rows;
            };
            if (!owner) return reject("no-owner");
            if (!telemetry.resources.isMeasured()) return reject("resources-unmeasured");
            if (telemetry.resources.topologyDigest.empty()) return reject("no-topology-digest");
            if (!envelope.contains("candidate_providers") ||
                !envelope.at("candidate_providers").is_array() ||
                envelope.at("candidate_providers").size() > 16)
              return reject("candidate-providers-invalid");
            std::vector<ndn::Name> peers;
            for (const auto& candidate : envelope.at("candidate_providers")) {
              if (!candidate.is_string()) return reject("candidate-not-string");
              peers.emplace_back(candidate.get<std::string>());
            }
            std::size_t cachedSamples = 0;
            std::size_t notAllowed = 0;
            std::size_t convertedRows = 0;
            for (const auto& item : owner->getCachedPeerProbeSamples(peers)) {
              ++cachedSamples;
              const auto& sample = item.first;
              const auto src = sample.kind == ndn_service_framework::NetworkTelemetrySampleKind::ActiveProbeRtt
                ? sample.providerName.toUri() : sample.peerName.toUri();
              const auto dst = sample.kind == ndn_service_framework::NetworkTelemetrySampleKind::ActiveProbeRtt
                ? sample.peerName.toUri() : sample.providerName.toUri();
              const auto field = sample.kind == ndn_service_framework::NetworkTelemetrySampleKind::ActiveProbeRtt
                ? "rtt_pairs" : "goodput_edges";
              bool allowed = false;
              if (envelope.contains(field) && envelope.at(field).is_array())
                for (const auto& pair : envelope.at(field))
                  if (pair.is_object() && pair.value("src_provider", std::string{}) == src &&
                      pair.value("dst_provider", std::string{}) == dst) allowed = true;
              if (!allowed) { ++notAllowed; continue; }
              auto converted = makeNativeProviderLinkObservationsV4(
                {sample}, localProvider, providerBootId, telemetry.resources.topologyDigest,
                nowMs, std::min(offerExpiresAtMs, item.second));
              convertedRows += converted.size();
              for (auto& row : converted) rows.push_back(std::move(row));
            }
            logRuntimeEvidence("NDNSF_DI_CACHED_LINK_SUMMARY provider=" + localProvider +
              " cached_samples=" + std::to_string(cachedSamples) +
              " not_allowed=" + std::to_string(notAllowed) +
              " converted_rows=" + std::to_string(convertedRows) +
              " rows=" + std::to_string(rows.size()));
            return rows;
          }, tensorSegmentBytes);
      }
      else {
        nativeService.asyncAckHandler =
          [makeBaseAckDecision](
            const ndn_service_framework::ServiceProvider::AckRequestContext&,
            const ndn_service_framework::RequestMessage& request,
            ndn_service_framework::ServiceProvider::AsyncAckCompletion complete) {
            if (complete)
              complete(makeBaseAckDecision(request));
          };
      }
      nativeService.asyncAckHandler =
        [telemetryCollector, conflictLeasePolicy, conflictResourceKey,
         handler = std::move(nativeService.asyncAckHandler)](
          const ndn_service_framework::ServiceProvider::AckRequestContext& context,
          const ndn_service_framework::RequestMessage& request,
          ndn_service_framework::ServiceProvider::AsyncAckCompletion complete) {
          if (!context.isCancelled()) {
            telemetryCollector->refreshBeforeAck(context.deadline);
          }
          const bool cancelled = context.isCancelled();
          if (cancelled || std::chrono::steady_clock::now() >= context.deadline) {
            if (complete) {
              ndn_service_framework::ServiceProvider::AckDecision expired;
              expired.status = false;
              expired.message = cancelled ? "Service registration closed before ACK completed"
                                          : "ACK request deadline expired";
              complete(std::move(expired));
            }
            return;
          }
          if (!conflictResourceKey || !complete) {
            handler(context, request, std::move(complete));
            return;
          }
          handler(context, request,
            [policy = conflictLeasePolicy, key = conflictResourceKey, context,
             complete = std::move(complete)](
                ndn_service_framework::ServiceProvider::AckDecision decision) mutable {
              if (decision.status) {
                try {
                  const auto offer = decodeNativeProviderOfferV3(bufferText(decision.payload));
                  if (context.isCancelled() || context.requesterIdentity.empty() ||
                      offer.requestId != context.requestId.toUri() ||
                      offer.service != context.serviceName.toUri())
                    throw std::invalid_argument("conflict resource ACK identity mismatch");
                  NativeJson proof{{"schema", ndnsf::di::detail::CONFLICT_RESOURCE_PROOF},
                    {"authority", policy->authority}, {"provider", offer.provider},
                    {"service", offer.service}, {"provider_boot", offer.bootEpoch},
                    {"requester", context.requesterIdentity.toUri()},
                    {"request_id", offer.requestId}, {"attempt", offer.attempt},
                    {"resource", policy->resource}, {"quantity", policy->quantity},
                    {"issued_at_ms", offer.capturedAtMs}, {"expires_at_ms", offer.expiresAtMs}};
                  proof["signature"] = ndnsf::di::detail::signNativeGrantBytes(
                    *key, nativeCanonicalJson(proof));
                  const auto wire = nativeCanonicalJson(proof);
                  decision.providerCapabilityFields.emplace(
                    ndnsf::di::detail::CONFLICT_RESOURCE_PROOF_FIELD, wire);
                  for (auto& fields : decision.providerCapabilityFieldFallbacks)
                    fields.emplace(ndnsf::di::detail::CONFLICT_RESOURCE_PROOF_FIELD, wire);
                  decision.providerCapabilityFieldFallbacks.push_back(
                    {{ndnsf::di::detail::CONFLICT_RESOURCE_PROOF_FIELD, wire}});
                }
                catch (const std::exception&) {
                  decision = {};
                  decision.status = false;
                  decision.message = "DI_CONFLICT_RESOURCE_PROOF_UNAVAILABLE";
                }
              }
              complete(std::move(decision));
            });
        };
      // Observation seam invoked by host->serve once the native runtime is
      // assembled, before its collaboration registration is installed: bind
      // the runtime capacity/evidence snapshot to readiness and telemetry,
      // exactly the wiring the old readyHandler forwarder owned.
      nativeService.runtimeObserver =
        [provisioningState,
         allowedRoles,
         capacitySnapshot,
         capacitySnapshotMutex,
         telemetryCollector,
         selectionProvisioned = options.selectionProvisioned,
         stageServiceTimeObserver,
         executionEvidenceObserver](
          const ndnsf::di::NativeProviderCollaborationRuntime& runtime) {
          {
            std::lock_guard<std::mutex> lock(*capacitySnapshotMutex);
            *capacitySnapshot = runtime.capacitySnapshot;
          }
          *stageServiceTimeObserver = [telemetryCollector](
            std::chrono::milliseconds duration) {
            telemetryCollector->recordStageServiceTime(duration);
          };
          telemetryCollector->refreshBeforeAck(std::chrono::steady_clock::time_point::max());
          if (selectionProvisioned)
            telemetryCollector->start();
          std::map<std::string, ExecutionEvidence> executionEvidenceByRole;
          for (const auto& item : runtime.executionEvidence) {
            for (const auto& role : item.roles) {
              executionEvidenceByRole[role] = item;
            }
          }
          if (!runtime.executionEvidence.empty()) {
            auto executionEvidence = aggregateExecutionEvidence(
              runtime.executionEvidence);
            provisioningState->setExecutionEvidence(executionEvidence);
            {
              std::ostringstream record;
              record << "NDNSF_DI_EXECUTION_EVIDENCE "
                       << executionEvidenceToJson(executionEvidence);
              logRuntimeEvidence(record.str());
            }
          }
          else {
            // Canonical role assembly is deliberately deferred until an
            // authenticated Selection.  Readiness is capability-only here;
            // per-role execution evidence is published after ORT loads.
            {
              std::ostringstream record;
              record << "NDNSF_DI_EXECUTION_EVIDENCE_DEFERRED"
                       << " reason=post-selection-assembly"
                       << " roles=" << allowedRoles.size();
              logRuntimeEvidence(record.str());
            }
          }
          provisioningState->setExecutionEvidenceByRole(std::move(executionEvidenceByRole));
          auto executionEvidenceMutex = std::make_shared<std::mutex>();
          auto fullObservationLogged = std::make_shared<bool>(false);
          auto lastObservedProfilePath = std::make_shared<std::string>();
          auto lastObservedProfileRequestId = std::make_shared<std::string>();
          auto lastObservedExecutionCompleted = std::make_shared<bool>(false);
          *executionEvidenceObserver =
            [executionEvidenceMutex, provisioningState,
             fullObservationLogged, lastObservedProfilePath,
             lastObservedProfileRequestId, lastObservedExecutionCompleted]
            (const ExecutionEvidence& observed) {
              std::lock_guard<std::mutex> lock(*executionEvidenceMutex);
              const auto summary = provisioningState->updateExecutionEvidence(observed);
              logRuntimeEvidence(summary);
              const bool fullObservationChanged =
                !*fullObservationLogged ||
                observed.providerProfilePath != *lastObservedProfilePath ||
                observed.profileRequestId != *lastObservedProfileRequestId ||
                observed.executionCompleted != *lastObservedExecutionCompleted;
              if (fullObservationChanged) {
                std::ostringstream record;
                record << "NDNSF_DI_EXECUTION_EVIDENCE_OBSERVED "
                         << executionEvidenceToJson(observed);
                logRuntimeEvidence(record.str());
                *fullObservationLogged = true;
                *lastObservedProfilePath = observed.providerProfilePath;
                *lastObservedProfileRequestId = observed.profileRequestId;
                *lastObservedExecutionCompleted = observed.executionCompleted;
              }
            };
        };

      // The installTask assembles the runtime and registers the service
      // through host->serve before the event loop starts (the main thread
      // waits on serveCompleted below), then polls the Controller permission
      // and marks readiness once the event loop is running.
      auto serveCompleted = std::make_shared<std::atomic<bool>>(false);
      auto provisionFailed = std::make_shared<std::atomic<bool>>(false);
      auto runLimitReached = std::make_shared<std::atomic<bool>>(false);
      auto provisioningDone = std::make_shared<std::atomic<bool>>(false);
      auto servicePrerequisitesReady = std::make_shared<std::atomic<bool>>(false);
      auto serveCompletedMutex = std::make_shared<std::mutex>();
      auto serveCompletedCv = std::make_shared<std::condition_variable>();
      auto provisioningDoneMutex = std::make_shared<std::mutex>();
      auto provisioningDoneCv = std::make_shared<std::condition_variable>();
      auto signalServeCompleted = [serveCompleted, serveCompletedMutex,
                                   serveCompletedCv] {
        {
          std::lock_guard<std::mutex> lock(*serveCompletedMutex);
          *serveCompleted = true;
        }
        serveCompletedCv->notify_all();
      };
      auto signalProvisioningDone = [provisioningDone, provisioningDoneMutex,
                                     provisioningDoneCv] {
        {
          std::lock_guard<std::mutex> lock(*provisioningDoneMutex);
          provisioningDone->store(true, std::memory_order_release);
        }
        provisioningDoneCv->notify_all();
      };
      auto installTask =
        [options,
         sharedModelSource,
         shareCompletions,
         withdrawalDrainTimeout,
         statisticsOutput,
         tensorSegmentBytes,
         plan,
         specs,
         ggufDeployments,
         strataCache,
         ggufChat,
         allowedRoles,
         providerBootId,
         providerStartedAtMs,
         factory,
         stateProbe,
         artifactCache,
         sessionCache,
         protectedPlaintextCache,
         persistentRecipeResidencyIndex,
         runnerReuseCache,
         protectedResidentAuthority,
         providerCert,
         tensorRecipientName = tensorRecipient.getName().toUri(),
         controllerCert,
         controllerIdentity,
         provisioningState,
         stageServiceTimeObserver,
         executionEvidenceObserver,
         provider,
         servicePrerequisitesReady,
         providerHost,
         nativeService,
         registrationOut = &nativeRegistration,
         provisionFailed,
         runLimitReached,
         signalServeCompleted,
         signalProvisioningDone,
         &face,
         &keyChain,
         trainingConfig] () mutable {
          try {
            provisioningState->markInstalling(
              "waiting for authenticated post-Selection role assembly");
            // Tell other users via negative-ACK what's happening
            provisioningState->setProvisioningContext(
              options.providerName,      // deploymentId placeholder
              joinRoles(allowedRoles),   // which roles
              30000);                    // estimated 30s to ready
            {
              std::ostringstream record;
              record << "NDNSF_DI_NATIVE_PROVIDER_PROVISION_INSTALLING"
                       << " artifactReferences=" << options.artifactReferencesPath
                       << " cacheDir=" << options.artifactCacheDir;
              logRuntimeEvidence(record.str());
            }

            // The post-Selection factory reconstructs a role spec from the
            // canonical assembly cache. Preserve the validated resident
            // opt-in across that reconstruction; otherwise the preparation
            // context adds a request profile and disables the ORT session
            // cache even though the service manifest requested residency.
            std::map<std::string, bool> residentSessionByRole;
            std::map<std::string, std::string> executionDelayByRole;
            for (const auto& item : specs) {
              const auto found = item.second.metadata.find("residentSession");
              const bool resident =
                found != item.second.metadata.end() &&
                (found->second == "true" || found->second == "1");
              residentSessionByRole[item.first] = resident;
              const auto delay = item.second.metadata.find("executionDelayMs");
              if (delay != item.second.metadata.end())
                executionDelayByRole.emplace(item.first, delay->second);
              std::ostringstream record;
              record << "NDNSF_DI_RESIDENT_POLICY role=" << item.first
                     << " manifestResident=" << (resident ? "true" : "false");
              logRuntimeEvidence(record.str());
            }
            {
              std::ostringstream record;
              record << "NDNSF_DI_NATIVE_PROVIDER_PLAN_READY roles="
                       << plan.roles.size()
                       << " activeRoles=" << allowedRoles.size();
              logRuntimeEvidence(record.str());
            }

            NativeProviderHandlerConfig config;
            config.deferGenerationOnHandlerWorker = options.handlerThreads != 0;
            config.useApplicationRoleExecutor = shareCompletions;
            config.compileTpOnnx = options.compileTpOnnx;
            config.maxSegmentSize = tensorSegmentBytes;
            config.segmentManifestEnabled = options.segmentManifestEnabled;
            config.tensorSignatureKeyType = options.tensorAuth.signatureKeyType;
            config.tensorOnDemand = options.tensorOnDemand;
            config.onnxCpuThreads = options.onnxCpuThreads;
            config.exactPacketDiskBudget =
              static_cast<std::uint64_t>(options.exactPacketDiskMiB) << 20;
            config.allowSelectionGenerationOptions = options.allowSelectionGenerationOptions;
            config.plan = plan;
            config.selectionProvisionedRoles = options.selectionProvisioned;
            config.assignment = defaultAssignment(plan, options.providerName, allowedRoles);
            // Preparation cost for an assembled artifact is only knowable from a
            // measured load; this wrapper records it without changing any decision.
            config.runnerFactory = std::make_shared<LoadObservingRunnerFactory>(
              factory, artifactCache, sessionCache);
            config.localProviderName = options.providerName;
            config.providerBootId = providerBootId;
            config.sharedModelSource = sharedModelSource;
            config.protectedResidentAuthority = protectedResidentAuthority;
            if (runnerReuseCache) {
              config.runnerReuseLookup =
                [runnerReuseCache, providerName = options.providerName, providerBootId](
                  const NativeSelectionProjectionV3& projection,
                  const std::shared_ptr<ProtectedRuntime>& protectedRuntime) {
                  return runnerReuseCache->lookup(
                    projection, providerName, providerBootId, protectedRuntime);
                };
              config.runnerReusePublisher =
                [runnerReuseCache, providerName = options.providerName, providerBootId](
                  const NativeSelectionProjectionV3& projection,
                  const std::shared_ptr<ProtectedRuntime>& protectedRuntime,
                  const std::shared_ptr<NativeModelRunner>& runner) {
                  runnerReuseCache->publish(
                    projection, providerName, providerBootId, protectedRuntime, runner);
                };
              config.runnerReusePublisherFactory =
                [runnerReuseCache, providerName = options.providerName, providerBootId](
                  const NativeSelectionProjectionV3& projection,
                  const std::shared_ptr<ProtectedRuntime>& protectedRuntime) {
                  return runnerReuseCache->bindPublisher(
                    projection, providerName, providerBootId, protectedRuntime);
                };
            }
            installNativeProtectedGrantFactory(config);
            if (!options.selectionProvisioned)
              config.planDigest = sha256File(options.planPath);
            if (const auto* mutation = std::getenv("SPEC180_YN_MUTATION")) {
              config.spec180YnMutation = mutation;
            }
            config.executionPolicy = plan.executionPolicy;
            if (trainingConfig) {
              // The Provider-local owner builds the bound training session
              // runner; the handler keeps its own binding checks.
              config.training = trainingConfig;
              config.trainingSessionPreparationFactory =
                [trainingConfig] (NativeTrainingRoleAdmission admission)
                  -> std::shared_ptr<NativeModelRunner> {
                  admission.shards =
                    makeNativeTrainingShardSource(*trainingConfig, admission.binding);
                  return makeNativeTrainingSessionRunner(std::move(admission), *trainingConfig);
                };
            }
            // The executable option is the deployment-owned budget for
            // authenticated inter-Provider dependency reads. It must not
            // extend the independent readiness/control deadlines.
            config.dependencyFetchTimeoutMs = options.repoFetchTimeoutMs;
            {
              std::ostringstream record;
              record << "NDNSF_DI_DEPENDENCY_FETCH_TIMEOUT_MS "
                       << config.dependencyFetchTimeoutMs;
              logRuntimeEvidence(record.str());
            }
            {
              std::ostringstream record;
              record << "NDNSF_DI_ASSEMBLY_TIMEOUT_MS "
                       << options.assemblyTimeoutMs;
              logRuntimeEvidence(record.str());
            }
            // Serving prepares a runner only after authenticated Selection.
            // Model adapters supply a spec; observations are bound once below.
            config.allowPreassembledV3Compatibility = false;
            config.requireGenerationTextOutput = true;
            if (!options.tokenizerJson.empty() || !options.cacheCompatibilitySourceDir.empty()) {
              const auto tokenizerPath = options.tokenizerJson;
              const auto tokenizerCache = std::make_shared<NativeGenerationDecoderCache>();
              if (!tokenizerPath.empty()) {
                tokenizerCache->digest = sha256File(tokenizerPath);
                NativeStandaloneTokenizerOptions tokenizerOptions;
                tokenizerOptions.tokenizerPath = tokenizerPath;
                tokenizerCache->decoders = makeNativeStandaloneTokenizerDecoders(
                  std::move(tokenizerOptions), tokenizerCache->digest);
              }
              config.generationDecodersFactory =
                [tokenizerPath, tokenizerCache, directory = options.cacheCompatibilitySourceDir]
                (const std::string& tokenizerDigest) {
                  std::lock_guard<std::mutex> lock(tokenizerCache->mutex);
                  if (tokenizerCache->decoders &&
                      tokenizerCache->digest == tokenizerDigest) {
                    return *tokenizerCache->decoders;
                  }
                  NativeStandaloneTokenizerOptions tokenizerOptions;
                  tokenizerOptions.tokenizerPath = tokenizerPath;
                  auto decoders = tokenizerPath.empty()
                    ? makeNativeCachedTokenizerDecoders(directory, tokenizerDigest)
                    : makeNativeStandaloneTokenizerDecoders(std::move(tokenizerOptions),
                                                            tokenizerDigest);
                  tokenizerCache->digest = tokenizerDigest;
                  tokenizerCache->decoders = std::move(decoders);
                  return *tokenizerCache->decoders;
                };
            }
            const auto assemblyCacheDir = options.artifactCacheDir;
            const auto assemblyProviderIdentity = options.providerName;
            // Pinned OA02 worker (path + content hash): every post-Selection
            // assembly spawns this binary and re-probes its hash first.
            const auto assemblyWorkerLocation = resolveNativeOnnxWorkerLocation();
            config.runnerPreparationFactory =
              [assemblyCacheDir,
               cacheCompatibilitySourceDir = options.cacheCompatibilitySourceDir,
               assemblyProviderIdentity,
               residentSessionByRole,
               executionDelayByRole,
               ggufDeployments,
               strataCache,
               ggufChat,
               assemblyTimeoutMs = options.assemblyTimeoutMs,
               assemblyWorkerLocation,
               providerCert,
               providerBootId,
               providerStartedAtMs,
               protectedResidentAuthority,
               protectedPlaintextCache,
               persistentRecipeResidencyIndex,
               artifactCache,
               &keyChain] (
                ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
                const NativeSelectionProjectionV3& projection,
                const std::shared_ptr<ProtectedRuntime>& protectedRuntime) {
                std::map<std::string, NativeGgufPipelineDeployment> selected;
                if (strataCache) {
                  const auto& role = projection.assemblyContract();
                  selected.emplace(role.selectedRole, strataCache->resolve(role));
                }
                auto spec = prepareMaintainedNativeRole(projection, [&] {
                  NativeModelRunnerSpec spec;
                  NativeCanonicalOnnxAssemblerOptions assemblyOptions;
                  assemblyOptions.cacheDir = assemblyCacheDir;
                  assemblyOptions.persistentRecipeResidencyIndex =
                    persistentRecipeResidencyIndex;
                  assemblyOptions.cacheCompatibilitySourceDir = cacheCompatibilitySourceDir;
                  assemblyOptions.providerIdentity = assemblyProviderIdentity;
                  assemblyOptions.assemblyTimeoutMs = static_cast<std::uint64_t>(
                    assemblyTimeoutMs);
                  assemblyOptions.protectedRuntime = protectedRuntime;
                  assemblyOptions.protectedPlaintextCache = protectedPlaintextCache;
                  assemblyOptions.workerLocation = assemblyWorkerLocation;
                  assemblyOptions.reportProgress = makeNativeAssemblyProgressReporter(
                    ctx, projection, projection.assemblyContract().backend.empty()
                      ? std::string("native") : projection.assemblyContract().backend,
                    1, 0, projection.assemblyProgressSequence);
                  if (protectedRuntime) {
                    assemblyOptions.roleAssemblySpecDigest = nativeAssemblyDigestFromValidatedProjection(projection);
                  }
                  nativeBindStoredModelAssemblyCache(projection, assemblyOptions);
                  assemblyOptions.signManifest =
              [&keyChain, providerCert](const std::string& manifestBytes) {
                      return signNativeAssemblyManifest(
                        keyChain, providerCert, manifestBytes);
                    };
                  bindNativeSourceProgramManifestAuthentication(projection, assemblyOptions,
                                                                keyChain, providerCert);
                  logProviderPreparationProgress(projection, "CACHE_ACQUIRE_BEGIN",
                                                 "provider-artifact-cache");
                  const auto control = makeNativeAssemblyControl(ctx, projection);
                  const auto& role = projection.assemblyContract();
                  const auto key = nativeProviderArtifactKey(projection,
                    assemblyProviderIdentity, projection.canonicalArtifactName,
                    role.modelManifestDigest);
                  const auto diskCacheHit = std::make_shared<std::atomic<bool>>(false);
                  auto lease = artifactCache->acquireWithRunner(
                    key, projection, control,
                    [&ctx, projection, assemblyOptions, diskCacheHit]
                    (const NativeRequestControl& jobControl) mutable {
                      auto jobOptions = assemblyOptions;
                      jobOptions.shouldCancel = jobControl.cancelled;
                      jobOptions.assemblyTimeoutMs = static_cast<std::uint64_t>(std::max<long long>(
                        1, std::chrono::duration_cast<std::chrono::milliseconds>(
                          jobControl.deadline - std::chrono::steady_clock::now()).count()));
                      logProviderPreparationProgress(projection, "CACHE_BUILD_BEGIN",
                                                     "cache-flight-creator");
                      NativeModelRunnerSpec built;
                      logProviderPreparationProgress(projection, "CACHE_LOOKUP_BEGIN",
                                                     "recipe-addressed");
                      if (const auto cached = tryLoadNativeCanonicalOnnxRoleFromCache(
                            ctx, projection, jobOptions)) {
                        built = *cached;
                        diskCacheHit->store(true, std::memory_order_relaxed);
                        logProviderPreparationProgress(projection, "CACHE_LOOKUP_HIT",
                                                       "recipe-addressed-trusted");
                      }
                      else {
                        logProviderPreparationProgress(projection, "CACHE_LOOKUP_MISS",
                                                       "cold-assembly");
                        logProviderPreparationProgress(projection, "ASSEMBLY_CALL_BEGIN",
                                                       "canonical-onnx");
                        built = prepareNativeCanonicalOnnxRole(ctx, projection, jobOptions);
                        logProviderPreparationProgress(projection, "ASSEMBLY_CALL_DONE",
                                                       "canonical-onnx");
                      }
                      const auto encryptedPath = built.metadata.find("encryptedArtifactPath");
                      const bool protectedCiphertext = encryptedPath != built.metadata.end() &&
                        !encryptedPath->second.empty();
                      if (!protectedCiphertext && built.path.empty())
                        throw std::runtime_error("DI_PROVIDER_ARTIFACT_ASSEMBLED_PATH_MISSING");
                      if (!protectedCiphertext)
                        built.metadata["assembledCachePath"] = built.path;
                      const auto artifactPath = protectedCiphertext
                        ? std::filesystem::path(encryptedPath->second)
                        : std::filesystem::path(built.path);
                      std::error_code sizeError;
                      const auto artifactBytes = std::filesystem::file_size(artifactPath, sizeError);
                      if (sizeError || artifactBytes == 0)
                        throw std::runtime_error("DI_PROVIDER_ARTIFACT_CACHE_FILE_MISSING");
                      auto artifact = std::make_shared<PreparedProviderArtifact>();
                      artifact->encryptedObjectName = protectedCiphertext
                        ? "local-protected-assembled-ciphertext"
                        : "local-immutable-assembled-artifact";
                      const auto digestKey = protectedCiphertext
                        ? built.metadata.find("encryptedArtifactDigest")
                        : built.metadata.find("assembledModelDigest");
                      if (digestKey == built.metadata.end() || digestKey->second.empty())
                        throw std::runtime_error("DI_PROVIDER_ARTIFACT_CACHE_DIGEST_MISSING");
                      artifact->ciphertextDigest = digestKey->second;
                      artifact->formatVersion = "ndnsf-di-native-assembled-artifact-v1";
                      artifact->canonicalMetadataJson =
                        std::string("{\"schema\":\"ndnsf-di-provider-artifact-v1\",") +
                        "\"modelManifestDigest\":\"" + projection.assemblyContract().modelManifestDigest +
                        "\",\"artifactProfileDigest\":\"" + projection.assemblyContract().artifactProfileDigest +
                        "\",\"graphDigest\":\"" + projection.assemblyContract().graphDigest +
                        "\",\"role\":\"" + projection.assemblyContract().selectedRole +
                        "\",\"recipeDigest\":\"" + projection.assemblyContract().recipeDigest +
                        "\",\"backendAbi\":\"" + projection.assemblyContract().backendAbi + "\"}";
                      artifact->ciphertextBytes = built.metadata.count("sourceEntryFiles") != 0
                        ? validateNativeAssembledArtifactFiles(built, jobOptions.cacheDir,
                            projection.assemblyContract().maxAssembledBytes, false,
                            [&jobControl] { jobControl.requireActive(); })
                        : static_cast<std::uint64_t>(artifactBytes);
                      auto runnerSpec = std::make_shared<const NativeModelRunnerSpec>(
                        std::move(built));
                      return ProviderArtifactCache::BuildResult{
                        std::move(artifact), std::move(runnerSpec), {}};
                    });
                  if (!lease.runnerSpec())
                    throw std::runtime_error("DI_PROVIDER_ARTIFACT_RUNNER_TEMPLATE_MISSING");
                  const bool templateHit = lease.cacheHit();
                  const bool assembledDiskHit = diskCacheHit->load(std::memory_order_relaxed);
                  logProviderPreparationProgress(
                    projection, "CACHE_ACQUIRE_DONE",
                    templateHit ? "template-hit" :
                      (assembledDiskHit ? "assembled-disk-hit" : "assembled-built"));
                  spec = *lease.runnerSpec();
                  validateNativeAutomaticCachedRunnerSource(
                    ctx, projection, spec, assemblyOptions);
                  // Protected ciphertext is bound to the current key
                  // reference, while the immutable template is bound to the
                  // model/role/recipe identity.  A new grant may therefore
                  // hit the in-memory template but must rebind its current
                  // ciphertext descriptor before materialization.
                  if (templateHit && protectedRuntime) {
                    if (reuseNativeProtectedCanonicalOnnxCacheDescriptor(
                          spec, projection, assemblyOptions)) {
                      logProviderPreparationProgress(
                        projection, "CACHE_CIPHERTEXT_DESCRIPTOR_HIT",
                        "current-grant-ciphertext");
                    }
                    else if (const auto rebound = tryLoadNativeCanonicalOnnxRoleFromCache(
                          ctx, projection, assemblyOptions)) {
                      spec = *rebound;
                      logProviderPreparationProgress(
                        projection, "CACHE_TEMPLATE_REBIND", "current-grant-ciphertext");
                    }
                    else {
                      artifactCache->invalidate(key, projection);
                      throw std::runtime_error(
                        "DI_PROVIDER_ARTIFACT_TEMPLATE_REBIND_MISSING");
                    }
                  }
                  const auto cachedPath = spec.metadata.find("assembledCachePath");
                  NativeProtectedPlaintextCache::Lease plaintextLease;
                  if (cachedPath != spec.metadata.end() && !cachedPath->second.empty()) {
                    spec.path = cachedPath->second;
                    if (!std::filesystem::is_regular_file(spec.path))
                      throw std::runtime_error("DI_PROVIDER_ARTIFACT_MATERIALIZATION_MISSING");
                    if (templateHit && spec.metadata.count("sourceEntryFiles") != 0)
                      validateNativeAssembledArtifactFiles(spec, assemblyOptions.cacheDir,
                        role.maxAssembledBytes, true, [&control] { control.requireActive(); });
                  }
                  else if (protectedRuntime) {
                    plaintextLease = materializeNativeCanonicalOnnxCacheHit(
                      spec, projection, assemblyOptions, control);
                  }
                  else {
                    throw std::runtime_error("DI_PROVIDER_ARTIFACT_RUNNER_PATH_MISSING");
                  }
                  struct RunnerPreparationLifetime
                  {
                    std::shared_ptr<ProviderArtifactLease> artifact;
                    NativeProtectedPlaintextCache::Lease plaintext;
                  };
                  auto lifetime = std::make_shared<RunnerPreparationLifetime>();
                  lifetime->artifact = std::make_shared<ProviderArtifactLease>(
                    std::move(lease));
                  lifetime->plaintext = std::move(plaintextLease);
                  spec.lifetime = std::move(lifetime);
                  return spec;
                }, strataCache ? selected : ggufDeployments, [&ctx] {
                  if (!ctx.hasCurrentWorkAuthority() ||
                      std::chrono::steady_clock::now() >= ctx.assignment().workDeadline ||
                      (ctx.isStreamed() && ctx.streamCancelled()))
                    throw std::runtime_error("DI_EXECUTION_CANCELLED_OR_EXPIRED");
                }, ggufChat, ggufChat && protectedRuntime ?
                              protectedRuntime->verifiedModelName() : std::string{},
                   ggufChat && protectedRuntime ? ctx.requesterName().toUri() : std::string{},
                   [&ctx, &projection] (const ndn::Name& name) {
                     return nativeFetchAndOpenStoredModelObjectCurrent(
                       ctx, *projection.storedModelObjectKeyLease, name,
                       ctx.assignment().workDeadline);
                   });
                const auto resident = residentSessionByRole.find(spec.role);
                const bool residentRequested =
                  resident != residentSessionByRole.end() && resident->second;
                if (residentRequested)
                  spec.metadata["residentSession"] = "true";
                // Reapply local experiment timing after loading the immutable role template.
                const auto delay = executionDelayByRole.find(spec.role);
                if (spec.kind == "onnx" && delay != executionDelayByRole.end())
                  spec.metadata["executionDelayMs"] = delay->second;
                {
                  std::ostringstream record;
                  record << "NDNSF_DI_RESIDENT_BIND role=" << spec.role
                         << " manifestResident="
                         << (residentRequested ? "true" : "false");
                  logRuntimeEvidence(record.str());
                }
                logProviderPreparationProgress(projection, "FACTORY_BIND_BEGIN",
                                               "runner-context");
                bindNativeRunnerPreparationContext(spec, projection,
                  {assemblyProviderIdentity, providerBootId, providerStartedAtMs, assemblyCacheDir});
                {
                  const auto boundResident = spec.metadata.find("residentSession");
                  const auto boundProfile = spec.metadata.find("providerProfilePrefix");
                  std::ostringstream record;
                  record << "NDNSF_DI_RESIDENT_AFTER_BIND role=" << spec.role
                         << " resident="
                         << (boundResident != spec.metadata.end() &&
                             (boundResident->second == "true" || boundResident->second == "1")
                               ? "true" : "false")
                         << " profile="
                         << (boundProfile != spec.metadata.end() ? "true" : "false");
                  logRuntimeEvidence(record.str());
                }
                {
                  const auto boundResident = spec.metadata.find("residentSession");
                  std::ostringstream record;
                  record << "NDNSF_DI_PROTECTED_RESIDENT_ADMISSION_CHECK role="
                         << spec.role
                         << " kind=" << spec.kind
                         << " mergeKind=" << projection.assemblyContract().mergeKind
                         << " resident="
                         << (boundResident != spec.metadata.end() &&
                             (boundResident->second == "true" ||
                              boundResident->second == "1") ? "true" : "false")
                         << " protectedRuntime="
                         << (protectedRuntime ? "true" : "false")
                         << " authority="
                         << (protectedResidentAuthority ? "true" : "false");
                  logRuntimeEvidence(record.str());
                }
                if (protectedRuntime && protectedResidentAuthority &&
                    projection.assemblyContract().mergeKind != "NATIVE_POSTPROCESS" &&
                    spec.kind == "onnx" &&
                    spec.metadata.count("residentSession") != 0 &&
                    spec.metadata.at("residentSession") == "true") {
                  const auto identity = protectedResidentIdentityFor(
                    projection, *protectedRuntime, providerBootId);
                  auto use = protectedResidentAuthority->acquire(
                    identity, *protectedRuntime,
                    static_cast<std::uint64_t>(std::max<long long>(0, epochMs())));
                  spec.metadata["protectedResidentIdentity"] = use.identity();
                  spec.protectedResidentUse =
                    std::make_shared<ProtectedResidentAuthority::Use>(
                      std::move(use));
                }
                auto residencyDeviceSet = projection.assemblyContract().deviceSet;
                std::sort(residencyDeviceSet.begin(), residencyDeviceSet.end());
                const auto residencyRole = projection.assemblyContract().role.empty()
                  ? projection.assemblyContract().selectedRole : projection.assemblyContract().role;
                NativeProviderResidencyIdentityV4 residencyIdentity{
                  projection.assemblyContract().artifactDigest,
                  projection.assemblyContract().modelManifestDigest,
                  projection.assemblyContract().graphDigest,
                  residencyRole,
                  projection.assemblyContract().rank,
                  projection.assemblyContract().backend,
                  projection.assemblyContract().protectionEpoch,
                  std::move(residencyDeviceSet)};
                spec.residencyIdentity = residencyIdentity.isValid()
                  ? std::optional<NativeProviderResidencyIdentityV4>(
                      std::move(residencyIdentity))
                  : std::nullopt;
                NativeProviderRunnerReuseCache::prepareRoleContractOutputs(spec);
                logProviderPreparationProgress(projection, "FACTORY_DONE", "runner-spec");
                return spec;
              };
            config.requireExecutionAttemptBinding =
              options.requireExecutionLease && !options.selectionProvisioned;
            // Execution leases bind the attempt and resources. They are not a
            // global ReadySet barrier: DATA_DRIVEN_V2 roles start after local
            // preparation and authenticated direct-predecessor data.
            config.requireExecutionActivation =
              plan.executionPolicy == "LEGACY_READY_SET_V1";
            config.allowLegacyPeerReadinessBarrier =
              plan.executionPolicy == "LEGACY_READY_SET_V1";
            config.workerCount = options.workers;
            config.conversationRetentionMs = static_cast<std::uint64_t>(options.conversationRetentionMs);
            config.kvStateStore = std::make_shared<KvStateStore>(
              64ULL * 1024ULL * 1024ULL, 128);
            config.kvStateStore->setProviderBootId(providerBootId);
            config.stageServiceTimeObserver = stageServiceTimeObserver;
            config.executionEvidenceObserver = executionEvidenceObserver;
            if (stateProbe && options.captureCompleteKvState && !options.captureLogitsOutput.empty()) {
              config.observeReduction = [stateProbe] (const RoleExecutionContext& context,
                                                       const TensorBundle& output) {
                stateProbe->recordReduction(context, output);
              };
              if (options.captureGgufBlocks) {
                const auto limit = options.captureMaxRequestBytes ? options.captureMaxRequestBytes
                  : MAX_COMPLETE_KV_CAPTURE_REQUEST_BYTES;
                config.ggufBlockCaptureBytes = std::min<std::uint64_t>(limit, 256ULL << 20);
              }
              config.ggufCommittedEpochObserver = [stateProbe] (
                const RoleSpec& role, const ProviderRoleResult& result,
                std::optional<std::int64_t> token) {
                try {
                  stateProbe->recordGgufEpoch(role, result, token);
                }
                catch (const std::exception& error) {
                  std::cerr << "NDNSF_DI_GGUF_CAPTURE_FAILED " << error.what() << '\n';
                }
              };
            }
            if (statisticsOutput) {
              config.requestStatisticsObserver = std::make_shared<
                std::function<void(const NativeRequestStatistics&)>>(
                  [statisticsOutput] (const NativeRequestStatistics& statistics) {
                    try {
                      statisticsOutput->write(nativeRequestStatisticsToJson(statistics));
                    }
                    catch (...) {
                      std::cerr << "NATIVE_STATISTICS_WRITE_FAILED\n";
                      throw;
                    }
                  });
            }
            installNativeProviderGroupCoordinatorFactory(
              config, options.providerName, tensorRecipientName,
              &keyChain, provider->getSigningCertificateName().toUri());
            // spec182 CD-014: the host injects its shared lease table; the
            // executable only declares that the service wants one.
            if (options.requireExecutionLease) {
              config.executionLeaseTargetService = options.serviceName;
            }
            config.executionLeaseHardDeadlineMs = static_cast<uint64_t>(
              std::max(1000, options.admissionLeaseTtlMs));

            // serve assembles the runtime -- invoking nativeService.runtimeObserver
            // for the capacity/evidence/telemetry wiring -- and installs the
            // scoped collaboration registration on this thread, before the
            // event loop starts, so the Core scoped-registration thread
            // constraint holds and the main thread owns the registration.
            *registrationOut = providerHost->serve(nativeService, config);
            // Configure the registered service before releasing the Face loop.
            // A policy-only Core entry would prevent scoped registration.
            if (options.enableAdmissionLease) {
              provider->setGenericAdmissionLeaseRequired(
                ndn::Name(options.serviceName), true);
              std::ostringstream record;
              record << "NDNSF_DI_NATIVE_PROVIDER_ADMISSION_LEASE_REQUIRED"
                     << " service=" << options.serviceName
                     << " ttlMs=" << options.admissionLeaseTtlMs;
              logRuntimeEvidence(record.str());
            }
            signalServeCompleted();
            {
              std::ostringstream record;
              record << "NDNSF_DI_EXECUTION_LEASE_SERVICE_READY"
                       << " provider=" << options.providerName
                       << " service=" << options.serviceName;
              logRuntimeEvidence(record.str());
            }
            const auto permissionDeadline =
              std::chrono::steady_clock::now() +
              std::chrono::milliseconds(options.permissionWaitMs);
            while (!servicePrerequisitesReady->load(std::memory_order_acquire)) {
              if (runLimitReached->load(std::memory_order_acquire)) {
                {
                  std::ostringstream record;
                  record << "NDNSF_DI_NATIVE_PROVIDER_PERMISSION_WAIT_CANCELLED"
                           << " reason=runtime-stopping";
                  logRuntimeEvidence(record.str());
                }
                signalProvisioningDone();
                return;
              }
              if (std::chrono::steady_clock::now() >= permissionDeadline) {
                throw std::runtime_error(
                  "provider permission or request decryption not ready for " + options.serviceName);
              }
              std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            {
              std::ostringstream record;
              record << "NDNSF_DI_NATIVE_PROVIDER_PERMISSION_READY"
                       << " provider=" << options.providerName
                       << " service=" << options.serviceName
                       << " policyEpoch=" << provider->getCurrentPolicyEpoch();
              logRuntimeEvidence(record.str());
            }
            provider->updateNdnsdMeta("providerBootId", providerBootId);
            {
              std::ostringstream record;
              record << "NDNSF_DI_PROVIDER_BOOT_READY"
                       << " provider=" << options.providerName
                       << " providerBootId=" << providerBootId
                       << " attemptAuthority=fresh"
                       << " kvState=fresh";
              logRuntimeEvidence(record.str());
            }
            provisioningState->markReady(
              "native runtime ready; role assembly deferred until Selection");
            provider->updateNdnsdMeta("runtimeStatus", "ready");
            // Include the two existing five-second cache drains after host drain.
            ndnsf::di::detail::emitDeploymentReadiness(options.providerName, providerBootId,
              static_cast<std::uint64_t>(withdrawalDrainTimeout.count()) + 10000);
            {
              std::ostringstream record;
              record << "NDNSF_DI_NATIVE_PROVIDER_PROVISION_READY"
                       << " activeRoles=" << allowedRoles.size()
                       << " workers=" << options.workers;
              logRuntimeEvidence(record.str());
            }
            {
              std::ostringstream record;
              record << "NDNSF_DI_NATIVE_PROVIDER_READY"
                       << " provider=" << options.providerName
                       << " activeRoles=" << allowedRoles.size();
              logRuntimeEvidence(record.str());
            }
            signalProvisioningDone();
          }
          catch (const std::exception& exc) {
            provisioningState->markFailed(exc.what());
            provisionFailed->store(true, std::memory_order_release);
            {
              std::ostringstream record;
              record << "NDNSF_DI_NATIVE_PROVIDER_PROVISION_FAILED"
                       << " error=\"" << exc.what() << "\"";
              logRuntimeError(record.str());
            }
            // A producer Face may keep its io_context alive indefinitely. Stop
            // it directly so processEvents() returns even when another
            // ServiceProvider scheduler has outstanding retry work. The main
            // thread performs scheduler cancellation after the event loop has
            // stopped, where the scheduler is no longer accessed concurrently.
            face.getIoContext().stop();
            // The main thread waits for serve below even when assembly
            // failed; otherwise it would never enter the event loop.
            signalServeCompleted();
            signalProvisioningDone();
          }
        };

      auto shutdownResidentState = [&] (const auto& awaitDrain) {
        nativeRegistration.close();
        providerHost->stop();
        const bool hostDrained = awaitDrain(withdrawalDrainTimeout, [&] {
          return providerHost->drain(std::chrono::milliseconds::zero());
        });
        if (!hostDrained) {
          logRuntimeError("NDNSF_DI_KV_HOST_DRAIN_DEADLINE_EXCEEDED");
          // Live callbacks still borrow Face/KeyChain. Do not destroy them or
          // report a graceful departure when the process cannot drain.
          std::cerr << "NDNSF_DI_KV_HOST_DRAIN_DEADLINE_EXCEEDED" << std::endl;
          std::_Exit(2);
        }
        // Release runtime-owning observations before draining runner leases.
        telemetryCollector->stop();
        {
          std::lock_guard<std::mutex> lock(*capacitySnapshotMutex);
          *capacitySnapshot = {};
        }
        nativeRegistration = {};
        providerHost.reset();
        protectedResidentAuthority->retireAll();
        if (runnerReuseCache) runnerReuseCache->clear();
        if (sessionCache) sessionCache->close();
        const bool sessionsDrained = !sessionCache ||
          awaitDrain(std::chrono::milliseconds(5000), [&] {
            return sessionCache->drain(std::chrono::milliseconds::zero());
          });
        const bool residentsDrained = awaitDrain(std::chrono::milliseconds(5000), [&] {
          return protectedResidentAuthority->drain(std::chrono::milliseconds::zero());
        });
        protectedPlaintextCache->stop();
        std::ostringstream record;
        record << "NDNSF_DI_PROTECTED_RESIDENT_SHUTDOWN"
               << " sessionsDrained=" << (sessionsDrained ? "true" : "false")
               << " residentsDrained=" << (residentsDrained ? "true" : "false");
        logRuntimeEvidence(record.str());
        return hostDrained && sessionsDrained && residentsDrained;
      };

      provider->setAuthorityWithdrawnHook([&] (const std::vector<std::string>& lost) {
        // Only the service this process advertises matters here; other services in the record belong to other
        // roles and losing them must not stop this one.
        // The record carries canonical URIs whose components keep their type; the advertised service is plain.
        const auto plain = [] (std::string text) {
          std::string out;
          std::size_t index = 0;
          while (index < text.size()) {
            if (text[index] != '/') {
              out += text[index++];
              continue;
            }
            out += '/';
            ++index;
            const auto equals = text.find('=', index);
            const auto slash = text.find('/', index);
            if (equals != std::string::npos && (slash == std::string::npos || equals < slash) &&
                equals > index &&
                std::all_of(text.begin() + static_cast<std::ptrdiff_t>(index),
                            text.begin() + static_cast<std::ptrdiff_t>(equals),
                            [] (char c) { return c >= '0' && c <= '9'; })) {
              index = equals + 1;
            }
          }
          return out;
        };
        const auto mine = std::any_of(lost.begin(), lost.end(),
          [&] (const std::string& name) { return plain(name) == plain(options.serviceName); });
        if (!mine)
          return;
        std::ostringstream record;
        record << "NDNSF_DI_NATIVE_PROVIDER_AUTHORITY_WITHDRAWN provider=" << options.providerName
               << " service=" << options.serviceName;
        logRuntimeEvidence(record.str());
        // Deliberately no process exit: the Provider already refuses requests it may no longer serve (the
        // permission gate rejects each one), and tearing the deployment down would make the withdrawal
        // unobservable to everything else in the run - including the reads that must still succeed.
      });
      provider->fetchPermissionsFromController(controllerIdentity);
      if (repoUser) {
        repoUser->fetchPermissionsFromController(controllerIdentity);
        repoUser->init();
      }
      {
        std::ostringstream record;
        record << "NDNSF_DI_NATIVE_PROVIDER_PERMISSION_FETCH_ISSUED controller="
                 << controllerIdentity;
        logRuntimeEvidence(record.str());
      }
      provider->init();
      std::shared_ptr<ndnsf::di::NativeRepoPathProbe> repoProbe;
      if (!options.repoProbeProvider.empty() && options.experimentRepoProbe != "request-only") {
        const auto service = ndn::Name(options.repoServiceName).append("PROBE");
        repoProbe = ndnsf::di::startNativeRepoPathProbe(
          face, provider, repoUser, ndn::Name(options.repoProbeProvider), service,
          options.experimentRepoProbe != "startup");
      }
      logRuntimeEvidence("NDNSF_DI_NATIVE_PROVIDER_INIT_DONE");
      provider->setNdnsdMeta({{"runtimeStatus", "installing"}});
      provider->startNdnsdPeriodicPublish(10);
      // Keep the installation task joinable.  It captures the Face and
      // KeyChain by reference while waiting for permission, so detaching it
      // would let the main stack unwind before the callback has drained.
      std::thread installThread(std::move(installTask));
      auto shutdownWithLiveFace = [&] {
        bool faceOk = true;
        const auto pump = [&](int milliseconds) {
          try { face.processEvents(ndn::time::milliseconds(milliseconds)); }
          catch (const std::exception& error) {
            faceOk = false;
            logRuntimeError(std::string("NDNSF_DI_SHUTDOWN_FACE_ERROR reason=") + error.what());
          }
        };
        const auto awaitDrain = [&](std::chrono::milliseconds timeout, const auto& drained) {
          const auto deadline = std::chrono::steady_clock::now() + timeout;
          while (!drained()) {
            const auto remaining = deadline - std::chrono::steady_clock::now();
            if (remaining <= std::chrono::steady_clock::duration::zero()) return false;
            const auto slice = std::min(std::chrono::milliseconds(100),
                                        std::chrono::ceil<std::chrono::milliseconds>(remaining));
            pump(static_cast<int>(slice.count()));
          }
          return true;
        };
        provider->stopNdnsdPeriodicPublish();
        repoProbe.reset();
        networkProbeRegistration.close();
        while (!provisioningDone->load(std::memory_order_acquire))
          pump(100);
        if (installThread.joinable()) installThread.join();
        // Keep processing Face callbacks while handlers and their leases drain.
        const bool ok = shutdownResidentState(awaitDrain);
        pump(1);
        face.shutdown();
        return ok && faceOk;
      };

      // InstallTask runs serve() off the main thread; wait for the host
      // registration to land (or the assembly failure to be reported) before
      // processing events, so serve never races the Core Face dispatch.
      {
        std::unique_lock<std::mutex> lock(*serveCompletedMutex);
        serveCompletedCv->wait(lock,
                               [&serveCompleted] { return serveCompleted->load(); });
      }
      if (provisionFailed->load(std::memory_order_acquire)) {
        (void)shutdownWithLiveFace();
        return 2;
      }
      {
        std::ostringstream record;
        record << "NDNSF_DI_NATIVE_PROVIDER_SERVE_READY service="
                 << options.serviceName
                 << " identity=" << options.providerName
                 << " roles=" << joinRoles(allowedRoles)
                 << " workers=" << options.workers
                 << " handlerThreads=" << options.handlerThreads
                 << " ackThreads=" << options.ackThreads
                 << " runtimeStatus=installing";
        logRuntimeEvidence(record.str());
      }
      const auto serveStartedAt = std::chrono::steady_clock::now();
      const ndn::Name executionLeaseService(EXECUTION_LEASE_SERVICE_NAME);
      if (statisticsOutput) {
        try {
          statisticsOutput->write(NativeJson{
            {"schema", "ndnsf-di-native-request-statistics-v1"}, {"type", "serve-ready"},
            {"provider", options.providerName}, {"providerBootId", providerBootId}}.dump());
        }
        catch (...) {
          std::cerr << "NATIVE_STATISTICS_WRITE_FAILED\n";
        }
      }
      std::optional<NativeWithdrawalHandle> withdrawal;
      bool withdrawalReported = false;
      bool withdrawalFailed = false;
      bool forcedUnsavedExit = false;
      const auto reportWithdrawal = [&] {
        if (!withdrawal || withdrawalReported)
          return;
        const auto status = withdrawal->status();
        if (status != NativeWithdrawalStatusV1::Closed &&
            status != NativeWithdrawalStatusV1::Aborted &&
            status != NativeWithdrawalStatusV1::Failed &&
            status != NativeWithdrawalStatusV1::ForcedUnsaved)
          return;
        const auto result = withdrawal->result(std::chrono::seconds(1));
        withdrawalReported = true;
        withdrawalFailed = !result.closed;
        forcedUnsavedExit = result.forced;
        std::ostringstream record;
        record << "NDNSF_DI_KV_WITHDRAWAL_RESULT operation=" << result.withdrawalId
               << " scope=" << (withdrawProviderScope ? "provider" : "service")
               << " closed=" << result.closed << " forced=" << result.forced
               << " reason=" << result.reason;
        logRuntimeEvidence(record.str());
      };
      while (!provisionFailed->load(std::memory_order_acquire) &&
             g_shutdownRequested == 0) {
        if (g_withdrawRequested && provisioningDone->load(std::memory_order_acquire)) {
          g_withdrawRequested = 0;
          if (!kvHandoff) {
            logRuntimeError("NDNSF_DI_KV_WITHDRAWAL_DISABLED");
          }
          else if (!withdrawal || withdrawalFailed) {
            auto requested = withdrawalOptions;
            const auto now = std::chrono::steady_clock::now();
            requested.deadline = now + withdrawalSaveTimeout;
            requested.drainDeadline = now + withdrawalDrainTimeout;
            try {
              withdrawal = withdrawProviderScope ? providerHost->withdraw(requested)
                                                  : nativeRegistration.withdraw(requested);
              withdrawalReported = false;
              withdrawalFailed = false;
              logRuntimeEvidence("NDNSF_DI_KV_WITHDRAWAL_STARTED operation=" + withdrawal->operationId());
            }
            catch (const std::exception& error) {
              withdrawalFailed = true;
              logRuntimeError(std::string("NDNSF_DI_KV_WITHDRAWAL_REJECTED reason=") + error.what());
            }
          }
          else {
            logRuntimeEvidence("NDNSF_DI_KV_WITHDRAWAL_JOINED operation=" + withdrawal->operationId());
          }
        }
        reportWithdrawal();
        if (withdrawalReported && !withdrawalFailed && withdrawProviderScope)
          break;
        if (options.runForMs &&
            std::chrono::steady_clock::now() >=
              serveStartedAt + std::chrono::milliseconds(*options.runForMs)) {
          {
            std::ostringstream record;
            record << "NDNSF_DI_NATIVE_PROVIDER_RUN_LIMIT_REACHED"
                     << " runForMs=" << *options.runForMs;
            logRuntimeEvidence(record.str());
          }
          runLimitReached->store(true, std::memory_order_release);
          break;
        }
        try {
          // Keep the event loop responsive to an asynchronous provisioning
          // failure. An unbounded processEvents() would leave a failed Provider
          // looking alive until another network event arrived.
          face.processEvents(ndn::time::milliseconds(100));
          // NAC readiness reads Face-owned state; publish only the result to the installer.
          if (!servicePrerequisitesReady->load(std::memory_order_relaxed) &&
              provider->hasProviderPermissionForService(ndn::Name(options.serviceName)) &&
              (!options.selectionProvisioned ||
               provider->hasProviderPermissionForService(executionLeaseService)) &&
              provider->isRequestDecryptionReady()) {
            servicePrerequisitesReady->store(true, std::memory_order_release);
          }
        }
        catch (const std::exception& exc) {
          {
            std::ostringstream record;
            record << "NDNSF_DI_NATIVE_PROVIDER_EVENT_LOOP_EXCEPTION"
                     << " provider=" << options.providerName
                     << " service=" << options.serviceName
                     << " error=\"" << exc.what() << "\"";
            logRuntimeError(record.str());
          }
        }
      }
      if (g_shutdownRequested != 0) {
        logRuntimeEvidence("NDNSF_DI_NATIVE_PROVIDER_SHUTDOWN_REQUESTED");
      }
      runLimitReached->store(true, std::memory_order_release);
      const bool residentCleanupOk = shutdownWithLiveFace();
      reportWithdrawal();
      if (!provisionFailed->load(std::memory_order_acquire) && residentCleanupOk &&
          withdrawProviderScope && withdrawal && withdrawalReported &&
          !withdrawalFailed && !forcedUnsavedExit) {
        ndnsf::di::detail::emitDeploymentWithdrawal(options.providerName, providerBootId,
          withdrawal->operationId());
      }
      return provisionFailed->load(std::memory_order_acquire) || !residentCleanupOk || forcedUnsavedExit
        ? 2 : 0;
    }

    specs = withExecutionEvidenceContext(
      materializeManifestSpecs(options, specs), options, providerBootId, providerStartedAtMs);
    auto runners = orderedSpecs(plan, specs, allowedRoles);
    {
      std::ostringstream record;
      record << "NDNSF_DI_NATIVE_PROVIDER_PLAN_READY roles="
               << plan.roles.size()
               << " artifacts=" << specs.size()
               << " activeRoles=" << allowedRoles.size()
               << " runners=" << runners.size();
      logRuntimeEvidence(record.str());
    }
    auto io = std::make_shared<PlaceholderDependencyIo>();
    NativeProviderSession session(plan,
                                  defaultAssignment(plan, options.providerName, allowedRoles),
                                  io,
                                  factory,
                                  options.workers);

    std::size_t registered = 0;
    std::vector<ExecutionEvidence> checkEvidence;
    for (const auto& spec : runners) {
      auto observedRunner = factory->create(spec);
      if (!observedRunner->executionEvidence()) {
        throw std::runtime_error("check-only runner emitted no execution evidence: " + spec.role);
      }
      checkEvidence.push_back(*observedRunner->executionEvidence());
      session.registerRunner(spec);
      ++registered;
    }
    const auto aggregateEvidence = aggregateExecutionEvidence(checkEvidence);
    {
      std::ostringstream record;
      record << "NDNSF_DI_EXECUTION_EVIDENCE "
               << executionEvidenceToJson(aggregateEvidence);
      logRuntimeEvidence(record.str());
    }

    {
      std::ostringstream record;
      record << "NDNSF_DI_NATIVE_PROVIDER_CHECK_OK service="
               << options.serviceName
               << " roles=" << plan.roles.size()
               << " artifacts=" << specs.size()
               << " registered=" << registered
               << " workers=" << options.workers;
      logRuntimeEvidence(record.str());
    }
    return 0;
  }
  catch (const std::exception& exc) {
    printUsage(argv[0]);
    std::cerr << "error: " << exc.what() << "\n";
    return 2;
  }
}
