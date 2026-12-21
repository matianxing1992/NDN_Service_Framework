#include "segment-manifest.hpp"

#include "detail/member-signing.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>

#include <ndn-cxx/encoding/encoding-buffer.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/util/sha256.hpp>

#include <algorithm>
#include <stdexcept>

namespace ndn_service_framework {
namespace {

constexpr uint32_t PAGE_SIZE = SegmentManifestVerifier::SOURCE_PACKETS_PER_PAGE;
constexpr uint8_t ROOT_MAGIC[] = {'N', 'D', 'S', 'M', 1};
constexpr uint8_t PAGE_MAGIC[] = {'N', 'D', 'S', 'I', 1};
// Version 2 keeps the Producer's own packets, so every source record carries the
// full name instead of an implicit digest appended to a generated segment name.
constexpr uint8_t ROOT_MAGIC_V2[] = {'N', 'D', 'S', 'M', 2};
constexpr uint8_t PAGE_MAGIC_V2[] = {'N', 'D', 'S', 'I', 2};

void
require(bool condition, const char* reason)
{
  if (!condition) {
    throw std::invalid_argument(reason);
  }
}

void
checkScope(const SegmentManifestScope& scope)
{
  require(!scope.producer.empty() && scope.producer.size() < scope.objectPrefix.size() &&
          scope.producer.isPrefixOf(scope.objectPrefix), "segment-manifest-scope");
}

void
checkCount(size_t count, const SegmentManifestLimits& limits)
{
  require(count >= 2 && count <= SegmentManifestVerifier::MAX_SOURCE_PACKETS && count <= limits.maxSourceSegments &&
          (!limits.expectedSourceSegments || count == *limits.expectedSourceSegments),
          "segment-manifest-source-count");
}

void
addBytes(uint64_t& total, uint64_t bytes, uint64_t limit)
{
  require(total <= limit && bytes <= limit - total, "segment-manifest-wire-budget");
  total += bytes;
}

class Reader
{
public:
  explicit Reader(const ndn::Block& content)
    : m_input(content.value_bytes())
  {
  }

  ndn::span<const uint8_t>
  take(size_t size)
  {
    require(size <= m_input.size(), "segment-manifest-truncated");
    const auto part = m_input.first(size);
    m_input = m_input.subspan(size);
    return part;
  }

  template<typename T>
  T
  integer()
  {
    T value = 0;
    for (const auto byte : take(sizeof(T))) {
      value = static_cast<T>((value << 8) | byte);
    }
    return value;
  }

  void
  magic(ndn::span<const uint8_t> expected)
  {
    const auto actual = take(expected.size());
    require(std::equal(actual.begin(), actual.end(), expected.begin()), "segment-manifest-format");
  }

  ndn::Name
  name()
  {
    const auto encoded = take(integer<uint16_t>());
    const ndn::Block block(encoded);
    require(block.size() == encoded.size(), "segment-manifest-name-frame");
    return ndn::Name(block);
  }

  std::array<uint8_t, 32>
  digest()
  {
    std::array<uint8_t, 32> result{};
    const auto value = take(result.size());
    std::copy(value.begin(), value.end(), result.begin());
    return result;
  }

