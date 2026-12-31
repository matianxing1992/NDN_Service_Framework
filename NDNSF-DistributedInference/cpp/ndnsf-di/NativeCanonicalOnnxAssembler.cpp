#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalOnnxAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeBoundedTime.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/native-onnx-source-transform.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/native-onnx-entry-extraction.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-whole-region-entry.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactStaging.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedArtifactStore.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/material-receipt.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-material-fragment-cache.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-filesystem-artifacts.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxAssemblyWorker.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-io.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-admission.hpp"

#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/util/sha256.hpp>

#include <openssl/crypto.h>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/scope_exit.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <linux/magic.h>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <fcntl.h>

namespace ndnsf::di {

namespace {

constexpr const char* ProtectedPlaintextLeaseSuffix = ".ndnsf-di-provider-lease";
constexpr char CUDA_WHOLE_GRAPH_LOWERING[] = "cuda-constant-rhs-transposes-v1";

void
reportArtifactCleanupFailure(const char* phase) noexcept
{
  try {
    logRuntimeEvidence(std::string("NDNSF_DI_PROVIDER_ARTIFACT_CLEANUP_FAILED phase=") +
                       (phase == nullptr ? "unknown" : phase));
  }
  catch (...) { /* Preserve noexcept cleanup. */ }
}

void
logAssemblyProgressLine(const NativeSelectionProjectionV3& projection,
                        const char* phase,
                        double progress,
                        std::uint64_t bytes = 0,
                        const char* detail = nullptr) noexcept
{
  try {
    std::ostringstream record;
    record << "NDNSF_DI_ASSEMBLY_PROGRESS phase=" << (phase ? phase : "unknown")
           << " progress=" << std::fixed << std::setprecision(3) << progress
           << " requestId=" << projection.requestId << " role=" << projection.assemblyContract().selectedRole
           << " bytes=" << bytes << " detail=" << (detail ? detail : "");
    logRuntimeEvidence(record.str());
  }
  catch (...) { /* Preserve noexcept progress reporting. */ }
}

void
reportAssemblyFailure(const NativeSelectionProjectionV3& projection,
                      ProtectedRuntime* runtime) noexcept
{
  const auto report = [&](const char* reason) {
    try {
      if (runtime) runtime->fail(reason);
    }
    catch (...) { /* Preserve the original assembly failure. */ }
    try {
      logRuntimeEvidence("NDNSF_DI_ASSEMBLY_FAILURE requestId=" + projection.requestId +
        " role=" + projection.assemblyContract().selectedRole + " error=" + reason);
    }
    catch (...) { /* Preserve noexcept diagnostics. */ }
  };
  try {
    throw;
  }
  catch (const std::exception& error) {
    report(error.what());
  }
  catch (...) {
    report("non-standard-exception");
  }
}

constexpr std::uint64_t MaxAssemblyMetadataBytes = 65536;
constexpr std::uint64_t MaxMaterialJsonDepth = 8;
constexpr std::uint64_t MaxMaterialJsonTokens = 1U << 20;
constexpr std::uint64_t MaxMaterialJsonStringBytes = 4096;
constexpr std::uint64_t MaxMaterialReceiptObjects = 65536;
constexpr std::uint64_t MaxInlineMaterialRootBytes = 4096;

// Final artifact directories are content-addressed but may be reached by
// distinct request/cache keys.  Serialize the short finalization window so a
// failed creator cannot remove a directory while another creator is writing
// the same immutable model.
std::mutex nativeAssemblyFinalizationMutex;

void
validateBoundedMaterialJson(const std::vector<std::uint8_t>& bytes,
                            const char* error)
{
  if (bytes.empty())
    throw std::runtime_error(error);
  std::uint64_t tokens = 0;
  std::uint64_t strings = 0;
  std::uint64_t depth = 0;
  std::uint64_t stringLength = 0;
  bool inString = false;
  bool escaped = false;
  for (const auto byte : bytes) {
    const auto ch = static_cast<char>(byte);
    if (inString) {
      if (escaped) {
        escaped = false;
        continue;
      }
      if (ch == '\\') {
        escaped = true;
        continue;
      }
      if (ch == '"') {
        inString = false;
        continue;
      }
      if (++stringLength > MaxMaterialJsonStringBytes)
        throw std::runtime_error(error);
      continue;
    }
    if (ch == '"') {
      inString = true;
      stringLength = 0;
      if (++strings > MaxMaterialJsonTokens)
        throw std::runtime_error(error);
    }
    else if (ch == '{' || ch == '[') {
      if (++depth > MaxMaterialJsonDepth || ++tokens > MaxMaterialJsonTokens)
        throw std::runtime_error(error);
    }
    else if (ch == '}' || ch == ']') {
      if (depth == 0 || ++tokens > MaxMaterialJsonTokens)
        throw std::runtime_error(error);
      --depth;
    }
    else if (ch == ',' || ch == ':') {
      if (++tokens > MaxMaterialJsonTokens)
        throw std::runtime_error(error);
    }
  }
  if (inString || escaped || depth != 0)
    throw std::runtime_error(error);
}

bool
isUnsignedDecimal(const std::string& value)
{
  return !value.empty() && std::all_of(value.begin(), value.end(), [] (const char ch) {
    return ch >= '0' && ch <= '9';
  });
}

bool
isSha256Digest(const std::string& value)
{
  if (value.size() != 71 || value.compare(0, 7, "sha256:") != 0)
    return false;
  return std::all_of(value.begin() + 7, value.end(), [] (const unsigned char ch) {
    return std::isxdigit(ch) != 0;
  });
}

void
validateMaterialObjectRecords(const boost::property_tree::ptree& objects,
                              const char* error)
{
  if (objects.size() > MaxMaterialReceiptObjects)
    throw std::runtime_error(error);
  for (const auto& item : objects) {
    if (!item.first.empty() || item.second.size() > 7)
      throw std::runtime_error(error);
    std::set<std::string> seenKeys;
    bool hasPayloadId = false;
    bool hasDataName = false;
    bool hasDigest = false;
    bool hasBytes = false;
    for (const auto& field : item.second) {
      if (!field.second.empty())
        throw std::runtime_error(error);
      const auto& key = field.first;
      const auto& value = field.second.data();
      if (!seenKeys.insert(key).second)
        throw std::runtime_error(error);
      if (key == "payloadId") {
        hasPayloadId = true;
        if (value.empty() || value.size() > MaxMaterialJsonStringBytes) throw std::runtime_error(error);
      }
      else if (key == "dataName") {
        hasDataName = true;
        if (value.empty() || value.size() > MaxMaterialJsonStringBytes) throw std::runtime_error(error);
      }
      else if (key == "digest" || key == "bundleDigest") {
        if (value.empty() || value.size() > 128) throw std::runtime_error(error);
        if (key == "digest") hasDigest = true;
      }
      else if (key == "bytes" || key == "bundleBytes" || key == "bundleOffset") {
        if (!isUnsignedDecimal(value) || value.size() > 20) throw std::runtime_error(error);
        if (key == "bytes") hasBytes = true;
      }
      else {
        throw std::runtime_error(error);
      }
    }
    if (!hasPayloadId || !hasDataName || !hasDigest || !hasBytes)
      throw std::runtime_error(error);
  }
}

void
validateMaterialReceiptTree(const boost::property_tree::ptree& receipt,
                             const char* error)
{
  std::set<std::string> seenKeys;
  for (const auto& field : receipt) {
    if (!seenKeys.insert(field.first).second)
      throw std::runtime_error(error);
    if (field.first != "schema" && field.first != "sourceDigest" &&
        field.first != "graphDigest" && field.first != "materialIdentityDigest" &&
        field.first != "materialManifestDigest" && field.first != "materialObjects")
      throw std::runtime_error(error);
    if (field.first != "materialObjects" && !field.second.empty())
      throw std::runtime_error(error);
  }
  for (const auto& required : {"schema", "sourceDigest", "graphDigest",
                               "materialIdentityDigest", "materialManifestDigest",
                               "materialObjects"}) {
    if (seenKeys.count(required) == 0)
      throw std::runtime_error(error);
  }
  const auto objects = receipt.get_child_optional("materialObjects");
  if (!objects)
    throw std::runtime_error(error);
  validateMaterialObjectRecords(*objects, error);
}

std::uint64_t nowMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string
sha256Hex(ndn::span<const std::uint8_t> bytes)
{
  ndn::util::Sha256 digest;
  digest.update(bytes);
  auto hex = digest.toString();
  // ndn-cxx formats this digest helper's hexadecimal text in uppercase, while the
  // cross-language assembly contract requires canonical lowercase SHA-256.
  std::transform(hex.begin(), hex.end(), hex.begin(), [] (unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return "sha256:" + hex;
}

std::string
sha256Hex(const std::vector<std::uint8_t>& bytes)
{
  return sha256Hex(ndn::span<const std::uint8_t>(bytes.data(), bytes.size()));
}

std::vector<std::uint8_t>
readFile(const std::filesystem::path& path, std::uint64_t maxBytes)
{
  std::ifstream input(path, std::ios::binary);
  if (!input.good()) {
    throw std::runtime_error("cannot read native assembly file: " + path.string());
  }
  std::vector<std::uint8_t> bytes;
  std::array<char, 8192> chunk;
  while (input) {
    input.read(chunk.data(), chunk.size());
    const auto count = static_cast<std::size_t>(input.gcount());
    // Guard both operands before subtracting the unsigned limit.  A file that
    // grows while it is being read must fail closed instead of wrapping the
    // remaining budget.
    if (bytes.size() > maxBytes || count > maxBytes - bytes.size()) {
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_TOO_LARGE: " + path.filename().string());
    }
    bytes.insert(bytes.end(), chunk.data(), chunk.data() + count);
  }
  if (!input.eof()) throw std::runtime_error("cannot read native assembly file: " + path.string());
  return bytes;
}

ndn::Buffer
readBuffer(const std::filesystem::path& path, std::uint64_t maxBytes)
{
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (error || size == 0 || size > maxBytes)
    throw std::runtime_error("DI_CACHE_COMPATIBILITY_FILE_INVALID");
  std::ifstream input(path, std::ios::binary);
  if (!input.good())
    throw std::runtime_error("DI_CACHE_COMPATIBILITY_FILE_UNREADABLE");
  ndn::Buffer bytes(static_cast<std::size_t>(size));
  if (!input.read(reinterpret_cast<char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size())))
    throw std::runtime_error("DI_CACHE_COMPATIBILITY_FILE_UNREADABLE");
  return bytes;
}

std::string
sha256File(const std::filesystem::path& path, std::uint64_t maxBytes,
           const std::function<void()>& requireActive = {})
{
  if (requireActive) requireActive();
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (error || size == 0 || size > maxBytes)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_FILE_INVALID");
  std::ifstream input(path, std::ios::binary);
  if (!input.good())
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_FILE_UNREADABLE");
  ndn::util::Sha256 digest;
  std::array<std::uint8_t, 1U << 20> buffer{};
  std::uint64_t total = 0;
  while (input) {
    if (requireActive) requireActive();
    input.read(reinterpret_cast<char*>(buffer.data()),
               static_cast<std::streamsize>(buffer.size()));
    const auto count = static_cast<std::size_t>(input.gcount());
    if (count == 0)
      break;
    // Check the chunk itself before subtracting from the unsigned limit;
    // otherwise a small configured limit can wrap maxBytes - count and allow
    // an oversized cache file to pass the bound check.
    if (count > maxBytes || total > maxBytes - count)
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_FILE_TOO_LARGE");
    digest.update(ndn::span<const std::uint8_t>(buffer.data(), count));
    total += count;
  }
  if (!input.eof() || total != size)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_FILE_UNREADABLE");
  if (requireActive) requireActive();
  auto hex = digest.toString();
  std::transform(hex.begin(), hex.end(), hex.begin(), [] (unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return "sha256:" + hex;
}

void
writeFileAtomic(const std::filesystem::path& path,
                const std::vector<std::uint8_t>& bytes)
{
  std::filesystem::create_directories(path.parent_path());
  const auto temporary = path.parent_path() /
    (path.filename().string() + ".tmp-" + std::to_string(::getpid()));
  {
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output.good()) {
      throw std::runtime_error("cannot write native assembly file: " +
                               temporary.string());
    }
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    output.flush();
    if (!output.good()) {
      throw std::runtime_error("cannot flush native assembly file: " +
                               temporary.string());
    }
  }
  std::filesystem::rename(temporary, path);
}

std::string
jsonEscape(const std::string& value)
{
  std::ostringstream output;
  output << '"';
  for (const auto ch : value) {
    switch (ch) {
      case '"': output << "\\\""; break;
      case '\\': output << "\\\\"; break;
      case '\b': output << "\\b"; break;
      case '\f': output << "\\f"; break;
      case '\n': output << "\\n"; break;
      case '\r': output << "\\r"; break;
      case '\t': output << "\\t"; break;
      default:
        if (static_cast<unsigned char>(ch) < 0x20) {
          output << "\\u00" << std::hex << std::uppercase
                 << static_cast<int>(static_cast<unsigned char>(ch))
                 << std::dec << std::nouppercase;
        }
        else {
          output << ch;
        }
    }
  }
  output << '"';
  return output.str();
}

boost::property_tree::ptree
readJson(const std::filesystem::path& path, std::uint64_t maxBytes = MaxAssemblyMetadataBytes)
{
  boost::property_tree::ptree root;
  const auto bytes = readFile(path, maxBytes);
  std::istringstream input(std::string(bytes.begin(), bytes.end()));
  boost::property_tree::read_json(input, root);
  return root;
}

std::string
firstString(const boost::property_tree::ptree& node,
            std::initializer_list<const char*> keys)
{
  for (const auto* key : keys) {
    const auto value = node.get_optional<std::string>(key);
    if (value && !value->empty()) {
      return *value;
    }
  }
  return {};
}

std::uint64_t
firstUint64(const boost::property_tree::ptree& node,
            std::initializer_list<const char*> keys)
{
  for (const auto* key : keys) {
    const auto value = node.get_optional<std::uint64_t>(key);
    if (value && *value != 0) {
      return *value;
    }
  }
  return 0;
}

void requireActiveAssembly(const NativeCanonicalOnnxAssemblerOptions& options,
                           std::uint64_t requestDeadlineMs)
{
  if (requestDeadlineMs != 0 && nowMs() >= requestDeadlineMs)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_TIMEOUT: request expired");
  if (options.shouldCancel && options.shouldCancel())
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CANCELLED");
  if (options.protectedRuntime)
    options.protectedRuntime->withContentKey(nowMs(), [] (const auto&) {});
}

void
requireActiveAssembly(const NativeAssemblyControl& control)
{
  if (control.requireActive) control.requireActive();
  if (std::chrono::steady_clock::now() >= control.deadline)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_TIMEOUT: assembly deadline expired");
}

std::filesystem::path
makePrivateAssemblyDirectory(const std::filesystem::path& base)
{
  std::string pattern = (base / "assembly-XXXXXX").string();
  std::vector<char> mutablePattern(pattern.begin(), pattern.end());
  mutablePattern.push_back('\0');
  const auto created = ::mkdtemp(mutablePattern.data());
  if (created == nullptr) {
    throw std::runtime_error("cannot create native assembly staging directory");
  }
  return std::filesystem::path(created);
}

std::filesystem::path
makeStagingDirectory(const std::filesystem::path& cacheDir)
{
  const auto base = cacheDir / ".staging";
  std::filesystem::create_directories(base);
  const auto directory = makePrivateAssemblyDirectory(base);
  markNativeArtifactStagingLease(directory);
  return directory;
}

void
requireAssemblyDirectoryUnderCacheRoot(const std::filesystem::path& cacheDir,
                                       const std::filesystem::path& directory)
{
  std::error_code error;
  const auto cacheRoot = std::filesystem::canonical(cacheDir, error);
  if (error)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_ROOT_INVALID");
  const auto physicalDirectory = std::filesystem::weakly_canonical(directory, error);
  if (error)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_PATH_INVALID");
  const auto relative = physicalDirectory.lexically_relative(cacheRoot);
  if (relative.empty() || relative.is_absolute() || relative.begin() == relative.end() ||
      relative.begin()->string() == "..")
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_PATH_INVALID");
  if (std::filesystem::exists(directory)) {
    const auto existing = std::filesystem::canonical(directory, error);
    if (error || existing != physicalDirectory)
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_PATH_INVALID");
  }
}

std::string
safeRole(std::string role)
{
  for (auto& ch : role) {
    if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '_')) {
      ch = '_';
    }
  }
  return role.empty() ? "role" : role;
}

// Authorization and signed manifests remain recipe-specific. Only already
// validated, identical plaintext model bytes share physical storage locally.
void
writeSharedAssembledModel(const std::filesystem::path& cacheRoot,
                         const std::filesystem::path& destination,
                         const std::vector<std::uint8_t>& bytes,
                         const std::string& digest)
{
  const auto sharedRoot = cacheRoot / "assembled-content";
  const auto directory = sharedRoot / digest.substr(7);
  const auto model = directory / "model.onnx";
  for (const auto& path : {sharedRoot, directory, model}) {
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(path)))
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_SHARED_CACHE_PATH_INVALID");
    requireAssemblyDirectoryUnderCacheRoot(cacheRoot, path);
  }
  std::filesystem::create_directories(directory);
  if (!std::filesystem::exists(model)) {
    const auto stagingRoot = cacheRoot / ".staging";
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(stagingRoot)))
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_SHARED_CACHE_PATH_INVALID");
    requireAssemblyDirectoryUnderCacheRoot(cacheRoot, stagingRoot);
    // Existing PID leases let the next Provider reclaim a killed writer.
    const auto temporaryDirectory = makeStagingDirectory(cacheRoot);
    const auto marker = temporaryDirectory.parent_path() /
      (temporaryDirectory.filename().string() + ProtectedPlaintextLeaseSuffix);
    try {
      const auto temporaryModel = temporaryDirectory / "model.onnx";
      writeFileAtomic(temporaryModel, bytes);
      std::error_code error;
      // A competing process may already have committed this content. Never
      // replace its inode: existing recipe hardlinks must continue sharing it.
      std::filesystem::create_hard_link(temporaryModel, model, error);
      if (error && error != std::errc::file_exists)
        throw std::runtime_error("DI_NATIVE_ASSEMBLY_SHARED_CACHE_COMMIT_FAILED");
      std::filesystem::remove_all(temporaryDirectory);
      std::filesystem::remove(marker);
    }
    catch (...) {
      std::error_code cleanupError;
      std::filesystem::remove_all(temporaryDirectory, cleanupError);
      if (!cleanupError)
        std::filesystem::remove(marker, cleanupError);
      throw;
    }
  }
  if (std::filesystem::is_symlink(std::filesystem::symlink_status(model)) ||
      !std::filesystem::is_regular_file(model) ||
      sha256File(model, bytes.size()) != digest)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_SHARED_CACHE_CONFLICT");
  std::filesystem::create_hard_link(model, destination);
}

constexpr const char* ASSEMBLED_FILE_SET_SCHEMA = "ndnsf-di-assembled-onnx-v2";
constexpr const char* ASSEMBLED_SOURCE_PROGRAM_SCHEMA = "ndnsf-di-assembled-source-program-v1";

std::string
assembledFileSetDigest(const std::string& graphDigest, std::uint64_t graphBytes,
                       const std::string& initializerDigest, std::uint64_t initializerBytes)
{
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-assembled-file-set-v1"},
    {"members", NativeJson::array({
      NativeJson{{"name", "model.onnx"}, {"bytes", graphBytes}, {"digest", graphDigest}},
      NativeJson{{"name", "model.onnx.data"}, {"bytes", initializerBytes},
                 {"digest", initializerDigest}}})}}));
}

template<typename Read>
void
bindAssembledFileSetMetadataImpl(Read&& read, NativeModelRunnerSpec& spec)
{
  const auto schema = read("schema").value_or("");
  if (schema == ASSEMBLED_SOURCE_PROGRAM_SCHEMA) {
    for (const auto* key : {"assembledModelDigest", "sourceEntryFiles"}) {
      const auto value = read(key).value_or("");
      if (value.empty()) throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_METADATA_MISSING");
      spec.metadata[key] = value;
    }
    return;
  }
  if (read("sourceEntryFiles"))
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_SCHEMA_MISMATCH");
  if (schema == "ndnsf-di-assembled-onnx-v1") {
    for (const auto* key : {"assembledFileSetDigest", "externalInitializerDigest",
                            "externalInitializerBytes", "assembledModelBytes"}) {
      if (read(key))
        throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_SCHEMA_MISMATCH");
    }
    return;
  }
  if (schema != ASSEMBLED_FILE_SET_SCHEMA)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_SCHEMA_MISMATCH");
  spec.metadata["assembledArtifactSchema"] = schema;
  for (const auto* key : {"assembledModelDigest", "assembledFileSetDigest",
                          "externalInitializerDigest", "externalInitializerBytes",
                          "assembledModelBytes"}) {
    const auto value = read(key).value_or("");
    if (value.empty()) throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_METADATA_MISSING");
    spec.metadata[key] = value;
  }
}

void
bindAssembledFileSetMetadata(const boost::property_tree::ptree& manifest,
                             NativeModelRunnerSpec& spec)
{
  bindAssembledFileSetMetadataImpl([&] (const char* key) -> std::optional<std::string> {
    const auto found = manifest.get_optional<std::string>(key);
    return found ? std::optional<std::string>(*found) : std::nullopt;
  }, spec);
}

void
bindAssembledFileSetMetadata(const NativeJson& manifest, NativeModelRunnerSpec& spec)
{
  bindAssembledFileSetMetadataImpl([&] (const char* key) -> std::optional<std::string> {
    const auto found = manifest.find(key);
    if (found == manifest.end()) return std::nullopt;
    if (found->is_string()) return found->get<std::string>();
    if (found->is_number_unsigned()) return std::to_string(found->get<std::uint64_t>());
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_METADATA_INVALID");
  }, spec);
}

std::string
canonicalEntryBinding(const NativeSelectionProjectionV3& projection)
{
  const auto& role = projection.assemblyContract();
  if (!role.sourceTransformV1.empty() &&
      nativeParseJson(role.sourceTransformV1).value("schema", std::string{}) ==
        NATIVE_SOURCE_ENTRY_PROGRAM_V1)
    return {};
  if (std::none_of(projection.plan.steps.begin(), projection.plan.steps.end(),
                   [&] (const auto& step) {
                     return step.unitId == role.selectedRole && !step.onnxNodeIndices.empty();
                   }))
    return {};
  return nativeCanonicalOnnxEntryBinding(projection);
}

bool
usesCudaWholeGraphLowering(const NativeSelectionProjectionV3& projection)
{
  const auto& role = projection.assemblyContract();
  if (role.backend != "onnxruntime-cuda") return false;
  if (!role.sourceTransformV1.empty() &&
      nativeParseJson(role.sourceTransformV1).value("schema", std::string{}) ==
        NATIVE_SOURCE_ENTRY_PROGRAM_V1)
    return false;
  std::size_t calls = 0;
  for (const auto& step : projection.plan.steps) {
    if (step.unitId != role.selectedRole) continue;
    // Entry extraction consumes the sealed node ordinals. Only rewrite a graph
    // loaded as a whole here. Qwen TP applies the same lowering after extraction.
    if (!step.onnxNodeIndices.empty()) return false;
    if (step.operation == "CALL_SUBGRAPH" && ++calls > 1) return false;
  }
  return true;
}

std::string
canonicalAssembledCacheKey(const NativeSelectionProjectionV3& projection)
{
  const auto& recipe = projection.assemblyContract().recipeDigest;
  const auto binding = canonicalEntryBinding(projection);
  if (usesCudaWholeGraphLowering(projection))
    return nativePlanningDigest(recipe + "/" + CUDA_WHOLE_GRAPH_LOWERING);
  return binding.empty() ? recipe : nativePlanningDigest(recipe + "/" + binding);
}

std::string
protectedAssembledCacheKey(const NativeSelectionProjectionV3& projection,
                           const std::string& roleAssemblySpecDigest,
                           const std::string& keyReferenceDigest)
{
  if (!isSha256Digest(projection.assemblyContract().recipeDigest) ||
      !isSha256Digest(roleAssemblySpecDigest) ||
      !isSha256Digest(keyReferenceDigest)) {
    throw std::runtime_error("DI_PROTECTED_ASSEMBLED_CACHE_IDENTITY_INVALID");
  }
  const auto canonical = std::string("ndnsf-di-protected-assembled-cache-v1|") +
    canonicalAssembledCacheKey(projection) + "|" + roleAssemblySpecDigest + "|" +
    keyReferenceDigest;
  const auto bytes = std::vector<std::uint8_t>(canonical.begin(), canonical.end());
  return sha256Hex(bytes).substr(7);
}

std::string
assembledCacheLeaf(const NativeSelectionRoleV3& role, const std::string& key)
{
  return role.tensorShardV1.empty() ? key : "tp-shard-v1-" + key;
}

/**
 * Bind the runner's output metadata to the same runtime scope that the
 * production V3 role selector installs in ProviderRoleWorker.  The
 * assembler must not recover this scope from an ONNX output name: a named
 * tensor is the adapter identity, while the runtime scope also reflects the
 * authenticated multi-tensor/redistribution contract.  Keep this helper
 * shared by the cold assembly and assembled-cache paths so a cache hit cannot
 * regress the contract fixed for a cold build.
 */
void
bindNativeRunnerOutputScopes(const NativeSelectionProjectionV3& projection,
                             NativeModelRunnerSpec& spec)
{
  if (!projection.assemblyContract().artifactCoordinate.empty())
    spec.metadata["artifactCoordinate"] = projection.assemblyContract().artifactCoordinate;
  const auto roleSpec = roleSpecFromSelectionProjectionV3(
    projection, projection.provider);
  if (projection.dataflow.terminalResponseOwner) {
    spec.metadata["outputScope"] = "final-response";
    spec.metadata["final"] = "true";
    return;
  }
  // The role dataflow carries the authenticated bundle scope.  Keep every
  // concrete ONNX boundary tensor name in the encoded bundle: the consumer
  // role resolves its own authenticated concrete input names from that bundle.
  // A semantic edge ID is a transport identity, not a tensor rename; mapping
  // several concrete outputs to one alias would lose tensor identity.
  if (roleSpec.outputs.empty())
    return;
  std::set<std::string> passthrough;
  for (const auto& edge : roleSpec.outputs) {
    for (const auto& name : edge.bundleTensorNames) {
      const bool isInput = std::any_of(
        projection.assemblyContract().expectedInputs.begin(),
        projection.assemblyContract().expectedInputs.end(),
        [&name] (const auto& tensor) { return tensor.name == name; });
      const bool isState = std::find(
        projection.generationContract.stateInputNames.begin(),
        projection.generationContract.stateInputNames.end(), name) !=
        projection.generationContract.stateInputNames.end();
      if (isInput && !isState)
        passthrough.insert(name);
    }
  }
  if (!passthrough.empty()) {
    std::ostringstream names;
    for (const auto& name : passthrough) {
      if (names.tellp() != std::streampos(0)) names << ',';
      names << name;
    }
    spec.metadata["passthroughTensors"] = names.str();
  }
  if (roleSpec.outputs.size() == 1) {
    spec.metadata["outputScope"] = roleSpec.outputs.front().scope;
    return;
  }
  const auto& firstScope = roleSpec.outputs.front().scope;
  const bool oneBundleScope = std::all_of(
    roleSpec.outputs.begin(), roleSpec.outputs.end(), [&firstScope] (const auto& edge) {
      return edge.scope == firstScope;
    });
  if (oneBundleScope)
    spec.metadata["outputBundleScope"] = firstScope;
  for (std::size_t index = 0; index < roleSpec.outputs.size(); ++index)
    spec.metadata["outputScope." + std::to_string(index)] =
      roleSpec.outputs[index].scope;
}

/**
 * Bind the authenticated boundary inputs whose assembly contract has no shape.
 * The value declaration carries no rank information (the canonical source
 * value_info has no usable shape), so the runner cannot synthesize a valid
 * readiness warm-up tensor for structural consumers such as Reshape.  The
 * Provider records the warm-up skip instead of feeding a rank-0 placeholder.
 */
void
bindNativeRunnerUnrankedInputs(const NativeSelectionProjectionV3& projection,
                               NativeModelRunnerSpec& spec)
{
  std::string names;
  for (const auto& contract : projection.assemblyContract().expectedInputs) {
    if (!contract.shape.empty()) continue;
    if (!names.empty()) names += ',';
    names += contract.name;
  }
  if (!names.empty())
    spec.metadata["unrankedInputNames"] = std::move(names);
}

NativeProviderResidencyIdentityV4
placementResidencyIdentity(const NativeSelectionProjectionV3& projection)
{
  auto deviceSet = projection.assemblyContract().deviceSet;
  std::sort(deviceSet.begin(), deviceSet.end());
  return NativeProviderResidencyIdentityV4{
    projection.assemblyContract().artifactDigest,
    projection.assemblyContract().modelManifestDigest,
    projection.assemblyContract().graphDigest,
    projection.assemblyContract().role.empty() ? projection.assemblyContract().selectedRole
                                     : projection.assemblyContract().role,
    projection.assemblyContract().rank,
    projection.assemblyContract().backend,
    projection.assemblyContract().protectionEpoch,
    std::move(deviceSet)};
}

} // namespace

