#include "NDNSF-DistributedInference/cpp/ndnsf-di/Runtime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/api.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/conflict-permit.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-model.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeStandaloneTokenizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/llama/llama-cache-hint.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeAuthenticatedGrantClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.hpp"
#include "random-feasible.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/wan/wan-generation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ModelPreparationCache.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-repository-publication.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-preparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-capability.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Conversation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModel.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModelPackage.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-kv-owner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/RuntimeTestAccess.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/private-buffer-wiper.hpp"
#include "ndn-service-framework/CertificatePublisher.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/wan-video-request.hpp"
#include "ndn-service-framework/OperationRuntime.hpp"
#include "ndn-service-framework/ProtectedBlobManifest.hpp"
#include "ndn-service-framework/ServiceUser.hpp"
#include "ndn-service-framework/common.hpp"
#include "ndn-service-framework/controller-certificate.hpp"
#include "ndnsf-distributed-repo/ArtifactTypes.hpp"

#include <ndn-cxx/face.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/key-params.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/util/logger.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <algorithm>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <set>
#include <sstream>
#include <atomic>
#include <thread>
#include <utility>
#include <vector>

namespace ndnsf::di {

namespace detail {
struct FrozenConfig
{
  std::filesystem::path path;
  std::string canonicalJson;
  std::string configurationDigest;
  std::string modelInputMode = "source";
  std::string requesterIdentity;
  std::string coreAuthorityIdentity;
  std::string group;
  std::filesystem::path trustSchema;
  std::string authorityIdentity;
  std::string authorityService;
  std::string protectionEpoch;
  std::shared_ptr<EVP_PKEY> requesterPrivateKey;
  std::shared_ptr<EVP_PKEY> authorityPublicKey;
  std::shared_ptr<ndn_service_framework::MessageValidator> trustValidator;
  std::shared_ptr<const NativeOfferAdmission> offerAdmission;
  std::shared_ptr<const ConflictAdmissionConfig> conflictAdmission;
  std::shared_ptr<const LlamaChatCacheKey> chatCacheHints;
  std::shared_ptr<NativeFeasibleSampler> sampling;
};
} // namespace detail

NDN_LOG_INIT(ndnsf.di.Spec220PreparationTrace);

namespace {

using detail::FrozenConfig;

std::string readConfig(const std::filesystem::path& path)
{
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec)
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "configuration",
                  "native runtime configuration file is unavailable");
  const auto size = std::filesystem::file_size(path, ec);
  if (ec || size == 0 || size > NATIVE_RUNTIME_CONFIG_MAX_BYTES)
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "configuration",
                  "native runtime configuration size is invalid");
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "configuration",
                  "native runtime configuration cannot be opened");
  std::string bytes(static_cast<std::size_t>(size), '\0');
  if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "configuration",
                  "native runtime configuration cannot be read");
  return bytes;
}

const NativeJson& requiredObject(const NativeJson& root, const char* name)
{
  if (!root.is_object() || !root.contains(name) || !root.at(name).is_object())
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "configuration",
                  std::string("native runtime configuration requires object ") + name);
  return root.at(name);
}

void logSpec220PreparationStage(const char* stage)
{
  NDN_LOG_DEBUG(std::string("SPEC220_PREP_STAGE user-prepare.") + stage);
}

std::string requiredString(const NativeJson& object, const char* name)
{
  if (!object.contains(name) || !object.at(name).is_string())
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "configuration",
                  std::string("native runtime configuration requires string ") + name);
  const auto value = object.at(name).get<std::string>();
  if (value.empty())
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "configuration",
                  std::string("native runtime configuration has empty ") + name);
  return value;
}

bool isDigest(const std::string& value)
{
  if (value.size() != 71 || value.compare(0, 7, "sha256:") != 0)
    return false;
  return std::all_of(value.begin() + 7, value.end(), [] (unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}

std::uint64_t positiveUnsigned(const NativeJson& object, const char* name)
{
  if (!object.contains(name) || !object.at(name).is_number_unsigned())
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "limits",
                  std::string("runtime limit requires unsigned ") + name);
  const auto value = object.at(name).get<std::uint64_t>();
  if (value == 0)
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "limits",
                  std::string("runtime limit must be positive: ") + name);
  return value;
}

bool absoluteName(const std::string& value)
{
  if (value.size() < 2 || value.front() != '/' ||
      std::any_of(value.begin(), value.end(), [] (unsigned char c) {
        return c < 0x20 || c == 0x7f || c == '\\';
      }))
    return false;
  try {
    return !ndn::Name(value).empty();
  }
  catch (...) {
    return false;
  }
}

bool isRecoverableNacBootstrapFailure(const std::string& message) noexcept
{
  // NAC-ABE reports an unavailable Attribute Authority through a stable
  // library diagnostic after its bounded public-parameter retries.  The
  // requester remains fail-closed until a later bootstrap succeeds; this
  // expected unprovisioned state must not poison Runtime's Core lifecycle.
  constexpr const char marker[] =
    "Failed to fetch public parameters after multiple attempts";
  return message.find(marker) != std::string::npos;
}

int rejectPemPassword(char*, int, int, void*)
{
  return 0;
}

struct SensitiveBuffer
{
  explicit SensitiveBuffer(std::string value)
    : value(std::move(value))
  {
  }
  ~SensitiveBuffer()
  {
    if (!value.empty())
      OPENSSL_cleanse(value.data(), value.size());
  }
  std::string value;
};

std::string readOperatorFile(const std::filesystem::path& path, std::size_t limit)
{
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec || size == 0 || size > limit)
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  "configured operator file size is invalid");
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  "configured operator file cannot be opened");
  std::string bytes(static_cast<std::size_t>(size), '\0');
  if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  "configured operator file cannot be read");
  return bytes;
}

std::vector<std::uint8_t> readOperatorBytes(const std::filesystem::path& path,
                                            std::size_t limit)
{
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec || size == 0 || size > limit || size > std::numeric_limits<std::size_t>::max() ||
      size > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max()))
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  "configured operator file size is invalid");
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  "configured operator file cannot be opened");
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  if (!input.read(reinterpret_cast<char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size())))
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  "configured operator file cannot be read");
  return bytes;
}

std::shared_ptr<EVP_PKEY> loadEd25519PrivateKey(const std::filesystem::path& path)
{
  SensitiveBuffer bytes(readOperatorFile(path, 65536));
  BIO* bio = BIO_new_mem_buf(bytes.value.data(), static_cast<int>(bytes.value.size()));
  EVP_PKEY* raw = bio == nullptr ? nullptr :
    PEM_read_bio_PrivateKey(bio, nullptr, rejectPemPassword, nullptr);
  if (bio != nullptr)
    BIO_free(bio);
  if (raw == nullptr || EVP_PKEY_base_id(raw) != EVP_PKEY_ED25519) {
    if (raw != nullptr)
      EVP_PKEY_free(raw);
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  "requester private key is not an Ed25519 PEM key");
  }
  return {raw, EVP_PKEY_free};
}

std::shared_ptr<EVP_PKEY> loadEd25519PublicKey(const std::filesystem::path& path)
{
  const auto bytes = readOperatorFile(path, 65536);
  BIO* bio = BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size()));
  EVP_PKEY* raw = bio == nullptr ? nullptr :
    PEM_read_bio_PUBKEY(bio, nullptr, rejectPemPassword, nullptr);
  if (bio != nullptr)
    BIO_free(bio);
  if (raw == nullptr || EVP_PKEY_base_id(raw) != EVP_PKEY_ED25519) {
    if (raw != nullptr)
      EVP_PKEY_free(raw);
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  "authority public key is not an Ed25519 PEM key");
  }
  return {raw, EVP_PKEY_free};
}

std::shared_ptr<ndn_service_framework::MessageValidator>
loadTrustSchema(const std::filesystem::path& path, const std::string& group)
{
  try {
    // Constructing the existing native validator is the single trust-schema
    // parser. FrozenConfig only needs synchronous schema loading; live
    // certificate fetches are owned by the ServiceUser validator.
    return std::make_shared<ndn_service_framework::MessageValidator>(
      path.string(), ndn::Name(group), nullptr);
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  std::string("trust schema cannot be loaded: ") + error.what());
  }
}


PreparationSpec preparationSpec(const FrozenConfig& frozen, const std::string& key,
                                 RuntimeConfig::RepositorySourceLoader repositorySourceLoader = {},
                                 std::shared_ptr<const RepositorySourceProvider> repositorySourceProvider = {},
                                 std::shared_ptr<const RepositoryArtifactPublisher> repositoryArtifactPublisher = {})
{
  const auto root = nativeParseJson(frozen.canonicalJson);
  const auto& request = root.at("request");
  const auto& limits = root.at("limits");
  const auto& catalog = root.at("catalog");
  const auto taskName = requiredString(request, "task");
  const auto taskContractDigest = requiredString(request, "task_descriptor_digest");
  const auto inputLayoutDigest = requiredString(request, "input_layout_digest");
  PreparationSpec spec;
  spec.key = key;
  spec.baseDirectory = frozen.path.parent_path();
  spec.configurationJson = frozen.canonicalJson;
  spec.catalogConfigurationJson = nativeCanonicalJson(catalog);
  if (spec.catalogConfigurationJson.size() > NATIVE_REQUEST_CATALOG_MAX_BYTES)
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "catalog",
                  "native request catalog configuration exceeds limit");
  spec.taskName = taskName;
  spec.taskContractDigest = taskContractDigest;
  spec.inputLayoutDigest = inputLayoutDigest;
  spec.configurationDigest = frozen.configurationDigest;
  spec.publicationServiceName = requiredString(request, "service");
  spec.repositoryArtifactPublisher = std::move(repositoryArtifactPublisher);
  const auto positiveLimit = [&] (const char* field) {
    if (!limits.contains(field) || !limits.at(field).is_number_unsigned() ||
        limits.at(field).get<std::uint64_t>() == 0)
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "limits",
                    std::string("runtime limit must be positive: ") + field);
    return limits.at(field).get<std::uint64_t>();
  };
  spec.maxSourceBytes = positiveLimit("max_source_bytes");
  spec.maxAssembledBytes = positiveLimit("max_assembled_bytes");
  if (NativeRequestCatalog::usesLocalGguf(catalog))
    return spec;
  spec.loadSource = [repositorySourceLoader = std::move(repositorySourceLoader),
                     repositorySourceProvider = std::move(repositorySourceProvider)] (
                      const PreparationSpec& current,
                      std::chrono::steady_clock::time_point deadline) {
    try {
      if (std::chrono::steady_clock::now() >= deadline)
        throw DiError("PREPARATION_TIMEOUT", "local", "preparation", "preparation deadline expired");
      const RepositorySourceRequest request{
        current.key, current.catalogConfigurationJson, current.maxSourceBytes, deadline,
        current.baseDirectory};
      const auto localFallback = [&current, deadline] (const RepositorySourceRequest&) {
        const auto catalog = nativeParseJson(current.catalogConfigurationJson);
        const auto& source = catalog.at("source");
        const auto sourceFile = requiredString(source, "file");
        const auto modelPath = (current.baseDirectory / sourceFile).lexically_normal();
        NativeAssemblyControl control{
          deadline,
          [deadline, cancelled = current.cancelled] {
            if (cancelled && cancelled())
              throw DiError("PREPARATION_CANCELLED", "local", "preparation",
                            "preparation cancelled while opening initializer");
            if (std::chrono::steady_clock::now() >= deadline)
              throw DiError("PREPARATION_TIMEOUT", "local", "preparation",
                            "preparation deadline expired while opening initializer");
          },
          current.maxSourceBytes, current.maxAssembledBytes};
        if (source.contains("initializer_files")) {
          if (source.contains("initializer_file") || catalog.at("splitter").at("kind") != "AUTOMATIC")
            throw std::invalid_argument("automatic external initializer configuration is inconsistent");
          try {
            auto opened = openAutomaticOnnxSource(modelPath, control);
            if (opened.externalFiles.empty() ||
                automaticOnnxExternalFilesJson(opened.externalFiles) != source.at("initializer_files"))
              throw std::invalid_argument("automatic external initializer inventory differs from catalog");
            return std::move(opened.source);
          }
          catch (...) {
            control.requireActive();
            throw;
          }
        }
        NativeCanonicalSource result;
        result.modelBytes = readOperatorBytes(modelPath, current.maxSourceBytes);
        if (source.contains("initializer_file")) {
          const auto initializerFile = requiredString(source, "initializer_file");
          const auto initializerPath = (current.baseDirectory / initializerFile).lexically_normal();
          try {
            control.requireActive();
            const auto bytes = source.contains("initializer_bytes")
              ? source.at("initializer_bytes").get<std::uint64_t>()
              : std::filesystem::file_size(initializerPath);
            result.initializerRangeSource = openNativeCanonicalInitializerFile(
              initializerPath.string(), bytes, requiredString(source, "initializer_digest"), control);
          }
          catch (...) {
            // Preserve the job's typed terminal reason if the reader timed out first.
            control.requireActive();
            throw;
          }
        }
        return result;
      };
      if (repositorySourceProvider)
        return repositorySourceProvider->load(request, localFallback);
      if (repositorySourceLoader)
        return repositorySourceLoader(current.key, current.catalogConfigurationJson,
                                     current.maxSourceBytes, deadline);
      auto result = localFallback(request);
      if (std::chrono::steady_clock::now() >= deadline)
        throw DiError("PREPARATION_TIMEOUT", "local", "preparation", "preparation deadline expired");
      return result;
    }
    catch (const DiError& error) {
      // Preserve lifecycle and deadline semantics from a native source owner;
      // only an actual repository/local source failure is normalized here.
      if (error.code() == "PREPARATION_TIMEOUT" ||
          error.code() == "PREPARATION_CANCELLED" ||
          error.code() == "RUNTIME_CLOSED")
        throw;
      throw DiError("PREPARATION_SOURCE_UNAVAILABLE", "local", "preparation", error.what());
    }
    catch (const std::exception& error) {
      // Repository lifecycle meaning is carried by RepositorySourceError (or
      // another DiError), never guessed from arbitrary backend text.  A
      // non-typed adapter failure is a source-unavailable failure by design.
      throw DiError("PREPARATION_SOURCE_UNAVAILABLE", "local", "preparation", error.what());
    }
  };
  return spec;
}

