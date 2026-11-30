// Spec 273 T13 scale probe: publish the real 11.86 GB 1017 cut1 component as two
// C11 parts into a disk-backed original-packet store, then reopen it from a fresh
// instance (simulated Repo restart) and read every object back, measuring the
// local publish/read throughput. This is a pipeline-scale check, not a Repo
// service or network measurement.
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-multi-publication.hpp"

#include <onnx/onnx_pb.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace ndnsf::di;

std::uint64_t
elementBytes(int dataType)
{
  switch (dataType) {
    case onnx::TensorProto::FLOAT:
    case onnx::TensorProto::INT32:
      return 4;
    case onnx::TensorProto::FLOAT16:
    case onnx::TensorProto::BFLOAT16:
    case onnx::TensorProto::INT16:
      return 2;
    case onnx::TensorProto::DOUBLE:
    case onnx::TensorProto::INT64:
      return 8;
    default:
      return 1;
  }
}

std::vector<std::uint8_t>
readFile(const std::string& path)
{
  std::ifstream stream(path, std::ios::binary);
  if (!stream) throw std::runtime_error("cannot open " + path);
  stream.seekg(0, std::ios::end);
  const auto size = static_cast<std::size_t>(stream.tellg());
  stream.seekg(0, std::ios::beg);
  std::vector<std::uint8_t> bytes(size);
  stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
  return bytes;
}

struct ObjectSource
{
  std::string id;
  std::uint64_t offset = 0;
  std::uint64_t length = 0;
};

/** Disk-backed original-packet store: one file per committed packet, keyed by
 *  the canonical Data name, so a fresh instance only sees persisted wires. */
class DiskRepository
{
public:
  explicit DiskRepository(std::filesystem::path root) : m_root(std::move(root))
  {
    std::error_code error;
    std::filesystem::create_directories(m_root, error);
    if (error) throw std::runtime_error("cannot create the disk store");
  }