  void
  finish() const
  {
    require(m_input.empty(), "segment-manifest-trailing-bytes");
  }

private:
  ndn::span<const uint8_t> m_input;
};

template<typename T>
void
appendInteger(std::vector<uint8_t>& output, T value)
{
  for (size_t shift = sizeof(T); shift > 0; --shift) {
    output.push_back(static_cast<uint8_t>(value >> ((shift - 1) * 8)));
  }
}

void
appendName(std::vector<uint8_t>& output, const ndn::Name& name)
{
  const auto& encoded = name.wireEncode();
  require(encoded.size() <= ndn::MAX_NDN_PACKET_SIZE, "segment-manifest-name-size");
  appendInteger(output, static_cast<uint16_t>(encoded.size()));
  output.insert(output.end(), encoded.begin(), encoded.end());
}

void
checkWireSize(uint32_t size)
{
  require(size != 0 && size <= ndn::MAX_NDN_PACKET_SIZE, "segment-manifest-packet-size");
}

size_t
compactSignedWire(ndn::Data& data)
{
  const auto& wire = data.wireEncode();
  const auto size = wire.size();
  checkWireSize(static_cast<uint32_t>(size));
  // A signed packet can retain the encoder's expanded buffer. Copy the exact
  // wire before the manifest records its implicit digest and keeps it alive.
  if (wire.getBuffer()->capacity() > 2 * size)
    data.wireDecode(ndn::Block(ndn::span<const uint8_t>(wire.data(), size)));
  return size;
}

bool
hasCertificateSignature(const ndn::Data& data)
{
  return (data.getSignatureType() == ndn::tlv::SignatureSha256WithRsa ||
          data.getSignatureType() == ndn::tlv::SignatureSha256WithEcdsa) &&
         data.getSignatureInfo().hasKeyLocator();
}

} // namespace

namespace {

// A preserved (version 2) source record is the packet's full name plus its wire size
// and digest. The name is stored so the reader can match a packet the Producer named,
// rather than the "<prefix>/DATA/seg=i" shape version 1 generates.
void
appendPreservedRecord(std::vector<uint8_t>& encoded, uint32_t index, const ndn::Data& data)
{
  // Same record shape as the version 1 index, preceded by the packet's own name.
  const auto size = static_cast<uint32_t>(data.wireEncode().size());
  checkWireSize(size);
  appendInteger(encoded, index);
  appendName(encoded, data.getName());
  appendInteger(encoded, size);
  const auto& fullName = data.getFullName();
  const auto digest = fullName.get(-1).value_bytes();
  encoded.insert(encoded.end(), digest.begin(), digest.end());
}

} // namespace

ManifestPublication
ManifestPublication::preserve(ndn::security::KeyChain& keyChain,
                              const ndn::security::SigningInfo& signer,
                              const SegmentManifestScope& scope,
                              const SegmentManifestLimits& limits,
                              ndn::span<const ndn::Data> sources,
                              ndn::span<const uint8_t> applicationManifest,
                              ndn::time::milliseconds freshness)
{
  checkScope(scope);
  checkCount(sources.size(), limits);
  require(applicationManifest.size() <= ndn::MAX_NDN_PACKET_SIZE,
          "segment-manifest-app-size");
  const auto count = static_cast<uint32_t>(sources.size());
  const uint32_t pageCount = SegmentManifestVerifier::pageCountFor(count, true);
  ManifestPublication result(scope);
  result.m_preservesSources = true;
  result.m_packets.reserve(1 + pageCount + count);
  result.m_packets.emplace_back(scope.rootName());
  for (uint32_t page = 0; page < pageCount; ++page)
    result.m_packets.emplace_back(scope.pageName(page));

  uint64_t sourceWireBytes = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const auto& source = sources[i];
    require(scope.producer.isPrefixOf(source.getName()) && source.getName() != scope.producer,
            "segment-manifest-preserved-source-owner");
    require(source.wireEncode().size() != 0, "segment-manifest-source-content-size");
    // Keep the Producer's packet unchanged: same name, same signature, same wire.
    result.m_packets.push_back(source);
    sourceWireBytes += source.wireEncode().size();
    require(sourceWireBytes <= limits.maxWireBytes, "segment-manifest-wire-budget");
  }

  auto totalWireBytes = sourceWireBytes;
  for (uint32_t page = 0; page < pageCount; ++page) {
    const auto start = page * SegmentManifestVerifier::PRESERVED_SOURCE_PACKETS_PER_PAGE;
    const auto size = std::min(SegmentManifestVerifier::PRESERVED_SOURCE_PACKETS_PER_PAGE,
                               count - start);
    std::vector<uint8_t> content(std::begin(PAGE_MAGIC_V2), std::end(PAGE_MAGIC_V2));
    appendInteger(content, page);
    appendInteger(content, start);
    appendInteger(content, static_cast<uint16_t>(size));
    // The wire budget also bounds unusually long names within a page.
    for (uint32_t i = start; i < start + size; ++i)
      appendPreservedRecord(content, i, result.m_packets[1 + pageCount + i]);
    auto& data = result.m_packets[1 + page];
    data.setFreshnessPeriod(freshness).setContent(content);
    keyChain.sign(data, ndn::security::signingWithSha256());
    addBytes(totalWireBytes, compactSignedWire(data), limits.maxWireBytes);
  }

