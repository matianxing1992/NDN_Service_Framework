// Spec273 T23a: host-resident module descriptor and registry.
//
// One read-only mapping per (module id, digest) is shared by every lease in the
// process (the ranks of one Provider), the digest and size are verified before
// mapping, and the mapping is released only after the last lease drains.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/host-module.hpp"

#include <boost/test/unit_test.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace ndnsf::di;

namespace {

std::string
digestOf(const std::vector<std::uint8_t>& bytes)
{
  // Table digest is validated as sha256:<64 hex>; the registry verifies the real
  // bytes, so the test needs a genuine digest of its file.
  const auto path = std::filesystem::temp_directory_path() / "spec273-host-module-digest.bin";
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  const auto command = std::string("sha256sum ") + path.string() + " | cut -d' ' -f1";
  FILE* pipe = ::popen(command.c_str(), "r");
  BOOST_REQUIRE(pipe != nullptr);
  char buffer[65] = {0};
  BOOST_REQUIRE(::fgets(buffer, sizeof(buffer), pipe) != nullptr);
  ::pclose(pipe);
  std::filesystem::remove(path);
  return "sha256:" + std::string(buffer, 64);
}

class ScratchRoot
{
public:
  ScratchRoot()
  {
    std::string templ = (std::filesystem::temp_directory_path() /
                         "spec273-host-module-XXXXXX").string();
    std::vector<char> buffer(templ.begin(), templ.end());
    buffer.push_back('\0');
    const char* created = ::mkdtemp(buffer.data());
    BOOST_REQUIRE(created != nullptr);
    m_path = created;
  }
  ~ScratchRoot()
  {
    std::error_code error;
    std::filesystem::remove_all(m_path, error);
  }
  ScratchRoot(const ScratchRoot&) = delete;
  ScratchRoot& operator=(const ScratchRoot&) = delete;
  const std::filesystem::path& path() const { return m_path; }

private:
  std::filesystem::path m_path;
};

NativeHostModuleDescriptor
descriptor(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes)
{
  NativeHostModuleDescriptor value;
  value.moduleId = "deepseek.engram.l1";
  value.tableDigest = digestOf(bytes);
  BOOST_REQUIRE_EQUAL(bytes.size() % 256, 0u);
  value.rowCount = bytes.size() / 256;
  value.rowBytes = 256;
  value.layoutDigest = "sha256:" + std::string(64, 'c');
  value.sourceRevision = "rev-1";
  value.objectIds = {"object-1", "object-2"};
  value.checksum = digestOf(bytes);
  value.fileBytes = bytes.size();
  value.byteOffset = 0;
  value.bytes = bytes.size();
  value.path = path;
  value.rowsPerTokenMax = 24;
  value.bytesPerTokenMax = 12288;
  value.hostRamBytes = bytes.size();
  value.verifyDigest = true;
  return value;
}

class RegistryReset
{
public:
  ~RegistryReset()
  {
    // Leases own their references; this is only a guard for early test aborts.
    BOOST_CHECK_EQUAL(NativeHostModuleRegistry::instance().mappingCount(), 0u);
  }
};

} // namespace

BOOST_TEST_GLOBAL_FIXTURE(RegistryReset);

BOOST_AUTO_TEST_SUITE(Spec273HostModule)

