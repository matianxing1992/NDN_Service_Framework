#ifndef NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_RUNTIME_FIXTURE_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_RUNTIME_FIXTURE_HPP

// Shared native fixture for the Spec 294 training units.  It writes real ONNX
// training/prediction graphs from inline protos, builds the maintained requester
// configuration and a trusted in-process source/publication owner, so
// User::prepareTraining and the local training executor run through production
// code paths without NFD/Repo.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/Runtime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/api.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalArtifactPublisher.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/OnnxRuntimeModelRunner.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"
#include "tests/fixtures/spec294/training-models.hpp"

#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/util/io.hpp>

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <unistd.h>

namespace ndnsf::di::training_fixture {

/** Scoped process environment overrides used by the Runtime identity fixtures. */
class ScopedEnv
{
public:
  ScopedEnv(const char* name, const char* value)
    : m_name(name)
  {
    if (const char* previous = std::getenv(name); previous != nullptr)
      m_previous = previous;
    if (value == nullptr)
      ::unsetenv(name);
    else
      ::setenv(name, value, 1);
  }

  ~ScopedEnv()
  {
    if (m_previous)
      ::setenv(m_name.c_str(), m_previous->c_str(), 1);
    else
      ::unsetenv(m_name.c_str());
  }

private:
  std::string m_name;
  std::optional<std::string> m_previous;
};

inline void
writeEd25519KeyPair(const std::filesystem::path& privatePath,
                    const std::filesystem::path& publicPath)
{
  std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
    EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr), EVP_PKEY_CTX_free);
  if (!context || EVP_PKEY_keygen_init(context.get()) != 1)
    throw std::runtime_error("failed to initialize Ed25519 key generation");
  EVP_PKEY* raw = nullptr;
  if (EVP_PKEY_keygen(context.get(), &raw) != 1 || raw == nullptr)
    throw std::runtime_error("failed to generate Ed25519 key");
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(raw, EVP_PKEY_free);
  std::unique_ptr<BIO, decltype(&BIO_free)> privateBio(
    BIO_new_file(privatePath.c_str(), "wb"), BIO_free);
  std::unique_ptr<BIO, decltype(&BIO_free)> publicBio(
    BIO_new_file(publicPath.c_str(), "wb"), BIO_free);
  if (!privateBio || !publicBio ||
      PEM_write_bio_PrivateKey(privateBio.get(), key.get(), nullptr, nullptr, 0,
                               nullptr, nullptr) != 1 ||
      PEM_write_bio_PUBKEY(publicBio.get(), key.get()) != 1)
    throw std::runtime_error("failed to write Ed25519 key pair");
}

inline std::string
ed25519PublicKeyDigest(const std::filesystem::path& publicPath)
{
  std::ifstream input(publicPath, std::ios::binary);
  const std::string pem((std::istreambuf_iterator<char>(input)),
                        std::istreambuf_iterator<char>());
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(
    BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
    bio ? PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr) : nullptr,
    EVP_PKEY_free);
  if (!key)
    throw std::runtime_error("failed to read generated public key");
  std::string raw(32, '\0');
  std::size_t size = raw.size();
  if (EVP_PKEY_get_raw_public_key(key.get(), reinterpret_cast<unsigned char*>(raw.data()),
                                  &size) != 1 || size != raw.size())
    throw std::runtime_error("failed to extract generated public key");
  return nativePlanningDigest(raw);
}

