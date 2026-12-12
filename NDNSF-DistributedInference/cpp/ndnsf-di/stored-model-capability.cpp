#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-capability.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-repository.hpp"
#include "ndnsf-distributed-repo/repo-commit-pipeline.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-private-checkpoint-file.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-symmetric-crypto.hpp"

#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/util/segmenter.hpp>
#include <ndn-cxx/util/string-helper.hpp>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#include <ndn-cxx/util/random.hpp>

#include "ndn-service-framework/FileKeyRing.hpp"
#include "ndn-service-framework/SealedField.hpp"

#include "detail/native-symmetric-crypto.hpp"

namespace ndnsf::di {
namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr std::uint64_t MAX_OBJECT_BYTES = 1ULL << 30;
constexpr std::uint64_t MAX_INDEX_BYTES = 16ULL << 20;
constexpr char HANDLE_MAGIC[] = "NDNSF-DI-STORED-MODEL-HANDLE-v1\n";
constexpr char SEALED_HANDLE_MAGIC[] = "NDNSF-DI-STORED-MODEL-HANDLE-v2\n";

void
requireImpl(bool condition, const char* file, int line)
{
  if (!condition) {
    // The call site is part of the diagnosis: every check in this module used to throw the same
    // sentence, which made a failure impossible to place without a debugger.
    throw std::runtime_error(std::string("DI_STORED_MODEL_REJECTED: invalid capability or object at ") +
                             file + ":" + std::to_string(line));
  }
}

#define require(condition) requireImpl((condition), __FILE__, __LINE__)

struct Cleanse
{
  Bytes& bytes;
  ~Cleanse() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

struct FileDescriptor
{
  int value;
  ~FileDescriptor() { ::close(value); }
};

std::filesystem::path
canonicalSlot(const std::filesystem::path& file)
{
  const auto parent = file.has_parent_path() ? file.parent_path() : std::filesystem::path(".");
  return std::filesystem::canonical(parent) / file.filename();
}

void
lockHandleOutput(const std::filesystem::path& destination, FileDescriptor& lock)
{
  require(!destination.empty() && !destination.filename().empty() &&
          destination.filename() != "." && destination.filename() != ".." &&
          destination.extension() != ".lock");
  const auto path = destination.has_parent_path() ? destination.parent_path() :
                                                    std::filesystem::path(".");
  FileDescriptor parent{::open(path.c_str(),
    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)};
  struct stat status{};
  require(parent.value >= 0 && ::fstat(parent.value, &status) == 0 &&
          status.st_uid == ::geteuid() && (status.st_mode & 0022) == 0);
  const auto lockName = destination.filename().string() + ".lock";
  lock.value = ::openat(parent.value, lockName.c_str(),
    O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
  require(lock.value >= 0 && ::fstat(lock.value, &status) == 0 &&
          S_ISREG(status.st_mode) && status.st_uid == ::geteuid() && status.st_nlink == 1 &&
          (status.st_mode & 07777) == 0600);
  if (::flock(lock.value, LOCK_EX | LOCK_NB) != 0)
    throw std::runtime_error(errno == EWOULDBLOCK ? "DI_STORED_MODEL_HANDLE_OUTPUT_BUSY" :
                                                      "DI_STORED_MODEL_HANDLE_OUTPUT_LOCK_FAILED");
}

std::string
digest(const std::uint8_t* bytes, std::size_t size)
{
  unsigned char hash[SHA256_DIGEST_LENGTH];
  SHA256(bytes, size, hash);
  std::string result = "sha256:";
  for (const auto value : hash) {
    result += "0123456789abcdef"[value >> 4];
    result += "0123456789abcdef"[value & 15];
  }
  return result;
}

bool
isDigest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [] (unsigned char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

void
requireObjectName(const ndn::Name& producer, const ndn::Name& name)
{
  require(!producer.empty() && producer.size() < name.size() && producer.isPrefixOf(name) &&
          name.wireEncode().size() <= 4096 && !name[-1].isSegment() &&
          !name[-1].isImplicitSha256Digest());
}

std::string
objectContext(const ndn::Name& producer, const ndn::Name& name)
{
  requireObjectName(producer, name);
  const auto& wire = name.wireEncode();
  std::string result = "NDNSF-DI/stored-model/object/v1:";
  result.append(reinterpret_cast<const char*>(wire.data()), wire.size());
  return result;
}

void
writeAll(int fd, const std::uint8_t* bytes, std::size_t size)
{
  while (size > 0) {
    const auto count = ::write(fd, bytes, size);
    if (count < 0 && errno == EINTR)
      continue;
    require(count > 0);
    bytes += count;
    size -= count;
  }
}

Bytes
readPrivateFile(const std::filesystem::path& source, std::uint64_t maximum,
                const std::function<void()>& current = {})
{
  if (current) current();
  const int raw = ::open(source.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  require(raw >= 0);
  const FileDescriptor fd{raw};
  struct stat status{};
  require(::fstat(raw, &status) == 0 && S_ISREG(status.st_mode) &&
          status.st_uid == ::geteuid() && status.st_nlink == 1 &&
          (status.st_mode & 07777) == 0600 && status.st_size > 0 &&
          static_cast<std::uint64_t>(status.st_size) <= maximum);
  Bytes bytes(static_cast<std::size_t>(status.st_size));
  try {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      if (current) current();
      const auto count = ::read(raw, bytes.data() + offset,
        std::min<std::size_t>(1U << 20, bytes.size() - offset));
      if (count < 0 && errno == EINTR) continue;
      require(count > 0);
      offset += static_cast<std::size_t>(count);
    }
    std::uint8_t extra;
    require(::read(raw, &extra, 1) == 0);
    if (current) current();
  }
  catch (...) {
    OPENSSL_cleanse(bytes.data(), bytes.size());
    throw;
  }
  return bytes;
}

} // namespace

NativeStoredModelHandle::~NativeStoredModelHandle()
{
  OPENSSL_cleanse(masterKey.data(), masterKey.size());
}

NativeStoredModelHandle&
NativeStoredModelHandle::operator=(const NativeStoredModelHandle& other)
{
  if (this != &other) {
    NativeStoredModelHandle copy(other);
    *this = std::move(copy);
  }
  return *this;
}

NativeStoredModelHandle&
NativeStoredModelHandle::operator=(NativeStoredModelHandle&& other) noexcept
{
  if (this != &other) {
    OPENSSL_cleanse(masterKey.data(), masterKey.size());
    producer = std::move(other.producer);
    repository = std::move(other.repository);
    rootName = std::move(other.rootName);
    rootWireDigest = std::move(other.rootWireDigest);
    masterKey = std::move(other.masterKey);
    // The parts table is part of the private capability: dropping it here made
    // an assigned handle silently lose every part reference and key.
    parts = std::move(other.parts);
  }
  return *this;
}

NativeStoredModelPartReference::~NativeStoredModelPartReference()
{
  OPENSSL_cleanse(masterKey.data(), masterKey.size());
}

void
NativeStoredModelReference::validate() const
{
  requireObjectName(producer, rootName);
  require(!repository.empty() && repository.wireEncode().size() <= 4096 &&
          isDigest(rootWireDigest));
}

void
NativeStoredModelPartReference::validate() const
{
  require(!partId.empty() && partId.size() <= 16 &&
          partId.find_first_not_of("0123456789") == std::string::npos);
  publication.validate();
  require(masterKey.size() == 32);
}

void
NativeStoredModelHandle::validate() const
{
  NativeStoredModelReference::validate();
  require(masterKey.size() == 32);
  std::set<std::string> ids;
  for (const auto& part : parts) {
    part.validate();
    require(part.publication.producer == producer);
    require(ids.insert(part.partId).second);
  }
  require(parts.size() <= 4096);
}

std::vector<NativeStoredModelPartReference>
NativeStoredModelHandle::partReferences() const
{
  if (!parts.empty())
    return parts;
  // v1 downgrade: the single publication is the only implicit part.
  NativeStoredModelPartReference part;
  part.partId = "1";
  static_cast<NativeStoredModelReference&>(part.publication) =
    static_cast<const NativeStoredModelReference&>(*this);
  part.masterKey = masterKey;
  return {std::move(part)};
}

namespace {

std::string
encodeHex(const std::vector<std::uint8_t>& bytes)
{
  static const char* digits = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const auto byte : bytes) {
    out.push_back(digits[byte >> 4]);
    out.push_back(digits[byte & 0x0F]);
  }
  return out;
}

NativeJson
handleMetadataJson(const NativeStoredModelHandle& handle)
{
  NativeJson metadata{
    {"producer", handle.producer.toUri(ndn::name::UriFormat::CANONICAL)},
    {"repository", handle.repository.toUri(ndn::name::UriFormat::CANONICAL)},
    {"rootName", handle.rootName.toUri(ndn::name::UriFormat::CANONICAL)},
    {"rootWireDigest", handle.rootWireDigest}};
  if (!handle.parts.empty()) {
    NativeJson parts = NativeJson::array();
    for (const auto& part : handle.parts) {
      parts.push_back(NativeJson{
        {"partId", part.partId},
        {"producer", part.publication.producer.toUri(ndn::name::UriFormat::CANONICAL)},
        {"repository", part.publication.repository.toUri(ndn::name::UriFormat::CANONICAL)},
        {"rootName", part.publication.rootName.toUri(ndn::name::UriFormat::CANONICAL)},
        {"rootWireDigest", part.publication.rootWireDigest},
        {"masterKey", encodeHex(part.masterKey)}});
    }
    metadata["parts"] = std::move(parts);
  }
  return metadata;
}

void
decodeHandleMetadata(const NativeJson& metadata, NativeStoredModelHandle& handle)
{
  require(metadata.is_object() && (metadata.size() == 4 || metadata.size() == 5));
  handle.producer = ndn::Name(metadata.at("producer").get<std::string>());
  handle.repository = ndn::Name(metadata.at("repository").get<std::string>());
  handle.rootName = ndn::Name(metadata.at("rootName").get<std::string>());
  handle.rootWireDigest = metadata.at("rootWireDigest").get<std::string>();
  if (metadata.size() == 5) {
    const auto& parts = metadata.at("parts");
    require(parts.is_array() && !parts.empty() && parts.size() <= 4096);
    for (const auto& item : parts) {
      require(item.is_object() && item.size() == 6);
      NativeStoredModelPartReference part;
      part.partId = item.at("partId").get<std::string>();
      part.publication.producer = ndn::Name(item.at("producer").get<std::string>());
      part.publication.repository = ndn::Name(item.at("repository").get<std::string>());
      part.publication.rootName = ndn::Name(item.at("rootName").get<std::string>());
      part.publication.rootWireDigest = item.at("rootWireDigest").get<std::string>();
      const auto key = item.at("masterKey").get<std::string>();
      require(key.size() == 64);
      part.masterKey.resize(32);
      for (std::size_t index = 0; index < 32; ++index) {
        const auto nibble = [](char c) -> unsigned {
          if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0');
          require(c >= 'a' && c <= 'f');
          return static_cast<unsigned>(c - 'a' + 10);
        };
        part.masterKey.at(index) = static_cast<std::uint8_t>(
          (nibble(key[index * 2]) << 4) | nibble(key[index * 2 + 1]));
      }
      handle.parts.push_back(std::move(part));
    }
  }
}

} // namespace

NativeStoredModelHandle
NativeStoredModelHandle::objectHandle(const ndn::Name& objectName) const
{
  validate();
  if (parts.empty())
    return *this;
  for (const auto& part : parts) {
    const auto prefix = part.publication.rootName.getPrefix(-1);
    if (prefix.isPrefixOf(objectName)) {
      NativeStoredModelHandle handle;
      static_cast<NativeStoredModelReference&>(handle) = part.publication;
      handle.masterKey = part.masterKey;
      handle.validate();
      return handle;
    }
  }
  require(false);
  return *this;
}

void
nativeExportStoredModelHandle(const NativeStoredModelHandle& handle,
                              const std::filesystem::path& destination)
{
  FileDescriptor lock{-1};
  lockHandleOutput(destination, lock);
  handle.validate();
  require(handle.parts.empty());
  // Only nonsecret metadata passes through JSON. Key bytes are written directly.
  const auto metadata = nativeCanonicalJson(handleMetadataJson(handle));
  const auto prefix = std::string(HANDLE_MAGIC) + metadata + '\n';
  require(prefix.size() + handle.masterKey.size() <= 32768);
  detail::writePrivateCheckpointFile(destination, {}, [&] (int fd) {
    writeAll(fd, reinterpret_cast<const std::uint8_t*>(prefix.data()), prefix.size());
    writeAll(fd, handle.masterKey.data(), handle.masterKey.size());
  });
}

namespace {

std::string
encodeBytes(const std::vector<std::uint8_t>& bytes)
{
  static const char* digits = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const auto byte : bytes) {
    out.push_back(digits[byte >> 4]);
    out.push_back(digits[byte & 0x0F]);
  }
  return out;
}

std::vector<std::uint8_t>
decodeBytes(const std::string& text)
{
  require(text.size() % 2 == 0);
  auto value = [] (char c) -> unsigned {
    if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<unsigned>(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return static_cast<unsigned>(c - 'A' + 10);
    require(false);
    return 0;
  };
  std::vector<std::uint8_t> out;
  out.reserve(text.size() / 2);
  for (std::size_t index = 0; index < text.size(); index += 2)
    out.push_back(static_cast<std::uint8_t>((value(text[index]) << 4) | value(text[index + 1])));
  return out;
}

/** Canonical metadata, a newline, then the raw 32-byte meta key. A multi-part
 *  handle additionally carries each part reference and its hex-encoded key. */
std::vector<std::uint8_t>
sealableHandleBody(const NativeStoredModelHandle& handle)
{
  const auto metadata = nativeCanonicalJson(handleMetadataJson(handle));
  std::vector<std::uint8_t> body(metadata.begin(), metadata.end());
  body.push_back('\n');
  body.insert(body.end(), handle.masterKey.begin(), handle.masterKey.end());
  return body;
}

NativeStoredModelHandle
decodeHandleBody(const std::vector<std::uint8_t>& body)
{
  const auto newline = std::find(body.begin(), body.end(), '\n');
  require(newline != body.end() && static_cast<std::size_t>(body.end() - newline - 1) == 32);
  NativeStoredModelHandle handle;
  try {
    const auto metadata = nativeParseJson(std::string(body.begin(), newline));
    decodeHandleMetadata(metadata, handle);
    handle.masterKey.assign(newline + 1, body.end());
    handle.validate();
  }
  catch (const std::exception& error) {
    // Keep the parser's own diagnosis; the generic rejection hides which field was wrong.
    throw std::runtime_error(std::string("DI_STORED_MODEL_HANDLE_BODY: ") + error.what());
  }
  return handle;
}

std::string
sealedHandleHeader(const NativeFileProtectionKey& protection, const Bytes& nonce)
{
  require(!protection.keyId.empty() && protection.keyId.size() <= 64 &&
          protection.keyId.find_first_of("\r\n\t ") == std::string::npos);
  require(protection.key.size() == 32);
  return std::string(SEALED_HANDLE_MAGIC) + nativeCanonicalJson(NativeJson{
    {"algorithm", "AES-256-GCM"},
    {"keyId", protection.keyId},
    {"nonce", encodeBytes(nonce)},
    {"version", 1}});
}

void
writeSealedStoredModelHandle(const NativeStoredModelHandle& handle,
                             const std::filesystem::path& destination,
                             const NativeFileProtectionKey& protection)
{
  handle.validate();
  Bytes nonce(12);
  const auto first = ndn::random::generateSecureWord64();
  const auto second = ndn::random::generateSecureWord64();
  std::memcpy(nonce.data(), &first, 8);
  std::memcpy(nonce.data() + 8, &second, 4);
  const auto aad = sealedHandleHeader(protection, nonce);
  auto body = sealableHandleBody(handle);
  Cleanse guard{body};
  const auto sealed = detail::cryptSymmetric(true, protection.key, nonce, body, aad);
  const auto prefix = aad + '\n';
  require(prefix.size() + sealed.size() <= 65536);
  detail::writePrivateCheckpointFile(destination, {}, [&] (int fd) {
    writeAll(fd, reinterpret_cast<const std::uint8_t*>(prefix.data()), prefix.size());
    writeAll(fd, sealed.data(), sealed.size());
  });
}

} // namespace

void
nativePreflightSealedStoredModelHandle(const NativeStoredModelHandle& handle,
                                     const NativeFileProtectionKey& protection)
{
  handle.validate();
  const auto header = sealedHandleHeader(protection, Bytes(12));
  auto body = sealableHandleBody(handle);
  Cleanse guard{body};
  constexpr std::size_t gcmTagBytes = 16;
  require(header.size() + 1 + body.size() + gcmTagBytes <= 65536);
}

void
nativeExportSealedStoredModelHandle(const NativeStoredModelHandle& handle,
                                    const std::filesystem::path& destination,
                                    const NativeFileProtectionKey& protection)
{
  FileDescriptor lock{-1};
  lockHandleOutput(destination, lock);
  writeSealedStoredModelHandle(handle, destination, protection);
}

namespace {

NativeStoredModelHandle
decodeSealedHandle(const Bytes& bytes, const NativeFileKeyResolver& resolve);

} // namespace

NativeStoredModelHandle
nativeOpenStoredModelHandle(const std::filesystem::path& source,
                            const NativeFileKeyResolver& resolve)
{
  Bytes bytes;
  try {
    bytes = readPrivateFile(source, 65536);
  }
  catch (const std::exception& error) {
    // The private-file rules (owner, mode, single link, size) are the first thing that can fail,
    // and a bare "invalid capability" hides which rule it was.
    throw std::runtime_error(std::string("DI_STORED_MODEL_HANDLE_UNREADABLE: ") +
                             error.what());
  }
  Cleanse guard{bytes};
  const std::string_view sealedMagic(SEALED_HANDLE_MAGIC);
  const bool isSealed = bytes.size() >= sealedMagic.size() &&
    std::equal(sealedMagic.begin(), sealedMagic.end(), bytes.begin());
  if (!isSealed) {
    const std::string_view legacyMagic(HANDLE_MAGIC);
    if (bytes.size() >= legacyMagic.size() &&
        std::equal(legacyMagic.begin(), legacyMagic.end(), bytes.begin())) {
      throw std::runtime_error("DI_STORED_MODEL_LEGACY_IMPORT_REQUIRED");
    }
    throw std::runtime_error("DI_STORED_MODEL_HANDLE_UNRECOGNIZED");
  }
  if (!resolve)
    throw std::runtime_error("DI_STORED_MODEL_SEALED_WITHOUT_RESOLVER");
  try {
    return decodeSealedHandle(bytes, resolve);
  }
  catch (const std::exception& error) {
    // The envelope names its key; a resolver that does not know it fails here and says why.
    throw std::runtime_error(std::string("DI_STORED_MODEL_SEALED_OPEN_FAILED: ") + error.what());
  }
}

std::optional<NativeFileProtectionKey>
nativeFileProtectionKeyFromEnvironment()
{
  const auto path = ndn_service_framework::fileKeyRingPath();
  if (!path)
    return std::nullopt;
  const auto entries = ndn_service_framework::readKeyRingFile(*path);
  if (entries.empty())
    return std::nullopt;
  // The first line is the write key for new material; older lines stay resolvable by ID.
  NativeFileProtectionKey protection;
  protection.keyId = entries.front().keyId;
  protection.key = entries.front().key;
  return protection;
}

NativeFileKeyResolver
nativeFileKeyResolverFromKeyRing()
{
  return [] (const std::string& keyId) -> std::optional<std::vector<std::uint8_t>> {
    const auto path = ndn_service_framework::fileKeyRingPath();
    if (!path)
      return std::nullopt;
    for (auto& entry : ndn_service_framework::readKeyRingFile(*path))
      if (entry.keyId == keyId)
        return entry.key;
    return std::nullopt;
  };
}

namespace {

NativeStoredModelHandle
decodeSealedHandle(const Bytes& bytes, const NativeFileKeyResolver& resolve)
{
  require(static_cast<bool>(resolve));
  const std::string magic(SEALED_HANDLE_MAGIC);
  // A v1 file stays a deliberate import; never read it as if it were sealed.
  require(bytes.size() > magic.size() &&
          std::equal(magic.begin(), magic.end(), bytes.begin()));
  const auto end = std::find(bytes.begin() + magic.size(), bytes.end(), '\n');
  require(end != bytes.end());
  const auto headerText = std::string(bytes.begin() + magic.size(), end);
  const auto header = nativeParseJson(headerText);
  require(header.is_object() && header.size() == 4);
  require(header.at("version").get<std::uint64_t>() == 1);
  require(header.at("algorithm").get<std::string>() == "AES-256-GCM");
  const auto keyId = header.at("keyId").get<std::string>();
  const auto nonce = decodeBytes(header.at("nonce").get<std::string>());
  require(nonce.size() == 12);
  auto key = resolve(keyId);
  require(key && key->size() == 32);
  Cleanse keyGuard{*key};
  const std::vector<std::uint8_t> sealed(end + 1, bytes.end());
  const auto aad = std::string(SEALED_HANDLE_MAGIC) + headerText;
  std::vector<std::uint8_t> body;
  Cleanse bodyGuard{body};
  try {
    body = detail::cryptSymmetric(false, *key, nonce, sealed, aad);
  }
  catch (const std::exception& error) {
    throw std::runtime_error(std::string("DI_STORED_MODEL_HANDLE_OPEN: ") + error.what());
  }
  return decodeHandleBody(body);
}

} // namespace

NativeStoredModelHandle
nativeLoadSealedStoredModelHandle(const std::filesystem::path& source,
                                  const NativeFileKeyResolver& resolve)
{
  auto bytes = readPrivateFile(source, 65536);
  Cleanse guard{bytes};
  return decodeSealedHandle(bytes, resolve);
}

NativeStoredModelHandle
nativeLoadStoredModelHandle(const std::filesystem::path& source)
{
  auto bytes = readPrivateFile(source, 32768);
  Cleanse guard{bytes};
  const std::string magic(HANDLE_MAGIC);
  if (bytes.size() <= magic.size() ||
      !std::equal(magic.begin(), magic.end(), bytes.begin()))
    throw std::runtime_error("DI_STORED_MODEL_HANDLE_LEGACY_MAGIC: " + source.string());
  const auto end = std::find(bytes.begin() + magic.size(), bytes.end(), '\n');
  require(end != bytes.end() && static_cast<std::size_t>(bytes.end() - end - 1) == 32);
  NativeStoredModelHandle handle;
  try {
    const auto metadata = nativeParseJson(std::string(bytes.begin() + magic.size(), end));
    decodeHandleMetadata(metadata, handle);
    handle.masterKey.assign(end + 1, bytes.end());
    handle.validate();
  }
  catch (...) {
    // Parser diagnostics must never echo a private capability file.
    require(false);
  }
  return handle;
}

void
nativeImportLegacyStoredModelHandle(const std::filesystem::path& source,
  const std::filesystem::path& destination, const ndn::Name& expectedRoot,
  const std::string& expectedWireDigest, const NativeFileProtectionKey& protection)
{
  auto handle = nativeLoadStoredModelHandle(source);
  Cleanse guard{handle.masterKey};
  if (handle.rootName != expectedRoot || handle.rootWireDigest != expectedWireDigest) {
    throw std::runtime_error("DI_STORED_MODEL_LEGACY_PUBLICATION_MISMATCH");
  }
  nativeExportSealedStoredModelHandle(handle, destination, protection);
}

NativeStoredModelRoot
nativeAdmitStoredModelRoot(const NativeStoredModelReference& handle, const ndn::Data& root)
{
  handle.validate();
  const auto& wire = root.wireEncode();
  require(wire.size() <= 8800 && root.getName() == handle.rootName &&
          digest(wire.data(), wire.size()) == handle.rootWireDigest &&
          root.getContentType() == ndn::tlv::ContentType_Blob && !root.getFinalBlock() &&
          root.getSignatureType() == ndn::tlv::DigestSha256 &&
          ndn::security::verifySignature(root, std::optional<ndn::security::Certificate>{}));
  NativeStoredModelRoot result;
  try {
    const auto value = nativeParseJson(std::string(
      reinterpret_cast<const char*>(root.getContent().value()), root.getContent().value_size()));
    require(value.is_object() && value.size() == 7 &&
            value.at("schema") == "ndnsf-di-stored-model-root-v1");
    result.modelDigest = value.at("modelDigest").get<std::string>();
    result.indexName = ndn::Name(value.at("indexName").get<std::string>());
    result.indexDigest = value.at("indexDigest").get<std::string>();
    for (const auto* field : {"indexBytes", "segmentBytes", "segmentCount"})
      require(value.at(field).is_number_unsigned());
    result.indexBytes = value.at("indexBytes").get<std::uint64_t>();
    const auto segmentBytes = value.at("segmentBytes").get<std::uint64_t>();
    const auto segmentCount = value.at("segmentCount").get<std::uint64_t>();
    requireObjectName(handle.producer, result.indexName);
    require(isDigest(result.modelDigest) && isDigest(result.indexDigest) &&
            result.indexName != handle.rootName && result.indexBytes > 0 &&
            result.indexBytes <= MAX_INDEX_BYTES && segmentBytes >= 512 &&
            segmentBytes <= 6144 && segmentCount ==
              (result.indexBytes + segmentBytes - 1) / segmentBytes);
    result.segmentBytes = static_cast<std::uint32_t>(segmentBytes);
    result.segmentCount = static_cast<std::uint32_t>(segmentCount);
  }
  catch (...) {
    require(false);
  }
  return result;
}

Bytes
nativeStoredModelObjectKey(const Bytes& masterKey, const ndn::Name& producer,
                           const ndn::Name& objectName)
{
  require(masterKey.size() == 32);
  return detail::deriveSymmetricKey(masterKey, objectContext(producer, objectName));
}

Bytes
nativeSealStoredModelObject(const Bytes& masterKey, const ndn::Name& producer,
                            const ndn::Name& objectName, const Bytes& plaintext,
                            NativeStoredModelObject& reference)
{
  require(plaintext.size() <= MAX_OBJECT_BYTES);
  auto key = nativeStoredModelObjectKey(masterKey, producer, objectName);
  Cleanse keyGuard{key};
  Bytes nonce(12);
  require(RAND_bytes(nonce.data(), nonce.size()) == 1);
  auto ciphertext = detail::cryptSymmetric(true, key, nonce, plaintext,
                                           objectContext(producer, objectName));
  ciphertext.insert(ciphertext.begin(), nonce.begin(), nonce.end());
  NativeStoredModelObject result;
  result.name = objectName;
  result.plaintextBytes = plaintext.size();
  result.ciphertextBytes = ciphertext.size();
  result.plaintextDigest = digest(plaintext.data(), plaintext.size());
  result.ciphertextDigest = digest(ciphertext.data(), ciphertext.size());
  reference = std::move(result);
  return ciphertext;
}

Bytes
nativeOpenStoredModelObject(const NativeStoredModelHandle& handle,
                            const NativeStoredModelObject& reference, const Bytes& wire)
{
  handle.validate();
  auto key = nativeStoredModelObjectKey(handle.masterKey, handle.producer, reference.name);
  Cleanse keyGuard{key};
  return nativeOpenStoredModelObjectWithKey(handle, reference, key, wire);
}

Bytes
nativeOpenStoredModelObjectWithKey(const NativeStoredModelReference& publication,
                                  const NativeStoredModelObject& reference,
                                  const Bytes& objectKey, const Bytes& wire)
{
  publication.validate();
  requireObjectName(publication.producer, reference.name);
  require(reference.plaintextBytes <= MAX_OBJECT_BYTES &&
          reference.ciphertextBytes == reference.plaintextBytes + 28 &&
          wire.size() == reference.ciphertextBytes &&
          isDigest(reference.plaintextDigest) && isDigest(reference.ciphertextDigest) &&
          digest(wire.data(), wire.size()) == reference.ciphertextDigest);
  auto plaintext = detail::cryptSymmetric(false, objectKey, Bytes(wire.begin(), wire.begin() + 12),
    Bytes(wire.begin() + 12, wire.end()), objectContext(publication.producer, reference.name));
  if (plaintext.size() != reference.plaintextBytes ||
      digest(plaintext.data(), plaintext.size()) != reference.plaintextDigest) {
    OPENSSL_cleanse(plaintext.data(), plaintext.size());
    require(false);
  }
  return plaintext;
}

namespace {

constexpr std::size_t MAX_GROUP_PACKETS = 1024;
constexpr std::size_t MAX_GROUP_NAMES = 128U << 10;
constexpr std::size_t MAX_GROUP_WIRE = 8U << 20;
constexpr std::uint64_t MAX_PUBLICATION_BYTES = NATIVE_STORED_MODEL_MAX_PUBLICATION_BYTES;

bool
validObjectId(const std::string& id)
{
  return !id.empty() && id.size() <= 128 && id != "." && id != ".." &&
    std::all_of(id.begin(), id.end(), [] (unsigned char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
             (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    });
}

std::uint32_t
segmentPayload(const ndn::Name& name)
{
  // Reserve room for segment/final-block components, TLV lengths and DigestSha256.
  require(name.wireEncode().size() + 128 + 512 <= ndn::MAX_NDN_PACKET_SIZE);
  return static_cast<std::uint32_t>(std::min<std::size_t>(6144,
    ndn::MAX_NDN_PACKET_SIZE - name.wireEncode().size() - 128));
}

void
requirePublicationPrefix(const ndn::Name& producer, const ndn::Name& prefix)
{
  requireObjectName(producer, prefix);
  require(prefix.toUri(ndn::name::UriFormat::CANONICAL).size() <=
          (ndn::MAX_NDN_PACKET_SIZE - 1024) / 2);
}

ndn::Data
decodeOriginal(const Bytes& wire)
{
  require(!wire.empty() && wire.size() <= ndn::MAX_NDN_PACKET_SIZE);
  const ndn::Block block{ndn::span<const std::uint8_t>(wire.data(), wire.size())};
  require(block.size() == wire.size());
  return ndn::Data(block);
}

constexpr std::string_view PRODUCER_PROOF_CONTENT =
  NATIVE_STORED_MODEL_PRODUCER_PROOF_CONTENT;

ndn::Data
decodeProducerProof(const NativeStoredModelReference& reference, const Bytes& wire)
{
  const auto proof = decodeOriginal(wire);
  require(proof.getName() == nativeStoredModelProducerProofName(reference) &&
          nativeIsStoredModelProducerProof(reference.producer, reference.repository, proof) &&
          proof.getSignatureType() != ndn::tlv::DigestSha256 &&
          proof.getKeyLocator().has_value());
  return proof;
}

void
requireProducerProof(const NativeStoredModelReference& reference,
                     const NativeStoredModelPacketIo& io)
{
  if (io.fetchProducerProof) {
    const auto name = nativeStoredModelProducerProofName(reference);
    const auto wire = io.fetchProducerProof(name, reference.producer);
    io.requireCurrent();
    if (wire.empty())
      throw std::runtime_error("DI_STORED_MODEL_PRODUCER_PROOF_MISSING");
    (void)decodeProducerProof(reference, wire);
  }
}

NativeJson
indexedObjectJson(const NativeStoredModelIndexedObject& entry)
{
  const auto& object = entry.object;
  return NativeJson{
    {"name", object.name.toUri(ndn::name::UriFormat::CANONICAL)},
    {"plaintextDigest", object.plaintextDigest}, {"ciphertextDigest", object.ciphertextDigest},
    {"plaintextBytes", object.plaintextBytes}, {"ciphertextBytes", object.ciphertextBytes},
    {"segmentBytes", entry.segmentBytes}};
}

NativeStoredModelIndexedObject
decodeIndexedObject(const NativeJson& entry)
{
  require(entry.is_object() && entry.size() == 6);
  for (const auto* field : {"plaintextBytes", "ciphertextBytes", "segmentBytes"})
    require(entry.at(field).is_number_unsigned());
  require(entry.at("segmentBytes").get<std::uint64_t>() <= 6144);
  NativeStoredModelIndexedObject object;
  object.object.name = ndn::Name(entry.at("name").get<std::string>());
  object.object.plaintextDigest = entry.at("plaintextDigest").get<std::string>();
  object.object.ciphertextDigest = entry.at("ciphertextDigest").get<std::string>();
  object.object.plaintextBytes = entry.at("plaintextBytes").get<std::uint64_t>();
  object.object.ciphertextBytes = entry.at("ciphertextBytes").get<std::uint64_t>();
  object.segmentBytes = entry.at("segmentBytes").get<std::uint32_t>();
  require(isDigest(object.object.plaintextDigest) && isDigest(object.object.ciphertextDigest) &&
    object.object.plaintextBytes <= MAX_OBJECT_BYTES &&
    object.object.ciphertextBytes == object.object.plaintextBytes + 28 &&
    object.segmentBytes >= 512 && object.segmentBytes <= segmentPayload(object.object.name));
  return object;
}

// Missing tags are the original grouping, including an ambiguously committed tail.
unsigned
uploadGroupingVersion(const NativeJson& value, const char* field = "uploadGroupingVersion")
{
  const auto found = value.find(field);
  if (found == value.end()) return 1;
  require(found->is_number_integer() && (*found == 1 || *found == 2));
  return found->get<unsigned>();
}

/** One private preparation owner; no worker, public key registry or model-sized history. */
class PreparationJournal
{
public:
  PreparationJournal(const std::filesystem::path& path, NativeJson context,
                     const NativeStoredModelPacketIo& io, bool importLegacy,
                     const NativeStoredModelHandleOutput* output)
    : m_path(path)
    , m_stage(path.string() + ".object")
    , m_io(io)
    , m_output(output)
    , m_requireProtection(output || ndn_service_framework::fileKeyRingPath().has_value())
  {
    require(m_io.requireCommitted && !path.empty() && !path.filename().empty() &&
            path.filename() != "." && path.filename() != "..");
    require(!importLegacy || (m_requireProtection &&
            !context.at("publicationPrefix").get<std::string>().empty()));
    m_io.requireCurrent();
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".") :
                                                    path.parent_path();
    m_parent.value = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    struct stat status{};
    require(m_parent.value >= 0 && ::fstat(m_parent.value, &status) == 0 &&
            status.st_uid == ::geteuid() && (status.st_mode & 0022) == 0);
    m_lock.value = ::open((path.string() + ".lock").c_str(),
      O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    require(m_lock.value >= 0 && ::fstat(m_lock.value, &status) == 0 &&
      S_ISREG(status.st_mode) && status.st_uid == ::geteuid() && status.st_nlink == 1 &&
      (status.st_mode & 07777) == 0600 && ::flock(m_lock.value, LOCK_EX | LOCK_NB) == 0);
    std::optional<NativeStoredModelHandle> existingHandle;
    if (m_output != nullptr && !m_output->path.empty()) {
      const auto& destination = m_output->path;
      require(!destination.filename().empty() &&
              destination.filename() != "." && destination.filename() != "..");
      const auto slot = canonicalSlot(destination);
      const auto lockPath = std::filesystem::path(slot.string() + ".lock");
      for (const auto& reserved : {m_path, m_stage, std::filesystem::path(m_path.string() + ".lock")})
        require(slot != canonicalSlot(reserved) && lockPath != canonicalSlot(reserved));
      lockHandleOutput(destination, m_outputLock);
      if (::lstat(destination.c_str(), &status) == 0)
        existingHandle = nativeOpenStoredModelHandle(destination, nativeFileKeyResolverFromKeyRing());
      else
        require(errno == ENOENT);
    }
    m_handle.producer = ndn::Name(context.at("producer").get<std::string>());
    m_handle.repository = ndn::Name(context.at("repository").get<std::string>());
    const bool resolvePrefix = context.at("publicationPrefix").get<std::string>().empty();
    const auto bindPrefix = [&](const std::string& text) {
      m_prefix = ndn::Name(text);
      requirePublicationPrefix(m_handle.producer, m_prefix);
      context["publicationPrefix"] = m_prefix.toUri(ndn::name::UriFormat::CANONICAL);
      m_handle.rootName = ndn::Name(m_prefix).append("root");
    };
    if (!resolvePrefix) bindPrefix(context.at("publicationPrefix").get<std::string>());
    bool rewrap = false;
    if (::lstat(path.c_str(), &status) == 0) {
      auto bytes = readPrivateFile(path, MAX_JOURNAL_BYTES, m_io.requireCurrent);
      Cleanse guard{bytes};
      const bool plaintext = startsWith(bytes, MAGIC);
      if (m_requireProtection && plaintext && !importLegacy) {
        throw std::runtime_error("DI_STORED_MODEL_LEGACY_JOURNAL_IMPORT_REQUIRED");
      }
      try {
        const bool authenticated = startsWith(bytes, SEALED_MAGIC_V4);
        const bool legacySealed = startsWith(bytes, SEALED_MAGIC) || startsWith(bytes, SEALED_MAGIC_V3);
        std::string sealedKeyId;
        const auto text = authenticated ? readSealed(bytes, sealedKeyId) : readLegacy(bytes);
        m_requireProtection = m_requireProtection || authenticated || legacySealed;
        m_metadata = nativeParseJson(text);
        if (resolvePrefix)
          bindPrefix(m_metadata.at("context").at("publicationPrefix").get<std::string>());
        auto savedContext = m_metadata.at("context");
        if (!savedContext.contains("semanticPublication") &&
            context.contains("semanticPublication")) {
          // A package prepared before the semantic row has no coordinates on record. Its prefix is already
          // allocated and its objects are named by the legacy contract, so the requested facts cannot change it;
          // the stored record is reused as it stands instead of failing the resume.
          context.erase("semanticPublication");
        }
        if (savedContext.contains("semanticPublication") &&
            context.contains("semanticPublication")) {
          // Resume: the facts must be the same package; the id stored with it is the one to reuse.
          auto savedFacts = savedContext.at("semanticPublication");
          const auto packageId = savedFacts.contains("packagePublicationId")
            ? savedFacts.at("packagePublicationId").get<std::string>() : std::string{};
          savedFacts.erase("packagePublicationId");
          require(savedFacts == context.at("semanticPublication"));
          if (!packageId.empty())
            context["semanticPublication"]["packagePublicationId"] = packageId;
        }
        (void)uploadGroupingVersion(savedContext, "tailUploadGroupingVersion");
        savedContext.erase("tailUploadGroupingVersion");
        require(nativeCanonicalJson(m_metadata) == text && m_metadata.is_object() &&
          m_metadata.size() == 7U + m_metadata.contains("producerProofWire") &&
          m_metadata.at("schema") == "ndnsf-di-model-preparation-v1" &&
          savedContext == context);
        validate();
        if (authenticated || legacySealed) {
          auto writeKey = journalWriteKey();
          require(writeKey.has_value());
          Cleanse guard{writeKey->key};
          rewrap = !authenticated || writeKey->keyId != sealedKeyId;
        }
        else if (importLegacy) {
          rewrap = true;
        }
      }
      catch (...) {
        // Neither parser text nor private key bytes may escape through diagnostics.
        require(false);
      }
    }
    else {
      if (existingHandle)
        throw std::runtime_error("DI_STORED_MODEL_HANDLE_WITHOUT_JOURNAL");
      if (importLegacy)
        throw std::runtime_error("DI_STORED_MODEL_LEGACY_JOURNAL_MISSING");
      require(errno == ENOENT && ::lstat(m_stage.c_str(), &status) != 0 && errno == ENOENT);
      if (resolvePrefix) {
        if (context.contains("semanticPublication")) {
          // N4 package root: the package id is a publication commitment over the verified facts, the content
          // identity and a fresh seed, so one seed and one prefix are allocated together and persisted below.
          const auto& facts = context.at("semanticPublication");
          std::vector<std::uint8_t> seed(32);
          require(RAND_bytes(seed.data(), static_cast<int>(seed.size())) == 1);
          const auto hex = [](const std::vector<std::uint8_t>& bytes) {
            static constexpr char digits[] = "0123456789abcdef";
            std::string text;
            for (const auto byte : bytes) {
              text += digits[byte >> 4];
              text += digits[byte & 15];
            }
            return text;
          };
          const auto seedHex = hex(seed);
          const auto commitment = nativeCanonicalJson(NativeJson{
            {"schema", "ndnsf-di-stored-model-package-v1"},
            {"modelFamily", facts.at("modelFamily").get<std::string>()},
            {"modelSize", facts.at("modelSize").get<std::string>()},
            {"quantization", facts.at("quantization").get<std::string>()},
            {"revisionLabel", facts.at("revisionLabel").get<std::string>()},
            {"modelDigest", context.at("modelDigest").get<std::string>()},
            {"catalogId", context.at("catalogId").get<std::string>()},
            {"manifestId", context.at("manifestId").get<std::string>()},
            {"seed", seedHex}});
          const auto packageId = digest(
            reinterpret_cast<const std::uint8_t*>(commitment.data()), commitment.size()).substr(7);
          const auto prefix = nativeStoredModelPackagePrefix(m_handle.producer,
            {facts.at("modelFamily").get<std::string>(), facts.at("modelSize").get<std::string>(),
             facts.at("quantization").get<std::string>(), "revision",
             facts.at("revisionLabel").get<std::string>()}, packageId);
          context["semanticPublication"]["packagePublicationId"] = packageId;
          bindPrefix(prefix.toUri(ndn::name::UriFormat::CANONICAL));
        }
        else {
          std::uint64_t version = 0;
          require(RAND_bytes(reinterpret_cast<unsigned char*>(&version), sizeof(version)) == 1);
          const auto prefix = ndn::Name(m_handle.producer).append("NDNSF").append("DI")
            .append("STORED-MODEL").appendVersion(version);
          bindPrefix(prefix.toUri(ndn::name::UriFormat::CANONICAL));
        }
      }
      m_handle.masterKey.resize(32);
      require(RAND_bytes(m_handle.masterKey.data(), m_handle.masterKey.size()) == 1);
      context["tailUploadGroupingVersion"] = 2;
      m_metadata = NativeJson{{"schema", "ndnsf-di-model-preparation-v1"}, {"context", context},
        {"objects", NativeJson::object()}, {"current", nullptr}, {"rootDigest", ""},
        {"tail", NativeJson::array()}, {"ready", false}};
      save();
    }
    if (existingHandle &&
        (!ready() || existingHandle->producer != m_handle.producer ||
         existingHandle->repository != m_handle.repository ||
         existingHandle->rootName != m_handle.rootName ||
         existingHandle->rootWireDigest != m_handle.rootWireDigest ||
         CRYPTO_memcmp(existingHandle->masterKey.data(), m_handle.masterKey.data(), 32) != 0)) {
      throw std::runtime_error("DI_STORED_MODEL_HANDLE_JOURNAL_MISMATCH");
    }
    for (const auto& object : m_metadata.at("objects").items())
      confirm(object.value().at("groups"));
    if (ready()) confirm(m_metadata.at("tail"));
    if (rewrap) save();
    if (m_metadata.at("current").is_null()) removeCompletedStage();
    m_io.requireCurrent();
  }

  PreparationJournal(const PreparationJournal&) = delete;
  PreparationJournal& operator=(const PreparationJournal&) = delete;

  const NativeStoredModelHandle& handle() const noexcept { return m_handle; }
  const ndn::Name& prefix() const noexcept { return m_prefix; }
  bool ready() const { return m_metadata.at("ready").get<bool>(); }
  bool hasCurrent() const { return !m_metadata.at("current").is_null(); }
  void
  exportHandle(NativeStoredModelHandle& handle) const
  {
    if (m_output != nullptr && !m_output->path.empty()) {
      m_io.requireCurrent();
      require(ready());
      if (m_output->loadParts) handle.parts = m_output->loadParts(handle);
      m_io.requireCurrent();
      writeSealedStoredModelHandle(handle, m_output->path, m_output->protection);
    }
  }
  std::size_t objectCount() const { return m_metadata.at("objects").size(); }
  unsigned currentGroupingVersion() const
  { return uploadGroupingVersion(m_metadata.at("current")); }
  unsigned tailGroupingVersion() const
  { return uploadGroupingVersion(m_metadata.at("context"), "tailUploadGroupingVersion"); }

  std::optional<NativeStoredModelIndexedObject>
  completed(const std::string& id) const
  {
    const auto found = m_metadata.at("objects").find(id);
    if (found == m_metadata.at("objects").end()) return std::nullopt;
    return decodeIndexedObject(found->at("entry"));
  }

  std::optional<NativeStoredModelIndexedObject>
  current(const std::string& id) const
  {
    const auto& value = m_metadata.at("current");
    if (value.is_null()) return std::nullopt;
    require(value.at("id") == id);
    return decodeIndexedObject(value.at("entry"));
  }

  Bytes
  currentCiphertext(const NativeStoredModelIndexedObject& entry) const
  {
    auto bytes = readPrivateFile(m_stage, MAX_OBJECT_BYTES + 28, m_io.requireCurrent);
    require(bytes.size() == entry.object.ciphertextBytes &&
            digest(bytes.data(), bytes.size()) == entry.object.ciphertextDigest);
    return bytes;
  }

  void
  begin(const std::string& id, const NativeStoredModelIndexedObject& entry, const Bytes& cipher)
  {
    require(m_metadata.at("current").is_null());
    detail::writePrivateCheckpointFile(m_stage, {}, [&](int fd) {
      for (std::size_t offset = 0; offset < cipher.size();) {
        m_io.requireCurrent();
        const auto count = std::min<std::size_t>(1U << 20, cipher.size() - offset);
        writeAll(fd, cipher.data() + offset, count);
        offset += count;
      }
    }, [&] { m_io.requireCurrent(); return false; });
    m_metadata["current"] = NativeJson{{"id", id}, {"entry", indexedObjectJson(entry)},
                                     {"uploadGroupingVersion", 2}};
    save();
  }

  void
  complete(const std::string& id, const NativeStoredModelIndexedObject& entry,
           const NativeJson& groups)
  {
    require(m_metadata.at("current").at("id") == id);
    m_metadata["objects"][id] = NativeJson{{"entry", indexedObjectJson(entry)}, {"groups", groups}};
    if (m_metadata.at("current").contains("uploadGroupingVersion"))
      m_metadata["objects"][id]["uploadGroupingVersion"] = currentGroupingVersion();
    m_metadata["current"] = nullptr;
    save();
    removeCompletedStage();
  }

  void
  finish(const std::string& rootDigest, const NativeJson& groups)
  {
    require(m_metadata.at("current").is_null() && isDigest(rootDigest) && !groups.empty());
    const auto previous = m_metadata.at("rootDigest").get<std::string>();
    require(previous.empty() || previous == rootDigest);
    m_handle.rootWireDigest = rootDigest;
    m_handle.validate();
    m_metadata["rootDigest"] = rootDigest;
    m_metadata["tail"] = groups;
    m_metadata["ready"] = true;
    validate();
    save();
  }

  Bytes
  producerProofWire() const
  {
    if (!m_metadata.contains("producerProofWire"))
      return {};
    const auto& text = m_metadata.at("producerProofWire").get_ref<const std::string&>();
    require(!text.empty() && text.size() <= 2 * ndn::MAX_NDN_PACKET_SIZE);
    const auto wire = ndn::fromHex(text);
    return Bytes(wire->begin(), wire->end());
  }

  void
  saveProducerProof(const Bytes& wire)
  {
    require(!m_metadata.contains("producerProofWire"));
    m_metadata["producerProofWire"] = ndn::toHex({wire.data(), wire.size()}, false);
    save();
  }

private:
  static bool
  startsWith(const Bytes& bytes, std::string_view prefix)
  {
    return bytes.size() >= prefix.size() &&
           std::equal(prefix.begin(), prefix.end(), bytes.begin());
  }

  static std::string
  readKeyId(const Bytes& bytes, std::size_t limit, std::size_t& offset)
  {
    const auto endOffset = std::min<std::size_t>(limit, 256);
    require(offset < endOffset && endOffset <= bytes.size());
    const auto start = bytes.begin() + offset;
    const auto end = bytes.begin() + endOffset;
    const auto delimiter = std::find(start, end, '\n');
    require(delimiter != start && delimiter != end);
    offset = static_cast<std::size_t>(delimiter - bytes.begin()) + 1;
    return std::string(start, delimiter);
  }

  std::string
  readSealed(const Bytes& bytes, std::string& keyId)
  {
    auto offset = sizeof(SEALED_MAGIC_V4) - 1;
    keyId = readKeyId(bytes, bytes.size(), offset);
    require(bytes.size() - offset > 12 + 16 + 32);
    auto protection = journalKeyById(keyId);
    require(protection.has_value());
    Cleanse keyGuard{protection->key};
    const Bytes nonce(bytes.begin() + offset, bytes.begin() + offset + 12);
    const Bytes ciphertext(bytes.begin() + offset + nonce.size(), bytes.end());
    const std::string header(bytes.begin(), bytes.begin() + offset);
    auto body = detail::cryptSymmetric(false, protection->key, nonce, ciphertext, header);
    Cleanse bodyGuard{body};
    require(body.size() > 32);
    m_handle.masterKey.assign(body.end() - 32, body.end());
    return std::string(body.begin(), body.end() - 32);
  }

  std::string
  readLegacy(const Bytes& bytes)
  {
    const bool keyed = startsWith(bytes, SEALED_MAGIC_V3);
    const bool sealed = !keyed && startsWith(bytes, SEALED_MAGIC);
    require(keyed || sealed || startsWith(bytes, MAGIC));
    std::size_t offset = keyed ? sizeof(SEALED_MAGIC_V3) - 1 :
      (sealed ? sizeof(SEALED_MAGIC) - 1 : sizeof(MAGIC) - 1);
    const auto keyBytes = keyed || sealed ? SEALED_FIELD_BYTES : std::size_t{32};
    require(bytes.size() > offset + keyBytes + 71);
    const auto bodyEnd = bytes.size() - 71;
    const auto metadataEnd = bodyEnd - keyBytes;
    require(digest(bytes.data(), bodyEnd) == std::string(bytes.begin() + bodyEnd, bytes.end()));
    if (keyed || sealed) {
      std::vector<ndn_service_framework::FileKeyRingEntry> candidates;
      if (keyed) {
        const auto id = readKeyId(bytes, metadataEnd, offset);
        auto key = ndn_service_framework::loadFileKeyRingEntry(id);
        require(key.has_value());
        candidates.push_back(std::move(*key));
      }
      else {
        candidates = ndn_service_framework::loadFileKeyRingEntries();
      }
      const std::string field(bytes.begin() + metadataEnd, bytes.begin() + bodyEnd);
      bool opened = false;
      std::string plaintext;
      for (auto& candidate : candidates) {
        Cleanse keyGuard{candidate.key};
        if (!opened) {
          opened = ndn_service_framework::openField(candidate.key, field,
            "ndnsf-di/model-preparation-journal", plaintext);
        }
      }
      require(opened && plaintext.size() == 32);
      m_handle.masterKey.assign(plaintext.begin(), plaintext.end());
      OPENSSL_cleanse(plaintext.data(), plaintext.size());
    }
    else {
      m_handle.masterKey.assign(bytes.begin() + metadataEnd, bytes.begin() + bodyEnd);
    }
    require(metadataEnd > offset);
    return std::string(bytes.begin() + offset, bytes.begin() + metadataEnd);
  }

  void
  validate()
  {
    require(m_metadata.at("objects").is_object() && m_metadata.at("objects").size() <= 4096 &&
      m_metadata.at("ready").is_boolean() && m_metadata.at("rootDigest").is_string());
    std::uint64_t total = 0;
    std::size_t groupCount = 0;
    std::set<ndn::Name> groupNames;
    const auto checkGroups = [&](const NativeJson& groups, const ndn::Name& prefix,
                                 unsigned version) {
      require(groups.is_array() && !groups.empty());
      for (const auto& group : groups) {
        require(++groupCount <= 65536 && group.is_object() && group.size() == 3 &&
          group.at("bytes").is_number_unsigned() && group.at("bytes").get<std::uint64_t>() > 0 &&
          group.at("bytes").get<std::uint64_t>() <=
            (version == 1 ? MAX_GROUP_WIRE : NATIVE_STORED_MODEL_UPLOAD_WIRE) &&
          isDigest(group.at("digest").get<std::string>()));
        const auto text = group.at("name").get<std::string>();
        const ndn::Name name(text);
        require(text.size() <= 4096 && name.toUri(ndn::name::UriFormat::CANONICAL) == text &&
                prefix.isPrefixOf(name) && groupNames.insert(name).second);
      }
    };
    for (const auto& object : m_metadata.at("objects").items()) {
      require(validObjectId(object.key()) && object.value().is_object() &&
              object.value().size() ==
                (object.value().contains("uploadGroupingVersion") ? 3U : 2U));
      const auto entry = decodeIndexedObject(object.value().at("entry"));
      require(entry.object.name == nativeStoredModelObjectName(m_prefix, object.key()) &&
              entry.object.plaintextBytes <= MAX_PUBLICATION_BYTES - total);
      total += entry.object.plaintextBytes;
      checkGroups(object.value().at("groups"), entry.object.name,
                  uploadGroupingVersion(object.value()));
    }
    const auto& current = m_metadata.at("current");
    require(current.is_null() || (current.is_object() && current.size() ==
            (current.contains("uploadGroupingVersion") ? 3U : 2U)));
    if (!current.is_null()) {
      (void)currentGroupingVersion();
      const auto id = current.at("id").get<std::string>();
      const auto entry = decodeIndexedObject(current.at("entry"));
      require(validObjectId(id) && !m_metadata.at("objects").contains(id) &&
        entry.object.name == nativeStoredModelObjectName(m_prefix, id) &&
        entry.object.plaintextBytes <= MAX_PUBLICATION_BYTES - total);
    }
    const auto rootDigest = m_metadata.at("rootDigest").get<std::string>();
    require(rootDigest.empty() || isDigest(rootDigest));
    require(m_metadata.at("tail").is_array());
    if (!m_metadata.at("tail").empty())
      checkGroups(m_metadata.at("tail"), m_prefix, tailGroupingVersion());
    if (ready()) {
      require(current.is_null() && !m_metadata.at("tail").empty() && isDigest(rootDigest) &&
        m_metadata.at("objects").contains(
          m_metadata.at("context").at("catalogId").get<std::string>()) &&
        m_metadata.at("objects").contains(
          m_metadata.at("context").at("manifestId").get<std::string>()) &&
        m_metadata.at("tail").back().at("name") ==
          m_handle.rootName.toUri(ndn::name::UriFormat::CANONICAL) &&
        m_metadata.at("tail").back().at("digest") == rootDigest);
      m_handle.rootWireDigest = rootDigest;
      m_handle.validate();
    }
  }

  void
  confirm(const NativeJson& groups) const
  {
    for (const auto& group : groups) {
      m_io.requireCurrent();
      m_io.requireCommitted(ndn::Name(group.at("name").get<std::string>()),
        group.at("digest").get<std::string>(), group.at("bytes").get<std::uint64_t>());
    }
  }

  void
  save()
  {
    m_io.requireCurrent();
    auto protection = journalWriteKey();
    // A ring that is configured but cannot be read is not the same as no ring: falling back to the plain layout here
    // would write the master secret in clear exactly when the protection is supposed to be in force.
    if (!protection && (m_requireProtection || ndn_service_framework::fileKeyRingPath())) {
      throw std::runtime_error("DI_STORED_MODEL_REJECTED: the configured file key ring could not be read");
    }
    if (protection) {
      require(protection->keyId.size() <= 64 &&
              protection->keyId.find_first_of("\r\n\t ") == std::string::npos);
      m_requireProtection = true;
    }
    const auto metadata = nativeCanonicalJson(m_metadata);
    Bytes bytes;
    Cleanse guard{bytes};
    if (protection) {
      Cleanse keyGuard{protection->key};
      const auto header = std::string(SEALED_MAGIC_V4) + protection->keyId + '\n';
      require(header.size() + metadata.size() + 32 + 12 + 16 <= MAX_JOURNAL_BYTES);
      Bytes nonce(12);
      require(RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) == 1);
      Bytes plaintext(metadata.begin(), metadata.end());
      Cleanse bodyGuard{plaintext};
      plaintext.insert(plaintext.end(), m_handle.masterKey.begin(), m_handle.masterKey.end());
      const auto ciphertext = detail::cryptSymmetric(true, protection->key, nonce, plaintext,
                                                     header);
      bytes.assign(header.begin(), header.end());
      bytes.insert(bytes.end(), nonce.begin(), nonce.end());
      bytes.insert(bytes.end(), ciphertext.begin(), ciphertext.end());
    }
    else {
      const std::string_view header(MAGIC);
      require(header.size() + metadata.size() + 103 <= MAX_JOURNAL_BYTES);
      bytes.reserve(header.size() + metadata.size() + 103);
      bytes.assign(header.begin(), header.end());
      bytes.insert(bytes.end(), metadata.begin(), metadata.end());
      bytes.insert(bytes.end(), m_handle.masterKey.begin(), m_handle.masterKey.end());
      const auto checksum = digest(bytes.data(), bytes.size());
      bytes.insert(bytes.end(), checksum.begin(), checksum.end());
    }
    detail::writePrivateCheckpointFile(m_path, {}, [&](int fd) {
      writeAll(fd, bytes.data(), bytes.size());
    }, [&] { m_io.requireCurrent(); return false; });
  }

  void
  removeCompletedStage()
  {
    struct stat status{};
    if (::lstat(m_stage.c_str(), &status) != 0) {
      require(errno == ENOENT);
      return;
    }
    // With a valid locked journal and no current entry, this file is either a completed spool
    // or a write interrupted before begin() committed its entry; neither can be published anew.
    require(S_ISREG(status.st_mode) && status.st_uid == ::geteuid() && status.st_nlink == 1 &&
      (status.st_mode & 07777) == 0600 && status.st_size > 0 &&
      static_cast<std::uint64_t>(status.st_size) <= MAX_OBJECT_BYTES + 28);
    m_io.requireCurrent();
    require(::unlink(m_stage.c_str()) == 0 && ::fsync(m_parent.value) == 0);
  }

  struct JournalKey
  {
    std::string id;
    std::vector<std::uint8_t> key;
  };

  /** Runtime binds one write key to both files for the duration of the operation. */
  std::optional<NativeFileProtectionKey>
  journalWriteKey() const
  {
    if (m_output != nullptr)
      return m_output->protection;
    return nativeFileProtectionKeyFromEnvironment();
  }

  /** The key a journal was sealed with, resolved by the id stored beside it. */
  static std::optional<JournalKey>
  journalKeyById(const std::string& id)
  {
    try {
      for (const auto& entry : ndn_service_framework::loadFileKeyRingEntries())
        if (entry.keyId == id)
          return JournalKey{entry.keyId, entry.key};
    }
    catch (const std::exception&) {
    }
    return std::nullopt;
  }

  static constexpr char MAGIC[] = "NDNSF-DI-MODEL-PREPARATION-v1\n";
  static constexpr char SEALED_MAGIC[] = "NDNSF-DI-MODEL-PREPARATION-v2\n";
  // v3 carries the id of the ring entry that sealed it, so a rotated ring stays readable: a journal sealed with
  // an older entry is opened with that entry, not with whichever key happens to be first today.
  static constexpr char SEALED_MAGIC_V3[] = "NDNSF-DI-MODEL-PREPARATION-v3\n";
  static constexpr char SEALED_MAGIC_V4[] = "NDNSF-DI-MODEL-PREPARATION-v4\n";
  // base64 of a 32-byte secret sealed with AES-256-GCM: 12-byte nonce, 32-byte ciphertext, 16-byte tag.
  static constexpr std::size_t SEALED_FIELD_BYTES = 95;
  static constexpr std::uint64_t MAX_JOURNAL_BYTES = 64U << 20;
  std::filesystem::path m_path, m_stage;
  NativeStoredModelPacketIo m_io;
  const NativeStoredModelHandleOutput* m_output;
  bool m_requireProtection;
  FileDescriptor m_parent{-1}, m_lock{-1}, m_outputLock{-1};
  NativeStoredModelHandle m_handle;
  ndn::Name m_prefix;
  NativeJson m_metadata;
};

NativeJson
catalogJson(const NativeStoredModelCatalog& catalog, const ndn::Name& producer)
{
  require(isDigest(catalog.modelDigest()) && validObjectId(catalog.catalogId()) &&
          validObjectId(catalog.manifestId()) && catalog.catalogId() != catalog.manifestId() &&
          !catalog.objects().empty() && catalog.objects().size() <= 4096 &&
          catalog.objects().count(catalog.catalogId()) == 1 &&
          catalog.objects().count(catalog.manifestId()) == 1);
  auto objects = NativeJson::object();
  std::set<ndn::Name> names;
  std::uint64_t totalBytes = 0;
  for (const auto& [id, entry] : catalog.objects()) {
    const auto& object = entry.object;
    requireObjectName(producer, object.name);
    require(validObjectId(id) && names.insert(object.name).second &&
            isDigest(object.plaintextDigest) && isDigest(object.ciphertextDigest) &&
            object.plaintextBytes <= MAX_OBJECT_BYTES &&
            object.ciphertextBytes == object.plaintextBytes + 28 &&
            entry.segmentBytes >= 512 && entry.segmentBytes <= segmentPayload(object.name) &&
            object.plaintextBytes <= MAX_PUBLICATION_BYTES - totalBytes);
    totalBytes += object.plaintextBytes;
    objects[id] = indexedObjectJson(entry);
  }
  return NativeJson{{"schema", "ndnsf-di-stored-model-index-v1"},
    {"modelDigest", catalog.modelDigest()}, {"catalogId", catalog.catalogId()},
    {"manifestId", catalog.manifestId()}, {"objects", std::move(objects)}};
}

std::string
storedRootJson(const std::string& modelDigest, const ndn::Name& indexName,
               const std::string& indexDigest, std::uint64_t indexBytes,
               std::uint32_t segmentBytes)
{
  return nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-stored-model-root-v1"}, {"modelDigest", modelDigest},
    {"indexName", indexName.toUri(ndn::name::UriFormat::CANONICAL)},
    {"indexDigest", indexDigest}, {"indexBytes", indexBytes}, {"segmentBytes", segmentBytes},
    {"segmentCount", (indexBytes + segmentBytes - 1) / segmentBytes}});
}

Bytes
readSegments(const ndn::Name& prefix, std::uint64_t size, std::uint32_t segmentBytes,
             const NativeStoredModelPacketIo& io)
{
  require(io.fetch && io.requireCurrent && size > 0 && size <= MAX_OBJECT_BYTES + 28 &&
          segmentBytes >= 512 && segmentBytes <= segmentPayload(prefix));
  const auto count = (size + segmentBytes - 1) / segmentBytes;
  const auto finalBlock = ndn::name::Component::fromSegment(count - 1);
  Bytes content;
  content.reserve(static_cast<std::size_t>(size));
  for (std::uint64_t first = 0; first < count;) {
    io.requireCurrent();
    std::vector<ndn::Name> names;
    std::size_t nameBytes = 0;
    // Bound request vectors as well as returned wire batches, including long Names.
    while (first + names.size() < count && names.size() < MAX_GROUP_PACKETS &&
           (names.size() + 1) * ndn::MAX_NDN_PACKET_SIZE <= MAX_GROUP_WIRE) {
      auto name = prefix;
      name.appendSegment(first + names.size());
      const auto bytes = name.toUri(ndn::name::UriFormat::CANONICAL).size();
      if (!names.empty() && bytes > MAX_GROUP_NAMES - nameBytes)
        break;
      require(bytes <= MAX_GROUP_NAMES - nameBytes);
      nameBytes += bytes;
      names.push_back(std::move(name));
    }
    const auto packets = io.fetch(names);
    io.requireCurrent();
    require(packets.size() == names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
      io.requireCurrent();
      const auto packet = decodeOriginal(packets[i]);
      const auto expectedBytes = std::min<std::uint64_t>(segmentBytes, size - content.size());
      require(packet.getName() == names[i] && packet.getFinalBlock() &&
              *packet.getFinalBlock() == finalBlock &&
              packet.getContentType() == ndn::tlv::ContentType_Blob &&
              packet.getContent().value_size() == expectedBytes &&
              packet.getSignatureType() == ndn::tlv::DigestSha256 &&
              ndn::security::verifySignature(packet, std::optional<ndn::security::Certificate>{}));
      content.insert(content.end(), packet.getContent().value_begin(),
                     packet.getContent().value_end());
    }
    first += names.size();
  }
  require(content.size() == size);
  return content;
}

void
commitPackets(const std::vector<std::shared_ptr<ndn::Data>>& packets,
               const NativeStoredModelPacketIo& io, NativeStoredModelPublication& publication,
               unsigned version = 2,
               std::function<void(const ndn::Name&, const std::string&, std::uint64_t)>
                 observe = {})
{
  require(version == 1 || version == 2);
  const auto maxPackets = version == 1 ? MAX_GROUP_PACKETS : NATIVE_STORED_MODEL_UPLOAD_PACKETS;
  const auto maxNames = version == 1 ? MAX_GROUP_NAMES : NATIVE_STORED_MODEL_UPLOAD_NAMES;
  const auto maxWire = version == 1 ? MAX_GROUP_WIRE : NATIVE_STORED_MODEL_UPLOAD_WIRE;
  NativeStoredModelPacketIo::PacketWires group;
  std::size_t nameBytes = 0;
  Bytes digestInput;
  // Take the io's Repo-owned bound when it reports one; the DI constant is only the
  // fallback for generic io without a Repo behind it. A scope-owned pipeline keeps the
  // per-pipeline commit cap for the whole publication instead of per call.
  auto localPipeline = std::shared_ptr<NativeModelCommitPipeline>();
  if (!io.commitPipeline) {
    localPipeline = std::make_shared<NativeModelCommitPipeline>(io.requireCurrent,
      io.publicationGroupWireBytes != 0 ? io.publicationGroupWireBytes
                                       : NATIVE_STORED_MODEL_UPLOAD_WIRE);
  }
  auto& pipeline = io.commitPipeline ? *io.commitPipeline : *localPipeline;
  const auto flush = [&] {
    if (group.empty())
      return;
    io.requireCurrent();
    const auto expected = digest(digestInput.data(), digestInput.size());
    const auto bytes = static_cast<std::uint64_t>(digestInput.size());
    const auto name = decodeOriginal(group.front()).getName();
    const auto committed = [&, observe, bytes, name, expected] {
      publication.wireBytes += bytes;
      ++publication.packetGroups;
      if (observe) observe(name, expected, bytes);
    };
    if (io.commitConcurrent) {
      pipeline.submit(bytes, [commit = io.commitConcurrent, wires = std::move(group), expected]
        (const NativeModelCommitPipeline::CurrentCheck& current) mutable {
          commit(std::move(wires), expected, current);
        }, committed);
    }
    else {
      io.commit(std::move(group), expected);
      io.requireCurrent();
      committed();
    }
    group.clear();
    digestInput.clear();
    nameBytes = 0;
  };
  try {
    for (const auto& packet : packets) {
      io.requireCurrent();
      const auto& wire = packet->wireEncode();
      const auto name = packet->getName().toUri(ndn::name::UriFormat::CANONICAL);
      require(wire.size() <= ndn::MAX_NDN_PACKET_SIZE && name.size() <= maxNames);
      if (!group.empty() && (group.size() == maxPackets ||
          wire.size() > maxWire - digestInput.size() ||
          name.size() > maxNames - nameBytes))
        flush();
      nameBytes += name.size();
      digestInput.insert(digestInput.end(), wire.begin(), wire.end());
      group.emplace_back(wire.begin(), wire.end());
    }
    flush();
  }
  catch (...) {
    // A submitted group's observe callback captures this call's publication and
    // observer, and a scope-owned pipeline outlives this call. Drain it before
    // the exception leaves so the pipeline never invokes those references after
    // they are destroyed; a local pipeline is finished the same way.
    try {
      if (io.commitPipeline)
        pipeline.drain();
      else
        pipeline.finish();
    }
    catch (...) {
    }
    throw;
  }
  // A scope pipeline outlives this call, so it drains but stays open for the next one;
  // a local pipeline is finished (drained and closed) as before. Either way the groups
  // submitted here are complete before this function returns, which is what keeps
  // publication ordering independent of who owns the scheduler.
  if (io.commitPipeline)
    pipeline.drain();
  else
    pipeline.finish();
}

void
commitProducerProof(const NativeStoredModelReference& reference, const NativeStoredModelPacketIo& io,
                    NativeStoredModelPublication& publication, PreparationJournal* journal)
{
  auto wire = journal ? journal->producerProofWire() : Bytes{};
  const bool needsSignature = wire.empty();
  if (needsSignature) {
    const Bytes content(PRODUCER_PROOF_CONTENT.begin(), PRODUCER_PROOF_CONTENT.end());
    wire = io.signProducerProof(nativeStoredModelProducerProofName(reference), content);
    io.requireCurrent();
  }
  auto proof = std::make_shared<ndn::Data>(decodeProducerProof(reference, wire));
  if (journal && needsSignature)
    journal->saveProducerProof(wire);
  commitPackets({proof}, io, publication);
}

} // namespace