FrozenConfig freezeConfig(const std::filesystem::path& path,
                          bool repositorySourceLoaderConfigured)
{
  const auto canonicalPath = std::filesystem::absolute(path).lexically_normal();
  NativeJson root;
  try {
    root = nativeParseJson(readConfig(canonicalPath));
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "configuration",
                  std::string("native requester JSON is invalid: ") + error.what());
  }

  if (!root.is_object() || !root.contains("schema") || !root.at("schema").is_string() ||
      root.at("schema").get<std::string>() != "ndnsf-di-native-requester-v1") {
    std::fprintf(stderr, "RUNTIME_ROOT_DUMP type=%d schema=%s\n",
                 static_cast<int>(root.type()),
                 root.contains("schema") ? nativeCanonicalJson(root.at("schema")).c_str() : "<none>");
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "schema",
                  "unsupported native requester configuration schema");
  }
  std::string modelInputMode = "source";
  if (root.contains("model_input")) {
    const auto& modelInput = requiredObject(root, "model_input");
    modelInputMode = requiredString(modelInput, "mode");
    if (modelInputMode != "source" && modelInputMode != "publish-stored" &&
        modelInputMode != "stored")
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "model-input",
                    "model_input.mode is unsupported");
  }
  const bool publishOnly = modelInputMode == "publish-stored";
  const auto& core = requiredObject(root, "core");
  const NativeJson emptyObject = NativeJson::object();
  const auto& grant = publishOnly ? emptyObject : requiredObject(root, "grant");
  const auto& offerAdmission = publishOnly ? emptyObject : requiredObject(root, "offer_admission");
  const auto& limits = requiredObject(root, "limits");
  const auto& request = requiredObject(root, "request");
  const auto bootstrapMs = positiveUnsigned(limits, "bootstrap_ms");
  if (bootstrapMs > 86400000)
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "limits",
                  "bootstrap_ms exceeds 24 hours");
  if (limits.contains("publication_ms") && positiveUnsigned(limits, "publication_ms") > 86400000)
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "limits",
                  "publication_ms exceeds 24 hours");
  const auto bootstrapDeadline = std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(bootstrapMs);
  const auto requireBootstrapBudget = [&] {
    if (std::chrono::steady_clock::now() >= bootstrapDeadline)
      throw DiError("PREPARATION_TIMEOUT", "local", "bootstrap",
                    "Runtime bootstrap exceeded bootstrap_ms");
  };
  const auto& catalog = requiredObject(root, "catalog");
  const auto& source = requiredObject(catalog, "source");
  const bool localGguf = NativeRequestCatalog::usesLocalGguf(catalog);
  const bool openGguf = localGguf && modelInputMode == "stored" &&
    catalog.at("splitter").at("kind") == GGUF_FOLDER_SPLITTER &&
    catalog.at("model").at("adapter").at("name") == GGUF_CHAT_ADAPTER;
  if (localGguf && !openGguf) {
    const auto modelInput = root.value("model_input", NativeJson::object());
    const auto folder = catalog.at("splitter").at("kind") == GGUF_FOLDER_SPLITTER;
    const bool publishGguf = folder && publishOnly &&
      catalog.at("model").at("adapter").at("name") == GGUF_CHAT_ADAPTER;
    if ((!publishGguf && (modelInputMode != "source" || modelInput.contains("repo_target") ||
        modelInput.contains("private_handle_file") || modelInput.contains("preparation_state_file"))) ||
        root.contains("repository") || root.contains("model_repository") ||
        root.contains("encrypted_repository") || root.contains("cache_compatibility") ||
        source.contains("file") || source.contains("initializer_file"))
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "catalog",
                    "local GGUF requires source mode and the pinned metadata paths");
    const auto paths = folder ? std::vector<const char*>{"gguf_folder"} :
      std::vector<const char*>{"gguf_material_index", "gguf_role_index", "gguf_metadata_directory"};
    for (const auto* field : paths) {
      if (!std::filesystem::path(requiredString(source, field)).is_absolute())
        throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "catalog",
                      std::string("local GGUF path must be absolute: ") + field);
    }
    (void)requiredString(source, "data_name");
    for (const auto* field : {"digest", "model_manifest_digest", "canonical_graph_digest"}) {
      if (!isDigest(requiredString(source, field)))
        throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "catalog",
                      std::string("local GGUF catalog digest is invalid: ") + field);
    }
  }
  else if (modelInputMode == "stored") {
    if (source.contains("file") || source.contains("initializer_file") ||
        source.contains("gguf_folder"))
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "model-input",
                    "stored model registration must not contain source file locators");
    (void)requiredString(source, "data_name");
    for (const auto* digest : {"digest", "model_manifest_digest", "canonical_graph_digest"}) {
      if (!isDigest(requiredString(source, digest)))
        throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "catalog",
                      std::string("stored source identity is not a sha256 digest: ") + digest);
    }
  }
  else if (source.contains("file")) {
    (void)requiredString(source, "file");
  }
  else if (!repositorySourceLoaderConfigured) {
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "catalog",
                  "catalog source requires file when no repository source loader is configured");
  }
  else {
    // Repository-backed sources have no local locator.  Their immutable
    // identity remains pinned in the frozen catalog and is checked again by
    // NativeRequestCatalog when the returned bytes are assembled.
    (void)requiredString(source, "data_name");
    for (const auto* digest : {"digest", "model_manifest_digest", "canonical_graph_digest"}) {
      if (!isDigest(requiredString(source, digest)))
        throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "catalog",
                      std::string("repository-backed catalog source has an invalid digest: ") + digest);
    }
  }

  const auto requesterIdentity = requiredString(core, "requester_identity");
  const auto coreAuthorityIdentity = requiredString(core, "authority_identity");
  if (!absoluteName(requesterIdentity) || !absoluteName(coreAuthorityIdentity))
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                  "core identities must be absolute NDN names");
  const auto group = requiredString(core, "group");
  if (!absoluteName(group))
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                  "group must be an absolute name");
  const auto trustPath = requiredString(core, "trust_schema_file");
  const auto trustSchema = (canonicalPath.parent_path() / trustPath).lexically_normal();
  std::error_code ec;
  requireBootstrapBudget();
  if (!std::filesystem::is_regular_file(trustSchema, ec) || ec ||
      std::filesystem::file_size(trustSchema, ec) == 0 || ec) {
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  "trust schema file is unavailable");
  }

  auto trustValidator = loadTrustSchema(trustSchema, group);
  requireBootstrapBudget();
  std::string authorityIdentity;
  std::string authorityService;
  std::string protectionEpoch;
  std::shared_ptr<EVP_PKEY> requesterPrivate;
  std::shared_ptr<EVP_PKEY> authorityPublic;
  std::shared_ptr<const NativeOfferAdmission> verifiedOfferAdmission;
  if (!publishOnly) {
    authorityIdentity = requiredString(grant, "authority_identity");
    authorityService = requiredString(grant, "authority_service");
    protectionEpoch = requiredString(grant, "protection_epoch");
    if (!absoluteName(authorityIdentity) || !absoluteName(authorityService))
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                    "grant authority identity and service must be absolute NDN names");
    const auto requesterKey = requiredString(grant, "requester_private_key_file");
    const auto authorityPublicKey = requiredString(grant, "authority_public_key_file");
    for (const auto* field : {"authority_private_key_file", "content_key_file", "content_key_id"}) {
      if (grant.contains(field))
        throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                      "authority signing or content keys are not accepted by Runtime");
    }
    const auto requesterKeyPath = (canonicalPath.parent_path() / requesterKey).lexically_normal();
    const auto authorityPublicKeyPath = (canonicalPath.parent_path() / authorityPublicKey).lexically_normal();
    for (const auto& candidate : {requesterKeyPath, authorityPublicKeyPath}) {
      if (!std::filesystem::is_regular_file(candidate, ec) || ec)
        throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                      "configured requester or authority public key is unavailable");
    }
    requireBootstrapBudget();
    requesterPrivate = loadEd25519PrivateKey(requesterKeyPath);
    authorityPublic = loadEd25519PublicKey(authorityPublicKeyPath);
    requireBootstrapBudget();

    const auto& offerPolicy = requiredObject(offerAdmission, "policy");
    const auto& offerKeys = requiredObject(offerAdmission, "public_key_files");
    if (offerKeys.empty())
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "offer-admission",
                    "offer admission requires at least one public key");
    const auto candidateDigest = requiredString(offerAdmission, "candidate_digest");
    if (!isDigest(candidateDigest))
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "offer-admission",
                    "offer admission candidate_digest is not a sha256 digest");
    std::map<std::string, std::string> offerKeyPemById;
    for (const auto& entry : offerKeys.items()) {
      const auto keyId = entry.key();
      const auto keyFile = requiredString(offerKeys, keyId.c_str());
      const auto keyPath = (canonicalPath.parent_path() / keyFile).lexically_normal();
      if (!std::filesystem::is_regular_file(keyPath, ec) || ec)
        throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "offer-admission",
                      "offer admission public key file is unavailable");
      (void)loadEd25519PublicKey(keyPath);
      offerKeyPemById.emplace(keyId, readOperatorFile(keyPath, 65536));
    }
    try {
      requireBootstrapBudget();
      verifiedOfferAdmission = std::make_shared<NativeOfferAdmission>(
        nativeCanonicalJson(offerPolicy), offerKeyPemById, candidateDigest);
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "offer-admission",
                    std::string("offer admission policy is invalid: ") + error.what());
    }
  }

  positiveUnsigned(limits, "max_source_bytes");
  positiveUnsigned(limits, "max_assembled_bytes");
  const auto service = requiredString(request, "service");
  if (!absoluteName(service))
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                  "request service must be an absolute name");
  (void)requiredString(request, "task");
  for (const auto* digest : {"adapter_composition_digest", "task_descriptor_digest",
                             "input_layout_digest", "security_policy_digest"}) {
    if (!isDigest(requiredString(request, digest)))
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                    std::string("request field is not a sha256 digest: ") + digest);
  }
  std::uint64_t timeoutMs = 30000;
  std::uint64_t ackTimeoutMs = 5000;
  if (!publishOnly) {
    timeoutMs = positiveUnsigned(request, "timeout_ms");
    ackTimeoutMs = positiveUnsigned(request, "ack_timeout_ms");
    if (timeoutMs > static_cast<std::uint64_t>(std::numeric_limits<int>::max()) ||
        ackTimeoutMs >= timeoutMs)
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                    "request timeout or ACK timeout is out of range");
  }
  const auto boundedUnsigned = [&] (const char* name, std::uint64_t fallback,
                                    std::uint64_t maximum, bool requirePositive) {
    if (!request.contains(name))
      return fallback;
    if (!request.at(name).is_number_unsigned())
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                    std::string("request field is not unsigned: ") + name);
    const auto value = request.at(name).get<std::uint64_t>();
    if ((requirePositive && value == 0) || value > maximum)
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                    std::string("request field is out of range: ") + name);
    return value;
  };
  if (!publishOnly && (!request.contains("max_candidates") ||
                       !request.contains("max_policy_ms")))
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                  "request candidate budget requires max_candidates and max_policy_ms");
  const auto maxCandidates = publishOnly ? 1 : boundedUnsigned("max_candidates", 1, 1024, true);
  const auto maxPolicyMs = publishOnly ? 100 : boundedUnsigned("max_policy_ms", 100, 60'000, true);
  const auto maxReentries = publishOnly ? 1 : boundedUnsigned("max_reentries", 1, 16, false);
  const auto noProgressMs = publishOnly ? 5000 : boundedUnsigned("no_progress_ms", 5000,
                                             24ULL * 60ULL * 60ULL * 1000ULL, true);
  const auto maxSegments = publishOnly ? 4096 : boundedUnsigned("max_segments", 4096, 1ULL << 20, true);
  std::string generationMode = "TOKEN_DIAGNOSTIC";
  if (!publishOnly && request.contains("generation_mode"))
    generationMode = requiredString(request, "generation_mode");
  if (!isSupportedNativeGenerationMode(generationMode))
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                  "request generation_mode is unsupported");
  if (!publishOnly && request.contains("segment_manifest_dependency_id")) {
    const auto dependency = requiredString(request, "segment_manifest_dependency_id");
    if (dependency.size() > 256 || dependency.find('\0') != std::string::npos) {
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                    "segment_manifest_dependency_id exceeds 256 bytes or contains NUL");
    }
  }
  if (request.contains("options_transport")) {
    const auto mode = requiredString(request, "options_transport");
    if ((mode != "INLINE" && mode != "SELECTION_GENERATION_V1") ||
        (mode != "INLINE" && generationMode != "TOKEN_STREAMING"))
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                    "request options_transport is unsupported for this generation mode");
  }
  if (request.contains("tokenizer_digest")) {
    const auto tokenizerDigest = requiredString(request, "tokenizer_digest");
    if (!isDigest(tokenizerDigest))
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                    "request tokenizer_digest is not a sha256 digest");
  }
  if (generationMode != "TOKEN_DIAGNOSTIC" &&
      (!request.contains("tokenizer_digest") ||
       !isDigest(requiredString(request, "tokenizer_digest"))))
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                  "token generation requires a tokenizer digest");
  if (!publishOnly && protectionEpoch == "plaintext-v1")
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "trust",
                  "protected Runtime cannot use plaintext-v1 protection epoch");
  if (!publishOnly && request.contains("application_request_id")) {
    if (!request.at("application_request_id").is_string())
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                    "application_request_id must be a string");
    const auto applicationRequestId = request.at("application_request_id").get<std::string>();
    if (applicationRequestId.size() > 256 || applicationRequestId.find('\0') != std::string::npos)
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "request",
                    "application_request_id exceeds 256 bytes or contains NUL");
  }
  requireBootstrapBudget();

  // Materialize the same defaults that the native requester runtime builder
  // emits.  The frozen identity and its digest therefore describe the exact
  // contract consumed by T002+, rather than a source JSON with omitted keys.
  auto normalized = root;
  auto& normalizedRequest = normalized["request"];
  if (!publishOnly) {
    normalizedRequest["max_candidates"] = maxCandidates;
    normalizedRequest["max_policy_ms"] = maxPolicyMs;
    normalizedRequest["max_reentries"] = maxReentries;
    normalizedRequest["no_progress_ms"] = noProgressMs;
    normalizedRequest["max_segments"] = maxSegments;
    normalizedRequest["generation_mode"] = generationMode;
    if (!normalizedRequest.contains("tokenizer_digest"))
      normalizedRequest["tokenizer_digest"] = std::string{};
  }
  const auto canonicalJson = nativeCanonicalJson(normalized);

  std::shared_ptr<detail::ConflictAdmissionConfig> conflictAdmission;
  if (!publishOnly && root.contains("conflict_admission")) {
    const auto& config = requiredObject(root, "conflict_admission");
    const auto& authority = requiredObject(config, "authority");
    const auto& providers = requiredObject(config, "providers");
    const auto identity = requiredString(authority, "authority_identity");
    const auto scope = requiredString(authority, "scope");
    if (config.size() != 3 || authority.size() != 4 || !absoluteName(identity) ||
        !absoluteName(scope) || requiredString(authority, "boot_epoch").empty() ||
        positiveUnsigned(authority, "epoch") == 0 || providers.empty() || providers.size() > 16) {
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "conflict-admission",
                    "invalid conflict Authority or Provider declarations");
    }
    auto key = loadEd25519PublicKey(canonicalPath.parent_path() /
      requiredString(config, "verification_key_file"));
    conflictAdmission = std::make_shared<detail::ConflictAdmissionConfig>();
    conflictAdmission->authority = authority;
    conflictAdmission->authorityIdentity = ndn::Name(identity).toUri();
    conflictAdmission->publicKey = std::move(key);
    std::set<std::string> resources;
    for (const auto& item : providers.items()) {
      const auto& claim = item.value();
      const auto resource = requiredString(claim, "resource");
      if (!absoluteName(item.key()) || claim.size() != 3 ||
          !claim.at("exclusive").is_boolean() || resource.empty() ||
          !resources.emplace(resource).second ||
          !conflictAdmission->providers.emplace(ndn::Name(item.key()).toUri(),
            detail::ConflictAdmissionConfig::Claim{resource, positiveUnsigned(claim, "quantity"),
                                                   claim.at("exclusive").get<bool>()}).second) {
        throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "conflict-admission",
                      "invalid or duplicate conflict resource declaration");
      }
    }
  }
  std::shared_ptr<const LlamaChatCacheKey> chatCacheHints;
  if (request.contains("chat_cache_hints")) {
    const auto& hints = requiredObject(request, "chat_cache_hints");
    if (hints.size() != 2 || publishOnly ||
        catalog.at("model").at("adapter").at("name") != GGUF_CHAT_ADAPTER)
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "chat-cache-hints",
                    "cache hints require a GGUF chat request and a private Requester key");
    const auto keyPath = canonicalPath.parent_path() / requiredString(hints, "key_file");
    chatCacheHints = std::make_shared<const LlamaChatCacheKey>(
      hints.at("equivalent_prompts").get<std::vector<std::vector<std::string>>>(), keyPath);
  }
  std::shared_ptr<NativeFeasibleSampler> sampling;
  if (request.contains("sampling")) {
    if (publishOnly || request.value("placement_strategy", "") != "native-observation-aware-v4" ||
        !request.value("require_resource_evidence", false) ||
        request.value("placement_advisor", "off") != "off" ||
        request.contains("automatic") || request.contains("candidates") ||
        root.contains("fixed_placement") || root.contains("conversation") ||
        (request.contains("workload") && request.at("workload").value("concurrency", 1) != 1))
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "sampling",
                    "random collection requires an independent V4 request");
    sampling = std::make_shared<NativeFeasibleSampler>(request.at("sampling"));
  }
  return FrozenConfig{canonicalPath, canonicalJson,
                      nativePlanningDigest(canonicalJson), modelInputMode, requesterIdentity,
                      coreAuthorityIdentity, group, trustSchema, authorityIdentity,
                      authorityService, protectionEpoch, std::move(requesterPrivate),
                      std::move(authorityPublic), std::move(trustValidator),
                      std::move(verifiedOfferAdmission), std::move(conflictAdmission),
                      std::move(chatCacheHints), std::move(sampling)};
}

bool sameTrustDomain(const FrozenConfig& a, const FrozenConfig& b)
{
  return a.requesterIdentity == b.requesterIdentity &&
         a.coreAuthorityIdentity == b.coreAuthorityIdentity && a.group == b.group &&
         a.trustSchema == b.trustSchema && a.authorityIdentity == b.authorityIdentity &&
         a.authorityService == b.authorityService && a.protectionEpoch == b.protectionEpoch;
}

} // namespace

namespace detail {



/**
 * Runtime-owned Core boundary.  T001 establishes the ownership graph so the
 * public shell never owns a borrowed Face or key.  T002 adds the lifecycle
 * barrier around this owner; domain ServiceUser/client registries are added
 * by the batches that introduce those operations.
 */
struct CoreRuntimeOwner
{
  boost::asio::io_context io;
  std::shared_ptr<ndn::Face> face;
  // Runtime owns the KeyChain that created the certificates supplied to
  // ServiceUser.  Keeping it here prevents a signing certificate from
  // outliving its private key material.
  std::unique_ptr<ndn::KeyChain> keyChain;
  ndn::security::Certificate requesterEncryptionCertificate;
  ndn::security::Certificate requesterSigningCertificate;
  ndn::security::Certificate authorityCertificate;
  // The ServiceUser is the sole Core transport owner for Runtime-bound
  // requests. It is declared after Face so destruction releases callbacks
  // before the Face and its IO context disappear.
  std::shared_ptr<ndn_service_framework::ServiceUser> serviceUser;
  // Split credentials sign with a certificate that the ServiceUser identity
  // prefix does not serve. One owner publication covers all identity certs.
  std::unique_ptr<ndn_service_framework::CertificatePublisher> certificatePublisher;
  std::shared_ptr<EVP_PKEY> requesterPrivateKey;
  std::shared_ptr<EVP_PKEY> authorityPublicKey;
  std::shared_ptr<ndn_service_framework::OperationRuntime> operationRuntime;
  std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> ioWork;
  std::thread ioThread;
  std::atomic<bool> ioRunning{false};
  std::atomic<bool> ioRecoveryStopped{false};
  std::atomic<bool> ioStopRequested{false};
  mutable std::mutex ioLifecycleMutex;
  std::condition_variable ioLifecycleCondition;
  std::mutex ioStopMutex;
  bool ioStopped = false;
  std::atomic<std::size_t> inFlight{0};
  std::atomic<bool> closed{false};
  std::atomic<bool> ioFailed{false};
  mutable std::mutex ioFailureMutex;
  std::string ioFailureMessage;
  std::function<void(const std::string&)> ioFailureNotifier;

  void recordIoFailure() noexcept
  {
    std::function<void(const std::string&)> notifier;
    std::string reason;
    try {
      throw;
    }
    catch (const std::exception& error) {
      std::lock_guard<std::mutex> lock(ioFailureMutex);
      ioFailureMessage = error.what();
      reason = ioFailureMessage;
      notifier = ioFailureNotifier;
    }
    catch (...) {
      std::lock_guard<std::mutex> lock(ioFailureMutex);
      ioFailureMessage = "unknown exception escaped the Core Face callback";
      reason = ioFailureMessage;
      notifier = ioFailureNotifier;
    }
    const bool recoverableBootstrap = isRecoverableNacBootstrapFailure(reason);
    if (!recoverableBootstrap)
      ioFailed.store(true, std::memory_order_release);
    if (!recoverableBootstrap && notifier) {
      try { notifier(reason); }
      catch (...) {
        // A lifecycle notifier must never replace the original Face failure.
      }
    }
    if (operationRuntime)
      operationRuntime->notifyWaiters();
    // Keep this Face loop alive in a failed-but-drainable state.  The
    // exception may race Runtime::close(), whose cancellation path can have
    // already queued Core cleanup; stopIo() is the owner-controlled fence
    // that stops this recovery loop after that queue has drained.  A known
    // NAC bootstrap-unavailable diagnostic is recoverable and deliberately
    // leaves ioFailed clear; request authorization still rejects until the
    // consumer is ready.
  }

  std::string ioFailure() const
  {
    std::lock_guard<std::mutex> lock(ioFailureMutex);
    return ioFailureMessage;
  }

  void close() noexcept
  {
    bool alreadyClosed = false;
    {
      std::lock_guard<std::mutex> lock(ioLifecycleMutex);
      alreadyClosed = closed.exchange(true, std::memory_order_acq_rel);
    }
    if (alreadyClosed)
      return;
    if (operationRuntime)
      operationRuntime->close();
  }

  void startIo(const std::shared_ptr<CoreRuntimeOwner>& self)
  {
    // Both lazy transport paths need to answer certificate Interests before
    // peers can validate the first signed SVS update. Retain registrations
    // across a failed thread start.
    if (!certificatePublisher &&
        requesterSigningCertificate.getName() != requesterEncryptionCertificate.getName()) {
      certificatePublisher = std::make_unique<ndn_service_framework::CertificatePublisher>(
        *face, *keyChain, requesterSigningCertificate.getName());
    }
    ioWork.emplace(io.get_executor());
    const std::weak_ptr<CoreRuntimeOwner> weakSelf = self;
    ioThread = std::thread([weakSelf] {
      if (const auto self = weakSelf.lock()) {
        self->ioRunning.store(true, std::memory_order_release);
        self->ioRecoveryStopped.store(false, std::memory_order_release);
        self->ioStopRequested.store(false, std::memory_order_release);
        try {
          self->io.run();
        }
        catch (...) {
          // ndn-cxx/NAC callbacks may throw from a Face event handler (for
          // example after an unprovisioned public-parameter retry budget is
          // exhausted).  Never let an exception escape the owner thread and
          // call std::terminate; retain the failure as a lifecycle signal so
          // drain cannot report a clean shutdown for a broken Face.
          self->recordIoFailure();
          // A Face callback can throw after close() has queued cancellation
          // work.  Restart the same owned context so those callbacks and
          // deferred conversation cleanup remain executable until the
          // enclosing Runtime performs its drain/stop fence.
          // Isolate every subsequent handler.  run_one() limits each
          // exception boundary to one callback, so a malformed cleanup task
          // cannot discard handlers queued behind it.
          self->io.restart();
          while (!self->io.stopped() &&
                 !self->ioStopRequested.load(std::memory_order_acquire)) {
            try {
              self->io.run_one();
            }
            catch (...) {
              // The original Face exception remains the lifecycle cause;
              // continue draining the next handler in the same owner loop.
              self->io.restart();
            }
          }
          self->ioRecoveryStopped.store(true, std::memory_order_release);
          self->ioLifecycleCondition.notify_all();
        }
        self->ioRunning.store(false, std::memory_order_release);
        self->ioLifecycleCondition.notify_all();
      }
    });
  }

  bool stopIo(std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) noexcept
  {
    std::unique_lock<std::mutex> stopLock(ioStopMutex);
    if (ioStopped)
      return true;
    // Repo fetch callbacks retain an owner lease until their cancellation
    // handlers leave the Face strand.  A callback cannot wait for its own
    // strand to drain, so leave the owner retryable in that case.
    if (ioThread.joinable() && std::this_thread::get_id() == ioThread.get_id() &&
        inFlight.load(std::memory_order_acquire) != 0)
      return false;
    {
      std::unique_lock<std::mutex> lock(ioLifecycleMutex);
      const auto drained = [this] {
        return inFlight.load(std::memory_order_acquire) == 0;
      };
      if (deadline) {
        if (!ioLifecycleCondition.wait_until(lock, *deadline, drained))
          return false;
      }
      else {
        ioLifecycleCondition.wait(lock, drained);
      }
    }
    if (ioFailed.load(std::memory_order_acquire) && ioRunning.load(std::memory_order_acquire) &&
        ioThread.joinable() && std::this_thread::get_id() != ioThread.get_id()) {
      // A failed Face remains in the recovery loop until this explicit
      // barrier runs.  It covers cancellation/scope callbacks queued by a
      // racing close and by deferred conversation finalization.
      auto completed = std::make_shared<std::atomic<bool>>(false);
      bool posted = false;
      try {
        boost::asio::post(io, [this, completed] {
          completed->store(true, std::memory_order_release);
          ioLifecycleCondition.notify_all();
        });
        posted = true;
        std::unique_lock<std::mutex> lock(ioLifecycleMutex);
        const auto ready = [this, completed, posted] {
          return (posted && completed->load(std::memory_order_acquire)) ||
                 ioRecoveryStopped.load(std::memory_order_acquire) ||
                 !ioRunning.load(std::memory_order_acquire);
        };
        if (deadline) {
          if (!ioLifecycleCondition.wait_until(lock, *deadline, ready))
            return false;
        }
        else {
          ioLifecycleCondition.wait(lock, ready);
        }
      }
      catch (...) {
        // If posting the barrier fails, a bounded drain keeps the owner
        // retryable unless the recovery loop has already terminated.  The
        // unbounded destructor path may proceed to join as its final fence.
        if (deadline) {
          std::unique_lock<std::mutex> lock(ioLifecycleMutex);
          const auto stopped = [this] {
            return ioRecoveryStopped.load(std::memory_order_acquire) ||
                   !ioRunning.load(std::memory_order_acquire);
          };
          if (!ioLifecycleCondition.wait_until(lock, *deadline, stopped))
            return false;
        }
      }
    }
    ioStopRequested.store(true, std::memory_order_release);
    ioWork.reset();
    io.stop();
    if (!ioThread.joinable()) {
      ioStopped = true;
      return true;
    }
    if (std::this_thread::get_id() != ioThread.get_id()) {
      std::unique_lock<std::mutex> lock(ioLifecycleMutex);
      const auto exited = [this] {
        return !ioRunning.load(std::memory_order_acquire);
      };
      if (deadline && !ioLifecycleCondition.wait_until(lock, *deadline, exited))
        return false;
      if (!deadline)
        ioLifecycleCondition.wait(lock, exited);
    }
    if (std::this_thread::get_id() == ioThread.get_id()) {
      // The owner is held by the IO lambda until run() returns.  Move the
      // self-join to a detached reaper so destruction never joins itself.
      // Keep ioStopped false: the caller is on the worker and therefore
      // cannot claim that the join/drain fence has completed yet.  The
      // detached reaper owns only the moved std::thread and never touches
      // this owner; the worker's self reference keeps the owner alive until
      // its callback has finished.
      auto thread = std::move(ioThread);
      std::thread([thread = std::move(thread)] () mutable {
        thread.join();
      }).detach();
      return false;
    }
    ioThread.join();
    ioStopped = true;
    return true;
  }

