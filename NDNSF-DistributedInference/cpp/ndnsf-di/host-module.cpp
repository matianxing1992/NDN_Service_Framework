#include "NDNSF-DistributedInference/cpp/ndnsf-di/host-module.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>

#include <fcntl.h>
#include <openssl/evp.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ndnsf::di {
namespace {

constexpr const char* DESCRIPTOR_SCHEMA = "ndnsf-di-host-module-v1";

void
require(bool condition, const std::string& message)
{
  if (!condition)
    throw std::invalid_argument("DI_HOST_MODULE_INVALID: " + message);
}

bool
isDigest(const std::string& value)
{
  if (value.size() != 71 || value.compare(0, 7, "sha256:") != 0)
    return false;
  return std::all_of(value.begin() + 7, value.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}

std::string
sha256Descriptor(int fd)
{
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(),
                                                              EVP_MD_CTX_free);
  require(static_cast<bool>(hash) && EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) == 1,
          "cannot initialise the digest");
  std::vector<char> buffer(1U << 20);
  std::uint64_t offset = 0;
  while (true) {
    const auto count = ::pread(fd, buffer.data(), buffer.size(), static_cast<off_t>(offset));
    require(count >= 0, "cannot read the module file for its digest");
    if (count == 0)
      break;
    require(EVP_DigestUpdate(hash.get(), buffer.data(), static_cast<std::size_t>(count)) == 1,
            "cannot update the digest");
    offset += static_cast<std::uint64_t>(count);
  }
  unsigned char bytes[EVP_MAX_MD_SIZE];
  unsigned length = 0;
  require(EVP_DigestFinal_ex(hash.get(), bytes, &length) == 1 && length == 32,
          "cannot finalise the digest");
  static constexpr char HEX[] = "0123456789abcdef";
  std::string digest = "sha256:";
  for (unsigned index = 0; index < length; ++index) {
    digest.push_back(HEX[bytes[index] >> 4]);
    digest.push_back(HEX[bytes[index] & 15]);
  }
  return digest;
}

} // namespace

void
NativeHostModuleDescriptor::validate() const
{
  require(!moduleId.empty() && moduleId.size() <= 128,
          "module id is empty or too long");
  for (const char character : moduleId) {
    require((character >= 'a' && character <= 'z') ||
            (character >= 'A' && character <= 'Z') ||
            (character >= '0' && character <= '9') ||
            character == '.' || character == '_' || character == '-',
            "module id has an unsupported character");
  }
  require(isDigest(tableDigest), "table digest is not a sha256 digest");
  require(quant == "fp8-e4m3x1x32-ue8m0", "module quant identity is unsupported");
  require(rowCount > 0, "module row count is zero");
  require(rowBytes > 0, "module row bytes is zero");
  require(isDigest(layoutDigest), "layout digest is not a sha256 digest");
  require(!sourceRevision.empty(), "source revision is empty");
  require(!objectIds.empty(), "module names no publication object");
  {
    std::set<std::string> objects;
    for (const auto& id : objectIds) {
      require(!id.empty() && objects.insert(id).second,
              "module object id is empty or repeated");
    }
  }
  require(isDigest(checksum), "module checksum is not a sha256 digest");
  require(mode == "host-readonly-mmap", "module mode must be host-readonly-mmap");
  require(rowBytes != 0 && rowCount <= std::numeric_limits<std::uint64_t>::max() / rowBytes &&
          bytes == rowCount * rowBytes,
          "module byte size differs from rowCount*rowBytes");
  require(bytes > 0, "module byte size is zero");
  const auto totalBytes = fileBytes == 0 ? bytes : fileBytes;
  require(totalBytes >= bytes, "module file is smaller than the table range");
  require(byteOffset <= totalBytes - bytes, "module table range exceeds the file");
  require(!path.empty(), "module path is empty");
  require(sharingScope == "provider-process" || sharingScope == "node-shared-readonly",
          "module sharing scope is unsupported");
  require(bytesPerTokenMax > 0, "bytes-per-token bound is zero");
  require(rowsPerTokenMax > 0, "rows-per-token bound is zero");
  require(hostRamBytes == 0 || hostRamBytes >= bytes,
          "host RAM budget is smaller than the module");
}