void
nativeBindStoredModelAssemblyCache(const NativeSelectionProjectionV3& projection,
                                  NativeCanonicalOnnxAssemblerOptions& options)
{
  const auto& lease = projection.storedModelObjectKeyLease;
  const auto& identity = projection.storedModelCacheIdentity;
  if (static_cast<bool>(lease) != !identity.empty() ||
      (lease && lease->cacheIdentity() != identity))
    throw std::runtime_error("DI_STORED_MODEL_KEY_CACHE_IDENTITY_MISMATCH");
  if (!lease)
    return;
  if (options.cacheDir.empty() || !isSha256Digest(identity))
    throw std::runtime_error("DI_STORED_MODEL_CACHE_IDENTITY_INVALID");
  options.cacheDir = (std::filesystem::path(options.cacheDir) / "stored" /
    identity.substr(7)).string();
  if (options.protectedRuntime) {
    if (!isSha256Digest(options.roleAssemblySpecDigest))
      throw std::runtime_error("DI_PROTECTED_ROLE_ASSEMBLY_SPEC_MISSING");
    options.roleAssemblySpecDigest = nativePlanningDigest(
      options.roleAssemblySpecDigest + "|" + identity);
  }
}

boost::property_tree::ptree
parseNativeCanonicalMaterialReceipt(const std::vector<std::uint8_t>& bytes,
  const std::string& sourceDigest, const std::string& graphDigest,
  const std::string& materialIdentityDigest, const std::string& materialManifestDigest)
{
  validateBoundedMaterialJson(bytes, "DI_CANONICAL_MATERIAL_RECEIPT_INVALID");
  boost::property_tree::ptree receipt;
  try {
    std::istringstream input(std::string(bytes.begin(), bytes.end()));
    boost::property_tree::read_json(input, receipt);
  }
  catch (const std::exception&) {
    throw std::runtime_error("DI_CANONICAL_MATERIAL_RECEIPT_INVALID");
  }
  validateMaterialReceiptTree(receipt, "DI_CANONICAL_MATERIAL_RECEIPT_INVALID");
  if (receipt.get<std::string>("schema", "") != "ndnsf-di-canonical-material-receipt-v1" ||
      receipt.get<std::string>("sourceDigest", "") != sourceDigest ||
      receipt.get<std::string>("graphDigest", "") != graphDigest ||
      receipt.get<std::string>("materialIdentityDigest", "") != materialIdentityDigest ||
      receipt.get<std::string>("materialManifestDigest", "") != materialManifestDigest ||
      !receipt.get_child_optional("materialObjects"))
    throw std::runtime_error("DI_CANONICAL_MATERIAL_RECEIPT_IDENTITY_MISMATCH");
  return receipt;
}

namespace {

void
eraseProtectedPlaintextCacheDirectory(const std::filesystem::path& directory) noexcept
{
  eraseNativePlaintextDirectory(directory);
  std::error_code error;
  std::filesystem::remove(
    directory.parent_path() /
      (directory.filename().string() + ProtectedPlaintextLeaseSuffix), error);
}

} // namespace

std::uint64_t
validateNativeAssembledArtifactFiles(const NativeModelRunnerSpec& spec,
                                     const std::filesystem::path& cacheRoot,
                                     std::uint64_t maxBytes, bool verifyContents,
                                     const std::function<void()>& requireActive)
{
  if (requireActive) requireActive();
  const auto graph = std::filesystem::path(spec.path);
  requireAssemblyDirectoryUnderCacheRoot(cacheRoot, graph);
  if (const auto files = spec.metadata.find("sourceEntryFiles"); files != spec.metadata.end()) {
    if (graph.filename() != "model.onnx" || spec.metadata.count("assembledArtifactSchema") != 0 ||
        spec.metadata.count("tensorParallelEntries") != 0 ||
        spec.metadata.count("assembledFileSetDigest") != 0)
      throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_FILE_SET_INVALID");
    const auto entries = decodeNativeSourceEntryFiles(files->second);
    if (spec.metadata.at("assembledModelDigest") != entries.front().graphDigest)
      throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_FIRST_MODEL_MISMATCH");
    std::uint64_t total = 0;
    const auto verifyFile = [&] (const std::filesystem::path& path, std::uint64_t bytes,
                                  const std::string& digest) {
      if (bytes > maxBytes - total)
        throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_TOTAL_EXCEEDS_LIMIT");
      if (requireActive) requireActive();
      requireAssemblyDirectoryUnderCacheRoot(cacheRoot, path);
      const auto status = std::filesystem::symlink_status(path);
      if (!std::filesystem::is_regular_file(status) || std::filesystem::file_size(path) != bytes ||
          (verifyContents && sha256File(path, bytes, requireActive) != digest))
        throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_FILE_MISMATCH");
      total += bytes;
    };
    for (std::size_t index = 0; index < entries.size(); ++index) {
      const auto& entry = entries[index];
      const auto path = nativeSourceEntryGraphPath(graph.parent_path(), index);
      if (std::filesystem::is_symlink(std::filesystem::symlink_status(path.parent_path())))
        throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_DIRECTORY_INVALID");
      verifyFile(path, entry.graphBytes, entry.graphDigest);
      const auto initializer = path.parent_path() / "model.onnx.data";
      if (entry.initializerBytes != 0) {
        verifyFile(initializer, entry.initializerBytes, entry.initializerDigest);
      }
      else if (std::filesystem::symlink_status(initializer).type() !=
               std::filesystem::file_type::not_found) {
        throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_UNDECLARED_INITIALIZER");
      }
    }
    return total;
  }
  std::error_code error;
  const auto graphBytes = std::filesystem::file_size(graph, error);
  if (error || maxBytes == 0 || graphBytes == 0 || graphBytes > maxBytes ||
      !std::filesystem::is_regular_file(graph, error) || error)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_GRAPH_INVALID");
  // A tensor-parallel spec carries an entry table as well, and its entries live beside the
  // model. The accounting below therefore covers them in both shapes of spec: one with a
  // file-set schema and one without. A Provider charges one total, and a file set that
  // named only the model pair would understate what the artifact occupies.
  std::uint64_t entryBytes = 0;
  const auto entries = spec.metadata.find("tensorParallelEntries");
  const auto chargeEntries = [&](const auto& table) {
    if (table.empty())
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_ENTRY_TABLE_EMPTY");
    std::set<std::string> names;
    for (const auto& entry : table) {
      if (requireActive) requireActive();
      if (entry.relativeGraphPath.empty() || entry.graphDigest.empty())
        throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_ENTRY_INVALID");
      const std::filesystem::path relative(entry.relativeGraphPath);
      if (relative.is_absolute() || relative.has_parent_path() ||
          !names.insert(relative.string()).second)
        throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_ENTRY_PATH_INVALID");
      const auto path = graph.parent_path() / relative;
      requireAssemblyDirectoryUnderCacheRoot(cacheRoot, path);
      if (std::filesystem::is_symlink(std::filesystem::symlink_status(path)))
        throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_ENTRY_INVALID");
      const auto bytes = std::filesystem::file_size(path, error);
      if (error || bytes == 0 || bytes > maxBytes ||
          entryBytes > maxBytes - bytes ||
          !std::filesystem::is_regular_file(path, error) || error)
        throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_ENTRY_INVALID");
      entryBytes += bytes;
      if (verifyContents &&
          sha256File(path, bytes, requireActive) != entry.graphDigest)
        throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_ENTRY_DIGEST_MISMATCH");
    }
  };
  if (entries != spec.metadata.end()) {
    const auto root = spec.metadata.find("tensorParallelEntryRoot");
    if (root == spec.metadata.end() || root->second.empty() ||
        std::filesystem::path(root->second) != graph.parent_path())
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_ENTRY_ROOT_INVALID");
    chargeEntries(qwen::parseQwenTpEntryTable(entries->second));
  }
  if (spec.metadata.count(NATIVE_ONNX_ENTRY_TABLE) != 0)
    chargeEntries(readNativeOnnxEntryTable(spec));
  if (requireActive) requireActive();
  const auto schema = spec.metadata.find("assembledArtifactSchema");
  if (schema == spec.metadata.end()) {
    for (const auto* key : {"assembledFileSetDigest", "externalInitializerDigest",
                            "externalInitializerBytes", "assembledModelBytes"}) {
      if (spec.metadata.count(key) != 0)
        throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_METADATA_MISSING");
    }
    if (entryBytes > maxBytes - graphBytes)
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_TOTAL_EXCEEDS_LIMIT");
    return graphBytes + entryBytes;
  }
  if (schema->second != ASSEMBLED_FILE_SET_SCHEMA || graph.filename() != "model.onnx")
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_SCHEMA_MISMATCH");
  if (std::filesystem::is_symlink(std::filesystem::symlink_status(graph)))
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_GRAPH_INVALID");
  const auto value = [&] (const char* key) -> const std::string& {
    const auto found = spec.metadata.find(key);
    if (found == spec.metadata.end() || found->second.empty())
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_METADATA_MISSING");
    return found->second;
  };
  const auto sizeValue = [&] (const char* key) {
    const auto& text = value(key);
    if (text.front() == '0' ||
        !std::all_of(text.begin(), text.end(), [] (unsigned char ch) {
          return ch >= '0' && ch <= '9';
        }))
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_SIZE_INVALID");
    return static_cast<std::uint64_t>(std::stoull(text));
  };
  const auto initializerBytes = sizeValue("externalInitializerBytes");
  const auto& graphDigest = value("assembledModelDigest");
  const auto& initializerDigest = value("externalInitializerDigest");
  const auto& setDigest = value("assembledFileSetDigest");
  if (sizeValue("assembledModelBytes") != graphBytes || initializerBytes > maxBytes - graphBytes ||
      !isSha256Digest(graphDigest) || !isSha256Digest(initializerDigest) ||
      !isSha256Digest(setDigest) ||
      assembledFileSetDigest(graphDigest, graphBytes, initializerDigest, initializerBytes) != setDigest)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_IDENTITY_INVALID");
  const auto initializer = graph.parent_path() / "model.onnx.data";
  requireAssemblyDirectoryUnderCacheRoot(cacheRoot, initializer);
  if (std::filesystem::is_symlink(std::filesystem::symlink_status(initializer)))
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_INITIALIZER_INVALID");
  const auto actualBytes = std::filesystem::file_size(initializer, error);
  if (error || actualBytes != initializerBytes ||
      !std::filesystem::is_regular_file(initializer, error) || error ||
      (verifyContents && (sha256File(graph, maxBytes, requireActive) != graphDigest ||
                          sha256File(initializer, initializerBytes, requireActive) !=
                            initializerDigest)))
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_INITIALIZER_INVALID");
  if (requireActive) requireActive();
  if (entryBytes > maxBytes - graphBytes - initializerBytes)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_TOTAL_EXCEEDS_LIMIT");
  return graphBytes + initializerBytes + entryBytes;
}

namespace {

bool
configureCanonicalOnnxEntries(const NativeSelectionProjectionV3& projection,
                              NativeModelRunnerSpec& spec, const std::filesystem::path& cacheRoot,
                              const NativeAssemblyControl& control)
{
  const auto binding = canonicalEntryBinding(projection);
  if (binding.empty()) return false;
  requireActiveAssembly(control);
  const auto base = std::filesystem::path(spec.path);
  auto bytes = readFile(base, control.maxAssembledBytes);
  NativePlaintextBufferGuard sourceGuard{bytes};
  if (sha256Hex(bytes) != spec.metadata.at("assembledModelDigest"))
    throw std::runtime_error("DI_NATIVE_ONNX_ENTRY_SOURCE_DIGEST");
  const auto external = spec.metadata.find("externalInitializerBytes");
  const auto initializerBytes = external == spec.metadata.end() ? 0 : std::stoull(external->second);
  auto contracts = nativeCanonicalOnnxEntryContracts(projection);
  auto table = NativeJson::array();
  extractNativeOnnxEntryGraphs(projection, bytes, initializerBytes, control,
    [&](const auto& step, auto child) {
      NativePlaintextBufferGuard entryGuard{child};
      const auto digest = sha256Hex(child);
      const auto file = "entry-" + digest.substr(7) + ".onnx";
      const auto path = base.parent_path() / file;
      requireAssemblyDirectoryUnderCacheRoot(cacheRoot, path);
      std::unique_lock<std::mutex> lock(nativeAssemblyFinalizationMutex);
      requireActiveAssembly(control);
      if (std::filesystem::is_symlink(std::filesystem::symlink_status(path)))
        throw std::runtime_error("DI_NATIVE_ONNX_ENTRY_PATH");
      if (!std::filesystem::exists(path)) writeFileAtomic(path, child);
      else if (sha256File(path, child.size(), control.requireActive) != digest)
        throw std::runtime_error("DI_NATIVE_ONNX_ENTRY_DIGEST");
      auto& entry = contracts.at(step.stepId);
      entry.relativeGraphPath = file;
      entry.graphDigest = digest;
      table.push_back(nativeCanonicalOnnxEntryRow(entry));
    });
  spec.metadata[NATIVE_ONNX_ENTRY_TABLE] = nativeCanonicalJson(table);
  spec.metadata["canonicalOnnxEntryBinding"] = binding;
  validateNativeOnnxEntryTable(projection, spec);
  validateNativeAssembledArtifactFiles(spec, cacheRoot, control.maxAssembledBytes,
                                       false, control.requireActive);
  return true;
}

} // namespace

struct NativePersistentRecipeResidencyIndex::State
{
  std::filesystem::path cacheRoot;
  std::filesystem::path indexRoot;
  mutable std::mutex mutex;
  bool complete = false;
  std::size_t pendingUpdates = 0;
};

namespace {

constexpr std::size_t MaxPersistentResidencyEntries = 16;
constexpr std::uint64_t MaxPersistentResidencyIndexBytes = 64 * 1024;
constexpr const char* PersistentResidencySchema =
  "ndnsf-di-persistent-residency-index-v1";
constexpr const char* PersistentResidencyMarker =
  "ndnsf-di-persistent-residency-complete-v1";

std::filesystem::path
persistentResidencyIndexPath(const std::filesystem::path& indexRoot,
                             const NativeJson& candidate)
{
  const auto encoded = nativeCanonicalJson(candidate);
  const auto digest = sha256Hex(std::vector<std::uint8_t>(encoded.begin(), encoded.end()));
  return indexRoot / (digest.substr(7) + ".json");
}

bool
validResidencyCandidate(const NativeJson& candidate)
{
  if (!candidate.is_object() || (candidate.size() != 7 && candidate.size() != 8))
    return false;
  for (const auto* field : {"artifact_digest", "model_manifest_digest", "graph_digest",
                            "role", "backend", "protection_epoch"}) {
    if (!candidate.contains(field) || !candidate.at(field).is_string() ||
        candidate.at(field).get<std::string>().empty())
      return false;
  }
  if (!candidate.contains("rank") || !candidate.at("rank").is_number_unsigned())
    return false;
  if (candidate.size() == 8) {
    if (!candidate.contains("verified_bytes"))
      return false;
    const auto& bytes = candidate.at("verified_bytes");
    if (!(bytes.is_number_unsigned() ||
          (bytes.is_number_integer() && bytes.get<std::int64_t>() >= 0)))
      return false;
  }
  return true;
}

std::string
jsonString(const NativeJson& value, const char* field)
{
  if (!value.is_object() || !value.contains(field) || !value.at(field).is_string())
    return {};
  return value.at(field).get<std::string>();
}

} // namespace

NativePersistentRecipeResidencyIndex::NativePersistentRecipeResidencyIndex(
  std::filesystem::path cacheRoot)
  : m_state(std::make_shared<State>())
{
  if (cacheRoot.empty())
    return;
  try {
    m_state->cacheRoot = std::filesystem::absolute(cacheRoot).lexically_normal();
    m_state->indexRoot = m_state->cacheRoot / ".placement-residency-v1";
    const auto marker = m_state->indexRoot / "owner.complete";
    std::error_code error;
    if (std::filesystem::is_regular_file(marker, error) && !error) {
      const auto bytes = readFile(marker, 128);
      const std::string value(bytes.begin(), bytes.end());
      m_state->complete = value == PersistentResidencyMarker;
      return;
    }
    const bool hasLegacyCache =
      std::filesystem::exists(m_state->cacheRoot / "assembled", error) ||
      std::filesystem::exists(m_state->cacheRoot / "protected", error);
    if (error || hasLegacyCache)
      return;
    std::filesystem::create_directories(m_state->indexRoot);
    const std::string markerValue = PersistentResidencyMarker;
    writeFileAtomic(marker, std::vector<std::uint8_t>(markerValue.begin(), markerValue.end()));
    m_state->complete = true;
  }
  catch (...) {
    m_state->complete = false;
  }
}

bool
NativePersistentRecipeResidencyIndex::beginUpdate() noexcept
{
  std::lock_guard<std::mutex> lock(m_state->mutex);
  if (!m_state->complete)
    return false;
  try {
    const std::string markerValue = "ndnsf-di-persistent-residency-incomplete-v1";
    writeFileAtomic(m_state->indexRoot / "owner.complete",
      std::vector<std::uint8_t>(markerValue.begin(), markerValue.end()));
    ++m_state->pendingUpdates;
    return true;
  }
  catch (...) {
    m_state->complete = false;
    return false;
  }
}

bool
NativePersistentRecipeResidencyIndex::record(
  const NativeProviderResidencyIdentityV4& identity,
  const std::filesystem::path& directory) noexcept
{
  std::lock_guard<std::mutex> lock(m_state->mutex);
  if (!m_state->complete || m_state->pendingUpdates == 0 || !identity.isValid()) {
    m_state->complete = false;
    return false;
  }
  try {
    requireAssemblyDirectoryUnderCacheRoot(m_state->cacheRoot, directory);
    const auto relative = std::filesystem::relative(directory, m_state->cacheRoot);
    if (relative.empty() || relative.is_absolute() ||
        relative.lexically_normal() != relative ||
        std::any_of(relative.begin(), relative.end(), [] (const auto& component) {
          return component == "..";
        })) {
      m_state->complete = false;
      return false;
    }
    const auto manifest = nativeParseJson([&] {
      const auto bytes = readFile(directory / "manifest.json", MaxAssemblyMetadataBytes);
      return std::string(bytes.begin(), bytes.end());
    }());
    if (jsonString(manifest, "artifactDigest") != identity.artifactDigest ||
        jsonString(manifest, "modelManifestDigest") != identity.modelManifestDigest ||
        jsonString(manifest, "graphDigest") != identity.graphDigest ||
        jsonString(manifest, "role") != identity.role ||
        !manifest.contains("rank") || manifest.at("rank") != identity.rank ||
        jsonString(manifest, "recipeDigest").empty()) {
      m_state->complete = false;
      return false;
    }

    const auto candidate = identity.candidateArtifact();
    const auto fileSetDigest = jsonString(manifest, "assembledFileSetDigest");
    if (jsonString(manifest, "schema") == ASSEMBLED_FILE_SET_SCHEMA) {
      NativeModelRunnerSpec fileSet;
      fileSet.path = (directory / "model.onnx").string();
      bindAssembledFileSetMetadata(manifest, fileSet);
      validateNativeAssembledArtifactFiles(fileSet, m_state->cacheRoot,
        std::numeric_limits<std::uint64_t>::max(), false);
    }
    const auto indexPath = persistentResidencyIndexPath(m_state->indexRoot, candidate);
    NativeJson index = NativeJson{{"schema", PersistentResidencySchema},
      {"candidate_artifact", candidate}, {"entries", NativeJson::array()}};
    std::error_code error;
    if (std::filesystem::exists(indexPath, error)) {
      if (error) {
        m_state->complete = false;
        return false;
      }
      const auto bytes = readFile(indexPath, MaxPersistentResidencyIndexBytes);
      index = nativeParseJson(std::string(bytes.begin(), bytes.end()));
      if (!index.is_object() || jsonString(index, "schema") != PersistentResidencySchema ||
          !index.contains("candidate_artifact") ||
          index.at("candidate_artifact") != candidate ||
          !index.contains("entries") || !index.at("entries").is_array() ||
          index.at("entries").size() > MaxPersistentResidencyEntries) {
        m_state->complete = false;
        return false;
      }
    }
    auto& entries = index["entries"];
    const auto relativeText = relative.generic_string();
    const auto existing = std::find_if(entries.begin(), entries.end(),
      [&relativeText, &identity] (const NativeJson& item) {
        return jsonString(item, "directory") == relativeText &&
          item.contains("device_set") && item.at("device_set") == identity.deviceSet;
      });
    const bool newEntry = existing == entries.end();
    if (newEntry) {
      if (entries.size() >= MaxPersistentResidencyEntries) {
        m_state->complete = false;
        return false;
      }
      entries.push_back(NativeJson{{"directory", relativeText},
        {"device_set", identity.deviceSet},
        {"recipe_digest", jsonString(manifest, "recipeDigest")}});
    }
    auto& recorded = newEntry ? entries.back() : *existing;
    if (!fileSetDigest.empty()) recorded["assembled_file_set_digest"] = fileSetDigest;
    else recorded.erase("assembled_file_set_digest");
    const auto serialized = nativeCanonicalJson(index);
    if (serialized.size() > MaxPersistentResidencyIndexBytes) {
      m_state->complete = false;
      return false;
    }
    const std::vector<std::uint8_t> bytes(serialized.begin(), serialized.end());
    std::filesystem::create_directories(m_state->indexRoot);
    writeFileAtomic(indexPath, bytes);
    --m_state->pendingUpdates;
    if (m_state->pendingUpdates == 0) {
      const std::string markerValue = PersistentResidencyMarker;
      writeFileAtomic(m_state->indexRoot / "owner.complete",
        std::vector<std::uint8_t>(markerValue.begin(), markerValue.end()));
    }
    return true;
  }
  catch (...) {
    m_state->complete = false;
    return false;
  }
}

NativeProviderResidencyOwnerResultV4
NativePersistentRecipeResidencyIndex::queryPlacementResidencyV4(
  const std::vector<NativeJson>& candidateArtifacts,
  const std::string& processEpoch,
  const std::uint64_t capturedAtMs,
  const std::uint64_t expiresAtMs) const
{
  NativeProviderResidencyOwnerResultV4 result{
    NativeProviderResidencyOwnerV4::PersistentRecipeCache, false, {}};
  if (candidateArtifacts.size() > MAX_NATIVE_PLACEMENT_CANDIDATE_ARTIFACTS ||
      processEpoch.empty() || expiresAtMs <= capturedAtMs ||
      !std::all_of(candidateArtifacts.begin(), candidateArtifacts.end(),
                   validResidencyCandidate))
    return result;
  std::lock_guard<std::mutex> lock(m_state->mutex);
  if (!m_state->complete || m_state->pendingUpdates != 0)
    return result;
  result.complete = true;
  // record() writes the concrete seven-field identity. A transfer size
  // is a planning input, and a portable ORT request can use either variant.
  std::vector<NativeJson> lookups;
  for (auto candidate : candidateArtifacts) {
    candidate.erase("verified_bytes");
    lookups.push_back(candidate);
    if (candidate.at("backend") == "onnxruntime") {
      for (const auto* variant : {"onnxruntime-cpu", "onnxruntime-cuda"}) {
        candidate["backend"] = variant;
        lookups.push_back(candidate);
      }
    }
  }
  for (const auto& candidate : lookups) {
    const auto indexPath = persistentResidencyIndexPath(m_state->indexRoot, candidate);
    std::error_code error;
    if (!std::filesystem::exists(indexPath, error)) {
      if (error) {
        result.complete = false;
        result.rows.clear();
        return result;
      }
      continue;
    }
    try {
      const auto bytes = readFile(indexPath, MaxPersistentResidencyIndexBytes);
      const auto index = nativeParseJson(std::string(bytes.begin(), bytes.end()));
      if (!index.is_object() || jsonString(index, "schema") != PersistentResidencySchema ||
          !index.contains("candidate_artifact") ||
          index.at("candidate_artifact") != candidate ||
          !index.contains("entries") || !index.at("entries").is_array() ||
          index.at("entries").size() > MaxPersistentResidencyEntries) {
        result.complete = false;
        result.rows.clear();
        return result;
      }
      for (const auto& item : index.at("entries")) {
        if (!item.is_object() || !item.contains("directory") ||
            !item.at("directory").is_string() || !item.contains("device_set") ||
            !item.at("device_set").is_array() ||
            !item.contains("recipe_digest") || !item.at("recipe_digest").is_string()) {
          result.complete = false;
          result.rows.clear();
          return result;
        }
        const std::filesystem::path relative(item.at("directory").get<std::string>());
        if (relative.empty() || relative.is_absolute() ||
            relative.lexically_normal() != relative ||
            std::any_of(relative.begin(), relative.end(), [] (const auto& component) {
              return component == "..";
            })) {
          result.complete = false;
          result.rows.clear();
          return result;
        }
        const auto directory = m_state->cacheRoot / relative;
        requireAssemblyDirectoryUnderCacheRoot(m_state->cacheRoot, directory);
        const auto manifestPath = directory / "manifest.json";
        if (!std::filesystem::is_regular_file(manifestPath))
          continue;
        const auto manifestBytes = readFile(manifestPath, MaxAssemblyMetadataBytes);
        const auto manifest = nativeParseJson(
          std::string(manifestBytes.begin(), manifestBytes.end()));
        if (jsonString(manifest, "artifactDigest") !=
              candidate.at("artifact_digest").get<std::string>() ||
            jsonString(manifest, "modelManifestDigest") !=
              candidate.at("model_manifest_digest").get<std::string>() ||
            jsonString(manifest, "graphDigest") !=
              candidate.at("graph_digest").get<std::string>() ||
            jsonString(manifest, "role") != candidate.at("role").get<std::string>() ||
            !manifest.contains("rank") || manifest.at("rank") != candidate.at("rank") ||
            jsonString(manifest, "recipeDigest") !=
              item.at("recipe_digest").get<std::string>()) {
          result.complete = false;
          result.rows.clear();
          return result;
        }
        auto modelPath = directory / "model.onnx";
        std::error_code modelError;
        if (!std::filesystem::is_regular_file(modelPath, modelError) || modelError) {
          modelPath = directory / "model.onnx.cipher";
          if (!std::filesystem::is_regular_file(modelPath, modelError) || modelError ||
              !std::filesystem::is_regular_file(directory / "manifest.signature"))
            continue;
        }
        requireAssemblyDirectoryUnderCacheRoot(m_state->cacheRoot, modelPath);
        const auto fileSetDigest = jsonString(manifest, "assembledFileSetDigest");
        if (jsonString(manifest, "schema") == ASSEMBLED_FILE_SET_SCHEMA) {
          if (jsonString(item, "assembled_file_set_digest") != fileSetDigest)
            throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_INDEX_MISMATCH");
          NativeModelRunnerSpec fileSet;
          fileSet.path = modelPath.string();
          bindAssembledFileSetMetadata(manifest, fileSet);
          validateNativeAssembledArtifactFiles(fileSet, m_state->cacheRoot,
            std::numeric_limits<std::uint64_t>::max(), false);
        }
        NativeProviderResidencyIdentityV4 identity{
          candidate.at("artifact_digest").get<std::string>(),
          candidate.at("model_manifest_digest").get<std::string>(),
          candidate.at("graph_digest").get<std::string>(),
          candidate.at("role").get<std::string>(),
          candidate.at("rank").get<std::uint64_t>(),
          candidate.at("backend").get<std::string>(),
          candidate.at("protection_epoch").get<std::string>(),
          item.at("device_set").get<std::vector<std::string>>()};
        if (!identity.isValid()) {
          result.complete = false;
          result.rows.clear();
          return result;
        }
        const auto relativeText = relative.generic_string() +
          (fileSetDigest.empty() ? std::string{} : "|" + fileSetDigest);
        const auto generationDigest = sha256Hex(
          std::vector<std::uint8_t>(relativeText.begin(), relativeText.end()));
        auto row = identity.makeRow(
          "ASSEMBLED", processEpoch, capturedAtMs, expiresAtMs,
          std::uint64_t{0}, 0.0, 0.0, processEpoch + ":" + generationDigest);
        if (std::find(result.rows.begin(), result.rows.end(), row) == result.rows.end())
          result.rows.push_back(std::move(row));
      }
    }
    catch (...) {
      result.complete = false;
      result.rows.clear();
      return result;
    }
  }
  std::sort(result.rows.begin(), result.rows.end(), [] (const NativeJson& left,
                                                        const NativeJson& right) {
    return nativeCanonicalJson(left) < nativeCanonicalJson(right);
  });
  return result;
}

struct NativeProtectedPlaintextCache::Shared
{
  struct Entry
  {
    std::string key;
    std::filesystem::path directory;
    std::filesystem::path plaintextPath;
    std::size_t leases = 0;
    std::uint64_t lastUse = 0;
    bool building = false;
    bool ready = false;
    bool invalidated = false;
    std::vector<NativeProviderResidencyIdentityV4> residencyIdentities;
    bool residencyIdentitiesComplete = true;
  };

  std::filesystem::path cacheDir;
  std::size_t maxEntries = 8;
  std::mutex mutex;
  std::condition_variable condition;
  std::map<std::string, std::shared_ptr<Entry>> entries;
  std::uint64_t useSequence = 0;
  bool stopped = false;
};

struct NativeProtectedPlaintextCache::Release
{
  std::shared_ptr<Shared> shared;
  std::string key;

  Release(std::shared_ptr<Shared> owner, std::string cacheKey)
    : shared(std::move(owner))
    , key(std::move(cacheKey))
  {}

  ~Release() noexcept
  {
    NativeProtectedPlaintextCache::releaseLease(shared, key);
  }
};