ndn::Name
nativeStoredModelProducerProofName(const NativeStoredModelReference& reference)
{
  reference.validate();
  require(reference.rootName[-1] == ndn::name::Component("root"));
  // The signature covers the complete Name, including the exact root and original wire digest.
  return ndn::Name(reference.rootName).append("producer-proof")
    .append(ndn::name::Component(reference.rootWireDigest));
}

bool
nativeIsStoredModelProducerProof(const ndn::Name& producer, const ndn::Name& repository,
                                 const ndn::Data& proof)
{
  const auto& name = proof.getName();
  const auto& content = proof.getContent();
  if (name.size() < 3 || name[-2] != ndn::name::Component("producer-proof") ||
      name[-1].type() != ndn::tlv::GenericNameComponent ||
      proof.getContentType() != ndn::tlv::ContentType_Blob || proof.getFinalBlock() ||
      content.value_size() != PRODUCER_PROOF_CONTENT.size() ||
      !std::equal(content.value_begin(), content.value_end(), PRODUCER_PROOF_CONTENT.begin())) {
    return false;
  }
  const std::string digest(name[-1].value_begin(), name[-1].value_end());
  const NativeStoredModelReference reference{producer, repository, name.getPrefix(-2), digest};
  try {
    return name == nativeStoredModelProducerProofName(reference);
  }
  catch (const std::runtime_error&) {
    return false;
  }
}