  std::vector<uint8_t> content(std::begin(ROOT_MAGIC_V2), std::end(ROOT_MAGIC_V2));
  content.push_back(pageCount == 0 ? 0 : 1);
  appendName(content, scope.producer);
  appendName(content, scope.objectPrefix);
  content.insert(content.end(), scope.bindingDigest.begin(), scope.bindingDigest.end());
  appendInteger(content, count);
  appendInteger(content, sourceWireBytes);
  appendInteger(content, static_cast<uint32_t>(applicationManifest.size()));
  content.insert(content.end(), applicationManifest.begin(), applicationManifest.end());
  const auto records = pageCount == 0 ? count : pageCount;
  appendInteger(content, static_cast<uint16_t>(records));
  for (uint32_t i = 0; i < records; ++i) {
    if (pageCount == 0) {
      appendPreservedRecord(content, i, result.m_packets[i + 1]);
    }
    else {
      // A paged root indexes pages, not sources, so only size and digest are needed.
      const auto entry = SegmentManifestVerifier::record(result.m_packets[i + 1]);
      appendInteger(content, i);
      appendInteger(content, entry.wireSize);
      content.insert(content.end(), entry.digest.begin(), entry.digest.end());
    }
  }

  auto& root = result.m_packets.front();
  root.setFreshnessPeriod(freshness).setContent(content);
  keyChain.sign(root, signer);
  require(hasCertificateSignature(root), "segment-manifest-root-signature");
  addBytes(totalWireBytes, compactSignedWire(root), limits.maxWireBytes);
  return result;
}

std::optional<std::pair<uint32_t, uint32_t>>
getSegmentManifestGroupRange(uint32_t sourceCount, uint32_t group)
{
  constexpr auto GROUP_SIZE = SegmentManifestVerifier::MAX_SOURCE_PACKETS;
  const auto offset = static_cast<uint64_t>(group) * GROUP_SIZE;
  if (offset >= sourceCount)
    return std::nullopt;
  auto first = static_cast<uint32_t>(offset);
  auto count = std::min(GROUP_SIZE, sourceCount - first);
  if (count == 1 && first != 0) {
    --first;
    ++count;
  }
  else if (sourceCount - first == GROUP_SIZE + 1) {
    --count;
  }
  return std::make_pair(first, count);
}

ndn::Name
SegmentManifestScope::rootName() const
{
  ndn::Name name(objectPrefix);
  if (!rootAtObjectPrefix)
    name.append("MANIFEST");
  return name;
}

ndn::Name
SegmentManifestScope::pageName(uint32_t page) const
{
  auto name = rootName();
  name.append("PAGE").append(std::to_string(page));
  return name;
}

ndn::Name
SegmentManifestScope::sourceName(uint32_t segment) const
{
  static const ndn::name::Component data("DATA");
  ndn::Name name(objectPrefix);
  name.append(data).appendSegment(segment);
  return name;
}

ManifestPublication::ManifestPublication(SegmentManifestScope scope)
  : m_scope(std::move(scope))
{
}

ManifestPublication
ManifestPublication::prepare(ndn::security::KeyChain& keyChain, const ndn::security::SigningInfo& signer,
                             const SegmentManifestScope& scope, const SegmentManifestLimits& limits,
                             ndn::span<const ndn::ConstBufferPtr> sources,
                             ndn::span<const uint8_t> applicationManifest,
                             ndn::time::milliseconds freshness,
                             const std::function<void(ndn::Data&)>& packetAuthenticator)
{
  return prepareImpl(keyChain, signer, scope, limits, sources, applicationManifest, freshness,
                     packetAuthenticator, nullptr);
}