BOOST_AUTO_TEST_CASE(DescriptorRoundTripsAndValidates)
{
  ScratchRoot scratch;
  const auto path = scratch.path() / "table.bin";
  const std::vector<std::uint8_t> bytes(4096, 0x7a);
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  const auto value = descriptor(path, bytes);
  const auto wire = nativeHostModuleDescriptorJson(value);
  const auto decoded = nativeHostModuleDescriptorFromJson(wire);
  BOOST_CHECK_EQUAL(decoded.moduleId, value.moduleId);
  BOOST_CHECK_EQUAL(decoded.tableDigest, value.tableDigest);
  BOOST_CHECK_EQUAL(decoded.bytes, value.bytes);
  BOOST_CHECK_EQUAL(nativeHostModuleDescriptorJson(decoded), wire);

  auto badDigest = value;
  badDigest.tableDigest = "sha256:nothex";
  BOOST_CHECK_THROW(badDigest.validate(), std::invalid_argument);
  auto badScope = value;
  badScope.sharingScope = "cluster";
  BOOST_CHECK_THROW(badScope.validate(), std::invalid_argument);
  auto noBudget = value;
  noBudget.bytesPerTokenMax = 0;
  BOOST_CHECK_THROW(noBudget.validate(), std::invalid_argument);
  auto tooSmall = value;
  tooSmall.hostRamBytes = value.bytes - 1;
  BOOST_CHECK_THROW(tooSmall.validate(), std::invalid_argument);
  std::string unknownKey = wire;
  const auto position = unknownKey.find("\"moduleId\"");
  BOOST_REQUIRE(position != std::string::npos);
  unknownKey.insert(position, "\"unknown\":1,");
  BOOST_CHECK_THROW(nativeHostModuleDescriptorFromJson(unknownKey), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(EqualModulesShareOneReadOnlyMapping)
{
  ScratchRoot scratch;
  const auto path = scratch.path() / "table.bin";
  const std::vector<std::uint8_t> bytes(8192, 0x11);
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  const auto value = descriptor(path, bytes);
  auto& registry = NativeHostModuleRegistry::instance();
  const auto before = registry.mappingCount();
  {
    auto first = registry.acquire(value);
    auto second = registry.acquire(value);
    BOOST_CHECK_EQUAL(first.size(), bytes.size());
    BOOST_CHECK_EQUAL(first.data(), second.data());
    BOOST_CHECK_EQUAL(first.mappingId(), second.mappingId());
    BOOST_CHECK_EQUAL(registry.mappingCount(), before + 1);
    BOOST_CHECK_EQUAL(registry.mappedBytes(), bytes.size());
    BOOST_CHECK_EQUAL(static_cast<char>(first.data()[0]), 0x11);
    first.release();
    BOOST_CHECK_EQUAL(registry.mappingCount(), before + 1);  // second still holds it
    BOOST_CHECK_EQUAL(static_cast<char>(second.data()[7]), 0x11);
  }
  BOOST_CHECK_EQUAL(registry.mappingCount(), before);
  BOOST_CHECK_EQUAL(registry.mappedBytes(), 0u);
}

BOOST_AUTO_TEST_CASE(BadFilesAndDigestsFailBeforeMapping)
{
  ScratchRoot scratch;
  const auto path = scratch.path() / "table.bin";
  const std::vector<std::uint8_t> bytes(1024, 0x22);
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  auto& registry = NativeHostModuleRegistry::instance();
  const auto before = registry.mappingCount();

  auto wrongDigest = descriptor(path, bytes);
  wrongDigest.tableDigest = "sha256:" + std::string(64, 'a');
  BOOST_CHECK_THROW(registry.acquire(wrongDigest), std::invalid_argument);
  BOOST_CHECK_EQUAL(registry.mappingCount(), before);

  auto wrongSize = descriptor(path, bytes);
  wrongSize.bytes = bytes.size() + 1;
  BOOST_CHECK_THROW(registry.acquire(wrongSize), std::invalid_argument);
  BOOST_CHECK_EQUAL(registry.mappingCount(), before);

  auto missing = descriptor(path, bytes);
  missing.path = scratch.path() / "missing.bin";
  BOOST_CHECK_THROW(registry.acquire(missing), std::invalid_argument);
  BOOST_CHECK_EQUAL(registry.mappingCount(), before);

  // Explicitly disabling verification maps the bytes without the digest check;
  // the flag is the only way to skip it and is part of the descriptor identity.
  auto unverified = descriptor(path, bytes);
  unverified.verifyDigest = false;
  unverified.tableDigest = wrongDigest.tableDigest;
  auto lease = registry.acquire(unverified);
  BOOST_CHECK_EQUAL(lease.size(), bytes.size());
  lease.release();
  BOOST_CHECK_EQUAL(registry.mappingCount(), before);
}


BOOST_AUTO_TEST_CASE(DescriptorIdentityIsStrict)
{
  ScratchRoot scratch;
  const auto path = scratch.path() / "table.bin";
  const std::vector<std::uint8_t> bytes(512, 0x33);
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  const auto value = descriptor(path, bytes);

  auto badQuant = value;
  badQuant.quant = "fp4-e2m1x1x32-ue8m0";
  BOOST_CHECK_THROW(badQuant.validate(), std::invalid_argument);
  auto badLayout = value;
  badLayout.layoutDigest = "sha256:short";
  BOOST_CHECK_THROW(badLayout.validate(), std::invalid_argument);
  auto badChecksum = value;
  badChecksum.checksum = "not-a-digest";
  BOOST_CHECK_THROW(badChecksum.validate(), std::invalid_argument);
  auto badMode = value;
  badMode.mode = "device-copy";
  BOOST_CHECK_THROW(badMode.validate(), std::invalid_argument);
  auto duplicateObjects = value;
  duplicateObjects.objectIds = {"object-1", "object-1"};
  BOOST_CHECK_THROW(duplicateObjects.validate(), std::invalid_argument);
  auto wrongBytes = value;
  wrongBytes.bytes = value.bytes + 1;
  BOOST_CHECK_THROW(wrongBytes.validate(), std::invalid_argument);
  auto wrongRows = value;
  wrongRows.rowCount = value.rowCount + 1;
  BOOST_CHECK_THROW(wrongRows.validate(), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(ReplacedPathInodeIsNotSharedUnderTheSameIdentity)
{
  ScratchRoot scratch;
  const auto path = scratch.path() / "table.bin";
  const std::vector<std::uint8_t> bytes(512, 0x44);
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  const auto value = descriptor(path, bytes);
  auto& registry = NativeHostModuleRegistry::instance();
  const auto before = registry.mappingCount();
  {
    auto lease = registry.acquire(value);
    // Replace the path with a byte-identical file that has a different inode.
    const auto replacement = scratch.path() / "table.replacement";
    {
      std::ofstream stream(replacement, std::ios::binary | std::ios::trunc);
      stream.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
    }
    std::filesystem::rename(replacement, path);
    BOOST_CHECK_EXCEPTION(registry.acquire(value), std::invalid_argument,
                          [](const std::exception& error) {
                            return std::string(error.what()).find("another inode") !=
                                   std::string::npos;
                          });
    lease.release();
  }
  BOOST_CHECK_EQUAL(registry.mappingCount(), before);
  // After the mapping drains, the replacement inode may be mapped afresh.
  auto replacementLease = registry.acquire(value);
  BOOST_CHECK_EQUAL(replacementLease.size(), bytes.size());
  replacementLease.release();
  BOOST_CHECK_EQUAL(registry.mappingCount(), before);
}


BOOST_AUTO_TEST_CASE(TableRangeInsideALargerObjectIsMapped)
{
  ScratchRoot scratch;
  const auto path = scratch.path() / "object.bin";
  std::vector<std::uint8_t> bytes(8192, 0x00);
  for (std::size_t index = 0; index < bytes.size(); ++index)
    bytes.at(index) = static_cast<std::uint8_t>(index % 251);
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  auto value = descriptor(path, bytes);
  value.fileBytes = bytes.size();
  value.byteOffset = 4096;
  value.bytes = 512;
  value.rowCount = 2;
  value.rowBytes = 256;
  auto opened = NativeHostModuleRegistry::instance().acquire(value);
  // The same sealed identity with another range of the same inode is not a cache
  // hit and must not return the previous address.
  auto otherRange = value;
  otherRange.byteOffset = 0;
  BOOST_CHECK_EXCEPTION(NativeHostModuleRegistry::instance().acquire(otherRange),
                        std::invalid_argument,
                        [](const std::exception& error) {
                          return std::string(error.what()).find("another byte range") !=
                                 std::string::npos;
                        });
  BOOST_REQUIRE_EQUAL(opened.size(), 512u);
  for (std::size_t index = 0; index < 512; ++index)
    BOOST_CHECK_EQUAL(opened.data()[index], bytes.at(4096 + index));
  opened.release();

  // The range may not exceed the object file.
  auto tooFar = value;
  tooFar.byteOffset = 8192;
  BOOST_CHECK_THROW(NativeHostModuleRegistry::instance().acquire(tooFar),
                    std::invalid_argument);
  // A file smaller than the range is rejected before mapping.
  auto tooLarge = value;
  tooLarge.fileBytes = 4096;
  BOOST_CHECK_THROW(NativeHostModuleRegistry::instance().acquire(tooLarge),
                    std::invalid_argument);
  // An unaligned offset is still served through the page-aligned mapping.
  auto unaligned = value;
  unaligned.byteOffset = 100;
  unaligned.bytes = 256;
  unaligned.rowCount = 1;
  auto lease = NativeHostModuleRegistry::instance().acquire(unaligned);
  BOOST_CHECK_EQUAL(lease.data()[0], bytes.at(100));
  lease.release();
}


BOOST_AUTO_TEST_CASE(HostGatherReadsOnlyDeclaredRowsAndCountsThem)
{
  ScratchRoot scratch;
  const auto path = scratch.path() / "engram-table.bin";
  std::vector<std::uint8_t> bytes(24 * 6336);
  for (std::size_t index = 0; index < bytes.size(); ++index)
    bytes[index] = static_cast<std::uint8_t>(index % 251);
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  auto value = descriptor(path, bytes);
  value.bytesPerTokenMax = 24 * 6336;
  auto lease = NativeHostModuleRegistry::instance().acquire(value);
  std::vector<std::uint8_t> gathered;
  lease.gatherRows({0, 23, 5}, 6336, gathered);
  BOOST_REQUIRE_EQUAL(gathered.size(), 3u * 6336);
  BOOST_CHECK(std::equal(gathered.begin(), gathered.begin() + 6336, bytes.begin()));
  BOOST_CHECK(std::equal(gathered.begin() + 6336, gathered.begin() + 2 * 6336,
                         bytes.begin() + 23 * 6336));
  BOOST_CHECK(std::equal(gathered.begin() + 2 * 6336, gathered.end(),
                         bytes.begin() + 5 * 6336));
  BOOST_CHECK_EQUAL(lease.rowsRead(), 3u);
  BOOST_CHECK_EQUAL(lease.bytesRead(), 3u * 6336);
  const auto rowsBefore = lease.rowsRead();
  const auto bytesBefore = lease.bytesRead();
  BOOST_CHECK_THROW(lease.gatherRows({24}, 6336, gathered), std::invalid_argument);
  BOOST_CHECK_THROW(lease.gatherRows({0}, 6335, gathered), std::invalid_argument);
  BOOST_CHECK_EQUAL(lease.rowsRead(), rowsBefore);
  BOOST_CHECK_EQUAL(lease.bytesRead(), bytesBefore);
  // The frozen C13 per-token bounds are enforced on every gather.
  std::vector<std::uint64_t> tooManyRows(25, 0);
  BOOST_CHECK_THROW(lease.gatherRows(tooManyRows, 6336, gathered), std::invalid_argument);
  auto tightBytes = value;
  tightBytes.bytesPerTokenMax = 10000;
  auto tightLease = NativeHostModuleRegistry::instance().acquire(tightBytes);
  BOOST_CHECK_NO_THROW(tightLease.gatherRows({0}, 6336, gathered));
  BOOST_CHECK_THROW(tightLease.gatherRows({0, 1}, 6336, gathered), std::invalid_argument);
  tightLease.release();
  lease.release();
}


BOOST_AUTO_TEST_CASE(LeaseMoveKeepsGatherMetering)
{
  ScratchRoot scratch;
  const auto path = scratch.path() / "move.bin";
  const std::vector<std::uint8_t> bytes(4096, 0x31);
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  auto lease = NativeHostModuleRegistry::instance().acquire(descriptor(path, bytes));
  std::vector<std::uint8_t> out;
  lease.gatherRows({0, 1}, 256, out);
  BOOST_REQUIRE_EQUAL(lease.rowsRead(), 2u);
  BOOST_REQUIRE_GT(lease.bytesRead(), 0u);
  const auto rows = lease.rowsRead();
  const auto gathered = lease.bytesRead();

  NativeHostModuleLease moved(std::move(lease));
  BOOST_CHECK_EQUAL(moved.rowsRead(), rows);
  BOOST_CHECK_EQUAL(moved.bytesRead(), gathered);
  moved.gatherRows({2, 3}, 256, out);
  BOOST_CHECK_EQUAL(moved.rowsRead(), rows + 2);
  BOOST_CHECK_GT(moved.bytesRead(), gathered);

  NativeHostModuleLease assigned = NativeHostModuleRegistry::instance().acquire(
    descriptor(path, bytes));
  assigned = std::move(moved);
  BOOST_CHECK_EQUAL(assigned.rowsRead(), rows + 2);
  BOOST_CHECK_EQUAL(assigned.bytesRead(), moved.bytesRead());
  assigned.release();
}

BOOST_AUTO_TEST_CASE(VerifyingAcquireCannotInheritAnUnverifiedMapping)
{
  ScratchRoot scratch;
  const auto path = scratch.path() / "verify.bin";
  const std::vector<std::uint8_t> bytes(4096, 0x52);
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  auto unverified = descriptor(path, bytes);
  unverified.verifyDigest = false;
  unverified.moduleId = "deepseek.engram.shared";
  unverified.tableDigest = "sha256:" + std::string(64, 'a');
  auto first = NativeHostModuleRegistry::instance().acquire(unverified);

  auto verifying = unverified;
  verifying.verifyDigest = true;
  // The cache hit must re-hash the mapped file instead of trusting the earlier
  // unverified acquire.
  BOOST_CHECK_THROW(NativeHostModuleRegistry::instance().acquire(verifying),
                    std::invalid_argument);
  first.release();
}

BOOST_AUTO_TEST_SUITE_END()