bool
nativeStoredModelSemanticPrefix(const ndn::Name& publicationPrefix)
{
  // <Producer>/NDNSF-DI/model/<ModelPath>/stored/rep/<PackagePublicationId>
  if (publicationPrefix.size() < 2)
    return false;
  if (publicationPrefix[-2] != ndn::name::Component("rep"))
    return false;
  const auto& id = publicationPrefix[-1];
  if (id.type() != ndn::tlv::GenericNameComponent || id.value_size() != 32)
    return false;
  return publicationPrefix[-3] == ndn::name::Component("stored");
}

ndn::Name
nativeStoredModelPackagePrefix(const ndn::Name& producer,
                               const std::vector<std::string>& modelPath,
                               const std::string& packagePublicationId)
{
  // The package id is one 32-byte representation component, given as a bare lowercase sha256 hex.
  require(!producer.empty() && modelPath.size() == 5 && packagePublicationId.size() == 64 &&
          std::all_of(packagePublicationId.begin(), packagePublicationId.end(), [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
          }));
  const auto& id = packagePublicationId;
  ndn::Name name(producer);
  name.append("NDNSF-DI").append("model");
  for (const auto& component : modelPath) {
    require(!component.empty());
    name.append(component);
  }
  // The id is bare lowercase hex; the component is the 32 bytes it spells.
  std::vector<std::uint8_t> bytes;
  bytes.reserve(32);
  for (std::size_t index = 0; index < id.size(); index += 2) {
    const auto nibble = [](const char c) -> std::uint8_t {
      return c <= '9' ? static_cast<std::uint8_t>(c - '0') : static_cast<std::uint8_t>(c - 'a' + 10);
    };
    bytes.push_back(static_cast<std::uint8_t>((nibble(id[index]) << 4) | nibble(id[index + 1])));
  }
  name.append("stored").append("rep").append(ndn::name::Component(
    ndn::span<const std::uint8_t>(bytes.data(), bytes.size())));
  return name;
}