ManifestPublication
ManifestPublication::prepareImpl(ndn::security::KeyChain& keyChain,
                                 const ndn::security::SigningInfo& signer,
                                 const SegmentManifestScope& scope,
                                 const SegmentManifestLimits& limits,
                                 ndn::span<const ndn::ConstBufferPtr> sources,
                                 ndn::span<const uint8_t> applicationManifest,
                                 ndn::time::milliseconds freshness,
                                 const std::function<void(ndn::Data&)>& packetAuthenticator,
                                 detail::MemberSigning* signing)
{
  // When a packet authenticator is supplied every packet -- root, pages and
  // sources -- is authenticated by it instead of the Producer key chain.
  const auto authenticate = [&] (ndn::Data& data, bool isRoot) {
    if (packetAuthenticator) {
      packetAuthenticator(data);
      return;
    }
    keyChain.sign(data, isRoot ? signer : ndn::security::signingWithSha256());
  };
  checkScope(scope);
  checkCount(sources.size(), limits);
  require(applicationManifest.size() <= ndn::MAX_NDN_PACKET_SIZE, "segment-manifest-app-size");
  // Diagnostic only (NDNSF_MANIFEST_PREPARE_TIMING): split prepare into
  // sources / pages / root so one run shows where publication time goes.
  const bool timePrepare = std::getenv("NDNSF_MANIFEST_PREPARE_TIMING") != nullptr;
  const auto prepareStarted = std::chrono::steady_clock::now();
  std::chrono::steady_clock::duration sourcesTime{};
  std::chrono::steady_clock::duration pagesTime{};
  std::chrono::steady_clock::duration rootTime{};
  const auto count = static_cast<uint32_t>(sources.size());
  const uint32_t pageCount = SegmentManifestVerifier::pageCountFor(count);
  ManifestPublication result(scope);
  result.m_packets.reserve(1 + pageCount + count);
  result.m_packets.emplace_back(scope.rootName());
  for (uint32_t page = 0; page < pageCount; ++page) {
    result.m_packets.emplace_back(scope.pageName(page));
  }

  const auto appendRecord = [] (auto& encoded, uint32_t index, const ndn::Data& data) {
    const auto entry = SegmentManifestVerifier::record(data);
    appendInteger(encoded, index);
    appendInteger(encoded, entry.wireSize);
    encoded.insert(encoded.end(), entry.digest.begin(), entry.digest.end());
  };

  uint64_t sourceWireBytes = 0;
  const auto sourcesStarted = std::chrono::steady_clock::now();
  // The publisher constructs names and signs the root with its KeyChain.
  // The Face may assist with independent source packets, never the KeyChain.
  constexpr uint32_t BATCH_SIZE = 2 * detail::MemberSigning::MAX_ASSIST;
  constexpr uint32_t MIN_SHARED_PACKETS = 3;
  constexpr size_t MIN_SHARED_BYTES = 16 * 1024;
  const uint32_t batchSize = signing ? BATCH_SIZE : 1;
  for (uint32_t first = 0; first < count; first += batchSize) {
    const auto size = std::min(batchSize, count - first);
    const auto offset = result.m_packets.size();
    size_t bytes = 0;
    for (uint32_t i = first; i < first + size; ++i) {
      const auto& payload = sources[i];
      require(payload && payload->size() <= ndn::MAX_NDN_PACKET_SIZE,
              "segment-manifest-source-content-size");
      bytes += payload->size();
      auto& data = result.m_packets.emplace_back(scope.sourceName(i));
      data.setFinalBlock(ndn::name::Component::fromSegment(count - 1));
      data.setFreshnessPeriod(freshness).setContent(payload);
    }

    // A Face wakeup costs more than it saves on small batches. Join before
    // summing the wire budget, appending more packets or building the index.
    if (signing && size >= MIN_SHARED_PACKETS && bytes >= MIN_SHARED_BYTES) {
      signing->run(size, [&] (size_t i) {
        auto& data = result.m_packets[offset + i];
        if (packetAuthenticator) {
          packetAuthenticator(data);
        }
        else {
          // Digest-only members are committed by the signed root. Use the
          // ndn-cxx two-step encoder on this packet's private storage.
          data.setSignatureInfo(ndn::SignatureInfo(ndn::tlv::DigestSha256));
          ndn::EncodingBuffer encoder;
          data.wireEncode(encoder, true);
          const auto digest = ndn::util::Sha256::computeDigest({encoder.data(), encoder.size()});
          data.wireEncode(encoder, *digest);
        }
        compactSignedWire(data);
        // Cache the implicit digest for appendRecord only after fixing the wire.
        data.getFullName();
      });
      for (uint32_t i = 0; i < size; ++i)
        addBytes(sourceWireBytes, result.m_packets[offset + i].wireEncode().size(),
                 limits.maxWireBytes);
    }
    else {
      for (uint32_t i = 0; i < size; ++i) {
        auto& data = result.m_packets[offset + i];
        authenticate(data, false);
        addBytes(sourceWireBytes, compactSignedWire(data), limits.maxWireBytes);
      }
    }
  }

  sourcesTime = std::chrono::steady_clock::now() - sourcesStarted;
  const auto pagesStarted = std::chrono::steady_clock::now();
  auto totalWireBytes = sourceWireBytes;
  for (uint32_t page = 0; page < pageCount; ++page) {
    const auto start = page * PAGE_SIZE;
    const auto size = std::min(PAGE_SIZE, count - start);
    std::vector<uint8_t> content(std::begin(PAGE_MAGIC), std::end(PAGE_MAGIC));
    appendInteger(content, page);
    appendInteger(content, start);
    appendInteger(content, static_cast<uint16_t>(size));
    for (uint32_t i = start; i < start + size; ++i) {
      appendRecord(content, i, result.m_packets[1 + pageCount + i]);
    }
    auto& data = result.m_packets[1 + page];
    data.setFreshnessPeriod(freshness).setContent(content);
    authenticate(data, false);
    addBytes(totalWireBytes, compactSignedWire(data), limits.maxWireBytes);
  }

  std::vector<uint8_t> content(std::begin(ROOT_MAGIC), std::end(ROOT_MAGIC));
  content.push_back(pageCount == 0 ? 0 : 1);
  appendName(content, scope.producer);
  appendName(content, scope.objectPrefix);
  content.insert(content.end(), scope.bindingDigest.begin(), scope.bindingDigest.end());
  appendInteger(content, count);
  appendInteger(content, sourceWireBytes);
  appendInteger(content, static_cast<uint32_t>(applicationManifest.size()));
  content.insert(content.end(), applicationManifest.begin(), applicationManifest.end());
  const auto records = pageCount == 0 ? count : pageCount;
  appendInteger(content, static_cast<uint16_t>(records));
  for (uint32_t i = 0; i < records; ++i) {
    appendRecord(content, i, result.m_packets[i + 1]);
  }

  pagesTime = std::chrono::steady_clock::now() - pagesStarted;
  const auto rootStarted = std::chrono::steady_clock::now();
  auto& root = result.m_packets.front();
  root.setFreshnessPeriod(freshness).setContent(content);
  authenticate(root, true);
  rootTime = std::chrono::steady_clock::now() - rootStarted;
  if (timePrepare) {
    const auto ms = [] (auto d) {
      return std::chrono::duration<double, std::milli>(d).count();
    };
    std::cout << "NDNSF_MANIFEST_PREPARE_MS sources=" << ms(sourcesTime)
              << " pages=" << ms(pagesTime) << " root=" << ms(rootTime)
              << " total=" << ms(std::chrono::steady_clock::now() - prepareStarted)
              << " sources_count=" << count << " pages_count=" << pageCount
              << std::endl;
  }
  require(packetAuthenticator || hasCertificateSignature(root),
          "segment-manifest-root-signature");
  addBytes(totalWireBytes, compactSignedWire(root), limits.maxWireBytes);
  return result;
}

