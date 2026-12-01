// Spec273 T10a (C11): multi-publication manifest contract.
//
// Covers the pure manifest layer that precedes the publication runtime:
// canonical encoding, digest stability, part/coverage/budget invariants,
// decode rejection of malformed or non-canonical input, and the per-role
// part selection used by T12's assignment-scoped reads.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-capability.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-multi-publication.hpp"

#include <boost/test/unit_test.hpp>

#include <ndn-cxx/data.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace ndnsf::di;

namespace {

std::string
digest(char filler)
{
  return "sha256:" + std::string(64, filler);
}

NativeStoredModelPart
makePart(std::size_t index, const std::string& cover, std::uint64_t bytes = 1000)
{
  NativeStoredModelPart part;
  part.partId = std::to_string(index);
  part.root = ndn::Name("/ndnsf/spec273/model/part-" + std::to_string(index));
  part.manifest = ndn::Name("/ndnsf/spec273/model/part-" + std::to_string(index) + "/manifest");
  part.rootWireDigest = digest('a');
  part.catalogDigest = digest('b');
  part.materialBytes = bytes;
  part.objectCount = 2;
  part.bundleBytes = 64 * 1024;
  part.covers.push_back(cover);
  return part;
}

NativeStoredModelManifest
makeManifest()
{
  NativeStoredModelManifest manifest;
  manifest.modelDigest = digest('1');
  manifest.canonicalGraphDigest = digest('2');
  manifest.initializerDigest = digest('3');
  manifest.producer = ndn::Name("/ndnsf");
  manifest.sourceRevision = "spec273-fixture";
  manifest.parts.push_back(makePart(1, "role:/deepseek/spec273/pipeline/stage/0"));
  manifest.parts.push_back(makePart(2, "role:/deepseek/spec273/pipeline/stage/1"));
  return manifest;
}

void
expectFailure(const NativeStoredModelManifest& manifest, const std::string& codeFragment)
{
  BOOST_CHECK_EXCEPTION(nativeValidateStoredModelManifest(manifest),
                        StoredModelManifestError,
                        [&codeFragment](const StoredModelManifestError& error) {
                          return std::string(error.what()).find(codeFragment) !=
                            std::string::npos;
                        });
}


/** In-memory stand-in for Repo's original-packet store used by the meta-part
 *  publish/load cases. A real Repo restart is covered by T11. */
class MemoryRepository
{
public:
  NativeStoredModelPacketIo
  io()
  {
    NativeStoredModelPacketIo port;
    port.requireCurrent = [] {};
    port.commit = [this] (NativeStoredModelPacketIo::PacketWires wires,
                          const std::string&) {
      for (auto& wire : wires) {
        const ndn::Data packet{ndn::Block(ndn::span<const std::uint8_t>(
          wire.data(), wire.size()))};
        m_wires[packet.getName().toUri(ndn::name::UriFormat::CANONICAL)] = wire;
      }
    };
    port.requireCommitted = [this] (const ndn::Name& name, const std::string& digest,
                                    std::uint64_t bytes) {
      const auto found = m_wires.find(name.toUri(ndn::name::UriFormat::CANONICAL));
      if (found == m_wires.end())
        throw std::runtime_error("committed packet is missing: " + name.toUri());
      BOOST_REQUIRE_EQUAL(found->second.size(), bytes);
      BOOST_REQUIRE_EQUAL(nativePlanningDigest(found->second.data(), found->second.size()),
                          digest);
    };
    port.fetch = [this] (const std::vector<ndn::Name>& names) {
      NativeStoredModelPacketIo::PacketWires result;
      for (const auto& name : names) {
        const auto found = m_wires.find(name.toUri(ndn::name::UriFormat::CANONICAL));
        if (found == m_wires.end())
          throw std::runtime_error("memory repository packet is missing: " + name.toUri());
        result.push_back(found->second);
      }
      return result;
    };
    return port;
  }