  ~CoreRuntimeOwner() noexcept
  {
    close();
    (void) stopIo();
    // Release callbacks before Face and its IO context, then release the
    // signing keys that back the ServiceUser certificates.
    serviceUser.reset();
    certificatePublisher.reset();
    face.reset();
    keyChain.reset();
    authorityPublicKey.reset();
    requesterPrivateKey.reset();
    operationRuntime.reset();
  }
};

struct CoreIoOperationLifetime
{
  explicit CoreIoOperationLifetime(std::shared_ptr<CoreRuntimeOwner> owner)
    : owner(std::move(owner))
  {
    std::lock_guard<std::mutex> lock(this->owner->ioLifecycleMutex);
    if (this->owner->closed.load(std::memory_order_acquire))
      throw std::runtime_error("CORE_IO_OWNER_CLOSED");
    this->owner->inFlight.fetch_add(1, std::memory_order_acq_rel);
  }

  ~CoreIoOperationLifetime()
  {
    {
      std::lock_guard<std::mutex> lock(owner->ioLifecycleMutex);
      owner->inFlight.fetch_sub(1, std::memory_order_acq_rel);
    }
    owner->ioLifecycleCondition.notify_all();
  }

  std::shared_ptr<CoreRuntimeOwner> owner;
};

std::shared_ptr<void>
makeCoreIoOperationLifetime(std::shared_ptr<CoreRuntimeOwner> owner)
{
  return std::make_shared<CoreIoOperationLifetime>(std::move(owner));
}

struct RuntimeState
{
  enum class Phase { Open, Closing, Drained };

  mutable std::mutex mutex;
  std::condition_variable cv;
  std::atomic<std::size_t> preparationInFlight{0};
  Phase phase = Phase::Open;
  // Domain work tickets are accounted by the Core runtime.  This counter is
  // reserved for DI-owned preparation/request tickets added by later batches;
  // it is never used as a substitute for the Core ticket barrier.
  std::size_t inFlight = 0;
  std::weak_ptr<void> videoAdmission;
  // Declared first so models/trust validators are destroyed before Face/IO.
  std::shared_ptr<CoreRuntimeOwner> coreOwner;
  std::shared_ptr<ModelPreparationCache> preparationCache;
  RuntimeConfig config;
  std::filesystem::path baseDirectory;
  std::map<std::string, FrozenConfig> models;
  std::shared_ptr<ndn_service_framework::ServiceUser> coreUser;
  std::shared_ptr<NativeAuthenticatedGrantClient> grants;
  std::shared_ptr<const NativeOfferAdmission> offerAdmission;
  std::shared_ptr<NativeConversationCoordinator> conversations;
  // Provider-only runtimes deliberately have no Core User or requester
  // model directory.  The façade is an opaque shared owner returned by
  // Runtime::provider(); User access remains rejected for that state.
  std::shared_ptr<Provider> provider;
  ProviderConfig providerConfig;
  bool providerOnly = false;
  std::shared_ptr<NativePlacementStrategyRegistry> placementRegistry;
  // Shared only as an opaque identity token; it never contains request or
  // authorization state and is used to bind placement handles to this State.
  std::shared_ptr<void> runtimeBinding;
  // Prepared views and pending handles own clients. Runtime keeps only a weak
  // lookup/index so idle cache entries can release their catalog/source bytes.
  std::map<std::string, std::weak_ptr<NativeInferenceClient>> clients;
  // Immutable client snapshots let the Core drain predicate inspect client
  // quiescence without acquiring the DI state mutex while the Core worker
  // holds its own runtime mutex.  Writers publish under mutex; readers use
  // the atomic shared_ptr operations below.
  using ClientList = std::vector<std::weak_ptr<NativeInferenceClient>>;
  std::shared_ptr<const ClientList> clientsSnapshot = std::make_shared<const ClientList>();
};

struct PreparationTicket
{
  std::shared_ptr<RuntimeState> state;
  bool armed = false;

  explicit PreparationTicket(std::shared_ptr<RuntimeState> state)
    : state(std::move(state))
  {
  }

  ~PreparationTicket() noexcept
  {
    if (!state)
      return;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (armed && state->inFlight != 0)
      --state->inFlight;
    if (armed)
      state->preparationInFlight.fetch_sub(1, std::memory_order_release);
    if (armed)
      state->cv.notify_all();
    if (armed && state->coreOwner && state->coreOwner->operationRuntime)
      state->coreOwner->operationRuntime->notifyWaiters();
  }
};

} // namespace detail

namespace {

std::string rawPublicKey(const std::shared_ptr<EVP_PKEY>& key)
{
  if (!key) throw std::runtime_error("Runtime authority public key is unavailable");
  std::string raw(32, '\0');
  std::size_t size = raw.size();
  if (EVP_PKEY_get_raw_public_key(key.get(),
        reinterpret_cast<unsigned char*>(raw.data()), &size) != 1 || size != raw.size())
    throw std::runtime_error("Runtime authority public key is not Ed25519");
  return raw;
}

NativeJson requestRuntimeConfiguration(const FrozenConfig& frozen,
                                       const PreparedModelPackage& package)
{
  const auto root = nativeParseJson(package.registration->configurationJson);
  const auto& request = root.at("request");
  auto result = NativeJson{
    {"schema", "ndnsf-di-native-request-runtime-v1"},
    {"contract", {
      {"service_name", request.at("service")},
      {"task_name", request.at("task")},
      {"adapter_name", package.catalog.model.descriptor.adapterId},
      {"adapter_descriptor_digest", package.catalog.model.descriptor.adapter.descriptorDigest()},
      {"adapter_composition_digest", request.at("adapter_composition_digest")},
      {"task_descriptor_digest", request.at("task_descriptor_digest")},
      {"generation_mode", request.value("generation_mode", "TOKEN_DIAGNOSTIC")},
      {"tokenizer_digest", request.value("tokenizer_digest", std::string{})},
    }},
    {"requester_identity", frozen.requesterIdentity},
    {"protection_epoch", frozen.protectionEpoch},
    {"input_layout_digest", request.at("input_layout_digest")},
    {"security", {
      {"policy_digest", request.at("security_policy_digest")},
      {"require_protected_artifacts", true},
    }},
    {"budget", {
      {"max_candidates", request.at("max_candidates")},
      {"max_policy_ms", request.at("max_policy_ms")},
      {"max_reentries", request.value("max_reentries", 1)},
    }},
    {"state_mapping", {
      {"inputs", package.catalog.stateMapping.inputs},
      {"outputs", package.catalog.stateMapping.outputs},
    }},
    {"no_progress_ms", request.value("no_progress_ms", 5000)},
    {"max_segments", request.value("max_segments", 4096)},
  };
  const auto mode = request.value("placement_score_mode", std::string{});
  if (mode == "request-cost" || mode == "request-cost-v2" || mode == "learned-cost" ||
      mode == "linear-rank" ||
      (mode == "preparation-and-network" &&
       request.value("placement_advisor", std::string("off")) != "off")) {
    const auto& file = request.at("placement_calibration");
    const auto wire = readOperatorFile(file.at("path").get<std::string>(), 1024 * 1024);
    if (file.size() != 2 || nativePlanningDigest(wire) != file.at("sha256") ||
        !request.value("require_resource_evidence", false))
      throw std::invalid_argument("placement calibration identity or admission policy invalid");
    result["placement_calibration"] = nativeParseJson(wire);
  }
  if (request.contains("placement_advisor"))
    result["placement_advisor"] = request.at("placement_advisor");
  if (request.contains("probe_refresh"))
    result["probe_refresh"] = request.at("probe_refresh");
  if (request.contains("require_resource_evidence"))
    result["require_resource_evidence"] = request.at("require_resource_evidence");
  if (request.value("options_transport", std::string("INLINE")) != "INLINE")
    result["options_transport"] = request.at("options_transport");
  if (request.contains("segment_manifest_dependency_id"))
    result["segment_manifest_dependency_id"] = request.at("segment_manifest_dependency_id");
  if (request.contains("expected_turns"))
    result["expected_turns"] = request.at("expected_turns");
  return result;
}

/** Materialize the Runtime-owned Core user before prepare-time publication.
 * Runtime::open remains metadata-only; this helper is called by prepare or
 * the first request and is idempotent for fixture-bound users. */
void ensureRuntimeCoreTransport(const std::shared_ptr<detail::RuntimeState>& state)
{
  if (!state)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "Runtime has no state");
  std::unique_lock<std::mutex> lock(state->mutex);
  if (state->phase != detail::RuntimeState::Phase::Open || !state->coreOwner ||
      !state->coreOwner->operationRuntime)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "Runtime is closed");
  if (state->coreOwner->ioFailed.load(std::memory_order_acquire))
    throw DiError("RUNTIME_CLOSED", "local", "preparation",
                  "Runtime Core I/O failed: " + state->coreOwner->ioFailure());
  const auto primary = state->models.find("default");
  if (primary == state->models.end())
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                  "Runtime default model identity is unavailable");
  const bool needsInferenceGrant = primary->second.modelInputMode != "publish-stored";
  if (state->coreUser && (state->grants || !needsInferenceGrant))
    return;
  if (state->coreUser || state->grants)
    throw DiError("RUNTIME_CLOSED", "local", "preparation",
                  "Runtime Core transport binding is incomplete");
  if ((needsInferenceGrant && (!primary->second.requesterPrivateKey ||
      !primary->second.authorityPublicKey)) || !state->coreOwner->keyChain ||
      state->coreOwner->requesterEncryptionCertificate.getName().empty() ||
      state->coreOwner->authorityCertificate.getName().empty())
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                  "Runtime Core identity material is unavailable");
  try {
    auto serviceUser = std::make_shared<ndn_service_framework::ServiceUser>(
      *state->coreOwner->face, ndn::Name(primary->second.group),
      state->coreOwner->requesterEncryptionCertificate,
      state->coreOwner->requesterSigningCertificate,
      state->coreOwner->authorityCertificate,
      primary->second.trustSchema.string(), *state->coreOwner->keyChain);
    serviceUser->setEncryptedLargeDataRangeStore(state->config.encryptedRangeStore);
    serviceUser->init();
    serviceUser->fetchPermissionsFromController(
      ndn::Name(primary->second.coreAuthorityIdentity));
    std::shared_ptr<NativeAuthenticatedGrantClient> grants;
    if (needsInferenceGrant) {
      grants = std::make_shared<NativeAuthenticatedGrantClient>(
        primary->second.requesterIdentity, primary->second.requesterPrivateKey,
        primary->second.authorityIdentity, rawPublicKey(primary->second.authorityPublicKey),
        primary->second.protectionEpoch,
        NativeAuthenticatedGrantClient::issueThroughCore(
          serviceUser, primary->second.authorityIdentity,
          primary->second.authorityService),
        NativeAuthenticatedGrantClient::publishThroughCore(serviceUser));
    }
    if (!state->coreOwner->ioThread.joinable())
      state->coreOwner->startIo(state->coreOwner);
    if (state->coreOwner->ioFailed.load(std::memory_order_acquire))
      throw DiError("RUNTIME_CLOSED", "local", "preparation",
                    "Runtime Core I/O failed: " + state->coreOwner->ioFailure());
    state->coreOwner->serviceUser = serviceUser;
    state->coreUser = std::move(serviceUser);
    state->grants = std::move(grants);
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                  std::string("Runtime Core user cannot be created: ") + error.what());
  }
}

RepositoryPreparedLookupRequest
preparedLookupRequest(const std::shared_ptr<detail::RuntimeState>& state,
                      const PreparationSpec& spec, std::chrono::steady_clock::time_point deadline)
{
  RepositoryPreparedLookupRequest result{
    spec.key, spec.publicationServiceName, spec.catalogConfigurationJson,
    spec.maxAssembledBytes, deadline};
  result.requireActive = [deadline, cancelled = spec.cancelled] {
    if (cancelled && cancelled())
      throw RepositorySourceError(RepositorySourceError::Kind::Cancelled,
                                  "protected prepared lookup was cancelled");
    if (std::chrono::steady_clock::now() >= deadline)
      throw RepositorySourceError(RepositorySourceError::Kind::Timeout,
                                  "protected prepared lookup deadline expired");
  };
  const auto owner = [state, current = result.requireActive] {
    current();
    ensureRuntimeCoreTransport(state);
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->phase != detail::RuntimeState::Phase::Open || !state->coreUser)
      throw RepositorySourceError(RepositorySourceError::Kind::Closed,
                                  "protected prepared owner is closed");
    return state->coreUser;
  };
  result.readProtected = [owner, service = ndn::Name(spec.publicationServiceName), deadline,
                          current = result.requireActive](const auto& reference, auto bound,
                                                           const auto& consume) {
    owner()->readOwnerRetainedLargeDataFromWorker(
      service, reference, bound, deadline, current, consume);
  };
  result.restoreProtected = [owner, service = ndn::Name(spec.publicationServiceName), deadline,
                             current = result.requireActive](const auto& reference) {
    return owner()->restoreOwnerRetainedLargeDataFromWorker(service, reference, deadline, current);
  };
  return result;
}

std::shared_ptr<const NativeKvOwnerKeyOperations>
makeKvOwnerKeyOperations(const std::shared_ptr<detail::CoreRuntimeOwner>& owner)
{
  auto keys = std::make_shared<NativeKvOwnerKeyOperations>();
  keys->certificate = owner->requesterEncryptionCertificate;
  keys->unwrap = [weakOwner = std::weak_ptr<detail::CoreRuntimeOwner>(owner)](
    const NativeProtectedKvCheckpointReferenceV1& reference, const ndn::Buffer& wrapped,
    std::chrono::steady_clock::time_point deadline, std::function<void()> requireCurrent) {
    const auto retained = weakOwner.lock();
    if (!retained || !retained->serviceUser || !retained->keyChain || !requireCurrent ||
        retained->serviceUser->isOnIoThread())
      throw DiError("UNSUPPORTED_CAPABILITY", "conversation", "owner-key",
        "Owner key unwrap requires the running Owner Face");
    struct Secret
    {
      ndn::Buffer bytes;
      detail::PrivateBufferWiper wipe{bytes};
    };
    struct Completion
    {
      std::atomic<bool> abandoned{false};
      std::promise<std::shared_ptr<Secret>> result;
    };
    auto completion = std::make_shared<Completion>();
    auto ready = completion->result.get_future();
    const auto current = [retained, completion, requireCurrent, deadline] {
      requireCurrent();
      if (retained->closed.load() || retained->ioFailed.load() || completion->abandoned.load() ||
          std::chrono::steady_clock::now() >= deadline)
        throw DiError("HANDOFF_CANCELLED", "conversation", "owner-key",
          "Owner key operation closed or reached its original deadline");
    };
    current();
    const auto lease = retained->serviceUser->postToIoWithFace(
      [retained, completion, reference, wrapped, current](ndn::Face&) {
        try {
          current();
          if (reference.ownerIdentity != retained->requesterEncryptionCertificate.getIdentity())
            throw std::invalid_argument("KV encryption Owner differs from Runtime");
          const auto certificate = retained->keyChain->getPib()
            .getIdentity(reference.ownerIdentity)
            .getKey(ndn::security::extractKeyNameFromCertName(reference.ownerCertificateName))
            .getCertificate(reference.ownerCertificateName);
          const auto& wire = certificate.wireEncode();
          if (nativePlanningDigest(wire.data(), wire.size()) != reference.ownerCertificateDigest)
            throw std::invalid_argument("KV encryption certificate commitment differs");
          auto secret = std::make_shared<Secret>();
          secret->bytes = ndn_service_framework::unwrapSelectionGatedInputKey(wrapped,
            certificate.getName(), *retained->keyChain);
          current();
          completion->result.set_value(std::move(secret));
        }
        catch (...) { completion->result.set_exception(std::current_exception()); }
      });
    if (ready.wait_until(deadline) != std::future_status::ready) {
      completion->abandoned.store(true);
      throw DiError("TIMEOUT", "conversation", "owner-key",
        "Owner key operation reached its original deadline");
    }
    auto secret = ready.get();
    current();
    // Transfer directly to the recovery helper's wiping guard. AES/file work
    // stays on this caller; only RSA/PIB access ran on the actual Face owner.
    return std::move(secret->bytes);
  };
  keys->wrap = [weakOwner = std::weak_ptr<detail::CoreRuntimeOwner>(owner)](
    const NativeProtectedKvCheckpointReferenceV1& reference, const ndn::Buffer& publicKey,
    const NativeProtectedKvRecipientBindingV1& binding,
    std::chrono::steady_clock::time_point deadline, std::function<void()> requireCurrent) {
    const auto retained = weakOwner.lock();
    if (!retained || !retained->serviceUser || !retained->keyChain || !requireCurrent ||
        retained->serviceUser->isOnIoThread())
      throw DiError("UNSUPPORTED_CAPABILITY", "conversation", "recipient-key",
        "recipient key wrapping requires the running Owner Face");
    struct Completion
    {
      std::atomic<bool> abandoned{false};
      std::promise<ndn_service_framework::RecipientEncryptedAssignment> result;
    };
    auto completion = std::make_shared<Completion>();
    auto ready = completion->result.get_future();
    const auto current = [retained, completion, requireCurrent, deadline] {
      requireCurrent();
      if (retained->closed.load() || retained->ioFailed.load() || completion->abandoned.load() ||
          std::chrono::steady_clock::now() >= deadline)
        throw DiError("HANDOFF_CANCELLED", "conversation", "recipient-key",
          "Owner key operation closed or reached its original deadline");
    };
    current();
    const auto lease = retained->serviceUser->postToIoWithFace(
      [retained, completion, reference, publicKey, binding, current](ndn::Face&) {
        try {
          current();
          if (reference.ownerIdentity != retained->requesterEncryptionCertificate.getIdentity())
            throw std::invalid_argument("KV encryption Owner differs from Runtime");
          // A durable checkpoint may still name an older certificate of this
          // actual Owner. Resolve it in the owned PIB; never infer another key.
          const auto certificate = retained->keyChain->getPib()
            .getIdentity(reference.ownerIdentity)
            .getKey(ndn::security::extractKeyNameFromCertName(reference.ownerCertificateName))
            .getCertificate(reference.ownerCertificateName);
          auto capsule = nativeWrapProtectedKvKeyForRecipient(reference, certificate,
            *retained->keyChain, publicKey, binding, current);
          current();
          completion->result.set_value(std::move(capsule));
        }
        catch (...) {
          completion->result.set_exception(std::current_exception());
        }
      });
    if (ready.wait_until(deadline) != std::future_status::ready) {
      completion->abandoned.store(true);
      throw DiError("TIMEOUT", "conversation", "recipient-key",
        "Owner key operation reached its original deadline");
    }
    return ready.get();
  };
  return keys;
}