bool
SegmentManifestVerifier::hasRootContent(const ndn::Data& data)
{
  const auto content = data.getContent().value_bytes();
  return content.size() >= sizeof(ROOT_MAGIC) &&
         (std::equal(std::begin(ROOT_MAGIC), std::end(ROOT_MAGIC), content.begin()) ||
          std::equal(std::begin(ROOT_MAGIC_V2), std::end(ROOT_MAGIC_V2), content.begin()));
}

SegmentManifestVerifier::SegmentManifestVerifier(ValidatedManifestRoot root,
                                                 const SegmentManifestScope& scope,
                                                 const SegmentManifestLimits& limits)
  : m_root(std::move(root))
  , m_scope(scope)
{
  checkScope(scope);
  requireCurrent();
  const auto& data = m_root.data();
  require(m_root.producer() == scope.producer && data.getName() == scope.rootName() &&
          !data.getFinalBlock() &&
          (m_root.isMacAuthenticated() || hasCertificateSignature(data)),
          "segment-manifest-root");
  const auto rootSize = data.wireEncode().size();
  checkWireSize(static_cast<uint32_t>(rootSize));
  Reader reader(data.getContent());
  // Version 2 keeps the Producer's packets, so its records carry full names. The
  // magic selects the layout; nothing else about the root differs.
  // take() already consumed the magic, so the layout is decided here rather than by
  // a second magic() read.
  const auto magic = reader.take(sizeof(ROOT_MAGIC));
  const bool preserved = std::equal(std::begin(ROOT_MAGIC_V2), std::end(ROOT_MAGIC_V2),
                                    magic.begin());
  require(preserved || std::equal(std::begin(ROOT_MAGIC), std::end(ROOT_MAGIC),
                                  magic.begin()),
          "segment-manifest-format");
  m_preservesSources = preserved;
  const auto layout = reader.integer<uint8_t>();
  require(reader.name() == scope.producer && reader.name() == scope.objectPrefix &&
          reader.digest() == scope.bindingDigest, "segment-manifest-binding");
  const auto count = reader.integer<uint32_t>();
  checkCount(count, limits);
  const bool paged = count > PAGE_SIZE;
  require(layout == (paged ? 1 : 0), "segment-manifest-layout");
  require(!preserved || paged == (layout == 1), "segment-manifest-preserved-layout");
  m_sourceWireBytes = reader.integer<uint64_t>();
  require(m_sourceWireBytes >= count &&
          m_sourceWireBytes <= uint64_t{count} * ndn::MAX_NDN_PACKET_SIZE,
          "segment-manifest-source-wire-size");
  auto totalWireBytes = m_sourceWireBytes;
  addBytes(totalWireBytes, rootSize, limits.maxWireBytes);
  m_applicationManifest = reader.take(reader.integer<uint32_t>());
  const auto records = reader.integer<uint16_t>();
  require(records == (paged ? pageCountFor(count, preserved) : count),
          "segment-manifest-record-count");

  m_sources.resize(count);
  for (uint32_t i = 0; i < records; ++i) {
    require(reader.integer<uint32_t>() == i, "segment-manifest-record-index");
    // A preserved record names the Producer's packet; a generated record indexes the
    // "<prefix>/DATA/seg=i" name the version 1 layout synthesises.
    const auto sourceName = preserved && !paged ? reader.name() : ndn::Name{};
    require(!preserved || paged ||
            (m_scope.producer.isPrefixOf(sourceName) && sourceName != m_scope.producer),
            "segment-manifest-preserved-source-owner");
    const Record entry{reader.integer<uint32_t>(), reader.digest()};
    checkWireSize(entry.wireSize);
    if (paged) {
      addBytes(totalWireBytes, entry.wireSize, limits.maxWireBytes);
      m_pages.push_back(entry);
    }
    else {
      addBytes(m_indexedSourceWireBytes, entry.wireSize, m_sourceWireBytes);
      m_sources[i] = SourceEntry{entry, sourceName};
    }
  }
  reader.finish();
  require(paged || m_indexedSourceWireBytes == m_sourceWireBytes,
          "segment-manifest-source-wire-size");
}

