#ifndef NDNSF_SEGMENT_MANIFEST_HPP
#define NDNSF_SEGMENT_MANIFEST_HPP

#include <ndn-cxx/data.hpp>
#include <ndn-cxx/security/signing-info.hpp>

#include <array>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace ndn::security {
class KeyChain;
}

namespace ndn_service_framework {

class MessageValidator;

namespace detail {
class MemberSigning;
}

struct SegmentManifestScope
{
  ndn::Name producer;
  ndn::Name objectPrefix;
  std::array<uint8_t, 32> bindingDigest{};
  bool rootAtObjectPrefix = false;

  ndn::Name rootName() const;
  ndn::Name pageName(uint32_t page) const;
  ndn::Name sourceName(uint32_t segment) const;
};

struct SegmentManifestLimits
{
  uint32_t maxSourceSegments = 4096;
  uint64_t maxWireBytes = 0;
  std::optional<uint32_t> expectedSourceSegments;
};

/** Ordered source range for one manifest group, avoiding a final singleton. */
std::optional<std::pair<uint32_t, uint32_t>>
getSegmentManifestGroupRange(uint32_t sourceCount, uint32_t group);

class ManifestPublication
{
public:
  /** Prepare a complete original packet set in root, index, source order. */
  static ManifestPublication
  prepare(ndn::security::KeyChain& keyChain, const ndn::security::SigningInfo& signer,
          const SegmentManifestScope& scope, const SegmentManifestLimits& limits,
          ndn::span<const ndn::ConstBufferPtr> sources, ndn::span<const uint8_t> applicationManifest,
          ndn::time::milliseconds freshness,
          const std::function<void(ndn::Data&)>& packetAuthenticator = {});

  /** Prepare a manifest that keeps the Producer's own packets.
   *
   * Version 2 exists for objects whose packet names and signatures are part of the
   * application contract: model artifacts and protected KV checkpoints carry
   * typed name labels and per-packet Producer certificates. The sources are not
   * renamed or re-signed; the manifest only adds the root and page index over the
   * exact wires it was handed. */
  static ManifestPublication
  preserve(ndn::security::KeyChain& keyChain, const ndn::security::SigningInfo& signer,
           const SegmentManifestScope& scope, const SegmentManifestLimits& limits,
           ndn::span<const ndn::Data> sources, ndn::span<const uint8_t> applicationManifest,
           ndn::time::milliseconds freshness);

  const SegmentManifestScope& scope() const { return m_scope; }
  const std::vector<ndn::Data>& packets() const { return m_packets; }
  /** True when the manifest preserved the Producer's packets (version 2). */
  bool preservesOriginalPackets() const { return m_preservesSources; }

private:
  friend class ServiceProvider;

  /** Only the Provider's immutable direction MAC can run on the Face executor. */
  static ManifestPublication
  prepareImpl(ndn::security::KeyChain& keyChain, const ndn::security::SigningInfo& signer,
              const SegmentManifestScope& scope, const SegmentManifestLimits& limits,
              ndn::span<const ndn::ConstBufferPtr> sources,
              ndn::span<const uint8_t> applicationManifest, ndn::time::milliseconds freshness,
              const std::function<void(ndn::Data&)>& packetAuthenticator,
              detail::MemberSigning* signing);

  explicit ManifestPublication(SegmentManifestScope scope);

  SegmentManifestScope m_scope;
  std::vector<ndn::Data> m_packets;
  bool m_preservesSources = false;
};

/** A successful checked root and a fence tied to its validator's current trust state. */
class ValidatedManifestRoot
{
public:
  const ndn::Data& data() const { return m_data; }
  const ndn::Name& producer() const { return m_producer; }
  bool isCurrent() const { return m_isCurrent(); }
  /** True when the root was authenticated by its per-object MAC instead of a
   *  Producer signature (approved Spec 285 edge-salt exception). */
  bool isMacAuthenticated() const { return m_macAuthenticated; }

private:
  friend class MessageValidator;

  ValidatedManifestRoot(ndn::Data data, ndn::Name producer, std::function<bool()> isCurrent,
                       bool macAuthenticated = false)
    : m_data(std::move(data))
    , m_producer(std::move(producer))
    , m_isCurrent(std::move(isCurrent))
    , m_macAuthenticated(macAuthenticated)
  {
  }

  ndn::Data m_data;
  ndn::Name m_producer;
  std::function<bool()> m_isCurrent;
  bool m_macAuthenticated = false;
};

/** Per-operation index. All members must be checked before the caller completes the object. */
class SegmentManifestVerifier
{
public:
  static constexpr uint32_t MAX_SOURCE_PACKETS = 4096;
  static constexpr uint32_t SOURCE_PACKETS_PER_PAGE = 128;
  static bool hasRootContent(const ndn::Data& data);
  static constexpr uint32_t PRESERVED_SOURCE_PACKETS_PER_PAGE = 64;

  static constexpr uint32_t pageCountFor(uint32_t sourceCount, bool preserved = false)
  {
    const auto pageSize = preserved ? PRESERVED_SOURCE_PACKETS_PER_PAGE : SOURCE_PACKETS_PER_PAGE;
    return sourceCount <= SOURCE_PACKETS_PER_PAGE ? 0 : 1 + (sourceCount - 1) / pageSize;
  }

  SegmentManifestVerifier(ValidatedManifestRoot root, const SegmentManifestScope& scope,
                          const SegmentManifestLimits& limits);

  ndn::span<const uint8_t> applicationManifest() const;
  /** True when the root was produced by preserve(): sources keep the Producer names. */
  bool preservesOriginalPackets() const { return m_preservesSources; }
  uint32_t sourceCount() const { return static_cast<uint32_t>(m_sources.size()); }
  uint32_t pageCount() const { return static_cast<uint32_t>(m_pages.size()); }
  bool isCurrent() const { return m_root.isCurrent(); }

  ndn::Name pageFullName(uint32_t page) const;
  ndn::Name sourceFullName(uint32_t segment) const;
  uint32_t sourceWireSize(uint32_t segment) const;
  void acceptPage(uint32_t page, const ndn::Data& data);
  bool matchesSource(uint32_t segment, const ndn::Data& data) const;

private:
  struct Record
  {
    uint32_t wireSize;
    std::array<uint8_t, 32> digest;
  };

  static Record record(const ndn::Data& data);
  static ndn::Name fullName(ndn::Name name, const Record& record);
  static bool matches(const ndn::Data& data, const ndn::Name& fullName, const Record& record);

  /** One indexed source: its full wire, name and digest. */
  struct SourceEntry
  {
    Record record;
    ndn::Name name;
  };

  friend ManifestPublication;
  void requireCurrent() const;

  ValidatedManifestRoot m_root;
  SegmentManifestScope m_scope;
  ndn::span<const uint8_t> m_applicationManifest;
  std::vector<Record> m_pages;
  std::vector<std::optional<SourceEntry>> m_sources;
  /// Version 2: sources keep their Producer names and certificate signatures.
  bool m_preservesSources = false;
  uint64_t m_sourceWireBytes = 0;
  uint64_t m_indexedSourceWireBytes = 0;
  uint32_t m_indexedPages = 0;
  friend class ManifestPublication;
};

} // namespace ndn_service_framework

#endif // NDNSF_SEGMENT_MANIFEST_HPP