std::shared_ptr<NativeInferenceClient> makeRuntimeClient(
  const std::shared_ptr<detail::RuntimeState>& state,
  const std::shared_ptr<const PreparedModelPackage>& package)
{
  if (!state || !package || !package->registration)
    throw DiError("RUNTIME_CLOSED", "local", "request", "Runtime client binding is unavailable");
  std::unique_lock<std::mutex> lock(state->mutex);
  if (state->phase != detail::RuntimeState::Phase::Open || !state->coreOwner ||
      !state->coreOwner->operationRuntime ||
      state->coreOwner->ioFailed.load(std::memory_order_acquire))
    throw DiError("RUNTIME_CLOSED", "local", "request",
                  state->coreOwner && state->coreOwner->ioFailed.load(std::memory_order_acquire)
                    ? "Runtime Core I/O failed: " + state->coreOwner->ioFailure()
                    : "Runtime is closed");
  // Runtime::open deliberately does not construct a production ServiceUser:
  // its NAC consumer starts an asynchronous public-parameter fetch as part of
  // construction.  Materialize the transport only when a real native client
  // is requested, after test-only fixture binding has had its chance to supply
  // a LocalMock user and grant client.
  if (!state->coreUser || !state->grants) {
    if (state->coreUser || state->grants)
      throw DiError("RUNTIME_CLOSED", "local", "request",
                    "Runtime Core transport binding is incomplete");
    const auto primary = state->models.find("default");
    if (primary == state->models.end() || !primary->second.requesterPrivateKey ||
        !primary->second.authorityPublicKey ||
        !state->coreOwner->keyChain ||
        state->coreOwner->requesterEncryptionCertificate.getName().empty() ||
        state->coreOwner->authorityCertificate.getName().empty())
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                    "Runtime Core identity material is unavailable");
    try {
      auto serviceUser = std::make_shared<ndn_service_framework::ServiceUser>(
        *state->coreOwner->face, ndn::Name(primary->second.group),
        state->coreOwner->requesterEncryptionCertificate,
        state->coreOwner->requesterSigningCertificate,
        state->coreOwner->authorityCertificate,
        primary->second.trustSchema.string(), *state->coreOwner->keyChain);
      serviceUser->setEncryptedLargeDataRangeStore(state->config.encryptedRangeStore);
      serviceUser->init();
      // Runtime-owned requester identities need the same controller
      // permission/bootstrap wave as maintained native applications. Queue
      // it before starting the Face owner; the request path waits
      // asynchronously for DKEY, permission, and PolicyStatus readiness
      // without blocking Core I/O or assembling post-ACK state early.
      serviceUser->fetchPermissionsFromController(
        ndn::Name(primary->second.coreAuthorityIdentity));
      auto grants = std::make_shared<NativeAuthenticatedGrantClient>(
        primary->second.requesterIdentity, primary->second.requesterPrivateKey,
        primary->second.authorityIdentity, rawPublicKey(primary->second.authorityPublicKey),
        primary->second.protectionEpoch,
        NativeAuthenticatedGrantClient::issueThroughCore(
          serviceUser, primary->second.authorityIdentity,
          primary->second.authorityService),
        NativeAuthenticatedGrantClient::publishThroughCore(serviceUser));
      // Publish the pair only after both objects and their callback closures
      // are complete; a constructor failure leaves Runtime retryable.
      // Start the owned Face before publishing the ServiceUser/grant pair.
      // Thread or work-guard creation can fail; keeping the pair unpublished
      // leaves the Runtime retryable instead of making a later request skip
      // the only required start attempt.
      if (!state->coreOwner->ioThread.joinable())
        state->coreOwner->startIo(state->coreOwner);
      state->coreOwner->serviceUser = std::move(serviceUser);
      state->coreUser = state->coreOwner->serviceUser;
      state->grants = std::move(grants);
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                    std::string("Runtime Core user cannot be created: ") + error.what());
    }
  }
  // Runtime::open validates and freezes configuration without touching the
  // operator transport.  Start the owned Face only when this call materialized
  // the Runtime's ServiceUser.  A test or embedding boundary may have already
  // supplied an external ServiceUser/Grant client; starting the unused Face in
  // that case would create a second transport owner and can report a local NFD
  // connection failure even though all request traffic uses the supplied Face.
  if (state->coreOwner->ioFailed.load(std::memory_order_acquire))
    throw DiError("RUNTIME_CLOSED", "local", "request",
                  "Runtime Core I/O failed: " + state->coreOwner->ioFailure());
  const auto key = package->preparationKeyDigest;
  const auto found = state->clients.find(key);
  if (found != state->clients.end()) {
    if (const auto existing = found->second.lock())
      return existing;
    state->clients.erase(found);
  }
  const auto registration = state->models.find(package->registration->key);
  if (registration == state->models.end())
    throw DiError("MODEL_NOT_FOUND", "local", "request", "prepared model registration is not retained");
  const auto runtimeJson = requestRuntimeConfiguration(registration->second, *package);
  auto runtime = nativeRequestRuntimeFromJson(
    nativeCanonicalJson(runtimeJson), package->catalog, state->grants);
  if (package->preparedPublication)
    runtime.residencyManifestDigest = package->preparedPublication->manifestDigest;
  runtime.conflictAdmission = registration->second.conflictAdmission;
  runtime.chatCacheHints = registration->second.chatCacheHints;
  runtime.sampling = registration->second.sampling;
  runtime.conversationOwner = state->conversations;
  // A training request seals its group capability with the requester's own
  // ECDSA certificate. Resolve that signer from the Runtime-owned KeyChain
  // that created the Core signing certificate. When no usable ECDSA signer
  // exists for this requester identity the sealer stays unbound, so the
  // training path fails with a clear error before planning instead of
  // planning a request it cannot seal.
  if (state->coreOwner->keyChain &&
      !state->coreOwner->requesterSigningCertificate.getName().empty() &&
      state->coreOwner->requesterSigningCertificate.getIdentity() ==
        ndn::Name(runtime.requesterIdentity)) {
    try {
      const auto& certificate = state->coreOwner->requesterSigningCertificate;
      if (ndn_service_framework::getCertificateKeyType(certificate) == ndn::KeyType::EC &&
          state->coreOwner->keyChain->getTpm().hasKey(certificate.getKeyName())) {
        runtime.trainingSealerCertificateName = certificate.getName().toUri();
        runtime.trainingSealerKeyChain = state->coreOwner->keyChain.get();
      }
    }
    catch (const std::exception&) {
      // Leave the sealer unbound; the training path rejects the request.
    }
  }
  if (state->conversations && state->coreOwner->keyChain &&
      !state->coreOwner->requesterEncryptionCertificate.getName().empty())
    runtime.kvOwnerKeys = makeKvOwnerKeyOperations(state->coreOwner);
  std::shared_ptr<const NativeModelObjectKeyIndexV1> modelObjectKeyIndex;
  if (package->storedModel) {
    const bool gguf = package->catalog.model.descriptor.adapterId == GGUF_CHAT_ADAPTER;
    if ((!gguf && !package->preparedPublication) || !package->storedModel->repositoryTarget)
      throw DiError("STORED_MODEL_PREPARATION_INVALID", "local", "request",
                    "stored model package has no prepared publication receipt");
    const auto storedModel = package->storedModel;
    const bool multipart = !storedModel->handle.parts.empty();
    if (multipart && (gguf || storedModel->bundleReceipts.empty()))
      throw DiError("STORED_MODEL_PREPARATION_INVALID", "local", "request",
                    "multipart model has no authenticated bundle receipts");
    runtime.requiresStoredModelRecipient = true;
    runtime.requiresStoredModelParts = multipart;
    modelObjectKeyIndex = gguf ? nativeBuildStoredGgufObjectKeyIndex(storedModel->objects) :
      nativeBuildStoredModelObjectKeyIndex(storedModel->objects.publication(),
        storedModel->objects, *package->preparedPublication, multipart);
    if (runtime.planningCache) {
      runtime.storedAcquisition = nativeStoredModelAcquisition(
        *modelObjectKeyIndex, storedModel->bundleReceipts,
        ndn::Name(storedModel->repositoryTarget->providerIdentity),
        *runtime.planningCache, runtime.budget.maxCandidates);
    }
    runtime.modelObjectKeyPublisher = [user = state->coreUser,
      service = runtime.contract.serviceName, storedModel, multipart,
      owner = std::weak_ptr<detail::CoreRuntimeOwner>(state->coreOwner)](
        const NativeArtifactBinding& artifacts, const NativeSelectionProjectionV3& projection,
        const NativeFixedRoleAssignmentV1& fixed, const NativeRecipientKeyMaterialV1& recipient,
        const std::string& boot, std::uint64_t expires, const NativeRequestControl& control) {
      const ndn::Name forwardingHint(storedModel->repositoryTarget->providerIdentity);
      if (!multipart) {
        return nativePublishStoredModelObjectKeys(user, service, artifacts, storedModel->handle,
          forwardingHint, projection, fixed, recipient, boot, expires, control);
      }
      const auto io = nativeStoredModelRepositoryIo(user, *storedModel->repositoryTarget,
        control.deadline, [control] { control.requireActive(); }, false, [owner] {
          auto currentOwner = owner.lock();
          if (!currentOwner)
            throw std::runtime_error("MODEL_REPO_CORE_OWNER_UNAVAILABLE");
          return detail::makeCoreIoOperationLifetime(std::move(currentOwner));
        });
      const NativeStoredModelPartAccess access{storedModel->bundleReceipts, io,
                                              storedModel->objects.modelDigest()};
      return nativePublishStoredModelObjectKeys(user, service, artifacts, storedModel->handle,
        forwardingHint, projection, fixed, recipient, boot, expires, control, &access);
    };
  }
  auto preparation = package->catalog.preparation->makePreparation(
    state->coreUser, runtime.contract.serviceName, package->preparedPublication,
    std::move(modelObjectKeyIndex));
  auto client = std::make_shared<NativeInferenceClient>(
    state->coreUser, package->catalog.preparation->adapters(), runtime,
    state->conversations,
    std::move(preparation), registration->second.offerAdmission);
  client->retainOwner(state->coreOwner, [owner = state->coreOwner] {
    return detail::makeCoreIoOperationLifetime(owner);
  });
  std::weak_ptr<detail::RuntimeState> weakState = state;
  const auto notifier = [weakState] {
    if (const auto state = weakState.lock()) {
      std::shared_ptr<detail::CoreRuntimeOwner> owner;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        owner = state->coreOwner;
      }
      if (owner && owner->operationRuntime)
        owner->operationRuntime->notifyWaiters();
    }
  };
  // Build the complete immutable snapshot before publishing the client.  All
  // allocating operations therefore happen while the map is unchanged; after
  // the insertion, the shared_ptr atomic store is non-throwing and cannot
  // leave the map and snapshot with different client sets.
  auto nextSnapshot = std::make_shared<detail::RuntimeState::ClientList>();
  nextSnapshot->reserve(state->clients.size() + 1);
  for (const auto& entry : state->clients)
    nextSnapshot->push_back(entry.second);
  nextSnapshot->push_back(client);
  std::shared_ptr<const detail::RuntimeState::ClientList> publishedSnapshot = nextSnapshot;

  // Install the notifier before publishing the client in either the map or
  // the immutable snapshot.  A concurrent caller can then never observe a
  // client whose terminal transition cannot wake the enclosing drain waiter.
  // The Core drain predicate reads the atomic snapshot and does not acquire
  // the DI state mutex, so this callback installation cannot form the former
  // Core-to-DI lock cycle.
  client->setDrainNotifier(notifier);
  state->clients.emplace(key, client);
  std::atomic_store_explicit(&state->clientsSnapshot, std::move(publishedSnapshot),
                             std::memory_order_release);
  return client;
}

std::vector<std::shared_ptr<NativeInferenceClient>> snapshotRuntimeClients(
  const std::shared_ptr<detail::RuntimeState>& state)
{
  std::vector<std::shared_ptr<NativeInferenceClient>> clients;
  if (!state)
    return clients;
  const auto snapshot = std::atomic_load_explicit(&state->clientsSnapshot,
                                                   std::memory_order_acquire);
  if (!snapshot)
    return clients;
  clients.reserve(snapshot->size());
  for (const auto& weak : *snapshot) {
    if (const auto client = weak.lock())
      clients.push_back(client);
  }
  return clients;
}

void closeRuntimeClients(
  const std::vector<std::shared_ptr<NativeInferenceClient>>& clients) noexcept
{
  for (const auto& client : clients) {
    if (client)
      client->close();
  }
}

} // namespace

DiError::DiError(std::string code, std::string domain, std::string boundary,
                 std::string message, std::string requestId, std::uint64_t attempt)
  : std::runtime_error(std::move(message)), m_code(std::move(code)),
    m_domain(std::move(domain)), m_boundary(std::move(boundary)),
    m_requestId(std::move(requestId)), m_attempt(attempt)
{
}

RepositorySourceError::RepositorySourceError(Kind kind, std::string message)
  : DiError(kind == Kind::Timeout ? "PREPARATION_TIMEOUT" :
            kind == Kind::Cancelled ? "PREPARATION_CANCELLED" :
            kind == Kind::Closed ? "RUNTIME_CLOSED" :
            "PREPARATION_SOURCE_UNAVAILABLE",
            "repository", "preparation", std::move(message))
{
}

namespace {

DiError mapPreparationError(const std::exception& error)
{
  if (const auto* operation = dynamic_cast<const ndn_service_framework::OperationError*>(&error)) {
    switch (operation->code()) {
    case ndn_service_framework::OperationErrorCode::Closed:
      return DiError("RUNTIME_CLOSED", "local", "preparation", error.what());
    case ndn_service_framework::OperationErrorCode::Timeout:
      return DiError("PREPARATION_TIMEOUT", "local", "preparation", error.what());
    case ndn_service_framework::OperationErrorCode::Cancelled:
      return DiError("PREPARATION_CANCELLED", "local", "preparation", error.what());
    default:
      break;
    }
  }
  const std::string message = error.what();
  if (message.find("RESULT_TIMEOUT") != std::string::npos)
    return DiError("WAIT_TIMEOUT", "local", "preparation", message);
  if (message == "repo-original-packet-fetch-cancelled" ||
      message.find("CANCELLED") != std::string::npos)
    return DiError("PREPARATION_CANCELLED", "local", "preparation", message);
  if (message == "repo-original-packet-fetch-deadline" ||
      message.find("TIMEOUT") != std::string::npos)
    return DiError("PREPARATION_TIMEOUT", "local", "preparation", message);
  if (message.find("MODEL_NOT_READY") != std::string::npos)
    return DiError("MODEL_NOT_READY", "local", "preparation", message);
  if (message.find("PREPARATION_NOT_IN_FLIGHT") != std::string::npos)
    return DiError("PREPARATION_NOT_IN_FLIGHT", "local", "preparation", message);
  if (message.find("SUBSCRIPTION_LIMIT") != std::string::npos)
    return DiError("SUBSCRIPTION_LIMIT", "local", "preparation", message);
  if (message.find("must not be negative") != std::string::npos)
    return DiError("INVALID_ARGUMENT", "local", "preparation", message);
  if (message.find("timeout must be positive") != std::string::npos)
    return DiError("INVALID_ARGUMENT", "local", "preparation", message);
  if (message.find("BUDGET_EXCEEDED") != std::string::npos)
    return DiError("CACHE_BUDGET_EXCEEDED", "local", "preparation", message);
  if (message.find("UNSUPPORTED_CAPABILITY") != std::string::npos ||
      message.find("ADAPTER_UNAVAILABLE") != std::string::npos)
    return DiError("UNSUPPORTED_CAPABILITY", "local", "preparation", message);
  if (message.find("identity") != std::string::npos ||
      message.find("configuration") != std::string::npos ||
      message.find("JSON") != std::string::npos ||
      message.find("ONNX") != std::string::npos ||
      message.find("initializer") != std::string::npos ||
      message.find("digest") != std::string::npos)
    return DiError("SOURCE_IDENTITY_MISMATCH", "local", "preparation", message);
  return DiError("PREPARATION_FAILED", "local", "preparation", message);
}

} // namespace

PreparationStatus PreparationHandle::status() const
{
  return m_state && m_state->status ? m_state->status() : PreparationStatus::Cancelled;
}

PreparedModel PreparationHandle::result() const
{
  if (!m_state || !m_state->result)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "Preparation handle is empty");
  try {
    const bool onWorker = m_state->workerThread && m_state->workerThread();
    if (onWorker && m_state->wouldBlock && m_state->wouldBlock())
      throw DiError("WOULD_DEADLOCK", "local", "preparation",
                    "blocking preparation result from Core worker would deadlock");
    if (m_state->resultDefault)
      return m_state->resultDefault();
    return m_state->result(m_state->defaultTimeout);
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPreparationError(error);
  }
}

PreparedModel PreparationHandle::result(Milliseconds timeout) const
{
  if (!m_state || !m_state->result)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "Preparation handle is empty");
  try {
    const bool onWorker = timeout.count() != 0 && m_state->workerThread &&
      m_state->workerThread();
    if (onWorker && m_state->wouldBlock && m_state->wouldBlock())
      throw DiError("WOULD_DEADLOCK", "local", "preparation",
                    "blocking preparation result from Core worker would deadlock");
    return m_state->result(timeout);
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPreparationError(error);
  }
}

Subscription PreparationHandle::resultAsync(Milliseconds timeout,
                                            PreparationCompletion callback) const
{
  if (!m_state || !m_state->resultAsync)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "Preparation handle is empty");
  return m_state->resultAsync(timeout, std::move(callback));
}

Subscription PreparationHandle::onCompletion(PreparationCompletion callback) const
{
  if (!m_state || !m_state->onCompletion)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "Preparation handle is empty");
  return m_state->onCompletion(std::move(callback));
}

void PreparationHandle::cancel() const noexcept
{
  if (m_state && m_state->cancel)
    m_state->cancel();
}

User::User(std::shared_ptr<detail::RuntimeState> state, std::string profileName)
  : m_state(std::move(state)), m_profileName(std::move(profileName))
{
}

void User::requirePreparedModel(const PreparedModel& model, const char* boundary) const
{
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", boundary,
                  "User has no Runtime state");
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (m_state->phase != detail::RuntimeState::Phase::Open)
      throw DiError("RUNTIME_CLOSED", "local", boundary,
                    "Runtime is closed");
  }
  if (!model.m_package || !model.m_package->runtimeBinding ||
      model.m_package->runtimeBinding != m_state->runtimeBinding)
    throw DiError("MODEL_RUNTIME_MISMATCH", "local", boundary,
                  "prepared model belongs to a different Runtime");
}

DataRef
User::publishInput(const PreparedModel& model, const std::vector<std::uint8_t>& payload,
                   Milliseconds timeout) const
{
  requirePreparedModel(model, "input-publication");
  if (timeout <= Milliseconds::zero() || timeout > std::chrono::hours(24))
    throw DiError("INVALID_INPUT_PUBLICATION_BUDGET", "local", "input-publication",
                  "input publication timeout must be within 24 hours");
  if (payload.empty() || payload.size() >
      model.m_package->catalog.preparation->maxPayloadBytesFor(
        model.m_package->catalog.model.descriptor))
    throw DiError("INVALID_INPUT", "local", "input-publication",
                  "input payload is empty or exceeds the verified adapter bound");
  const auto service = ndn::Name(model.serviceName());
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::shared_ptr<detail::CoreRuntimeOwner> owner;
  detail::PreparationTicket ticket(m_state);
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    owner = m_state->coreOwner;
    if (m_state->phase != detail::RuntimeState::Phase::Open || !owner)
      throw DiError("RUNTIME_CLOSED", "local", "input-publication", "Runtime is closed");
    if (!m_state->coreUser || m_state->coreUser->usesInvocationV3())
      throw DiError("UNSUPPORTED_FEATURE", "local", "input-publication",
                    "provide application input with the request for selected recipients");
    if ((owner->serviceUser && owner->serviceUser->isOnIoThread()) ||
        (owner->operationRuntime && owner->operationRuntime->isWorkerThread()))
      throw DiError("WOULD_DEADLOCK", "local", "input-publication",
                    "blocking input publication cannot run on a Core executor");
    ++m_state->inFlight;
    m_state->preparationInFlight.fetch_add(1, std::memory_order_acq_rel);
    ticket.armed = true;
  }
  const auto current = [state = m_state, owner, deadline] {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->phase != detail::RuntimeState::Phase::Open || state->coreOwner != owner ||
        owner->closed.load(std::memory_order_acquire) ||
        owner->ioFailed.load(std::memory_order_acquire) ||
        std::chrono::steady_clock::now() >= deadline)
      throw DiError("INPUT_PUBLICATION_CANCELLED", "local", "input-publication",
                    "Runtime owner closed, Core failed, or publication deadline expired");
  };
  current();
  ensureRuntimeCoreTransport(m_state);
  std::shared_ptr<ndn_service_framework::ServiceUser> coreUser;
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    coreUser = m_state->coreUser;
  }
  current();
  ndn_service_framework::PublishedContentName content;
  content.kind = ndn_service_framework::ContentDataKind::Input;
  content.label = "input";
  content.inputKind = "application";
  ndn_service_framework::LargeDataPublishOptions publicationOptions;
  publicationOptions.contentName = std::move(content);
  const auto published = coreUser->publishEncryptedLargeDataFromWorker(
    coreUser->prepareServiceRequest(service.toUri()), payload, "input",
    ndn::time::milliseconds(60000), publicationOptions, current);
  current();
  const auto producer = coreUser->getName();
  if (!published.success || !published.encrypted || !published.servingLease ||
      published.plaintextSize != payload.size() || published.objectId.empty() ||
      published.contentDigest != nativePlanningDigest(payload.data(), payload.size()) ||
      published.authorizationScope !=
        ndn_service_framework::makeAbeServiceAttribute(service, "SERVICE") ||
      published.encryptedDataName != published.dataPrefix ||
      ndn_service_framework::ProtectedBlobManifest::inferProducer(published.manifestName) !=
        std::optional<ndn::Name>(producer) ||
      ndn_service_framework::ProtectedBlobManifest::inferDataProducer(published.dataPrefix) !=
        std::optional<ndn::Name>(producer))
    throw DiError("INPUT_PUBLICATION_FAILED", "local", "input-publication",
                  published.errorMessage.empty() ? "invalid Core publication result"
                                                 : published.errorMessage);
  auto reference = DataRef::fromPublishedMetadata(nativeCanonicalJson(NativeJson{
    {"source", "repo-manifest"}, {"dataName", published.manifestName.toUri()},
    {"manifestDigest", published.manifestDigest},
    {"plaintextSize", static_cast<std::uint64_t>(published.plaintextSize)},
    {"ciphertextDigest", published.contentDigest},
    {"authorizationScope", published.authorizationScope},
    {"protectionEpoch", published.protectionEpoch}, {"encrypted", true},
    {"objectType", ""}, {"objectId", published.objectId}}));
  reference.m_servingLease = published.servingLease;
  // Core owns rollback and bounded expiry. Dropping a pin must not abort an
  // immutable publication that another request may already be serving.
  return reference;
}

RequestHandle User::request(const PreparedModel& model, const Input& input,
                            const RequestOptions& options) const
{
  requirePreparedModel(model, "request");
  return model.requestInternal(input, options);
}