  std::size_t size() const { return m_wires.size(); }

private:
  std::map<std::string, std::vector<std::uint8_t>> m_wires;
};


NativeStoredModelIndexedObject
indexedObject(const std::string& name)
{
  NativeStoredModelIndexedObject indexed;
  indexed.object.name = ndn::Name(name);
  indexed.object.plaintextBytes = 64;
  indexed.object.ciphertextBytes = 64 + 28;
  indexed.object.plaintextDigest = digest('c');
  indexed.object.ciphertextDigest = digest('d');
  indexed.segmentBytes = 4096;
  return indexed;
}

NativeModelObjectKeyIndexV2
makeKeyIndexV2()
{
  NativeModelObjectKeyIndexV2 index;
  const std::string first = "/ndnsf/spec273/model/part-1/object-a";
  const std::string second = "/ndnsf/spec273/model/part-2/object-b";
  index.v1.storedObjectsByName.emplace(first, indexedObject(first));
  index.v1.storedObjectsByName.emplace(second, indexedObject(second));
  index.rootWireDigestByPartId.emplace("1", digest('a'));
  index.rootWireDigestByPartId.emplace("2", digest('b'));
  index.partByObjectName.emplace(first, NativeModelObjectPartBinding{"1", digest('a')});
  index.partByObjectName.emplace(second, NativeModelObjectPartBinding{"2", digest('b')});
  return index;
}


class ScratchRoot
{
public:
  ScratchRoot()
  {
    std::string templ = (std::filesystem::temp_directory_path() / "spec273-journal-XXXXXX").string();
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

template <typename Repository>
NativeStoredModelPublication
publishWeightPart(ndn::KeyChain& keys, Repository& repository, const std::string& partId,
                  const std::string& modelDigest = digest('1'))
{
  const auto io = repository.io();
  std::uint64_t emitted = 0;
  const std::vector<std::string> ids = {"part-catalog", "part-manifest"};
  return nativePublishStoredModel(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/part-" + partId), modelDigest,
    "part-catalog", "part-manifest", [&] () -> std::optional<NativeStoredModelInput> {
      if (emitted >= ids.size())
        return std::nullopt;
      NativeStoredModelInput input;
      input.id = ids.at(emitted++);
      const std::string payload = "part payload " + partId;
      input.plaintext.assign(payload.begin(), payload.end());
      return input;
    }, io);
}


/** Disk-backed stand-in for Repo's original-packet store. Each committed packet
 *  becomes one file keyed by the canonical Data Name, so a fresh instance can
 *  only serve what was actually persisted (the property a Repo restart
 *  exposes). */
class DiskRepository
{
public:
  explicit DiskRepository(std::filesystem::path root)
    : m_root(std::move(root))
  {
    std::error_code error;
    std::filesystem::create_directories(m_root, error);
    BOOST_REQUIRE(!error);
  }

  NativeStoredModelPacketIo
  io()
  {
    NativeStoredModelPacketIo port;
    port.requireCurrent = [] {};
    port.commit = [this] (NativeStoredModelPacketIo::PacketWires wires,
                          const std::string&) {
      for (auto& wire : wires) {
        const ndn::Data packet{ndn::Block(ndn::span<const std::uint8_t>(
          wire.data(), wire.size()))};
        const auto path = pathFor(packet.getName());
        if (std::filesystem::is_regular_file(path)) {
          std::ifstream existing(path, std::ios::binary);
          const std::string current((std::istreambuf_iterator<char>(existing)),
                                     std::istreambuf_iterator<char>());
          BOOST_REQUIRE(current.size() == wire.size());
          BOOST_REQUIRE(std::equal(current.begin(), current.end(), wire.begin()));
        }
        else {
          std::ofstream stream(path, std::ios::binary | std::ios::trunc);
          stream.write(reinterpret_cast<const char*>(wire.data()),
                       static_cast<std::streamsize>(wire.size()));
        }
      }
    };
    port.requireCommitted = [this] (const ndn::Name& name, const std::string& digest,
                                    std::uint64_t bytes) {
      const auto path = pathFor(name);
      if (!std::filesystem::is_regular_file(path))
        throw std::runtime_error("committed packet is missing: " + name.toUri());
      std::ifstream stream(path, std::ios::binary);
      const std::vector<std::uint8_t> wire((std::istreambuf_iterator<char>(stream)),
                                           std::istreambuf_iterator<char>());
      BOOST_REQUIRE_EQUAL(wire.size(), bytes);
      BOOST_REQUIRE_EQUAL(nativePlanningDigest(wire.data(), wire.size()), digest);
    };
    port.requireCommitted = [this] (const ndn::Name& name, const std::string& digest,
                                    std::uint64_t bytes) {
      const auto path = pathFor(name);
      if (!std::filesystem::is_regular_file(path))
        throw std::runtime_error("committed packet is missing: " + name.toUri());
      std::ifstream stream(path, std::ios::binary);
      const std::vector<std::uint8_t> wire((std::istreambuf_iterator<char>(stream)),
                                           std::istreambuf_iterator<char>());
      BOOST_REQUIRE_EQUAL(wire.size(), bytes);
      BOOST_REQUIRE_EQUAL(nativePlanningDigest(wire.data(), wire.size()), digest);
    };
    port.fetch = [this] (const std::vector<ndn::Name>& names) {
      NativeStoredModelPacketIo::PacketWires result;
      for (const auto& name : names) {
        const auto path = pathFor(name);
        if (!std::filesystem::is_regular_file(path))
          throw std::runtime_error("disk repository packet is missing: " + name.toUri());
        std::ifstream stream(path, std::ios::binary);
        result.emplace_back(std::istreambuf_iterator<char>(stream),
                            std::istreambuf_iterator<char>());
      }
      return result;
    };
    return port;
  }

  void removeWire(const ndn::Name& name)
  {
    std::error_code error;
    std::filesystem::remove(pathFor(name), error);
    BOOST_REQUIRE(!error);
  }

private:
  std::filesystem::path
  pathFor(const ndn::Name& name) const
  {
    const auto uri = name.toUri(ndn::name::UriFormat::CANONICAL);
    std::string encoded;
    encoded.reserve(uri.size() * 2);
    for (unsigned char c : uri) {
      const bool safe = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
      if (safe)
        encoded.push_back(static_cast<char>(c));
      else {
        static const char hex[] = "0123456789abcdef";
        encoded.push_back('%');
        encoded.push_back(hex[c >> 4]);
        encoded.push_back(hex[c & 0xF]);
      }
    }
    return m_root / encoded;
  }

  std::filesystem::path m_root;
};


} // namespace

BOOST_AUTO_TEST_SUITE(Spec273MultiPublication)

BOOST_AUTO_TEST_CASE(CanonicalEncodingRoundTripsAndIsStable)
{
  const auto manifest = makeManifest();
  const auto first = nativeEncodeStoredModelManifest(manifest);
  const auto second = nativeEncodeStoredModelManifest(manifest);
  BOOST_CHECK_EQUAL(first, second);
  BOOST_CHECK(first.find("\"schema\":\"ndnsf-di-publication-manifest-v1\"") !=
              std::string::npos);
  const auto decoded = nativeDecodeStoredModelManifest(first);
  BOOST_CHECK_EQUAL(decoded.parts.size(), 2u);
  BOOST_CHECK_EQUAL(decoded.parts.at(0).partId, "1");
  BOOST_CHECK_EQUAL(decoded.parts.at(1).root.toUri(),
                    "/ndnsf/spec273/model/part-2");
  BOOST_CHECK_EQUAL(nativeEncodeStoredModelManifest(decoded), first);
  BOOST_CHECK_EQUAL(nativeStoredModelManifestDigest(manifest),
                    nativeStoredModelManifestDigest(decoded));
  BOOST_CHECK(nativeStoredModelManifestDigest(manifest).compare(0, 7, "sha256:") == 0);
}

BOOST_AUTO_TEST_CASE(PartIdentifiersMustBeContiguousDecimalOnes)
{
  auto duplicate = makeManifest();
  duplicate.parts.at(1).partId = "1";
  expectFailure(duplicate, "DI_STORED_MANIFEST_PART_ID");

  auto metaListed = makeManifest();
  metaListed.parts.at(0).partId = "0";
  expectFailure(metaListed, "DI_STORED_MANIFEST_PART_ID");

  auto leadingZero = makeManifest();
  leadingZero.parts.at(0).partId = "01";
  expectFailure(leadingZero, "DI_STORED_MANIFEST_PART_ID");

  auto gap = makeManifest();
  gap.parts.at(1).partId = "3";
  expectFailure(gap, "DI_STORED_MANIFEST_PART_ID");
}

BOOST_AUTO_TEST_CASE(CoverageMustBeDisjointAndNonEmpty)
{
  auto overlap = makeManifest();
  overlap.parts.at(1).covers = overlap.parts.at(0).covers;
  expectFailure(overlap, "DI_STORED_MANIFEST_PART_COVERAGE");

  auto emptyCover = makeManifest();
  emptyCover.parts.at(0).covers.clear();
  expectFailure(emptyCover, "DI_STORED_MANIFEST_PART_COVERAGE");

  auto emptyEntry = makeManifest();
  emptyEntry.parts.at(0).covers.push_back("");
  expectFailure(emptyEntry, "DI_STORED_MANIFEST_PART_COVERAGE");
}

BOOST_AUTO_TEST_CASE(PartBudgetsAreEnforced)
{
  auto tooLarge = makeManifest();
  tooLarge.parts.at(0).materialBytes = STORED_MODEL_PART_MATERIAL_LIMIT + 1;
  expectFailure(tooLarge, "DI_STORED_MANIFEST_PART_BUDGET");

  auto noObjects = makeManifest();
  noObjects.parts.at(0).objectCount = 0;
  expectFailure(noObjects, "DI_STORED_MANIFEST_PART_OBJECTS");

  auto tooManyObjects = makeManifest();
  tooManyObjects.parts.at(0).objectCount = STORED_MODEL_PART_OBJECT_LIMIT + 1;
  expectFailure(tooManyObjects, "DI_STORED_MANIFEST_PART_OBJECTS");

  auto tooBigBundle = makeManifest();
  tooBigBundle.parts.at(0).bundleBytes = STORED_MODEL_PART_BUNDLE_LIMIT + 1;
  expectFailure(tooBigBundle, "DI_STORED_MANIFEST_PART_BUNDLE");
}

BOOST_AUTO_TEST_CASE(DigestsAndModelKeyMustBePresent)
{
  auto badDigest = makeManifest();
  badDigest.modelDigest = "sha256:xyz";
  expectFailure(badDigest, "DI_STORED_MANIFEST_MODEL_DIGEST");

  auto emptyKey = makeManifest();
  emptyKey.sourceRevision.clear();
  expectFailure(emptyKey, "DI_STORED_MANIFEST_SOURCE_REVISION");

  auto emptyParts = makeManifest();
  emptyParts.parts.clear();
  expectFailure(emptyParts, "DI_STORED_MANIFEST_EMPTY");
}

BOOST_AUTO_TEST_CASE(DecodeRejectsUnknownFieldsAndOversizedInput)
{
  const auto wire = nativeEncodeStoredModelManifest(makeManifest());
  BOOST_CHECK_EXCEPTION(nativeDecodeStoredModelManifest(wire, 16),
                        StoredModelManifestError,
                        [](const StoredModelManifestError& error) {
                          return std::string(error.what()).find(
                                   "DI_STORED_MANIFEST_OVERSIZED") != std::string::npos;
                        });

  auto tampered = wire;
  const std::string needle = "\"sourceRevision\":";
  const auto position = tampered.find(needle);
  BOOST_REQUIRE(position != std::string::npos);
  tampered.insert(position, "\"unknown\":1,");
  BOOST_CHECK_EXCEPTION(nativeDecodeStoredModelManifest(tampered),
                        StoredModelManifestError,
                        [](const StoredModelManifestError& error) {
                          return std::string(error.what()).find(
                                   "DI_STORED_MANIFEST_UNKNOWN_FIELD") != std::string::npos;
                        });

  BOOST_CHECK_EXCEPTION(nativeDecodeStoredModelManifest("not json"),
                        StoredModelManifestError,
                        [](const StoredModelManifestError& error) {
                          return std::string(error.what()).find(
                                   "DI_STORED_MANIFEST_JSON") != std::string::npos;
                        });
}

BOOST_AUTO_TEST_CASE(RoleSelectionReadsOnlyItsParts)
{
  const auto manifest = makeManifest();
  const auto stage0 = nativeStoredModelPartsForRole(
    manifest, "role:/deepseek/spec273/pipeline/stage/0");
  BOOST_CHECK_EQUAL(stage0.size(), 1u);
  BOOST_CHECK_EQUAL(stage0.at(0), "1");

  const auto stage1 = nativeStoredModelPartsForRole(
    manifest, "role:/deepseek/spec273/pipeline/stage/1");
  BOOST_CHECK_EQUAL(stage1.size(), 1u);
  BOOST_CHECK_EQUAL(stage1.at(0), "2");

  BOOST_CHECK(nativeStoredModelPartsForRole(manifest, "/deepseek/unknown").empty());
  BOOST_CHECK(nativeStoredModelPartsForRole(manifest, "").empty());
}

BOOST_AUTO_TEST_CASE(SinglePartManifestStaysExplicit)
{
  auto manifest = makeManifest();
  manifest.parts.erase(manifest.parts.begin() + 1);
  const auto wire = nativeEncodeStoredModelManifest(manifest);
  const auto decoded = nativeDecodeStoredModelManifest(wire);
  BOOST_CHECK_EQUAL(decoded.parts.size(), 1u);
  BOOST_CHECK_EQUAL(decoded.parts.at(0).partId, "1");
  BOOST_CHECK(nativeStoredModelPartsForRole(
                decoded, "role:/deepseek/spec273/pipeline/stage/0").size() == 1);
}


BOOST_AUTO_TEST_CASE(MetaPartPublishesAndReopensTheManifest)
{
  const auto manifest = makeManifest();
  MemoryRepository repository;
  const auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto published = nativePublishStoredModelManifest(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/meta"), manifest, io);
  BOOST_CHECK_EQUAL(published.publication.objectCount, 2u);
  BOOST_CHECK_GT(published.publication.wireBytes, 0u);
  BOOST_CHECK_EQUAL(published.manifestDigest, nativeStoredModelManifestDigest(manifest));

  const auto reopened = nativeLoadStoredModelManifest(published.publication.handle, io);
  BOOST_CHECK_EQUAL(nativeEncodeStoredModelManifest(reopened),
                    nativeEncodeStoredModelManifest(manifest));
  BOOST_CHECK_EQUAL(reopened.parts.size(), 2u);
  BOOST_CHECK_EQUAL(nativeStoredModelManifestDigest(reopened), published.manifestDigest);
}

BOOST_AUTO_TEST_CASE(MetaPartRejectsAnInvalidManifestBeforePublication)
{
  auto manifest = makeManifest();
  manifest.parts.clear();
  MemoryRepository repository;
  const auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  BOOST_CHECK_THROW(nativePublishStoredModelManifest(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"),
                      ndn::Name("/ndnsf/spec273/publisher/model/meta"), manifest, io),
                    StoredModelManifestError);
  BOOST_CHECK_EQUAL(repository.size(), 0u);
}


BOOST_AUTO_TEST_CASE(LoadingRejectsAPublicationWithoutTheMetaShape)
{
  MemoryRepository repository;
  const auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  // A normal single-object publication is not a meta part: it has no catalog
  // object, so the manifest loader must reject it instead of guessing.
  std::uint64_t counter = 0;
  const std::vector<std::string> ids = {"meta-catalog", "plain-manifest", "publication-manifest"};
  const auto publication = nativePublishStoredModel(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/plain"), digest('5'), "meta-catalog",
    "plain-manifest", [&] () -> std::optional<NativeStoredModelInput> {
      if (counter >= ids.size())
        return std::nullopt;
      NativeStoredModelInput input;
      input.id = ids.at(counter++);
      const std::string payload = "not a meta part";
      input.plaintext.assign(payload.begin(), payload.end());
      return input;
    }, io);
  BOOST_CHECK_EQUAL(publication.objectCount, 3u);
  BOOST_CHECK_THROW(nativeLoadStoredModelManifest(publication.handle, io),
                    StoredModelManifestError);
}


BOOST_AUTO_TEST_CASE(ObjectKeyIndexV2BindsEveryObjectToADeclaredPart)
{
  const auto index = makeKeyIndexV2();
  BOOST_CHECK_NO_THROW(nativeValidateModelObjectKeyIndexV2(index));

  auto missing = index;
  missing.partByObjectName.erase(missing.partByObjectName.begin());
  BOOST_CHECK_THROW(nativeValidateModelObjectKeyIndexV2(missing), std::invalid_argument);

  auto mismatch = index;
  mismatch.partByObjectName.begin()->second.partRootWireDigest = digest('e');
  BOOST_CHECK_THROW(nativeValidateModelObjectKeyIndexV2(mismatch), std::invalid_argument);

  auto metaPart = index;
  {
    const auto root = metaPart.rootWireDigestByPartId.begin()->second;
    metaPart.rootWireDigestByPartId.clear();
    metaPart.rootWireDigestByPartId.emplace("0", root);
  }
  BOOST_CHECK_THROW(nativeValidateModelObjectKeyIndexV2(metaPart), std::invalid_argument);

  auto badDigest = index;
  badDigest.rootWireDigestByPartId.begin()->second = "sha256:short";
  BOOST_CHECK_THROW(nativeValidateModelObjectKeyIndexV2(badDigest), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ObjectKeyAssociatedDataV2CarriesThePartBinding)
{
  const auto index = makeKeyIndexV2();
  const auto& name = index.partByObjectName.begin()->first;
  const auto& binding = index.partByObjectName.begin()->second;
  const auto& object = index.v1.storedObjectsByName.at(name);
  NativeStoredModelReference publication;
  publication.producer = ndn::Name("/ndnsf/spec273/publisher");
  publication.repository = ndn::Name("/ndnsf/spec273/repo");
  publication.rootName = ndn::Name("/ndnsf/spec273/publisher/model/part-1/root");
  publication.rootWireDigest = digest('a');
  const NativeJson context{{"request", "req-1"}};
  const auto aad = nativeStoredModelObjectKeyAssociatedDataV2(
    context, publication, binding, object, ndn::Name("/ndnsf/spec273/hint"));
  BOOST_CHECK_EQUAL(aad.at("schema").get<std::string>(),
                    "ndnsf-di-stored-model-object-key-aad-v2");
  BOOST_CHECK_EQUAL(aad.at("part").at("partId").get<std::string>(), binding.partId);
  BOOST_CHECK_EQUAL(aad.at("part").at("rootWireDigest").get<std::string>(),
                    binding.partRootWireDigest);
  // The same object under another part produces a different AAD.
  auto other = binding;
  other.partId = "2";
  other.partRootWireDigest = digest('b');
  BOOST_CHECK(nativeCanonicalJson(aad) != nativeCanonicalJson(
    nativeStoredModelObjectKeyAssociatedDataV2(
      context, publication, other, object, ndn::Name("/ndnsf/spec273/hint"))));
}


BOOST_AUTO_TEST_CASE(JournalRecordsPartsAndCommitsMetaLast)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "journal.json";
  const auto manifest = makeManifest();
  MemoryRepository repository;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto part1 = publishWeightPart(keys, repository, "1");
  const auto part2 = publishWeightPart(keys, repository, "2");
  BOOST_REQUIRE_EQUAL(part1.objectCount, 2u);
  BOOST_REQUIRE_EQUAL(part2.objectCount, 2u);

  auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
  BOOST_CHECK(!journal.hasPart("1"));
  BOOST_CHECK(!journal.readyForMeta());
  // Meta may not be committed before the weight parts are durable.
  NativeStoredModelReference metaReference(part1.handle);
  BOOST_CHECK_THROW(journal.commitMeta(metaReference), StoredModelManifestError);

  journal.record("1", part1);
  BOOST_CHECK(journal.hasPart("1"));
  BOOST_CHECK(!journal.hasPart("2"));
  BOOST_CHECK_THROW(journal.record("1", part1), StoredModelManifestError);
  BOOST_CHECK_THROW(journal.record("3", part2), StoredModelManifestError);

  journal.record("2", part2);
  BOOST_CHECK(journal.readyForMeta());
  BOOST_CHECK_THROW(journal.record("1", part1), StoredModelManifestError);

  // A fresh instance resumes from the durable journal and keeps the meta gate.
  auto resumed = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
  BOOST_CHECK(resumed.hasPart("1"));
  BOOST_CHECK(resumed.hasPart("2"));
  BOOST_CHECK(resumed.readyForMeta());
  BOOST_CHECK(!resumed.metaCommitted());
  resumed.commitMeta(metaReference);
  BOOST_CHECK(resumed.metaCommitted());
  const auto reopened = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
  BOOST_CHECK(reopened.metaCommitted());
  BOOST_CHECK_EQUAL(reopened.parts().size(), 2u);
  BOOST_CHECK_EQUAL(reopened.meta()->rootWireDigest, metaReference.rootWireDigest);
}

BOOST_AUTO_TEST_CASE(JournalRejectsForeignOrCorruptState)
{
  ScratchRoot scratch;
  const auto path = scratch.path() / "journal.json";
  const auto manifest = makeManifest();
  MemoryRepository repository;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto part1 = publishWeightPart(keys, repository, "1");
  {
    auto journal = NativeStoredModelMultiPublicationJournal::open(path, manifest);
    journal.record("1", part1);
  }
  // Another model digest is a different journal.
  auto otherManifest = manifest;
  otherManifest.modelDigest = digest('9');
  BOOST_CHECK_THROW(NativeStoredModelMultiPublicationJournal::open(path, otherManifest),
                    StoredModelManifestError);

  // Corrupt payload is rejected rather than silently reset.
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << "{not a journal";
  }
  BOOST_CHECK_THROW(NativeStoredModelMultiPublicationJournal::open(path, manifest),
                    StoredModelManifestError);

  // A hand-written journal that commits meta before the weight parts is rejected.
  {
    const auto modelDigest = manifest.modelDigest;
    const auto payload =
      std::string("{\"schema\":\"ndnsf-di-multi-publication-journal-v2\",") +
      "\"modelDigest\":\"" + modelDigest + "\"," +
      "\"manifestDigest\":\"" + nativeStoredModelManifestDigest(manifest) + "\"," +
      "\"parts\":[]," +
      "\"meta\":{\"producer\":\"/ndnsf/spec273/publisher\"," +
      "\"repository\":\"/ndnsf/spec273/repo\"," +
      "\"rootName\":\"/ndnsf/spec273/publisher/model/part-1\"," +
      "\"rootWireDigest\":\"" + digest('a') + "\"}}";
    {
      std::ofstream stream(path, std::ios::binary | std::ios::trunc);
      stream << payload;
      stream.flush();
    }
    try {
      (void)NativeStoredModelMultiPublicationJournal::open(path, manifest);
      BOOST_FAIL("expected a meta-early journal rejection");
    }
    catch (const StoredModelManifestError& error) {
      BOOST_TEST_MESSAGE("meta-early error: " << error.what());
      BOOST_CHECK(std::string(error.what()).find("DI_STORED_JOURNAL_META_EARLY") !=
                  std::string::npos);
    }
  }
  // The schema itself must be the v2 journal.
  BOOST_CHECK_THROW(NativeStoredModelMultiPublicationJournal::open(path, manifest),
                    StoredModelManifestError);
}


BOOST_AUTO_TEST_CASE(MultiPartPublicationResumesAndCommitsMetaLast)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "journal.json";
  const auto manifest = makeManifest();
  MemoryRepository repository;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  std::vector<std::string> published;
  std::vector<NativeStoredModelPublication> receipts;
  std::size_t failOnPart = 0;
  const auto publisher = [&] (const NativeStoredModelPart& part) {
    published.push_back(part.partId);
    if (failOnPart != 0 && part.partId == std::to_string(failOnPart))
      throw std::runtime_error("simulated part failure");
    const auto publication = publishWeightPart(keys, repository, part.partId);
    receipts.push_back(publication);
    return publication;
  };
  const auto metaPrefix = ndn::Name("/ndnsf/spec273/publisher/model/meta");