NativeProtectedPlaintextCache::Lease::~Lease() noexcept = default;
NativeProtectedPlaintextCache::Lease::Lease(Lease&& other) noexcept = default;
NativeProtectedPlaintextCache::Lease&
NativeProtectedPlaintextCache::Lease::operator=(Lease&& other) noexcept = default;

std::string
NativeProtectedPlaintextCacheKey::canonicalKey() const
{
  const auto frame = [] (const std::string& value) {
    return std::to_string(value.size()) + ":" + value;
  };
  return "NDNSF-DI/protected-plaintext/v1" +
    frame(encryptedArtifactDigest) + frame(modelManifestDigest) +
    frame(graphDigest) + frame(initializerDigest) + frame(role) +
    frame(recipeDigest) + frame(backendAbi) + frame(roleAssemblySpecDigest) +
    frame(keyReferenceDigest) + frame(entryKind);
}

NativeProtectedPlaintextCache::NativeProtectedPlaintextCache(
  std::filesystem::path cacheDir, const std::size_t maxEntries)
  : m_shared(std::make_shared<Shared>())
{
  if (cacheDir.empty())
    throw std::invalid_argument("protected plaintext cache directory is empty");
  m_shared->cacheDir = std::move(cacheDir);
  m_shared->maxEntries = std::max<std::size_t>(1, maxEntries);
}

NativeProtectedPlaintextCache::~NativeProtectedPlaintextCache() noexcept
{
  stop();
}

void
NativeProtectedPlaintextCache::releaseLease(
  const std::shared_ptr<Shared>& shared, const std::string& key) noexcept
{
  if (!shared)
    return;
  std::filesystem::path cleanup;
  {
    std::lock_guard<std::mutex> lock(shared->mutex);
    const auto it = shared->entries.find(key);
    if (it == shared->entries.end())
      return;
    const auto& entry = it->second;
    if (entry->leases != 0)
      --entry->leases;
    if (entry->leases == 0 && (shared->stopped || entry->invalidated)) {
      cleanup = entry->directory;
      shared->entries.erase(it);
    }
  }
  shared->condition.notify_all();
  if (!cleanup.empty())
    eraseProtectedPlaintextCacheDirectory(cleanup);
}

NativeProtectedPlaintextCache::Lease
NativeProtectedPlaintextCache::acquire(
  const NativeProtectedPlaintextCacheKey& key,
  const NativeRequestControl& control,
  const std::uint64_t maxPlaintextBytes,
  Build build,
  std::optional<NativeProviderResidencyIdentityV4> residencyIdentity)
{
  if (maxPlaintextBytes == 0 || !build)
    throw std::invalid_argument("protected plaintext cache build is invalid");
  control.requireActive();
  const auto keyText = key.canonicalKey();
  const auto keyDigest = sha256Hex(
    std::vector<std::uint8_t>(keyText.begin(), keyText.end()));
  const auto directory = m_shared->cacheDir / ".staging" /
    (std::string("protected-plaintext-") + keyDigest.substr(7));
  const auto plaintextPath = directory / "model.onnx";
  const auto rememberIdentity = [&residencyIdentity] (Shared::Entry& entry) {
    if (!residencyIdentity || !residencyIdentity->isValid()) {
      entry.residencyIdentitiesComplete = false;
      return;
    }
    const auto duplicate = std::any_of(entry.residencyIdentities.begin(),
      entry.residencyIdentities.end(), [&residencyIdentity] (const auto& existing) {
        return existing.candidateArtifact() == residencyIdentity->candidateArtifact() &&
          existing.deviceSet == residencyIdentity->deviceSet;
      });
    if (duplicate)
      return;
    if (entry.residencyIdentities.size() >= MAX_NATIVE_PLACEMENT_CANDIDATE_ARTIFACTS) {
      entry.residencyIdentitiesComplete = false;
      return;
    }
    entry.residencyIdentities.push_back(*residencyIdentity);
  };

  for (;;) {
    std::shared_ptr<Shared::Entry> entry;
    bool creator = false;
    bool hit = false;
    std::vector<std::filesystem::path> evicted;
    {
      std::unique_lock<std::mutex> lock(m_shared->mutex);
      if (m_shared->stopped)
        throw std::runtime_error("DI_PROTECTED_PLAINTEXT_CACHE_STOPPED");
      const auto found = m_shared->entries.find(keyText);
      if (found != m_shared->entries.end()) {
        entry = found->second;
        if (entry->building) {
          while (!m_shared->stopped && entry->building) {
            if ((control.cancelled && control.cancelled()) ||
                std::chrono::steady_clock::now() >= control.deadline)
              throw std::runtime_error("DI_PROTECTED_PLAINTEXT_CACHE_WAIT_CANCELLED");
            if (m_shared->condition.wait_until(lock, control.deadline) ==
                  std::cv_status::timeout && entry->building)
              throw std::runtime_error("DI_PROTECTED_PLAINTEXT_CACHE_WAIT_TIMEOUT");
          }
          if (m_shared->stopped)
            throw std::runtime_error("DI_PROTECTED_PLAINTEXT_CACHE_STOPPED");
          continue;
        }
        std::error_code error;
        const auto size = std::filesystem::file_size(entry->plaintextPath, error);
        if (entry->ready && !error && size != 0 && size <= maxPlaintextBytes &&
            std::filesystem::is_regular_file(entry->plaintextPath, error) && !error) {
          rememberIdentity(*entry);
          ++entry->leases;
          entry->lastUse = ++m_shared->useSequence;
          hit = true;
        }
        else if (entry->leases == 0) {
          evicted.push_back(entry->directory);
          m_shared->entries.erase(found);
          entry.reset();
        }
        else {
          throw std::runtime_error("DI_PROTECTED_PLAINTEXT_CACHE_ACTIVE_FILE_INVALID");
        }
      }
      if (!hit && !entry) {
        for (auto it = m_shared->entries.begin();
             it != m_shared->entries.end() &&
             m_shared->entries.size() >= m_shared->maxEntries;) {
          const auto& candidate = it->second;
          if (!candidate->building && candidate->leases == 0) {
            evicted.push_back(candidate->directory);
            it = m_shared->entries.erase(it);
          }
          else {
            ++it;
          }
          if (m_shared->entries.size() < m_shared->maxEntries)
            break;
        }
        entry = std::make_shared<Shared::Entry>();
        entry->key = keyText;
        entry->directory = directory;
        entry->plaintextPath = plaintextPath;
        entry->leases = 1;
        entry->lastUse = ++m_shared->useSequence;
        entry->building = true;
        rememberIdentity(*entry);
        m_shared->entries.emplace(keyText, entry);
        creator = true;
      }
    }
    for (const auto& path : evicted)
      eraseProtectedPlaintextCacheDirectory(path);
    if (hit) {
      Lease result(plaintextPath, true,
                   std::make_shared<Release>(m_shared, keyText));
      control.requireActive();
      return result;
    }
    if (!creator)
      continue;

    bool built = false;
    bool existing = false;
    try {
      control.requireActive();
      std::filesystem::create_directories(directory);
      std::error_code directoryPermissionError;
      std::filesystem::permissions(
        directory,
        std::filesystem::perms::owner_read |
          std::filesystem::perms::owner_write |
          std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace, directoryPermissionError);
      if (directoryPermissionError)
        throw std::runtime_error("DI_PROTECTED_PLAINTEXT_DIRECTORY_PERMISSIONS_FAILED");
      markNativeArtifactStagingLease(directory);
      std::error_code error;
      const auto existingSize = std::filesystem::file_size(plaintextPath, error);
      existing = !error && existingSize != 0 && existingSize <= maxPlaintextBytes &&
        std::filesystem::is_regular_file(plaintextPath, error) && !error;
      if (!existing)
        build(plaintextPath);
      std::error_code permissionError;
      std::filesystem::permissions(
        plaintextPath,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace, permissionError);
      if (permissionError)
        throw std::runtime_error("DI_PROTECTED_PLAINTEXT_PERMISSIONS_FAILED");
      const auto finalSize = std::filesystem::file_size(plaintextPath, error);
      if (error || finalSize == 0 || finalSize > maxPlaintextBytes ||
          !std::filesystem::is_regular_file(plaintextPath, error) || error)
        throw std::runtime_error("DI_PROTECTED_PLAINTEXT_CACHE_FILE_INVALID");
      control.requireActive();
      built = true;
    }
    catch (...) {
      {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        const auto found = m_shared->entries.find(keyText);
        if (found != m_shared->entries.end() && found->second == entry)
          m_shared->entries.erase(found);
      }
      m_shared->condition.notify_all();
      eraseProtectedPlaintextCacheDirectory(directory);
      throw;
    }
    if (!built)
      throw std::runtime_error("DI_PROTECTED_PLAINTEXT_CACHE_BUILD_FAILED");
    {
      std::lock_guard<std::mutex> lock(m_shared->mutex);
      const auto found = m_shared->entries.find(keyText);
      if (found == m_shared->entries.end() || found->second != entry ||
          m_shared->stopped || entry->invalidated) {
        if (found != m_shared->entries.end() && found->second == entry)
          m_shared->entries.erase(found);
        m_shared->condition.notify_all();
        eraseProtectedPlaintextCacheDirectory(directory);
        throw std::runtime_error("DI_PROTECTED_PLAINTEXT_CACHE_STOPPED");
      }
      entry->building = false;
      entry->ready = true;
    }
    m_shared->condition.notify_all();
    return Lease(plaintextPath, existing,
                 std::make_shared<Release>(m_shared, keyText));
  }
}

NativeProviderResidencyOwnerResultV4
NativeProtectedPlaintextCache::queryPlacementResidencyV4(
  const std::vector<NativeJson>& candidateArtifacts,
  const std::string& processEpoch,
  const std::uint64_t capturedAtMs,
  const std::uint64_t expiresAtMs) const
{
  NativeProviderResidencyOwnerResultV4 result{
    NativeProviderResidencyOwnerV4::ProtectedPlaintextCache, false, {}};
  if (candidateArtifacts.size() > MAX_NATIVE_PLACEMENT_CANDIDATE_ARTIFACTS ||
      processEpoch.empty() || expiresAtMs <= capturedAtMs)
    return result;
  for (const auto& candidate : candidateArtifacts) {
    if (!candidate.is_object() || (candidate.size() != 7 && candidate.size() != 8))
      return result;
    if (candidate.size() == 8) {
      if (!candidate.contains("verified_bytes"))
        return result;
      const auto& bytes = candidate.at("verified_bytes");
      if (!(bytes.is_number_unsigned() ||
            (bytes.is_number_integer() && bytes.get<std::int64_t>() >= 0)))
        return result;
    }
  }

  const auto shared = m_shared;
  std::lock_guard<std::mutex> lock(shared->mutex);
  if (shared->stopped)
    return result;
  result.complete = true;
  for (const auto& item : shared->entries) {
    const auto& entry = *item.second;
    if (entry.building || !entry.ready || entry.invalidated)
      continue;
    if (!entry.residencyIdentitiesComplete || entry.residencyIdentities.empty()) {
      result.complete = false;
      result.rows.clear();
      return result;
    }
    std::error_code error;
    const auto size = std::filesystem::file_size(entry.plaintextPath, error);
    if (error || size == 0 ||
        !std::filesystem::is_regular_file(entry.plaintextPath, error) || error)
      continue;
    for (const auto& identity : entry.residencyIdentities) {
      const bool matches = std::any_of(candidateArtifacts.begin(), candidateArtifacts.end(),
        [&identity] (const NativeJson& candidate) {
          return identity.matchesCandidateArtifact(candidate);
        });
      if (!matches)
        continue;
      const auto privateGeneration = sha256Hex(
        std::vector<std::uint8_t>(entry.key.begin(), entry.key.end()));
      auto row = identity.makeRow(
        "ASSEMBLED", processEpoch, capturedAtMs, expiresAtMs,
        std::uint64_t{0}, 0.0, 0.0, processEpoch + ":" + privateGeneration);
      if (std::find(result.rows.begin(), result.rows.end(), row) == result.rows.end())
        result.rows.push_back(std::move(row));
    }
  }
  std::sort(result.rows.begin(), result.rows.end(), [] (const NativeJson& left,
                                                        const NativeJson& right) {
    return nativeCanonicalJson(left) < nativeCanonicalJson(right);
  });
  return result;
}

void
NativeProtectedPlaintextCache::invalidate(
  const NativeProtectedPlaintextCacheKey& key) noexcept
{
  const auto keyText = key.canonicalKey();
  std::filesystem::path cleanup;
  {
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    const auto found = m_shared->entries.find(keyText);
    if (found == m_shared->entries.end())
      return;
    found->second->invalidated = true;
    if (!found->second->building && found->second->leases == 0) {
      cleanup = found->second->directory;
      m_shared->entries.erase(found);
    }
  }
  m_shared->condition.notify_all();
  if (!cleanup.empty())
    eraseProtectedPlaintextCacheDirectory(cleanup);
}

void
NativeProtectedPlaintextCache::stop() noexcept
{
  if (!m_shared)
    return;
  std::vector<std::filesystem::path> cleanup;
  {
    std::lock_guard<std::mutex> lock(m_shared->mutex);
    if (m_shared->stopped)
      return;
    m_shared->stopped = true;
    for (auto it = m_shared->entries.begin(); it != m_shared->entries.end();) {
      const auto& entry = it->second;
      entry->invalidated = true;
      if (!entry->building && entry->leases == 0) {
        cleanup.push_back(entry->directory);
        it = m_shared->entries.erase(it);
      }
      else {
        ++it;
      }
    }
  }
  m_shared->condition.notify_all();
  for (const auto& path : cleanup)
    eraseProtectedPlaintextCacheDirectory(path);
}

void
withNativeArtifactDirectoryFinalization(const std::string& directory,
                                        const std::function<void()>& action)
{
  std::lock_guard<std::mutex> lock(nativeAssemblyFinalizationMutex);
  action();
}

std::optional<NativeModelRunnerSpec>
tryLoadNativeCanonicalOnnxRoleFromCache(
  const NativeSelectionProjectionV3& projection,
  const NativeCanonicalOnnxAssemblerOptions& options,
  const std::string& canonicalSourceName,
  const std::string& canonicalSourceDigest)
{
  return tryLoadNativeCanonicalOnnxRoleFromCache(
    NativeCanonicalOnnxFetchers{}, projection, options, canonicalSourceName,
    canonicalSourceDigest);
}

void
validateNativeAutomaticCachedRunnerSource(
  ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
  const NativeSelectionProjectionV3& projection, const NativeModelRunnerSpec& spec,
  const NativeCanonicalOnnxAssemblerOptions& options)
{
  if (!projection.automaticShapeSeed) return;
  if (options.assemblyTimeoutMs == 0 || options.assemblyTimeoutMs > nativeMaxGrantTtlMs())
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_LIMITS_INVALID");
  NativeAssemblyControl control;
  control.deadline = std::min(ctx.assignment().workDeadline,
    std::chrono::steady_clock::now() + std::chrono::milliseconds(options.assemblyTimeoutMs));
  control.maxSourceBytes = projection.assemblyContract().maxSourceBytes;
  control.maxAssembledBytes = std::min(projection.assemblyContract().maxAssembledBytes,
                                     NativeCanonicalMaterialPublicationMaxBytes);
  control.requireActive = [&] {
    if (!ctx.hasCurrentWorkAuthority() || (ctx.isStreamed() && ctx.streamCancelled()))
      throw std::runtime_error("DI_NATIVE_REQUEST_CANCELLED_OR_EXPIRED");
    requireActiveAssembly(options, projection.deadlineMs);
  };
  validateAutomaticOnnxRunnerSource(spec, projection, control);
}

namespace {

bool
usesFilesystemMaterials(const NativeSelectionProjectionV3& projection,
                        const NativeCanonicalOnnxAssemblerOptions& options)
{
  if (options.cacheCompatibilitySourceDir.empty() || projection.canonicalArtifactName.empty())
    return false;
  const ndn::Name root(projection.canonicalArtifactName);
  return root.size() >= 2 && root[-2] == ndn::name::Component("OBJECT");
}

NativeCanonicalOnnxFetchers
effectiveFilesystemMaterialFetchers(const NativeCanonicalOnnxFetchers& base,
                                    const NativeSelectionProjectionV3& projection,
                                    const NativeCanonicalOnnxAssemblerOptions& options)
{
  if (!usesFilesystemMaterials(projection, options)) return base;
  const ndn::Name root(projection.canonicalArtifactName);
  const auto prefix = root.getPrefix(-2);
  const auto read = [options, prefix, deadline = projection.deadlineMs] (
      const ndn::Name& name, std::uint64_t maxBytes) {
    requireActiveAssembly(options, deadline);
    auto payload = readNativeFilesystemArtifact(options.cacheCompatibilitySourceDir,
                                                prefix, name, maxBytes);
    requireActiveAssembly(options, deadline);
    return payload;
  };
  auto result = base;
  result.getArtifact = [read, root] (const ndn::Name& name) -> std::optional<ndn::Buffer> {
    if (name != root) return std::nullopt;
    return read(name, 4096);
  };
  const auto limit = std::min<std::uint64_t>({NativeCanonicalMaterialPublicationMaxBytes,
    projection.assemblyContract().maxSourceBytes, projection.assemblyContract().maxAssembledBytes});
  result.fetchEncryptedLargeData = [read, limit,
    service = ndn::Name(projection.plan.serviceName)] (
      const ndn::Name& name, const ndn::Name& requestedService) -> std::optional<ndn::Buffer> {
    if (!requestedService.empty() && requestedService != service) return std::nullopt;
    return read(name, limit);
  };
  return result;
}

NativeCanonicalOnnxFetchers
canonicalOnnxFetchersFor(ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
                        const NativeSelectionProjectionV3& projection)
{
  NativeCanonicalOnnxFetchers fetchers;
  const auto storedObjectKeys = projection.storedModelObjectKeyLease;
  if (static_cast<bool>(storedObjectKeys) !=
      !projection.storedModelCacheIdentity.empty())
    throw std::runtime_error("DI_STORED_MODEL_KEY_CACHE_IDENTITY_MISMATCH");
  fetchers.getArtifact = [&ctx, storedObjectKeys] (const ndn::Name& name) {
    if (storedObjectKeys) {
      if (!storedObjectKeys->contains(name))
        throw std::runtime_error("DI_STORED_MODEL_OBJECT_KEY_MISSING");
      return nativeFetchAndOpenStoredModelObjectCurrent(
        ctx, *storedObjectKeys, name, ctx.assignment().workDeadline);
    }
    return ctx.getArtifact(name);
  };
  fetchers.fetchEncryptedLargeData = [&ctx, storedObjectKeys] (
      const ndn::Name& name, const ndn::Name& service) {
    if (!service.empty() && service != ctx.assignment().service)
      return std::optional<ndn::Buffer>{};
    if (storedObjectKeys) {
      if (!storedObjectKeys->contains(name))
        throw std::runtime_error("DI_STORED_MODEL_OBJECT_KEY_MISSING");
      return nativeFetchAndOpenStoredModelObjectCurrent(
        ctx, *storedObjectKeys, name,
        ctx.assignment().workDeadline, true);
    }
    return ctx.fetchEncryptedLargeDataCurrent(name, ctx.assignment().workDeadline);
  };
  return fetchers;
}

} // namespace

NativeRequestControl
makeNativeAssemblyControl(ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
                          const NativeSelectionProjectionV3& projection)
{
  using namespace std::chrono;
  NativeRequestControl control;
  control.requestId = projection.requestId;
  control.attempt = projection.attempt;
  const auto now = steady_clock::now();
  const auto wall = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
  const auto start = static_cast<std::uint64_t>(std::max<std::int64_t>(0, wall));
  const auto remaining = projection.deadlineMs > start ? projection.deadlineMs - start : 0;
  control.deadline = ctx.assignment().workDeadline;
  if (now < control.deadline &&
      remaining <= static_cast<std::uint64_t>(duration_cast<milliseconds>(
        control.deadline - now).count()))
    control.deadline = now + milliseconds(remaining);
  // Non-publishing stages also lose work authority on authenticated cancellation.
  control.cancelled = [&ctx] {
    return !ctx.hasCurrentWorkAuthority() || (ctx.isStreamed() && ctx.streamCancelled());
  };
  return control;
}

std::optional<NativeModelRunnerSpec>
tryLoadNativeCanonicalOnnxRoleFromCache(
  ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
  const NativeSelectionProjectionV3& projection,
  const NativeCanonicalOnnxAssemblerOptions& options,
  const std::string& canonicalSourceName,
  const std::string& canonicalSourceDigest)
{
  const auto fetchers = canonicalOnnxFetchersFor(ctx, projection);
  auto effective = options;
  effective.shouldCancel = [&ctx, configured = options.shouldCancel,
                           automatic = projection.automaticShapeSeed.has_value()] {
    return (configured && configured()) || (ctx.isStreamed() && ctx.streamCancelled()) ||
           (automatic && !ctx.hasCurrentWorkAuthority());
  };
  return tryLoadNativeCanonicalOnnxRoleFromCache(
    fetchers, projection, effective, canonicalSourceName, canonicalSourceDigest);
}

namespace {

void
validateCanonicalRootPayload(const std::optional<ndn::Buffer>& payload,
                             const NativeSelectionProjectionV3& projection)
{
  const auto& recipe = projection.assemblyContract();
  if (!payload || payload->empty() || payload->size() > recipe.maxSourceBytes ||
      payload->size() > MaxAssemblyMetadataBytes ||
      payload->size() > recipe.maxAssembledBytes)
    throw std::runtime_error("DI_CANONICAL_ROOT_UNAVAILABLE");
  if (sha256Hex(*payload) != recipe.modelManifestDigest)
    throw std::runtime_error("DI_CANONICAL_ROOT_DIGEST_MISMATCH");
  validateBoundedMaterialJson(*payload, "DI_CANONICAL_ROOT_SCHEMA_MISMATCH");
  if (projection.automaticShapeSeed) {
    // PropertyTree erases JSON primitive types. Check automatic declarations
    // before its legacy numeric reader can turn a malformed value into zero.
    const auto root = nativeParseJson(std::string(payload->begin(), payload->end()), 64);
    const auto metadata = root.find("metadata");
    if (metadata == root.end() || !metadata->is_object() ||
        !metadata->contains("materialManifestDataName"))
      throw std::runtime_error("DI_AUTOMATIC_SOURCE_METADATA_MISSING");
    const auto validString = [] (const NativeJson& value, const char* field) {
      const auto found = value.find(field);
      return found != value.end() && found->is_string() && !found->get<std::string>().empty();
    };
    const auto validSize = [] (const NativeJson& value, const char* field) {
      const auto found = value.find(field);
      return found != value.end() && found->is_number_unsigned() &&
             found->get<std::uint64_t>() != 0;
    };
    if (!validString(root, "modelIdentityDigest") || !validString(root, "modelName") ||
        !validString(*metadata, "canonicalSourceDigest") ||
        !validSize(*metadata, "canonicalSourceBytes") ||
        !validString(*metadata, "materialManifestDataName") ||
        !validString(*metadata, "materialManifestDigest") ||
        !validString(*metadata, "materialIdentityDigest") ||
        !validSize(*metadata, "materialManifestBytes"))
      throw std::runtime_error("DI_AUTOMATIC_SOURCE_ROOT_METADATA_INVALID");
    const auto initializerBytes = metadata->find("canonicalInitializerBytes");
    const auto initializerDigest = metadata->find("canonicalInitializerObjectDigest");
    if ((initializerBytes == metadata->end()) != (initializerDigest == metadata->end()) ||
        (initializerBytes != metadata->end() &&
         (!initializerBytes->is_number_unsigned() || !initializerDigest->is_string())))
      throw std::runtime_error("DI_AUTOMATIC_SOURCE_ROOT_METADATA_INVALID");
    const auto inlineObjects = metadata->find("materialObjects");
    if (inlineObjects != metadata->end()) {
      if (!inlineObjects->is_array())
        throw std::runtime_error("DI_AUTOMATIC_SOURCE_ROOT_METADATA_INVALID");
    }
    else if (!validString(*metadata, "materialReceiptDataName") ||
             !validString(*metadata, "materialReceiptDigest") ||
             !validSize(*metadata, "materialReceiptBytes")) {
      throw std::runtime_error("DI_AUTOMATIC_SOURCE_ROOT_METADATA_INVALID");
    }
  }
}

void
validateCanonicalRootHeader(const boost::property_tree::ptree& root,
                            const NativeSelectionProjectionV3& projection,
                            bool cacheCompatibilityMode = false)
{
  if (!cacheCompatibilityMode &&
      (root.get<std::string>("schema", "") != "ndnsf-di-canonical-model-manifest-v1" ||
       root.get<std::string>("state", "") != "ACTIVE"))
    throw std::runtime_error("DI_CANONICAL_ROOT_SCHEMA_MISMATCH");
  if (root.get<std::string>("artifactProfileDigest", "") !=
      projection.assemblyContract().artifactProfileDigest)
    throw std::runtime_error("DI_CANONICAL_ROOT_PROFILE_MISMATCH");
}

AutomaticOnnxSourceBinding
automaticSourceForMaterial(const NativeCanonicalSource::MaterialManifest& manifest,
                           const boost::property_tree::ptree& root,
                           const NativeSelectionProjectionV3& projection,
                           const NativeAssemblyControl& control)
{
  control.requireActive();
  const auto metadata = root.get_child_optional("metadata");
  if (!metadata || manifest.schema != "ndnsf-di-canonical-material-manifest-v2" ||
      manifest.automaticSourceJson.empty())
    throw std::runtime_error("DI_AUTOMATIC_SOURCE_METADATA_MISSING");
  if (manifest.sourceDigest != firstString(*metadata, {"canonicalSourceDigest"}) ||
      manifest.graphDigest != projection.assemblyContract().graphDigest ||
      manifest.initializerDigest != projection.assemblyContract().canonicalInitializerDigest ||
      manifest.manifestDigest != firstString(*metadata, {"materialIdentityDigest"}) ||
      manifest.manifestDigest != firstString(*metadata, {"materialManifestDigest"}))
    throw std::runtime_error("DI_CANONICAL_MATERIAL_IDENTITY_MISMATCH");
  auto binding = AutomaticOnnxSourceBinding::fromSourceMetadata(
    nativeParseJson(manifest.automaticSourceJson, 64), manifest.sourceDigest,
    firstUint64(*metadata, {"canonicalInitializerBytes"}),
    firstString(*metadata, {"canonicalInitializerObjectDigest"}), control);
  if (binding.sourceContract().sourceDigest != root.get<std::string>("modelIdentityDigest", ""))
    throw std::runtime_error("DI_AUTOMATIC_SOURCE_MODEL_IDENTITY_MISMATCH");
  (void)admitAutomaticOnnxProjection(binding, projection, control);
  return binding;
}

AutomaticOnnxSourceBinding
loadAutomaticCachedSource(const NativeCanonicalOnnxFetchers& fetchers,
                          const boost::property_tree::ptree& root,
                          const NativeSelectionProjectionV3& projection,
                          const NativeAssemblyControl& control)
{
  control.requireActive();
  const auto metadata = root.get_child_optional("metadata");
  if (!metadata) throw std::runtime_error("DI_AUTOMATIC_SOURCE_METADATA_MISSING");
  const auto name = firstString(*metadata, {"materialManifestDataName"});
  const auto digest = firstString(*metadata, {"materialManifestDigest"});
  const auto bytes = firstUint64(*metadata, {"materialManifestBytes"});
  if (name.empty() || !isSha256Digest(digest) || bytes == 0 ||
      bytes > NativeCanonicalMaterialPublicationMaxBytes || bytes > control.maxSourceBytes ||
      !nativeCanonicalMaterialParseReservation(bytes, 0, control.maxAssembledBytes))
    throw std::runtime_error("DI_CANONICAL_MATERIAL_MANIFEST_UNAVAILABLE");
  auto payload = fetchers.fetchEncryptedLargeData(ndn::Name(name),
                                                 ndn::Name(projection.plan.serviceName));
  std::vector<std::uint8_t> absent;
  NativePlaintextBufferGuard scrubber{payload ? *payload : absent};
  if (!payload || payload->size() != bytes || sha256Hex(*payload) != digest)
    throw std::runtime_error("DI_CANONICAL_MATERIAL_MANIFEST_UNAVAILABLE");
  control.requireActive();
  validateBoundedMaterialJson(*payload, "DI_CANONICAL_MATERIAL_MANIFEST_INVALID");
  const auto manifest = parseNativeCanonicalMaterialManifest(*payload);
  return automaticSourceForMaterial(*manifest, root, projection, control);
}

} // namespace