RequestHandle
User::request(TrainingRequest training) const
{
  // Model ownership and cross-Runtime reuse are checked by the same boundary
  // every other User operation uses.
  requirePreparedModel(training.model, "training-request");
  if (!training.model.trainingBinding())
    throw DiError("INVALID_TRAINING_MODEL", "local", "training-request",
                  "prepared model is not a prepared training model");
  // A training request never mixes token generation, conversation state or
  // token streaming; the native planner would reject it later, so reject it
  // here before anything is sent.
  if (training.options.generation)
    throw DiError("INVALID_TRAINING_OPTIONS", "local", "training-request",
                  "training requests do not accept generation options");
  if (training.options.conversation)
    throw DiError("INVALID_TRAINING_OPTIONS", "local", "training-request",
                  "training requests do not accept conversation options");
  if (training.options.stream)
    throw DiError("INVALID_TRAINING_OPTIONS", "local", "training-request",
                  "training requests do not accept streaming options");
  if (training.options.outputMode != "FULL")
    throw DiError("INVALID_TRAINING_OPTIONS", "local", "training-request",
                  "training requests require the FULL output mode");
  // An unbounded or otherwise invalid description is rejected before the
  // requester plans, publishes or sends anything.
  try {
    training.spec.validate();
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_SPEC", "local", "training-request", error.what());
  }
  // The request budget must cover the ACK window and a bounded execution
  // window; a request that expires before a Provider can commit is refused
  // instead of being sent and abandoned.
  constexpr std::uint64_t minimumTrainingExecutionMs = 1000;
  if (training.options.timeoutMs == 0 || training.options.ackTimeoutMs == 0 ||
      training.options.ackTimeoutMs >= training.options.timeoutMs ||
      training.options.timeoutMs > static_cast<std::uint64_t>(std::numeric_limits<int>::max()) ||
      training.options.timeoutMs - training.options.ackTimeoutMs < minimumTrainingExecutionMs)
    throw DiError("INVALID_TRAINING_TIMEOUT", "local", "training-request",
                  "training request timeout must exceed the ACK window by the minimum "
                  "execution budget");
  return training.model.requestTrainingInternal(training.spec, training.options,
                                                std::move(training.placement));
}

RequestHandle
User::request(wan::VideoRequest video) const
{
  requirePreparedModel(video.textEncoder, "wan-generation");
  requirePreparedModel(video.denoiser, "wan-generation");
  requirePreparedModel(video.decoder, "wan-generation");
  const auto remaining = video.options.deadline - std::chrono::steady_clock::now();
  if (remaining <= Milliseconds::zero() || remaining > std::chrono::hours(72) ||
      video.outputDirectory.empty() || video.framesPerSecond == 0)
    throw DiError("INVALID_ARGUMENT", "local", "wan-generation",
                  "video requires a destination, frame rate and bounded deadline");
  const auto& id = video.options.generationId;
  if (id.empty() || id.size() > 96 || id.find('\0') != std::string::npos)
    throw DiError("INVALID_ARGUMENT", "local", "wan-generation", "invalid video request ID");

  auto admission = std::make_shared<int>(0);
  const std::array<const PreparedModel*, 3> models{
    &video.textEncoder, &video.denoiser, &video.decoder};
  std::array<std::shared_ptr<NativeFeasibleSampler>, 3> samplers;
  std::shared_ptr<ndn_service_framework::OperationRuntime> runtime;
  {
    std::lock_guard lock(m_state->mutex);
    if (m_state->phase != detail::RuntimeState::Phase::Open ||
        !m_state->coreOwner || !m_state->coreOwner->operationRuntime)
      throw DiError("RUNTIME_CLOSED", "local", "wan-generation", "Runtime is closed");
    if (!m_state->videoAdmission.expired())
      throw DiError("VIDEO_REQUEST_BUSY", "local", "wan-generation",
                    "Runtime already owns an active video request");
    for (std::size_t i = 0; i < models.size(); ++i) {
      const auto& registration = models[i]->m_package->registration;
      if (registration)
        samplers[i] = m_state->models.at(registration->key).sampling;
    }
    m_state->videoAdmission = admission;
    runtime = m_state->coreOwner->operationRuntime;
  }
  if (std::any_of(samplers.begin(), samplers.end(), [](const auto& s) { return bool(s); })) {
    if (video.options.singleRequest)
      throw std::invalid_argument("Wan sampling requires separate FULL child requests");
    std::array<wan::ComponentPlacement, 3> controls;
    std::optional<std::size_t> focus;
    for (std::size_t i = 0; i < samplers.size(); ++i) {
      if (!samplers[i])
        throw std::invalid_argument("Wan sampling requires one policy per component");
      const auto& cache = models[i]->m_package->catalog.planningCache;
      if (!cache || cache->splitter.name != "native-wan-canonical")
        throw std::invalid_argument("Wan sampling requires prepared canonical layouts");
      if (const auto* action = samplers[i]->controlAction()) {
        if (std::none_of(cache->candidates.begin(), cache->candidates.end(), [&](const auto& item) {
              return item.candidate.candidateDigest == action->at(2);
            }))
          throw std::invalid_argument("Wan control action is absent from its component catalog");
        controls[i].degrees = action->at(1).get<std::vector<std::uint64_t>>();
        for (const auto& role : action->at(3))
          controls[i].providers.push_back(role.at(0).get<std::string>());
      }
      else {
        if (focus)
          throw std::invalid_argument("Wan sampling cannot vary multiple components");
        focus = i;
      }
    }
    if (!focus)
      throw std::invalid_argument("Wan sampling requires one variable component");
    samplers[*focus]->bindPreparedFilter(
      [controls = std::move(controls), index = *focus](const auto& degrees, const auto& owners) {
        auto placement = controls;
        placement[index] = {degrees, owners};
        return wan::compatibleVideoPlacement(placement);
      });
  }
  auto isOpen = [state = m_state] {
    std::lock_guard lock(state->mutex);
    return state->phase == detail::RuntimeState::Phase::Open;
  };
  return RequestHandle::startVideo(*this, std::move(video), std::move(runtime),
                                   std::move(isOpen), std::move(admission));
}

Result User::run(const PreparedModel& model, const Input& input,
                 const RequestOptions& options) const
{
  return request(model, input, options).result();
}

Conversation User::openConversation(const PreparedModel& model,
                                   const ConversationOptions& options) const
{
  requirePreparedModel(model, "conversation");
  return model.openConversationInternal(options);
}

NativeModelRepositoryReceipt
User::storePreparedModel(const PreparedModel& model,
  const ndnsf_distributed_repo::RepoArtifactTarget& repository, Milliseconds timeout) const
{
  requirePreparedModel(model, "repository-publication");
  if (timeout <= Milliseconds::zero() || timeout > std::chrono::hours(24))
    throw DiError("INVALID_REPOSITORY_BUDGET", "local", "repository-publication",
                  "repository publication timeout must be within 24 hours");
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::shared_ptr<detail::CoreRuntimeOwner> owner;
  std::shared_ptr<ndn_service_framework::EncryptedLargeDataRangeStore> source;
  detail::PreparationTicket ticket(m_state);
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (m_state->phase != detail::RuntimeState::Phase::Open)
      throw DiError("RUNTIME_CLOSED", "local", "repository-publication", "Runtime is closed");
    owner = m_state->coreOwner;
    source = m_state->config.encryptedRangeStore;
    if (!owner || !owner->serviceUser || !source || !model.m_package->preparedPublication)
      throw DiError("MODEL_REPOSITORY_UNAVAILABLE", "local", "repository-publication",
                    "prepared model has no owned durable original packet source");
  }
  if (owner->serviceUser->isOnIoThread() ||
      (owner->operationRuntime && owner->operationRuntime->isWorkerThread()))
    throw DiError("WOULD_DEADLOCK", "local", "repository-publication",
                  "blocking repository publication cannot run on a Core executor");
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (m_state->phase != detail::RuntimeState::Phase::Open || m_state->coreOwner != owner)
      throw DiError("RUNTIME_CLOSED", "local", "repository-publication", "Runtime is closed");
    ++m_state->inFlight;
    m_state->preparationInFlight.fetch_add(1, std::memory_order_acq_rel);
    ticket.armed = true;
  }
  const auto current = [state = m_state, deadline] {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->phase != detail::RuntimeState::Phase::Open ||
        std::chrono::steady_clock::now() >= deadline)
      throw DiError("MODEL_REPOSITORY_CANCELLED", "local", "repository-publication",
                    "repository publication owner closed or deadline expired");
  };
  return nativeStorePreparedModelPublication(*owner->serviceUser,
    owner->requesterSigningCertificate,
    *source, *model.m_package->preparedPublication, repository, deadline, current);
}

namespace detail {

/** Normalize private paths and reject collisions with the publication journal. */
std::pair<std::filesystem::path, std::filesystem::path>
storedModelPrivatePaths(const std::filesystem::path& preparationState,
                        const std::filesystem::path& privateHandleFile)
{
  if (preparationState.empty() || privateHandleFile.empty())
    throw DiError("INVALID_MODEL_PUBLICATION", "local", "model-publication",
                  "stored-model publication requires two private files");
  const auto state = std::filesystem::absolute(preparationState).lexically_normal();
  const auto handle = std::filesystem::absolute(privateHandleFile).lexically_normal();
  if (state == handle || std::filesystem::path(state.string() + ".lock") == handle ||
      std::filesystem::path(state.string() + ".object") == handle)
    throw DiError("INVALID_MODEL_PUBLICATION", "local", "model-publication",
                  "private handle must not replace preparation state or its reserved files");
  return {state, handle};
}

/** One owner and deadline for publication followed by optional stored opening. */
struct StoredModelPreparationOperation
{
  StoredModelPreparationOperation(const StoredModelPreparationOperation&) = delete;
  StoredModelPreparationOperation& operator=(const StoredModelPreparationOperation&) = delete;

  std::shared_ptr<detail::RuntimeState> state;
  FrozenConfig frozen;
  std::shared_ptr<detail::CoreRuntimeOwner> owner;
  std::shared_ptr<ModelPreparationCache> cache;
  detail::PreparationTicket ticket;
  std::chrono::steady_clock::time_point deadline;

  StoredModelPreparationOperation(std::shared_ptr<detail::RuntimeState> runtime,
    const std::string& modelKey, const char* mode, Milliseconds timeout, const char* boundary)
    : state(std::move(runtime))
    , ticket(state)
  {
    if (!state)
      throw DiError("RUNTIME_CLOSED", "local", boundary, "User has no Runtime state");
    if (timeout <= Milliseconds::zero() || timeout > std::chrono::hours(24))
      throw DiError("INVALID_MODEL_PREPARATION", "local", boundary,
                    "model preparation requires a bounded timeout");
    deadline = std::chrono::steady_clock::now() + timeout;
    std::shared_ptr<ndn_service_framework::ServiceUser> serviceUser;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->phase != detail::RuntimeState::Phase::Open)
        throw DiError("RUNTIME_CLOSED", "local", boundary, "Runtime is closed");
      const auto found = state->models.find(modelKey);
      if (found == state->models.end())
        throw DiError("MODEL_NOT_FOUND", "local", boundary, "registered model key is unknown");
      frozen = found->second;
      if (frozen.modelInputMode != mode)
        throw DiError("MODEL_INPUT_MODE_MISMATCH", "local", boundary,
                      std::string("operation requires model_input.mode=") + mode);
      const auto configuration = nativeParseJson(frozen.canonicalJson);
      const auto& catalog = configuration.at("catalog");
      if (NativeRequestCatalog::usesLocalGguf(catalog)) {
        const bool repositoryGguf = (frozen.modelInputMode == "publish-stored" ||
                                     frozen.modelInputMode == "stored") &&
          catalog.at("splitter").at("kind") == GGUF_FOLDER_SPLITTER &&
          catalog.at("model").at("adapter").at("name") == GGUF_CHAT_ADAPTER;
        if (!repositoryGguf)
          throw DiError("MODEL_INPUT_MODE_MISMATCH", "local", boundary,
                        "local GGUF model preparation uses User::prepare");
      }
      owner = state->coreOwner;
      cache = state->preparationCache;
      if (!owner || !owner->operationRuntime || !cache)
        throw DiError("RUNTIME_CLOSED", "local", boundary,
                      "Runtime preparation owner is unavailable");
      serviceUser = owner->serviceUser;
      ++state->inFlight;
      state->preparationInFlight.fetch_add(1, std::memory_order_acq_rel);
      ticket.armed = true;
    }
    if (owner->operationRuntime->isWorkerThread() ||
        (serviceUser && serviceUser->isOnIoThread()))
      throw DiError("WOULD_DEADLOCK", "local", boundary,
                    "blocking model preparation cannot run on a Core executor");
  }

  Milliseconds
  remaining() const
  {
    const auto budget = std::chrono::duration_cast<Milliseconds>(
      deadline - std::chrono::steady_clock::now());
    if (budget <= Milliseconds::zero())
      throw DiError("MODEL_PREPARATION_CANCELLED", "local", "model-preparation",
                    "overall model preparation deadline expired");
    return budget;
  }
};

} // namespace detail

NativeStoredModelPreparationReceipt
User::publishStoredModelImpl(detail::StoredModelPreparationOperation& operation,
  const std::string& modelKey,
  const ndnsf_distributed_repo::RepoArtifactTarget& repository,
  const std::filesystem::path& preparationState,
  const std::filesystem::path& privateHandleFile, const ndn::Name& legacyJournalPrefix) const
{
  const auto [statePath, handlePath] = detail::storedModelPrivatePaths(
    preparationState, privateHandleFile);
  const auto state = operation.state;
  const auto& frozen = operation.frozen;
  const auto& owner = operation.owner;
  const auto& cache = operation.cache;
  const auto deadline = operation.deadline;

  if (!owner->keyChain)
    throw DiError("RUNTIME_CLOSED", "local", "model-publication", "key chain is unavailable");
  nativeValidateModelRepositoryTarget(repository, ndn::Name(frozen.requesterIdentity));
  const auto current = [state, owner, deadline] {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->phase != detail::RuntimeState::Phase::Open || state->coreOwner != owner ||
        owner->closed.load(std::memory_order_acquire) ||
        owner->ioFailed.load(std::memory_order_acquire) ||
        std::chrono::steady_clock::now() >= deadline)
      throw DiError("MODEL_PUBLICATION_CANCELLED", "local", "model-publication",
                    "Runtime owner closed, Core failed, or publication deadline expired");
  };

  // Reject missing protection before starting Core transport or publishing anything.
  current();
  const auto fileProtection = nativeFileProtectionKeyFromEnvironment();
  if (!fileProtection)
    throw DiError("MODEL_PROTECTION_REQUIRED", "local", "model-publication",
                  "NDNSF_FILE_KEYRING is required for stored model publication");

  ensureRuntimeCoreTransport(state);
  std::shared_ptr<ndn_service_framework::ServiceUser> serviceUser;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->phase != detail::RuntimeState::Phase::Open || state->coreOwner != owner ||
        !state->coreUser)
      throw DiError("RUNTIME_CLOSED", "local", "model-publication",
                    "Runtime Core User is unavailable");
    serviceUser = state->coreUser;
  }
  if (serviceUser->isOnIoThread())
    throw DiError("WOULD_DEADLOCK", "local", "model-publication",
                  "blocking model publication cannot run on the Face thread");
  current();

  auto spec = preparationSpec(frozen, modelKey, state->config.repositorySourceLoader,
                              state->config.repositorySourceProvider);
  NativeAssemblyControl control{deadline, current, spec.maxSourceBytes, spec.maxAssembledBytes};
  std::optional<ModelPreparationCache::MemoryReservation> admission;
  auto loadCatalog = [spec, control, current, cache, &admission] {
    current();
    if (!admission)
      admission.emplace(cache->reserveMemory(spec, spec.key));
    auto source = spec.loadSource ? spec.loadSource(spec, control.deadline) : NativeCanonicalSource{};
    current();
    control.requireActive();
    return NativeRequestCatalog::load(spec.catalogConfigurationJson, std::move(source), control);
  };
  const auto acquireOperationLifetime = [weakOwner =
    std::weak_ptr<detail::CoreRuntimeOwner>(owner)] {
    auto currentOwner = weakOwner.lock();
    if (!currentOwner)
      throw std::runtime_error("MODEL_REPO_CORE_OWNER_UNAVAILABLE");
    return detail::makeCoreIoOperationLifetime(std::move(currentOwner));
  };
  auto io = nativeStoredModelRepositoryIo(serviceUser, repository, deadline, current, true,
                                         acquireOperationLifetime);
  io.signProducerProof = [owner, serviceUser, current, deadline,
                          repoName = ndn::Name(repository.repoNode)](
    const ndn::Name& name, const std::vector<std::uint8_t>& content) {
    current();
    if (serviceUser->isOnIoThread() || content.size() > ndn::MAX_NDN_PACKET_SIZE)
      throw std::runtime_error("MODEL_REPO_PRODUCER_PROOF_SIGNING_INVALID");
    ndn::Data proof(name);
    proof.setContent(ndn::span<const std::uint8_t>(content));
    if (!nativeIsStoredModelProducerProof(serviceUser->getName(), repoName, proof) ||
        owner->requesterSigningCertificate.getIdentity() != serviceUser->getName())
      throw std::runtime_error("MODEL_REPO_PRODUCER_PROOF_SIGNING_INVALID");
    using Wire = std::vector<std::uint8_t>;
    auto task = std::make_shared<std::packaged_task<Wire()>>(
      [owner, current, proof = std::move(proof)]() mutable {
        current();
        if (!owner->requesterSigningCertificate.getValidityPeriod().isValid())
          throw std::runtime_error("MODEL_REPO_PRODUCER_PROOF_CERTIFICATE_EXPIRED");
        const auto signer = ndn::security::signingByCertificate(owner->requesterSigningCertificate);
        owner->keyChain->sign(proof, signer);
        const auto& wire = proof.wireEncode();
        if (wire.size() > ndn::MAX_NDN_PACKET_SIZE)
          throw std::runtime_error("MODEL_REPO_PRODUCER_PROOF_WIRE_BUDGET");
        return Wire(wire.begin(), wire.end());
      });
    auto signedWire = task->get_future();
    const auto lease = serviceUser->postToIoWithFace(
      [task, lifetime = detail::makeCoreIoOperationLifetime(owner)](ndn::Face&) { (*task)(); });
    if (signedWire.wait_until(deadline) != std::future_status::ready)
      throw std::runtime_error("MODEL_REPO_PRODUCER_PROOF_SIGNING_DEADLINE");
    current();
    return signedWire.get();
  };
  std::function<std::vector<std::uint8_t>()> loadTokenizer;
  const auto modelConfig = nativeParseJson(spec.configurationJson);
  const auto tokenizerDigest = modelConfig.at("catalog").value("publication", NativeJson::object())
    .value("tokenizer_digest", std::string{});
  if (!tokenizerDigest.empty()) {
    const auto& request = modelConfig.at("request");
    if (!isDigest(tokenizerDigest) || tokenizerDigest != requiredString(request, "tokenizer_digest"))
      throw std::invalid_argument("DI_STORED_PREPARATION_TOKENIZER_MISMATCH");
    const auto path = spec.baseDirectory / requiredString(request, "tokenizer_file");
    loadTokenizer = [path, current] {
      current();
      auto bytes = readOperatorBytes(path, NATIVE_TOKENIZER_MAX_BYTES);
      current();
      return bytes;
    };
  }
  const NativeStoredModelHandleOutput output{handlePath, *fileProtection};
  const auto publication = nativePublishStoredPreparedModel(*owner->keyChain,
    serviceUser->getName(), ndn::Name(repository.repoNode), legacyJournalPrefix, loadCatalog,
    spec.catalogConfigurationJson, io, statePath, !legacyJournalPrefix.empty(), &output,
    loadTokenizer);
  current();

  NativeStoredModelPreparationReceipt receipt;
  receipt.producer = publication.handle.producer;
  receipt.repository = publication.handle.repository;
  receipt.rootName = publication.handle.rootName;
  receipt.rootWireDigest = publication.handle.rootWireDigest;
  receipt.sourceBytes = publication.sourceBytes;
  receipt.wireBytes = publication.wireBytes;
  receipt.packetGroups = publication.packetGroups;
  receipt.objectCount = publication.objectCount;
  return receipt;
}

