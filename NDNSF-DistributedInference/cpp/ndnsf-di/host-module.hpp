#ifndef NDNSF_DI_HOST_MODULE_HPP
#define NDNSF_DI_HOST_MODULE_HPP

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ndnsf::di {

/** Declared host-resident weight module (C13), for example an Engram table.
 *
 * The module is a read-only mapping owned by the Provider process. Multiple
 * ranks of one node acquire the same module id and digest; the registry keeps
 * one mapping per distinct (id, digest) so the physical pages are shared.
 */
struct NativeHostModuleDescriptor
{
  std::string moduleId;
  /** sha256 of the full module bytes (streamed at acquire). */
  std::string tableDigest;
  /** Decoded table identity fields of the C13 host-module object. */
  std::string quant = "fp8-e4m3x1x32-ue8m0";
  std::uint64_t rowCount = 0;
  std::uint64_t rowBytes = 0;
  std::string layoutDigest;
  std::string sourceRevision;
  /** Publication object ids that carry this table's packed bytes/scales. */
  std::vector<std::string> objectIds;
  /** File/tables checksum recorded by the installer. */
  std::string checksum;
  /** Only the read-only host mmap mode is admitted. */
  std::string mode = "host-readonly-mmap";
  /** Total size of the object file that holds this table (0 means `bytes`). */
  std::uint64_t fileBytes = 0;
  /** Byte offset of the table range inside the object file. */
  std::uint64_t byteOffset = 0;
  /** Length of the mapped table range. */
  std::uint64_t bytes = 0;
  std::filesystem::path path;
  /** `provider-process` or `node-shared-readonly`. */
  std::string sharingScope = "node-shared-readonly";
  /** Per-token gather bounds enforced by the caller. */
  std::uint64_t rowsPerTokenMax = 0;
  std::uint64_t bytesPerTokenMax = 0;
  /** Memory/env budget projection. */
  std::uint64_t hostRamBytes = 0;
  /** Verify the digest while mapping (costly for very large tables). */
  bool verifyDigest = true;

  /** Validate identifiers, digest shape and scope. Throws std::invalid_argument. */
  void validate() const;
};

std::string
nativeHostModuleDescriptorJson(const NativeHostModuleDescriptor& descriptor);

NativeHostModuleDescriptor
nativeHostModuleDescriptorFromJson(const std::string& json);

/** Read-only mapping of one host module with an explicit reference count. */
class NativeHostModuleLease
{
public:
  NativeHostModuleLease() = default;
  ~NativeHostModuleLease();
  NativeHostModuleLease(NativeHostModuleLease&&) noexcept;
  NativeHostModuleLease& operator=(NativeHostModuleLease&&) noexcept;
  NativeHostModuleLease(const NativeHostModuleLease&) = delete;
  NativeHostModuleLease& operator=(const NativeHostModuleLease&) = delete;

  const NativeHostModuleDescriptor& descriptor() const noexcept { return m_descriptor; }
  /** Base pointer of the read-only mapping (never null for a valid lease). */
  const std::uint8_t* data() const noexcept { return m_data; }
  std::uint64_t size() const noexcept { return m_descriptor.bytes; }
  /** Shared mapping identity; equal for leases that share physical pages. */
  std::uint64_t mappingId() const noexcept { return m_mappingId; }
  std::uint64_t references() const noexcept { return m_references; }
  /** Rows gathered by this lease so far (C13 host-gather metering). */
  std::uint64_t rowsRead() const noexcept { return m_rowsRead; }
  /** Bytes gathered by this lease so far. */
  std::uint64_t bytesRead() const noexcept { return m_bytesRead; }
  /** Gather declared rows (row-major, rowBytes each) into `out`; only the
   *  requested rows are touched and every row is bounds-checked before use. */
  void gatherRows(const std::vector<std::uint64_t>& rows, std::uint64_t rowBytes,
                  std::vector<std::uint8_t>& out);

  void release();

private:
  friend class NativeHostModuleRegistry;
  NativeHostModuleDescriptor m_descriptor;
  const std::uint8_t* m_data = nullptr;
  std::uint64_t m_mappingId = 0;
  std::uint64_t m_references = 0;
  bool m_active = false;
  std::uint64_t m_rowsRead = 0;
  std::uint64_t m_bytesRead = 0;
};

/** Process-wide registry of read-only host module mappings.
 *
 * `acquire` returns a lease that shares the mapping of an equal
 * (moduleId, tableDigest) descriptor, including across ranks of one Provider.
 * `release` drops one reference and unmaps only when the last lease drains.
 */
class NativeHostModuleRegistry
{
public:
  static NativeHostModuleRegistry& instance();

  NativeHostModuleLease acquire(const NativeHostModuleDescriptor& descriptor);
  /** Number of live mappings (diagnostics/tests). */
  std::size_t mappingCount() const;
  /** Total bytes currently mapped (diagnostics/tests). */
  std::uint64_t mappedBytes() const;

  NativeHostModuleRegistry(const NativeHostModuleRegistry&) = delete;
  NativeHostModuleRegistry& operator=(const NativeHostModuleRegistry&) = delete;

private:
  NativeHostModuleRegistry() = default;
  ~NativeHostModuleRegistry();
  friend class NativeHostModuleLease;

  struct Mapping
  {
    const std::uint8_t* data = nullptr;
    /** Base/length handed to munmap (page-aligned range). */
    const std::uint8_t* mappingBase = nullptr;
    std::uint64_t mappingLength = 0;
    std::uint64_t references = 0;
    std::uint64_t bytes = 0;
    std::uint64_t mappingId = 0;
    // Identity of the mapped inode; a replaced file with another inode is never
    // silently shared under the same module identity.
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::uint64_t byteOffset = 0;
    std::uint64_t rangeBytes = 0;
    /** True once sha256Descriptor matched this range for a verifying acquire. */
    bool digestVerified = false;
  };
  std::map<std::pair<std::string, std::string>, Mapping> m_mappings;
  std::uint64_t m_nextMappingId = 1;
  mutable std::mutex m_mutex;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_HOST_MODULE_HPP