ndn::Name
nativeStoredModelObjectName(const ndn::Name& publicationPrefix, const std::string& id)
{
  require(!publicationPrefix.empty() && validObjectId(id));
  if (!nativeStoredModelSemanticPrefix(publicationPrefix)) {
    // A package published before the semantic row keeps its exact recorded name.
    auto name = publicationPrefix;
    name.append("objects").append(id).appendVersion(0);
    return name;
  }
  auto name = publicationPrefix;
  const auto appendPath = [&name](const std::string& path) {
    std::size_t begin = 0;
    for (;;) {
      const auto slash = path.find('/', begin);
      name.append(path.substr(begin, slash == std::string::npos ? std::string::npos : slash - begin));
      if (slash == std::string::npos)
        break;
      begin = slash + 1;
    }
  };
  const auto role = [&id]() -> std::string {
    if (id == "material-manifest") return "object/material/manifest";
    if (id == "material-receipt") return "object/receipt/assembly";
    if (id == "prepared-metadata") return "object/metadata";
    if (id == "tokenizer") return "object/tokenizer";
    if (id == "business-root") return "object/business-manifest";
    if (id == "publication-manifest") return "object/publication-manifest";
    if (id.rfind("material-bundle-", 0) == 0) return "object/material/bundle/" +
      id.substr(std::string("material-bundle-").size());
    if (id.rfind("catalog-", 0) == 0) return "object/catalog/source-free";
    throw std::invalid_argument("unknown stored model object role: " + id);
  }();
  appendPath(role);
  name.append("DATA");
  return name;
}