std::optional<NativeModelRunnerSpec>
tryLoadNativeCanonicalOnnxRoleFromCache(
  const NativeCanonicalOnnxFetchers& configuredFetchers,
  const NativeSelectionProjectionV3& projection,
  const NativeCanonicalOnnxAssemblerOptions& options,
  const std::string& canonicalSourceName,
  const std::string& canonicalSourceDigest)
{
  validateNativeAutomaticSelectionBinding(projection);
  if (projection.automaticShapeSeed)
    (void)automaticOnnxIoContractForProjection(projection);
  const auto fetchers = effectiveFilesystemMaterialFetchers(configuredFetchers, projection, options);
  if (options.cacheDir.empty() || options.providerIdentity.empty())
    return std::nullopt;
  const bool protectedRole = projection.assemblyContract().protectionEpoch != "plaintext-v1";
  std::string keyReferenceDigest;
  if (protectedRole) {
    if (!options.protectedRuntime ||
        (options.protectedRuntime->state() != ProtectedRuntimeState::GrantVerified &&
         options.protectedRuntime->state() != ProtectedRuntimeState::HostPlaintextLeased &&
         options.protectedRuntime->state() != ProtectedRuntimeState::DevicePlaintextLeased)) {
      throw std::runtime_error(
        "DI_PROTECTED_GRANT_UNAVAILABLE: assembled cache requires an authorized runtime");
    }
    if (options.roleAssemblySpecDigest.empty())
      throw std::runtime_error("DI_PROTECTED_ROLE_ASSEMBLY_SPEC_MISSING");
    const auto keyReference = options.protectedRuntime->keyReference();
    if (!keyReference)
      throw std::runtime_error("DI_PROTECTED_KEY_REFERENCE_UNAVAILABLE");
    keyReferenceDigest = keyReference->digest();
  }
  requireActiveAssembly(options, projection.deadlineMs);
  // Selection remains the authorization boundary. The recipe digest is known
  // before assembly and binds the model root, graph, role/layer node set,
  // tensor boundary, initializer, backend, and assembler profile. The output
  // model digest is only learned after assembly and is checked from the cache
  // manifest below; it cannot be the lookup key.
  static_cast<void>(canonicalSourceName);
  static_cast<void>(canonicalSourceDigest);
  if (!isSha256Digest(projection.assemblyContract().recipeDigest))
    return std::nullopt;
  validateNativeQwenTensorAssembly(projection.assemblyContract(), projection.plan.stageLayout);
  qwen::validateQwenFullKRankPorts(projection.plan, projection.assemblyContract().selectedRole,
                                 projection.assemblyContract().layerEnd);

  if (options.assemblyTimeoutMs == 0 || options.assemblyTimeoutMs > nativeMaxGrantTtlMs())
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_LIMITS_INVALID");
  const auto cacheWallNow = nowMs();
  const auto cacheRemainingMs = projection.deadlineMs == 0 ? options.assemblyTimeoutMs :
    (projection.deadlineMs > cacheWallNow ? projection.deadlineMs - cacheWallNow : 0);
  const NativeAssemblyControl cacheControl{
    std::chrono::steady_clock::now() + std::chrono::milliseconds(
      std::min<std::uint64_t>(options.assemblyTimeoutMs, cacheRemainingMs)),
    [&] { requireActiveAssembly(options, projection.deadlineMs); },
    projection.assemblyContract().maxSourceBytes, projection.assemblyContract().maxAssembledBytes};

  std::optional<boost::property_tree::ptree> verifiedCurrentRoot;
  const auto currentRoot = [&] () -> const boost::property_tree::ptree& {
    if (!verifiedCurrentRoot) {
      const auto payload = fetchers.getArtifact(ndn::Name(projection.canonicalArtifactName));
      validateCanonicalRootPayload(payload, projection);
      std::istringstream input(std::string(payload->begin(), payload->end()));
      boost::property_tree::ptree root;
      boost::property_tree::read_json(input, root);
      validateCanonicalRootHeader(root, projection);
      requireActiveAssembly(options, projection.deadlineMs);
      verifiedCurrentRoot.emplace(std::move(root));
    }
    return *verifiedCurrentRoot;
  };

  const auto cacheRoot = std::filesystem::path(options.cacheDir);
  const auto roleRoot = cacheRoot / (protectedRole ? "protected" : "assembled") / safeRole(
    projection.assemblyContract().selectedRole);
  const auto& assemblyRole = projection.assemblyContract();
  const bool cudaWholeGraphLowering = usesCudaWholeGraphLowering(projection);
  const bool sourceProgram = !assemblyRole.sourceTransformV1.empty() &&
    nativeParseJson(assemblyRole.sourceTransformV1).value("schema", std::string{}) ==
      NATIVE_SOURCE_ENTRY_PROGRAM_V1;
  const bool verifyDerivedFfn = !assemblyRole.sourceTransformV1.empty() &&
    (sourceProgram ||
     NativeOnnxSourceTransformV1::parse(assemblyRole.sourceTransformV1).kind == "ffn-pair-partial");
  const auto plaintextLeaf =
    assembledCacheLeaf(assemblyRole, canonicalAssembledCacheKey(projection).substr(7));
  const auto stablePlaintextDirectory = cacheRoot / "assembled" / safeRole(
    assemblyRole.selectedRole) / plaintextLeaf;
  bool persistentPlaintextArtifact = false;
  std::filesystem::path directory;
  if (protectedRole && std::filesystem::is_directory(stablePlaintextDirectory)) {
    // The stable local assembled cache is deliberately plaintext: the current
    // Selection/grant remains the authorization boundary, while the immutable
    // model identity is addressed by the recipe digest.  Do not bind this
    // disk identity to a request-scoped ProtectedRuntime key reference.
    directory = stablePlaintextDirectory;
    persistentPlaintextArtifact = true;
  }
  else {
    directory = roleRoot /
      (protectedRole
         ? assembledCacheLeaf(assemblyRole, protectedAssembledCacheKey(
             projection, options.roleAssemblySpecDigest, keyReferenceDigest))
         : plaintextLeaf);
  }
  std::error_code error;
  bool reboundPublication = false;
  auto cachedRecipeDigest = projection.assemblyContract().recipeDigest;
  auto cachedManifestDigest = projection.assemblyContract().modelManifestDigest;
  if (!std::filesystem::is_directory(directory, error) || error) {
    // A publication certificate also contains retrieval references. Prove the
    // complete assembly recipe unchanged before reusing a different certificate.
    const auto& currentRecipe = projection.assemblyContract();
    if (nativePlanningDigest(canonicalNativeOnnxRecipeJson(currentRecipe)) !=
        currentRecipe.recipeDigest || !fetchers.getArtifact ||
        !options.cacheCompatibilitySourceDir.empty() ||
        projection.canonicalArtifactName.empty())
      return std::nullopt;
    const auto& root = currentRoot();
    const auto sourceMetadata = root.get_child_optional("metadata");
    const auto currentSourceDigest = sourceMetadata
      ? firstString(*sourceMetadata, {"canonicalSourceDigest", "canonical_source_digest",
                                      "sourceDigest", "source_digest"}) : std::string{};
    if (currentSourceDigest.empty() || !sourceMetadata ||
        firstUint64(*sourceMetadata, {"canonicalSourceBytes", "canonical_source_bytes",
                                     "sourceBytes", "source_bytes"}) == 0)
      throw std::runtime_error("DI_CANONICAL_SOURCE_METADATA_MISSING");
    const auto modelName = root.get<std::string>("modelName", projection.plan.modelName);
    const auto modelDigest = root.get<std::string>("modelIdentityDigest", "");
    if (modelName.empty() || modelDigest.empty())
      throw std::runtime_error("DI_CANONICAL_ROOT_MODEL_IDENTITY_MISSING");
    const auto plaintextRoleRoot = cacheRoot / "assembled" / safeRole(
      currentRecipe.selectedRole);
    constexpr std::size_t MAX_PUBLICATION_REUSE_CANDIDATES = 128;
    std::size_t inspected = 0;
    error.clear();
    std::filesystem::directory_iterator entry(plaintextRoleRoot, error);
    const std::filesystem::directory_iterator end;
    for (; !error && entry != end && inspected < MAX_PUBLICATION_REUSE_CANDIDATES;
         entry.increment(error), ++inspected) {
      requireActiveAssembly(options, projection.deadlineMs);
      try {
        const auto candidate = entry->path();
        requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, candidate);
        const auto manifestPath = candidate / "manifest.json";
        requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, manifestPath);
        const auto manifest = readJson(manifestPath);
        const auto previousRoot = firstString(manifest, {"modelManifestDigest"});
        const auto previousRecipe = firstString(manifest, {"recipeDigest"});
        const auto previousCacheKey = cudaWholeGraphLowering
          ? nativePlanningDigest(previousRecipe + "/" + CUDA_WHOLE_GRAPH_LOWERING)
          : previousRecipe;
        if (!isSha256Digest(previousRoot) || !isSha256Digest(previousRecipe) ||
            firstString(manifest, {"modelName"}) != modelName ||
            firstString(manifest, {"modelDigest"}) != modelDigest ||
            firstString(manifest, {"canonicalSourceDigest"}) != currentSourceDigest ||
            candidate.filename() != assembledCacheLeaf(currentRecipe, previousCacheKey.substr(7)))
          continue;
        auto equivalentRecipe = currentRecipe;
        equivalentRecipe.modelManifestDigest = previousRoot;
        if (nativePlanningDigest(canonicalNativeOnnxRecipeJson(equivalentRecipe)) !=
            previousRecipe)
          continue;
        directory = candidate;
        persistentPlaintextArtifact = protectedRole;
        cachedRecipeDigest = previousRecipe;
        cachedManifestDigest = previousRoot;
        reboundPublication = true;
        break;
      }
      catch (const std::exception&) {
        // Unrelated or partial cache entries cannot authorize reuse.
      }
    }
    if (!reboundPublication)
      return std::nullopt;
  }
  const auto discardCorruptEntry = [&] (const std::filesystem::path& entry) {
    if (reboundPublication)
      return;
    std::error_code cleanupError;
    withNativeArtifactDirectoryFinalization(entry.string(), [&] {
      std::filesystem::remove_all(entry, cleanupError);
    });
  };

  std::string automaticSourceBindingJson;
  if (projection.automaticShapeSeed) {
    if (!fetchers.getArtifact || !fetchers.fetchEncryptedLargeData ||
        projection.canonicalArtifactName.empty()) return std::nullopt;
    // All current source/seed parsing and serialization stays outside cache
    // recovery: an invalid request must not discard a valid assembled entry.
    const auto binding = loadAutomaticCachedSource(fetchers, currentRoot(), projection, cacheControl);
    automaticSourceBindingJson = binding.canonicalJson(cacheControl);
  }

  try {
    const auto modelPath = directory /
      (protectedRole && !persistentPlaintextArtifact ? "model.onnx.cipher" : "model.onnx");
    const auto ciphertextDigestPath = directory / "model.onnx.cipher.digest";
    const auto manifestPath = directory / "manifest.json";
    if (!std::filesystem::is_regular_file(modelPath) ||
        !std::filesystem::is_regular_file(manifestPath))
      return std::nullopt;
    if ((protectedRole || sourceProgram) &&
        !std::filesystem::is_regular_file(directory / "manifest.signature"))
      return std::nullopt;
    requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, modelPath);
    requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, manifestPath);
    if (protectedRole && !persistentPlaintextArtifact &&
        std::filesystem::exists(ciphertextDigestPath))
      requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, ciphertextDigestPath);
    const auto manifest = [&] {
      if (!sourceProgram) return readJson(manifestPath);
      const auto manifestBytes = readFile(manifestPath, MaxAssemblyMetadataBytes);
      const auto signatureBytes = readFile(directory / "manifest.signature",
                                            MaxAssemblyMetadataBytes + 65536);
      const std::string text(manifestBytes.begin(), manifestBytes.end());
      const std::string signature(signatureBytes.begin(), signatureBytes.end());
      if (!options.verifyManifest || !options.verifyManifest(text, signature))
        throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_MANIFEST_SIGNATURE_INVALID");
      std::istringstream input(text);
      boost::property_tree::ptree parsed;
      boost::property_tree::read_json(input, parsed);
      return parsed;
    }();
    const auto assembledDigest = firstString(manifest, {"assembledModelDigest"});
    if (sourceProgram != (firstString(manifest, {"schema"}) == ASSEMBLED_SOURCE_PROGRAM_SCHEMA) ||
        (sourceProgram && firstString(manifest, {"signer"}) != options.providerIdentity) ||
        firstString(manifest, {"providerGraphLowering"}) !=
          (cudaWholeGraphLowering ? CUDA_WHOLE_GRAPH_LOWERING : "") ||
        firstString(manifest, {"recipeDigest"}) != cachedRecipeDigest ||
        firstString(manifest, {"tensorShardV1"}) != assemblyRole.tensorShardV1 ||
        firstString(manifest, {"modelManifestDigest"}) != cachedManifestDigest ||
        firstString(manifest, {"artifactProfileDigest"}) != projection.assemblyContract().artifactProfileDigest ||
        firstString(manifest, {"graphDigest"}) != projection.assemblyContract().graphDigest ||
        firstString(manifest, {"canonicalInitializerDigest"}) !=
          projection.assemblyContract().canonicalInitializerDigest ||
        firstString(manifest, {"role"}) != projection.assemblyContract().selectedRole ||
        firstString(manifest, {"roleKind"}) != projection.assemblyContract().roleKind ||
        firstString(manifest, {"adapterDescriptorDigest"}) !=
          projection.assemblyContract().adapterDescriptorDigest ||
        firstString(manifest, {"assemblerDescriptorDigest"}) !=
          projection.assemblyContract().assemblerDescriptorDigest ||
        firstString(manifest, {"backendAbi"}) != projection.assemblyContract().backendAbi ||
        firstString(manifest, {"precision"}) != projection.assemblyContract().precision ||
        firstString(manifest, {"quantization"}) != projection.assemblyContract().quantization ||
        firstString(manifest, {"layout"}) != projection.assemblyContract().layout ||
        firstString(manifest, {"padding"}) != projection.assemblyContract().padding ||
        (protectedRole && !persistentPlaintextArtifact &&
         firstString(manifest, {"keyReferenceDigest"}) !=
           keyReferenceDigest) ||
        !isSha256Digest(assembledDigest) ||
        (firstString(manifest, {"schema"}) != ASSEMBLED_FILE_SET_SCHEMA &&
          (!protectedRole || persistentPlaintextArtifact) &&
          (options.verifyCachedArtifactDigest || reboundPublication || verifyDerivedFfn) &&
          sha256File(modelPath, projection.assemblyContract().maxAssembledBytes,
            [&] { requireActiveAssembly(options, projection.deadlineMs); }) != assembledDigest)) {
      discardCorruptEntry(directory);
      return std::nullopt;
    }
    requireActiveAssembly(options, projection.deadlineMs);

    NativeModelRunnerSpec spec;
    spec.role = projection.assemblyContract().selectedRole;
    spec.kind = "onnx";
    spec.backend = projection.assemblyContract().backend;
    spec.requiredCustomOpDomains = projection.assemblyContract().customOpDomains;
    // Encrypted protected hits expose only a durable ciphertext descriptor;
    // the provider authenticates it against the current runtime and stages a
    // request-scoped plaintext file. Stable plaintext hits are already
    // digest-verified local model paths.
    spec.path = protectedRole && !persistentPlaintextArtifact
      ? std::string{} : modelPath.string();
    spec.metadata = {
        {"artifactDigest", projection.assemblyContract().artifactDigest},
        {"fragmentDigest", projection.assemblyContract().artifactDigest},
        {"recipeDigest", projection.assemblyContract().recipeDigest},
        {"modelManifestDigest", projection.assemblyContract().modelManifestDigest},
        {"artifactProfileDigest", projection.assemblyContract().artifactProfileDigest},
        {"graphDigest", projection.assemblyContract().graphDigest},
        {"canonicalInitializerDigest", projection.assemblyContract().canonicalInitializerDigest},
        {"adapterDescriptorDigest", projection.assemblyContract().adapterDescriptorDigest},
        {"assemblerDescriptorDigest", projection.assemblyContract().assemblerDescriptorDigest},
        {"backendAbi", projection.assemblyContract().backendAbi},
        {"precision", projection.assemblyContract().precision},
        {"quantization", projection.assemblyContract().quantization},
        {"layout", projection.assemblyContract().layout},
        {"padding", projection.assemblyContract().padding},
        {"maxSourceBytes", std::to_string(projection.assemblyContract().maxSourceBytes)},
      {"maxAssembledBytes", std::to_string(projection.assemblyContract().maxAssembledBytes)},
      {"maxNodes", std::to_string(projection.assemblyContract().maxNodes)},
      {"assembledModelDigest", assembledDigest},
      {"assembledFrom", protectedRole
        ? (persistentPlaintextArtifact
          ? "protected-assembled-plaintext-cache" : "protected-assembled-cache")
        : "canonical-root-post-selection-cache"},
    };
    if (!protectedRole || persistentPlaintextArtifact)
      spec.metadata["assembledCachePath"] = modelPath.string();
    bindAssembledFileSetMetadata(manifest, spec);
    if (!spec.path.empty()) {
      validateNativeAssembledArtifactFiles(spec, options.cacheDir,
        projection.assemblyContract().maxAssembledBytes,
        options.verifyCachedArtifactDigest || reboundPublication || verifyDerivedFfn,
        [&] { requireActiveAssembly(options, projection.deadlineMs); });
    }
    if (protectedRole) {
      if (persistentPlaintextArtifact) {
        spec.metadata["protectedCacheHit"] = "true";
        spec.metadata["protectedArtifactPersistent"] = "true";
        spec.metadata["protectedPlaintextPersistent"] = "true";
      }
      else {
        std::string encryptedArtifactDigest;
        bool persistLegacyDigest = false;
        std::error_code digestError;
        if (std::filesystem::is_regular_file(ciphertextDigestPath, digestError) &&
            !digestError) {
          const auto digestBytes = readFile(ciphertextDigestPath, 128);
          encryptedArtifactDigest.assign(digestBytes.begin(), digestBytes.end());
          if (!isSha256Digest(encryptedArtifactDigest)) {
            discardCorruptEntry(directory);
            return std::nullopt;
          }
        }
        else if (digestError) {
          throw std::runtime_error("DI_NATIVE_ASSEMBLY_CIPHERTEXT_DIGEST_UNREADABLE");
        }
        else {
          // Entries written before the sidecar was introduced remain valid. The
          // authenticated decrypt path still checks this digest; compute it once
          // here so legacy entries retain the old fail-closed behavior.
          encryptedArtifactDigest = sha256File(
            modelPath, projection.assemblyContract().maxAssembledBytes + 65536);
          persistLegacyDigest = true;
        }
        if (persistLegacyDigest) {
          const std::vector<std::uint8_t> digestBytes(
            encryptedArtifactDigest.begin(), encryptedArtifactDigest.end());
          std::unique_lock<std::mutex> finalizationLock(nativeAssemblyFinalizationMutex);
          if (std::filesystem::exists(ciphertextDigestPath) &&
              readFile(ciphertextDigestPath, 128) != digestBytes) {
            throw std::runtime_error(
              "DI_NATIVE_ASSEMBLY_CIPHERTEXT_DIGEST_CACHE_CONFLICT");
          }
          if (!std::filesystem::exists(ciphertextDigestPath))
            writeFileAtomic(ciphertextDigestPath, digestBytes);
        }
        spec.metadata["protectedCacheHit"] = "true";
        spec.metadata["protectedArtifactPersistent"] = "true";
        spec.metadata["protectedKeyReferenceDigest"] = keyReferenceDigest;
        spec.metadata["encryptedArtifactPath"] = modelPath.string();
        spec.metadata["encryptedArtifactDigest"] = std::move(encryptedArtifactDigest);
      }
    }
    if (projection.generationContract.enabled && !projection.automaticShapeSeed) {
        const auto& generation = projection.generationContract;
        if (!generation.stateSuccessorMap.empty())
          spec.metadata["stateSuccessorMap"] = generation.stateSuccessorMap;
        if (!generation.positionInputPolicy.empty())
          spec.metadata["positionInputPolicy"] = generation.positionInputPolicy;
        if (!generation.attentionMaskInputName.empty())
          spec.metadata["attentionMaskInputName"] = generation.attentionMaskInputName;
        if (!generation.positionIdsInputName.empty())
          spec.metadata["positionIdsInputName"] = generation.positionIdsInputName;
        if (!generation.cachePositionInputName.empty())
          spec.metadata["cachePositionInputName"] = generation.cachePositionInputName;
    }
    bindNativeRunnerOutputScopes(projection, spec);
    bindNativeRunnerUnrankedInputs(projection, spec);
    // A cached rank file is the same artifact the cold path writes, so it needs the same
    // per-entry table. Returning the cached spec without it handed the Provider an ordinary
    // whole-role runner whose backend is the assembled one: the steps then executed against a
    // single ONNX graph, which is why a tensor-parallel INIT produced the ONNX runner's own
    // bundle instead of the step's declared slots.
    if (!detail::bindNativeSourceProgramEntries(projection, spec) &&
        !projection.plan.steps.empty() &&
        !configureCanonicalOnnxEntries(projection, spec, cacheRoot, cacheControl) &&
        !detail::bindNativeWholeRegionEntry(projection, spec)) {
      if (projection.assemblyContract().adapterId != "qwen")
        throw std::invalid_argument("step plan has no supported verified material entry contract");
      const auto& contract = projection.assemblyContract();
      const auto rankRole = contract.selectedRole;
      const std::uint64_t layers = contract.layerEnd > contract.layerBegin
        ? contract.layerEnd : 0;
      if (layers == 0) {
        throw std::runtime_error(
          "DI_NATIVE_ASSEMBLY_ENTRY_TABLE_LAYERS_UNKNOWN: the role does not "
          "declare a layer range, so the entry taxonomy cannot be built");
      }
      std::vector<NativeExecutionStepSpec> ownedSteps;
      for (const auto& step : projection.plan.steps)
        if (step.unitId == rankRole) ownedSteps.push_back(step);
      if (ownedSteps.empty()) {
        throw std::runtime_error(
          "DI_NATIVE_ASSEMBLY_ENTRY_TABLE_NO_STEPS: the role has no steps to bind");
      }
      const std::string egressRole = projection.dataflow.terminalResponseOwner
        ? rankRole : std::string{};
      const qwen::QwenTpAssemblyControl tableControl{
        cacheControl.deadline, cacheControl.requireActive, contract.maxAssembledBytes};
      qwen::configureQwenTpRankSpec(spec, layers, ownedSteps,
                                    contract.maxAssembledBytes,
                                    contract.tensorParallelDegree,
                                    contract.tensorParallelRank,
                                    egressRole, &tableControl, contract.layerBegin,
                                    contract.tensorShardV1);
      if (options.reportProgress)
        options.reportProgress("ENTRY_TABLE_READY", 0.95);
    }
    bindAutomaticOnnxRunnerIo(spec, projection);
    if (!automaticSourceBindingJson.empty())
      spec.metadata["automaticSourceBinding"] = automaticSourceBindingJson;
    if (options.reportProgress)
      options.reportProgress("CACHE_HIT", 0.90);
    requireActiveAssembly(cacheControl);
    return spec;
  }
  catch (const std::exception&) {
    // A terminal request is not a corrupt cache entry. Preserve valid reusable artifacts and
    // propagate its cancellation, authorization or deadline failure instead of falling back.
    requireActiveAssembly(cacheControl);
    // Cache is an optimization, not an authority. Ignore stale or partial
    // entries and let the authenticated cold path decide.
    if (std::filesystem::exists(directory))
      discardCorruptEntry(directory);
  }
  return std::nullopt;
}

bool
reuseNativeProtectedCanonicalOnnxCacheDescriptor(
  NativeModelRunnerSpec& spec,
  const NativeSelectionProjectionV3& projection,
  const NativeCanonicalOnnxAssemblerOptions& options)
{
  if (!options.protectedRuntime || !spec.path.empty())
    return false;
  const auto keyReference = options.protectedRuntime->keyReference();
  if (!keyReference)
    return false;
  const auto keyDigest = spec.metadata.find("protectedKeyReferenceDigest");
  const auto encryptedPath = spec.metadata.find("encryptedArtifactPath");
  const auto encryptedDigest = spec.metadata.find("encryptedArtifactDigest");
  const auto manifestDigest = spec.metadata.find("modelManifestDigest");
  if (keyDigest == spec.metadata.end() || encryptedPath == spec.metadata.end() ||
      encryptedDigest == spec.metadata.end() || manifestDigest == spec.metadata.end() ||
      keyDigest->second != keyReference->digest() ||
      manifestDigest->second != projection.assemblyContract().modelManifestDigest ||
      !isSha256Digest(encryptedDigest->second) || encryptedPath->second.empty())
    return false;
  try {
    requireActiveAssembly(options, projection.deadlineMs);
    const auto path = std::filesystem::path(encryptedPath->second);
    requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, path);
    std::error_code error;
    const auto bytes = std::filesystem::file_size(path, error);
    if (error || bytes == 0 || bytes > projection.assemblyContract().maxAssembledBytes + 65536 ||
        !std::filesystem::is_regular_file(path, error) || error)
      return false;
    spec.metadata["encryptedArtifactPath"] = path.string();
    return true;
  }
  catch (...) {
    return false;
  }
}

void
materializeNativeCanonicalOnnxCacheHit(
  NativeModelRunnerSpec& spec,
  const NativeSelectionProjectionV3& projection,
  const NativeCanonicalOnnxAssemblerOptions& options)
{
  if (!spec.path.empty())
    return;
  const auto encryptedPath = spec.metadata.find("encryptedArtifactPath");
  if (encryptedPath == spec.metadata.end() || encryptedPath->second.empty())
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_HIT_PATH_MISSING");
  if (!options.protectedRuntime)
    throw std::runtime_error("DI_PROTECTED_RUNTIME_UNAVAILABLE_FOR_CACHE_HIT");
  const auto keyReference = options.protectedRuntime->keyReference();
  if (!keyReference)
    throw std::runtime_error("DI_PROTECTED_KEY_REFERENCE_UNAVAILABLE");

  const auto ciphertextPath = std::filesystem::path(encryptedPath->second);
  requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, ciphertextPath);
  if (!std::filesystem::is_regular_file(ciphertextPath))
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CIPHERTEXT_UNAVAILABLE");

  const auto staging = makeStagingDirectory(std::filesystem::path(options.cacheDir));
  try {
    registerNativePlaintextDirectory(
      *options.protectedRuntime, staging,
      "cache-hit-" + staging.filename().string());
    const auto profile = std::string("\"ndnsf-di-provider-workdir-scratch-v1\"");
    const NativeAssembledEntryContext context{
      projection.assemblyContract().modelManifestDigest,
      options.roleAssemblySpecDigest,
      sha256Hex(std::vector<std::uint8_t>(profile.begin(), profile.end())),
      "MODEL_PROTO",
      keyReference->digest()};
    const auto expectedDigest = spec.metadata.find("encryptedArtifactDigest");
    std::string actualDigest;
    options.protectedRuntime->withContentKey(nowMs(), [&] (const auto& key) {
      actualDigest = openNativeAssembledEntryToFile(
        key, ciphertextPath, staging / "model.onnx", context,
        projection.assemblyContract().maxAssembledBytes,
        expectedDigest == spec.metadata.end() ? std::string{} : expectedDigest->second);
    });
    if (expectedDigest != spec.metadata.end() && actualDigest != expectedDigest->second)
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_CIPHERTEXT_DIGEST_MISMATCH");
    spec.metadata["encryptedArtifactPath"] = ciphertextPath.string();
    spec.path = (staging / "model.onnx").string();
  }
  catch (...) {
    try {
      options.protectedRuntime->cancel("native assembled cache-hit materialization failed");
    }
    catch (...) {
      // Preserve the materialization failure; ProtectedRuntime still owns the
      // best-effort zeroization boundary for the registered staging lease.
    }
    throw;
  }
}

NativeProtectedPlaintextCache::Lease
materializeNativeCanonicalOnnxCacheHit(
  NativeModelRunnerSpec& spec,
  const NativeSelectionProjectionV3& projection,
  const NativeCanonicalOnnxAssemblerOptions& options,
  const NativeRequestControl& control)
{
  if (!spec.path.empty())
    return {};
  if (!options.protectedPlaintextCache)
    throw std::runtime_error("DI_PROTECTED_PLAINTEXT_CACHE_UNAVAILABLE");
  const auto encryptedPath = spec.metadata.find("encryptedArtifactPath");
  const auto expectedDigest = spec.metadata.find("encryptedArtifactDigest");
  if (encryptedPath == spec.metadata.end() || encryptedPath->second.empty() ||
      expectedDigest == spec.metadata.end() || !isSha256Digest(expectedDigest->second))
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_HIT_DESCRIPTOR_MISSING");
  if (!options.protectedRuntime)
    throw std::runtime_error("DI_PROTECTED_RUNTIME_UNAVAILABLE_FOR_CACHE_HIT");
  const auto keyReference = options.protectedRuntime->keyReference();
  if (!keyReference)
    throw std::runtime_error("DI_PROTECTED_KEY_REFERENCE_UNAVAILABLE");
  const auto ciphertextPath = std::filesystem::path(encryptedPath->second);
  requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, ciphertextPath);
  std::error_code error;
  const auto ciphertextBytes = std::filesystem::file_size(ciphertextPath, error);
  if (error || ciphertextBytes == 0 ||
      ciphertextBytes > projection.assemblyContract().maxAssembledBytes + 65536 ||
      !std::filesystem::is_regular_file(ciphertextPath, error) || error)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_CIPHERTEXT_UNAVAILABLE");

  NativeProtectedPlaintextCacheKey cacheKey;
  cacheKey.encryptedArtifactDigest = expectedDigest->second;
  cacheKey.modelManifestDigest = projection.assemblyContract().modelManifestDigest;
  cacheKey.graphDigest = projection.assemblyContract().graphDigest;
  cacheKey.initializerDigest = projection.assemblyContract().canonicalInitializerDigest;
  cacheKey.role = projection.assemblyContract().selectedRole;
  cacheKey.recipeDigest = projection.assemblyContract().recipeDigest;
  cacheKey.backendAbi = projection.assemblyContract().backendAbi;
  cacheKey.roleAssemblySpecDigest = options.roleAssemblySpecDigest;
  cacheKey.keyReferenceDigest = keyReference->digest();

  const auto profile = std::string("\"ndnsf-di-provider-workdir-scratch-v1\"");
  const NativeAssembledEntryContext context{
    projection.assemblyContract().modelManifestDigest,
    options.roleAssemblySpecDigest,
    sha256Hex(std::vector<std::uint8_t>(profile.begin(), profile.end())),
    "MODEL_PROTO", keyReference->digest()};
  auto residencyIdentity = placementResidencyIdentity(projection);
  std::optional<NativeProviderResidencyIdentityV4> residencyIdentityOption;
  if (residencyIdentity.isValid())
    residencyIdentityOption = std::move(residencyIdentity);
  auto lease = options.protectedPlaintextCache->acquire(
    cacheKey, control, projection.assemblyContract().maxAssembledBytes,
    [&options, &control, ciphertextPath, context,
     maxPlaintextBytes = projection.assemblyContract().maxAssembledBytes,
     expected = expectedDigest->second]
    (const std::filesystem::path& plaintextPath) {
      control.requireActive();
      options.protectedRuntime->withContentKey(nowMs(), [&] (const auto& key) {
        const auto actualDigest = openNativeAssembledEntryToFile(
          key, ciphertextPath, plaintextPath, context,
          maxPlaintextBytes,
          expected);
        if (actualDigest != expected)
          throw std::runtime_error("DI_PROVIDER_ARTIFACT_CIPHERTEXT_DIGEST_MISMATCH");
      });
      control.requireActive();
    }, std::move(residencyIdentityOption));
  spec.path = lease.path().string();
  spec.metadata["protectedPlaintextCacheKey"] = cacheKey.canonicalKey();
  if (options.reportProgress)
    options.reportProgress(lease.cacheHit() ? "CACHE_PLAINTEXT_HIT" : "CACHE_PLAINTEXT_MISS",
                           0.97);
  return lease;
}

