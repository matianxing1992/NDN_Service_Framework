#ifndef NDNSF_DI_NATIVE_MATERIAL_FRAGMENT_CACHE_HPP
#define NDNSF_DI_NATIVE_MATERIAL_FRAGMENT_CACHE_HPP

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <ndn-cxx/util/span.hpp>

namespace ndnsf::di {

/**
 * Provider-local, content-addressed cache for authenticated material payloads.
 *
 * The cache stores the individual material payloads from a canonical material
 * manifest (serialized graph node/template payloads and initializer chunks) by
 * their sha256 digest.  It contains no role or recipe identity: every role that
 * consumes the same authenticated payload digest reuses the same file.  The
 * digest and byte count are rechecked on every read, so a damaged or replaced
 * file is ignored and the caller falls back to the Repo fetch.  Authorization
 * remains outside this class: the caller only asks for payloads that the
 * authenticated canonical material manifest/receipt selected.
 */
class NativeMaterialFragmentCache
{
public:
  explicit NativeMaterialFragmentCache(std::filesystem::path root);
  ~NativeMaterialFragmentCache();

  /**
   * Read one fragment. Returns nullopt for a missing, malformed, symlinked or
   * digest/size-mismatched file, so the caller can fetch the payload again.
   */
  std::optional<std::vector<std::uint8_t>>
  read(const std::string& digest, std::uint64_t expectedBytes,
       std::uint64_t maxBytes) const;

  /** Read an object whose exact size is recorded by the cache itself. */
  std::optional<std::vector<std::uint8_t>>
  readAny(const std::string& digest, std::uint64_t maxBytes) const;

  /**
   * Store one fragment atomically. Returns true when a valid file with the
   * requested content is present afterwards (including a concurrent writer's
   * file). Cache failures are not fatal; the caller keeps its fetched bytes.
   */
  bool write(const std::string& digest, ndn::span<const std::uint8_t> bytes) const;

  const std::filesystem::path& root() const noexcept
  {
    return m_root;
  }

private:
  struct Location
  {
    std::uint64_t pack = 0;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
  };

  std::filesystem::path objectPath(const std::string& digest) const;
  std::filesystem::path packPath(std::uint64_t sequence) const;
  void loadIndex() const;
  bool appendToPack(const std::string& digest, ndn::span<const std::uint8_t> bytes) const;
  void flushIndex() const;
  std::optional<std::vector<std::uint8_t>>
  readPacked(const std::string& digest, const Location& location) const;
  std::optional<std::vector<std::uint8_t>>
  readLegacy(const std::string& digest, std::uint64_t expectedBytes) const;

  std::filesystem::path m_root;
  mutable std::mutex m_mutex;
  mutable std::map<std::string, Location> m_index;
  mutable bool m_loaded = false;
  mutable int m_packFd = -1;
  mutable std::uint64_t m_packSequence = 0;
  mutable std::uint64_t m_packBytes = 0;
  mutable int m_indexFd = -1;
  mutable std::string m_pendingIndex;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_MATERIAL_FRAGMENT_CACHE_HPP