std::string
nativeHostModuleDescriptorJson(const NativeHostModuleDescriptor& descriptor)
{
  descriptor.validate();
  return nativeCanonicalJson(NativeJson{
    {"schema", std::string(DESCRIPTOR_SCHEMA)},
    {"moduleId", descriptor.moduleId},
    {"tableDigest", descriptor.tableDigest},
    {"quant", descriptor.quant},
    {"rowCount", descriptor.rowCount},
    {"rowBytes", descriptor.rowBytes},
    {"layoutDigest", descriptor.layoutDigest},
    {"sourceRevision", descriptor.sourceRevision},
    {"objectIds", descriptor.objectIds},
    {"checksum", descriptor.checksum},
    {"mode", descriptor.mode},
    {"fileBytes", descriptor.fileBytes},
    {"byteOffset", descriptor.byteOffset},
    {"bytes", descriptor.bytes},
    {"path", descriptor.path.string()},
    {"sharingScope", descriptor.sharingScope},
    {"rowsPerTokenMax", descriptor.rowsPerTokenMax},
    {"bytesPerTokenMax", descriptor.bytesPerTokenMax},
    {"hostRamBytes", descriptor.hostRamBytes},
    {"verifyDigest", descriptor.verifyDigest},
  });
}

NativeHostModuleDescriptor
nativeHostModuleDescriptorFromJson(const std::string& json)
{
  const auto value = nativeParseJson(json, 8);
  require(value.is_object() && value.size() == 20, "descriptor has an unexpected shape");
  const auto stringField = [&value](const char* key) {
    const auto found = value.find(key);
    require(found != value.end() && found->is_string(),
            std::string("field '") + key + "' is missing or not a string");
    return found->get<std::string>();
  };
  const auto unsignedField = [&value](const char* key) {
    const auto found = value.find(key);
    require(found != value.end() && found->is_number_unsigned(),
            std::string("field '") + key + "' is missing or not unsigned");
    return found->get<std::uint64_t>();
  };
  require(stringField("schema") == DESCRIPTOR_SCHEMA, "unsupported descriptor schema");
  NativeHostModuleDescriptor descriptor;
  descriptor.moduleId = stringField("moduleId");
  descriptor.tableDigest = stringField("tableDigest");
  descriptor.quant = stringField("quant");
  descriptor.rowCount = unsignedField("rowCount");
  descriptor.rowBytes = unsignedField("rowBytes");
  descriptor.layoutDigest = stringField("layoutDigest");
  descriptor.sourceRevision = stringField("sourceRevision");
  descriptor.checksum = stringField("checksum");
  descriptor.mode = stringField("mode");
  const auto& objectIds = value.at("objectIds");
  require(objectIds.is_array() && !objectIds.empty(), "objectIds is not a non-empty array");
  for (const auto& id : objectIds) {
    require(id.is_string(), "objectIds has a non-string entry");
    descriptor.objectIds.push_back(id.get<std::string>());
  }
  descriptor.fileBytes = unsignedField("fileBytes");
  descriptor.byteOffset = unsignedField("byteOffset");
  descriptor.bytes = unsignedField("bytes");
  descriptor.path = std::filesystem::path(stringField("path"));
  descriptor.sharingScope = stringField("sharingScope");
  descriptor.rowsPerTokenMax = unsignedField("rowsPerTokenMax");
  descriptor.bytesPerTokenMax = unsignedField("bytesPerTokenMax");
  descriptor.hostRamBytes = unsignedField("hostRamBytes");
  const auto verify = value.find("verifyDigest");
  require(verify != value.end() && verify->is_boolean(),
          "field 'verifyDigest' is missing or not a boolean");
  descriptor.verifyDigest = verify->get<bool>();
  descriptor.validate();
  return descriptor;
}

NativeHostModuleLease::~NativeHostModuleLease()
{
  release();
}

NativeHostModuleLease::NativeHostModuleLease(NativeHostModuleLease&& other) noexcept
  : m_descriptor(std::move(other.m_descriptor))
  , m_data(other.m_data)
  , m_mappingId(other.m_mappingId)
  , m_references(other.m_references)
  , m_active(other.m_active)
  , m_rowsRead(other.m_rowsRead)
  , m_bytesRead(other.m_bytesRead)
{
  other.m_active = false;
  other.m_data = nullptr;
  other.m_references = 0;
  other.m_rowsRead = 0;
  other.m_bytesRead = 0;
}