  // First attempt fails on part 2: part 1 stays durable and no meta is promised.
  failOnPart = 2;
  BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
                      journalPath, publisher, repository.io()),
                    std::runtime_error);
  failOnPart = 0;
  BOOST_CHECK_EQUAL(published.size(), 2u);
  {
    const auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
    BOOST_CHECK(journal.hasPart("1"));
    BOOST_CHECK(!journal.hasPart("2"));
    BOOST_CHECK(!journal.metaCommitted());
  }

  // Second attempt resumes: only part 2 is published again; the caller supplies
  // part 1's retained handle so the returned v2 handle still carries both keys.
  published.clear();
  // Without the retained part handle the resumed attempt must refuse before it
  // publishes a new part or commits a meta that could never reopen part 1.
  BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
                      journalPath, publisher, repository.io()),
                    StoredModelManifestError);
  BOOST_CHECK(published.empty());
  {
    const auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
    BOOST_CHECK(!journal.metaCommitted());
  }
  const std::map<std::string, NativeStoredModelHandle> resumedHandles = {
    {"1", receipts.at(0).handle}};
  {
    // A same-length wrong key is rejected before any meta publication.
    auto wrongKey = resumedHandles;
    wrongKey.at("1").masterKey.front() ^= 1;
    const auto publishedBefore = published.size();
    BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                        keys, ndn::Name("/ndnsf/spec273/publisher"),
                        ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
                        journalPath, publisher, repository.io(), &wrongKey),
                      StoredModelManifestError);
    BOOST_CHECK_EQUAL(published.size(), publishedBefore);
    const auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
    BOOST_CHECK(!journal.metaCommitted());
  }
  auto wrongResumed = resumedHandles;
  wrongResumed.at("1").rootWireDigest = digest('e');
  BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
                      journalPath, publisher, repository.io(), &wrongResumed),
                    StoredModelManifestError);
  const auto result = nativePublishStoredModelMultiPart(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    metaPrefix, manifest, journalPath, publisher, repository.io(), &resumedHandles);
  BOOST_REQUIRE_EQUAL(result.handle.parts.size(), 2u);

  BOOST_CHECK(result.handle.parts.at(0).masterKey == receipts.at(0).handle.masterKey);
  BOOST_CHECK(result.handle.parts.at(1).masterKey == receipts.at(1).handle.masterKey);
  BOOST_CHECK_EQUAL(published.size(), 1u);
  BOOST_CHECK_EQUAL(published.at(0), "2");
  // The committed meta carries the durable receipts, so its identity covers
  // the reconciled manifest rather than the caller's planned placeholders.
  BOOST_CHECK_EQUAL(result.manifestDigest, nativeStoredModelManifestDigest(result.manifest));
  BOOST_CHECK_EQUAL(result.metaPublication.objectCount, 2u);
  const auto reopened = nativeLoadStoredModelManifest(result.handle, repository.io());
  // The committed meta references the durable receipts, not the planned names.
  BOOST_REQUIRE_EQUAL(reopened.parts.size(), 2u);
  for (const auto& part : reopened.parts) {
    const auto record = std::find_if(receipts.begin(), receipts.end(),
                                     [&] (const NativeStoredModelPublication& publication) {
                                       return publication.handle.rootName == part.root;
                                     });
    BOOST_CHECK(record != receipts.end());
    if (record != receipts.end())
      BOOST_CHECK_EQUAL(part.rootWireDigest, record->handle.rootWireDigest);
  }
  {
    const auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
    BOOST_CHECK(journal.metaCommitted());
    BOOST_CHECK_EQUAL(journal.parts().size(), 2u);
  }
  // A journal with a committed meta part cannot silently start a new run.
  BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
                      journalPath, publisher, repository.io()),
                    StoredModelManifestError);
}

