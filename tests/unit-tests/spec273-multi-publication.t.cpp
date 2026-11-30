// Spec273 T10a (C11): multi-publication manifest contract.
//
// Covers the pure manifest layer that precedes the publication runtime:
// canonical encoding, digest stability, part/coverage/budget invariants,
// decode rejection of malformed or non-canonical input, and the per-role
// part selection used by T12's assignment-scoped reads.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-multi-publication.hpp"

#include <boost/test/unit_test.hpp>

#include <ndn-cxx/data.hpp>
#include <ndn-cxx/security/key-chain.hpp>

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
  manifest.modelKey = "/deepseek/spec273/full";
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
  emptyKey.modelKey.clear();
  expectFailure(emptyKey, "DI_STORED_MANIFEST_MODEL_KEY");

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
  const std::string needle = "\"modelKey\":";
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
    manifest, "/deepseek/spec273/pipeline/stage/0");
  BOOST_CHECK_EQUAL(stage0.size(), 1u);
  BOOST_CHECK_EQUAL(stage0.at(0), "1");

  const auto stage1 = nativeStoredModelPartsForRole(
    manifest, "/deepseek/spec273/pipeline/stage/1");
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
                decoded, "/deepseek/spec273/pipeline/stage/0").size() == 1);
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
  const std::vector<std::string> ids = {"meta-catalog", "plain-manifest", "manifest"};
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

BOOST_AUTO_TEST_SUITE_END()