NativeHostModuleLease&
NativeHostModuleLease::operator=(NativeHostModuleLease&& other) noexcept
{
  if (this == &other)
    return *this;
  release();
  m_descriptor = std::move(other.m_descriptor);
  m_data = other.m_data;
  m_mappingId = other.m_mappingId;
  m_references = other.m_references;
  m_active = other.m_active;
  m_rowsRead = other.m_rowsRead;
  m_bytesRead = other.m_bytesRead;
  other.m_active = false;
  other.m_data = nullptr;
  other.m_references = 0;
  return *this;
}

void
NativeHostModuleLease::gatherRows(const std::vector<std::uint64_t>& rows,
                                   std::uint64_t rowBytes,
                                   std::vector<std::uint8_t>& out)
{
  require(m_active && m_data != nullptr, "the module lease is not active");
  require(rowBytes > 0 && m_descriptor.bytes % rowBytes == 0,
          "the gather row size does not divide the module range");
  // C13 bounds the per-token gather: at most the declared rows and bytes.
  if (m_descriptor.rowsPerTokenMax != 0)
    require(rows.size() <= m_descriptor.rowsPerTokenMax,
            "the gather exceeds the declared rows per token");
  if (m_descriptor.bytesPerTokenMax != 0)
    require(rows.size() * rowBytes <= m_descriptor.bytesPerTokenMax,
            "the gather exceeds the declared bytes per token");
  const auto rowCount = m_descriptor.bytes / rowBytes;
  out.clear();
  out.reserve(static_cast<std::size_t>(rows.size() * rowBytes));
  for (const auto row : rows) {
    require(row < rowCount, "the gather row is outside the module range");
    const auto* begin = m_data + row * rowBytes;
    out.insert(out.end(), begin, begin + rowBytes);
  }
  m_rowsRead += rows.size();
  m_bytesRead += rows.size() * rowBytes;
}

void
NativeHostModuleLease::release()
{
  if (!m_active)
    return;
  m_active = false;
  auto& registry = NativeHostModuleRegistry::instance();
  std::lock_guard<std::mutex> lock(registry.m_mutex);
  const auto key = std::make_pair(m_descriptor.moduleId, m_descriptor.tableDigest);
  auto found = registry.m_mappings.find(key);
  if (found == registry.m_mappings.end()) {
    m_data = nullptr;
    return;
  }
  require(found->second.references > 0, "module reference count underflow");
  --found->second.references;
  if (found->second.references == 0) {
    ::munmap(const_cast<std::uint8_t*>(found->second.mappingBase),
             static_cast<std::size_t>(found->second.mappingLength));
    registry.m_mappings.erase(found);
  }
  m_data = nullptr;
}

NativeHostModuleRegistry::~NativeHostModuleRegistry()
{
  for (auto& [key, mapping] : m_mappings) {
    (void)key;
    if (mapping.mappingBase != nullptr)
      ::munmap(const_cast<std::uint8_t*>(mapping.mappingBase),
               static_cast<std::size_t>(mapping.mappingLength));
  }
  m_mappings.clear();
}

NativeHostModuleRegistry&
NativeHostModuleRegistry::instance()
{
  static NativeHostModuleRegistry registry;
  return registry;
}