  NativeStoredModelPacketIo io()
  {
    NativeStoredModelPacketIo port;
    port.requireCurrent = [] {};
    port.commit = [this] (NativeStoredModelPacketIo::PacketWires wires, const std::string&) {
      for (auto& wire : wires) {
        const ndn::Data packet{ndn::Block(ndn::span<const std::uint8_t>(
          wire.data(), wire.size()))};
        const auto path = pathFor(packet.getName());
        if (std::filesystem::is_regular_file(path)) {
          std::ifstream existing(path, std::ios::binary);
          const std::vector<std::uint8_t> current(
            (std::istreambuf_iterator<char>(existing)), std::istreambuf_iterator<char>());
          if (current != wire) throw std::runtime_error("wire differs on recommit");
          continue;
        }
        std::ofstream stream(path, std::ios::binary | std::ios::trunc);
        stream.write(reinterpret_cast<const char*>(wire.data()),
                     static_cast<std::streamsize>(wire.size()));
      }
    };
    port.requireCommitted = [this] (const ndn::Name& name, const std::string& digest,
                                    std::uint64_t bytes) {
      const auto path = pathFor(name);
      if (!std::filesystem::is_regular_file(path))
        throw std::runtime_error("committed packet is missing: " + name.toUri());
      const auto wire = readFile(path.string());
      if (wire.size() != bytes || nativePlanningDigest(wire.data(), wire.size()) != digest)
        throw std::runtime_error("committed packet differs from its receipt");
    };
    port.fetch = [this] (const std::vector<ndn::Name>& names) {
      NativeStoredModelPacketIo::PacketWires result;
      for (const auto& name : names) {
        const auto path = pathFor(name);
        if (!std::filesystem::is_regular_file(path))
          throw std::runtime_error("disk packet is missing: " + name.toUri());
        result.push_back(readFile(path.string()));
      }
      return result;
    };
    return port;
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
      if (safe) {
        encoded.push_back(static_cast<char>(c));
      }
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

double
secondsSince(const std::chrono::steady_clock::time_point& start)
{
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

} // namespace

int
main(int argc, char** argv)
{
  try {
    if (argc != 5) {
      std::cerr << "usage: " << argv[0]
                << " graph.onnx data.bin workdir degree\n";
      return 2;
    }
    const std::string graphPath = argv[1];
    const std::string dataPath = argv[2];
    const std::filesystem::path workdir = argv[3];
    const auto degree = std::stoull(argv[4]);

    const auto graphWire = readFile(graphPath);
    onnx::ModelProto model;
    if (!model.ParseFromArray(graphWire.data(), static_cast<int>(graphWire.size())))
      throw std::runtime_error("cannot parse the component graph");
    std::vector<ObjectSource> sources;
    for (const auto& initializer : model.graph().initializer()) {
      if (initializer.data_location() != onnx::TensorProto::EXTERNAL) continue;
      std::uint64_t offset = 0;
      std::uint64_t length = 0;
      for (const auto& entry : initializer.external_data()) {
        if (entry.key() == "offset") offset = std::stoull(entry.value());
        if (entry.key() == "length") length = std::stoull(entry.value());
      }
      if (length == 0) continue;
      // One stored object is bounded by 1 GiB; publish material as 512 MiB
      // payload chunks so a single large tensor cannot exceed the object limit.
      constexpr std::uint64_t CHUNK = 512ULL << 20;
      for (std::uint64_t chunk = 0, index = 0; chunk < length; chunk += CHUNK, ++index) {
        const auto size = std::min(CHUNK, length - chunk);
        sources.push_back(ObjectSource{
          initializer.name() + ".p" + std::to_string(index), offset + chunk, size});
      }
    }
    if (sources.empty()) throw std::runtime_error("component has no external objects");
    const auto data = readFile(dataPath);

    // Split the initializer list into `degree` byte-balanced parts.
    std::sort(sources.begin(), sources.end(),
              [] (const auto& left, const auto& right) { return left.id < right.id; });
    std::uint64_t totalBytes = 0;
    for (const auto& source : sources) totalBytes += source.length;
    const auto target = totalBytes / degree + 1;
    NativeStoredModelManifest manifest;
    manifest.modelDigest = nativePlanningDigest("deepseek-v41-1017-cut1-component");
    manifest.canonicalGraphDigest = nativePlanningDigest(
      graphWire.data(), graphWire.size());
    manifest.initializerDigest = nativePlanningDigest("deepseek-v41-1017-cut1-initializers");
    manifest.producer = ndn::Name("/ndnsf/spec273/component");
    manifest.sourceRevision = "deepseek-v41-flash-1017-1bae0e10-cut1";
    std::vector<std::vector<ObjectSource>> sourcesByPart;
    std::vector<std::uint64_t> bytesByPart;
    for (std::uint64_t rank = 0; rank < degree; ++rank) {
      sourcesByPart.emplace_back();
      bytesByPart.push_back(0);
    }
    for (const auto& source : sources) {
      std::size_t best = 0;
      for (std::size_t index = 1; index < sourcesByPart.size(); ++index)
        if (bytesByPart[index] < bytesByPart[best]) best = index;
      sourcesByPart[best].push_back(source);
      bytesByPart[best] += source.length;
    }
    for (std::uint64_t rank = 0; rank < degree; ++rank) {
      NativeStoredModelPart part;
      part.partId = std::to_string(rank + 1);
      part.root = ndn::Name(manifest.producer).append("part").append(part.partId);
      part.manifest = part.root;
      part.rootWireDigest = nativePlanningDigest("part-" + part.partId);
      part.catalogDigest = nativePlanningDigest("catalog-" + part.partId);
      part.materialBytes = bytesByPart[rank];
      part.objectCount = sourcesByPart[rank].size();
      part.bundleBytes = 64ULL * 1024 * 1024;
      part.covers = {"stage/" + part.partId};
      manifest.parts.push_back(std::move(part));
    }

    const auto objects = workdir / "objects";
    const auto journal = workdir / "journal.json";
    std::filesystem::remove_all(workdir);
    DiskRepository repository(objects);
    ndn::KeyChain keys("pib-memory:", "tpm-memory:");
    const auto metaPrefix = ndn::Name("/ndnsf/spec273/component/meta");
    const auto publishStart = std::chrono::steady_clock::now();
    const auto published = nativePublishStoredModelMultiPart(
      keys, manifest.producer, ndn::Name("/ndnsf/spec273/repo"), metaPrefix, manifest,
      journal,
      [&] (const NativeStoredModelPart& part) {
        const auto index = static_cast<std::size_t>(std::stoull(part.partId)) - 1;
        std::size_t next = 0;
        // Reuse two already-published payload chunks as the catalog/manifest ids
        // so no synthetic objects are added to the material accounting.
        const auto& partSources = sourcesByPart[index];
        if (partSources.size() < 2)
          throw std::runtime_error("a part needs at least two objects");
        return nativePublishStoredModel(
          keys, manifest.producer, ndn::Name("/ndnsf/spec273/repo"),
          ndn::Name(manifest.producer).append("part").append(part.partId),
          manifest.modelDigest, partSources[0].id, partSources[1].id,
          [&] () -> std::optional<NativeStoredModelInput> {
            if (next == sourcesByPart[index].size()) return std::nullopt;
            const auto& source = sourcesByPart[index][next++];
            NativeStoredModelInput input;
            input.id = source.id;
            input.plaintext.assign(data.begin() + source.offset,
                                   data.begin() + source.offset + source.length);
            return input;
          }, repository.io());
      }, repository.io());
    const auto publishSeconds = secondsSince(publishStart);

    // Fresh store instance: only persisted wires are visible.
    DiskRepository reopened(objects);
    const auto readStart = std::chrono::steady_clock::now();
    const auto reopenedManifest = nativeLoadStoredModelManifest(published.handle,
                                                               reopened.io());
    std::uint64_t readBytes = 0;
    std::uint64_t mismatches = 0;
    for (std::size_t index = 0; index < sourcesByPart.size(); ++index) {
      NativeStoredModelHandle partHandle;
      static_cast<NativeStoredModelReference&>(partHandle) =
        published.handle.parts.at(index).publication;
      partHandle.masterKey = published.handle.parts.at(index).masterKey;
      const auto catalog = nativeLoadStoredModelCatalog(partHandle, reopened.io());
      for (const auto& source : sourcesByPart[index]) {
        const auto plaintext = nativeReadStoredModelObject(partHandle, catalog, source.id,
                                                           reopened.io());
        const auto expected = data.begin() + source.offset;
        if (plaintext.size() != source.length ||
            !std::equal(plaintext.begin(), plaintext.end(), expected))
          ++mismatches;
        readBytes += source.length;
      }
    }
    const auto readSeconds = secondsSince(readStart);
    const auto publishMbps = publishSeconds > 0
      ? static_cast<double>(totalBytes) / 1e6 / publishSeconds : 0.0;
    const auto readMbps = readSeconds > 0
      ? static_cast<double>(readBytes) / 1e6 / readSeconds : 0.0;
    std::cout << "{\"schema\":\"ndnsf-spec273-component-publish/1\",\"degree\":"
              << degree << ",\"objects\":" << sources.size()
              << ",\"materialBytes\":" << totalBytes
              << ",\"partBytes\":[";
    for (std::size_t index = 0; index < bytesByPart.size(); ++index) {
      if (index) std::cout << ',';
      std::cout << bytesByPart[index];
    }
    std::cout << "],\"metaParts\":" << reopenedManifest.parts.size()
              << ",\"objectCount\":" << published.handle.parts.size()
              << ",\"publishSeconds\":" << publishSeconds
              << ",\"readSeconds\":" << readSeconds
              << ",\"publishMbPerSecond\":" << publishMbps
              << ",\"readMbPerSecond\":" << readMbps
              << ",\"readMismatches\":" << mismatches << "}\n";
    return mismatches == 0 ? 0 : 1;
  }
  catch (const std::exception& error) {
    std::cerr << "PROBE_FAILED " << error.what() << "\n";
    return 1;
  }
}