namespace {

struct NativeAssemblyArtifactDirectoryOwner
{
  std::filesystem::path directory;

  ~NativeAssemblyArtifactDirectoryOwner() noexcept
  {
    try {
      std::error_code cleanupError;
      withNativeArtifactDirectoryFinalization(directory.string(), [&] {
        std::filesystem::remove_all(directory, cleanupError);
      });
      if (cleanupError)
        reportArtifactCleanupFailure("assembler-directory");
    }
    catch (...) {
      reportArtifactCleanupFailure("assembler-directory-exception");
    }
  }
};

} // namespace

std::function<void(const std::string& phase, double progress)>
makeNativeAssemblyProgressReporter(
  ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
  const NativeSelectionProjectionV3& projection,
  const std::string& adapterIdentity,
  std::uint64_t epoch,
  std::uint64_t initialSequence,
  std::shared_ptr<std::atomic<std::uint64_t>> sequenceState)
{
  const auto operationId = ctx.assignment().selectionDigest + ":" +
    projection.assemblyContract().selectedRole + ":assembly-progress";
  const auto role = projection.assemblyContract().selectedRole;
  const auto requestId = projection.requestId;
  const auto attempt = projection.attempt;
  const auto planDigest = projection.planDigest;
  const auto sequence = sequenceState
    ? std::move(sequenceState)
    : std::make_shared<std::atomic<std::uint64_t>>(initialSequence);
  return [&ctx, projection, operationId, role, requestId, attempt, planDigest,
          adapterIdentity, epoch, sequence](const std::string& phase, double progress) {
    if (phase.empty() || phase.size() > 128 || progress < 0.0 || progress > 1.0) {
      throw std::invalid_argument("invalid native assembly progress");
    }
    ndn_service_framework::ServiceProvider::ServiceOperationStatus status;
    status.operationId = operationId;
    status.operation = "ensure-deployment";
    status.role = role;
    status.attempt = attempt == 0 ? 1 : attempt;
    status.epoch = epoch;
    status.sequence = sequence->fetch_add(1, std::memory_order_relaxed) + 1;
    status.state = "RUNNING";
    status.progressKnown = true;
    status.progress = progress;
    const auto now = static_cast<std::uint64_t>(std::max<std::int64_t>(0,
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()));
    status.createdAtMs = now;
    status.updatedAtMs = now;
    status.expiresAtMs = now + 120000;
    status.detailsSchema = "ndnsf-di-preparation-progress-v1";
    const auto details = std::string("{\"phase\":\"") + phase +
      "\",\"planDigest\":\"" + planDigest +
      "\",\"adapter\":\"" + adapterIdentity + "\"}";
    status.detailsPayload = ndn::Buffer(
      reinterpret_cast<const std::uint8_t*>(details.data()), details.size());
    logAssemblyProgressLine(projection, phase.c_str(), progress);
    ctx.reportOperationStatus(std::move(status));
  };
}

bool
bindNativeSourceProgramManifestAuthentication(const NativeSelectionProjectionV3& projection,
  NativeCanonicalOnnxAssemblerOptions& options, ndn::KeyChain& keyChain,
  const ndn::security::Certificate& providerCert)
{
  const auto& transform = projection.assemblyContract().sourceTransformV1;
  if (transform.empty() || nativeParseJson(transform).value("schema", std::string{}) !=
                            NATIVE_SOURCE_ENTRY_PROGRAM_V1)
    return false;
  const auto prefix = ndn::Name(projection.provider).append("DI-ASSEMBLY-MANIFEST");
  options.signManifest = [&keyChain, providerCert, prefix] (const std::string& bytes) {
    ndn::Data receipt(ndn::Name(prefix).append(nativePlanningDigest(bytes)));
    receipt.setContent(ndn::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
    keyChain.sign(receipt, ndn::security::signingByCertificate(providerCert));
    const auto& wire = receipt.wireEncode();
    return std::string(reinterpret_cast<const char*>(wire.data()), wire.size());
  };
  options.verifyManifest = [providerCert, prefix] (const auto& bytes, const auto& signature) {
    const ndn::Data receipt(ndn::Block(ndn::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(signature.data()), signature.size())));
    const auto& content = receipt.getContent();
    return receipt.wireEncode().size() == signature.size() &&
      receipt.getName() == ndn::Name(prefix).append(nativePlanningDigest(bytes)) &&
      content.value_size() == bytes.size() &&
      std::memcmp(content.value(), bytes.data(), bytes.size()) == 0 &&
      ndn::security::verifySignature(receipt,
        std::optional<ndn::security::Certificate>(providerCert));
  };
  return true;
}