NativeHostModuleLease
NativeHostModuleRegistry::acquire(const NativeHostModuleDescriptor& descriptor)
{
  descriptor.validate();
  // Open the file once and derive size, digest and mapping from the same file
  // descriptor, so a path replacement between stat/hash/mmap cannot slip a
  // different inode under the sealed module identity.
  const int handle = ::open(descriptor.path.c_str(), O_RDONLY | O_CLOEXEC);
  require(handle >= 0, "cannot open the module file");
  struct DescriptorGuard
  {
    int fd;
    ~DescriptorGuard() { ::close(fd); }
  } guard{handle};
  struct stat status{};
  require(::fstat(handle, &status) == 0 && S_ISREG(status.st_mode),
          "module file is missing or not a regular file");
  const auto fileBytes = descriptor.fileBytes == 0 ? descriptor.bytes
                                                   : descriptor.fileBytes;
  require(static_cast<std::uint64_t>(status.st_size) == fileBytes,
          "module file size differs from the descriptor");
  const auto key = std::make_pair(descriptor.moduleId, descriptor.tableDigest);
  {
    bool needsDigest = false;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      auto found = m_mappings.find(key);
      if (found != m_mappings.end()) {
        // A cache hit must address the same inode AND the same table range; a
        // different range of the same object gets a separate mapping.
        require(found->second.device == static_cast<std::uint64_t>(status.st_dev) &&
                found->second.inode == static_cast<std::uint64_t>(status.st_ino),
                "module path now names another inode for the same sealed identity");
        require(found->second.byteOffset == descriptor.byteOffset &&
                found->second.rangeBytes == descriptor.bytes,
                "module identity refers to another byte range of the same object");
        if (descriptor.verifyDigest && !found->second.digestVerified)
          needsDigest = true;
        else {
          ++found->second.references;
          NativeHostModuleLease lease;
          lease.m_descriptor = descriptor;
          lease.m_data = found->second.data;
          lease.m_mappingId = found->second.mappingId;
          lease.m_references = found->second.references;
          lease.m_active = true;
          return lease;
        }
      }
    }
    if (needsDigest) {
      // A verifying acquire of an already-mapped identity must not inherit an
      // earlier unverified acquire: hash the very range pinned by this fd first.
      require(sha256Descriptor(handle) == descriptor.tableDigest,
              "module digest differs from the descriptor");
      std::lock_guard<std::mutex> lock(m_mutex);
      auto found = m_mappings.find(key);
      if (found != m_mappings.end()) {
        require(found->second.device == static_cast<std::uint64_t>(status.st_dev) &&
                found->second.inode == static_cast<std::uint64_t>(status.st_ino) &&
                found->second.byteOffset == descriptor.byteOffset &&
                found->second.rangeBytes == descriptor.bytes,
                "module identity changed while verifying it");
        found->second.digestVerified = true;
        ++found->second.references;
        NativeHostModuleLease lease;
        lease.m_descriptor = descriptor;
        lease.m_data = found->second.data;
        lease.m_mappingId = found->second.mappingId;
        lease.m_references = found->second.references;
        lease.m_active = true;
        return lease;
      }
    }
  }
  // First use of this sealed identity: the digest is verified once from the same
  // descriptor before the read-only mapping is created.
  bool digestVerified = false;
  if (descriptor.verifyDigest) {
    require(sha256Descriptor(handle) == descriptor.tableDigest,
            "module digest differs from the descriptor");
    digestVerified = true;
  }
  std::lock_guard<std::mutex> lock(m_mutex);
  auto found = m_mappings.find(key);
  if (found != m_mappings.end()) {
    require(found->second.device == static_cast<std::uint64_t>(status.st_dev) &&
            found->second.inode == static_cast<std::uint64_t>(status.st_ino) &&
            found->second.byteOffset == descriptor.byteOffset &&
            found->second.rangeBytes == descriptor.bytes,
            "module identity changed while acquiring it");
    ++found->second.references;
  }
  else {
    const auto pageSize = static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
    const auto alignedOffset = descriptor.byteOffset - descriptor.byteOffset % pageSize;
    const auto delta = descriptor.byteOffset - alignedOffset;
    const auto mappingLength = delta + descriptor.bytes;
    void* base = ::mmap(nullptr, static_cast<std::size_t>(mappingLength), PROT_READ,
                        MAP_PRIVATE, handle, static_cast<off_t>(alignedOffset));
    require(base != MAP_FAILED, "cannot map the module file");
    Mapping mapping;
    mapping.mappingBase = static_cast<const std::uint8_t*>(base);
    mapping.mappingLength = mappingLength;
    mapping.data = mapping.mappingBase + delta;
    mapping.references = 1;
    mapping.bytes = descriptor.bytes;
    mapping.mappingId = m_nextMappingId++;
    mapping.device = static_cast<std::uint64_t>(status.st_dev);
    mapping.inode = static_cast<std::uint64_t>(status.st_ino);
    mapping.byteOffset = descriptor.byteOffset;
    mapping.rangeBytes = descriptor.bytes;
    mapping.digestVerified = digestVerified;
    found = m_mappings.emplace(key, mapping).first;
  }
  NativeHostModuleLease lease;
  lease.m_descriptor = descriptor;
  lease.m_data = found->second.data;
  lease.m_mappingId = found->second.mappingId;
  lease.m_references = found->second.references;
  lease.m_active = true;
  return lease;
}

std::size_t
NativeHostModuleRegistry::mappingCount() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_mappings.size();
}

std::uint64_t
NativeHostModuleRegistry::mappedBytes() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  std::uint64_t total = 0;
  for (const auto& [key, mapping] : m_mappings) {
    (void)key;
    total += mapping.bytes;
  }
  return total;
}

} // namespace ndnsf::di