BOOST_AUTO_TEST_CASE(MultiPartPublicationRejectsAPartWithAWrongShape)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "journal.json";
  auto manifest = makeManifest();
  MemoryRepository repository;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  manifest.parts.at(0).objectCount = 3;
  const auto publisher = [&] (const NativeStoredModelPart& part) {
    return publishWeightPart(keys, repository, part.partId);
  };
  BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"),
                      ndn::Name("/ndnsf/spec273/publisher/model/meta"), manifest,
                      journalPath, publisher, repository.io()),
                    StoredModelManifestError);
  const auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
  BOOST_CHECK(!journal.hasPart("1"));
  BOOST_CHECK(!journal.metaCommitted());
}


BOOST_AUTO_TEST_CASE(MultiPartPublicationSurvivesAFreshRepoInstance)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "journal.json";
  const auto storeRoot = scratch.path() / "repo";
  const auto manifest = makeManifest();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  DiskRepository first(storeRoot);
  const auto metaPrefix = ndn::Name("/ndnsf/spec273/publisher/model/meta");
  const auto publisher = [&] (const NativeStoredModelPart& part) {
    return publishWeightPart(keys, first, part.partId);
  };
  const auto result = nativePublishStoredModelMultiPart(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    metaPrefix, manifest, journalPath, publisher, first.io());
  BOOST_CHECK_EQUAL(result.metaPublication.objectCount, 2u);

  // A fresh instance has no in-process packet map; it serves only persisted files.
  DiskRepository second(storeRoot);
  const auto reopened = nativeLoadStoredModelManifest(result.handle, second.io());
  BOOST_CHECK_EQUAL(nativeEncodeStoredModelManifest(reopened),
                    nativeEncodeStoredModelManifest(result.manifest));
  BOOST_CHECK_EQUAL(nativeStoredModelManifestDigest(reopened), result.manifestDigest);
  // The journal also survives and keeps meta-last ordering.
  const auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
  BOOST_CHECK(journal.metaCommitted());
  BOOST_CHECK_EQUAL(journal.parts().size(), 2u);

  // The published part references are themselves durable and unchanged.
  const auto partCatalog = nativeLoadStoredModelCatalog(journal.parts().at(0).publication,
                                                        second.io());
  BOOST_CHECK(!partCatalog.objects().empty());
}

BOOST_AUTO_TEST_CASE(MissingPartWireFailsTheFreshReopen)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "journal.json";
  const auto storeRoot = scratch.path() / "repo";
  const auto manifest = makeManifest();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  DiskRepository first(storeRoot);
  const auto metaPrefix = ndn::Name("/ndnsf/spec273/publisher/model/meta");
  const std::vector<NativeStoredModelPublication> publications = {
    publishWeightPart(keys, first, "1"), publishWeightPart(keys, first, "2")};
  auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
  journal.record("1", publications.at(0));
  journal.record("2", publications.at(1));
  const auto meta = nativePublishStoredModelManifest(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    metaPrefix, manifest, first.io());
  journal.commitMeta(meta.publication.handle);

  // Remove every object wire of part 2 from the durable store.
  const auto catalog = nativeLoadStoredModelCatalog(publications.at(1).handle, first.io());
  for (const auto& item : catalog.objects()) {
    // Best-effort: remove the first segment packet of each object.
    auto name = item.second.object.name;
    name.appendSegment(0);
    first.removeWire(name);
  }
  DiskRepository second(storeRoot);
  const auto objectId = catalog.objects().begin()->first;
  BOOST_CHECK_THROW(
    nativeReadStoredModelObject(publications.at(1).handle, catalog, objectId, second.io()),
    std::exception);
  // The meta part is independent and remains readable.
  const auto reopened = nativeLoadStoredModelManifest(meta.publication.handle, second.io());
  BOOST_CHECK_EQUAL(reopened.parts.size(), 2u);
}