std::uint64_t
nativePreflightStoredModelPublication(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& publicationPrefix, const std::string& modelDigest,
  const std::string& catalogId, const std::string& manifestId,
  const std::vector<std::pair<std::string, std::uint64_t>>& objects)
{
  requirePublicationPrefix(producer, publicationPrefix);
  require(!objects.empty() && objects.size() <= 4096);
  NativeStoredModelCatalog catalog;
  catalog.m_modelDigest = modelDigest;
  catalog.m_catalogId = catalogId;
  catalog.m_manifestId = manifestId;
  const auto placeholder = digest(nullptr, 0);
  std::uint64_t wireBytes = 0;
  const auto addWireBound = [&](const ndn::Name& name, std::uint64_t size,
                                std::uint32_t segmentBytes) {
    // segmentPayload reserves 128 bytes for typed segment/final-block, TLVs and DigestSha256.
    const auto packets = (size + segmentBytes - 1) / segmentBytes;
    const auto bound = size + packets * (name.wireEncode().size() + 128);
    require(bound <= MAX_PUBLICATION_BYTES - wireBytes);
    wireBytes += bound;
  };
  for (const auto& item : objects) {
    require(validObjectId(item.first) && item.second <= MAX_OBJECT_BYTES);
    const auto name = nativeStoredModelObjectName(publicationPrefix, item.first);
    const auto segmentBytes = segmentPayload(name);
    NativeStoredModelIndexedObject entry{
      {name, placeholder, placeholder, item.second, item.second + 28}, segmentBytes};
    require(catalog.m_objects.emplace(item.first, std::move(entry)).second);
    addWireBound(name, item.second + 28, segmentBytes);
  }
  const auto index = nativeCanonicalJson(catalogJson(catalog, producer));
  require(index.size() <= MAX_INDEX_BYTES);
  const auto indexName = ndn::Name(publicationPrefix).append("index").appendVersion(0);
  const auto segmentBytes = segmentPayload(indexName);
  addWireBound(indexName, index.size(), segmentBytes);
  ndn::Data root(ndn::Name(publicationPrefix).append("root"));
  root.setContent(std::string_view(storedRootJson(
    modelDigest, indexName, placeholder, index.size(), segmentBytes)));
  keyChain.sign(root, ndn::security::signingWithSha256());
  require(root.wireEncode().size() <= ndn::MAX_NDN_PACKET_SIZE &&
          root.wireEncode().size() <= MAX_PUBLICATION_BYTES - wireBytes);
  require(ndn::MAX_NDN_PACKET_SIZE <= MAX_PUBLICATION_BYTES - wireBytes -
                                     root.wireEncode().size());
  return wireBytes + root.wireEncode().size() + ndn::MAX_NDN_PACKET_SIZE;
}

NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io)
{
  return nativePublishStoredModel(keyChain, producer, repository, publicationPrefix, modelDigest,
                                  catalogId, manifestId, nextObject, io, {});
}

NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState)
{
  return nativePublishStoredModel(keyChain, producer, repository, publicationPrefix, modelDigest,
    catalogId, manifestId, nextObject, io, preparationState, {});
}

NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState,
  const std::function<void(const ndn::Name&)>& bindPrefix)
{
  return nativePublishStoredModel(keyChain, producer, repository, publicationPrefix, modelDigest,
    catalogId, manifestId, nextObject, io, preparationState, bindPrefix, false, nullptr);
}

NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState,
  const std::function<void(const ndn::Name&)>& bindPrefix,
  const NativeStoredModelSemanticContext& semantic)
{
  return nativePublishStoredModel(keyChain, producer, repository, publicationPrefix, modelDigest,
    catalogId, manifestId, nextObject, io, preparationState, bindPrefix, semantic, false, nullptr);
}

NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState,
  const std::function<void(const ndn::Name&)>& bindPrefix, bool importLegacyJournal,
  const NativeStoredModelHandleOutput* output)
{
  return nativePublishStoredModel(keyChain, producer, repository, publicationPrefix, modelDigest,
    catalogId, manifestId, nextObject, io, preparationState, bindPrefix,
    NativeStoredModelSemanticContext{}, importLegacyJournal, output);
}

NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState,
  const std::function<void(const ndn::Name&)>& bindPrefix,
  const NativeStoredModelSemanticContext& semantic, bool importLegacyJournal,
  const NativeStoredModelHandleOutput* output)
{
  require(io.commit && io.requireCurrent && nextObject && !repository.empty() &&
          repository.wireEncode().size() <= 4096 &&
          isDigest(modelDigest) && validObjectId(catalogId) && validObjectId(manifestId) &&
          catalogId != manifestId);
  require(!producer.empty() && (!publicationPrefix.empty() || !preparationState.empty()));
  require(!importLegacyJournal || (!publicationPrefix.empty() && !preparationState.empty()));
  require(output == nullptr || !preparationState.empty());
  require(static_cast<bool>(io.signProducerProof) == static_cast<bool>(io.fetchProducerProof));
  auto prefix = publicationPrefix;
  if (!prefix.empty()) requirePublicationPrefix(producer, prefix);
  io.requireCurrent();
  NativeStoredModelPublication publication;
  auto& handle = publication.handle;
  handle.producer = producer;
  handle.repository = repository;
  if (!prefix.empty()) handle.rootName = ndn::Name(prefix).append("root");
  std::unique_ptr<PreparationJournal> journal;
  if (!preparationState.empty()) {
    NativeJson context{
      {"producer", producer.toUri(ndn::name::UriFormat::CANONICAL)},
      {"repository", repository.toUri(ndn::name::UriFormat::CANONICAL)},
      {"publicationPrefix", prefix.empty() ? std::string{} :
        prefix.toUri(ndn::name::UriFormat::CANONICAL)},
      {"modelDigest", modelDigest}, {"catalogId", catalogId}, {"manifestId", manifestId}};
    const bool explicitLegacyPrefix = !prefix.empty() && !nativeStoredModelSemanticPrefix(prefix);
    // Import reopens an existing legacy journal at its original prefix. A new publication
    // with verified coordinates requires a semantic package name.
    require(semantic.empty() || !explicitLegacyPrefix || importLegacyJournal);
    if (!semantic.empty() && !explicitLegacyPrefix) {
      // The package rows need the verified facts before the journal allocates its prefix; the prefix itself is
      // allocated inside the journal and persisted with the seed.
      context["semanticPublication"] = NativeJson{
        {"schema", "ndnsf-di-stored-model-semantic-v1"},
        {"modelFamily", semantic.modelFamily.empty() ? "unspecified" : semantic.modelFamily},
        {"modelSize", semantic.modelSize.empty() ? "unspecified" : semantic.modelSize},
        {"quantization", semantic.quantization.empty() ? "unspecified" : semantic.quantization},
        {"revisionLabel", semantic.sourceRevisionLabel.empty() ? "unspecified" :
          semantic.sourceRevisionLabel}};
    }
    journal = std::make_unique<PreparationJournal>(preparationState, context, io,
      importLegacyJournal, output);
    handle = journal->handle();
    prefix = journal->prefix();
    if (journal->ready()) {
      if (importLegacyJournal && io.signProducerProof) {
        // Explicit owner migration: confirm the original Data before attesting to it.
        require(static_cast<bool>(io.fetch));
        const auto original = io.fetch({handle.rootName});
        require(original.size() == 1);
        (void)nativeAdmitStoredModelRoot(handle, decodeOriginal(original.front()));
        commitProducerProof(handle, io, publication, journal.get());
      }
      requireProducerProof(handle, io);
      journal->exportHandle(handle);
      publication.objectCount = journal->objectCount();
      io.requireCurrent();
      return publication;
    }
  }
  else {
    handle.masterKey.resize(32);
    require(RAND_bytes(handle.masterKey.data(), handle.masterKey.size()) == 1);
  }
  if (bindPrefix) bindPrefix(prefix);
  io.requireCurrent();
  const auto recording = [&](NativeJson& groups) {
    return [&groups](const ndn::Name& name, const std::string& expected, std::uint64_t bytes) {
      groups.push_back(NativeJson{{"name", name.toUri(ndn::name::UriFormat::CANONICAL)},
                                 {"digest", expected}, {"bytes", bytes}});
    };
  };
  NativeStoredModelCatalog catalog;
  catalog.m_modelDigest = modelDigest;
  catalog.m_catalogId = catalogId;
  catalog.m_manifestId = manifestId;
  ndn::Segmenter segmenter(keyChain, ndn::security::signingWithSha256());
  while (true) {
    io.requireCurrent();
    auto input = nextObject();
    if (!input) {
      io.requireCurrent();
      break;
    }
    Cleanse plaintextGuard{input->plaintext};
    io.requireCurrent();
    require(validObjectId(input->id) && catalog.m_objects.size() < 4096 &&
            catalog.m_objects.count(input->id) == 0 &&
            input->plaintext.size() <= MAX_PUBLICATION_BYTES - publication.sourceBytes);
    const auto name = nativeStoredModelObjectName(prefix, input->id);
    NativeStoredModelIndexedObject entry;
    publication.sourceBytes += input->plaintext.size();
    if (journal) {
      if (const auto completed = journal->completed(input->id)) {
        require(completed->object.plaintextBytes == input->plaintext.size() &&
          completed->object.plaintextDigest ==
            digest(input->plaintext.data(), input->plaintext.size()));
        catalog.m_objects.emplace(input->id, *completed);
        ++publication.objectCount;
        continue;
      }
    }
    Bytes ciphertext;
    const auto pending = journal ? journal->current(input->id) : std::nullopt;
    if (pending) {
      entry = *pending;
      require(entry.object.plaintextBytes == input->plaintext.size() &&
        entry.object.plaintextDigest == digest(input->plaintext.data(), input->plaintext.size()));
      ciphertext = journal->currentCiphertext(entry);
    }
    else {
      entry.segmentBytes = segmentPayload(name);
      ciphertext = nativeSealStoredModelObject(handle.masterKey, producer, name,
                                               input->plaintext, entry.object);
      if (journal) journal->begin(input->id, entry, ciphertext);
    }
    const auto packets = segmenter.segment(ciphertext, name, entry.segmentBytes,
                                           ndn::time::milliseconds::zero());
    if (journal) {
      auto groups = NativeJson::array();
      commitPackets(packets, io, publication, journal->currentGroupingVersion(), recording(groups));
      journal->complete(input->id, entry, groups);
    }
    else {
      commitPackets(packets, io, publication);
    }
    catalog.m_objects.emplace(input->id, std::move(entry));
    ++publication.objectCount;
  }
  io.requireCurrent();
  require(!journal ||
          (!journal->hasCurrent() && journal->objectCount() == publication.objectCount));
  const auto index = nativeCanonicalJson(catalogJson(catalog, producer));
  require(index.size() <= MAX_INDEX_BYTES);
  const auto indexName = ndn::Name(prefix).append("index").appendVersion(0);
  const auto indexSegmentBytes = segmentPayload(indexName);
  const Bytes indexBytes(index.begin(), index.end());
  auto tailGroups = NativeJson::array();
  std::function<void(const ndn::Name&, const std::string&, std::uint64_t)> tailObserver;
  if (journal) tailObserver = recording(tailGroups);
  const auto tailVersion = journal ? journal->tailGroupingVersion() : 2;
  commitPackets(segmenter.segment(indexBytes, indexName, indexSegmentBytes,
                                   ndn::time::milliseconds::zero()), io, publication, tailVersion,
                tailObserver);
  auto root = std::make_shared<ndn::Data>(handle.rootName);
  const auto rootJson = storedRootJson(modelDigest, indexName,
    digest(indexBytes.data(), indexBytes.size()), index.size(), indexSegmentBytes);
  root->setContent(std::string_view(rootJson));
  keyChain.sign(*root, ndn::security::signingWithSha256());
  const auto& rootWire = root->wireEncode();
  handle.rootWireDigest = digest(rootWire.data(), rootWire.size());
  handle.validate();
  (void)nativeAdmitStoredModelRoot(handle, *root);
  if (io.signProducerProof)
    commitProducerProof(handle, io, publication, journal.get());
  commitPackets({root}, io, publication, tailVersion, tailObserver);
  io.requireCurrent();
  if (journal) {
    journal->finish(handle.rootWireDigest, tailGroups);
    journal->exportHandle(handle);
  }
  return publication;
}