/** In-process source and publication owner with the production callback shape. */
class FixtureSourceProvider final : public RepositorySourceProvider,
                                    public RepositoryArtifactPublisher
{
public:
  std::map<std::string, std::vector<std::uint8_t>> bytes;
  mutable std::atomic<unsigned> loads{0};
  mutable std::atomic<unsigned> publishes{0};
  mutable std::atomic<unsigned> rollbacks{0};
  /** When non-empty, the next publish throws this message. */
  mutable std::string failPublishWith;
  /** When set, the published frozen-base initializer byte is altered so the
   * publication no longer matches the prepared graph. */
  mutable bool corruptPublishedInitializer = false;

  NativeCanonicalSource
  load(const RepositorySourceRequest& request, const Fallback&) const override
  {
    ++loads;
    const auto found = bytes.find(request.modelKey);
    if (found == bytes.end())
      throw std::runtime_error("fixture has no source for model key: " + request.modelKey);
    NativeCanonicalSource source;
    source.modelBytes = found->second;
    return source;
  }

  NativePreparedCanonicalPublication
  publish(const std::string&, const std::string&, const NativeInspectedModel&,
          const NativeCanonicalSource&, const NativeCanonicalPublicationOptions&,
          const NativeRequestControl&) const override
  {
    ++publishes;
    if (!failPublishWith.empty())
      throw std::runtime_error(failPublishWith);
    NativePreparedCanonicalPublication publication;
    publication.sourceDataName =
      ndn::Name("/fixture/source").toUri(ndn::name::UriFormat::CANONICAL);
    publication.rootDataName =
      ndn::Name("/fixture/root").toUri(ndn::name::UriFormat::CANONICAL);
    publication.canonicalManifestJson = "{}";
    publication.manifestDigest = nativePlanningDigest("{}");
    (void)corruptPublishedInitializer;
    return publication;
  }

  void
  rollback(const NativePreparedCanonicalPublication&) const noexcept override
  {
    ++rollbacks;
  }
};

/** Identity and directory owner shared by the training fixture cases. */
class FixtureDirectory
{
public:
  FixtureDirectory()
    : m_root(std::filesystem::temp_directory_path() /
             ("di-training-" + std::to_string(::getpid()) + "-" +
              std::to_string(++s_sequence)))
  {
    std::filesystem::create_directories(m_root);
    ndn::KeyChain keys("pib-memory:", "tpm-memory:");
    const auto controller =
      keys.createIdentity(ndn::Name("/aa")).getDefaultKey().getDefaultCertificate();
    const auto controllerPath = (m_root / "controller.cert").string();
    ndn::io::save(controller, controllerPath);
    m_controllerEnvironment = std::make_unique<ScopedEnv>(
      "NDNSF_CONTROLLER_CERT_FILE", controllerPath.c_str());
    std::ofstream(m_root / "trust.conf")
      << "; Spec 294 training test trust schema\n"
         "rule\n{\n  id \"Training Test Rule\"\n  for data\n  checker\n  {\n"
         "    type hierarchical\n    sig-type rsa-sha256\n  }\n}\n"
         "trust-anchor\n{\n  type file\n  file-name \"" << controllerPath << "\"\n}\n";
    writeEd25519KeyPair(m_root / "requester.pem", m_root / "requester-public.pem");
    writeEd25519KeyPair(m_root / "authority.pem", m_root / "authority-public.pem");
    writeEd25519KeyPair(m_root / "offer.pem", m_root / "offer-public.pem");
    m_offerKeyId = ed25519PublicKeyDigest(m_root / "offer-public.pem");
  }

  ~FixtureDirectory()
  {
    m_controllerEnvironment.reset();
    std::error_code error;
    std::filesystem::remove_all(m_root, error);
  }

  const std::filesystem::path& root() const noexcept { return m_root; }
  const std::string& offerKeyId() const noexcept { return m_offerKeyId; }

private:
  inline static std::atomic<unsigned> s_sequence{0};
  std::filesystem::path m_root;
  std::unique_ptr<ScopedEnv> m_controllerEnvironment;
  std::string m_offerKeyId;
};