BOOST_AUTO_TEST_CASE(AssignmentScopedPartSelectionReadsOnlyItsObjects)
{
  auto manifest = makeManifest();
  manifest.parts[0].rootWireDigest = digest('a');
  manifest.parts[1].rootWireDigest = digest('b');
  const auto index = makeKeyIndexV2();

  const auto first = nativeSelectModelObjectPartsForAssignment(index, manifest, {"1"});
  BOOST_CHECK_EQUAL(first.objectNames.size(), 1u);
  BOOST_CHECK(first.objectNames.count("/ndnsf/spec273/model/part-1/object-a") == 1);
  BOOST_CHECK(first.objectNames.count("/ndnsf/spec273/model/part-2/object-b") == 0);
  BOOST_CHECK_EQUAL(first.rootWireDigestByPartId.size(), 1u);
  BOOST_CHECK_EQUAL(first.rootWireDigestByPartId.at("1"), digest('a'));

  const auto both = nativeSelectModelObjectPartsForAssignment(index, manifest, {"1", "2"});
  BOOST_CHECK_EQUAL(both.objectNames.size(), 2u);
  BOOST_CHECK_EQUAL(both.rootWireDigestByPartId.size(), 2u);

  BOOST_CHECK_THROW(nativeSelectModelObjectPartsForAssignment(index, manifest, {}),
                    std::invalid_argument);
  BOOST_CHECK_EXCEPTION(
    nativeSelectModelObjectPartsForAssignment(index, manifest, {"3"}),
    std::invalid_argument,
    [](const std::exception& error) {
      return std::string(error.what()).find("UNDECLARED") != std::string::npos;
    });

  auto wrongPinnedDigest = index;
  wrongPinnedDigest.rootWireDigestByPartId["1"] = digest('c');
  BOOST_CHECK_THROW(
    nativeSelectModelObjectPartsForAssignment(wrongPinnedDigest, manifest, {"1"}),
    std::invalid_argument);

  auto wrongObjectDigest = index;
  wrongObjectDigest.partByObjectName.begin()->second.partRootWireDigest = digest('e');
  BOOST_CHECK_THROW(
    nativeSelectModelObjectPartsForAssignment(wrongObjectDigest, manifest, {"1"}),
    std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(MetadataReopenReadsOnlyTheMetaPart)
{
  const auto manifest = makeManifest();
  MemoryRepository repository;
  const auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto meta = nativePublishStoredModelManifest(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/meta"), manifest, io);

  const auto opened = nativeOpenStoredModelMetadata(meta.publication.handle, repository.io());
  BOOST_CHECK_EQUAL(opened.manifestDigest, meta.manifestDigest);
  BOOST_CHECK_EQUAL(nativeEncodeStoredModelManifest(opened.manifest),
                    nativeEncodeStoredModelManifest(manifest));
  BOOST_CHECK_GE(opened.readObjectNames.size(), 2u);
  BOOST_CHECK_GT(opened.readWireBytes, 0u);
  for (const auto& name : opened.readObjectNames) {
    BOOST_CHECK_MESSAGE(name.find("/model/meta") != std::string::npos, "name=" << name);
    BOOST_CHECK(name.find("/part-1/") == std::string::npos);
    BOOST_CHECK(name.find("/part-2/") == std::string::npos);
  }
}

BOOST_AUTO_TEST_CASE(MetadataReopenRejectsANonMetaPublication)
{
  MemoryRepository repository;
  const auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  std::uint64_t counter = 0;
  const std::vector<std::string> ids = {"meta-catalog", "plain-manifest", "publication-manifest"};
  const auto publication = nativePublishStoredModel(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/part-1"), digest('5'), "meta-catalog",
    "plain-manifest", [&] () -> std::optional<NativeStoredModelInput> {
      if (counter >= ids.size())
        return std::nullopt;
      NativeStoredModelInput input;
      input.id = ids.at(counter++);
      const std::string payload = "not a meta part";
      input.plaintext.assign(payload.begin(), payload.end());
      return input;
    }, io);
  BOOST_CHECK_THROW(nativeOpenStoredModelMetadata(publication.handle, repository.io()),
                    StoredModelManifestError);
}


BOOST_AUTO_TEST_CASE(RoleScopedSelectionResolvesTheManifestCovers)
{
  auto manifest = makeManifest();
  manifest.parts[0].rootWireDigest = digest('a');
  manifest.parts[1].rootWireDigest = digest('b');
  const auto index = makeKeyIndexV2();

  const auto stage0 = nativeSelectModelObjectPartsForRoles(
    index, manifest, {"role:/deepseek/spec273/pipeline/stage/0"});
  BOOST_CHECK_EQUAL(stage0.objectNames.size(), 1u);
  BOOST_CHECK(stage0.objectNames.count("/ndnsf/spec273/model/part-1/object-a") == 1);
  BOOST_CHECK_EQUAL(stage0.rootWireDigestByPartId.size(), 1u);
  BOOST_CHECK_EQUAL(stage0.rootWireDigestByPartId.begin()->first, "1");

  const auto both = nativeSelectModelObjectPartsForRoles(
    index, manifest, {"role:/deepseek/spec273/pipeline/stage/0",
                      "role:/deepseek/spec273/pipeline/stage/1"});
  BOOST_CHECK_EQUAL(both.objectNames.size(), 2u);

  BOOST_CHECK_THROW(nativeSelectModelObjectPartsForRoles(index, manifest, {}),
                    std::invalid_argument);
  BOOST_CHECK_EXCEPTION(
    nativeSelectModelObjectPartsForRoles(index, manifest, {"/deepseek/unknown"}),
    std::invalid_argument,
    [](const std::exception& error) {
      return std::string(error.what()).find("ROLE_HAS_NO_PART") != std::string::npos;
    });
  BOOST_CHECK_THROW(nativeSelectModelObjectPartsForRoles(
                      index, manifest, {"role:/deepseek/spec273/pipeline/stage/0",
                                        "role:/deepseek/spec273/pipeline/stage/0"}),
                    std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(SelectedPartReadsOnlyItsDurableObjects)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "journal.json";
  const auto storeRoot = scratch.path() / "repo";
  const auto manifest = makeManifest();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  DiskRepository first(storeRoot);
  std::vector<NativeStoredModelPublication> publications;
  const auto publisher = [&] (const NativeStoredModelPart& part) {
    auto publication = publishWeightPart(keys, first, part.partId);
    publications.push_back(publication);
    return publication;
  };
  const auto result = nativePublishStoredModelMultiPart(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/meta"), manifest, journalPath, publisher,
    first.io());
  BOOST_REQUIRE_EQUAL(publications.size(), 2u);

  // Fresh instance: nothing comes from the writer's in-memory map. Count and
  // record every fetch so the selected-part read set is verifiable.
  DiskRepository second(storeRoot);
  auto io = second.io();
  const auto rawFetch = io.fetch;
  std::vector<std::string> fetched;
  io.fetch = [&fetched, rawFetch] (const std::vector<ndn::Name>& names) {
    for (const auto& name : names)
      fetched.push_back(name.toUri(ndn::name::UriFormat::DEFAULT));
    return rawFetch(names);
  };

  const auto& part1 = publications.at(0).handle;
  const auto catalog = nativeLoadStoredModelCatalog(part1, io);
  BOOST_REQUIRE(!catalog.objects().empty());
  const auto objectId = catalog.objects().begin()->first;
  (void)nativeReadStoredModelObject(part1, catalog, objectId, io);
  BOOST_CHECK(!fetched.empty());
  for (const auto& name : fetched) {
    // The selected part read must stay inside part 1's namespace.
    BOOST_CHECK_MESSAGE(name.find("/part-2") == std::string::npos, "name=" << name);
  }
  // The meta part itself remains readable after the fresh reopen.
  const auto meta = nativeLoadStoredModelManifest(result.handle, io);
  BOOST_CHECK_EQUAL(meta.parts.size(), 2u);

  // A declared part whose wire is gone fails the read rather than falling back.
  const auto& part2 = publications.at(1).handle;
  const auto part2Catalog = nativeLoadStoredModelCatalog(part2, io);
  for (const auto& item : part2Catalog.objects()) {
    auto name = item.second.object.name;
    name.appendSegment(0);
    second.removeWire(name);
  }
  const auto part2Object = part2Catalog.objects().begin()->first;
  BOOST_CHECK_THROW(nativeReadStoredModelObject(part2, part2Catalog, part2Object, io),
                    std::exception);
}


BOOST_AUTO_TEST_CASE(MetadataReopenReconcilesTheAuthenticatedModelDigest)
{
  const auto manifest = makeManifest();
  MemoryRepository repository;
  const auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto meta = nativePublishStoredModelManifest(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/meta"), manifest, io);
  const auto opened = nativeOpenStoredModelMetadata(meta.publication.handle, repository.io());
  BOOST_CHECK_EQUAL(opened.modelDigest, manifest.modelDigest);
  BOOST_CHECK_EQUAL(opened.rootName, meta.publication.handle.rootName);
  BOOST_CHECK_EQUAL(opened.rootWireDigest, meta.publication.handle.rootWireDigest);

  // Craft a meta-shaped publication whose authenticated catalog model digest
  // differs from the decoded manifest: the reopen must reject it.
  const auto manifestWire = nativeEncodeStoredModelManifest(manifest);
  const std::vector<std::uint8_t> manifestPayload(manifestWire.begin(), manifestWire.end());
  std::uint64_t counter = 0;
  const std::string metaCatalog =
    nativeCanonicalJson(NativeJson{{"schema", "ndnsf-di-meta-catalog-v1"}});
  const std::vector<std::string> ids = {"meta-catalog", "publication-manifest"};
  const auto conflicting = nativePublishStoredModel(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/meta-conflict"), digest('9'), "meta-catalog",
    "publication-manifest", [&] () -> std::optional<NativeStoredModelInput> {
      if (counter >= ids.size())
        return std::nullopt;
      NativeStoredModelInput input;
      input.id = ids.at(counter++);
      if (input.id == "publication-manifest")
        input.plaintext = manifestPayload;
      else
        input.plaintext.assign(metaCatalog.begin(), metaCatalog.end());
      return input;
    }, io);
  const auto wrongModel = [](const StoredModelManifestError& error) {
    return std::string(error.what()).find("MODEL_DIGEST_MISMATCH") != std::string::npos;
  };
  BOOST_CHECK_EXCEPTION(nativeOpenStoredModelMetadata(conflicting.handle, io),
                        StoredModelManifestError, wrongModel);
  BOOST_CHECK_EXCEPTION(nativeLoadStoredModelManifest(conflicting.handle, io),
                        StoredModelManifestError, wrongModel);
}


BOOST_AUTO_TEST_CASE(RequestedObjectsMustBelongToTheAssignedRoles)
{
  auto manifest = makeManifest();
  manifest.parts[0].rootWireDigest = digest('a');
  manifest.parts[1].rootWireDigest = digest('b');
  const auto index = makeKeyIndexV2();
  const std::vector<std::string> stage0 = {"role:/deepseek/spec273/pipeline/stage/0"};
  const std::string part1Object = "/ndnsf/spec273/model/part-1/object-a";
  const std::string part2Object = "/ndnsf/spec273/model/part-2/object-b";

  BOOST_CHECK_NO_THROW(nativeValidateModelObjectSelectionForRoles(
    index, manifest, stage0, {part1Object}));
  // A role cannot widen its read set to another part's object.
  BOOST_CHECK_EXCEPTION(
    nativeValidateModelObjectSelectionForRoles(index, manifest, stage0, {part2Object}),
    std::invalid_argument,
    [](const std::exception& error) {
      return std::string(error.what()).find("FOREIGN_OBJECT") != std::string::npos;
    });
  BOOST_CHECK_THROW(nativeValidateModelObjectSelectionForRoles(
                      index, manifest, stage0, {"/ndnsf/unknown/object"}),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativeValidateModelObjectSelectionForRoles(
                      index, manifest, stage0, {part1Object, part1Object}),
                    std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(LeaseBindsOnlyObjectsOfTheAssignedRoles)
{
  auto manifest = makeManifest();
  manifest.parts[0].rootWireDigest = digest('a');
  manifest.parts[1].rootWireDigest = digest('b');
  const auto index = makeKeyIndexV2();
  const ndn::Name producer("/ndnsf/spec273");
  NativeStoredModelReference publication{producer, ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/model/meta"), digest('a')};
  const std::vector<std::uint8_t> masterKey(32, 0x42);
  const auto sealed = [&] (const std::string& name) {
    NativeStoredModelObject object;
    const std::vector<std::uint8_t> plaintext{'m', 'o', 'd', 'e', 'l'};
    const auto ciphertext = nativeSealStoredModelObject(
      masterKey, producer, ndn::Name(name), plaintext, object);
    return std::make_pair(object, ciphertext);
  };

  NativeStoredModelObjectKeyLease lease(publication, ndn::Name("/ndnsf/spec273/repo-provider"));
  lease.bindAssignment(index, manifest, {"role:/deepseek/spec273/pipeline/stage/0"});
  const std::string part1Object = "/ndnsf/spec273/model/part-1/object-a";
  const std::string part2Object = "/ndnsf/spec273/model/part-2/object-b";
  {
    const auto [object, ciphertext] = sealed(part1Object);
    (void)ciphertext;
    lease.add(NativeStoredModelIndexedObject{object, 4096},
              nativeStoredModelObjectKey(masterKey, producer, ndn::Name(part1Object)));
  }
  const auto [foreignObject, foreignCiphertext] = sealed(part2Object);
  (void)foreignCiphertext;
  BOOST_CHECK_EXCEPTION(
    lease.add(NativeStoredModelIndexedObject{foreignObject, 4096},
              nativeStoredModelObjectKey(masterKey, producer, ndn::Name(part2Object))),
    std::invalid_argument,
    [](const std::exception& error) {
      return std::string(error.what()).find("FOREIGN_OBJECT") != std::string::npos;
    });
  lease.finalize();
  BOOST_CHECK(lease.contains(ndn::Name(part1Object)));

  // Binding twice or after finalize is rejected.
  NativeStoredModelObjectKeyLease twice(publication, ndn::Name("/ndnsf/spec273/repo-provider"));
  twice.bindAssignment(index, manifest, {"role:/deepseek/spec273/pipeline/stage/0"});
  BOOST_CHECK_THROW(twice.bindAssignment(index, manifest,
                                         {"role:/deepseek/spec273/pipeline/stage/0"}),
                    std::logic_error);
  {
    const auto [object, ciphertext] = sealed(part1Object);
    (void)ciphertext;
    twice.add(NativeStoredModelIndexedObject{object, 4096},
              nativeStoredModelObjectKey(masterKey, producer, ndn::Name(part1Object)));
  }
  twice.finalize();
  BOOST_CHECK_THROW(twice.bindAssignment(index, manifest,
                                         {"role:/deepseek/spec273/pipeline/stage/0"}),
                    std::logic_error);
}


BOOST_AUTO_TEST_CASE(SelectedObjectsResolveToTheirDeclaredParts)
{
  const auto index = makeKeyIndexV2();
  const auto bindings = nativeBindSelectedObjectsToParts(
    index, {"/ndnsf/spec273/model/part-1/object-a"});
  BOOST_REQUIRE_EQUAL(bindings.size(), 1u);
  const auto& binding = bindings.at("/ndnsf/spec273/model/part-1/object-a");
  BOOST_CHECK_EQUAL(binding.partId, "1");
  BOOST_CHECK_EQUAL(binding.partRootWireDigest, digest('a'));
  BOOST_CHECK_THROW(nativeBindSelectedObjectsToParts(index, {"/ndnsf/unknown/object"}),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativeBindSelectedObjectsToParts(index, {}), std::invalid_argument);
  BOOST_CHECK_THROW(nativeBindSelectedObjectsToParts(
                      index, {"/ndnsf/spec273/model/part-1/object-a",
                              "/ndnsf/spec273/model/part-1/object-a"}),
                    std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(JournalBindsTheWholeManifestLayout)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "journal.json";
  const auto manifest = makeManifest();
  MemoryRepository repository;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
  journal.record("1", publishWeightPart(keys, repository, "1"));
  journal.record("2", publishWeightPart(keys, repository, "2"));

  // The same model with a changed part layout must not resume the old receipts.
  auto changed = makeManifest();
  changed.parts.at(0).materialBytes = 2000;
  changed.parts.at(0).rootWireDigest = digest('c');
  BOOST_CHECK_EXCEPTION(
    NativeStoredModelMultiPublicationJournal::open(journalPath, changed),
    StoredModelManifestError,
    [](const std::exception& error) {
      return std::string(error.what()).find("another manifest layout") != std::string::npos;
    });
  // The original layout still reopens with both recorded parts.
  const auto reopened = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
  BOOST_CHECK_EQUAL(reopened.parts().size(), 2u);
  BOOST_CHECK(reopened.readyForMeta());
}


BOOST_AUTO_TEST_CASE(MultiPartHandleCarriesPartKeys)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "journal.json";
  const auto manifest = makeManifest();
  MemoryRepository repository;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto publisher = [&] (const NativeStoredModelPart& part) {
    return publishWeightPart(keys, repository, part.partId);
  };
  const auto result = nativePublishStoredModelMultiPart(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/meta"), manifest, journalPath, publisher,
    repository.io());
  BOOST_REQUIRE_EQUAL(result.handle.parts.size(), 2u);
  BOOST_CHECK_EQUAL(result.handle.parts.at(0).partId, "1");
  BOOST_CHECK_EQUAL(result.handle.parts.at(1).partId, "2");
  for (const auto& part : result.handle.parts) {
    BOOST_CHECK_EQUAL(part.masterKey.size(), 32u);
    part.validate();
  }
  BOOST_CHECK_EQUAL(result.handle.partReferences().size(), 2u);
  // An object selects the part handle that owns its publication prefix.
  for (const auto& part : result.handle.parts) {
    NativeStoredModelHandle partHandle;
    static_cast<NativeStoredModelReference&>(partHandle) = part.publication;
    partHandle.masterKey = part.masterKey;
    const auto catalog = nativeLoadStoredModelCatalog(partHandle, repository.io());
    for (const auto& object : catalog.objects()) {
      const auto selected = result.handle.objectHandle(object.second.object.name);
      BOOST_CHECK(selected.masterKey == part.masterKey);
      const auto plaintext = nativeReadStoredModelObject(selected, catalog, object.first,
                                                         repository.io());
      BOOST_CHECK(!plaintext.empty());
    }
  }
  BOOST_CHECK_THROW(result.handle.objectHandle(ndn::Name("/unrelated/object")),
                    std::exception);
  // The reopened manifest must agree with the private handle's parts table.
  const auto reopened = nativeLoadStoredModelManifest(result.handle, repository.io());
  BOOST_CHECK_EQUAL(reopened.parts.size(), 2u);
  auto wrongDigest = result.handle;
  wrongDigest.parts.at(0).publication.rootWireDigest = digest('f');
  BOOST_CHECK_EXCEPTION(nativeLoadStoredModelManifest(wrongDigest, repository.io()),
                        StoredModelManifestError,
                        [](const std::exception& error) {
                          return std::string(error.what()).find("HANDLE_PARTS") !=
                                 std::string::npos;
                        });
  auto wrongRoot = result.handle;
  wrongRoot.parts.at(1).publication.rootName.append("other");
  BOOST_CHECK_THROW(nativeLoadStoredModelManifest(wrongRoot, repository.io()),
                    StoredModelManifestError);
  // A v1 handle degrades to one implicit part without inventing extra keys.
  auto legacy = result.handle;
  legacy.parts.clear();
  const auto implicit = legacy.partReferences();
  BOOST_REQUIRE_EQUAL(implicit.size(), 1u);
  BOOST_CHECK_EQUAL(implicit.front().partId, "1");
  BOOST_CHECK(implicit.front().masterKey == legacy.masterKey);

  // Multi-part handles require the sealed envelope, and the sealed round-trip
  // preserves every part reference and key.
  BOOST_CHECK_THROW(nativeExportStoredModelHandle(result.handle,
                                                  scratch.path() / "unsealed.bin"),
                    std::runtime_error);
  const NativeFileProtectionKey protection{"spec273-key", std::vector<std::uint8_t>(32, 0x11)};
  const auto sealedPath = scratch.path() / "handle.sealed";
  nativeExportSealedStoredModelHandle(result.handle, sealedPath, protection);
  const auto resolver = [] (const std::string& keyId) {
    if (keyId != "spec273-key")
      return std::optional<std::vector<std::uint8_t>>{};
    return std::optional<std::vector<std::uint8_t>>(std::vector<std::uint8_t>(32, 0x11));
  };
  const auto loaded = nativeLoadSealedStoredModelHandle(sealedPath, resolver);
  BOOST_REQUIRE_EQUAL(loaded.parts.size(), 2u);
  BOOST_CHECK_EQUAL(loaded.parts.at(1).partId, "2");
  BOOST_CHECK(loaded.parts.at(0).masterKey == result.handle.parts.at(0).masterKey);
  BOOST_CHECK(loaded.parts.at(1).masterKey == result.handle.parts.at(1).masterKey);
}


BOOST_AUTO_TEST_CASE(SealedHandleReopensAcrossAFreshStoreAfterResume)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "journal.json";
  const auto objectsPath = scratch.path() / "objects";
  const auto manifest = makeManifest();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto metaPrefix = ndn::Name("/ndnsf/spec273/publisher/model/meta");

  NativeStoredModelPublication firstPart;
  {
    DiskRepository store(objectsPath);
    std::size_t calls = 0;
    const auto publisher = [&] (const NativeStoredModelPart& part) {
      if (++calls == 2)
        throw std::runtime_error("simulated interruption after part 1");
      firstPart = publishWeightPart(keys, store, part.partId);
      return firstPart;
    };
    BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                        keys, ndn::Name("/ndnsf/spec273/publisher"),
                        ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
                        journalPath, publisher, store.io()),
                      std::runtime_error);
  }
  // The retained part handle survives a process-shaped boundary as a sealed file.
  const NativeFileProtectionKey protection{"spec273-resume-key",
                                            std::vector<std::uint8_t>(32, 0x22)};
  const auto resolver = [] (const std::string& keyId) {
    if (keyId != "spec273-resume-key")
      return std::optional<std::vector<std::uint8_t>>{};
    return std::optional<std::vector<std::uint8_t>>(std::vector<std::uint8_t>(32, 0x22));
  };
  const auto resumedHandlePath = scratch.path() / "part-1.sealed";
  nativeExportSealedStoredModelHandle(firstPart.handle, resumedHandlePath, protection);
  const auto resumedHandle = nativeLoadSealedStoredModelHandle(resumedHandlePath, resolver);

  NativeStoredModelMultiPublicationResult completed;
  NativeStoredModelPublication secondPart;
  const auto metaState = scratch.path() / "meta-preparation-state";
  {
    // A fresh store instance must resume only from persisted wires.
    DiskRepository store(objectsPath);
    std::vector<std::string> published;
    const auto publisher = [&] (const NativeStoredModelPart& part) {
      published.push_back(part.partId);
      secondPart = publishWeightPart(keys, store, part.partId);
      return secondPart;
    };
    const std::map<std::string, NativeStoredModelHandle> resumed = {
      {"1", resumedHandle}};
    completed = nativePublishStoredModelMultiPart(
      keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
      metaPrefix, manifest, journalPath, publisher, store.io(), &resumed, &metaState);
    BOOST_REQUIRE_EQUAL(published.size(), 1u);
    BOOST_CHECK_EQUAL(published.at(0), "2");
    BOOST_REQUIRE_EQUAL(completed.handle.parts.size(), 2u);
  }
  const auto metaHandlePath = scratch.path() / "meta.sealed";
  nativeExportSealedStoredModelHandle(completed.handle, metaHandlePath, protection);
  const auto wrongResolver = [] (const std::string&) {
    return std::optional<std::vector<std::uint8_t>>(std::vector<std::uint8_t>(32, 0x23));
  };
  BOOST_CHECK_THROW(nativeLoadSealedStoredModelHandle(metaHandlePath, wrongResolver),
                    std::exception);

  // A crash after the meta commit but before the caller exported the handle is
  // recoverable from the locked meta preparation state, without republishing.
  {
    DiskRepository store(objectsPath);
    std::size_t republished = 0;
    const auto publisher = [&] (const NativeStoredModelPart& part) {
      ++republished;
      return publishWeightPart(keys, store, part.partId);
    };
    const std::map<std::string, NativeStoredModelHandle> allRetained = {
      {"1", resumedHandle}, {"2", secondPart.handle}};
    const auto recovered = nativePublishStoredModelMultiPart(
      keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
      metaPrefix, manifest, journalPath, publisher, store.io(), &allRetained, &metaState);
    BOOST_CHECK_EQUAL(republished, 0u);
    BOOST_CHECK_EQUAL(recovered.handle.rootName, completed.handle.rootName);
    BOOST_CHECK_EQUAL(recovered.handle.rootWireDigest, completed.handle.rootWireDigest);
    BOOST_CHECK_EQUAL(recovered.manifestDigest, completed.manifestDigest);
    BOOST_REQUIRE_EQUAL(recovered.handle.parts.size(), 2u);
  }
  {
    // A wrong retained part key is refused before the recovery republishes.
    DiskRepository store(objectsPath);
    std::size_t republished = 0;
    const auto publisher = [&] (const NativeStoredModelPart& part) {
      ++republished;
      return publishWeightPart(keys, store, part.partId);
    };
    auto wrongPart2 = secondPart.handle;
    wrongPart2.masterKey.front() ^= 1;
    const std::map<std::string, NativeStoredModelHandle> wrongRetained = {
      {"1", resumedHandle}, {"2", wrongPart2}};
    BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                        keys, ndn::Name("/ndnsf/spec273/publisher"),
                        ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
                        journalPath, publisher, store.io(), &wrongRetained, &metaState),
                      std::exception);
    BOOST_CHECK_EQUAL(republished, 0u);
  }
  // A second fresh store instance reopens the model only from the sealed handle.
  DiskRepository fresh(objectsPath);
  const auto handle = nativeLoadSealedStoredModelHandle(metaHandlePath, resolver);
  BOOST_REQUIRE_EQUAL(handle.parts.size(), 2u);
  const auto reopened = nativeLoadStoredModelManifest(handle, fresh.io());
  BOOST_REQUIRE_EQUAL(reopened.parts.size(), 2u);
  std::size_t objects = 0;
  for (const auto& reference : handle.partReferences()) {
    NativeStoredModelHandle partHandle;
    static_cast<NativeStoredModelReference&>(partHandle) = reference.publication;
    partHandle.masterKey = reference.masterKey;
    const auto catalog = nativeLoadStoredModelCatalog(partHandle, fresh.io());
    for (const auto& object : catalog.objects()) {
      const auto plaintext = nativeReadStoredModelObject(partHandle, catalog, object.first,
                                                         fresh.io());
      const std::string expected = "part payload " + reference.partId;
      BOOST_CHECK(std::string(plaintext.begin(), plaintext.end()) == expected);
      ++objects;
    }
  }
  BOOST_CHECK_EQUAL(objects, 4u);
}


BOOST_AUTO_TEST_CASE(MultiObjectIndexReadsEveryPartByName)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "journal.json";
  const auto draft = makeManifest();
  MemoryRepository repository;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto result = nativePublishStoredModelMultiPart(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/meta"), draft, journalPath,
    [&] (const NativeStoredModelPart& part) {
      return publishWeightPart(keys, repository, part.partId, draft.modelDigest);
    }, repository.io());
  const auto& manifest = result.manifest;
  BOOST_CHECK_EQUAL(manifest.producer, result.handle.producer);
  for (const auto& part : manifest.parts)
    BOOST_CHECK_EQUAL(part.producer, result.handle.producer);
  const auto index = NativeStoredModelMultiObjectIndex::build(result.handle, repository.io());
  BOOST_REQUIRE_EQUAL(index.size(), 4u);
  // Entries of one part share the same catalog object (no per-object copies).
  BOOST_CHECK(&index.entries().at(0).part->catalog == &index.entries().at(1).part->catalog);
  BOOST_CHECK(index.entries().at(0).part != index.entries().at(2).part);
  for (const auto& entry : index.entries()) {
    const auto& object = entry.part->catalog.objects().at(entry.objectId).object;
    const auto plaintext = index.read(object.name, repository.io());
    const auto expected = "part payload " + entry.part->partId;
    BOOST_CHECK(std::string(plaintext.begin(), plaintext.end()) == expected);
  }
  BOOST_CHECK_THROW(index.lookup(ndn::Name("/unrelated/object")), std::exception);

  // Selection resolves only objects of the selected parts and never reads an
  // unselected part.
  std::map<std::string, std::vector<ndn::Name>> namesByPart;
  for (const auto& entry : index.entries())
    namesByPart[entry.part->partId].push_back(entry.part->catalog.objects().at(entry.objectId).object.name);
  BOOST_REQUIRE_EQUAL(namesByPart.size(), 2u);
  const auto resolved = nativeResolveModelIndexSelection(index, namesByPart.at("1"), {"1"});
  BOOST_REQUIRE_EQUAL(resolved.size(), 2u);
  for (const auto& item : resolved) BOOST_CHECK_EQUAL(item.partId, "1");
  BOOST_CHECK_THROW(nativeResolveModelIndexSelection(index, namesByPart.at("2"), {"1"}),
                    std::exception);
  BOOST_CHECK_THROW(nativeResolveModelIndexSelection(index, namesByPart.at("1"), {}),
                    std::exception);
  BOOST_CHECK_THROW(nativeResolveModelIndexSelection(index, namesByPart.at("1"), {"9"}),
                    std::exception);
  BOOST_CHECK_THROW(nativeResolveModelIndexSelection(index, namesByPart.at("1"), {"1", "1"}),
                    std::exception);
  auto twice = namesByPart.at("1");
  twice.push_back(twice.front());
  BOOST_CHECK_THROW(nativeResolveModelIndexSelection(index, twice, {"1"}), std::exception);

  // The manifest's covers bind roles to parts; an uncovered role fails closed.
  const auto part1 = nativeSelectedPartIdsForRoles(
    manifest, {"role:/deepseek/spec273/pipeline/stage/0"});
  BOOST_REQUIRE_EQUAL(part1.size(), 1u);
  BOOST_CHECK_EQUAL(part1.at(0), "1");
  const auto both = nativeSelectedPartIdsForRoles(
    manifest, {"role:/deepseek/spec273/pipeline/stage/0", "role:/deepseek/spec273/pipeline/stage/1"});
  BOOST_CHECK_EQUAL(both.size(), 2u);
  BOOST_CHECK_THROW(nativeSelectedPartIdsForRoles(manifest, {"/unknown/role"}),
                    std::exception);
  BOOST_CHECK_THROW(nativeSelectedPartIdsForRoles(manifest, {}), std::exception);
  const auto forRole = nativeResolveModelIndexSelectionForRoles(
    index, namesByPart.at("2"), manifest, {"role:/deepseek/spec273/pipeline/stage/1"});
  BOOST_REQUIRE_EQUAL(forRole.size(), namesByPart.at("2").size());
  for (const auto& item : forRole) BOOST_CHECK_EQUAL(item.partId, "2");
  BOOST_CHECK_THROW(nativeResolveModelIndexSelectionForRoles(
                      index, namesByPart.at("1"), manifest,
                      {"role:/deepseek/spec273/pipeline/stage/1"}),
                    std::exception);

  // The Provider V2 table binds every object to its part; a lease bound to one
  // role can add only that role's objects and keys.
  const auto keyIndex = nativeBuildModelObjectKeyIndexV2(index, manifest);
  BOOST_CHECK_EQUAL(keyIndex.partByObjectName.size(), index.size());
  BOOST_CHECK_EQUAL(keyIndex.rootWireDigestByPartId.size(), 2u);
  for (const auto& part : result.handle.parts) {
    BOOST_CHECK_EQUAL(keyIndex.rootWireDigestByPartId.at(part.partId),
                      part.publication.rootWireDigest);
  }
  const auto unadmittedManifest = [](const StoredModelManifestError& error) {
    return std::string(error.what()).find("DI_STORED_MODEL_MANIFEST_BINDING") != std::string::npos;
  };
  BOOST_CHECK_EXCEPTION(nativeBuildModelObjectKeyIndexV2(index, draft),
                        StoredModelManifestError, unadmittedManifest);
  auto changedCoverage = manifest;
  std::swap(changedCoverage.parts.at(0).covers, changedCoverage.parts.at(1).covers);
  changedCoverage.coverage = {};
  BOOST_CHECK_NO_THROW(nativeValidateStoredModelManifest(changedCoverage));
  BOOST_CHECK_EXCEPTION(nativeResolveModelIndexSelectionForRoles(
                          index, namesByPart.at("1"), changedCoverage,
                          {"role:/deepseek/spec273/pipeline/stage/1"}),
                        StoredModelManifestError, unadmittedManifest);
  NativeStoredModelObjectKeyLease lease(
    static_cast<const NativeStoredModelReference&>(index.model()), ndn::Name("/forwarder"));
  lease.bindAssignment(keyIndex, manifest, {"role:/deepseek/spec273/pipeline/stage/0"});
  const auto stage0Selection = nativeResolveModelIndexSelectionForRoles(
    index, namesByPart.at("1"), manifest, {"role:/deepseek/spec273/pipeline/stage/0"});
  nativeAddIndexSelectionToLease(index, stage0Selection, lease);
  lease.finalize();
  for (const auto& name : namesByPart.at("1")) {
    BOOST_CHECK(lease.contains(name));
    BOOST_CHECK_GT(lease.segmentBytes(name), 0u);
  }
  for (const auto& name : namesByPart.at("2")) BOOST_CHECK(!lease.contains(name));
  // The assigned lease opens the object's ciphertext without a master capability.
  {
    // A lease bound to stage0 opens a freshly sealed object whose Name belongs to
    // its assignment, and still rejects a foreign-part object or tampered wire.
    const auto name = namesByPart.at("1").front();
    const auto& entry = index.lookup(name);
    const std::vector<std::uint8_t> assignedPlaintext(600, 0x42);
    NativeStoredModelObject sealedReference;
    const auto sealedCiphertext = nativeSealStoredModelObject(
      entry.part->handle.masterKey, entry.part->handle.producer, name, assignedPlaintext, sealedReference);
    NativeStoredModelObjectKeyLease openingLease(
      static_cast<const NativeStoredModelReference&>(index.model()), ndn::Name("/forwarder"));
    openingLease.bindAssignment(keyIndex, manifest,
                                {"role:/deepseek/spec273/pipeline/stage/0"});
    NativeStoredModelIndexedObject sealedObject;
    sealedObject.object = sealedReference;
    sealedObject.segmentBytes = 6144;
    openingLease.add(sealedObject, nativeStoredModelObjectKey(
      entry.part->handle.masterKey, entry.part->handle.producer, name));
    openingLease.finalize();
    const auto opened = openingLease.open(name, sealedCiphertext);
    BOOST_CHECK(opened == assignedPlaintext);
    auto tampered = sealedCiphertext;
    tampered.back() ^= 1;
    BOOST_CHECK_THROW(openingLease.open(name, tampered), std::exception);
    BOOST_CHECK_THROW(openingLease.open(namesByPart.at("2").front(), sealedCiphertext),
                      std::exception);
  }
  // A single-publication (v1) handle is a one-part index.
  const auto single = publishWeightPart(keys, repository, "9");
  const auto legacy = NativeStoredModelMultiObjectIndex::build(single.handle, repository.io());
  BOOST_CHECK_EQUAL(legacy.size(), 2u);

  // A handle whose two parts resolve to one publication root would expose the
  // same object names; the sealed-handle check rejects that geometry before the
  // index can be built.
  auto duplicate = result.handle;
  duplicate.parts.at(1).publication.rootName = duplicate.parts.at(0).publication.rootName;
  duplicate.parts.at(1).publication.rootWireDigest =
    duplicate.parts.at(0).publication.rootWireDigest;
  duplicate.parts.at(1).publication.producer = duplicate.parts.at(0).publication.producer;
  duplicate.parts.at(1).publication.repository = duplicate.parts.at(0).publication.repository;
  duplicate.parts.at(1).masterKey = duplicate.parts.at(0).masterKey;
  try {
    (void)NativeStoredModelMultiObjectIndex::build(duplicate, repository.io());
    BOOST_FAIL("expected a duplicate object name rejection");
  }
  catch (const std::exception& error) {
    BOOST_TEST_MESSAGE("duplicate index error: " << error.what());
    BOOST_CHECK(std::string(error.what()).find("DI_STORED_MANIFEST_HANDLE_PARTS") !=
                std::string::npos);
  }
}


BOOST_AUTO_TEST_CASE(PublicationChecksTheDeclaredObjectsBeforeWriting)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "objects-journal.json";
  const auto manifest = makeManifest();
  MemoryRepository repository;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const std::vector<NativeStoredModelObjectPlacement> objects = {
    {"o1", 400, {"role:/deepseek/spec273/pipeline/stage/0"}},
    {"o2", 600, {"role:/deepseek/spec273/pipeline/stage/0"}},
    {"o3", 400, {"role:/deepseek/spec273/pipeline/stage/1"}},
    {"o4", 600, {"role:/deepseek/spec273/pipeline/stage/1"}},
  };
  const auto metaPrefix = ndn::Name("/ndnsf/spec273/publisher/model/meta");
  const auto publishPlannedPart = [&] (const NativeStoredModelPart& part,
                                       bool wrongIds) {
    const auto index = static_cast<std::size_t>(std::stoull(part.partId)) - 1;
    std::vector<NativeStoredModelObjectPlacement> planned;
    for (const auto& object : objects)
      if (object.covers.front().find("/stage/" + part.partId) != std::string::npos ||
          (part.partId == "1" && object.objectId == "o1") ||
          (part.partId == "2" && object.objectId == "o3"))
        planned.push_back(object);
    // The plan assigns o1/o2 to part 1 and o3/o4 to part 2.
    planned.clear();
    const std::vector<std::string> ids = index == 0
      ? std::vector<std::string>{"o1", "o2"}
      : std::vector<std::string>{"o3", "o4"};
    for (const auto& id : ids) {
      for (const auto& object : objects)
        if (object.objectId == id) planned.push_back(object);
    }
    std::size_t position = 0;
    const auto catalogId = wrongIds ? "wrong-" + part.partId + "-a" : planned.at(0).objectId;
    const auto manifestId = wrongIds ? "wrong-" + part.partId + "-b" : planned.at(1).objectId;
    return nativePublishStoredModel(
      keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
      ndn::Name("/ndnsf/spec273/publisher").append("model").append("planned-" + part.partId),
      manifest.modelDigest, catalogId, manifestId,
      [&] () -> std::optional<NativeStoredModelInput> {
        if (position == planned.size()) return std::nullopt;
        const auto& object = planned.at(position++);
        NativeStoredModelInput input;
        input.id = wrongIds ? "wrong-" + part.partId + (position == 1 ? "-a" : "-b")
                            : object.objectId;
        input.plaintext.assign(object.bytes, 0x5a);
        return input;
      }, repository.io());
  };
  const auto publisher = [&] (const NativeStoredModelPart& part) {
    return publishPlannedPart(part, false);
  };
  const auto result = nativePublishStoredModelMultiPart(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    metaPrefix, manifest, journalPath, publisher, repository.io(), nullptr, nullptr, &objects);
  BOOST_REQUIRE_EQUAL(result.handle.parts.size(), 2u);

  // An ambiguous or incomplete object set is refused before any write.
  const auto rejectedPath = scratch.path() / "rejected-journal.json";
  auto ambiguous = objects;
  ambiguous.at(0).covers.push_back("role:/deepseek/spec273/pipeline/stage/1");
  std::size_t published = 0;
  const auto countingPublisher = [&] (const NativeStoredModelPart& part) {
    ++published;
    return publishWeightPart(keys, repository, part.partId, manifest.modelDigest);
  };
  BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
                      rejectedPath, countingPublisher, repository.io(), nullptr, nullptr,
                      &ambiguous),
                    StoredModelManifestError);
  BOOST_CHECK_EQUAL(published, 0u);
  BOOST_CHECK(!std::filesystem::exists(rejectedPath));
  auto incomplete = objects;
  incomplete.pop_back();
  BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
                      rejectedPath, countingPublisher, repository.io(), nullptr, nullptr,
                      &incomplete),
                    StoredModelManifestError);
  BOOST_CHECK_EQUAL(published, 0u);
  BOOST_CHECK(!std::filesystem::exists(rejectedPath));

  // A declared part budget that is not the exact planned material is rejected
  // before any publication.
  auto wrongBudget = manifest;
  wrongBudget.parts.at(0).materialBytes = 999;
  const auto budgetJournal = scratch.path() / "wrong-budget-journal.json";
  std::size_t budgetPublished = 0;
  BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"), metaPrefix, wrongBudget,
                      budgetJournal,
                      [&] (const NativeStoredModelPart& part) {
                        ++budgetPublished;
                        return publishPlannedPart(part, false);
                      }, repository.io(), nullptr, nullptr, &objects),
                    StoredModelManifestError);
  BOOST_CHECK_EQUAL(budgetPublished, 0u);
  BOOST_CHECK(!std::filesystem::exists(budgetJournal));

  // Same object count but different identities must be rejected before journal/meta.
  const auto wrongJournal = scratch.path() / "wrong-ids-journal.json";
  std::size_t wrongPublished = 0;
  BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
                      wrongJournal,
                      [&] (const NativeStoredModelPart& part) {
                        ++wrongPublished;
                        return publishPlannedPart(part, true);
                      }, repository.io(), nullptr, nullptr, &objects),
                    StoredModelManifestError);
  BOOST_CHECK_EQUAL(wrongPublished, 1u);
  {
    const auto journal = NativeStoredModelMultiPublicationJournal::open(wrongJournal,
                                                                       manifest);
    BOOST_CHECK(!journal.metaCommitted());
    BOOST_CHECK(journal.parts().empty());
  }
}


