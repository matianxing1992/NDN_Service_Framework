#include "native-material-fragment-cache.hpp"

#include <ndn-cxx/util/sha256.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <fcntl.h>
#include <system_error>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace ndnsf::di {
namespace {

bool
isSha256Digest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [] (unsigned char ch) {
      return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

std::string
sha256Hex(ndn::span<const std::uint8_t> bytes)
{
  ndn::util::Sha256 hash;
  hash.update(bytes);
  auto value = hash.toString();
  std::transform(value.begin(), value.end(), value.begin(), [] (unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return "sha256:" + value;
}

bool
writeAll(int fd, const std::uint8_t* data, std::size_t size)
{
  while (size > 0) {
    const auto written = ::write(fd, data, size);
    if (written <= 0) {
      if (written < 0 && errno == EINTR)
        continue;
      return false;
    }
    data += written;
    size -= static_cast<std::size_t>(written);
  }
  return true;
}

constexpr std::uint64_t PACK_LIMIT_BYTES = 1ull << 30;
constexpr std::size_t INDEX_FLUSH_BYTES = 1u << 20;

} // namespace

NativeMaterialFragmentCache::~NativeMaterialFragmentCache()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  flushIndex();
  if (m_packFd >= 0) ::close(m_packFd);
  if (m_indexFd >= 0) ::close(m_indexFd);
}

std::filesystem::path
NativeMaterialFragmentCache::packPath(std::uint64_t sequence) const
{
  char name[32];
  std::snprintf(name, sizeof(name), "pack-%06llu.bin",
                static_cast<unsigned long long>(sequence));
  return m_root / "packs" / name;
}

void
NativeMaterialFragmentCache::loadIndex() const
{
  if (m_loaded)
    return;
  m_loaded = true;
  std::ifstream index(m_root / "packs" / "index.txt");
  std::string hex;
  std::uint64_t pack = 0, offset = 0, length = 0;
  while (index >> hex >> pack >> offset >> length) {
    if (hex.size() == 64)
      m_index.emplace("sha256:" + hex, Location{pack, offset, length});
  }
}

void
NativeMaterialFragmentCache::flushIndex() const
{
  if (m_pendingIndex.empty())
    return;
  if (m_packFd >= 0 && ::fsync(m_packFd) != 0)
    return;
  if (m_indexFd < 0) {
    std::error_code error;
    std::filesystem::create_directories(m_root / "packs", error);
    if (error)
      return;
    m_indexFd = ::open((m_root / "packs" / "index.txt").c_str(),
      O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (m_indexFd < 0)
      return;
  }
  if (!writeAll(m_indexFd, reinterpret_cast<const std::uint8_t*>(m_pendingIndex.data()),
                m_pendingIndex.size()) ||
      ::fsync(m_indexFd) != 0)
    return;
  m_pendingIndex.clear();
}

bool
NativeMaterialFragmentCache::appendToPack(const std::string& digest,
                                          ndn::span<const std::uint8_t> bytes) const
{
  std::error_code error;
  std::filesystem::create_directories(m_root / "packs", error);
  if (error)
    return false;
  std::filesystem::permissions(m_root / "packs", std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace, error);
  if (m_packFd < 0 || m_packBytes + bytes.size() > PACK_LIMIT_BYTES) {
    flushIndex();
    if (m_packFd >= 0) {
      ::fsync(m_packFd);
      ::close(m_packFd);
      m_packFd = -1;
    }
    for (;;) {
      ++m_packSequence;
      const auto path = packPath(m_packSequence);
      if (std::filesystem::exists(path, error))
        continue;
      m_packFd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                        S_IRUSR | S_IWUSR);
      if (m_packFd >= 0) {
        m_packBytes = 0;
        break;
      }
      if (++m_packSequence > 999999)
        return false;
    }
  }
  if (!writeAll(m_packFd, bytes.data(), bytes.size()))
    return false;
  m_index.emplace(digest, Location{m_packSequence, m_packBytes, bytes.size()});
  m_pendingIndex += digest.substr(7) + ' ' + std::to_string(m_packSequence) + ' ' +
    std::to_string(m_packBytes) + ' ' + std::to_string(bytes.size()) + '\n';
  m_packBytes += bytes.size();
  if (m_pendingIndex.size() >= INDEX_FLUSH_BYTES)
    flushIndex();
  return true;
}

NativeMaterialFragmentCache::NativeMaterialFragmentCache(std::filesystem::path root)
  : m_root(std::move(root))
{
}

std::filesystem::path
NativeMaterialFragmentCache::objectPath(const std::string& digest) const
{
  const auto hex = digest.substr(7);
  return m_root / "sha256" / hex.substr(0, 2) / hex;
}

std::optional<std::vector<std::uint8_t>>
NativeMaterialFragmentCache::read(const std::string& digest,
                                  std::uint64_t expectedBytes,
                                  std::uint64_t maxBytes) const
{
  if (m_root.empty() || !isSha256Digest(digest) || expectedBytes == 0 ||
      maxBytes == 0 || expectedBytes > maxBytes)
    return std::nullopt;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    loadIndex();
    const auto found = m_index.find(digest);
    if (found != m_index.end()) {
      if (found->second.length != expectedBytes)
        return std::nullopt;
      const int fd = ::open(packPath(found->second.pack).c_str(),
                            O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      if (fd < 0)
        return std::nullopt;
      std::vector<std::uint8_t> bytes(static_cast<std::size_t>(expectedBytes));
      std::size_t offset = 0;
      while (offset < bytes.size()) {
        const auto count = ::pread(fd, bytes.data() + offset, bytes.size() - offset,
                                   static_cast<off_t>(found->second.offset + offset));
        if (count <= 0) {
          if (count < 0 && errno == EINTR)
            continue;
          ::close(fd);
          return std::nullopt;
        }
        offset += static_cast<std::size_t>(count);
      }
      ::close(fd);
      if (sha256Hex(ndn::span<const std::uint8_t>(bytes.data(), bytes.size())) != digest)
        return std::nullopt;
      return bytes;
    }
  }
  return readLegacy(digest, expectedBytes);
}

std::optional<std::vector<std::uint8_t>>
NativeMaterialFragmentCache::readAny(const std::string& digest, std::uint64_t maxBytes) const
{
  if (m_root.empty() || !isSha256Digest(digest) || maxBytes == 0)
    return std::nullopt;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    loadIndex();
    const auto found = m_index.find(digest);
    if (found != m_index.end()) {
      if (found->second.length == 0 || found->second.length > maxBytes)
        return std::nullopt;
      const int fd = ::open(packPath(found->second.pack).c_str(),
                            O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      if (fd < 0)
        return std::nullopt;
      std::vector<std::uint8_t> bytes(static_cast<std::size_t>(found->second.length));
      std::size_t offset = 0;
      while (offset < bytes.size()) {
        const auto count = ::pread(fd, bytes.data() + offset, bytes.size() - offset,
                                   static_cast<off_t>(found->second.offset + offset));
        if (count <= 0) {
          if (count < 0 && errno == EINTR)
            continue;
          ::close(fd);
          return std::nullopt;
        }
        offset += static_cast<std::size_t>(count);
      }
      ::close(fd);
      if (sha256Hex(ndn::span<const std::uint8_t>(bytes.data(), bytes.size())) != digest)
        return std::nullopt;
      return bytes;
    }
  }
  std::error_code error;
  const auto path = objectPath(digest);
  if (std::filesystem::symlink_status(path, error).type() !=
        std::filesystem::file_type::regular || error)
    return std::nullopt;
  const auto size = std::filesystem::file_size(path, error);
  if (error || size == 0 || size > maxBytes)
    return std::nullopt;
  return readLegacy(digest, size);
}

std::optional<std::vector<std::uint8_t>>
NativeMaterialFragmentCache::readLegacy(const std::string& digest,
                                        std::uint64_t expectedBytes) const
{
  const auto path = objectPath(digest);
  std::error_code error;
  const auto status = std::filesystem::symlink_status(path, error);
  if (error || status.type() != std::filesystem::file_type::regular)
    return std::nullopt;
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    return std::nullopt;
  struct stat info{};
  if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
      static_cast<std::uint64_t>(info.st_size) != expectedBytes) {
    ::close(fd);
    return std::nullopt;
  }
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(expectedBytes));
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const auto count = ::read(fd, bytes.data() + offset, bytes.size() - offset);
    if (count <= 0) {
      if (count < 0 && errno == EINTR)
        continue;
      ::close(fd);
      return std::nullopt;
    }
    offset += static_cast<std::size_t>(count);
  }
  ::close(fd);
  if (sha256Hex(ndn::span<const std::uint8_t>(bytes.data(), bytes.size())) != digest)
    return std::nullopt;
  return bytes;
}

bool
NativeMaterialFragmentCache::write(const std::string& digest,
                                   ndn::span<const std::uint8_t> bytes) const
{
  if (m_root.empty() || !isSha256Digest(digest) || bytes.empty() ||
      sha256Hex(bytes) != digest)
    return false;
  std::lock_guard<std::mutex> lock(m_mutex);
  loadIndex();
  if (m_index.find(digest) != m_index.end())
    return true;
  return appendToPack(digest, bytes);
}

} // namespace ndnsf::di
