// Installed-contract check for the storage layer: build a preserved manifest from
// Producer-signed packets, commit each wire through the atomic original-packet entry,
// then reopen the store in a separate process and verify every packet comes back
// unchanged in bytes and in signature type.
//
// This exercises RepoCore, not the RepoClient facade. The facade's publishData needs a
// persistent client bound to a ServiceUser and a live Face, so grant binding and
// read-side root/page verification are covered elsewhere.
#include <ndnsf-distributed-repo/FilesystemRepoStoreBackend.hpp>
#include <ndnsf-distributed-repo/RepoNode.hpp>
#include <ndn-service-framework/segment-manifest.hpp>

#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/util/sha256.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace repo = ndnsf_distributed_repo;
namespace nsf = ndn_service_framework;

static std::string
hex(const std::vector<uint8_t>& bytes)
{
  static constexpr char H[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (auto b : bytes) { out.push_back(H[b >> 4]); out.push_back(H[b & 15]); }
  return out;
}

int
main(int argc, char** argv)
{
  if (argc != 3) {
    std::cerr << "usage: manifest-roundtrip ROOT publish|read\n";
    return 2;
  }
  const fs::path root(argv[1]);
  const std::string action(argv[2]);
  const ndn::Name producer("/example/spec265/producer");
  const ndn::Name prefix = ndn::Name(producer).append("model").appendVersion(1);

  if (action == "publish") {
    ndn::KeyChain keyChain;
    ndn::security::Certificate cert;
    try {
      cert = keyChain.getPib().getIdentity(producer).getDefaultKey().getDefaultCertificate();
    }
    catch (...) {
      cert = keyChain.createIdentity(producer, ndn::RsaKeyParams(2048))
               .getDefaultKey().getDefaultCertificate();
    }
    keyChain.setDefaultIdentity(keyChain.getPib().getIdentity(producer));

    // Three Producer-owned packets with semantic names, each signed by the Producer.
    std::vector<ndn::Data> sources;
    for (uint32_t index = 0; index < 3; ++index) {
      ndn::Data packet(ndn::Name(prefix).append("layer").appendNumber(index));
      packet.setFreshnessPeriod(ndn::time::seconds(60));
      packet.setContent(ndn::Buffer{static_cast<uint8_t>(index), 0x5a, 0x01, 0x02});
      keyChain.sign(packet, ndn::security::signingByCertificate(cert));
      sources.push_back(packet);
    }

    nsf::SegmentManifestScope scope{producer, prefix};
    const auto& encodedPrefix = scope.objectPrefix.wireEncode();
    const auto binding = ndn::util::Sha256::computeDigest(
      ndn::span<const uint8_t>(encodedPrefix.data(), encodedPrefix.size()));
    std::copy(binding->begin(), binding->end(), scope.bindingDigest.begin());

    const auto publication = nsf::ManifestPublication::preserve(
      keyChain, ndn::security::signingByCertificate(cert), scope,
      {static_cast<uint32_t>(sources.size()), 8U << 20, static_cast<uint32_t>(sources.size())},
      ndn::span<const ndn::Data>(sources), {}, ndn::time::seconds(60));
    if (!publication.preservesOriginalPackets()) {
      std::cerr << "manifest did not preserve the producer packets\n";
      return 1;
    }

    repo::StorageCapability capability;
    capability.repoNode = "/example/spec265/repo";
    capability.repoMode = "persistent";
    capability.freeBytes = 64U << 20;
    auto store = std::make_shared<repo::FilesystemRepoStoreBackend>(
      (root / "objects").string(), capability.freeBytes, 1024, "spec265-installed",
      repo::FilesystemRecoveryPolicy::KEEP_UNCONFIRMED);
    auto node = std::make_shared<repo::RepoNode>(
      ndn::Name("/example/spec265/repo/service"), capability, store,
      capability.repoNode, capability.repoNode);

    // Commit every produced packet through the atomic original-packet entry point.
    // put() only accepts generic objects; a Data wire must go through putDataPacket.
    for (const auto& packet : publication.packets()) {
      const auto& wire = packet.wireEncode();
      node->core().putDataPacket(packet.getName().toUri(ndn::name::UriFormat::CANONICAL),
                                 std::vector<uint8_t>(wire.begin(), wire.end()),
                                 capability.repoNode, capability.repoNode);
    }

    std::ofstream meta((root / "expect.json").string());
    meta << "{\"root\":\"" << scope.rootName().toUri(ndn::name::UriFormat::CANONICAL)
         << "\",\"packets\":[";
    for (std::size_t i = 0; i < publication.packets().size(); ++i) {
      const auto& wire = publication.packets()[i].wireEncode();
      const auto digest = ndn::util::Sha256::computeDigest(
        ndn::span<const uint8_t>(wire.data(), wire.size()));
      if (i) meta << ",";
      meta << "{\"name\":\""
           << publication.packets()[i].getName().toUri(ndn::name::UriFormat::CANONICAL)
           << "\",\"sha256\":\"" << hex(std::vector<uint8_t>(digest->begin(), digest->end()))
           << "\",\"bytes\":" << wire.size() << "}";
    }
    meta << "]}\n";
    std::cout << "PUBLISHED packets=" << publication.packets().size()
              << " root=" << scope.rootName().toUri(ndn::name::UriFormat::CANONICAL) << "\n";
    return 0;
  }

  // read: reopen the store in this fresh process and check every byte.
  repo::StorageCapability capability;
  capability.repoNode = "/example/spec265/repo";
  capability.repoMode = "persistent";
  capability.freeBytes = 64U << 20;
  auto store = std::make_shared<repo::FilesystemRepoStoreBackend>(
    (root / "objects").string(), capability.freeBytes, 1024, "spec265-installed",
    repo::FilesystemRecoveryPolicy::KEEP_UNCONFIRMED);
  auto node = std::make_shared<repo::RepoNode>(
    ndn::Name("/example/spec265/repo/service"), capability, store,
    capability.repoNode, capability.repoNode);

  std::ifstream meta((root / "expect.json").string());
  std::string text((std::istreambuf_iterator<char>(meta)), std::istreambuf_iterator<char>());
  std::size_t position = 0, checked = 0, certificate = 0, digestSha256 = 0;
  while ((position = text.find("\"name\":\"", position)) != std::string::npos) {
    position += 8;
    const auto end = text.find('"', position);
    const std::string name = text.substr(position, end - position);
    const auto wire = node->core().getDataPacket(name);
    if (wire.empty()) {
      std::cerr << "missing object after reopen: " << name << "\n";
      return 1;
    }
    const auto digest = ndn::util::Sha256::computeDigest(
      ndn::span<const uint8_t>(wire.data(), wire.size()));
    const std::string got = hex(std::vector<uint8_t>(digest->begin(), digest->end()));
    const auto sha = text.find("\"sha256\":\"", end) + 10;
    const std::string want = text.substr(sha, text.find('"', sha) - sha);
    if (got != want) {
      std::cerr << "wire changed after reopen: " << name << "\n";
      return 1;
    }
    // A preserved manifest must keep the Producer's certificate signature; a Sha256
    // digest signature would mean the sources were re-signed on the way in.
    const ndn::Data packet{ndn::Block(ndn::span<const uint8_t>(wire.data(), wire.size()))};
    if (packet.getSignatureType() == ndn::tlv::DigestSha256) ++digestSha256;
    else ++certificate;
    ++checked;
    position = end;
  }
  std::cout << "READ_AFTER_RESTART verified=" << checked
            << " certificate=" << certificate << " digestSha256=" << digestSha256 << "\n";
  // Every packet must be the Producer's own certificate-signed wire.
  return (checked == 0 || digestSha256 != 0) ? 1 : 0;
}