NativeModelRunnerSpec
prepareNativeCanonicalOnnxRole(
  const NativeCanonicalOnnxFetchers& configuredFetchers,
  const NativeSelectionProjectionV3& projection,
  const NativeCanonicalOnnxAssemblerOptions& options)
{
  if (options.assemblyTimeoutMs == 0 || options.assemblyTimeoutMs > nativeMaxGrantTtlMs() ||
      projection.assemblyContract().maxSourceBytes == 0 || projection.assemblyContract().maxAssembledBytes == 0 ||
      projection.assemblyContract().maxAssembledBytes > std::numeric_limits<std::uint64_t>::max() - MaxAssemblyMetadataBytes)
    throw std::runtime_error("DI_NATIVE_ASSEMBLY_LIMITS_INVALID");
  requireActiveAssembly(options, projection.deadlineMs);
  validateNativeAutomaticSelectionBinding(projection);
  validateNativeQwenTensorAssembly(projection.assemblyContract(), projection.plan.stageLayout);
  qwen::validateQwenFullKRankPorts(projection.plan, projection.assemblyContract().selectedRole,
                                 projection.assemblyContract().layerEnd);
  if (projection.automaticShapeSeed)
    (void)automaticOnnxIoContractForProjection(projection);
  if (options.providerIdentity.empty() || !options.signManifest) {
    throw std::runtime_error("DI_PROVIDER_ASSEMBLY_SIGNER_MISSING");
  }
  const auto& sourceRecipeWire = projection.assemblyContract().sourceTransformV1;
  const bool isEntryProgram = !sourceRecipeWire.empty() &&
    nativeParseJson(sourceRecipeWire).value("schema", std::string{}) ==
      NATIVE_SOURCE_ENTRY_PROGRAM_V1;
  if (isEntryProgram && !options.verifyManifest)
    throw std::invalid_argument("DI_NATIVE_SOURCE_ENTRY_MANIFEST_VERIFIER_MISSING");
  if (isEntryProgram && (projection.generationContract.enabled || projection.automaticShapeSeed))
    throw std::invalid_argument("source program requires stateless file assembly");
  if (isEntryProgram) validateNativeAssembly(projection.assemblyContract());
  if (options.workerLocation.path.empty()) {
    throw std::runtime_error("DI_PROVIDER_ASSEMBLY_WORKER_LOCATION_MISSING");
  }
  // A sealed tensor-parallel template is served below, after the rank file is final:
  // the entry table is built per rank there and `configureQwenTpRankSpec` refuses a
  // role that owns no step. This used to be a blanket refusal written before that
  // code existed, and it made the real assembly path unreachable -- a template could
  // never be assembled even though the subgraph splitting was implemented.
  // The recipe-addressed cache is immutable and each miss writes through the
  // existing atomic staging path.  Do not serialize independent Provider
  // assemblies with a machine-wide process lock.
  const bool protectedRole = projection.assemblyContract().protectionEpoch != "plaintext-v1";
  if (protectedRole) {
    if (!options.protectedRuntime || options.roleAssemblySpecDigest.empty()) {
      throw std::runtime_error("DI_PROTECTED_GRANT_UNAVAILABLE: assembly runtime is missing");
    }
    options.protectedRuntime->withContentKey(nowMs(), [] (const auto&) {});
  }
  const bool cacheCompatibilityMode = !options.cacheCompatibilitySourceDir.empty();
  const auto fetchers = effectiveFilesystemMaterialFetchers(configuredFetchers, projection, options);
  // Cache compatibility replaces only the root/source/initializer transport
  // reads with hash-verified local objects.  It does not bypass authenticated
  // Selection or the protected-role lease above: protected assembly still
  // runs under protectedRuntime and its plaintext eraser.
  if ((!cacheCompatibilityMode &&
       (!fetchers.getArtifact || !fetchers.fetchEncryptedLargeData)) ||
      (cacheCompatibilityMode && !fetchers.fetchEncryptedLargeData)) {
    throw std::runtime_error("DI_PROVIDER_ASSEMBLY_FETCHERS_MISSING");
  }
  if (projection.canonicalArtifactName.empty()) {
    throw std::runtime_error("DI_PROVIDER_ASSEMBLY_ROOT_MISSING");
  }
  const auto logMaterialFetch = [&projection] (const char* kind,
                                                const ndn::Name& name,
                                                const char* status,
                                                const std::optional<ndn::Buffer>* payload = nullptr,
                                                const std::string& expectedDigest = {}) {
    std::ostringstream record;
    record << "NDNSF_DI_PROVIDER_MATERIAL_FETCH"
           << " requestId=" << projection.requestId
           << " attemptEpoch=" << projection.attempt
           << " provider=" << projection.provider
           << " role=" << projection.selectedRoleContract().selectedRole
           << " planDigest=" << projection.planDigest
           << " kind=" << kind
           << " name=" << name.toUri()
           << " status=" << status;
    if (!expectedDigest.empty()) {
      record << " expectedDigest=" << expectedDigest;
    }
    if (payload != nullptr && *payload) {
      record << " bytes=" << (*payload)->size();
      if (!(*payload)->empty()) {
        record << " digest=" << sha256Hex(
          ndn::span<const std::uint8_t>((*payload)->data(), (*payload)->size()));
      }
    }
    logRuntimeEvidence(record.str());
  };
  const auto logMaterialFetchRange = [&projection] (const char* kind,
                                                    const ndn::Name& name,
                                                    const char* status,
                                                    std::uint64_t bytes,
                                                    const std::string& digest,
                                                    const std::string& expectedDigest) {
    std::ostringstream record;
    record << "NDNSF_DI_PROVIDER_MATERIAL_FETCH"
           << " requestId=" << projection.requestId
           << " attemptEpoch=" << projection.attempt
           << " provider=" << projection.provider
           << " role=" << projection.selectedRoleContract().selectedRole
           << " planDigest=" << projection.planDigest
           << " kind=" << kind
           << " name=" << name.toUri()
           << " status=" << status;
    if (!expectedDigest.empty()) {
      record << " expectedDigest=" << expectedDigest;
    }
    if (bytes != 0) {
      record << " bytes=" << bytes;
      if (!digest.empty()) {
        record << " digest=" << digest;
      }
    }
    logRuntimeEvidence(record.str());
  };
  const auto reportProgress = [&options, &projection] (const char* phase,
                                                        double progress) {
    requireActiveAssembly(options, projection.deadlineMs);
    if (options.reportProgress) {
      options.reportProgress(phase, progress);
    }
  };
  const ndn::Name rootName(projection.canonicalArtifactName);
  std::filesystem::path cacheSourcePath;
  std::filesystem::path cacheInitializerPath;
  std::string cacheSourceDigest;
  std::string cacheInitializerDigest;
  std::string cacheSourceName;
  boost::property_tree::ptree cacheRoot;
  reportProgress("ASSEMBLY_STARTED", 0.0);
  std::optional<ndn::Buffer> rootPayload;
  std::uint64_t rootPayloadBytes = 0;
  const bool filesystemMaterials = usesFilesystemMaterials(projection, options);
  if (filesystemMaterials) {
    rootPayload = fetchers.getArtifact(rootName);
    validateCanonicalRootPayload(rootPayload, projection);
    rootPayloadBytes = rootPayload->size();
    logRuntimeEvidence("NDNSF_DI_FILESYSTEM_MATERIAL_CACHE rootFetch=local repoFetch=skipped");
  }
  else if (cacheCompatibilityMode) {
    const auto cacheRootDir = options.cacheCompatibilitySourceDir;
    std::error_code cacheError;
    if (!cacheRootDir.is_absolute() ||
        !std::filesystem::is_directory(cacheRootDir, cacheError) || cacheError) {
      throw std::runtime_error("DI_CACHE_COMPATIBILITY_SOURCE_DIR_INVALID");
    }
    const auto identity = readJson(cacheRootDir / "cache-identity.json", 64 * 1024);
    const auto validDigest = [] (const std::string& value) {
      return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
        std::all_of(value.begin() + 7, value.end(), [] (const char ch) {
          return std::isxdigit(static_cast<unsigned char>(ch)) != 0;
        });
    };
    // The cache marker keeps the external source model name (for example,
    // Qwen/Qwen3-0.6B), while the sealed execution plan uses its control-plane
    // URI (for example, /Model/Qwen3/0.6B).  They are different naming
    // domains.  The graph/source/initializer digests below are the material
    // identity and remain bound to the authenticated Selection contract.
    if (identity.get<std::string>("schema", "") !=
          "ndnsf-di-model-source-cache-v1" ||
        identity.get<std::string>("modelName", "").empty() ||
        identity.get<std::string>("graphDigest", "") != projection.assemblyContract().graphDigest) {
      throw std::runtime_error("DI_CACHE_COMPATIBILITY_IDENTITY_MISMATCH");
    }
    // The cache marker's modelManifestDigest is the preparation-stage
    // manifest identity. bindPublishedRoles deliberately rewrites the
    // selected role's modelManifestDigest to the authenticated publication
    // receipt digest, so those two digest domains must not be compared.
    const auto cacheModelManifestDigest = identity.get<std::string>(
      "modelManifestDigest", "");
    if (!validDigest(cacheModelManifestDigest))
      throw std::runtime_error("DI_CACHE_COMPATIBILITY_DIGEST_INVALID");
    cacheSourceDigest = identity.get<std::string>("sourceDigest", "");
    cacheInitializerDigest = identity.get<std::string>("initializerDigest", "");
    if (!validDigest(cacheSourceDigest) || !validDigest(cacheInitializerDigest))
      throw std::runtime_error("DI_CACHE_COMPATIBILITY_DIGEST_INVALID");
    const auto objectPath = [&] (const std::string& digest) {
      const auto hex = digest.substr(7);
      const auto path = cacheRootDir / "payloads" / "sha256" /
        hex.substr(0, 2) / hex;
      if (!std::filesystem::is_regular_file(path, cacheError) || cacheError ||
          sha256File(path, projection.assemblyContract().maxSourceBytes) != digest)
        throw std::runtime_error("DI_CACHE_COMPATIBILITY_OBJECT_INVALID");
      return path;
    };
    cacheSourcePath = objectPath(cacheSourceDigest);
    cacheInitializerPath = objectPath(cacheInitializerDigest);
    cacheSourceName = "/cache-compatible/" + cacheRootDir.filename().string() + "/source";
    cacheRoot.put("schema", "ndnsf-di-canonical-model-manifest-v1");
    cacheRoot.put("state", "ACTIVE");
    cacheRoot.put("artifactProfileDigest", projection.assemblyContract().artifactProfileDigest);
    cacheRoot.put("modelIdentityDigest", projection.assemblyContract().modelManifestDigest);
    cacheRoot.put("modelName", projection.plan.modelName);
    boost::property_tree::ptree metadata;
    metadata.put("canonicalSourceDataName", cacheSourceName);
    metadata.put("canonicalSourceDigest", cacheSourceDigest);
    metadata.put("canonicalSourceBytes",
                 std::filesystem::file_size(cacheSourcePath));
    metadata.put("canonicalInitializerDataName", cacheSourceName + "/initializer");
    metadata.put("canonicalInitializerObjectDigest", cacheInitializerDigest);
    metadata.put("canonicalInitializerBytes",
                 std::filesystem::file_size(cacheInitializerPath));
    cacheRoot.add_child("metadata", metadata);
    logRuntimeEvidence(
      "NDNSF_DI_CACHE_COMPATIBILITY_MODE enabled=true rootFetch=skipped repoFetch=skipped "
      "sourceDir=" + cacheRootDir.string() + " sourceDigest=" + cacheSourceDigest +
      " initializerDigest=" + cacheInitializerDigest);
    reportProgress("ROOT_VERIFIED", 0.05);
  }
  else {
    logMaterialFetch("root", rootName, "begin", nullptr,
                     projection.assemblyContract().modelManifestDigest);
    try {
      rootPayload = fetchers.getArtifact(rootName);
    }
    catch (...) {
      logMaterialFetch("root", rootName, "error", nullptr,
                       projection.assemblyContract().modelManifestDigest);
      throw;
    }
    logMaterialFetch("root", rootName,
                     rootPayload && !rootPayload->empty() ? "returned" : "empty",
                     &rootPayload, projection.assemblyContract().modelManifestDigest);
    validateCanonicalRootPayload(rootPayload, projection);
    rootPayloadBytes = rootPayload->size();
    logMaterialFetch("root", rootName, "verified", &rootPayload,
                     projection.assemblyContract().modelManifestDigest);
    reportProgress("ROOT_VERIFIED", 0.05);
  }
  reportProgress("ROOT_VERIFIED", 0.05);

  const auto rootPath = makeStagingDirectory(
    std::filesystem::path(options.cacheDir));
  std::filesystem::path protectedArtifactDirectory;
  bool protectedArtifactOwned = false;
  std::filesystem::path finalArtifactDirectory;
  bool finalArtifactDirectoryOwned = false;
  NativePlaintextFileEraser eraseProtectedSourceFile;
  const auto storeWhileAuthorized = [&] (auto&& operation) {
    if (protectedRole) {
      // Cancellation uses the same mutex. Never recreate a staging path
      // after its lease has already been drained by another thread.
      options.protectedRuntime->withContentKey(nowMs(), [&] (const auto&) { operation(); });
    }
    else {
      requireActiveAssembly(options, projection.deadlineMs);
      operation();
    }
  };
  try {
    if (protectedRole) {
      eraseProtectedSourceFile = registerNativePlaintextDirectoryWithFileEraser(
        *options.protectedRuntime, rootPath,
        "assembly-" + rootPath.filename().string());
    }
    const auto rootFile = rootPath / "root.json";
    const auto sourceFile = rootPath / "canonical.onnx";
    NativeCanonicalSource canonicalSource;
    std::string automaticSourceBindingJson;
    NativeCanonicalMaterializedFiles materializedFiles;
    const auto initializerFile = rootPath / "model.onnx.data";
    std::filesystem::path sharedInitializer;
    std::shared_ptr<const NativeCanonicalByteRangeSource> initializerFileOwner;
    struct CanonicalSourceScrubber
    {
      NativeCanonicalSource& source;
      bool scrubbed = false;

      void scrub() noexcept
      {
        if (scrubbed) return;
        {
          NativePlaintextBufferGuard modelGuard{source.modelBytes};
          if (source.initializerBytes) {
            NativePlaintextBufferGuard initializerGuard{*source.initializerBytes};
          }
          for (auto& payload : source.materialPayloads)
            payload.scrub();
        }
        source = {};
        scrubbed = true;
      }

      ~CanonicalSourceScrubber()
      {
        scrub();
      }
    } sourceScrubber{canonicalSource};
    boost::property_tree::ptree root;
    if (cacheCompatibilityMode && !filesystemMaterials) {
      root = cacheRoot;
    }
    else {
      storeWhileAuthorized([&] {
        writeFileAtomic(rootFile,
                        std::vector<std::uint8_t>(rootPayload->begin(), rootPayload->end()));
      });
      root = readJson(rootFile, projection.assemblyContract().maxSourceBytes);
      rootPayload.reset();
    }
    validateCanonicalRootHeader(root, projection, cacheCompatibilityMode && !filesystemMaterials);
    if (filesystemMaterials && projection.generationContract.enabled &&
        root.get<std::string>("metadata.tokenizerDigest", "") !=
          projection.generationContract.tokenizerDigest) {
      throw std::runtime_error("DI_FILESYSTEM_TOKENIZER_MISMATCH");
    }
    const auto rootProfile = root.get<std::string>("artifactProfileDigest", "");
    const auto metadata = root.get_child_optional("metadata");
    const auto sourceName = metadata
      ? firstString(*metadata, {"canonicalSourceDataName", "canonical_source_data_name",
                               "sourceDataName", "source_data_name"})
      : std::string();
    const auto sourceDigest = metadata
      ? firstString(*metadata, {"canonicalSourceDigest", "canonical_source_digest",
                               "sourceDigest", "source_digest"})
      : std::string();
    const auto expectedSourceBytes = metadata
      ? firstUint64(*metadata, {"canonicalSourceBytes", "canonical_source_bytes",
                               "sourceBytes", "source_bytes"})
      : 0;
    if (sourceDigest.empty() || expectedSourceBytes == 0) {
      throw std::runtime_error("DI_CANONICAL_SOURCE_METADATA_MISSING");
    }
    NativeAssemblyControl assemblyControl;
    const auto wallNow = nowMs();
    const auto remainingRequestMs = projection.deadlineMs == 0 ?
      options.assemblyTimeoutMs :
      (projection.deadlineMs > wallNow ? projection.deadlineMs - wallNow : 0);
    assemblyControl.deadline = std::chrono::steady_clock::now() +
      std::chrono::milliseconds(std::min<std::uint64_t>(
        options.assemblyTimeoutMs, remainingRequestMs));
    assemblyControl.maxSourceBytes = projection.assemblyContract().maxSourceBytes;
    assemblyControl.maxAssembledBytes = projection.assemblyContract().maxAssembledBytes;
    assemblyControl.requireActive = [&] {
      requireActiveAssembly(options, projection.deadlineMs);
    };
    // Bound NFS writeback before the close and metadata check of a large staging file.
    // Sync previously admitted bytes outside the ProtectedRuntime mutation lock.
    constexpr std::uint64_t MATERIAL_SYNC_INTERVAL = 64U * 1024U * 1024U;
    const auto syncMaterial = [&] (int fd, std::uint64_t* pending) {
      if (pending == nullptr || *pending == 0)
        return;
      for (unsigned interrupted = 0; ; ++interrupted) {
        requireActiveAssembly(assemblyControl);
        if (::fdatasync(fd) == 0)
          break;
        if (errno != EINTR || interrupted == 3)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_SYNC_FAILED");
      }
      *pending = 0;
      requireActiveAssembly(assemblyControl);
    };
    const auto isNfsDirectory = [] (const std::filesystem::path& directory) {
      struct statfs filesystem{};
      if (::statfs(directory.c_str(), &filesystem) != 0)
        throw std::runtime_error("DI_CANONICAL_MATERIAL_FILESYSTEM_QUERY_FAILED");
      return filesystem.f_type == NFS_SUPER_MAGIC;
    };
    const auto writeMaterial = [&] (int fd, const std::uint8_t* bytes, std::uint64_t size,
                                    std::uint64_t* pending) {
      std::uint64_t written = 0;
      unsigned interrupted = 0;
      while (written < size) {
        assemblyControl.requireActive();
        ssize_t count = -1;
        int writeError = 0;
        storeWhileAuthorized([&] {
          if (std::chrono::steady_clock::now() >= assemblyControl.deadline)
            throw std::runtime_error("DI_NATIVE_ASSEMBLY_TIMEOUT: material write");
          auto chunk = std::min(NativeCanonicalMaterialBundleMaxBytes, size - written);
          if (pending != nullptr)
            chunk = std::min(chunk, MATERIAL_SYNC_INTERVAL - *pending);
          count = ::write(fd, bytes + written, static_cast<std::size_t>(chunk));
          writeError = errno;
        });
        if (count < 0 && writeError == EINTR && ++interrupted <= 3) continue;
        if (count <= 0)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_SPOOL_WRITE_FAILED");
        written += static_cast<std::uint64_t>(count);
        if (pending != nullptr) {
          *pending += static_cast<std::uint64_t>(count);
          if (*pending == MATERIAL_SYNC_INTERVAL)
            syncMaterial(fd, pending);
        }
        interrupted = 0;
      }
      assemblyControl.requireActive();
    };
    const auto materialManifestName = metadata
      ? firstString(*metadata, {"materialManifestDataName", "material_manifest_data_name"})
      : std::string();
    const auto materialManifestDigest = metadata
      ? firstString(*metadata, {"materialManifestDigest", "material_manifest_digest"})
      : std::string();
    const auto materialManifestBytes = metadata
      ? firstUint64(*metadata, {"materialManifestBytes", "material_manifest_bytes"})
      : 0;
    const auto materialIdentityDigest = metadata
      ? firstString(*metadata, {"materialIdentityDigest", "material_identity_digest"})
      : std::string();
    const auto materialReceiptName = metadata
      ? firstString(*metadata, {"materialReceiptDataName", "material_receipt_data_name"})
      : std::string();
    const auto materialReceiptDigest = metadata
      ? firstString(*metadata, {"materialReceiptDigest", "material_receipt_digest"})
      : std::string();
    const auto materialReceiptBytes = metadata
      ? firstUint64(*metadata, {"materialReceiptBytes", "material_receipt_bytes"})
      : 0;
    const bool inlineMaterialObjects = metadata &&
      metadata->get_child_optional("materialObjects").has_value();
    const bool materialMetadataPresent = !materialManifestName.empty() ||
      !materialManifestDigest.empty() || !materialIdentityDigest.empty() ||
      materialManifestBytes != 0 ||
      inlineMaterialObjects || !materialReceiptName.empty() ||
      !materialReceiptDigest.empty() || materialReceiptBytes != 0;
    if (projection.automaticShapeSeed && !materialMetadataPresent)
      throw std::runtime_error("DI_AUTOMATIC_SOURCE_METADATA_MISSING");
    if (isEntryProgram && !materialMetadataPresent)
      throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_MATERIAL_MISSING");
    if (!materialMetadataPresent && !projection.assemblyContract().sourceTransformV1.empty())
      throw std::runtime_error("DI_CANONICAL_SOURCE_TRANSFORM_MATERIAL_MISSING");
    if (!materialMetadataPresent && sourceName.empty())
      throw std::runtime_error("DI_CANONICAL_SOURCE_NAME_MISSING");

    NativeCanonicalOnnxFetchers effectiveFetchers = fetchers;
    if (cacheCompatibilityMode && !filesystemMaterials) {
      const auto localSourceName = sourceName;
      const auto localInitializerName = firstString(
        metadata ? *metadata : boost::property_tree::ptree{},
        {"canonicalInitializerDataName", "canonical_initializer_data_name",
         "initializerDataName", "initializer_data_name"});
      effectiveFetchers.fetchEncryptedLargeData =
        [cacheSourcePath, cacheInitializerPath, localSourceName,
         localInitializerName, maxBytes = projection.assemblyContract().maxSourceBytes]
        (const ndn::Name& name, const ndn::Name&) -> std::optional<ndn::Buffer> {
          const auto uri = name.toUri();
          if (uri == localSourceName)
            return readBuffer(cacheSourcePath, maxBytes);
          if (!localInitializerName.empty() && uri == localInitializerName)
            return readBuffer(cacheInitializerPath, maxBytes);
          return std::nullopt;
        };
    }

    const auto fetchPlainObject = [&] (const std::string& name,
                                       const std::string& digest,
                                       std::uint64_t expectedBytes,
                                       const char* kind) {
      assemblyControl.requireActive();
      const ndn::Name dataName(name);
      logAssemblyProgressLine(projection, "OBJECT_READ_BEGIN", 0.25,
                              expectedBytes, kind);
      logMaterialFetch(kind, dataName, "begin", nullptr, digest);
      std::optional<ndn::Buffer> fetched;
      try {
        fetched = effectiveFetchers.fetchEncryptedLargeData(
          dataName, ndn::Name(projection.plan.serviceName));
      }
      catch (...) {
        logMaterialFetch(kind, dataName, "error", nullptr, digest);
        throw;
      }
      logMaterialFetch(kind, dataName,
                       fetched && !fetched->empty() ? "returned" : "empty",
                       &fetched, digest);
      std::vector<std::uint8_t> emptyFetched;
      NativePlaintextBufferGuard fetchedGuard{fetched ? *fetched : emptyFetched};
      if (!fetched || fetched->empty() || fetched->size() != expectedBytes ||
          fetched->size() > projection.assemblyContract().maxSourceBytes)
        throw std::runtime_error(std::string("DI_CANONICAL_") + kind + "_UNAVAILABLE");
      if (sha256Hex(*fetched) != digest)
        throw std::runtime_error(std::string("DI_CANONICAL_") + kind + "_DIGEST_MISMATCH");
      assemblyControl.requireActive();
      logMaterialFetch(kind, dataName, "verified", &fetched, digest);
      logAssemblyProgressLine(projection, "OBJECT_READ_DONE", 0.25,
                              static_cast<std::uint64_t>(fetched->size()), kind);
      return std::move(*fetched);
    };

    if (materialMetadataPresent) {
      // Inline object indices live in the authenticated root itself. Reject
      // an oversized inline root before fetching the manifest or receipt;
      // producers must publish a bounded receipt instead.
      if (inlineMaterialObjects && rootPayloadBytes > MaxInlineMaterialRootBytes)
        throw std::runtime_error("DI_CANONICAL_INLINE_MATERIAL_METADATA_TOO_LARGE");
      if (materialManifestName.empty() || materialManifestDigest.empty() ||
          materialManifestBytes == 0 || materialIdentityDigest.empty() || !metadata ||
          (!inlineMaterialObjects && (materialReceiptName.empty() ||
                                      materialReceiptDigest.empty() ||
                                      materialReceiptBytes == 0)) ||
          (inlineMaterialObjects && (!materialReceiptName.empty() ||
                                     !materialReceiptDigest.empty() ||
                                     materialReceiptBytes != 0)))
        throw std::runtime_error("DI_CANONICAL_MATERIAL_METADATA_MISSING");
      if (materialManifestBytes > projection.assemblyContract().maxSourceBytes ||
          materialManifestBytes > projection.assemblyContract().maxAssembledBytes ||
          (projection.automaticShapeSeed &&
           materialManifestBytes > NativeCanonicalMaterialPublicationMaxBytes))
        throw std::runtime_error("DI_CANONICAL_MATERIAL_MANIFEST_UNAVAILABLE");
      const auto parseReservation = nativeCanonicalMaterialParseReservation(
        materialManifestBytes, materialReceiptBytes, projection.assemblyContract().maxAssembledBytes);
      if (!parseReservation)
        throw std::runtime_error("DI_CANONICAL_MATERIAL_METADATA_UNAVAILABLE");
      auto manifestBytes = fetchPlainObject(
        materialManifestName, materialManifestDigest,
        materialManifestBytes,
        "material-manifest");
      validateBoundedMaterialJson(manifestBytes, "DI_CANONICAL_MATERIAL_MANIFEST_INVALID");
      auto materialManifest = parseNativeCanonicalMaterialManifest(manifestBytes);
      if (materialManifest->manifestDigest != materialIdentityDigest ||
          materialManifest->sourceDigest != sourceDigest ||
          materialManifest->graphDigest != projection.assemblyContract().graphDigest ||
          materialManifest->initializerDigest != projection.assemblyContract().canonicalInitializerDigest)
        throw std::runtime_error("DI_CANONICAL_MATERIAL_IDENTITY_MISMATCH");
      if (projection.automaticShapeSeed) {
        const auto binding = automaticSourceForMaterial(*materialManifest, root,
                                                        projection, assemblyControl);
        automaticSourceBindingJson = binding.canonicalJson(assemblyControl);
      }
      // The parsed manifest is the authenticated owner from this point on;
      // release the transport copy before retaining selected payloads.
      manifestBytes.clear();
      manifestBytes.shrink_to_fit();
      reportProgress("MATERIAL_MANIFEST_VERIFIED", 0.15);

      boost::property_tree::ptree materialReceipt;
      const boost::property_tree::ptree* materialObjects = nullptr;
      std::uint64_t materialMetadataBytes = materialManifestBytes;
      if (inlineMaterialObjects) {
        materialObjects = &*metadata->get_child_optional("materialObjects");
        validateMaterialObjectRecords(*materialObjects,
                                      "DI_CANONICAL_MATERIAL_RECEIPT_INVALID");
      }
      else {
        if (materialReceiptBytes > projection.assemblyContract().maxSourceBytes ||
            materialMetadataBytes > projection.assemblyContract().maxAssembledBytes ||
            materialReceiptBytes > projection.assemblyContract().maxAssembledBytes - materialMetadataBytes)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_RECEIPT_UNAVAILABLE");
        auto receiptBytes = fetchPlainObject(
          materialReceiptName, materialReceiptDigest, materialReceiptBytes,
          "material-receipt");
        materialReceipt = parseNativeCanonicalMaterialReceipt(receiptBytes, sourceDigest,
          projection.assemblyContract().graphDigest, materialIdentityDigest, materialManifestDigest);
        materialObjects = &*materialReceipt.get_child_optional("materialObjects");
        materialMetadataBytes += materialReceiptBytes;
        receiptBytes.clear();
        receiptBytes.shrink_to_fit();
      }
      reportProgress("MATERIAL_RECEIPT_VERIFIED", 0.25);

      struct MaterialObjectReceipt {
        std::string dataName;
        std::string digest;
        std::uint64_t bytes = 0;
        std::string bundleDigest;
        std::uint64_t bundleBytes = 0;
        std::uint64_t bundleOffset = 0;
        std::optional<std::uint64_t> localOffset{};
      };
      std::map<std::string, MaterialObjectReceipt> objects;
      std::map<std::string, std::pair<std::string, std::uint64_t>> bundleIdentities;
      std::map<std::string, bool> bundleKinds;
      for (const auto& item : *materialObjects) {
        const auto id = item.second.get<std::string>("payloadId", "");
        const auto dataName = item.second.get<std::string>("dataName", "");
        const auto digest = item.second.get<std::string>("digest", "");
        const auto bytes = item.second.get<std::uint64_t>("bytes", 0);
        const auto bundleDigest = item.second.get<std::string>("bundleDigest", "");
        const auto bundleBytes = item.second.get<std::uint64_t>("bundleBytes", 0);
        const auto bundleOffset = item.second.get<std::uint64_t>("bundleOffset", 0);
        const bool bundleFieldsPresent = item.second.count("bundleDigest") != 0 ||
          item.second.count("bundleBytes") != 0 || item.second.count("bundleOffset") != 0;
        const bool hasBundle = bundleFieldsPresent;
        if (bundleFieldsPresent && (!item.second.count("bundleDigest") ||
                                    !item.second.count("bundleBytes") ||
                                    !item.second.count("bundleOffset") ||
                          bundleDigest.empty() || bundleBytes == 0 ||
                          bundleBytes > NativeCanonicalMaterialPublicationMaxBytes))
          throw std::runtime_error("DI_CANONICAL_MATERIAL_BUNDLE_RECEIPT_INVALID");
        const auto kind = bundleKinds.find(dataName);
        if (kind != bundleKinds.end() && kind->second != hasBundle)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_BUNDLE_KIND_MISMATCH");
        bundleKinds[dataName] = hasBundle;
        if (hasBundle) {
          const auto identity = bundleIdentities.emplace(
            dataName, std::make_pair(bundleDigest, bundleBytes));
          if (!identity.second && identity.first->second !=
              std::make_pair(bundleDigest, bundleBytes))
            throw std::runtime_error("DI_CANONICAL_MATERIAL_BUNDLE_IDENTITY_MISMATCH");
        }
        if (id.empty() || dataName.empty() || digest.empty() || bytes == 0 ||
            !objects.emplace(id, MaterialObjectReceipt{dataName, digest, bytes,
                                                       bundleDigest, bundleBytes,
                                                       bundleOffset}).second)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_RECEIPT_INVALID");
      }

      const auto& role = projection.assemblyContract();
      const auto sourceTransform = role.sourceTransformV1.empty() || isEntryProgram
        ? std::optional<NativeOnnxSourceTransformV1>{}
        : NativeOnnxSourceTransformV1::parse(role.sourceTransformV1);
      // An injected Conv bias can be outside the selected nodes' declared inputs.
      std::vector<std::string> transformInitializers;
      if (sourceTransform && sourceTransform->kind == "add-conv-bias")
        transformInitializers.push_back(sourceTransform->bias);
      std::map<std::string, MaterialObjectReceipt> selectedObjects;
      {
        using Reference = NativeCanonicalSource::MaterialReference;
        std::map<std::uint64_t, const Reference*> nodes;
        std::map<std::string_view, const Reference*> initializers;
        std::map<std::string_view, const Reference*> referencesByPayload;
        for (const auto& reference : materialManifest->references) {
          assemblyControl.requireActive();
          if (reference.kind == "graph-node")
            nodes.emplace(reference.nodeIndex, &reference);
          else if (reference.kind == "shared-initializer")
            initializers.emplace(reference.logicalName, &reference);
          referencesByPayload.emplace(reference.payloadId, &reference);
          for (const auto& chunk : reference.chunkPayloadIds)
            referencesByPayload.emplace(chunk, &reference);
        }
        std::set<std::string> selectedIds{materialManifest->templatePayloadId};
        const auto select = [&](const Reference& reference) {
          selectedIds.insert(reference.payloadId);
          selectedIds.insert(reference.chunkPayloadIds.begin(), reference.chunkPayloadIds.end());
        };
        std::set<std::string> selectedDependencies;
        for (const auto nodeIndex : projection.assemblyContract().nodeIndices) {
          assemblyControl.requireActive();
          const auto found = nodes.find(nodeIndex);
          if (found == nodes.end())
            throw std::runtime_error("DI_CANONICAL_MATERIAL_NODE_MISSING");
          select(*found->second);
          selectedDependencies.insert(found->second->dependencies.begin(),
                                      found->second->dependencies.end());
        }
        selectedDependencies.insert(transformInitializers.begin(), transformInitializers.end());
        for (const auto& dependency : selectedDependencies) {
          assemblyControl.requireActive();
          const auto found = initializers.find(dependency);
          if (found == initializers.end())
            throw std::runtime_error("DI_CANONICAL_MATERIAL_INITIALIZER_MISSING");
          select(*found->second);
        }
        for (const auto& payloadId : selectedIds) {
          assemblyControl.requireActive();
          const auto object = objects.find(payloadId);
          if (object == objects.end())
            throw std::runtime_error("DI_CANONICAL_MATERIAL_RECEIPT_MISSING");
          const auto found = referencesByPayload.find(payloadId);
          if (found == referencesByPayload.end())
            throw std::runtime_error("DI_CANONICAL_MATERIAL_REFERENCE_MISSING");
          const auto& reference = *found->second;
          const auto& receipt = object->second;
          const bool isChunk = reference.payloadId != payloadId;
          if ((!isChunk && (reference.digest != receipt.digest || reference.bytes != receipt.bytes)) ||
              (isChunk && receipt.bytes > NativeCanonicalMaterialBundleMaxBytes))
            throw std::runtime_error("DI_CANONICAL_MATERIAL_RECEIPT_MISMATCH");
          selectedObjects.emplace(payloadId, std::move(object->second));
        }
      }
      // The full receipt/index is no longer needed once selected identities
      // have been copied.  This prevents unselected object metadata from
      // overlapping the chunk buffers and model assembly working set.
      objects.clear();
      bundleIdentities.clear();
      bundleKinds.clear();
      materialReceipt.clear();
      // Charge the transient parse/index representation before fetching any
      // selected payload.  The full receipt is released below, but it must fit
      // the same working-set ceiling while it is being authenticated.
      std::uint64_t selectedMaterialBytes = std::max(materialMetadataBytes,
                                                     *parseReservation);
      // A local publication already has an immutable initializer file. Reuse it
      // only for an exact, ordered cover by the selected receipt. A partial
      // graph, different backing, or transformed role keeps the packing path.
      const auto bindLocalRanges = [&] {
        if (!filesystemMaterials || !metadata || isEntryProgram || sourceTransform)
          return;
        const auto bytes = firstUint64(*metadata, {"canonicalInitializerBytes"});
        const auto digest = firstString(*metadata, {"canonicalInitializerObjectDigest"});
        if (!bytes || bytes > assemblyControl.maxSourceBytes || !isSha256Digest(digest))
          return;
        const auto file = options.cacheCompatibilitySourceDir / "payloads" / "sha256" /
                          digest.substr(7, 2) / digest.substr(7);
        struct stat sourceInfo{}, cacheInfo{};
        if (::lstat(file.c_str(), &sourceInfo) != 0 || !S_ISREG(sourceInfo.st_mode) ||
            ::stat(rootPath.c_str(), &cacheInfo) != 0 || sourceInfo.st_dev != cacheInfo.st_dev ||
            std::filesystem::canonical(file) != file)
          return;
        const auto prefix = rootName.getPrefix(-2);
        std::uint64_t offset = 0;
        for (const auto& reference : materialManifest->references) {
          if (reference.kind != "shared-initializer" ||
              !selectedObjects.count(reference.payloadId))
            continue;
          for (const auto& id : reference.chunkPayloadIds) {
            assemblyControl.requireActive();
            auto& item = selectedObjects.at(id);
            if (!item.bundleDigest.empty() || item.localOffset || !isSha256Digest(item.digest) ||
                item.bytes > bytes - offset ||
                ndn::Name(item.dataName) != makeNativeFilesystemRangeName(
                  prefix, digest, offset, item.bytes, item.digest))
              return;
            item.localOffset = offset;
            offset += item.bytes;
          }
        }
        if (offset != bytes)
          return;
        if (selectedMaterialBytes > assemblyControl.maxAssembledBytes ||
            bytes > assemblyControl.maxAssembledBytes - selectedMaterialBytes)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_BUDGET_EXCEEDED");
        canonicalSource.initializerRangeSource = openNativeCanonicalInitializerFile(
          file.string(), bytes, digest, assemblyControl);
        selectedMaterialBytes += bytes;
        sharedInitializer = file;
        initializerFileOwner = canonicalSource.initializerRangeSource;
        logAssemblyProgressLine(projection, "SHARED_INITIALIZER_VERIFIED", 0.25, bytes,
                                "filesystem-ranges");
      };
      bindLocalRanges();
      // Group by serving object so each authenticated bundle can be released
      // before fetching the next one. Selected slices live in the existing
      // private staging directory instead of retaining every bundle on heap.
      std::map<std::string, std::vector<std::string>> payloadsByObject;
      for (const auto& [id, item] : selectedObjects) {
        if (!sharedInitializer.empty() && item.localOffset) {
          NativeCanonicalSource::MaterialPayload payload;
          payload.payloadId = id;
          payload.digest = item.digest;
          payload.rangeSource = canonicalSource.initializerRangeSource;
          payload.rangeOffset = *item.localOffset;
          payload.rangeSize = item.bytes;
          canonicalSource.materialPayloads.push_back(std::move(payload));
        }
        else {
          payloadsByObject[item.dataName].push_back(id);
        }
      }
      std::filesystem::path spoolDirectory;
      BOOST_SCOPE_EXIT_ALL(&spoolDirectory, &protectedRole) {
        if (!spoolDirectory.empty()) {
          std::error_code ignored;
          // The protected lease owns wiping once a spool exists.
          if (protectedRole) std::filesystem::remove(spoolDirectory, ignored);
          else std::filesystem::remove_all(spoolDirectory, ignored);
        }
      };
      auto eraseSpool = eraseProtectedSourceFile;
      if (const char* scratch = std::getenv("NDNSF_DI_MATERIAL_SCRATCH_DIR");
          scratch != nullptr && *scratch != '\0') {
        const std::filesystem::path base(scratch);
        if (!base.is_absolute() || !std::filesystem::is_directory(base) ||
            std::filesystem::canonical(base) != base)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_SCRATCH_INVALID");
        storeWhileAuthorized([&] { spoolDirectory = makePrivateAssemblyDirectory(base); });
        if (protectedRole) {
          eraseSpool = registerNativePlaintextDirectoryWithFileEraser(
            *options.protectedRuntime, spoolDirectory,
            "material-spool-" + spoolDirectory.filename().string());
        }
      }
      const auto spoolPath = (spoolDirectory.empty() ? rootPath : spoolDirectory) /
                             "material.spool";
      const bool nfsStaging = isNfsDirectory(rootPath);
      const bool nfsSpool = spoolDirectory.empty() ? nfsStaging : isNfsDirectory(spoolDirectory);
      std::uint64_t spoolPending = 0;
      auto* spoolSync = nfsSpool ? &spoolPending : nullptr;
      int spoolFd = -1;
      BOOST_SCOPE_EXIT_ALL(&spoolFd) {
        if (spoolFd >= 0) ::close(spoolFd);
      };
      storeWhileAuthorized([&] {
        spoolFd = ::open(spoolPath.c_str(),
          O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR);
        if (spoolFd < 0)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_SPOOL_CREATE_FAILED");
      });
      if (!spoolDirectory.empty())
        logAssemblyProgressLine(projection, "MATERIAL_SPOOL_CREATED", 0.25, 0, "job-scratch");
      ndn::util::Sha256 spoolHash;
      std::uint64_t spoolBytes = 0;
      std::size_t selectedMaterialIndex = canonicalSource.materialPayloads.size();
      // Content-addressed material payload cache.  It is role/recipe neutral:
      // any authenticated payload digest selected by this role can be reused.
      std::optional<NativeMaterialFragmentCache> fragmentCache;
      if (!options.cacheDir.empty() && !(projection.storedModelObjectKeyLease &&
          projection.storedModelObjectKeyLease->hasSharedSource()))
        fragmentCache.emplace(std::filesystem::path(options.cacheDir) / "material");
      const auto appendMaterialPayload = [&] (const std::string& payloadId,
                                              const MaterialObjectReceipt& item,
                                              const std::uint8_t* bytes,
                                              const char* status) {
        if (spoolBytes > assemblyControl.maxAssembledBytes ||
            item.bytes > assemblyControl.maxAssembledBytes - spoolBytes)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_BUDGET_EXCEEDED");
        writeMaterial(spoolFd, bytes, item.bytes, spoolSync);
        spoolHash.update(ndn::span<const std::uint8_t>(bytes, item.bytes));
        NativeCanonicalSource::MaterialPayload payload;
        payload.payloadId = payloadId;
        payload.digest = item.digest;
        payload.rangeOffset = spoolBytes;
        payload.rangeSize = item.bytes;
        canonicalSource.materialPayloads.push_back(std::move(payload));
        spoolBytes += item.bytes;
        logMaterialFetchRange("material-payload", ndn::Name(item.dataName),
                              status, item.bytes, item.digest, item.digest);
        ++selectedMaterialIndex;
        const double materialProgress = selectedObjects.empty() ? 0.55 :
          0.25 + 0.40 * static_cast<double>(selectedMaterialIndex) /
            static_cast<double>(selectedObjects.size());
        reportProgress("MATERIAL_PAYLOAD_VERIFIED", materialProgress);
      };
      for (const auto& group : payloadsByObject) {
        assemblyControl.requireActive();
        const auto& firstObject = selectedObjects.at(group.second.front());
        const bool bundled = !firstObject.bundleDigest.empty();
        const auto fetchedBytes = bundled ? firstObject.bundleBytes : firstObject.bytes;
        // Fragment cache: role-neutral payloads keyed by digest.  A serving
        // group is taken entirely from the cache only when every selected
        // payload is present and digest-valid; otherwise fall back to the
        // authenticated bundle fetch and populate the cache with the verified
        // slices.  The authenticated material manifest/receipt remains the
        // selection authority; the cache only supplies bytes.
        std::vector<std::optional<std::vector<std::uint8_t>>> cachedPayloads;
        bool cachedGroup = fragmentCache.has_value();
        if (cachedGroup) {
          cachedPayloads.reserve(group.second.size());
          for (const auto& payloadId : group.second) {
            const auto object = selectedObjects.find(payloadId);
            if (object == selectedObjects.end()) {
              cachedGroup = false;
              break;
            }
            cachedPayloads.push_back(fragmentCache->read(
              object->second.digest, object->second.bytes,
              NativeCanonicalMaterialBundleMaxBytes));
            if (!cachedPayloads.back()) {
              cachedGroup = false;
              break;
            }
          }
        }
        if (cachedGroup) {
          std::uint64_t cachedBytes = 0;
          for (const auto& bytes : cachedPayloads)
            cachedBytes += bytes->size();
          if (selectedMaterialBytes > assemblyControl.maxAssembledBytes ||
              cachedBytes > assemblyControl.maxAssembledBytes - selectedMaterialBytes)
            throw std::runtime_error("DI_CANONICAL_MATERIAL_BUDGET_EXCEEDED");
          selectedMaterialBytes += cachedBytes;
          for (std::size_t index = 0; index < group.second.size(); ++index) {
            assemblyControl.requireActive();
            const auto& payloadId = group.second[index];
            appendMaterialPayload(payloadId, selectedObjects.at(payloadId),
                                  cachedPayloads[index]->data(), "fragment-cache-hit");
          }
          continue;
        }
        if ((bundled && fetchedBytes > NativeCanonicalMaterialPublicationMaxBytes) ||
            selectedMaterialBytes > assemblyControl.maxAssembledBytes ||
            fetchedBytes > assemblyControl.maxAssembledBytes - selectedMaterialBytes)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_BUDGET_EXCEEDED");
        selectedMaterialBytes += fetchedBytes;
        auto fetched = fetchPlainObject(group.first,
          bundled ? firstObject.bundleDigest : firstObject.digest, fetchedBytes,
          bundled ? "material-bundle" : "material-payload");
        NativePlaintextBufferGuard fetchedGuard{fetched};
        for (const auto& payloadId : group.second) {
          assemblyControl.requireActive();
          const auto& item = selectedObjects.at(payloadId);
          if ((bundled && (item.bundleDigest != firstObject.bundleDigest ||
                           item.bundleBytes != fetchedBytes)) ||
              (!bundled && (item.digest != firstObject.digest || item.bytes != fetchedBytes)))
            throw std::runtime_error("DI_CANONICAL_MATERIAL_BUNDLE_IDENTITY_MISMATCH");
          const auto sliceOffset = bundled ? item.bundleOffset : 0;
          if (sliceOffset > fetched.size() || item.bytes > fetched.size() - sliceOffset)
            throw std::runtime_error("DI_CANONICAL_MATERIAL_BUNDLE_RANGE_INVALID");
          const auto* slice = fetched.data() + static_cast<std::size_t>(sliceOffset);
          // fetchPlainObject verified the whole object. Only a slice of a
          // bundle needs its own digest check after the identity checks above.
          const ndn::span<const std::uint8_t> payload(slice, item.bytes);
          if (bundled && sha256Hex(payload) != item.digest)
            throw std::runtime_error("DI_CANONICAL_MATERIAL_PAYLOAD_DIGEST_MISMATCH");
          appendMaterialPayload(payloadId, item, slice, "verified");
          // Standalone filesystem objects already reside in the source cache.
          // Keep reusable bundle slices and fetched remote objects.
          if (fragmentCache && (bundled || !filesystemMaterials))
            fragmentCache->write(item.digest, payload);
        }
      }
      syncMaterial(spoolFd, spoolSync);
      const auto closeStatus = ::close(spoolFd);
      spoolFd = -1;
      if (closeStatus != 0)
        throw std::runtime_error("DI_CANONICAL_MATERIAL_SPOOL_CLOSE_FAILED");
      auto spoolDigest = spoolHash.toString();
      std::transform(spoolDigest.begin(), spoolDigest.end(), spoolDigest.begin(),
        [] (unsigned char value) { return static_cast<char>(std::tolower(value)); });
      auto spoolControl = assemblyControl;
      spoolControl.maxSourceBytes = assemblyControl.maxAssembledBytes;
      auto spoolOwner = openNativeCanonicalInitializerFile(
        spoolPath.string(), spoolBytes, "sha256:" + spoolDigest, spoolControl);
      for (auto& payload : canonicalSource.materialPayloads) {
        if (!payload.rangeSource)
          payload.rangeSource = spoolOwner;
      }
      const auto releaseMaterialSpool = [&] {
        // The materializer consumed these ranges. The runner owns its own sidecar.
        std::vector<NativeCanonicalSource::MaterialPayload>{}.swap(canonicalSource.materialPayloads);
        spoolOwner.reset();
        storeWhileAuthorized([&] {
          if (eraseSpool) eraseSpool(spoolPath);
          else std::filesystem::remove(spoolPath);
        });
      };
      payloadsByObject.clear();
      selectedObjects.clear();
      canonicalSource.materialManifest = std::move(materialManifest);
      canonicalSource.materializedRole = true;
      canonicalSource.materializedNodeIndices = projection.assemblyContract().nodeIndices;
      canonicalSource.materializedSourceDigest = sourceDigest;
      canonicalSource.materializedGraphDigest = projection.assemblyContract().graphDigest;
      canonicalSource.materializedInitializerDigest =
        projection.assemblyContract().canonicalInitializerDigest;
      if (isEntryProgram) {
        const auto program = NativeOnnxSourceEntryProgramV1::parse(role.sourceTransformV1);
        program.validateRank(projection.plan, role.selectedRole, role.tensorParallelRank);
        const bool tensorProgram = !program.tensorLayouts.empty();
        const auto windows = program.bindSourceOrdinals(role.nodeIndices);
        const auto outputRoot = rootPath / "source-program";
        const auto makePrivateDirectory = [&] (const auto& directory) {
          std::filesystem::create_directory(directory);
          std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
        };
        storeWhileAuthorized([&] { makePrivateDirectory(outputRoot); });
        std::vector<NativeSourceEntryFiles> entries;
        std::uint64_t outputBytes = 0;
        for (std::size_t index = 0; index < program.entries.size(); ++index) {
          assemblyControl.requireActive();
          const auto& entry = program.entries[index];
          const auto matched = std::find_if(projection.plan.steps.begin(), projection.plan.steps.end(),
            [&] (const auto& step) {
              return step.unitId == role.selectedRole && step.artifactEntry == entry.entryId;
            });
          if (matched == projection.plan.steps.end())
            throw std::invalid_argument("source program entry lost its admitted CALL");
          const auto graph = nativeSourceEntryGraphPath(outputRoot, index);
          if (index != 0)
            storeWhileAuthorized([&] { makePrivateDirectory(graph.parent_path()); });
          const auto unslicedPath = rootPath / "program-original.data";
          const auto sidecarPath = graph.parent_path() / "model.onnx.data";
          int unslicedFd = -1;
          int sidecarFd = -1;
          std::uint64_t unslicedPending = 0;
          std::uint64_t sidecarPending = 0;
          auto* unslicedSync = nfsStaging ? &unslicedPending : nullptr;
          auto* sidecarSync = nfsStaging ? &sidecarPending : nullptr;
          BOOST_SCOPE_EXIT_ALL(&unslicedFd, &sidecarFd) {
            if (unslicedFd >= 0) ::close(unslicedFd);
            if (sidecarFd >= 0) ::close(sidecarFd);
          };
          const auto appendFile = [&] (int& fd, const auto& path, const auto& bytes,
                                       std::uint64_t* pending) {
            if (fd < 0) {
              storeWhileAuthorized([&] {
                fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                            S_IRUSR | S_IWUSR);
                if (fd < 0)
                  throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_FILE_CREATE_FAILED");
              });
            }
            writeMaterial(fd, bytes.data(), bytes.size(), pending);
          };
          const auto closeFile = [&] (int& fd, std::uint64_t* pending) {
            syncMaterial(fd, pending);
            if (fd >= 0 && ::close(std::exchange(fd, -1)) != 0)
              throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_FILE_CLOSE_FAILED");
          };
          auto raw = materializeNativeOnnxEntrySource(canonicalSource, entry, windows[index],
            *matched, assemblyControl, [&] (const auto& bytes) {
              appendFile(unslicedFd, unslicedPath, bytes, unslicedSync);
            }, tensorProgram ? &program : nullptr);
          closeFile(unslicedFd, unslicedSync);
          auto sidecarControl = assemblyControl;
          sidecarControl.maxSourceBytes = assemblyControl.maxAssembledBytes;
          const auto original = raw.initializerBytes == 0
            ? std::shared_ptr<const NativeCanonicalByteRangeSource>{}
            : openNativeCanonicalInitializerFile(unslicedPath.string(), raw.initializerBytes,
                                                 raw.initializerDigest, sidecarControl);
          onnx::ModelProto model;
          if (raw.modelBytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
              !model.ParseFromArray(raw.modelBytes.data(), static_cast<int>(raw.modelBytes.size())))
            throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_MATERIALIZED_GRAPH_INVALID");
          OPENSSL_cleanse(raw.modelBytes.data(), raw.modelBytes.size());
          const auto readEntry = [&] (const std::string& location, auto offset, auto count) {
              assemblyControl.requireActive();
              if (location != "model.onnx.data" || !original)
                throw std::runtime_error("DI_CANONICAL_SOURCE_ENTRY_SIDECAR_MISSING");
              return original->read(offset, count);
            };
          const auto writeEntry = [&] (const auto& bytes) {
              if (bytes.size() > role.maxAssembledBytes - outputBytes)
                throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_TOTAL_EXCEEDS_LIMIT");
              appendFile(sidecarFd, sidecarPath, bytes, sidecarSync);
              outputBytes += bytes.size();
            };
          onnx::ModelProto modelOut;
          if (tensorProgram) {
            auto bounded = assemblyControl;
            bounded.maxAssembledBytes = std::min(bounded.maxAssembledBytes,
                                                  role.maxAssembledBytes - outputBytes);
            modelOut = lowerNativeOnnxTensorEntry(std::move(model), program, *matched,
              role.tensorParallelRank, bounded, readEntry, writeEntry);
          }
          else if (entry.transform.isAttention()) {
            modelOut = applyNativeOnnxSourceTransform(model, entry.transform, readEntry, writeEntry);
          }
          else {
            modelOut = lowerNativeMaterializedFfnEntry(std::move(model), entry.transform,
                                                       windows[index], readEntry, writeEntry);
          }
          if (entry.transform.kind == "attention-source-component" && original) {
            for (std::uint64_t offset = 0; offset < raw.initializerBytes;) {
              const auto count = std::min(raw.initializerBytes - offset,
                                          NativeCanonicalMaterialBundleMaxBytes);
              writeEntry(readEntry("model.onnx.data", offset, count));
              offset += count;
            }
          }
          closeFile(sidecarFd, sidecarSync);
          if (original) {
            storeWhileAuthorized([&] {
              if (eraseProtectedSourceFile) eraseProtectedSourceFile(unslicedPath);
              else std::filesystem::remove(unslicedPath);
            });
          }

          NativeCanonicalSource derived;
          auto& file = entries.emplace_back();
          file.entryId = entry.entryId;
          std::string wire;
          if (!modelOut.SerializeToString(&wire) || wire.size() > role.maxAssembledBytes - outputBytes)
            throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_GRAPH_LIMIT");
          derived.modelBytes.assign(wire.begin(), wire.end());
          OPENSSL_cleanse(wire.data(), wire.size());
          if (std::filesystem::is_regular_file(sidecarPath)) {
            file.initializerBytes = std::filesystem::file_size(sidecarPath);
            file.initializerDigest = sha256File(sidecarPath, file.initializerBytes,
                                                assemblyControl.requireActive);
            derived.initializerRangeSource = openNativeCanonicalInitializerFile(sidecarPath.string(),
              file.initializerBytes, file.initializerDigest, sidecarControl);
          }
          const auto identity = canonicalOnnxSourceIdentity(derived, assemblyControl);
          auto recipe = role;
          recipe.materializedRole = true;
          recipe.roleKind = "COMPONENT_SET";
          recipe.layerBegin = 0;
          recipe.layerEnd = 0;
          recipe.tensorParallelDegree = 0;
          recipe.tensorParallelRank = 0;
          recipe.tensorShardV1.clear();
          recipe.sourceTransformV1.clear();
          recipe.graphDigest = identity.graphDigest;
          recipe.canonicalInitializerDigest = identity.initializerDigest;
          recipe.nodeIndices.resize(static_cast<std::size_t>(modelOut.graph().node_size()));
          for (std::size_t node = 0; node < recipe.nodeIndices.size(); ++node)
            recipe.nodeIndices[node] = node;
          const auto port = [] (const auto& slot) {
            return NativeAssemblyTensorContractV3{slot.slotId, slot.dtype, slot.shape};
          };
          recipe.expectedInputs.clear();
          recipe.expectedOutputs.clear();
          for (const auto& slot : matched->inputSlots) recipe.expectedInputs.push_back(port(slot));
          for (const auto& slot : matched->outputSlots) recipe.expectedOutputs.push_back(port(slot));
          recipe.recipeDigest = nativePlanningDigest(canonicalNativeOnnxRecipeJson(recipe));
          // The parent already authenticated the sidecar. Send only the graph to the worker.
          derived.initializerRangeSource.reset();
          storeWhileAuthorized([&] { writeFileAtomic(sourceFile, derived.modelBytes); });
          OPENSSL_cleanse(derived.modelBytes.data(), derived.modelBytes.size());
          std::vector<std::uint8_t>{}.swap(derived.modelBytes);
          const auto prepared = runNativeOnnxAssemblyWorkerAt(options.workerLocation,
            derived, recipe, assemblyControl, &derived, sourceFile);
          file.graphBytes = prepared.modelBytes.size();
          file.graphDigest = prepared.modelDigest;
          if (file.graphBytes > role.maxAssembledBytes - outputBytes)
            throw std::runtime_error("DI_NATIVE_ASSEMBLY_FILE_SET_TOTAL_EXCEEDS_LIMIT");
          outputBytes += file.graphBytes;
          storeWhileAuthorized([&] { writeFileAtomic(graph, prepared.modelBytes); });
          reportProgress("MODEL_TRANSFORMED",
            0.76 + 0.12 * static_cast<double>(index + 1) / program.entries.size());
        }

        releaseMaterialSpool();
        const auto inventory = encodeNativeSourceEntryFiles(entries);
        const auto modelName = root.get<std::string>("modelName", projection.plan.modelName);
        const auto modelDigest = root.get<std::string>("modelIdentityDigest", "");
        if (modelName.empty() || modelDigest.empty())
          throw std::runtime_error("DI_CANONICAL_ROOT_MODEL_IDENTITY_MISSING");
        const auto manifestText = nativeCanonicalJson({
          {"schema", ASSEMBLED_SOURCE_PROGRAM_SCHEMA}, {"sourceEntryFiles", inventory},
          {"modelName", modelName}, {"modelDigest", modelDigest},
          {"assembledModelDigest", entries.front().graphDigest},
          {"recipeDigest", role.recipeDigest}, {"modelManifestDigest", role.modelManifestDigest},
          {"artifactProfileDigest", role.artifactProfileDigest}, {"graphDigest", role.graphDigest},
          {"artifactCoordinate", role.artifactCoordinate}, {"role", role.selectedRole},
          {"roleKind", role.roleKind}, {"tensorShardV1", role.tensorShardV1},
          {"canonicalInitializerDigest", role.canonicalInitializerDigest},
          {"adapterDescriptorDigest", role.adapterDescriptorDigest},
          {"assemblerDescriptorDigest", role.assemblerDescriptorDigest}, {"backendAbi", role.backendAbi},
          {"precision", role.precision}, {"quantization", role.quantization}, {"layout", role.layout},
          {"padding", role.padding}, {"canonicalSourceDigest", sourceDigest},
          {"signer", options.providerIdentity}});
        if (manifestText.size() > MaxAssemblyMetadataBytes)
          throw std::runtime_error("DI_NATIVE_ASSEMBLY_MANIFEST_TOO_LARGE");
        const auto signature = options.signManifest(manifestText);
        if (signature.empty())
          throw std::runtime_error("DI_PROVIDER_ASSEMBLY_SIGNATURE_EMPTY");
        const auto directory = std::filesystem::path(options.cacheDir) / "assembled" /
          safeRole(role.selectedRole) / assembledCacheLeaf(role, role.recipeDigest.substr(7));
        {
          const std::lock_guard<std::mutex> lock(nativeAssemblyFinalizationMutex);
          requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, directory);
          if (!std::filesystem::exists(directory)) {
            storeWhileAuthorized([&] {
              writeFileAtomic(outputRoot / "manifest.json",
                std::vector<std::uint8_t>(manifestText.begin(), manifestText.end()));
              writeFileAtomic(outputRoot / "manifest.signature",
                std::vector<std::uint8_t>(signature.begin(), signature.end()));
              std::filesystem::create_directories(directory.parent_path());
              std::filesystem::rename(outputRoot, directory);
            });
            finalArtifactDirectory = directory;
            finalArtifactDirectoryOwned = true;
          }
        }
        auto verifyOptions = options;
        verifyOptions.reportProgress = {};
        auto reopened = tryLoadNativeCanonicalOnnxRoleFromCache(configuredFetchers, projection,
                                                                verifyOptions);
        if (!reopened)
          throw std::runtime_error("DI_NATIVE_SOURCE_ENTRY_CACHE_REOPEN_FAILED");
        if (protectedRole) reopened->metadata["protectedCacheHit"] = "false";
        reopened->metadata["assembledFrom"] = protectedRole
          ? "protected-assembled-plaintext-cache" : "canonical-root-post-selection";
        reportProgress("SOURCE_PROGRAM_VERIFIED", 0.90);
        sourceScrubber.scrub();
        if (!protectedRole) std::filesystem::remove_all(rootPath);
        finalArtifactDirectoryOwned = false;
        return std::move(*reopened);
      }
      int initializerFd = -1;
      std::uint64_t initializerPending = 0;
      auto* initializerSync = nfsStaging ? &initializerPending : nullptr;
      BOOST_SCOPE_EXIT_ALL(&initializerFd) {
        if (initializerFd >= 0) ::close(initializerFd);
      };
      const auto appendInitializer = [&] (const auto& bytes) {
        assemblyControl.requireActive();
        if (initializerFd < 0) {
          storeWhileAuthorized([&] {
            initializerFd = ::open(initializerFile.c_str(),
              O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR);
            if (initializerFd < 0)
              throw std::runtime_error("DI_CANONICAL_INITIALIZER_FILE_CREATE_FAILED");
          });
        }
        writeMaterial(initializerFd, bytes.data(), bytes.size(), initializerSync);
      };
      if (sourceTransform && sourceTransform->kind == "ffn-pair-partial" &&
          !projection.plan.steps.empty()) {
        const NativeExecutionStepSpec* call = nullptr;
        for (const auto& step : projection.plan.steps) {
          if (step.unitId != role.selectedRole || step.operation == "SUM") continue;
          if (call || step.operation != "CALL_SUBGRAPH")
            throw std::invalid_argument("paired FFN role requires one CALL entry");
          call = &step;
        }
        const auto matchesPort = [] (const auto& slots, const auto& ports) {
          return slots.size() == 1 && ports.size() == 1 &&
                 slots.front().slotId == ports.front().name &&
                 slots.front().dtype == ports.front().dtype &&
                 slots.front().shape == ports.front().shape;
        };
        if (!call || !matchesPort(call->inputSlots, role.expectedInputs) ||
            !matchesPort(call->outputSlots, role.expectedOutputs))
          throw std::invalid_argument("paired FFN CALL differs from its signed role ports");
        NativeOnnxSourceEntryRecipeV1 entry{call->artifactEntry, {}, *sourceTransform, {}, {}};
        for (const auto index : role.nodeIndices)
          entry.sourceNodes.push_back("onnx-node-" + std::to_string(index));
        materializedFiles = materializeNativeOnnxEntrySource(canonicalSource, entry,
          role.nodeIndices, *call, assemblyControl, appendInitializer);
      }
      else if (!sharedInitializer.empty()) {
        materializedFiles = materializeNativeCanonicalModelFiles(canonicalSource, role.nodeIndices,
          role.expectedInputs, role.expectedOutputs, assemblyControl, {});
        if (!materializedFiles.initializerBytes) {
          sharedInitializer.clear();
          canonicalSource.initializerRangeSource.reset();
        }
        else if (materializedFiles.initializerDigest !=
                 firstString(*metadata, {"canonicalInitializerObjectDigest"}))
          throw std::runtime_error("DI_CANONICAL_MATERIAL_PAYLOAD_DIGEST_MISMATCH");
      }
      else {
        materializedFiles = materializeNativeCanonicalModelFiles(canonicalSource, role.nodeIndices,
          role.expectedInputs, role.expectedOutputs, assemblyControl, appendInitializer,
          transformInitializers);
      }
      canonicalSource.modelBytes = std::move(materializedFiles.modelBytes);
      if (initializerFd >= 0) {
        syncMaterial(initializerFd, initializerSync);
        const auto closeStatus = ::close(initializerFd);
        initializerFd = -1;
        if (closeStatus != 0)
          throw std::runtime_error("DI_CANONICAL_INITIALIZER_FILE_CLOSE_FAILED");
        auto initializerControl = assemblyControl;
        initializerControl.maxSourceBytes = assemblyControl.maxAssembledBytes;
        initializerFileOwner = openNativeCanonicalInitializerFile(
          initializerFile.string(), materializedFiles.initializerBytes,
          materializedFiles.initializerDigest, initializerControl);
        canonicalSource.initializerRangeSource = initializerFileOwner;
      }
      // A transformed role executes a derived graph, not the plain selected
      // region. Apply the admitted transform after the authenticated sidecar is
      // owned, so external weight bytes can be read through the same bounded
      // range source the runner will later use.
      if (sourceTransform) {
        auto transform = *sourceTransform;
        onnx::ModelProto sourceModel;
        if (!sourceModel.ParseFromArray(canonicalSource.modelBytes.data(),
                                        static_cast<int>(canonicalSource.modelBytes.size())))
          throw std::runtime_error("DI_CANONICAL_SOURCE_PARSE_FAILED");
        // The planner names a source node by its stable graph id (`onnx-node-N`);
        // the materialized role copies only its selected nodes, whose ONNX names
        // are the export's own (`conv0`). Translate the id to the name the
        // selected graph actually carries before lowering.
        const bool ffnPair = transform.kind == "ffn-pair-partial";
        if (const auto prefix = std::string("onnx-node-");
            !ffnPair && transform.node.rfind(prefix, 0) == 0 &&
            !projection.assemblyContract().nodeIndices.empty()) {
          const auto target = std::stoull(transform.node.substr(prefix.size()));
          const auto first = projection.assemblyContract().nodeIndices.front();
          if (target >= first && target - first <
                static_cast<std::uint64_t>(sourceModel.graph().node_size())) {
            transform.node = sourceModel.graph().node(
              static_cast<int>(target - first)).name();
          }
        }
        const auto derivedInitializer = rootPath / "ffn.onnx.data";
        int derivedFd = -1;
        std::uint64_t derivedPending = 0;
        auto* derivedSync = nfsStaging ? &derivedPending : nullptr;
        BOOST_SCOPE_EXIT_ALL(&derivedFd) {
          if (derivedFd >= 0) ::close(derivedFd);
        };
        std::uint64_t derivedInitializerBytes = 0;
        const auto appendSlice = [&] (const std::vector<std::uint8_t>& bytes) {
          if (!ffnPair || bytes.size() > assemblyControl.maxAssembledBytes -
                                         derivedInitializerBytes)
            throw std::runtime_error("DI_CANONICAL_FFN_SIDECAR_LIMIT");
          if (derivedFd < 0) {
            storeWhileAuthorized([&] {
              derivedFd = ::open(derivedInitializer.c_str(),
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR);
              if (derivedFd < 0)
                throw std::runtime_error("DI_CANONICAL_FFN_SIDECAR_CREATE_FAILED");
            });
          }
          writeMaterial(derivedFd, bytes.data(), bytes.size(), derivedSync);
          derivedInitializerBytes += bytes.size();
        };
        const auto readSlice = [&] (const std::string& location, std::uint64_t offset,
                                    std::uint64_t length) {
          if (ffnPair) {
            assemblyControl.requireActive();
            if (location != "model.onnx.data" || !initializerFileOwner)
              throw std::runtime_error("DI_CANONICAL_FFN_SIDECAR_MISSING");
            return initializerFileOwner->read(offset, length);
          }
          assemblyControl.requireActive();
          if (location != "model.onnx.data" || !canonicalSource.initializerRangeSource)
            throw std::runtime_error("DI_CANONICAL_TRANSFORM_EXTERNAL_MISSING");
          return canonicalSource.initializerRangeSource->read(offset, length);
        };
        const auto derived = ffnPair
          ? lowerNativeMaterializedFfnEntry(std::move(sourceModel), transform,
              projection.assemblyContract().nodeIndices, readSlice, appendSlice)
          : applyNativeOnnxSourceTransform(sourceModel, transform, readSlice, appendSlice);
        if (derivedFd >= 0) {
          syncMaterial(derivedFd, derivedSync);
          const auto closeStatus = ::close(derivedFd);
          derivedFd = -1;
          if (closeStatus != 0)
            throw std::runtime_error("DI_CANONICAL_FFN_SIDECAR_CLOSE_FAILED");
          const auto digest = sha256File(derivedInitializer, derivedInitializerBytes,
                                         assemblyControl.requireActive);
          canonicalSource.initializerRangeSource.reset();
          initializerFileOwner.reset();
          storeWhileAuthorized([&] {
            if (eraseProtectedSourceFile) eraseProtectedSourceFile(initializerFile);
            else std::filesystem::remove(initializerFile);
            std::filesystem::rename(derivedInitializer, initializerFile);
          });
          auto initializerControl = assemblyControl;
          initializerControl.maxSourceBytes = assemblyControl.maxAssembledBytes;
          initializerFileOwner = openNativeCanonicalInitializerFile(
            initializerFile.string(), derivedInitializerBytes, digest, initializerControl);
          canonicalSource.initializerRangeSource = initializerFileOwner;
          materializedFiles.initializerBytes = derivedInitializerBytes;
          materializedFiles.initializerDigest = digest;
        }
        std::string derivedBytes;
        if (!derived.SerializeToString(&derivedBytes) ||
            derivedBytes.size() > assemblyControl.maxAssembledBytes)
          throw std::runtime_error("DI_CANONICAL_TRANSFORM_OUTPUT_INVALID");
        canonicalSource.modelBytes.assign(derivedBytes.begin(), derivedBytes.end());
        // The executable role graph is the derived one, so the role identity
        // must bind it: a role that claims the original graph while running a
        // Slice-prefixed graph would pass a digest check it does not satisfy.
        const auto derivedIdentity = canonicalOnnxSourceIdentity(canonicalSource, assemblyControl);
        canonicalSource.materializedGraphDigest = derivedIdentity.graphDigest;
        canonicalSource.materializedInitializerDigest = derivedIdentity.initializerDigest;
        reportProgress("MODEL_TRANSFORMED", 0.8);
      }
      releaseMaterialSpool();
      canonicalSource.materialManifest.reset();
      // The selected sidecar supersedes any complete source initializer.
      // Keep only its range owner through parent identity admission; the
      // graph-only worker never receives the original initializer vector.
      if (canonicalSource.initializerBytes) {
        auto& initializerBytes = canonicalSource.initializerBytes->asVector();
        if (!initializerBytes.empty())
          OPENSSL_cleanse(initializerBytes.data(), initializerBytes.size());
        std::vector<std::uint8_t>{}.swap(initializerBytes);
        canonicalSource.initializerBytes.reset();
      }
      storeWhileAuthorized([&] { writeFileAtomic(sourceFile, canonicalSource.modelBytes); });
      reportProgress("MODEL_MATERIALIZED", 0.75);
    }
    else {
    const ndn::Name sourceNameValue(sourceName);
    logAssemblyProgressLine(projection, "SOURCE_READ_BEGIN", 0.30,
                            expectedSourceBytes, "source");
    logMaterialFetch("source", sourceNameValue, "begin", nullptr, sourceDigest);
    std::optional<ndn::Buffer> source;
    try {
      source = effectiveFetchers.fetchEncryptedLargeData(
        sourceNameValue, ndn::Name(projection.plan.serviceName));
    }
    catch (...) {
      logMaterialFetch("source", sourceNameValue, "error", nullptr, sourceDigest);
      throw;
    }
    std::vector<std::uint8_t> emptyPayload;
    NativePlaintextBufferGuard sourcePayloadGuard{source ? *source : emptyPayload};
    logMaterialFetch("source", sourceNameValue,
                     source && !source->empty() ? "returned" : "empty", &source,
                     sourceDigest);
    if (!source || source->empty() || source->size() != expectedSourceBytes ||
        source->size() > projection.assemblyContract().maxSourceBytes) {
      if (source && source->size() != expectedSourceBytes) {
        throw std::runtime_error("DI_CANONICAL_SOURCE_SIZE_MISMATCH");
      }
      throw std::runtime_error("DI_CANONICAL_SOURCE_UNAVAILABLE");
    }
    if (sha256Hex(*source) != sourceDigest) {
      throw std::runtime_error("DI_CANONICAL_SOURCE_DIGEST_MISMATCH");
    }
    logMaterialFetch("source", sourceNameValue, "verified", &source, sourceDigest);
    logAssemblyProgressLine(projection, "SOURCE_READ_DONE", 0.40,
                            static_cast<std::uint64_t>(source->size()), "source");
    reportProgress("SOURCE_VERIFIED", 0.40);
    // Transfer the fetched buffer into the canonical source instead of
    // retaining a second 1.5 GiB copy while the worker is running.
    canonicalSource.modelBytes = std::move(*source);
    storeWhileAuthorized([&] { writeFileAtomic(sourceFile, canonicalSource.modelBytes); });

    // External initializers are a second authenticated canonical object.  The
    // graph object alone is not sufficient for ONNX Runtime assembly; keep
    // this metadata optional for existing inline-ONNX roots, but require the
    // complete name/digest/size tuple whenever a root advertises it.
    const auto initializerName = metadata
      ? firstString(*metadata, {"canonicalInitializerDataName",
                                "canonical_initializer_data_name",
                                "initializerDataName", "initializer_data_name"})
      : std::string();
    const auto initializerDigest = metadata
      ? firstString(*metadata, {"canonicalInitializerObjectDigest",
                                "canonical_initializer_object_digest",
                                "initializerObjectDigest",
                                "initializer_object_digest"})
      : std::string();
    const auto expectedInitializerBytes = metadata
      ? firstUint64(*metadata, {"canonicalInitializerBytes",
                                "canonical_initializer_bytes",
                                "initializerBytes", "initializer_bytes"})
      : 0;
    const bool anyInitializerMetadata = !initializerName.empty() ||
      !initializerDigest.empty() || expectedInitializerBytes != 0;
    if (anyInitializerMetadata) {
      if (initializerName.empty() || initializerDigest.empty() ||
          expectedInitializerBytes == 0) {
        throw std::runtime_error("DI_CANONICAL_INITIALIZER_METADATA_MISSING");
      }
      const ndn::Name initializerNameValue(initializerName);
      logAssemblyProgressLine(projection, "INITIALIZER_READ_BEGIN", 0.45,
                              expectedInitializerBytes, "initializer");
      logMaterialFetch("initializer", initializerNameValue, "begin", nullptr,
                       initializerDigest);
      std::optional<ndn::Buffer> initializer;
      try {
        initializer = effectiveFetchers.fetchEncryptedLargeData(
          initializerNameValue, ndn::Name(projection.plan.serviceName));
      }
      catch (...) {
        logMaterialFetch("initializer", initializerNameValue, "error", nullptr,
                         initializerDigest);
        throw;
      }
      NativePlaintextBufferGuard initializerPayloadGuard{initializer ? *initializer : emptyPayload};
      logMaterialFetch("initializer", initializerNameValue,
                       initializer && !initializer->empty() ? "returned" : "empty",
                       &initializer, initializerDigest);
      if (!initializer || initializer->empty() ||
          initializer->size() != expectedInitializerBytes ||
          initializer->size() > projection.assemblyContract().maxSourceBytes) {
        if (initializer && initializer->size() != expectedInitializerBytes) {
          throw std::runtime_error("DI_CANONICAL_INITIALIZER_SIZE_MISMATCH");
        }
        throw std::runtime_error("DI_CANONICAL_INITIALIZER_UNAVAILABLE");
      }
      if (sha256Hex(*initializer) != initializerDigest) {
        throw std::runtime_error("DI_CANONICAL_INITIALIZER_DIGEST_MISMATCH");
      }
      logMaterialFetch("initializer", initializerNameValue, "verified", &initializer,
                       initializerDigest);
      logAssemblyProgressLine(projection, "INITIALIZER_READ_DONE", 0.55,
                              static_cast<std::uint64_t>(initializer->size()),
                              "initializer");
      // Move into the final canonical source owner.  sourceScrubber already
      // covers this vector, including exceptions before worker startup.
      canonicalSource.initializerBytes = std::move(*initializer);
      reportProgress("INITIALIZER_VERIFIED", 0.55);
    }
    }

    const auto modelName = root.get<std::string>("modelName", projection.plan.modelName);
    const auto modelDigest = root.get<std::string>("modelIdentityDigest", "");
    if (modelName.empty() || modelDigest.empty()) {
      throw std::runtime_error("DI_CANONICAL_ROOT_MODEL_IDENTITY_MISSING");
    }
    // OA02 worker transport: the certified recipe and the source bytes cross
    // the pipe, and the child's PASS claim is accepted only after the parent
    // revalidated the model bytes against the certified digest below.
    NativeCertifiedAssembly assembled;
    std::exception_ptr heartbeatError;
    auto workerControl = assemblyControl;
    if (options.reportProgress && assemblyControl.requireActive) {
      // Reuse the parent pipe loop's active checks to publish bounded progress.
      // Keep the worker's first failure authoritative if the reporter also fails.
      workerControl.requireActive = [&assemblyControl, &options, &heartbeatError,
        nextHeartbeat = std::chrono::steady_clock::now() + std::chrono::seconds(1)] () mutable {
        requireActiveAssembly(assemblyControl);
        const auto now = std::chrono::steady_clock::now();
        if (heartbeatError || now < nextHeartbeat)
          return;
        nextHeartbeat = now + std::chrono::seconds(1);
        try {
          options.reportProgress("ASSEMBLY_HEARTBEAT", 0.55);
        }
        catch (...) {
          heartbeatError = std::current_exception();
        }
      };
    }
    try {
      std::filesystem::path workerModelFile;
      const auto workerModelBytes =
        static_cast<std::uint64_t>(canonicalSource.modelBytes.size());
      logAssemblyProgressLine(projection, "WORKER_START", 0.55,
                              workerModelBytes,
                              "assembly-worker");
      auto workerRecipe = projection.assemblyContract();
      if (canonicalSource.materializedRole) {
        if (canonicalSource.materializedNodeIndices != projection.assemblyContract().nodeIndices ||
            canonicalSource.materializedSourceDigest != sourceDigest)
          throw std::runtime_error("DI_CANONICAL_MATERIAL_PROVENANCE_MISMATCH");
        const auto roleIdentity = canonicalOnnxSourceIdentity(canonicalSource, workerControl);
        // A transformed role is authenticated against the derived identity it
        // actually executes; an ordinary role must still match the admitted
        // source graph and initializer identity exactly.
        const bool transformed = !projection.assemblyContract().sourceTransformV1.empty();
        if (transformed) {
          if (canonicalSource.materializedGraphDigest != roleIdentity.graphDigest ||
              canonicalSource.materializedInitializerDigest != roleIdentity.initializerDigest)
            throw std::runtime_error("DI_CANONICAL_MATERIAL_PROVENANCE_MISMATCH");
        }
        else if (canonicalSource.materializedGraphDigest !=
                   projection.assemblyContract().graphDigest ||
                 canonicalSource.materializedInitializerDigest !=
                   projection.assemblyContract().canonicalInitializerDigest) {
          throw std::runtime_error("DI_CANONICAL_MATERIAL_PROVENANCE_MISMATCH");
        }
        workerRecipe.graphDigest = roleIdentity.graphDigest;
        workerRecipe.canonicalInitializerDigest = roleIdentity.initializerDigest;
        workerRecipe.nodeIndices.clear();
        std::size_t workerNodeCount = canonicalSource.materializedNodeIndices.size();
        if (!projection.assemblyContract().sourceTransformV1.empty()) {
          // The derived graph adds lowering nodes (Slice and/or bias Add), so the
          // dense worker coverage must describe the graph it will actually run,
          // not the original selection length.
          onnx::ModelProto derived;
          if (!derived.ParseFromArray(canonicalSource.modelBytes.data(),
                                      static_cast<int>(canonicalSource.modelBytes.size())) ||
              derived.graph().node_size() <= 0)
            throw std::runtime_error("DI_CANONICAL_TRANSFORM_OUTPUT_INVALID");
          workerNodeCount = static_cast<std::size_t>(derived.graph().node_size());
        }
        for (std::size_t index = 0; index < workerNodeCount; ++index)
          workerRecipe.nodeIndices.push_back(index);
        if (workerRecipe.roleKind != "COMPONENT_SET") {
          // The worker sees a dense, re-indexed transformed graph. Keep its
          // layer interval consistent with that node cover; using only
          // nodeCount as layerEnd leaves layerBegin from the original stage
          // and fails for shallow final stages (for example Qwen stage 1 with
          // layerBegin=27 and only 24 transformed nodes).
          workerRecipe.layerBegin = 0;
          workerRecipe.layerEnd = workerRecipe.nodeIndices.size();
        }
        workerRecipe.materializedRole = true;
        workerRecipe.recipeDigest = nativePlanningDigest(
          canonicalNativeOnnxRecipeJson(workerRecipe));
        std::fprintf(stderr, "ASSEMBLER_RECIPE_CANONICAL %s\n",
                     canonicalNativeOnnxRecipeJson(workerRecipe).c_str());
        // The parent has admitted the complete file pair above. This worker
        // certifies only the bounded graph file; it never consumes weights.
        // The independent sidecar owner remains alive through finalization.
        canonicalSource.initializerRangeSource.reset();
        // The materialized role has already been durably staged as
        // canonical.onnx.  Pass that immutable file by descriptor so the
        // worker does not receive another anonymous model-sized vector; the
        // child rechecks size and SHA-256 before streaming protobuf parsing.
        workerModelFile = sourceFile;
        if (!canonicalSource.modelBytes.empty()) {
          OPENSSL_cleanse(canonicalSource.modelBytes.data(),
                          canonicalSource.modelBytes.size());
          std::vector<std::uint8_t>{}.swap(canonicalSource.modelBytes);
        }
        // materializedNodeIndices and the digest fields remain as the compact
        // provenance needed for the recipe and audit; selected payloads and
        // the full manifest were released immediately after materialization.
      }
      assembled = runNativeOnnxAssemblyWorkerAt(
        options.workerLocation, canonicalSource, workerRecipe,
        workerControl, &canonicalSource, workerModelFile);
      if (heartbeatError)
        std::rethrow_exception(heartbeatError);
      logAssemblyProgressLine(projection, "WORKER_DONE", 0.90,
                              static_cast<std::uint64_t>(assembled.modelBytes.size()),
                              "assembly-worker");
      reportProgress("WORKER_ASSEMBLY_VERIFIED", 0.90);
    }
    catch (...) {
      sourceScrubber.scrub();
      logAssemblyProgressLine(projection, "WORKER_FAILED", 0.90, 0,
                              "assembly-worker");
      throw;
    }
    // The worker has returned the certified assembled bytes.  Release and
    // cleanse the parent-side canonical graph/initializer before writing
    // manifests and activating the runner; this bounds both resident set and
    // plaintext lifetime.
    sourceScrubber.scrub();
    if (protectedRole) {
      // The worker consumed the authenticated source from memory. The
      // canonical.onnx staging file is no longer an input to finalization;
      // remove it before sealing/decrypting the assembled artifact so the
      // protected path does not retain a full extra model-sized plaintext
      // file beside its ciphertext and request-scoped runner file.
      try {
        eraseProtectedSourceFile(sourceFile);
      }
      catch (const std::exception& error) {
        throw std::runtime_error(
          std::string("DI_NATIVE_ASSEMBLY_SOURCE_STAGING_CLEANUP_FAILED: ") +
          error.what());
      }
    }
    auto modelBytes = std::move(assembled.modelBytes);
    NativePlaintextBufferGuard modelGuard{modelBytes};
    if (modelBytes.empty() || sha256Hex(modelBytes) != assembled.modelDigest) {
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_MODEL_DIGEST_MISMATCH");
    }
    const bool cudaWholeGraphLowering = usesCudaWholeGraphLowering(projection);
    if (cudaWholeGraphLowering) {
      onnx::ModelProto model;
      if (modelBytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
          !model.ParseFromArray(modelBytes.data(), static_cast<int>(modelBytes.size())))
        throw std::runtime_error("DI_NATIVE_ASSEMBLY_CUDA_GRAPH_INVALID");
      // Lower the admitted graph locally before hashing and signing the final
      // file set. The external initializer sidecar and the sealed ports stay intact.
      const auto fused = fuseNativeCudaConstantRhsTransposes(model);
      if (fused != 0) {
        requireActiveAssembly(options, projection.deadlineMs);
        const auto bytes = model.ByteSizeLong();
        if (bytes == 0 || bytes > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
            bytes > projection.assemblyContract().maxAssembledBytes)
          throw std::runtime_error("DI_NATIVE_ASSEMBLY_CUDA_GRAPH_TOO_LARGE");
        OPENSSL_cleanse(modelBytes.data(), modelBytes.size());
        modelBytes.resize(bytes);
        if (!model.SerializeToArray(modelBytes.data(), static_cast<int>(modelBytes.size())))
          throw std::runtime_error("DI_NATIVE_ASSEMBLY_CUDA_GRAPH_SERIALIZE_FAILED");
        assembled.nodeCount = static_cast<std::uint64_t>(model.graph().node_size());
        assembled.modelDigest = sha256Hex(modelBytes);
        const auto detail = "transposes=" + std::to_string(fused);
        logAssemblyProgressLine(projection, "CUDA_CONSTANT_RHS_TRANSPOSES_FUSED", 0.91,
                                static_cast<std::uint64_t>(bytes), detail.c_str());
      }
    }
    std::string protectedKeyReferenceDigest;
    if (protectedRole) {
      const auto keyReference = options.protectedRuntime->keyReference();
      if (!keyReference)
        throw std::runtime_error("DI_PROTECTED_KEY_REFERENCE_UNAVAILABLE");
      protectedKeyReferenceDigest = keyReference->digest();
    }
    // The stable local cache is recipe-addressed and plaintext. Current
    // Selection/grant validation still gates every lookup; a request-scoped
    // key reference must not become the disk cache identity.
    const bool persistentPlaintextArtifact = protectedRole;
    std::ostringstream manifest;
    const bool hasExternalInitializer = materializedFiles.initializerBytes != 0;
    const auto graphBytes = static_cast<std::uint64_t>(modelBytes.size());
    const auto fileSetDigest = hasExternalInitializer
      ? assembledFileSetDigest(assembled.modelDigest, graphBytes,
          materializedFiles.initializerDigest, materializedFiles.initializerBytes)
      : std::string{};
    manifest << "{\"schema\":" << jsonEscape(hasExternalInitializer
                 ? ASSEMBLED_FILE_SET_SCHEMA : "ndnsf-di-assembled-onnx-v1")
             << ",\"modelName\":"
             << jsonEscape(modelName) << ",\"modelDigest\":"
             << jsonEscape(modelDigest) << ",\"assembledModelDigest\":"
             << jsonEscape(assembled.modelDigest) << ",\"modelManifestDigest\":"
             << jsonEscape(projection.assemblyContract().modelManifestDigest)
             << ",\"artifactProfileDigest\":" << jsonEscape(rootProfile)
             << ",\"graphDigest\":" << jsonEscape(projection.assemblyContract().graphDigest)
             << ",\"role\":" << jsonEscape(projection.assemblyContract().selectedRole)
             << ",\"roleKind\":" << jsonEscape(projection.assemblyContract().roleKind)
             << ",\"artifactDigest\":"
             << jsonEscape(projection.assemblyContract().artifactDigest)
             << ",\"canonicalSourceDataName\":" << jsonEscape(sourceName)
             << ",\"canonicalSourceDigest\":" << jsonEscape(sourceDigest)
             << ",\"canonicalInitializerDigest\":"
             << jsonEscape(projection.assemblyContract().canonicalInitializerDigest)
             << ",\"keyReferenceDigest\":"
             << (protectedRole && !persistentPlaintextArtifact
               ? jsonEscape(protectedKeyReferenceDigest) : "\"\"")
             << ",\"rank\":" << projection.assemblyContract().rank
             << ",\"layerBegin\":" << projection.assemblyContract().layerBegin
             << ",\"layerEnd\":" << projection.assemblyContract().layerEnd
             << ",\"recipeDigest\":" << jsonEscape(projection.assemblyContract().recipeDigest)
             << ",\"adapterDescriptorDigest\":"
             << jsonEscape(projection.assemblyContract().adapterDescriptorDigest)
             << ",\"assemblerDescriptorDigest\":"
             << jsonEscape(projection.assemblyContract().assemblerDescriptorDigest)
             << ",\"backendAbi\":" << jsonEscape(projection.assemblyContract().backendAbi)
             << ",\"precision\":" << jsonEscape(projection.assemblyContract().precision)
             << ",\"quantization\":" << jsonEscape(projection.assemblyContract().quantization)
             << ",\"layout\":" << jsonEscape(projection.assemblyContract().layout)
             << ",\"padding\":" << jsonEscape(projection.assemblyContract().padding)
             << ",\"nodeCount\":" << assembled.nodeCount
             << ",\"onnxChecker\":\"NATIVE_STRUCTURAL_CHECK\",\"onnxRuntimeLoad\":\"PENDING_NATIVE_PROVIDER\",\"signer\":"
             << jsonEscape(options.providerIdentity);
    if (cudaWholeGraphLowering)
      manifest << ",\"providerGraphLowering\":" << jsonEscape(CUDA_WHOLE_GRAPH_LOWERING);
    if (!projection.assemblyContract().tensorShardV1.empty())
      manifest << ",\"tensorShardV1\":" << jsonEscape(projection.assemblyContract().tensorShardV1);
    if (!projection.assemblyContract().artifactCoordinate.empty())
      manifest << ",\"artifactCoordinate\":"
               << jsonEscape(projection.assemblyContract().artifactCoordinate);
    if (hasExternalInitializer) {
      manifest << ",\"assembledModelBytes\":" << graphBytes
               << ",\"externalInitializerBytes\":" << materializedFiles.initializerBytes
               << ",\"externalInitializerDigest\":"
               << jsonEscape(materializedFiles.initializerDigest)
               << ",\"assembledFileSetDigest\":" << jsonEscape(fileSetDigest);
    }
    manifest << "}";
    const auto manifestText = manifest.str();
    std::vector<std::uint8_t> manifestBytes(manifestText.begin(), manifestText.end());
    if (manifestBytes.empty() || manifestBytes.size() > MaxAssemblyMetadataBytes) {
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_MANIFEST_TOO_LARGE");
    }
    requireActiveAssembly(options, projection.deadlineMs);
    const auto signature = options.signManifest(
      std::string(reinterpret_cast<const char*>(manifestBytes.data()), manifestBytes.size()));
    if (signature.empty()) {
      throw std::runtime_error("DI_PROVIDER_ASSEMBLY_SIGNATURE_EMPTY");
    }

    const auto digest = assembled.modelDigest;
    if (digest.rfind("sha256:", 0) != 0 || digest.size() != 71) {
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_MODEL_IDENTITY_INVALID");
    }
    // Hold the finalization mutex only while the immutable directory files
    // are created/verified.  Do not keep it across runner-spec construction
    // or exception unwinding: NativeAssemblyArtifactDirectoryOwner cleanup
    // acquires the same mutex and would otherwise self-deadlock.
    std::filesystem::path finalDir;
    std::filesystem::path finalModel;
    std::filesystem::path encryptedArtifactPath;
    std::string encryptedArtifactDigest;
    bool residencyIndexUpdateStarted = false;
    {
    logAssemblyProgressLine(projection, "CACHE_FINALIZATION_BEGIN", 0.92,
                            static_cast<std::uint64_t>(modelBytes.size()),
                            persistentPlaintextArtifact ? "plaintext-cache" :
                                                         "protected-cache");
    std::unique_lock<std::mutex> finalizationLock(nativeAssemblyFinalizationMutex);
    const auto persistentCacheKey = projection.assemblyContract().recipeDigest;
    if (!isSha256Digest(persistentCacheKey))
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_RECIPE_DIGEST_INVALID");
    finalDir = std::filesystem::path(options.cacheDir) /
      (persistentPlaintextArtifact || !protectedRole ? "assembled" : "protected") /
      safeRole(projection.assemblyContract().selectedRole) /
      assembledCacheLeaf(projection.assemblyContract(), persistentPlaintextArtifact || !protectedRole
         ? canonicalAssembledCacheKey(projection).substr(7)
         : protectedAssembledCacheKey(projection, options.roleAssemblySpecDigest,
                                      protectedKeyReferenceDigest));
    requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, finalDir);
    if (options.persistentRecipeResidencyIndex)
      residencyIndexUpdateStarted =
        options.persistentRecipeResidencyIndex->beginUpdate();
    const bool finalDirWasAbsent = !std::filesystem::exists(finalDir);
    std::filesystem::create_directories(finalDir);
    if (finalDirWasAbsent) {
      finalArtifactDirectory = finalDir;
      finalArtifactDirectoryOwned = true;
    }
    requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, finalDir);
    if (protectedRole && !persistentPlaintextArtifact && finalDirWasAbsent) {
      protectedArtifactDirectory = finalDir;
      protectedArtifactOwned = true;
    }
    finalModel = finalDir / "model.onnx";
    const auto finalManifest = finalDir / "manifest.json";
    const auto finalSignature = finalDir / "manifest.signature";
    if (persistentPlaintextArtifact) {
      // The explicit cache-compatibility diagnostic has already passed
      // authenticated Selection and an authorized ProtectedRuntime.  It is
      // deliberately a plaintext, recipe-addressed cache, so do not create
      // a model-sized ciphertext and decrypt it again just to populate this
      // diagnostic cache.  The ordinary protected Repo path below retains
      // its encrypted-at-rest contract.
      if (std::filesystem::exists(finalModel)) {
        if (sha256File(finalModel, projection.assemblyContract().maxAssembledBytes) != digest) {
          std::error_code staleError;
          std::filesystem::remove_all(finalDir, staleError);
          if (staleError)
            throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_CONFLICT");
          finalArtifactDirectoryOwned = true;
          std::filesystem::create_directories(finalDir);
        }
      }
      if (!std::filesystem::exists(finalModel)) {
        logAssemblyProgressLine(projection, "CACHE_MODEL_WRITE_BEGIN", 0.94,
                                static_cast<std::uint64_t>(modelBytes.size()),
                                "model.onnx");
        writeSharedAssembledModel(options.cacheDir, finalModel, modelBytes, digest);
        logAssemblyProgressLine(projection, "CACHE_MODEL_WRITE_DONE", 0.96,
                                static_cast<std::uint64_t>(modelBytes.size()),
                                "model.onnx");
      }
      OPENSSL_cleanse(modelBytes.data(), modelBytes.size());
      std::vector<std::uint8_t>().swap(modelBytes);
    }
    else if (protectedRole) {
      // Source and native assembly buffers are already owned by the staging-directory lease.
      // Ciphertext alone is retained in the final cache; the authenticated
      // plaintext handoff is streamed into the private staging directory.
      const std::string profile = "\"ndnsf-di-provider-workdir-scratch-v1\"";
      const NativeAssembledEntryContext context{
        projection.assemblyContract().modelManifestDigest, options.roleAssemblySpecDigest,
        sha256Hex(std::vector<std::uint8_t>(profile.begin(), profile.end())),
        "MODEL_PROTO", protectedKeyReferenceDigest};
      const auto cipherPath = finalDir / "model.onnx.cipher";
      options.protectedRuntime->withContentKey(nowMs(), [&] (const auto& key) {
        encryptedArtifactDigest = sealNativeAssembledEntryToFile(
          key, modelBytes, cipherPath, context);
      });
      encryptedArtifactPath = cipherPath;
      OPENSSL_cleanse(modelBytes.data(), modelBytes.size());
      std::vector<std::uint8_t>().swap(modelBytes);
      options.protectedRuntime->withContentKey(nowMs(), [&] (const auto& key) {
        // Keep both authority and directory lifetime through the plaintext
        // write; a cancellation after decryption must not recreate its lease.
        finalModel = rootPath / "model.onnx";
        openNativeAssembledEntryToFile(
          key, cipherPath, finalModel, context,
          projection.assemblyContract().maxAssembledBytes, encryptedArtifactDigest);
      });
      const auto ciphertextDigestPath = finalDir / "model.onnx.cipher.digest";
      const std::vector<std::uint8_t> ciphertextDigestBytes(
        encryptedArtifactDigest.begin(), encryptedArtifactDigest.end());
      if (std::filesystem::exists(ciphertextDigestPath) &&
          readFile(ciphertextDigestPath, 128) != ciphertextDigestBytes) {
        throw std::runtime_error(
          "DI_NATIVE_ASSEMBLY_CIPHERTEXT_DIGEST_CACHE_CONFLICT");
      }
      if (!std::filesystem::exists(ciphertextDigestPath))
        writeFileAtomic(ciphertextDigestPath, ciphertextDigestBytes);
    }
    else if (std::filesystem::exists(finalModel) &&
             readFile(finalModel, projection.assemblyContract().maxAssembledBytes) != modelBytes) {
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_CACHE_CONFLICT");
    }
    if (!protectedRole && !std::filesystem::exists(finalModel)) {
      writeSharedAssembledModel(options.cacheDir, finalModel, modelBytes, digest);
    }
    if (hasExternalInitializer) {
      const auto finalInitializer = finalDir / "model.onnx.data";
      requireAssemblyDirectoryUnderCacheRoot(options.cacheDir, finalInitializer);
      // Link directly into the persistent cache, never into the staging
      // lease whose eraser must not touch shared source bytes. Verify the
      // resulting member through the same path as a cache reopen.
      if (!sharedInitializer.empty() && !std::filesystem::exists(finalInitializer)) {
        std::error_code linkError;
        storeWhileAuthorized([&] {
          std::filesystem::create_hard_link(sharedInitializer, finalInitializer, linkError);
        });
        if (linkError) {
          // A readable source on a bind mount may not support hard links.
          // Keep failure cleanup under the staging lease and verify the copy below.
          if (linkError != std::errc::cross_device_link &&
              linkError != std::errc::operation_not_permitted &&
              linkError != std::errc::permission_denied &&
              linkError != std::errc::operation_not_supported &&
              linkError != std::errc::too_many_links)
            throw std::system_error(linkError, "link shared initializer");
          int fd = -1;
          BOOST_SCOPE_EXIT_ALL(&fd) { if (fd >= 0) ::close(fd); };
          storeWhileAuthorized([&] {
            fd = ::open(initializerFile.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
                        O_CLOEXEC, S_IRUSR | S_IWUSR);
            if (fd < 0)
              throw std::runtime_error("DI_CANONICAL_INITIALIZER_FILE_CREATE_FAILED");
          });
          std::uint64_t pending = 0;
          auto* sync = isNfsDirectory(rootPath) ? &pending : nullptr;
          for (std::uint64_t offset = 0; offset < materializedFiles.initializerBytes;) {
            const auto count = std::min(NativeCanonicalMaterialBundleMaxBytes,
                                        materializedFiles.initializerBytes - offset);
            const auto bytes = initializerFileOwner->read(offset, count);
            writeMaterial(fd, bytes.data(), count, sync);
            offset += count;
          }
          syncMaterial(fd, sync);
          const auto status = ::close(fd);
          fd = -1;
          if (status != 0)
            throw std::runtime_error("DI_CANONICAL_INITIALIZER_FILE_CLOSE_FAILED");
          storeWhileAuthorized([&] { std::filesystem::rename(initializerFile, finalInitializer); });
        }
      }
      if (std::filesystem::exists(finalInitializer)) {
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(finalInitializer)) ||
            std::filesystem::file_size(finalInitializer) != materializedFiles.initializerBytes ||
            sha256File(finalInitializer, projection.assemblyContract().maxAssembledBytes,
                       assemblyControl.requireActive) !=
              materializedFiles.initializerDigest)
          throw std::runtime_error("DI_NATIVE_ASSEMBLY_INITIALIZER_CACHE_CONFLICT");
      }
      else {
        // Move the inode out of the request's plaintext lease. A hard link
        // would let later staging zeroization corrupt the persistent member.
        storeWhileAuthorized([&] { std::filesystem::rename(initializerFile, finalInitializer); });
      }
    }
    if (std::filesystem::exists(finalManifest) &&
        readFile(finalManifest, MaxAssemblyMetadataBytes) != manifestBytes) {
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_MANIFEST_CACHE_CONFLICT");
    }
    if (!std::filesystem::exists(finalManifest)) {
      writeFileAtomic(finalManifest, manifestBytes);
    }
    const std::vector<std::uint8_t> signatureBytes(signature.begin(), signature.end());
    if (std::filesystem::exists(finalSignature) &&
        readFile(finalSignature, MaxAssemblyMetadataBytes) != signatureBytes) {
      throw std::runtime_error("DI_NATIVE_ASSEMBLY_SIGNATURE_CACHE_CONFLICT");
    }
    if (!std::filesystem::exists(finalSignature)) {
      writeFileAtomic(finalSignature, signatureBytes);
    }
    if (residencyIndexUpdateStarted)
      options.persistentRecipeResidencyIndex->record(
        placementResidencyIdentity(projection), finalDir);
    logAssemblyProgressLine(projection, "CACHE_FINALIZATION_DONE", 0.98,
                            static_cast<std::uint64_t>(modelBytes.size()),
                            "artifact-files");
    }

    NativeModelRunnerSpec spec;
    spec.role = projection.assemblyContract().selectedRole;
    spec.kind = "onnx";
    spec.backend = projection.assemblyContract().backend;
    spec.requiredCustomOpDomains = projection.assemblyContract().customOpDomains;
    spec.path = finalModel.string();
    spec.metadata = {
      {"artifactDigest", projection.assemblyContract().artifactDigest},
      {"fragmentDigest", projection.assemblyContract().artifactDigest},
      {"recipeDigest", projection.assemblyContract().recipeDigest},
      {"modelManifestDigest", projection.assemblyContract().modelManifestDigest},
      {"artifactProfileDigest", projection.assemblyContract().artifactProfileDigest},
      {"graphDigest", projection.assemblyContract().graphDigest},
      {"canonicalInitializerDigest", projection.assemblyContract().canonicalInitializerDigest},
      {"adapterDescriptorDigest", projection.assemblyContract().adapterDescriptorDigest},
      {"assemblerDescriptorDigest", projection.assemblyContract().assemblerDescriptorDigest},
      {"backendAbi", projection.assemblyContract().backendAbi},
      {"precision", projection.assemblyContract().precision},
      {"quantization", projection.assemblyContract().quantization},
      {"layout", projection.assemblyContract().layout},
      {"padding", projection.assemblyContract().padding},
      {"maxSourceBytes", std::to_string(projection.assemblyContract().maxSourceBytes)},
      {"maxAssembledBytes", std::to_string(
          projection.assemblyContract().maxAssembledBytes)},
      {"maxNodes", std::to_string(projection.assemblyContract().maxNodes)},
      {"assembledModelDigest", digest},
      {"assemblyManifestDigest", sha256Hex(manifestBytes)},
      {"assemblySignature", signature},
      {"assembledFrom", protectedRole
        ? "protected-assembled-plaintext-cache"
        : (cacheCompatibilityMode
          ? "cache-compatibility-local-source"
          : "canonical-root-post-selection")},
    };
    if (hasExternalInitializer) {
      spec.metadata["assembledArtifactSchema"] = ASSEMBLED_FILE_SET_SCHEMA;
      spec.metadata["assembledModelBytes"] = std::to_string(graphBytes);
      spec.metadata["externalInitializerBytes"] = std::to_string(materializedFiles.initializerBytes);
      spec.metadata["externalInitializerDigest"] = materializedFiles.initializerDigest;
      spec.metadata["assembledFileSetDigest"] = fileSetDigest;
      validateNativeAssembledArtifactFiles(spec, options.cacheDir,
        projection.assemblyContract().maxAssembledBytes, true, assemblyControl.requireActive);
    }
    // Carry the authenticated generation contract into the runner spec. The
    // provider-side preparation hook narrows the successor map to this local
    // role before the runner is constructed; keeping the projection fields on
    // the assembled spec prevents an adapter-local default from changing the
    // signed dynamic-past or causal-position contract.
    if (projection.generationContract.enabled && !projection.automaticShapeSeed) {
      const auto& generation = projection.generationContract;
      if (!generation.stateSuccessorMap.empty())
        spec.metadata["stateSuccessorMap"] = generation.stateSuccessorMap;
      if (!generation.positionInputPolicy.empty())
        spec.metadata["positionInputPolicy"] = generation.positionInputPolicy;
      if (!generation.attentionMaskInputName.empty())
        spec.metadata["attentionMaskInputName"] = generation.attentionMaskInputName;
      if (!generation.positionIdsInputName.empty())
        spec.metadata["positionIdsInputName"] = generation.positionIdsInputName;
      if (!generation.cachePositionInputName.empty())
        spec.metadata["cachePositionInputName"] = generation.cachePositionInputName;
    }
    if (protectedRole && !persistentPlaintextArtifact)
      spec.metadata["encryptedArtifactPath"] = encryptedArtifactPath.string();
    if (protectedRole && !persistentPlaintextArtifact)
      spec.metadata["encryptedArtifactDigest"] = encryptedArtifactDigest;
    if (protectedRole && !persistentPlaintextArtifact) {
      // The ciphertext directory is a durable, content-addressed cache entry.
      // Only rootPath/model.onnx remains request-scoped and is erased by the
      // ProtectedRuntime plaintext lease.
      spec.metadata["protectedArtifactPersistent"] = "true";
      spec.metadata["protectedCacheHit"] = "false";
      spec.metadata["protectedKeyReferenceDigest"] = protectedKeyReferenceDigest;
    }
    if (protectedRole && persistentPlaintextArtifact) {
      spec.metadata["protectedArtifactPersistent"] = "true";
      spec.metadata["protectedPlaintextPersistent"] = "true";
      spec.metadata["protectedCacheHit"] = "false";
      spec.metadata["assembledCachePath"] = finalModel.string();
    }
    bindNativeRunnerOutputScopes(projection, spec);
    bindNativeRunnerUnrankedInputs(projection, spec);
    bindAutomaticOnnxRunnerIo(spec, projection);
    // A rank that must execute a sealed step template gets its per-entry table
    // here, after the rank file is final and before the spec leaves the
    // assembler. Doing it earlier would split a file that is still being
    // finalized; doing it later would hand the Provider a whole-role spec that
    // runs the complete rank graph once per step.
    if (!projection.plan.steps.empty() &&
        !configureCanonicalOnnxEntries(projection, spec, options.cacheDir, assemblyControl) &&
        !detail::bindNativeWholeRegionEntry(projection, spec)) {
      if (projection.assemblyContract().adapterId != "qwen")
        throw std::invalid_argument("step plan has no supported verified material entry contract");
      const auto rankRole = projection.assemblyContract().selectedRole;
      // Preserve the sealed global interval. A regional rank graph contains only
      // its own layers; its exclusive end is not a local layer count.
      const auto& contract = projection.assemblyContract();
      const std::uint64_t layers = contract.layerEnd > contract.layerBegin
        ? contract.layerEnd : 0;
      if (layers == 0) {
        throw std::runtime_error(
          "DI_NATIVE_ASSEMBLY_ENTRY_TABLE_LAYERS_UNKNOWN: the role does not "
          "declare a layer range, so the entry taxonomy cannot be built");
      }
      std::vector<NativeExecutionStepSpec> ownedSteps;
      for (const auto& step : projection.plan.steps)
        if (step.unitId == rankRole) ownedSteps.push_back(step);
      if (ownedSteps.empty()) {
        throw std::runtime_error(
          "DI_NATIVE_ASSEMBLY_ENTRY_TABLE_NO_STEPS: the role has no steps to bind");
      }
      // The sealed contract is the only authority on this rank's TP identity, so
      // pass it through: a degree above one narrows every entry to this rank's
      // shard, and a pipeline role keeps full width.
      // The head belongs to the terminal response owner, and the assembler knows which
      // projection that is from the authenticated dataflow. Passing it is what keeps a
      // non-egress table from holding an entry its own steps never reference.
      // Only the unit that owns the terminal response keeps the head. Every other rank
      // drops it, so its table holds exactly the entries its own steps reference. A
      // projection that marks no owner has no head to drop, and passing the rank itself
      // would demand one -- so an empty value is passed through.
      const std::string egressRole = projection.dataflow.terminalResponseOwner
        ? rankRole : std::string{};
      const qwen::QwenTpAssemblyControl tableControl{
        assemblyControl.deadline, assemblyControl.requireActive, contract.maxAssembledBytes};
      qwen::configureQwenTpRankSpec(spec, layers, ownedSteps,
                                    contract.maxAssembledBytes,
                                    contract.tensorParallelDegree,
                                    contract.tensorParallelRank,
                                    egressRole, &tableControl, contract.layerBegin,
                                    contract.tensorShardV1);
      logAssemblyProgressLine(projection, "ENTRY_TABLE_READY", 0.99,
                              static_cast<std::uint64_t>(layers), "entries");
    }
    requireActiveAssembly(options, projection.deadlineMs);
    if (!automaticSourceBindingJson.empty())
      spec.metadata["automaticSourceBinding"] = std::move(automaticSourceBindingJson);
    logAssemblyProgressLine(projection, "RUNNER_SPEC_READY", 1.0, 0, "runner");
    if (!protectedRole) std::filesystem::remove_all(rootPath);
    // The Provider cache receives the runner metadata and installs its own
    // eviction cleanup only after this function returns successfully.
    requireActiveAssembly(assemblyControl);
    protectedArtifactOwned = false;
    finalArtifactDirectoryOwned = false;
    return spec;
  }
  catch (...) {
    reportAssemblyFailure(projection, protectedRole ? options.protectedRuntime.get() : nullptr);
    logAssemblyProgressLine(projection, "ASSEMBLY_FAILED", 0.0, 0, "exception");
    const auto failure = std::current_exception();
    if (protectedRole) {
      // Registration itself can fail before the empty directory gains a
      // lease. Remove only an empty directory here; leases own all wiping.
      std::error_code ignored;
      if (protectedArtifactOwned && !protectedArtifactDirectory.empty())
        std::filesystem::remove_all(protectedArtifactDirectory, ignored);
      std::filesystem::remove(rootPath, ignored);
    }
    else std::filesystem::remove_all(rootPath);
    if (finalArtifactDirectoryOwned && !finalArtifactDirectory.empty()) {
      std::error_code ignored;
      std::filesystem::remove_all(finalArtifactDirectory, ignored);
    }
    std::rethrow_exception(failure);
  }
}

NativeModelRunnerSpec
prepareNativeCanonicalOnnxRole(
  ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
  const NativeSelectionProjectionV3& projection,
  const NativeCanonicalOnnxAssemblerOptions& options)
{
  const auto fetchers = canonicalOnnxFetchersFor(ctx, projection);
  auto effective = options;
  effective.shouldCancel = [&ctx, configured = options.shouldCancel,
                           automatic = projection.automaticShapeSeed.has_value()] {
    return (configured && configured()) || (ctx.isStreamed() && ctx.streamCancelled()) ||
           (automatic && !ctx.hasCurrentWorkAuthority());
  };
  return prepareNativeCanonicalOnnxRole(fetchers, projection, effective);
}

} // namespace ndnsf::di