/** Build the maintained requester JSON for one registered catalog. */
inline NativeJson
makeRequesterConfig(const NativeJson& catalog, const std::string& offerKeyId)
{
  const auto d = "sha256:" + std::string(64, 'a');
  NativeJson root = NativeJson::object();
  root["schema"] = "ndnsf-di-native-requester-v1";
  root["core"] = NativeJson{{"requester_identity", "/user"}, {"authority_identity", "/aa"},
    {"group", "/group"}, {"trust_schema_file", "trust.conf"}};
  root["catalog"] = catalog;
  NativeJson entry = NativeJson::object();
  entry["provider"] = "/provider"; entry["service"] = "/Inference";
  entry["keyLocatorPrefix"] = "/provider/KEY/offer"; entry["signerKeyId"] = offerKeyId;
  entry["certificateName"] = "/provider/KEY/offer/ID-CERT";
  NativeJson policy = NativeJson::object();
  policy["schema"] = "spec180-provider-offer-trust-v1";
  policy["candidateId"] = "candidate"; policy["candidateDigest"] = d;
  policy["trustSchema"] = "/group/trust"; policy["entries"] = NativeJson::array({entry});
  NativeJson keys = NativeJson::object(); keys[offerKeyId] = "offer-public.pem";
  NativeJson admission = NativeJson::object();
  admission["policy"] = policy; admission["public_key_files"] = keys;
  admission["candidate_digest"] = d;
  root["offer_admission"] = admission;
  root["grant"] = NativeJson{{"authority_identity", "/aa"}, {"authority_service", "/grant"},
    {"authority_public_key_file", "authority-public.pem"},
    {"requester_private_key_file", "requester.pem"}, {"protection_epoch", "epoch-1"}};
  root["limits"] = NativeJson{{"bootstrap_ms", 1000}, {"max_source_bytes", 1 << 20},
    {"max_assembled_bytes", 1 << 20}};
  root["request"] = NativeJson{{"service", "/Inference"}, {"task", "task"},
    {"adapter_composition_digest", d}, {"task_descriptor_digest", d},
    {"input_layout_digest", d}, {"security_policy_digest", d}, {"max_candidates", 1},
    {"max_policy_ms", 100}, {"generation_mode", "TOKEN_DIAGNOSTIC"},
    {"timeout_ms", 30000}, {"ack_timeout_ms", 5000}};
  return root;
}

/** Write an inline ONNX proto and return the matching FULL catalog JSON. */
inline NativeJson
makeSourceCatalog(const std::filesystem::path& directory, const std::string& key,
                  const onnx::ModelProto& model, const std::string& prefix,
                  const std::vector<std::pair<std::string, std::string>>& catalogOverrides = {})
{
  std::string wire;
  if (!model.SerializeToString(&wire))
    throw std::runtime_error("failed to serialize training fixture model");
  std::ofstream(directory / (key + ".onnx"), std::ios::binary)
    .write(wire.data(), static_cast<std::streamsize>(wire.size()));
  NativeCanonicalSource source;
  source.modelBytes.assign(wire.begin(), wire.end());
  const NativeAssemblyControl control{std::chrono::steady_clock::now() +
                                        std::chrono::seconds(30),
    [] {}, 1U << 20, 1U << 20};
  auto descriptor = ndnsf::di::fixture::completeModel({
    key, nativePlanningDigest(key + "-content"), nativePlanningDigest(key + "-semantics"),
    "sha256:" + std::string(64, '0'), "onnx", "float32", "TrainingFixture", "1"});
  const auto planning = inspectNativeOnnxSourceGraph(source, descriptor, control);
  descriptor.graphDigest = planning.graph.graphDigest;
  const auto identity = canonicalOnnxSourceIdentity(source, control);
  NativeJson catalog{
    {"schema", "ndnsf-di-native-request-catalog-v1"},
    {"model", nativeParseJson(descriptor.canonicalJson())},
    {"source", {{"file", key + ".onnx"}, {"data_name", prefix + "/source"},
      {"digest", nativePlanningDigest(source.modelBytes.data(), source.modelBytes.size())},
      {"model_manifest_digest", nativePlanningDigest(key + "-manifest")},
      {"canonical_graph_digest", identity.graphDigest}}},
    {"recipe", {{"artifact_profile_digest", nativePlanningDigest(key + "-profile")},
      {"assembler_descriptor_digest", nativePlanningDigest(key + "-assembler")},
      {"backend_abi", "fixture-abi"}, {"precision", "float32"}, {"quantization", "none"},
      {"layout", "native"}, {"padding", "none"}, {"protection_epoch", "epoch-1"},
      {"max_source_bytes", 1U << 20}, {"max_assembled_bytes", 1U << 20},
      {"max_nodes", 64}}},
    {"publication", {{"artifact_root", prefix + "/artifacts"}}},
    {"input_format", "OPAQUE"}, {"max_payload_bytes", 4096},
    {"splitter", {{"kind", "ONNX_SOURCE"}, {"selection_mode", "full"},
      {"roles", {"FullModel"}}, {"input_ingress_role", "FullModel"},
      {"result_egress_role", "FullModel"}, {"postprocessing", NativeJson::object()}}}};
  for (const auto& [path, value] : catalogOverrides) {
    // Dotted path override used only for negative route/shape cases.
    auto* target = &catalog;
    std::size_t start = 0;
    for (;;) {
      const auto dot = path.find('.', start);
      const auto part = path.substr(start, dot == std::string::npos ? std::string::npos :
                                                      dot - start);
      if (dot == std::string::npos) {
        (*target)[part] = nativeParseJson(value);
        break;
      }
      target = &(*target)[part];
      start = dot + 1;
    }
  }
  return catalog;
}