BOOST_AUTO_TEST_CASE(StagedOpenExpandsOnlyTheSelectedParts)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "staged-journal.json";
  const auto manifest = makeManifest();
  MemoryRepository repository;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto result = nativePublishStoredModelMultiPart(
    keys, ndn::Name("/ndnsf/spec273/publisher"), ndn::Name("/ndnsf/spec273/repo"),
    ndn::Name("/ndnsf/spec273/publisher/model/meta"), manifest, journalPath,
    [&] (const NativeStoredModelPart& part) {
      return publishWeightPart(keys, repository, part.partId, manifest.modelDigest);
    }, repository.io());

  std::vector<std::string> fetched;
  auto traced = repository.io();
  auto fetch = traced.fetch;
  traced.fetch = [&] (const std::vector<ndn::Name>& names) {
    for (const auto& name : names) fetched.push_back(name.toUri());
    return fetch(names);
  };
  for (const auto& part : result.handle.parts) {
    BOOST_CHECK(part.publication.producer.isPrefixOf(part.publication.rootName));
    BOOST_CHECK(!part.publication.rootWireDigest.empty());
  }
  const auto views = nativeExpandSelectedModelParts(result.handle, traced, {"1"});
  BOOST_REQUIRE_EQUAL(views.size(), 1u);
  BOOST_CHECK_EQUAL(views.front().partId, "1");
  const auto reopened = nativeLoadStoredModelManifest(result.handle, repository.io());
  BOOST_REQUIRE_EQUAL(reopened.parts.size(), 2u);

  // The unselected part's catalog/objects were never fetched.
  for (const auto& uri : fetched)
    BOOST_CHECK_MESSAGE(uri.find("/part-2/") == std::string::npos,
                        "unselected part was fetched: " << uri);
  BOOST_CHECK(!fetched.empty());

  const auto metaNames = nativeOpenStoredModelMetadata(result.handle, traced).readObjectNames;
  BOOST_REQUIRE(!metaNames.empty());
  fetched.clear();
  const auto wrongPart = [](const StoredModelManifestError& error) {
    return std::string(error.what()).find("DI_STORED_MANIFEST_HANDLE_PARTS") != std::string::npos;
  };
  auto wrongRoot = result.handle;
  wrongRoot.parts.at(1).publication.rootWireDigest = digest('d');
  BOOST_CHECK_EXCEPTION(nativeOpenStoredModelMetadata(wrongRoot, traced),
                        StoredModelManifestError, wrongPart);
  BOOST_CHECK_EQUAL_COLLECTIONS(fetched.begin(), fetched.end(), metaNames.begin(), metaNames.end());
  fetched.clear();
  auto wrongRepository = result.handle;
  wrongRepository.parts.at(1).publication.repository = ndn::Name("/another-repo");
  BOOST_CHECK_EXCEPTION(nativeExpandSelectedModelParts(wrongRepository, traced, {"1"}),
                        StoredModelManifestError, wrongPart);
  BOOST_CHECK_EQUAL_COLLECTIONS(fetched.begin(), fetched.end(), metaNames.begin(), metaNames.end());
  fetched.clear();
  BOOST_CHECK_THROW(nativeExpandSelectedModelParts(result.handle, traced, {"1", "9"}),
                    StoredModelManifestError);
  BOOST_CHECK_EQUAL_COLLECTIONS(fetched.begin(), fetched.end(), metaNames.begin(), metaNames.end());

  const auto& part1Object = views.front().catalog.objects().begin()->second.object;
  const auto plaintext = nativeReadSelectedModelObject(views, part1Object.name,
                                                       repository.io());
  BOOST_CHECK_EQUAL(std::string(plaintext.begin(), plaintext.end()), "part payload 1");
  const auto& part2Object = result.handle.parts.at(1).publication;
  (void)part2Object;
  const auto part2Catalog = nativeLoadStoredModelCatalog(result.handle.parts.at(1).publication,
    repository.io());
  const auto unselected = part2Catalog.objects().begin()->second.object.name;
  BOOST_CHECK_THROW(nativeReadSelectedModelObject(views, unselected, repository.io()),
                    std::exception);
  BOOST_CHECK_THROW(nativeExpandSelectedModelParts(result.handle, repository.io(), {}),
                    std::exception);
  BOOST_CHECK_THROW(nativeExpandSelectedModelParts(result.handle, repository.io(),
                                                  {"1", "1"}),
                    std::exception);
  BOOST_CHECK_THROW(nativeExpandSelectedModelParts(result.handle, repository.io(), {"9"}),
                    std::exception);
}