PreparedModel
User::openStoredModelImpl(detail::StoredModelPreparationOperation& operation,
  const std::string& modelKey,
  const std::filesystem::path& privateHandleFile,
  const ndnsf_distributed_repo::RepoArtifactTarget& repository) const
{
  if (privateHandleFile.empty())
    throw DiError("INVALID_STORED_MODEL_OPEN", "local", "stored-model-open",
                  "stored model open requires a private handle file");
  const auto state = operation.state;
  const auto& frozen = operation.frozen;
  const auto& owner = operation.owner;
  const auto& cache = operation.cache;
  const auto deadline = operation.deadline;
  NativeStoredModelHandle loadedHandle;
  try {
    // Any generation still in the ring can be opened, which is what a rotation must allow.
    loadedHandle = nativeOpenStoredModelHandle(privateHandleFile,
                                               nativeFileKeyResolverFromKeyRing());
    nativeValidateModelRepositoryTarget(repository, loadedHandle.producer);
    if (ndn::Name(repository.repoNode) != loadedHandle.repository)
      throw DiError("STORED_MODEL_REPOSITORY_MISMATCH", "local", "stored-model-open",
                    "configured Repo route differs from the pinned model handle");
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw DiError("STORED_MODEL_HANDLE_INVALID", "local", "stored-model-open", error.what());
  }
  auto handle = std::make_shared<const NativeStoredModelHandle>(std::move(loadedHandle));

  const auto current = [state, owner, deadline] {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->phase != detail::RuntimeState::Phase::Open || state->coreOwner != owner ||
        owner->closed.load(std::memory_order_acquire) ||
        owner->ioFailed.load(std::memory_order_acquire))
      throw DiError("STORED_MODEL_OPEN_CANCELLED", "local", "stored-model-open",
                    "Runtime owner closed or Core failed");
    if (std::chrono::steady_clock::now() >= deadline)
      throw DiError("PREPARATION_TIMEOUT", "local", "stored-model-open", "read deadline expired");
  };

  ensureRuntimeCoreTransport(state);
  std::shared_ptr<ndn_service_framework::ServiceUser> serviceUser;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->phase != detail::RuntimeState::Phase::Open || state->coreOwner != owner ||
        !state->coreUser)
      throw DiError("RUNTIME_CLOSED", "local", "stored-model-open",
                    "Runtime Core User is unavailable");
    serviceUser = state->coreUser;
  }
  if (serviceUser->isOnIoThread())
    throw DiError("WOULD_DEADLOCK", "local", "stored-model-open",
                  "blocking stored model open cannot run on the Face thread");
  current();

  auto spec = preparationSpec(frozen, modelKey);
  spec.loadSource = {};
  spec.sourceFreeStoredModel = true;
  spec.storedModelHandle = handle;
  auto canonicalRepository = repository;
  canonicalRepository.repoNode = ndn::Name(repository.repoNode).toUri();
  canonicalRepository.providerIdentity = ndn::Name(repository.providerIdentity).toUri();
  canonicalRepository.servicePrefix = ndn::Name(repository.servicePrefix).toUri();
  spec.storedRepositoryTarget =
    std::make_shared<const ndnsf_distributed_repo::RepoArtifactTarget>(
      std::move(canonicalRepository));
  spec.runtimeBinding = state->runtimeBinding;
  const auto acquireOperationLifetime = [weakOwner =
    std::weak_ptr<detail::CoreRuntimeOwner>(owner)] {
    auto currentOwner = weakOwner.lock();
    if (!currentOwner)
      throw std::runtime_error("MODEL_REPO_CORE_OWNER_UNAVAILABLE");
    return detail::makeCoreIoOperationLifetime(std::move(currentOwner));
  };
  auto io = nativeStoredModelRepositoryIo(serviceUser, repository, deadline, current, false,
                                         acquireOperationLifetime);
  spec.loadStoredModel = [handle, io, configuration = spec.catalogConfigurationJson] (
    const PreparationSpec& currentSpec, std::chrono::steady_clock::time_point jobDeadline) {
    NativeAssemblyControl control{
      jobDeadline,
      [cancelled = currentSpec.cancelled, jobDeadline] {
        if (cancelled && cancelled())
          throw std::runtime_error("DI_NATIVE_PREPARATION_CANCELLED");
        if (std::chrono::steady_clock::now() >= jobDeadline)
          throw std::runtime_error("DI_NATIVE_PREPARATION_TIMEOUT");
      },
      currentSpec.maxSourceBytes,
      currentSpec.maxAssembledBytes};
    return nativeOpenStoredPreparedModel(*handle, io, control,
      nativeStoredCatalogReadLimit(configuration.size()), configuration);
  };
  spec.clientFactory = [state = state] (
    const std::shared_ptr<const PreparedModelPackage>& package) {
    return makeRuntimeClient(state, package);
  };
  spec.dispatch = [owner] (std::function<void()> task) {
    auto operation = owner->operationRuntime->acquire();
    owner->operationRuntime->post(operation, std::move(task));
  };
  spec.schedule = [owner] (std::chrono::steady_clock::time_point when,
                           std::function<void()> task) {
    auto operation = owner->operationRuntime->acquire();
    return owner->operationRuntime->scheduleAt(operation, when, std::move(task));
  };
  spec.cancelled = [state = state] {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->phase != detail::RuntimeState::Phase::Open;
  };
  spec.acquireCommit = [state = state] (std::chrono::steady_clock::time_point until) {
    using Guard = std::unique_lock<std::mutex>;
    auto guard = std::make_shared<Guard>(state->mutex, std::defer_lock);
    while (!guard->try_lock()) {
      if (std::chrono::steady_clock::now() >= until)
        return std::shared_ptr<void>{};
      std::this_thread::yield();
    }
    if (state->phase != detail::RuntimeState::Phase::Open)
      return std::shared_ptr<void>{};
    return std::shared_ptr<void>(guard, static_cast<void*>(guard.get()));
  };

  try {
    current();
    auto prepared = cache->prepare(spec, CachePolicy::UseOrFetch, operation.remaining());
    current();
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->phase != detail::RuntimeState::Phase::Open)
        throw DiError("RUNTIME_CLOSED", "local", "stored-model-open",
                      "Runtime closed before stored package could be returned");
    }
    return prepared;
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPreparationError(error);
  }
}

NativeStoredModelPreparationReceipt
User::publishStoredModel(const std::string& modelKey,
  const ndnsf_distributed_repo::RepoArtifactTarget& repository,
  const std::filesystem::path& preparationState,
  const std::filesystem::path& privateHandleFile, Milliseconds timeout) const
{
  detail::StoredModelPreparationOperation operation(m_state, modelKey, "publish-stored", timeout,
                                            "model-publication");
  return publishStoredModelImpl(operation, modelKey, repository, preparationState, privateHandleFile);
}

NativeStoredModelPreparationReceipt
User::publishStoredModel(const std::string& modelKey,
  const ndnsf_distributed_repo::RepoArtifactTarget& repository,
  const std::filesystem::path& preparationState,
  const std::filesystem::path& privateHandleFile, Milliseconds timeout,
  const ndn::Name& legacyJournalPrefix) const
{
  if (legacyJournalPrefix.empty())
    throw DiError("LEGACY_JOURNAL_PREFIX_REQUIRED", "local", "model-publication",
                  "legacy journal import requires the original publication prefix");
  detail::StoredModelPreparationOperation operation(m_state, modelKey, "publish-stored", timeout,
                                            "model-publication");
  return publishStoredModelImpl(operation, modelKey, repository, preparationState,
                                privateHandleFile, legacyJournalPrefix);
}

PreparedModel
User::prepareStoredModel(const std::string& modelKey,
  const ndnsf_distributed_repo::RepoArtifactTarget& repository,
  const std::filesystem::path& preparationState,
  const std::filesystem::path& privateHandleFile, Milliseconds timeout) const
{
  detail::StoredModelPreparationOperation operation(m_state, modelKey, "source", timeout,
                                            "model-preparation");
  const auto paths = detail::storedModelPrivatePaths(preparationState, privateHandleFile);
  std::error_code error;
  const auto status = std::filesystem::symlink_status(paths.second, error);
  if (status.type() == std::filesystem::file_type::not_found &&
      (!error || error == std::errc::no_such_file_or_directory)) {
    (void)publishStoredModelImpl(operation, modelKey, repository, paths.first, paths.second);
  }
  else if (error) {
    throw DiError("STORED_MODEL_HANDLE_INVALID", "local", "stored-model-open", error.message());
  }
  // Presence only selects the read path. The opener performs all current admission;
  // an invalid handle or a disappearance race must never become a publication retry.
  return openStoredModelImpl(operation, modelKey, paths.second, repository);
}

PreparedModel
User::openStoredModel(const std::string& modelKey,
  const std::filesystem::path& privateHandleFile,
  const ndnsf_distributed_repo::RepoArtifactTarget& repository, Milliseconds timeout) const
{
  detail::StoredModelPreparationOperation operation(m_state, modelKey, "stored", timeout,
                                            "stored-model-open");
  return openStoredModelImpl(operation, modelKey, privateHandleFile, repository);
}

PreparedModel User::prepare(const std::string& modelKey, const PrepareOptions& options) const
{
  logSpec220PreparationStage("begin");
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "User has no Runtime state");
  std::shared_ptr<ModelPreparationCache> cache;
  FrozenConfig frozen;
  detail::PreparationTicket ticket(m_state);
  // Check the Core executor before taking the Runtime mutex.  A worker-thread
  // caller must fail immediately even if another thread is closing the state.
  if (m_state->coreOwner && m_state->coreOwner->operationRuntime &&
      m_state->coreOwner->operationRuntime->isWorkerThread())
    throw DiError("WOULD_DEADLOCK", "local", "preparation",
                  "blocking preparation from Core worker would deadlock");
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (m_state->phase != detail::RuntimeState::Phase::Open)
      throw DiError("RUNTIME_CLOSED", "local", "preparation", "Runtime is closed");
    const auto found = m_state->models.find(modelKey);
    if (found == m_state->models.end())
      throw DiError("MODEL_NOT_FOUND", "local", "preparation", "registered model key is unknown");
    cache = m_state->preparationCache;
    frozen = found->second;
    if (frozen.modelInputMode != "source")
      throw DiError("MODEL_INPUT_MODE_MISMATCH", "local", "preparation",
                    "User::prepare is available only in source mode");
    ++m_state->inFlight;
    m_state->preparationInFlight.fetch_add(1, std::memory_order_acq_rel);
    ticket.armed = true;
  }
  logSpec220PreparationStage("runtime-state-captured");
  if (!cache)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "preparation owner is unavailable");
  return prepareWithSpec(frozen, modelKey, cache, options);
}

PreparedModel
User::prepareWithSpec(const FrozenConfig& frozen, const std::string& modelKey,
                      const std::shared_ptr<ModelPreparationCache>& cache,
                      const PrepareOptions& options,
                      const TrainingPreparedBinding* trainingBinding,
                      const std::string& trainingBindingDigest) const
{
  auto spec = preparationSpec(frozen, modelKey, m_state->config.repositorySourceLoader,
                              m_state->config.repositorySourceProvider,
                              m_state->config.repositoryArtifactPublisher);
  logSpec220PreparationStage("spec-built");
  spec.runtimeBinding = m_state->runtimeBinding;
  if (trainingBinding) {
    spec.trainingBinding = *trainingBinding;
    spec.trainingBindingDigest = trainingBindingDigest;
  }
  if (m_state->config.repositorySourceProvider) {
    const auto provider = m_state->config.repositorySourceProvider;
    spec.lookupPrepared = [provider, state = m_state](const PreparationSpec& current,
                                      std::chrono::steady_clock::time_point deadline) {
      return provider->lookupPrepared(preparedLookupRequest(state, current, deadline));
    };
    spec.rememberPrepared = [provider, state = m_state](const PreparationSpec& current,
      const NativePreparedCanonicalPublication& publication,
      std::chrono::steady_clock::time_point deadline) {
      provider->rememberPrepared(preparedLookupRequest(state, current, deadline), publication);
    };
  }
  const auto publicationServiceName = spec.publicationServiceName;
  spec.preparePublication = [state = m_state, modelKey, publicationServiceName](
    const NativeCanonicalPreparationCatalog& catalog, const NativeInspectedModel& model,
    const NativeRequestControl& control) {
    if (state->config.repositoryArtifactPublisher) {
      const auto source = catalog.sourceRefFor(model.descriptor);
      return state->config.repositoryArtifactPublisher->publish(
        modelKey, publicationServiceName, model, *source,
        catalog.publicationFor(model.descriptor), control);
    }
    ensureRuntimeCoreTransport(state);
    std::shared_ptr<ndn_service_framework::ServiceUser> user;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      user = state->coreUser;
    }
    return catalog.preparePublication(user, publicationServiceName, model.descriptor, control);
  };
  spec.rollbackPublication = [state = m_state](const NativePreparedCanonicalPublication& publication) {
    if (!publication.rollbackOwned)
      return;
    if (state->config.repositoryArtifactPublisher) {
      state->config.repositoryArtifactPublisher->rollback(publication);
      return;
    }
    std::shared_ptr<ndn_service_framework::ServiceUser> user;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      user = state->coreUser;
    }
    if (!user)
      return;
    std::vector<ndn_service_framework::LargeDataPublishResult> rollbacks;
    const auto addData = [&publication](auto& rollback) {
      rollback.fileBacked = !publication.servingLeases.empty();
      rollback.rollbackDataNames = publication.rollbackDataNames;
      if (!publication.sourceDataName.empty())
        rollback.rollbackDataNames.push_back(publication.sourceDataName);
      if (!publication.initializerDataName.empty())
        rollback.rollbackDataNames.push_back(publication.initializerDataName);
    };
    for (const auto& reference : publication.rollbackKeyReferences) {
      ndn_service_framework::LargeDataPublishResult rollback;
      rollback.success = true;
      rollback.encryptedDataName = ndn::Name(publication.rootDataName);
      addData(rollback);
      rollback.rollbackKeyId = reference.keyId;
      rollback.rollbackServiceName = reference.serviceName;
      rollbacks.push_back(std::move(rollback));
    }
    if (rollbacks.empty()) {
      ndn_service_framework::LargeDataPublishResult rollback;
      rollback.success = true;
      rollback.encryptedDataName = ndn::Name(publication.rootDataName);
      addData(rollback);
      rollbacks.push_back(std::move(rollback));
    }
    user->abortLargeDataPublications(rollbacks);
  };
  spec.clientFactory = [state = m_state](
    const std::shared_ptr<const PreparedModelPackage>& package) {
    return makeRuntimeClient(state, package);
  };
  auto owner = m_state->coreOwner;
  spec.dispatch = [owner](std::function<void()> task) {
    auto ticket = owner->operationRuntime->acquire();
    owner->operationRuntime->post(ticket, std::move(task));
  };
  spec.schedule = [owner](std::chrono::steady_clock::time_point deadline,
                          std::function<void()> task) {
    auto ticket = owner->operationRuntime->acquire();
    return owner->operationRuntime->scheduleAt(ticket, deadline, std::move(task));
  };
  spec.cancelled = [state = m_state] {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->phase != detail::RuntimeState::Phase::Open;
  };
  spec.acquireCommit = [state = m_state](std::chrono::steady_clock::time_point deadline) {
    using Guard = std::unique_lock<std::mutex>;
    auto guard = std::make_shared<Guard>(state->mutex, std::defer_lock);
    while (!guard->try_lock()) {
      if (std::chrono::steady_clock::now() >= deadline)
        return std::shared_ptr<void>{};
      std::this_thread::yield();
    }
    if (state->phase != detail::RuntimeState::Phase::Open)
      return std::shared_ptr<void>{};
    return std::shared_ptr<void>(guard, static_cast<void*>(guard.get()));
  };
  try {
    logSpec220PreparationStage("cache-prepare.begin");
    auto prepared = cache->prepare(spec, options.cache, options.timeout);
    logSpec220PreparationStage("cache-prepare.complete");
    {
      std::lock_guard<std::mutex> lock(m_state->mutex);
      if (m_state->phase != detail::RuntimeState::Phase::Open)
        throw DiError("RUNTIME_CLOSED", "local", "preparation",
                      "Runtime closed before preparation could be returned");
    }
    logSpec220PreparationStage("complete");
    return prepared;
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPreparationError(error);
  }
}

PreparedModel
User::prepareOnnx(const std::filesystem::path& source, const PrepareOptions& options) const
{
  logSpec220PreparationStage("onnx-begin");
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "User has no Runtime state");
  if (m_state->coreOwner && m_state->coreOwner->operationRuntime &&
      m_state->coreOwner->operationRuntime->isWorkerThread())
    throw DiError("WOULD_DEADLOCK", "local", "preparation",
                  "blocking preparation from Core worker would deadlock");
  if (!source.is_absolute() || !std::filesystem::is_regular_file(source))
    throw DiError("ONNX_SOURCE_PATH", "local", "preparation",
                  "prepareOnnx requires an absolute regular ONNX source");
  const auto deadline = std::chrono::steady_clock::now() + options.timeout;
  detail::PreparationTicket ticket(m_state);
  detail::FrozenConfig templateFrozen;
  std::shared_ptr<ModelPreparationCache> cache;
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (m_state->phase != detail::RuntimeState::Phase::Open)
      throw DiError("RUNTIME_CLOSED", "local", "preparation", "Runtime is closed");
    if (m_state->models.empty())
      throw DiError("ONNX_TEMPLATE_MISSING", "local", "preparation",
                    "prepareOnnx needs one registered source-model template");
    templateFrozen = m_state->models.begin()->second;
    cache = m_state->preparationCache;
    if (templateFrozen.modelInputMode != "source")
      throw DiError("MODEL_INPUT_MODE_MISMATCH", "local", "preparation",
                    "prepareOnnx is available only in source mode");
    ++m_state->inFlight;
    m_state->preparationInFlight.fetch_add(1, std::memory_order_acq_rel);
    ticket.armed = true;
  }
  if (!cache)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "preparation owner is unavailable");
  const auto templateRoot = nativeParseJson(templateFrozen.canonicalJson);
  const auto& limits = templateRoot.at("limits");
  const auto maxSource = limits.at("max_source_bytes").get<std::uint64_t>();
  const auto maxAssembled = limits.at("max_assembled_bytes").get<std::uint64_t>();
  const NativeAssemblyControl control{deadline, [state = m_state, deadline] {
    if (std::chrono::steady_clock::now() >= deadline)
      throw DiError("PREPARATION_TIMEOUT", "local", "preparation",
                    "prepareOnnx inspection deadline expired");
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->phase != detail::RuntimeState::Phase::Open)
      throw DiError("RUNTIME_CLOSED", "local", "preparation",
                    "Runtime closed during prepareOnnx inspection");
  }, maxSource, maxAssembled};
  const auto model = inspectAutomaticOnnxModel({source}, control);
  const auto& materialDigest = model.opened.externalFiles.empty()
    ? model.opened.modelDigest : model.opened.sourceDigest;
  AutomaticOnnxCatalogSpec catalogSpec;
  catalogSpec.sourceFile = source.string();
  catalogSpec.dataName = "/NDNSF/DI/ONNX/" + materialDigest.substr(7, 16);
  catalogSpec.modelManifestDigest = nativePlanningDigest(
    "automatic-onnx-manifest:" + materialDigest);
  catalogSpec.artifactProfileDigest = nativePlanningDigest("automatic-onnx-profile:v1");
  const auto normalizationRevision = onnxInitializerNormalizationRevision(
    model.opened.source, control);
  catalogSpec.assemblerDescriptorDigest = normalizationRevision == 2
    ? "sha256:5291ee00f425c59605f72e26c9b27a73aca43b976421218515fc1a38085c7a89"
    : nativePlanningDigest("automatic-onnx-assembler:v1");
  if (model.opened.externalFiles.size() == 1 &&
      model.opened.externalFiles.front().location.find('/') == std::string::npos) {
    const auto& external = model.opened.externalFiles.front();
    const auto initializerPath =
      (source.parent_path() / external.location).lexically_normal();
    catalogSpec.initializerFile = initializerPath.string();
    catalogSpec.initializerDigest = nativeCanonicalInitializerDigest(model.opened.source, control);
  }
  catalogSpec.maxSourceBytes = maxSource;
  catalogSpec.maxAssembledBytes = maxAssembled;
  const auto& templateCatalog = templateRoot.at("catalog");
  catalogSpec.maxNodes = templateCatalog.at("recipe").value("max_nodes", catalogSpec.maxNodes);
  catalogSpec.maxPayloadBytes = templateCatalog.value("max_payload_bytes", catalogSpec.maxPayloadBytes);
  auto derived = templateFrozen;
  auto root = templateRoot;
  root["catalog"] = automaticOnnxCatalogJson(model, catalogSpec, control);
  derived.canonicalJson = nativeCanonicalJson(root);
  derived.configurationDigest = nativePlanningDigest(derived.canonicalJson);
  const auto key = "onnx-" + materialDigest.substr(7, 16);
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
    deadline - std::chrono::steady_clock::now());
  if (remaining.count() <= 0)
    throw DiError("PREPARATION_TIMEOUT", "local", "preparation",
                  "prepareOnnx deadline expired before preparation");
  auto adjusted = options;
  adjusted.timeout = remaining;
  logSpec220PreparationStage("onnx-derived");
  return prepareWithSpec(derived, key, cache, adjusted);
}