SegmentManifestVerifier::Record
SegmentManifestVerifier::record(const ndn::Data& data)
{
  const auto size = static_cast<uint32_t>(data.wireEncode().size());
  checkWireSize(size);
  Record result{size, {}};
  const auto digest = data.getFullName().get(-1).value_bytes();
  std::copy(digest.begin(), digest.end(), result.digest.begin());
  return result;
}

ndn::Name
SegmentManifestVerifier::fullName(ndn::Name name, const Record& entry)
{
  name.appendImplicitSha256Digest(entry.digest);
  return name;
}

bool
SegmentManifestVerifier::matches(const ndn::Data& data, const ndn::Name& name, const Record& entry)
{
  return data.wireEncode().size() == entry.wireSize && data.getFullName() == name;
}

void
SegmentManifestVerifier::requireCurrent() const
{
  require(isCurrent(), "segment-manifest-root-expired");
}

ndn::span<const uint8_t>
SegmentManifestVerifier::applicationManifest() const
{
  requireCurrent();
  return m_applicationManifest;
}

ndn::Name
SegmentManifestVerifier::pageFullName(uint32_t page) const
{
  requireCurrent();
  return fullName(m_scope.pageName(page), m_pages.at(page));
}

ndn::Name
SegmentManifestVerifier::sourceFullName(uint32_t segment) const
{
  requireCurrent();
  const auto& source = m_sources.at(segment);
  require(source.has_value(), "segment-manifest-source-index-unavailable");
  return fullName(m_preservesSources ? source->name : m_scope.sourceName(segment),
                  source->record);
}

uint32_t
SegmentManifestVerifier::sourceWireSize(uint32_t segment) const
{
  requireCurrent();
  const auto& source = m_sources.at(segment);
  require(source.has_value(), "segment-manifest-source-index-unavailable");
  return source->record.wireSize;
}