BOOST_AUTO_TEST_CASE(PublicationRejectsAPartFromAnotherModel)
{
  ScratchRoot scratch;
  const auto journalPath = scratch.path() / "cross-model-journal.json";
  const auto manifest = makeManifest();
  MemoryRepository repository;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  BOOST_CHECK_THROW(nativePublishStoredModelMultiPart(
                      keys, ndn::Name("/ndnsf/spec273/publisher"),
                      ndn::Name("/ndnsf/spec273/repo"),
                      ndn::Name("/ndnsf/spec273/publisher/model/meta"), manifest, journalPath,
                      [&] (const NativeStoredModelPart& part) {
                        // Same shape, wrong model identity.
                        return publishWeightPart(keys, repository, part.partId, digest('7'));
                      }, repository.io()),
                    StoredModelManifestError);
  const auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
  BOOST_CHECK(journal.parts().empty());
  BOOST_CHECK(!journal.metaCommitted());
}

BOOST_AUTO_TEST_CASE(ManifestRejectsACoverageDigestAliasMismatch)
{
  auto manifest = makeManifest();
  manifest.parts.at(0).coverageDigest = digest('9');
  BOOST_CHECK_THROW(nativeEncodeStoredModelManifest(manifest), StoredModelManifestError);

  // A consistent alias round-trips unchanged.
  auto consistent = makeManifest();
  consistent.parts.at(0).coverageDigest = consistent.parts.at(0).catalogDigest;
  const auto wire = nativeEncodeStoredModelManifest(consistent);
  const auto decoded = nativeDecodeStoredModelManifest(wire);
  BOOST_CHECK_EQUAL(decoded.parts.at(0).catalogDigest,
                    consistent.parts.at(0).catalogDigest);
  BOOST_CHECK_EQUAL(nativeEncodeStoredModelManifest(decoded), wire);
}

BOOST_AUTO_TEST_SUITE_END()