PreparedModel
User::prepareTraining(const TrainingProgram& program, const PrepareOptions& options) const
{
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "User has no Runtime state");
  if (m_state->coreOwner && m_state->coreOwner->operationRuntime &&
      m_state->coreOwner->operationRuntime->isWorkerThread())
    throw DiError("WOULD_DEADLOCK", "local", "preparation",
                  "blocking preparation from Core worker would deadlock");
  if (program.trainingModelKey().empty() || program.predictionModelKey().empty())
    throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation",
                  "training program requires training and prediction model keys");
  if (options.timeout.count() <= 0)
    throw DiError("INVALID_ARGUMENT", "local", "preparation",
                  "preparation timeout must be positive");
  const auto deadline = std::chrono::steady_clock::now() + options.timeout;

  FrozenConfig trainingFrozen;
  FrozenConfig predictionFrozen;
  std::shared_ptr<ModelPreparationCache> cache;
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (m_state->phase != detail::RuntimeState::Phase::Open)
      throw DiError("RUNTIME_CLOSED", "local", "preparation", "Runtime is closed");
    const auto training = m_state->models.find(program.trainingModelKey());
    if (training == m_state->models.end())
      throw DiError("MODEL_NOT_FOUND", "local", "preparation",
                    "training model key is not registered");
    const auto prediction = m_state->models.find(program.predictionModelKey());
    if (prediction == m_state->models.end())
      throw DiError("MODEL_NOT_FOUND", "local", "preparation",
                    "prediction model key is not registered");
    trainingFrozen = training->second;
    predictionFrozen = prediction->second;
    cache = m_state->preparationCache;
  }
  if (!cache)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "preparation owner is unavailable");
  const auto trainingRoot = nativeParseJson(trainingFrozen.canonicalJson);
  const auto predictionRoot = nativeParseJson(predictionFrozen.canonicalJson);
  const auto trainingCatalogJson = nativeCanonicalJson(trainingRoot.at("catalog"));
  const auto predictionCatalogJson = nativeCanonicalJson(predictionRoot.at("catalog"));
  try {
    validateTrainingSourceCatalogJson(trainingCatalogJson);
    validateTrainingSourceCatalogJson(predictionCatalogJson);
  }
  catch (const std::invalid_argument& error) {
    throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation", error.what());
  }
  if (trainingFrozen.modelInputMode != "source" ||
      predictionFrozen.modelInputMode != "source")
    throw DiError("MODEL_INPUT_MODE_MISMATCH", "local", "preparation",
                  "training preparation is available only in source mode");

  // Validate the registered sources against the program before publishing a
  // package: trainable ports, gradients, inline frozen-base bytes and the
  // paired prediction graph's shared frozen base and parameter mapping.
  auto trainingSpec = preparationSpec(trainingFrozen, program.trainingModelKey(),
                                      m_state->config.repositorySourceLoader,
                                      m_state->config.repositorySourceProvider,
                                      m_state->config.repositoryArtifactPublisher);
  auto predictionSpec = preparationSpec(predictionFrozen, program.predictionModelKey(),
                                        m_state->config.repositorySourceLoader,
                                        m_state->config.repositorySourceProvider,
                                        m_state->config.repositoryArtifactPublisher);
  const auto trainingControl = NativeAssemblyControl{deadline,
    [state = m_state, deadline] {
      if (std::chrono::steady_clock::now() >= deadline)
        throw DiError("PREPARATION_TIMEOUT", "local", "preparation",
                      "training validation deadline expired");
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->phase != detail::RuntimeState::Phase::Open)
        throw DiError("RUNTIME_CLOSED", "local", "preparation",
                      "Runtime closed during training validation");
    }, trainingSpec.maxSourceBytes, trainingSpec.maxAssembledBytes};
  std::string frozenBaseDigest;
  std::string trainingSourceDigest;
  std::string predictionSourceDigest;
  std::string trainingGraphDigest;
  std::string predictionGraphDigest;
  try {
    if (!trainingSpec.loadSource || !predictionSpec.loadSource)
      throw DiError("PREPARATION_SOURCE_UNAVAILABLE", "local", "preparation",
                    "training source loader is unavailable");
    const auto trainingSource = trainingSpec.loadSource(trainingSpec, deadline);
    trainingControl.requireActive();
    const auto predictionSource = predictionSpec.loadSource(predictionSpec, deadline);
    trainingControl.requireActive();
    trainingSourceDigest = nativePlanningDigest(trainingSource.modelBytes.data(),
                                                trainingSource.modelBytes.size());
    predictionSourceDigest = nativePlanningDigest(predictionSource.modelBytes.data(),
                                                  predictionSource.modelBytes.size());
    frozenBaseDigest = program.validateSource(trainingSource.modelBytes,
                                              &predictionSource.modelBytes);
    trainingGraphDigest = canonicalOnnxSourceIdentity(trainingSource, trainingControl).graphDigest;
    predictionGraphDigest = canonicalOnnxSourceIdentity(predictionSource,
                                                        trainingControl).graphDigest;
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation", error.what());
  }

  // Bind the program, initial values and layout into the immutable package and
  // its cache identity.  Changing initial values, target layer, scaling or ports
  // therefore cannot hit a stale training package.
  // The sealed frozen-base digest is computed from the actual source and is the
  // authority a Provider checks; the program's own pinned value stays part of
  // the program identity, which the binding keeps exactly as the caller built it.
  TrainingPreparedBinding binding;
  binding.programDigest = program.digest();
  binding.layoutDigest = program.layoutDigest();
  binding.initializerDigest = program.initializerDigest();
  binding.frozenBaseDigest = frozenBaseDigest;
  binding.trainingModelKey = program.trainingModelKey();
  binding.trainingSourceDigest = trainingSourceDigest;
  binding.trainingGraphDigest = trainingGraphDigest;
  binding.predictionModelKey = program.predictionModelKey();
  binding.predictionSourceDigest = predictionSourceDigest;
  binding.predictionGraphDigest = predictionGraphDigest;
  binding.inputPorts.reserve(program.layout().inputs.size() + program.layout().parameters.size());
  for (const auto& input : program.layout().inputs) binding.inputPorts.push_back(input.name);
  for (const auto& parameter : program.layout().parameters)
    binding.inputPorts.push_back(parameter.name);
  binding.outputPorts = program.layout().outputNames;
  for (const auto& input : program.layout().predictionInputs)
    binding.predictionInputPorts.push_back(input.name);
  for (const auto& parameter : program.layout().parameters)
    binding.predictionInputPorts.push_back(parameter.name);
  binding.predictionOutputPorts = program.layout().predictionOutputNames;
  binding.initialValues = program.initialValues();
  binding.frozenInitializers = program.layout().frozenInitializers;
  binding.programCanonicalJson = program.canonicalJson();
  // A training request delivers this encoding and the Provider rebuilds the
  // program from it, so a non-round-tripping program must fail at preparation
  // instead of at the first request.
  try {
    const auto rebuilt = TrainingProgram::fromCanonicalJson(binding.programCanonicalJson);
    if (rebuilt.digest() != binding.programDigest)
      throw std::invalid_argument("training program encoding does not round-trip its digest");
    if (rebuilt.layoutDigest() != binding.layoutDigest)
      throw std::invalid_argument("training program encoding does not round-trip its layout digest");
    if (rebuilt.initializerDigest() != binding.initializerDigest)
      throw std::invalid_argument("training program encoding does not round-trip its initializer digest");

  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation", error.what());
  }
  const auto bindingDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-training-binding-v1"},
    {"program_digest", binding.programDigest}, {"layout_digest", binding.layoutDigest},
    {"program_canonical_json_digest", nativePlanningDigest(binding.programCanonicalJson)},
    {"initializer_digest", binding.initializerDigest},
    {"frozen_base_digest", binding.frozenBaseDigest},
    {"training_model_key", binding.trainingModelKey},
    {"training_source_digest", binding.trainingSourceDigest},
    {"training_graph_digest", binding.trainingGraphDigest},
    {"prediction_model_key", binding.predictionModelKey},
    {"prediction_source_digest", binding.predictionSourceDigest},
    {"prediction_graph_digest", binding.predictionGraphDigest},
    {"input_ports", binding.inputPorts}, {"output_ports", binding.outputPorts},
    {"prediction_input_ports", binding.predictionInputPorts},
    {"prediction_output_ports", binding.predictionOutputPorts},
    {"frozen_initializers", binding.frozenInitializers}}));

  auto adjusted = options;
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
    deadline - std::chrono::steady_clock::now());
  if (remaining.count() <= 0)
    throw DiError("PREPARATION_TIMEOUT", "local", "preparation",
                  "training preparation deadline expired before preparation");
  adjusted.timeout = remaining;
  auto prepared = [&]() {
    try {
      return prepareWithSpec(trainingFrozen, program.trainingModelKey(), cache, adjusted,
                             &binding, bindingDigest);
    }
    catch (const DiError& error) {
      if (error.code() == "INVALID_ARGUMENT" || error.code() == "INVALID_RUNTIME_CONFIGURATION")
        throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation", error.what());
      throw;
    }
  }();
  // Recheck the maintained FULL catalog ports against the program and confirm
  // the package carries the exact binding digest created above.
  const auto& package = prepared.m_package;
  if (!package || !package->trainingBinding ||
      package->trainingBinding->programDigest != binding.programDigest ||
      package->trainingBinding->layoutDigest != binding.layoutDigest)
    throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation",
                  "prepared training package lost its program binding");
  const auto& catalog = package->catalog;
  if (!catalog.planningCache || catalog.planningCache->candidates.size() != 1 ||
      catalog.planningCache->candidates.front().roles.size() != 1)
    throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation",
                  "training requires exactly one ONNX_SOURCE FULL role");
  const auto& candidate = catalog.planningCache->candidates.front();
  const auto& role = candidate.roles.front();
  if (role.expectedInputs.empty() || role.expectedOutputs.empty())
    throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation",
                  "training role has no source ports");
  // The maintained FULL plan must preserve every training input and output.
  const auto portsCover = [&] (const std::vector<NativeAssemblyTensorContractV3>& expected,
                               const std::vector<std::string>& declared) {
    if (expected.size() != declared.size())
      return false;
    for (const auto& name : declared) {
      if (std::none_of(expected.begin(), expected.end(),
                       [&name] (const auto& port) { return port.name == name; }))
        return false;
    }
    return true;
  };
  if (candidate.candidate.executionPlan.steps.size() != 1 ||
      !portsCover(role.expectedInputs, binding.inputPorts) ||
      !portsCover(role.expectedOutputs, binding.outputPorts))
    throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation",
                  "ONNX_SOURCE FULL plan did not preserve the training ports");
  if (catalog.model.canonicalGraphDigest != binding.trainingGraphDigest)
    throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation",
                  "prepared training graph differs from the validated source");
  try {
    program.validate(catalog.model);
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_PROGRAM", "local", "preparation", error.what());
  }
  return prepared;
}

PreparationHandle User::prepareAsync(const std::string& modelKey,
                                     const PrepareOptions& options) const
{
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "User has no Runtime state");
  std::shared_ptr<ModelPreparationCache> cache;
  FrozenConfig frozen;
  auto ticket = std::make_shared<detail::PreparationTicket>(m_state);
  {
    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (m_state->phase != detail::RuntimeState::Phase::Open)
      throw DiError("RUNTIME_CLOSED", "local", "preparation", "Runtime is closed");
    const auto found = m_state->models.find(modelKey);
    if (found == m_state->models.end())
      throw DiError("MODEL_NOT_FOUND", "local", "preparation", "registered model key is unknown");
    cache = m_state->preparationCache;
    frozen = found->second;
    if (frozen.modelInputMode != "source")
      throw DiError("MODEL_INPUT_MODE_MISMATCH", "local", "preparation",
                    "User::prepareAsync is available only in source mode");
    ++m_state->inFlight;
    m_state->preparationInFlight.fetch_add(1, std::memory_order_acq_rel);
    ticket->armed = true;
  }
  if (!cache)
    throw DiError("RUNTIME_CLOSED", "local", "preparation", "preparation owner is unavailable");
  auto spec = preparationSpec(frozen, modelKey, m_state->config.repositorySourceLoader,
                              m_state->config.repositorySourceProvider,
                              m_state->config.repositoryArtifactPublisher);
  spec.runtimeBinding = m_state->runtimeBinding;
  if (m_state->config.repositorySourceProvider) {
    const auto provider = m_state->config.repositorySourceProvider;
    spec.lookupPrepared = [provider, state = m_state](const PreparationSpec& current,
                                      std::chrono::steady_clock::time_point deadline) {
      return provider->lookupPrepared(preparedLookupRequest(state, current, deadline));
    };
    spec.rememberPrepared = [provider, state = m_state](const PreparationSpec& current,
      const NativePreparedCanonicalPublication& publication,
      std::chrono::steady_clock::time_point deadline) {
      provider->rememberPrepared(preparedLookupRequest(state, current, deadline), publication);
    };
  }
  const auto publicationServiceName = spec.publicationServiceName;
  spec.preparePublication = [state = m_state, modelKey, publicationServiceName](
    const NativeCanonicalPreparationCatalog& catalog, const NativeInspectedModel& model,
    const NativeRequestControl& control) {
    if (state->config.repositoryArtifactPublisher) {
      const auto source = catalog.sourceRefFor(model.descriptor);
      return state->config.repositoryArtifactPublisher->publish(
        modelKey, publicationServiceName, model, *source,
        catalog.publicationFor(model.descriptor), control);
    }
    ensureRuntimeCoreTransport(state);
    std::shared_ptr<ndn_service_framework::ServiceUser> user;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      user = state->coreUser;
    }
    return catalog.preparePublication(user, publicationServiceName, model.descriptor, control);
  };
  spec.rollbackPublication = [state = m_state](const NativePreparedCanonicalPublication& publication) {
    if (!publication.rollbackOwned)
      return;
    if (state->config.repositoryArtifactPublisher) {
      state->config.repositoryArtifactPublisher->rollback(publication);
      return;
    }
    std::shared_ptr<ndn_service_framework::ServiceUser> user;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      user = state->coreUser;
    }
    if (!user)
      return;
    std::vector<ndn_service_framework::LargeDataPublishResult> rollbacks;
    const auto addData = [&publication](auto& rollback) {
      rollback.fileBacked = !publication.servingLeases.empty();
      rollback.rollbackDataNames = publication.rollbackDataNames;
      if (!publication.sourceDataName.empty())
        rollback.rollbackDataNames.push_back(publication.sourceDataName);
      if (!publication.initializerDataName.empty())
        rollback.rollbackDataNames.push_back(publication.initializerDataName);
    };
    for (const auto& reference : publication.rollbackKeyReferences) {
      ndn_service_framework::LargeDataPublishResult rollback;
      rollback.success = true;
      rollback.encryptedDataName = ndn::Name(publication.rootDataName);
      addData(rollback);
      rollback.rollbackKeyId = reference.keyId;
      rollback.rollbackServiceName = reference.serviceName;
      rollbacks.push_back(std::move(rollback));
    }
    if (rollbacks.empty()) {
      ndn_service_framework::LargeDataPublishResult rollback;
      rollback.success = true;
      rollback.encryptedDataName = ndn::Name(publication.rootDataName);
      addData(rollback);
      rollbacks.push_back(std::move(rollback));
    }
    user->abortLargeDataPublications(rollbacks);
  };
  spec.clientFactory = [state = m_state](
    const std::shared_ptr<const PreparedModelPackage>& package) {
    return makeRuntimeClient(state, package);
  };
  auto owner = m_state->coreOwner;
  spec.dispatch = [owner](std::function<void()> task) {
    auto operationTicket = owner->operationRuntime->acquire();
    owner->operationRuntime->post(operationTicket, std::move(task));
  };
  spec.schedule = [owner](std::chrono::steady_clock::time_point deadline,
                          std::function<void()> task) {
    auto operationTicket = owner->operationRuntime->acquire();
    return owner->operationRuntime->scheduleAt(operationTicket, deadline, std::move(task));
  };
  spec.cancelled = [state = m_state] {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->phase != detail::RuntimeState::Phase::Open;
  };
  spec.acquireCommit = [state = m_state](std::chrono::steady_clock::time_point deadline) {
    using Guard = std::unique_lock<std::mutex>;
    auto guard = std::make_shared<Guard>(state->mutex, std::defer_lock);
    while (!guard->try_lock()) {
      if (std::chrono::steady_clock::now() >= deadline)
        return std::shared_ptr<void>{};
      std::this_thread::yield();
    }
    if (state->phase != detail::RuntimeState::Phase::Open)
      return std::shared_ptr<void>{};
    return std::shared_ptr<void>(guard, static_cast<void*>(guard.get()));
  };
  auto ticketBox = std::make_shared<std::shared_ptr<void>>(ticket);
  spec.onTerminal = [ticketBox] { ticketBox->reset(); };
  std::shared_ptr<PreparationHandle::State> operation;
  try {
    operation = cache->prepareAsync(spec, options.cache, options.timeout);
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPreparationError(error);
  }
  operation->lifetime = std::shared_ptr<void>(ticketBox, static_cast<void*>(ticketBox.get()));
  operation->onDestroy = operation->cancel;
  operation->workerThread = [owner] {
    return owner && owner->operationRuntime && owner->operationRuntime->isWorkerThread();
  };
  auto rawResult = operation->result;
  operation->result = [rawResult](Milliseconds timeout) {
    try { return rawResult(timeout); }
    catch (const DiError&) { throw; }
    catch (const std::exception& error) { throw mapPreparationError(error); }
  };
  auto rawCompletion = operation->onCompletion;
  auto runtimeState = m_state;
  operation->onCompletion = [rawCompletion, runtimeState](PreparationCompletion callback) {
    std::lock_guard<std::mutex> lock(runtimeState->mutex);
    if (runtimeState->phase != detail::RuntimeState::Phase::Open)
      throw DiError("RUNTIME_CLOSED", "local", "preparation", "Runtime is closed");
    try {
      return rawCompletion([callback = std::move(callback)](
      std::exception_ptr error, std::optional<PreparedModel> value) mutable {
      if (error) {
        try { std::rethrow_exception(error); }
        catch (const DiError&) { }
        catch (const std::exception& source) {
          try { throw mapPreparationError(source); }
          catch (...) { error = std::current_exception(); }
        }
      }
      callback(error, std::move(value));
      });
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw mapPreparationError(error);
    }
  };
  auto rawResultAsync = operation->resultAsync;
  operation->resultAsync = [rawResultAsync, runtimeState](Milliseconds timeout,
                                             PreparationCompletion callback) {
    std::lock_guard<std::mutex> lock(runtimeState->mutex);
    if (runtimeState->phase != detail::RuntimeState::Phase::Open)
      throw DiError("RUNTIME_CLOSED", "local", "preparation", "Runtime is closed");
    try {
      return rawResultAsync(timeout, [callback = std::move(callback)](
      std::exception_ptr error, std::optional<PreparedModel> value) mutable {
      if (error) {
        try { std::rethrow_exception(error); }
        catch (const DiError&) { }
        catch (const std::exception& source) {
          try { throw mapPreparationError(source); }
          catch (...) { error = std::current_exception(); }
        }
      }
      callback(error, std::move(value));
      });
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw mapPreparationError(error);
    }
  };
  return PreparationHandle(std::move(operation));
}

Runtime::Runtime(std::shared_ptr<detail::RuntimeState> state)
  : m_state(std::move(state))
{
}

Runtime::~Runtime() noexcept
{
  if (!m_state) return;
  auto state = m_state;
  if (state->providerOnly && state->provider)
    state->provider->stop();
  {
    auto owner = state->coreOwner;
    std::unique_lock<std::mutex> ioGate;
    if (owner)
      ioGate = std::unique_lock<std::mutex>(owner->ioStopMutex);
    std::vector<std::shared_ptr<NativeInferenceClient>> clients;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->phase == detail::RuntimeState::Phase::Open)
        state->phase = detail::RuntimeState::Phase::Closing;
      state->cv.notify_all();
      clients.reserve(state->clients.size());
      for (const auto& entry : state->clients) {
        if (const auto client = entry.second.lock())
          clients.push_back(client);
      }
    }
    // The owner stop gate serializes this producer with a final stop while
    // the State mutex remains free for client completion notifiers.
    closeRuntimeClients(clients);
    if (owner && owner->operationRuntime)
      owner->operationRuntime->notifyWaiters();
    if (owner)
      owner->close();
  }
  // The owner performs an idempotent Core close.  Its destructor later
  // releases Face/keys after the IO context has stopped; User handles retain
  // this closed state until their own references are gone.
}

void detail::RuntimeTestAccess::bindProviderFixture(
  const std::shared_ptr<Runtime>& runtime,
  std::shared_ptr<ndn_service_framework::ServiceUser> user,
  std::shared_ptr<NativeAuthenticatedGrantClient> grants,
  std::shared_ptr<const NativeOfferAdmission> admission)
{
  if (!runtime || !runtime->m_state || !user || !grants || !admission)
    throw std::invalid_argument("Runtime test fixture binding is incomplete");
  std::lock_guard<std::mutex> lock(runtime->m_state->mutex);
  if (runtime->m_state->phase != detail::RuntimeState::Phase::Open)
    throw std::runtime_error("Runtime test fixture binding requires an open Runtime");
  auto owner = runtime->m_state->coreOwner;
  if (!owner || owner->ioThread.joinable() ||
      owner->ioRunning.load(std::memory_order_acquire))
    throw std::runtime_error(
      "Runtime test fixture binding must precede Core I/O start");
  const bool hasLiveClient = std::any_of(runtime->m_state->clients.begin(),
                                         runtime->m_state->clients.end(),
                                         [] (const auto& entry) {
                                           return !entry.second.expired();
                                         });
  if (runtime->m_state->preparationInFlight.load(std::memory_order_acquire) != 0 ||
      hasLiveClient)
    throw std::runtime_error(
      "Runtime test fixture binding requires no preparation or clients");
  // Runtime::open leaves production Core transport unmaterialized.  If a
  // caller reaches this hook after a future eager binding, drop all
  // state-held callbacks before releasing that ServiceUser; the owner Face
  // remains alive until the normal Core stop fence handles any queued work.
  runtime->m_state->grants.reset();
  runtime->m_state->coreUser.reset();
  for (auto& entry : runtime->m_state->models)
    entry.second.trustValidator.reset();
  owner->serviceUser.reset();
  runtime->m_state->coreUser = std::move(user);
  runtime->m_state->grants = std::move(grants);
  runtime->m_state->offerAdmission = admission;
  for (auto& entry : runtime->m_state->models)
    entry.second.offerAdmission = admission;
}