void
SegmentManifestVerifier::acceptPage(uint32_t page, const ndn::Data& data)
{
  const auto name = pageFullName(page);
  const auto expectedType = m_root.isMacAuthenticated()
    ? ndn::tlv::SignatureHmacWithSha256 : ndn::tlv::DigestSha256;
  require(!data.getFinalBlock() && data.getSignatureType() == expectedType &&
          matches(data, name, m_pages.at(page)),
          "segment-manifest-page-mismatch");
  const auto pageSize = m_preservesSources ? PRESERVED_SOURCE_PACKETS_PER_PAGE : PAGE_SIZE;
  const auto start = page * pageSize;
  require(!m_sources[start], "segment-manifest-duplicate-page");
  const auto count = std::min(pageSize, sourceCount() - start);
  Reader reader(data.getContent());
  reader.magic(m_preservesSources ? ndn::span<const uint8_t>(PAGE_MAGIC_V2)
                                  : ndn::span<const uint8_t>(PAGE_MAGIC));
  require(reader.integer<uint32_t>() == page && reader.integer<uint32_t>() == start &&
          reader.integer<uint16_t>() == count, "segment-manifest-page-range");

  std::vector<SourceEntry> entries;
  entries.reserve(count);
  auto indexedBytes = m_indexedSourceWireBytes;
  for (uint32_t i = start; i < start + count; ++i) {
    require(reader.integer<uint32_t>() == i, "segment-manifest-record-index");
    const auto sourceName = m_preservesSources ? reader.name() : ndn::Name{};
    require(!m_preservesSources ||
            (m_scope.producer.isPrefixOf(sourceName) && sourceName != m_scope.producer),
            "segment-manifest-preserved-source-owner");
    const Record entry{reader.integer<uint32_t>(), reader.digest()};
    checkWireSize(entry.wireSize);
    addBytes(indexedBytes, entry.wireSize, m_sourceWireBytes);
    entries.push_back(SourceEntry{entry, sourceName});
  }
  reader.finish();
  if (m_indexedPages + 1 == pageCount()) {
    require(indexedBytes == m_sourceWireBytes, "segment-manifest-source-wire-size");
  }
  requireCurrent();
  std::copy(entries.begin(), entries.end(), m_sources.begin() + start);
  m_indexedSourceWireBytes = indexedBytes;
  ++m_indexedPages;
}

bool
SegmentManifestVerifier::matchesSource(uint32_t segment, const ndn::Data& data) const
{
  if (!isCurrent() || segment >= sourceCount() || !m_sources[segment]) {
    return false;
  }
  const auto& source = *m_sources[segment];
  const auto& entry = source.record;
  if (m_preservesSources) {
    // A preserved source keeps the Producer's own name and signature, so the check is
    // the name the root recorded plus the wire size and the full-wire digest. The
    // signature itself is the application's to verify; this only proves the bytes.
    if (data.getName() != source.name || data.wireEncode().size() != entry.wireSize)
      return false;
    const auto digest = data.getFullName()[-1].value_bytes();
    return std::equal(digest.begin(), digest.end(), entry.digest.begin(), entry.digest.end()) &&
           isCurrent();
  }
  static const ndn::name::Component sourceComponent("DATA");
  const auto& name = data.getName();
  // The admitted root commits the original wire through the authenticated
  // digest chain, including the source's signature type.
  const auto expectedType = m_root.isMacAuthenticated()
    ? ndn::tlv::SignatureHmacWithSha256 : ndn::tlv::DigestSha256;
  // Match the exact typed name and then compare the same full-wire digest.
  // The already-encoded Data caches its implicit digest after Interest matching.
  if (name.size() != m_scope.objectPrefix.size() + 2 ||
      !m_scope.objectPrefix.isPrefixOf(name) || name[-2] != sourceComponent ||
      name[-1] != ndn::name::Component::fromSegment(segment) ||
      data.getFinalBlock() != ndn::name::Component::fromSegment(sourceCount() - 1) ||
      data.getSignatureType() != expectedType ||
      data.wireEncode().size() != entry.wireSize) {
    return false;
  }
  const auto digest = data.getFullName()[-1].value_bytes();
  return std::equal(digest.begin(), digest.end(), entry.digest.begin(), entry.digest.end()) &&
         isCurrent();
}

} // namespace ndn_service_framework