/** One prepared training runtime with its source owner and model registrations. */
struct PreparedTrainingFixture
{
  std::shared_ptr<FixtureSourceProvider> provider;
  std::shared_ptr<Runtime> runtime;
};

/**
 * Open a Runtime whose primary model is the prediction catalog and which also
 * registers the training catalog under `train` and the prediction under
 * `predict`.
 */
inline PreparedTrainingFixture
openTrainingRuntime(const FixtureDirectory& directory, const std::string& stem,
                    const onnx::ModelProto& trainingModel,
                    const onnx::ModelProto& predictionModel,
                    const std::vector<std::pair<std::string, std::string>>& trainingOverrides = {},
                    const std::vector<std::pair<std::string, std::string>>& predictionOverrides = {})
{
  const auto trainingCatalog = makeSourceCatalog(
    directory.root(), stem + "-train", trainingModel,
    "/fixture/" + stem + "/train", trainingOverrides);
  const auto predictionCatalog = makeSourceCatalog(
    directory.root(), stem + "-predict", predictionModel,
    "/fixture/" + stem + "/predict", predictionOverrides);
  std::ofstream(directory.root() / (stem + "-train.json"))
    << nativeCanonicalJson(makeRequesterConfig(trainingCatalog, directory.offerKeyId()));
  std::ofstream(directory.root() / (stem + "-predict.json"))
    << nativeCanonicalJson(makeRequesterConfig(predictionCatalog, directory.offerKeyId()));
  std::ofstream(directory.root() / (stem + "-main.json"))
    << nativeCanonicalJson(makeRequesterConfig(predictionCatalog, directory.offerKeyId()));

  auto provider = std::make_shared<FixtureSourceProvider>();
  for (const auto& [key, model] : std::vector<std::pair<std::string, onnx::ModelProto>>{
         {"train", trainingModel}, {"predict", predictionModel}}) {
    std::string wire;
    if (!model.SerializeToString(&wire))
      throw std::runtime_error("failed to serialize training fixture model");
    provider->bytes[key] = std::vector<std::uint8_t>(wire.begin(), wire.end());
  }
  RuntimeConfig config;
  config.nativeConfigPath = (directory.root() / (stem + "-main.json")).string();
  config.repositorySourceProvider = provider;
  config.repositoryArtifactPublisher = provider;
  config.models.push_back({"train", stem + "-train.json"});
  config.models.push_back({"predict", stem + "-predict.json"});
  config.maxPreparedBytes = 8U * 1024U * 1024U;
  config.preparationJobTimeout = std::chrono::seconds(10);
  return {provider, Runtime::open(std::move(config))};
}

/** Create a real CPU ONNX Runtime runner for a fixture graph on disk. */
inline std::shared_ptr<NativeModelRunner>
createOnnxRunner(const std::filesystem::path& modelPath,
                 const std::vector<std::string>& inputs,
                 const std::vector<std::string>& outputs,
                 const std::string& bundleScope)
{
  auto join = [] (const std::vector<std::string>& names) {
    std::string result;
    for (std::size_t index = 0; index < names.size(); ++index)
      result += (index == 0 ? "" : ",") + names[index];
    return result;
  };
  RegistryNativeModelRunnerFactory factory;
  registerOnnxRuntimeBackend(factory);
  return factory.create(NativeModelRunnerSpec{
    "/TrainingFixtureRole", "onnx-model", "onnxruntime", modelPath.string(),
    {{"inputNames", join(inputs)}, {"outputNames", join(outputs)},
     {"forceOutputBundle", "true"}, {"outputBundleScope", bundleScope}}});
}


/** Build a program bound to the standard `train`/`predict` registrations. */
inline TrainingProgram
makeTrainingProgram(TrainingLayout layout, std::vector<std::vector<float>> initialValues,
                    const std::string& frozenBaseDigest = {})
{
  return TrainingProgram("train", "predict", std::move(layout), std::move(initialValues),
                         frozenBaseDigest);
}

} // namespace ndnsf::di::training_fixture

#endif // NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_RUNTIME_FIXTURE_HPP