void detail::RuntimeTestAccess::bindProviderOnlyFixture(
  const std::shared_ptr<Runtime>& runtime, Provider provider)
{
  if (!runtime || !runtime->m_state || !provider.valid())
    throw std::invalid_argument("Provider-only Runtime test fixture binding is incomplete");
  std::lock_guard<std::mutex> lock(runtime->m_state->mutex);
  if (!runtime->m_state->providerOnly ||
      runtime->m_state->phase != detail::RuntimeState::Phase::Open)
    throw std::runtime_error(
      "Provider-only Runtime test fixture binding requires an open Provider Runtime");
  runtime->m_state->provider = std::make_shared<Provider>(std::move(provider));
}

void Runtime::close() noexcept
{
  if (!m_state)
    return;

  auto state = m_state;
  if (state->providerOnly && state->provider)
    state->provider->stop();
  auto owner = state->coreOwner;
  {
    std::unique_lock<std::mutex> ioGate;
    if (owner)
      ioGate = std::unique_lock<std::mutex>(owner->ioStopMutex);
    std::vector<std::shared_ptr<NativeInferenceClient>> clients;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->phase == detail::RuntimeState::Phase::Open)
        state->phase = detail::RuntimeState::Phase::Closing;
      clients.reserve(state->clients.size());
      for (const auto& entry : state->clients) {
        if (const auto client = entry.second.lock())
          clients.push_back(client);
      }
    }
    closeRuntimeClients(clients);
    if (owner && owner->operationRuntime)
      owner->operationRuntime->notifyWaiters();
    // Keep the Core operation worker alive until the caller registers its
    // drain barrier.  Runtime::close() is the non-blocking admission fence;
    // stopping the Core worker here races a subsequent drainAsync() that
    // still has to wait for NativeInferenceClient cleanup.  drain()/
    // drainAsync() close the owner after their waiter is installed, while
    // Runtime::~Runtime() remains the final close path for callers that do
    // not request an explicit drain.
  }
}

bool Runtime::drain(Milliseconds timeout) const
{
  if (timeout.count() < 0)
    throw DiError("INVALID_ARGUMENT", "local", "lifecycle",
                  "Runtime drain timeout must not be negative");
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", "lifecycle", "Runtime has no state");

  if (m_state->providerOnly) {
    {
      std::lock_guard<std::mutex> lock(m_state->mutex);
      if (m_state->phase == detail::RuntimeState::Phase::Open)
        m_state->phase = detail::RuntimeState::Phase::Closing;
    }
    const auto drained = m_state->provider ? m_state->provider->drain(timeout) : true;
    if (!drained)
      return false;
    std::lock_guard<std::mutex> lock(m_state->mutex);
    m_state->phase = detail::RuntimeState::Phase::Drained;
    return true;
  }

  auto state = m_state;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  auto owner = state->coreOwner;
  std::vector<std::shared_ptr<NativeInferenceClient>> clients;
  {
    std::unique_lock<std::mutex> ioGate;
    if (owner)
      ioGate = std::unique_lock<std::mutex>(owner->ioStopMutex);
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->phase == detail::RuntimeState::Phase::Open)
        state->phase = detail::RuntimeState::Phase::Closing;
      clients.reserve(state->clients.size());
      for (const auto& entry : state->clients) {
        if (const auto client = entry.second.lock())
          clients.push_back(client);
      }
    }
    closeRuntimeClients(clients);
    if (owner && owner->operationRuntime)
      owner->operationRuntime->notifyWaiters();
    if (owner)
      owner->close();
  }
  bool drained = true;
  for (const auto& client : clients) {
    if (!client)
      continue;
    try {
      const auto now = std::chrono::steady_clock::now();
      const auto remaining = now >= deadline ? Milliseconds(0) :
        std::chrono::duration_cast<Milliseconds>(deadline - now);
      drained = client->drain(remaining) && drained;
    }
    catch (const NativeDiError& error) {
      if (error.code() == "WOULD_DEADLOCK")
        throw DiError("WOULD_DEADLOCK", "local", "lifecycle", error.what());
      throw DiError("RUNTIME_CLOSED", "local", "lifecycle", error.what());
    }
  }
  if (owner && owner->operationRuntime) {
    try {
      const auto now = std::chrono::steady_clock::now();
      const auto remaining = now >= deadline ? Milliseconds(0) :
        std::chrono::duration_cast<Milliseconds>(deadline - now);
      drained = owner->operationRuntime->drain(remaining) && drained;
    }
    catch (const ndn_service_framework::OperationError& error) {
      if (error.code() == ndn_service_framework::OperationErrorCode::WouldDeadlock)
        throw DiError("WOULD_DEADLOCK", "local", "lifecycle", error.what());
      throw DiError("RUNTIME_CLOSED", "local", "lifecycle", error.what());
    }
  }
  if (!drained)
    return false;
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    while (state->inFlight != 0) {
      if (state->cv.wait_until(lock, deadline) == std::cv_status::timeout)
        return false;
    }
  }
  if (owner && !owner->stopIo(deadline))
    return false;
  if (owner && owner->ioFailed.load(std::memory_order_acquire))
    return false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->phase = detail::RuntimeState::Phase::Drained;
  }
  return true;
}

Subscription Runtime::drainAsync(
  Milliseconds timeout, std::function<void(std::exception_ptr, bool)> callback) const
{
  if (timeout.count() < 0)
    throw DiError("INVALID_ARGUMENT", "local", "lifecycle",
                  "Runtime drain timeout must not be negative");
  if (!callback)
    throw DiError("INVALID_ARGUMENT", "local", "lifecycle",
                  "Runtime drain callback is empty");
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", "lifecycle", "Runtime has no state");

  auto state = m_state;
  if (state->providerOnly) {
    const auto provider = state->provider;
    if (!provider)
      throw DiError("RUNTIME_CLOSED", "local", "lifecycle",
                    "Provider-only Runtime has no Provider");
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->phase == detail::RuntimeState::Phase::Open)
        state->phase = detail::RuntimeState::Phase::Closing;
    }
    auto wrapped = [state, callback = std::move(callback)](
      std::exception_ptr error, bool result) mutable {
      if (!error && result) {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->phase == detail::RuntimeState::Phase::Open ||
            state->phase == detail::RuntimeState::Phase::Closing)
          state->phase = detail::RuntimeState::Phase::Drained;
      }
      try { callback(std::move(error), result); } catch (...) {}
    };
    return provider->drainAsync(timeout, std::move(wrapped));
  }
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::shared_ptr<detail::CoreRuntimeOwner> owner;
  bool closeCore = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    owner = state->coreOwner;
    closeCore = state->phase != detail::RuntimeState::Phase::Open;
  }
  if (!owner || !owner->operationRuntime)
    throw DiError("RUNTIME_CLOSED", "local", "lifecycle", "Runtime has no Core owner");

  auto wrapped = [state, owner, deadline, callback = std::move(callback)](bool drained) mutable {
    auto notify = [callback = std::move(callback)](std::exception_ptr error,
                                                    bool result) mutable {
      try {
        callback(std::move(error), result);
      }
      catch (...) {
        // Public callbacks are failure-isolated from the Core worker.
      }
    };
    if (!drained) {
      notify(nullptr, false);
      return;
    }
    if (owner && owner->ioFailed.load(std::memory_order_acquire)) {
      const auto reason = owner->ioFailure();
      notify(std::make_exception_ptr(DiError(
               "RUNTIME_CLOSED", "local", "lifecycle",
               reason.empty() ? "Runtime Core I/O failed"
                              : "Runtime Core I/O failed: " + reason)),
             false);
      return;
    }
    bool finalizeShutdown = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->phase == detail::RuntimeState::Phase::Closing) {
        finalizeShutdown = true;
      }
    }
    if (finalizeShutdown && owner && !owner->stopIo(deadline)) {
      notify(nullptr, false);
      return;
    }
    if (owner && owner->ioFailed.load(std::memory_order_acquire)) {
      const auto reason = owner->ioFailure();
      notify(std::make_exception_ptr(DiError(
               "RUNTIME_CLOSED", "local", "lifecycle",
               reason.empty() ? "Runtime Core I/O failed"
                              : "Runtime Core I/O failed: " + reason)),
             false);
      return;
    }
    if (finalizeShutdown) {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->phase == detail::RuntimeState::Phase::Closing)
        state->phase = detail::RuntimeState::Phase::Drained;
    }
    notify(nullptr, true);
  };
  try {
    return owner->operationRuntime->drainAsync(
      timeout, std::move(wrapped), closeCore,
      [state, owner] {
        if (owner->ioFailed.load(std::memory_order_acquire))
          return true;
        if (state->preparationInFlight.load(std::memory_order_acquire) != 0)
          return false;
        const auto clients = snapshotRuntimeClients(state);
        return std::all_of(clients.begin(), clients.end(),
                           [] (const auto& client) {
                             return !client || client->isQuiescent();
                           });
      });
  }
  catch (const ndn_service_framework::OperationError& error) {
    if (error.code() == ndn_service_framework::OperationErrorCode::Capacity)
      throw DiError("SUBSCRIPTION_LIMIT", "local", "lifecycle", error.what());
    if (error.code() == ndn_service_framework::OperationErrorCode::WouldDeadlock)
      throw DiError("WOULD_DEADLOCK", "local", "lifecycle", error.what());
    throw DiError("RUNTIME_CLOSED", "local", "lifecycle", error.what());
  }
}

std::shared_ptr<Runtime> Runtime::open(RuntimeConfig config)
{
  if (config.nativeConfigPath.empty())
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "configuration",
                  "RuntimeConfig.nativeConfigPath is required");
  if (config.maxPreparedBytes == 0 || config.maxPreparedEntries == 0 ||
      config.preparationJobTimeout.count() <= 0)
    throw DiError("CACHE_BUDGET_EXCEEDED", "local", "configuration",
                  "Runtime preparation limits must be positive");

  const auto primaryPath = std::filesystem::absolute(config.nativeConfigPath).lexically_normal();
  // Establish the actual Runtime Face before any live Core transport is
  // materialized. FrozenConfig validates trust schemas synchronously; the
  // callback-bound validator is created by the live ServiceUser owner.
  auto coreOwner = std::make_shared<detail::CoreRuntimeOwner>();
  coreOwner->face = std::make_shared<ndn::Face>(coreOwner->io);
  const auto primary = freezeConfig(primaryPath,
                                    static_cast<bool>(config.repositorySourceLoader) ||
                                      static_cast<bool>(config.repositorySourceProvider));
  try {
    // Runtime owns the KeyChain and creates the Core transport identities
    // once per Runtime. When the process supplies an NDN PIB/TPM pair (the
    // normal multi-process/MiniNDN boundary), use those stores so the
    // requester certificate and private key match the Controller-encrypted
    // permission/DKEY material. Keep the memory pair only for isolated
    // in-process callers that deliberately provide no NDN client stores.
    const char* pibLocator = std::getenv("NDN_CLIENT_PIB");
    const char* tpmLocator = std::getenv("NDN_CLIENT_TPM");
    if ((pibLocator != nullptr && *pibLocator != '\0') !=
        (tpmLocator != nullptr && *tpmLocator != '\0')) {
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                    "NDN_CLIENT_PIB and NDN_CLIENT_TPM must be configured together");
    }
    if (pibLocator != nullptr && tpmLocator != nullptr &&
        *pibLocator != '\0' && *tpmLocator != '\0') {
      coreOwner->keyChain = std::make_unique<ndn::KeyChain>(
        std::string(pibLocator), std::string(tpmLocator));
    }
    else {
      coreOwner->keyChain = std::make_unique<ndn::KeyChain>("pib-memory:", "tpm-memory:");
    }
    const auto requesterIdentity = coreOwner->keyChain->createIdentity(
      ndn::Name(primary.requesterIdentity), ndn::RsaKeyParams(2048));
    coreOwner->requesterEncryptionCertificate =
      ndn_service_framework::getRsaEncryptionCertificateOrThrow(
        *coreOwner->keyChain, requesterIdentity.getDefaultKey().getDefaultCertificate());
    coreOwner->requesterSigningCertificate =
      ndn_service_framework::getEcdsaSigningCertificateOrFallback(
        *coreOwner->keyChain, coreOwner->requesterEncryptionCertificate);
    coreOwner->authorityCertificate = ndn_service_framework::loadControllerCertificate(
      *coreOwner->keyChain, ndn::Name(primary.coreAuthorityIdentity),
      std::getenv("NDNSF_CONTROLLER_CERT_FILE"));
    coreOwner->requesterPrivateKey = primary.requesterPrivateKey;
    coreOwner->authorityPublicKey = primary.authorityPublicKey;
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                  std::string("Runtime Core user cannot be created: ") + error.what());
  }
  auto state = std::make_shared<detail::RuntimeState>();
  std::weak_ptr<detail::RuntimeState> weakState = state;
  coreOwner->ioFailureNotifier = [weakState] (const std::string& reason) {
    const auto state = weakState.lock();
    if (!state)
      return;
    for (const auto& client : snapshotRuntimeClients(state)) {
      if (client)
        client->failIo(reason);
    }
  };
  state->runtimeBinding = std::make_shared<std::uint8_t>(0);
  state->placementRegistry = std::make_shared<NativePlacementStrategyRegistry>();
  state->placementRegistry->registerStrategy(
    "native-pre-split-first", std::make_shared<NativePreSplitFirstPlacement>());
  const auto request = nativeParseJson(primary.canonicalJson).at("request");
  const auto mode = request.value("placement_score_mode", std::string("preparation-and-network"));
  const auto advisor = parsePlacementAdvisor(request.value("placement_advisor", "off"));
  if (advisor != NativePlacementAdvisorMode::Off &&
      ((mode != "request-cost" && mode != "request-cost-v2" &&
        mode != "preparation-and-network") ||
       request.value("max_candidates", 0) < 2 ||
       !request.value("independent_requests", false) ||
       request.value("placement_strategy", "") != "native-observation-aware-v4"))
    throw std::invalid_argument("incompatible placement advice request");
  std::shared_ptr<const NativePlacementWeights> weights;
  if (mode == "learned-cost" || mode == "linear-rank") {
    const auto start = std::chrono::steady_clock::now();
    const auto& file = request.at("placement_weights");
    if (file.size() != 3 || !file.at("shadow").is_boolean() ||
        !request.value("require_resource_evidence", false) ||
        request.value("placement_strategy", "") != "native-observation-aware-v4")
      throw std::invalid_argument("invalid placement model configuration");
    weights = std::make_shared<const NativePlacementWeights>(NativePlacementWeights::parse(
      readOperatorFile(file.at("path").get<std::string>(), 65536), file.at("sha256"), mode,
      request.at("placement_calibration").at("sha256"), file.at("shadow").get<bool>()));
    logRuntimeEvidence("NDNSF_DI_PLACEMENT_WEIGHTS mode=" + mode + " digest=" + weights->digest +
      " loadUs=" + std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count()));
  }
  else if (request.contains("placement_weights")) {
    throw std::invalid_argument("unused placement weights");
  }
  state->placementRegistry->registerStrategy(
    "native-observation-aware-v4", std::make_shared<NativeObservationAwarePlacementV4>(
      32, 4096, mode, std::move(weights), advisor));
  if (config.fixedPlacementStrategy) {
    const auto strategyIdentity = config.fixedPlacementStrategy->identity();
    strategyIdentity.validate();
    state->placementRegistry->registerStrategy(
      strategyIdentity.name, config.fixedPlacementStrategy);
  }
  state->placementRegistry->freeze();
  state->config = config;
  state->config.models.clear();
  state->config.nativeConfigPath = primary.path.string();
  state->baseDirectory = primary.path.parent_path();
  state->models.emplace("default", primary);
  try {
    const auto primaryJson = nativeParseJson(primary.canonicalJson);
    if (primaryJson.contains("conversation")) {
      if (!primaryJson.at("conversation").is_object())
        throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "conversation",
                      "conversation configuration must be an object");
      state->conversations = nativeConversationCoordinatorFromConfig(
        nativeCanonicalJson(primaryJson.at("conversation")), state->baseDirectory,
        primary.requesterIdentity);
    }
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "conversation",
                  std::string("conversation configuration is invalid: ") + error.what());
  }
  // The key objects are transferred from freezeConfig.  Runtime never reads
  // operator key paths a second time after validation.
  coreOwner->operationRuntime = ndn_service_framework::OperationRuntime::create();
  state->coreOwner = coreOwner;
  state->offerAdmission = primary.offerAdmission;
  state->preparationCache = std::make_shared<ModelPreparationCache>(
    config.maxPreparedBytes, config.maxPreparedEntries, config.preparationJobTimeout);

  std::set<std::string> keys;
  for (const auto& registration : config.models) {
    if (registration.key.empty() || registration.key == "default" ||
        !keys.insert(registration.key).second || registration.nativeConfigPath.empty()) {
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "model-registry",
                    "model registrations require unique non-default keys and paths");
    }
    const auto modelPath = (state->baseDirectory / registration.nativeConfigPath).lexically_normal();
    const auto frozen = freezeConfig(modelPath,
                                     static_cast<bool>(config.repositorySourceLoader) ||
                                       static_cast<bool>(config.repositorySourceProvider));
    if (!sameTrustDomain(primary, frozen))
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "identity",
                    "registered model configuration crosses the Runtime trust domain");
    try {
      const auto registeredJson = nativeParseJson(frozen.canonicalJson);
      if (registeredJson.contains("conversation"))
        throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "conversation",
                      "secondary model registrations cannot declare a conversation coordinator");
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "conversation",
                    std::string("secondary model configuration is invalid: ") + error.what());
    }
    state->config.models.push_back({registration.key, frozen.path.string()});
    state->models.emplace(registration.key, frozen);
  }
  return std::shared_ptr<Runtime>(new Runtime(std::move(state)));
}

std::shared_ptr<Runtime> Runtime::open(const ProviderConfig& config)
{
  if (!config.valid())
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "configuration",
                  "ProviderConfig is empty");
  auto state = std::make_shared<detail::RuntimeState>();
  state->providerOnly = true;
  state->providerConfig = config;
  try {
    state->provider = std::make_shared<Provider>(Provider::fromConfig(config));
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "provider",
                  std::string("Provider cannot be opened: ") + error.what());
  }
  state->runtimeBinding = std::make_shared<std::uint8_t>(0);
  return std::shared_ptr<Runtime>(new Runtime(std::move(state)));
}

User Runtime::user(UserConfig config)
{
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", "lifecycle", "Runtime has no state");
  if (m_state->providerOnly)
    throw DiError("ROLE_UNAVAILABLE", "local", "user",
                  "Provider-only Runtime has no User directory");
  if (!config.profileName.empty() && config.profileName != "default")
    throw DiError("UNSUPPORTED_CAPABILITY", "local", "profile",
                  "only the default Runtime profile is supported");
  std::lock_guard<std::mutex> lock(m_state->mutex);
  if (m_state->phase != detail::RuntimeState::Phase::Open)
    throw DiError("RUNTIME_CLOSED", "local", "lifecycle", "Runtime is closed");
  return User(m_state, std::move(config.profileName));
}

std::shared_ptr<const PlacementStrategy>
Runtime::placementStrategy(const std::string& id) const
{
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", "placement", "Runtime has no state");
  std::lock_guard<std::mutex> lock(m_state->mutex);
  if (m_state->phase != detail::RuntimeState::Phase::Open ||
      !m_state->placementRegistry || !m_state->runtimeBinding)
    throw DiError("RUNTIME_CLOSED", "local", "placement", "Runtime is closed");
  const auto strategy = m_state->placementRegistry->find(id);
  if (!strategy)
    throw DiError("STRATEGY_NOT_FOUND", "local", "placement",
                  "placement strategy is not registered: " + id);
  return std::shared_ptr<const PlacementStrategy>(
    new PlacementStrategy(strategy, m_state->runtimeBinding));
}

Provider Runtime::provider(const ProviderConfig& config)
{
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", "provider", "Runtime has no state");
  if (!config.valid())
    throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "provider",
                  "ProviderConfig is empty");
  std::lock_guard<std::mutex> lock(m_state->mutex);
  if (m_state->phase != detail::RuntimeState::Phase::Open)
    throw DiError("RUNTIME_CLOSED", "local", "provider", "Runtime is closed");
  if (!m_state->providerOnly)
    throw DiError("CONFIG_CONFLICT", "local", "provider",
                  "requester Runtime cannot be converted to Provider-only Runtime");
  if (m_state->providerConfig.valid() &&
      !m_state->providerConfig.equivalent(config)) {
    throw DiError("CONFIG_CONFLICT", "local", "provider",
                  "ProviderConfig conflicts with the configured Provider");
  }
  if (!m_state->provider) {
    try {
      m_state->provider = std::make_shared<Provider>(Provider::fromConfig(config));
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_RUNTIME_CONFIGURATION", "local", "provider",
                    std::string("Provider cannot be opened: ") + error.what());
    }
  }
  return *m_state->provider;
}

Provider Runtime::provider()
{
  if (!m_state)
    throw DiError("RUNTIME_CLOSED", "local", "provider", "Runtime has no state");
  std::lock_guard<std::mutex> lock(m_state->mutex);
  if (m_state->phase != detail::RuntimeState::Phase::Open)
    throw DiError("RUNTIME_CLOSED", "local", "provider", "Runtime is closed");
  if (!m_state->providerOnly || !m_state->provider)
    throw DiError("ROLE_UNAVAILABLE", "local", "provider",
                  "Runtime has no configured Provider");
  return *m_state->provider;
}

} // namespace ndnsf::di