NativeStoredModelCatalog
nativeLoadStoredModelCatalog(const NativeStoredModelReference& publication,
                             const NativeStoredModelPacketIo& io)
{
  publication.validate();
  require(io.fetch && io.requireCurrent);
  io.requireCurrent();
  requireProducerProof(publication, io);
  const auto roots = io.fetch({publication.rootName});
  io.requireCurrent();
  require(roots.size() == 1);
  const auto root = nativeAdmitStoredModelRoot(publication, decodeOriginal(roots.front()));
  const auto bytes = readSegments(root.indexName, root.indexBytes, root.segmentBytes, io);
  require(digest(bytes.data(), bytes.size()) == root.indexDigest);
  const auto value = nativeParseJson(std::string(bytes.begin(), bytes.end()));
  require(value.is_object() && value.size() == 5 &&
          value.at("schema") == "ndnsf-di-stored-model-index-v1" &&
          value.at("modelDigest") == root.modelDigest && value.at("objects").is_object() &&
          value.at("objects").size() <= 4096);
  NativeStoredModelCatalog catalog;
  catalog.m_publication = publication;
  catalog.m_modelDigest = root.modelDigest;
  catalog.m_catalogId = value.at("catalogId").get<std::string>();
  catalog.m_manifestId = value.at("manifestId").get<std::string>();
  for (const auto& item : value.at("objects").items()) {
    io.requireCurrent();
    catalog.m_objects.emplace(item.key(), decodeIndexedObject(item.value()));
  }
  (void)catalogJson(catalog, publication.producer);
  io.requireCurrent();
  return catalog;
}

Bytes
nativeReadStoredModelObject(const NativeStoredModelHandle& handle,
                            const NativeStoredModelCatalog& catalog, const std::string& id,
                            const NativeStoredModelPacketIo& io)
{
  handle.validate();
  const auto& admitted = catalog.publication();
  require(admitted.producer == handle.producer && admitted.rootName == handle.rootName &&
          admitted.rootWireDigest == handle.rootWireDigest);
  const auto object = catalog.objects().find(id);
  require(object != catalog.objects().end());
  const auto wire = readSegments(object->second.object.name,
    object->second.object.ciphertextBytes, object->second.segmentBytes, io);
  auto plaintext = nativeOpenStoredModelObject(handle, object->second.object, wire);
  try {
    io.requireCurrent();
  }
  catch (...) {
    OPENSSL_cleanse(plaintext.data(), plaintext.size());
    throw;
  }
  return plaintext;
}

} // namespace ndnsf::di
