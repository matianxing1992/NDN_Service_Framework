#include "stored-model-preparation.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/prepared-onnx-metadata.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeStandaloneTokenizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/material-receipt.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-multi-publication.hpp"

#include <algorithm>
#include <fstream>
#include <set>
#include <stdexcept>

namespace ndnsf::di {
namespace {

using Manifest = NativeCanonicalSource::MaterialManifest;
using Reference = NativeCanonicalSource::MaterialReference;
using Audience = std::set<std::string>;
constexpr std::size_t MAX_OBJECTS = 4096;
constexpr std::size_t METADATA_OBJECTS = 5;

void
require(bool value)
{
  if (!value) throw std::invalid_argument("DI_STORED_PREPARATION_INVALID");
}

std::vector<std::uint8_t>
bytes(const std::string& text)
{
  return {text.begin(), text.end()};
}

struct Bundle
{
  std::string id;
  std::vector<std::size_t> payloads;
  std::uint64_t size = 0;
};

struct BundlePart
{
  std::size_t begin;
  std::size_t end;
  std::uint64_t size;
};

std::vector<BundlePart>
planParts(const std::vector<Bundle>& bundles, std::uint64_t budget)
{
  require(bundles.size() >= 2);
  std::vector<BundlePart> parts;
  for (std::size_t begin = 0; begin < bundles.size();) {
    auto end = begin;
    std::uint64_t size = 0;
    while (end < bundles.size() && end - begin < STORED_MODEL_PART_OBJECT_LIMIT &&
           bundles[end].size <= budget - size) {
      size += bundles[end++].size;
    }
    // Each index has distinct catalog and manifest anchors. Keep two objects
    // available for the final part if the greedy cut leaves a single one.
    if (bundles.size() - end == 1) size -= bundles[--end].size;
    require(end - begin >= 2);
    parts.push_back({begin, end, size});
    begin = end;
  }
  return parts;
}

std::map<std::string, Audience>
payloadAudiences(const Manifest& manifest, const NativeJson& config,
                 const NativeRequestCatalog& catalog, const std::function<void()>& current)
{
  manifest.validate(current);
  const auto mapping = config.at("node_mapping").get<NativeCanonicalRolePreparer::NodeMap>();
  require(!mapping.empty());
  const auto policy = config.at("publication").value("material_bundle_policy", std::string{});
  const bool groupByRole = policy == "prepared-role-v1";
  require(policy.empty() || groupByRole);
  std::map<std::uint64_t, Audience> audienceByNode;
  for (const auto& item : mapping) {
    require(!item.first.empty() && !item.second.empty());
    for (const auto node : item.second)
      require(audienceByNode.emplace(node, groupByRole ? Audience{} : Audience{item.first}).second);
  }
  if (groupByRole) {
    const auto& split = config.at("splitter");
    // The role bundles are sealed by every catalog route that prepares
    // per-role assignments: the canonical ONNX step template and the
    // versioned DeepSeek whole-layer layout both carry them in the planning
    // cache, so one role-scoped bundle serves each complete assignment.
    require(((split.at("kind") == "ONNX_SOURCE" &&
              (split.contains("step_template_v2") || split.contains("layouts"))) ||
             split.at("kind") == "DEEPSEEK_V41") &&
            catalog.planningCache && !catalog.planningCache->candidates.empty());
    // Catalog roles authorize complete assignments independently of Provider or device.
    for (const auto& prepared : catalog.planningCache->candidates) {
      require(!prepared.roles.empty());
      for (const auto& role : prepared.roles) {
        current();
        const auto owner = prepared.candidate.candidateDigest + "\n" + role.selectedRole;
        for (const auto node : role.nodeIndices)
          require(audienceByNode.at(node).insert(owner).second);
      }
    }
  }
  std::map<std::string, const Reference*> initializers;
  std::map<std::string, Audience> audience;
  std::size_t templates = 0;
  for (const auto& reference : manifest.references) {
    if (reference.kind == "shared-initializer")
      require(initializers.emplace(reference.logicalName, &reference).second);
    if (reference.kind == "graph-template") {
      ++templates;
      audience.emplace(reference.payloadId, Audience{});
    }
  }
  std::set<std::uint64_t> nodes;
  for (const auto& reference : manifest.references) {
    current();
    if (reference.kind != "graph-node") continue;
    require(nodes.insert(reference.nodeIndex).second && audienceByNode.count(reference.nodeIndex));
    const auto& owners = audienceByNode.at(reference.nodeIndex);
    audience[reference.payloadId].insert(owners.begin(), owners.end());
    for (const auto& dependency : reference.dependencies) {
      require(initializers.count(dependency));
      const auto& initializer = *initializers.at(dependency);
      audience[initializer.payloadId].insert(owners.begin(), owners.end());
      for (const auto& chunk : initializer.chunkPayloadIds)
        audience[chunk].insert(owners.begin(), owners.end());
    }
  }
  require(templates == 1 && nodes.size() == audienceByNode.size());
  if (groupByRole) {
    // A canonical Add replaced by native SUM may have no physical CALL owner.
    // Keep such material separate from the graph template and every role.
    for (auto& [id, owners] : audience) {
      if (id != manifest.templatePayloadId && owners.empty())
        owners.insert("unassigned");
    }
  }
  return audience;
}

std::vector<Bundle>
planBundles(const Manifest& manifest, const std::map<std::string, Audience>& audience,
            std::uint64_t bundleLimit, bool multipart, const std::function<void()>& current)
{
  require(manifest.payloadsComplete);
  // Template bytes are needed by every role and must not share an encryption key with weights.
  std::map<Audience, std::vector<std::size_t>> groups;
  for (std::size_t i = 0; i < manifest.payloads.size(); ++i) {
    current();
    const auto& payload = manifest.payloads[i];
    require(!payload.empty() && payload.byteSize() <= bundleLimit);
    if (payload.payloadId == manifest.templatePayloadId)
      groups[Audience{}].push_back(i);
    else {
      require(audience.count(payload.payloadId) && !audience.at(payload.payloadId).empty());
      groups[audience.at(payload.payloadId)].push_back(i);
    }
  }
  std::vector<Bundle> result;
  for (const auto& group : groups) {
    for (const auto i : group.second) {
      const auto size = manifest.payloads[i].byteSize();
      if (result.empty() || i == group.second.front() ||
          size > bundleLimit - result.back().size) {
        require(multipart || result.size() < MAX_OBJECTS - METADATA_OBJECTS);
        result.push_back({"material-bundle-" + std::to_string(result.size()), {}, 0});
      }
      result.back().payloads.push_back(i);
      result.back().size += size;
    }
  }
  return result;
}

std::string
sourceFreeConfiguration(const std::string& configuration)
{
  require(configuration.size() <= NATIVE_REQUEST_CATALOG_MAX_BYTES);
  auto value = nativeParseJson(configuration);
  require(value.is_object() && value.at("schema") == "ndnsf-di-native-request-catalog-v1");
  const auto& split = value.at("splitter");
  const auto& kind = split.at("kind");
  const auto mode = split.find("selection_mode");
  const bool restorableOnnx = kind == "ONNX_SOURCE" &&
    (split.contains("step_template_v2") || split.contains("layouts") ||
     (mode != split.end() && (*mode == "component" || *mode == "tensor_parallel")));
  // C6: the DeepSeek route keeps its versioned model facts, node ownership,
  // state map, role recipe and source digests in the source-free configuration.
  // Only the source-process payload (model/initializer bytes, loader locations
  // and request transfer estimates) is dropped here; the facts are never
  // rebuilt from a compatibility default on reopen.
  const bool storedGgufChat = kind == GGUF_FOLDER_SPLITTER &&
    value.at("model").at("adapter").at("name") == GGUF_CHAT_ADAPTER;
  require(kind == "QWEN" || kind == "LLAMA" || kind == "DEEPSEEK_V41" ||
          restorableOnnx || storedGgufChat);
  const auto& original = value.at("source");
  NativeJson source = NativeJson::object();
  for (const auto* key : {"data_name", "digest", "model_manifest_digest",
                          "canonical_graph_digest", "initializer_digest"})
    if (original.contains(key)) source[key] = original.at(key);
  value["source"] = std::move(source);
  // Per-request transfer estimates are not immutable model preparation facts.
  value.erase("request_transfer_profiles");
  return nativeCanonicalJson(value);
}

NativeStoredModelPublication
publishStoredGgufChat(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::function<NativeRequestCatalog()>& loadCatalog, const NativeJson& sourceConfig,
  const std::string& configuration, const std::string& catalogId,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState,
  bool importLegacyJournal, const NativeStoredModelHandleOutput* output)
{
  namespace fs = std::filesystem;
  struct Chunk
  {
    std::string id;
    fs::path file;
    std::uint64_t offset;
    std::uint64_t size;
    std::size_t shard;
  };
  require(!sourceConfig.contains("publication") ||
          sourceConfig.at("publication").empty());
  const auto model = NativeModelDescriptor::fromCanonicalJson(
    nativeCanonicalJson(sourceConfig.at("model")));
  const auto& source = sourceConfig.at("source");
  const auto facts = nativeModelPathFacts(model, GGUF_CHAT_ADAPTER, {});
  const NativeStoredModelSemanticContext semantic{
    facts.family, facts.size, facts.quantization, facts.revisionLabel};
  const fs::path directory(source.at("gguf_folder").get<std::string>());
  std::vector<Chunk> chunks;
  std::vector<deepseek::GgufFileIdentity> identities;
  std::vector<NativeStoredModelInput> metadata;
  std::size_t nextChunk = 0;
  std::size_t nextMetadata = 0;
  const auto bindPrefix = [&](const ndn::Name& prefix) {
    io.requireCurrent();
    const auto catalog = loadCatalog();
    require(catalog.model.descriptor.modelDigest() == model.modelDigest());
    const auto& pin = catalog.model.canonicalSourceDigest;
    const auto folder = openNativeGgufFolder(directory, pin, catalog.model.canonicalSourceBytes,
                                             true, io.requireCurrent, &identities);
    require(folder.sourceBytes == catalog.model.canonicalSourceBytes);
    const auto manifestPath = directory / "cache-identity.json";
    const auto manifestSize = fs::file_size(manifestPath);
    require(manifestSize > 0 && manifestSize <= 65'536 &&
            fs::is_regular_file(fs::symlink_status(manifestPath)));
    std::string manifestWire(manifestSize, '\0');
    std::ifstream file(manifestPath, std::ios::binary);
    require(static_cast<bool>(file.read(manifestWire.data(), manifestWire.size())) &&
            file.peek() == std::char_traits<char>::eof());
    const auto manifest = nativeParseJson(manifestWire, 4);
    require(nativePlanningDigest(nativeCanonicalJson(manifest)) == pin);
    auto files = NativeJson::object();
    for (std::size_t index = 0; index < folder.shards.size(); ++index) {
      const auto& shard = folder.shards[index];
      const fs::path path(shard.path);
      auto names = NativeJson::array();
      for (std::uint64_t offset = 0; offset < shard.fileSize;) {
        io.requireCurrent();
        require(chunks.size() < MAX_OBJECTS - 3);
        const auto size = std::min(shard.fileSize - offset, STORED_MODEL_PART_BUNDLE_LIMIT);
        auto id = "material-bundle-" + std::to_string(chunks.size());
        names.push_back(nativeStoredModelObjectName(prefix, id).toUri(ndn::name::UriFormat::CANONICAL));
        chunks.push_back({std::move(id), path, offset, size, index});
        offset += size;
      }
      files[path.filename().string()] = std::move(names);
    }
    const auto index = nativeCanonicalJson(NativeJson{
      {"schema", STORED_GGUF_INDEX_SCHEMA}, {"manifest", manifest},
      {"files", std::move(files)}});
    require(index.size() <= MAX_STORED_GGUF_INDEX_BYTES);
    const auto ggufFacts = nativeCanonicalJson(NativeJson{
      {"schema", "ndnsf-di-stored-gguf-facts-v1"}, {"sourceDigest", pin},
      {"sourceBytes", folder.sourceBytes}, {"layerCount", folder.layerCount},
      {"contextTokens", folder.contextTokens}, {"vocabSize", folder.vocabSize},
      {"tokenizerDigest", folder.tokenizerDigest}});
    metadata = {{catalogId, bytes(configuration)}, {"business-root", bytes(index)},
                {"prepared-metadata", bytes(ggufFacts)}};
    std::vector<std::pair<std::string, std::uint64_t>> sizes;
    sizes.reserve(chunks.size() + metadata.size());
    for (const auto& chunk : chunks)
      sizes.emplace_back(chunk.id, chunk.size);
    for (const auto& object : metadata)
      sizes.emplace_back(object.id, object.plaintext.size());
    (void)nativePreflightStoredModelPublication(keyChain, producer, prefix, model.modelDigest(),
                                                catalogId, "business-root", sizes);
  };
  const auto next = [&]() -> std::optional<NativeStoredModelInput> {
    io.requireCurrent();
    if (nextChunk == chunks.size()) {
      if (nextMetadata == metadata.size()) return std::nullopt;
      return std::move(metadata[nextMetadata++]);
    }
    const auto& chunk = chunks[nextChunk++];
    const auto& identity = identities.at(chunk.shard);
    require(deepseek::nativeGgufFileIdentity(chunk.file) == identity);
    std::ifstream input(chunk.file, std::ios::binary);
    std::vector<std::uint8_t> payload(chunk.size);
    input.seekg(chunk.offset);
    require(static_cast<bool>(input.read(reinterpret_cast<char*>(payload.data()), payload.size())) &&
            deepseek::nativeGgufFileIdentity(chunk.file) == identity);
    io.requireCurrent();
    return NativeStoredModelInput{chunk.id, std::move(payload)};
  };
  return nativePublishStoredModel(keyChain, producer, repository, publicationPrefix,
    model.modelDigest(), catalogId, "business-root", next, io, preparationState, bindPrefix,
    semantic, importLegacyJournal, output);
}

} // namespace

std::string
nativeStoredModelConfigurationIdentity(const std::string& configurationJson)
{
  return sourceFreeConfiguration(configurationJson);
}

NativeStoredModelPublication
nativePublishStoredPreparedModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const NativeRequestCatalog& catalog, const std::string& configurationJson,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState)
{
  return nativePublishStoredPreparedModel(keyChain, producer, repository, publicationPrefix,
    [&catalog] { return catalog; }, configurationJson, io, preparationState);
}

NativeStoredModelPublication
nativePublishStoredPreparedModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::function<NativeRequestCatalog()>& loadCatalog, const std::string& configurationJson,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState)
{
  return nativePublishStoredPreparedModel(keyChain, producer, repository, publicationPrefix,
    loadCatalog, configurationJson, io, preparationState, false, nullptr);
}

NativeStoredModelPublication
nativePublishStoredPreparedModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::function<NativeRequestCatalog()>& loadCatalog, const std::string& configurationJson,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState,
  bool importLegacyJournal, const NativeStoredModelHandleOutput* output,
  const std::function<std::vector<std::uint8_t>()>& loadTokenizer)
{
  require(loadCatalog && io.requireCurrent &&
          configurationJson.size() <= NATIVE_REQUEST_CATALOG_MAX_BYTES);
  io.requireCurrent();
  const auto configuration = sourceFreeConfiguration(configurationJson);
  const auto catalogId = "catalog-" + nativePlanningDigest(configuration).substr(7);
  const auto config = nativeParseJson(configuration);
  if (config.at("splitter").at("kind") == GGUF_FOLDER_SPLITTER) {
    require(!loadTokenizer);
    return publishStoredGgufChat(keyChain, producer, repository, publicationPrefix, loadCatalog,
      nativeParseJson(configurationJson), configuration, catalogId, io, preparationState,
      importLegacyJournal, output);
  }
  const auto& publicationConfig = config.at("publication");
  const auto tokenizerDigest = publicationConfig.value("tokenizer_digest", std::string{});
  require(tokenizerDigest.empty() == !loadTokenizer);
  std::vector<std::uint8_t> tokenizer;
  const bool multipart = publicationConfig.contains("stored_part_material_bytes");
  const auto partBudget = publicationConfig.value("stored_part_material_bytes", std::uint64_t{0});
  require(!multipart || (partBudget >= 3 && partBudget <= STORED_MODEL_PART_MATERIAL_LIMIT &&
          !preparationState.empty() && publicationPrefix.empty() && !importLegacyJournal &&
          output != nullptr && !output->path.empty() && !output->loadParts));
  if (multipart) {
    const auto parent = [](const std::filesystem::path& path) {
      return std::filesystem::weakly_canonical(std::filesystem::absolute(path).parent_path());
    };
    require(parent(preparationState) != parent(output->path) ||
            output->path.filename().string().rfind(
              preparationState.filename().string() + ".part-", 0) != 0);
  }
  const auto bundleLimit = multipart ? std::min(partBudget / 3, STORED_MODEL_PART_BUNDLE_LIMIT)
                                     : NativeCanonicalMaterialPublicationMaxBytes;
  const auto model = NativeModelDescriptor::fromCanonicalJson(nativeCanonicalJson(config.at("model")));
  NativeRequestCatalog catalog;
  std::shared_ptr<const NativeCanonicalSource> source;
  NativeCanonicalPublicationOptions options;
  std::vector<Bundle> bundles;
  std::vector<BundlePart> parts;
  std::vector<ndn::Name> partPrefixes;
  NativeStoredModelManifest publicationManifest;
  NativeStoredModelPublication partTotals;
  std::vector<NativeStoredModelPartReference> partReferences;
  std::string materialJson;
  ndn::Name prefix;
  const auto objectName = [](const ndn::Name& owner, const std::string& id) {
    return nativeStoredModelObjectName(owner, id).toUri(ndn::name::UriFormat::CANONICAL);
  };
  const auto name = [&](const std::string& id) {
    return objectName(prefix, id);
  };
  const auto makeMetadata = [&](NativeJson objectRows) {
    const auto& manifest = *source->materialManifest;
    const auto receipt = nativeCanonicalJson(NativeJson{
      {"schema", "ndnsf-di-canonical-material-receipt-v1"},
      {"graphDigest", manifest.graphDigest}, {"sourceDigest", manifest.sourceDigest},
      {"materialIdentityDigest", manifest.manifestDigest},
      {"materialManifestDigest", nativePlanningDigest(materialJson)},
      {"materialObjects", std::move(objectRows)}});
    if (config.at("publication").contains("material_bundle_policy")) {
      require(catalog.planningCache != nullptr);
      for (const auto& prepared : catalog.planningCache->candidates) {
        for (const auto& role : prepared.roles) {
          io.requireCurrent();
          if (materialJson.size() > role.maxSourceBytes || receipt.size() > role.maxSourceBytes ||
              !nativeCanonicalMaterialParseReservation(materialJson.size(), receipt.size(),
                                                       role.maxAssembledBytes))
            throw std::invalid_argument("DI_STORED_PREPARATION_MATERIAL_METADATA_BUDGET");
        }
      }
    }
    const auto& model = catalog.model;
    NativeJson facts{{"canonicalSourceBytes", model.canonicalSourceBytes},
      {"canonicalSourceDigest", model.canonicalSourceDigest}, {"materialBacked", true},
      {"materialManifestDataName", name("material-manifest")},
      {"materialManifestDigest", nativePlanningDigest(materialJson)},
      {"materialManifestBytes", materialJson.size()},
      {"materialIdentityDigest", manifest.manifestDigest},
      {"materialReceiptDataName", name("material-receipt")},
      {"materialReceiptDigest", nativePlanningDigest(receipt)},
      {"materialReceiptBytes", receipt.size()},
      {"preparedMetadataDataName", name("prepared-metadata")},
      {"preparedMetadataDigest", nativePlanningDigest(source->preparedMetadataJson)},
      {"preparedMetadataBytes", source->preparedMetadataJson.size()}};
    if (model.canonicalInitializerBytes) {
      facts["canonicalInitializerBytes"] = model.canonicalInitializerBytes;
      facts["canonicalInitializerObjectDigest"] = model.canonicalInitializerObjectDigest;
    }
    if (!options.packageManifestDigest.empty())
      facts["packageManifestDigest"] = options.packageManifestDigest;
    if (!tokenizer.empty()) {
      facts["tokenizerDataName"] = name("tokenizer");
      facts["tokenizerDigest"] = tokenizerDigest;
      facts["tokenizerBytes"] = tokenizer.size();
    }
    NativeJson rootValue{
      {"schema", "ndnsf-di-canonical-model-manifest-v1"}, {"state", "ACTIVE"},
      {"artifactProfileDigest", options.artifactProfileDigest},
      {"modelIdentityDigest", model.descriptor.contentDigest},
      {"modelSemanticIdentityDigest", model.descriptor.modelDigest()},
      {"modelName", model.descriptor.modelName}, {"metadata", std::move(facts)}};
    if (!options.layerManifestDigests.empty())
      rootValue["layerManifestDigests"] = options.layerManifestDigests;
    const auto root = nativeCanonicalJson(rootValue);
    require(root.size() <= 4096 && receipt.size() <= NativeCanonicalMaterialPublicationMaxBytes);
    return std::vector<NativeStoredModelInput>{
      {"material-manifest", bytes(materialJson)}, {"material-receipt", bytes(receipt)},
      {"prepared-metadata", bytes(source->preparedMetadataJson)},
      {"business-root", bytes(root)}, {catalogId, bytes(configuration)}};
  };
  const auto appendRows = [&](NativeJson& rows, const Bundle& bundle, const ndn::Name& owner,
                              const std::string& digest) {
    const auto dataName = objectName(owner, bundle.id);
    require(dataName.size() <= NativeCanonicalMaterialReceiptDataNameMaxBytes);
    std::uint64_t offset = 0;
    for (const auto index : bundle.payloads) {
      io.requireCurrent();
      const auto& payload = source->materialManifest->payloads[index];
      rows.push_back(NativeJson{{"payloadId", payload.payloadId}, {"dataName", dataName},
        {"digest", payload.digest}, {"bytes", payload.byteSize()}, {"bundleBytes", bundle.size},
        {"bundleOffset", offset}, {"bundleDigest", digest}});
      offset += payload.byteSize();
    }
  };
  const auto makeBundle = [&](const Bundle& bundle) {
    NativeStoredModelInput input{bundle.id, {}};
    input.plaintext.reserve(bundle.size);
    for (const auto index : bundle.payloads) {
      const auto& payload = source->materialManifest->payloads[index];
      const auto value = payload.copyBytes(io.requireCurrent);
      require(value.size() == payload.byteSize() &&
              nativePlanningDigest(value.data(), value.size()) == payload.digest);
      input.plaintext.insert(input.plaintext.end(), value.begin(), value.end());
    }
    return input;
  };
  const auto manifestObject = [&] {
    auto wire = nativeEncodeStoredModelManifest(publicationManifest);
    require(wire.size() <= STORED_MODEL_MANIFEST_OBJECT_MAX_BYTES);
    return NativeStoredModelInput{STORED_MODEL_MANIFEST_OBJECT_ID, bytes(wire)};
  };
  const auto bindPrefix = [&](const ndn::Name& resolved) {
    prefix = resolved;
    catalog = loadCatalog();
    if (loadTokenizer) {
      tokenizer = loadTokenizer();
      if (tokenizer.empty() || tokenizer.size() > NATIVE_TOKENIZER_MAX_BYTES ||
          nativePlanningDigest(tokenizer.data(), tokenizer.size()) != tokenizerDigest)
        throw std::invalid_argument("DI_STORED_PREPARATION_TOKENIZER_MISMATCH");
    }
    require(catalog.preparation != nullptr);
    source = catalog.preparation->sourceRefFor(catalog.model.descriptor);
    require(source && source->materialManifest && !source->preparedMetadataJson.empty());
    // This API exposes an ownership fence rather than a separate deadline.
    const NativeAssemblyControl metadataControl{
      std::chrono::steady_clock::time_point::max(), io.requireCurrent, 0,
      NATIVE_PREPARED_METADATA_MAX_BYTES};
    validateNativePreparedMetadataVersion(nativeParseJson(source->preparedMetadataJson), metadataControl);
    options = catalog.preparation->publicationFor(catalog.model.descriptor);
    require(nativeCanonicalPublicationIdentity(nativeParseJson(configurationJson)) ==
            options.publicationIdentityDigest);
    const auto& manifest = *source->materialManifest;
    require(config.at("model") == nativeParseJson(catalog.model.descriptor.canonicalJson()) &&
            config.at("source").at("digest") == catalog.model.canonicalSourceDigest &&
            config.at("source").at("canonical_graph_digest") == catalog.model.canonicalGraphDigest &&
            config.at("source").at("model_manifest_digest") == catalog.model.modelManifestDigest &&
            config.at("source").at("data_name") == catalog.model.canonicalSourceName);
    const auto mapping = config.at("node_mapping").get<NativeCanonicalRolePreparer::NodeMap>();
    require(mapping.size() == catalog.model.graph.nodes.size());
    for (const auto& node : catalog.model.graph.nodes) require(mapping.count(node.id));
    bundles = planBundles(manifest, payloadAudiences(manifest, config, catalog, io.requireCurrent),
                          bundleLimit, multipart, io.requireCurrent);
    require(!bundles.empty());
    materialJson = manifest.canonicalJson();
    require(materialJson.size() <= NativeCanonicalMaterialPublicationMaxBytes &&
            source->preparedMetadataJson.size() <= NATIVE_PREPARED_METADATA_MAX_BYTES);
    NativeJson plannedRows = NativeJson::array();
    const auto placeholderDigest = nativePlanningDigest("stored-bundle-preflight");
    std::uint64_t totalBytes = 0;
    std::vector<std::pair<std::string, std::uint64_t>> plan;
    if (multipart) {
      require(nativeStoredModelSemanticPrefix(prefix));
      const auto modelPath = prefix.getSubName(producer.size() + 2, 5);
      std::vector<std::string> coordinates;
      for (const auto& component : modelPath)
        coordinates.emplace_back(reinterpret_cast<const char*>(component.value()),
                                 component.value_size());
      parts = planParts(bundles, partBudget);
      auto layout = NativeJson::array();
      for (const auto& bundle : bundles)
        layout.push_back(bundle.payloads);
      for (const auto& part : parts)
        layout.push_back(part.end);
      const auto layoutDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
        {"configuration", catalogId}, {"material", nativePlanningDigest(materialJson)},
        {"layout", std::move(layout)}}));
      publicationManifest.modelDigest = model.modelDigest();
      publicationManifest.canonicalGraphDigest = catalog.model.canonicalGraphDigest;
      publicationManifest.initializerDigest = catalog.model.canonicalInitializerDigest;
      publicationManifest.sourceRevision = model.sourceRevision;
      publicationManifest.producer = producer;
      NativeStoredModelHandle plannedHandle;
      plannedHandle.producer = producer;
      plannedHandle.repository = repository;
      plannedHandle.rootName = ndn::Name(prefix).append("root");
      plannedHandle.rootWireDigest = placeholderDigest;
      plannedHandle.masterKey.resize(32);
      for (const auto& part : parts) {
        io.requireCurrent();
        NativeStoredModelPart declared;
        declared.partId = std::to_string(partPrefixes.size() + 1);
        const auto partId = nativePlanningDigest(prefix.toUri(ndn::name::UriFormat::CANONICAL) +
          "/weight-part/" + layoutDigest + '/' + declared.partId).substr(7);
        const auto owner = nativeStoredModelPackagePrefix(producer, coordinates, partId);
        partPrefixes.push_back(owner);
        declared.producer = producer;
        declared.root = ndn::Name(owner).append("root");
        declared.manifest = declared.root;
        declared.rootWireDigest = placeholderDigest;
        declared.catalogDigest = placeholderDigest;
        declared.materialBytes = part.size;
        declared.objectCount = part.end - part.begin;
        declared.bundleObjectMaxBytes = bundleLimit;
        declared.objectIdRanges = {bundles[part.begin].id + ".." + bundles[part.end - 1].id};
        declared.covers = declared.objectIdRanges;
        NativeStoredModelPartReference reference;
        reference.partId = declared.partId;
        reference.publication = {producer, repository, declared.root, placeholderDigest};
        reference.masterKey.resize(32);
        plannedHandle.parts.push_back(std::move(reference));
        publicationManifest.parts.push_back(std::move(declared));
        std::vector<std::pair<std::string, std::uint64_t>> partPlan;
        for (auto i = part.begin; i < part.end; ++i) {
          appendRows(plannedRows, bundles[i], owner, placeholderDigest);
          partPlan.emplace_back(bundles[i].id, bundles[i].size);
        }
        totalBytes += part.size;
        (void)nativePreflightStoredModelPublication(keyChain, producer, owner, model.modelDigest(),
          partPlan.front().first, partPlan.back().first, partPlan);
      }
      nativePreflightSealedStoredModelHandle(plannedHandle, output->protection);
    }
    else {
      for (const auto& bundle : bundles) {
        appendRows(plannedRows, bundle, prefix, placeholderDigest);
        totalBytes += bundle.size;
        plan.emplace_back(bundle.id, bundle.size);
      }
    }
    // Digest values have fixed width. Reserve actual encoded rows, not 4KiB per 1MiB chunk:
    // that historical conservative allowance alone would reject a valid 27B material set.
    require(nativeCanonicalJson(plannedRows).size() <=
      NativeCanonicalMaterialPublicationMaxBytes - NativeCanonicalMaterialReceiptEnvelopeMaxBytes);

    auto plannedMetadata = makeMetadata(std::move(plannedRows));
    if (multipart) plannedMetadata.push_back(manifestObject());
    for (const auto& item : plannedMetadata) {
      totalBytes += item.plaintext.size();
      plan.emplace_back(item.id, item.plaintext.size());
    }
    totalBytes += tokenizer.size();
    require(options.maxPublicationBytes == 0 || totalBytes <= options.maxPublicationBytes);
    if (!tokenizer.empty())
      plan.emplace_back("tokenizer", tokenizer.size());
    (void)nativePreflightStoredModelPublication(keyChain, producer, prefix, model.modelDigest(),
      catalogId, multipart ? STORED_MODEL_MANIFEST_OBJECT_ID : "business-root", plan);
  };
  const auto partState = [&](const std::string& id) {
    return std::filesystem::path(preparationState.string() + ".part-" + id);
  };
  const auto publishPart = [&](const std::string& id, const ndn::Name& owner,
      const std::string& partCatalog, const std::string& partManifest,
      const std::function<std::optional<NativeStoredModelInput>()>& nextObject) {
    const std::filesystem::path noExport;
    const NativeStoredModelHandleOutput protectionOnly{noExport, output->protection};
    return nativePublishStoredModel(keyChain, producer, repository, owner, model.modelDigest(),
      partCatalog, partManifest, nextObject, io, partState(id), {}, false, &protectionOnly);
  };
  const auto partReference = [](const std::string& id, const NativeStoredModelHandle& handle) {
    NativeStoredModelPartReference reference;
    reference.partId = id;
    reference.publication = handle;
    reference.masterKey = handle.masterKey;
    return reference;
  };
  NativeJson rows = NativeJson::array();
  std::vector<NativeStoredModelInput> metadata;
  std::size_t nextBundle = 0;
  std::size_t nextMetadata = 0;
  const auto next = [&]() -> std::optional<NativeStoredModelInput> {
    io.requireCurrent();
    if (!multipart && nextBundle < bundles.size()) {
      const auto& bundle = bundles[nextBundle++];
      auto input = makeBundle(bundle);
      appendRows(rows, bundle, prefix,
                 nativePlanningDigest(input.plaintext.data(), input.plaintext.size()));
      return input;
    }
    if (metadata.empty()) {
      for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto begin = parts[i].begin;
        const auto end = parts[i].end;
        const auto& owner = partPrefixes[i];
        auto& declared = publicationManifest.parts[i];
        auto index = begin;
        const auto published = publishPart(declared.partId, owner, bundles[begin].id,
          bundles[end - 1].id, [&]() -> std::optional<NativeStoredModelInput> {
            if (index == end) return std::nullopt;
            return makeBundle(bundles[index++]);
          });
        require(published.handle.rootName == declared.root && published.objectCount == end - begin);
        const auto admitted = nativeLoadStoredModelCatalog(published.handle, io);
        require(admitted.modelDigest() == model.modelDigest() &&
                admitted.objects().size() == end - begin);
        NativeJson coverage = NativeJson::array();
        for (auto j = begin; j < end; ++j) {
          const auto& bundle = bundles[j];
          const auto& object = admitted.objects().at(bundle.id).object;
          require(object.name == nativeStoredModelObjectName(owner, bundle.id) &&
                  object.plaintextBytes == bundle.size);
          appendRows(rows, bundle, owner, object.plaintextDigest);
          coverage.push_back({bundle.id, bundle.size, object.plaintextDigest});
        }
        declared.catalogDigest = nativePlanningDigest(nativeCanonicalJson(coverage));
        declared.rootWireDigest = published.handle.rootWireDigest;
        partReferences.push_back(partReference(declared.partId, published.handle));
        partTotals.sourceBytes += published.sourceBytes;
        partTotals.wireBytes += published.wireBytes;
        partTotals.packetGroups += published.packetGroups;
        partTotals.objectCount += published.objectCount;
      }
      metadata = makeMetadata(std::move(rows));
      if (multipart) metadata.push_back(manifestObject());
      if (!tokenizer.empty()) metadata.push_back({"tokenizer", std::move(tokenizer)});
    }
    if (nextMetadata == metadata.size()) return std::nullopt;
    return std::move(metadata[nextMetadata++]);
  };
  // N4 package facts come from the verified adapter and model descriptor.
  NativeStoredModelSemanticContext semantic;
  try {
    const auto kind = config.at("splitter").at("kind").get<std::string>();
    const auto family = kind == "LLAMA" ? "llama" :
      (kind == "DEEPSEEK_V41" ? "deepseek-v41" : "qwen");
    const auto facts = nativeModelPathFacts(model, family, {});
    semantic.modelFamily = facts.family;
    semantic.modelSize = facts.size;
    semantic.quantization = facts.quantization;
    semantic.sourceRevisionLabel = facts.revisionLabel;
  }
  catch (const std::exception&) {
    // A configuration without the declared splitter keeps the explicit `unspecified` words.
  }
  if (!multipart)
    return nativePublishStoredModel(keyChain, producer, repository, publicationPrefix,
      model.modelDigest(), catalogId, "business-root", next, io, preparationState, bindPrefix,
      semantic, importLegacyJournal, output);

  const NativeStoredModelHandleOutput multipartOutput{output->path, output->protection,
    [&](const NativeStoredModelHandle& handle) {
      const auto meta = nativeLoadStoredModelCatalog(handle, io);
      require(nativeIsStoredPreparedModelMeta(meta));
      auto admittedHandle = handle;
      admittedHandle.parts = std::move(partReferences);
      const auto manifest = nativeLoadStoredModelManifest(admittedHandle, meta, io);
      if (admittedHandle.parts.empty()) {
        // A READY resume has no source loader. Recover the private keys from
        // the original part journals using the admitted Repo indices.
        for (const auto& part : manifest.parts) {
          io.requireCurrent();
          const NativeStoredModelReference reference{
            producer, repository, part.root, part.rootWireDigest};
          const auto index = nativeLoadStoredModelCatalog(reference, io);
          require(index.modelDigest() == model.modelDigest() &&
                  index.objects().size() == part.objectCount);
          const auto recovered = publishPart(part.partId, part.root.getPrefix(-1),
            index.catalogId(), index.manifestId(), []() -> std::optional<NativeStoredModelInput> {
              throw std::runtime_error("DI_STORED_PREPARATION_PART_NOT_READY");
            });
          require(recovered.handle.rootName == part.root &&
                  recovered.handle.rootWireDigest == part.rootWireDigest);
          partTotals.objectCount += recovered.objectCount;
          admittedHandle.parts.push_back(partReference(part.partId, recovered.handle));
        }
      }
      return std::move(admittedHandle.parts);
    }};
  auto published = nativePublishStoredModel(keyChain, producer, repository, publicationPrefix,
    model.modelDigest(), catalogId, STORED_MODEL_MANIFEST_OBJECT_ID, next, io, preparationState,
    bindPrefix, semantic, false, &multipartOutput);
  published.sourceBytes += partTotals.sourceBytes;
  published.wireBytes += partTotals.wireBytes;
  published.packetGroups += partTotals.packetGroups;
  published.objectCount += partTotals.objectCount;
  return published;
}

NativeStoredPreparedModel
nativeOpenStoredPreparedModel(const NativeStoredModelHandle& handle,
  const NativeStoredModelPacketIo& io, const NativeAssemblyControl& control,
  std::size_t maxCatalogBytes)
{
  return nativeOpenStoredPreparedModel(handle, io, control, maxCatalogBytes, {});
}

NativeStoredPreparedModel
nativeOpenStoredPreparedModel(const NativeStoredModelHandle& handle,
  const NativeStoredModelPacketIo& io, const NativeAssemblyControl& control,
  std::size_t maxCatalogBytes, const std::string& localConfigurationJson)
{
  control.requireActive();
  require(maxCatalogBytes > 0 && maxCatalogBytes <= NATIVE_REQUEST_CATALOG_MAX_BYTES);
  auto objects = nativeLoadStoredModelCatalog(handle, io);
  const auto& catalogId = objects.catalogId();
  std::optional<NativeStoredModelManifest> manifest;
  if (!handle.parts.empty()) {
    require(nativeIsStoredPreparedModelMeta(objects));
    manifest = nativeLoadStoredModelManifest(handle, objects, io);
  }
  else {
    require(catalogId.size() == 72 && catalogId.compare(0, 8, "catalog-") == 0 &&
            objects.manifestId() == "business-root");
  }
  const auto read = [&](const std::string& id) {
    control.requireActive();
    const auto value = nativeReadStoredModelObject(handle, objects, id, io);
    control.requireActive();
    return std::string(value.begin(), value.end());
  };
  require(objects.objects().at(catalogId).object.plaintextBytes <= maxCatalogBytes);
  const auto configuration = read(catalogId);
  require(configuration == sourceFreeConfiguration(configuration) &&
          catalogId == "catalog-" + nativePlanningDigest(configuration).substr(7));
  if (!localConfigurationJson.empty() &&
      configuration != nativeStoredModelConfigurationIdentity(localConfigurationJson))
    throw std::runtime_error("DI_STORED_MODEL_LOCAL_POLICY_MISMATCH");
  const auto config = nativeParseJson(configuration);
  const bool gguf = config.at("splitter").at("kind") == GGUF_FOLDER_SPLITTER;
  require(gguf || manifest || objects.objects().size() > METADATA_OBJECTS);
  for (const auto& item : objects.objects()) {
    const auto& id = item.first;
    if (manifest && id == STORED_MODEL_MANIFEST_OBJECT_ID)
      continue; // The manifest opener owns its size, schema and identity checks.
    const auto limit = id == catalogId ? maxCatalogBytes :
      id == "business-root" ? (gguf ? MAX_STORED_GGUF_INDEX_BYTES : 4096) :
      id == "prepared-metadata" ?
      NATIVE_PREPARED_METADATA_MAX_BYTES : id == "tokenizer" ?
      NATIVE_TOKENIZER_MAX_BYTES : NativeCanonicalMaterialPublicationMaxBytes;
    require(item.second.object.plaintextBytes <= limit &&
      (id == catalogId || id == "business-root" || id == "prepared-metadata" ||
       id == "material-manifest" || id == "material-receipt" || id == "tokenizer" ||
       id.compare(0, 16, "material-bundle-") == 0));
  }
  if (gguf) {
    require(!manifest && (!config.contains("publication") || config.at("publication").empty()));
    const auto& indexName = objects.objects().at("business-root").object.name;
    const auto expectedDigest = config.at("source").at("digest").get<std::string>();
    std::map<ndn::Name, std::uint64_t> chunkBytes;
    for (const auto& [id, entry] : objects.objects()) {
      control.requireActive();
      if (id != catalogId && id != "business-root" && id != "prepared-metadata") {
        require(id.compare(0, 16, "material-bundle-") == 0 &&
                chunkBytes.emplace(entry.object.name, entry.object.plaintextBytes).second);
      }
    }
    const auto index = parseNativeStoredGgufIndex(read("business-root"), indexName,
      [&] (const ndn::Name& name) -> std::optional<std::uint64_t> {
        const auto it = chunkBytes.find(name);
        if (it == chunkBytes.end())
          return std::nullopt;
        const auto size = it->second;
        chunkBytes.erase(it);
        return size;
      }, {expectedDigest, control.maxSourceBytes, [&] { control.requireActive(); }});
    require(chunkBytes.empty());
    const auto facts = nativeParseJson(read("prepared-metadata"), 4);
    require(facts.is_object() && facts.size() == 7 &&
            facts.at("schema") == "ndnsf-di-stored-gguf-facts-v1" &&
            facts.at("sourceDigest") == expectedDigest &&
            facts.at("sourceBytes") == index.sourceBytes &&
            facts.at("tokenizerDigest") == index.tokenizerDigest);
    for (const auto* key : {"sourceBytes", "layerCount", "contextTokens", "vocabSize"})
      require(facts.at(key).is_number_unsigned());
    NativeGgufFolder folder;
    folder.digest = expectedDigest;
    folder.sourceBytes = index.sourceBytes;
    folder.tokenizerDigest = index.tokenizerDigest;
    folder.layerCount = facts.at("layerCount").get<std::uint64_t>();
    folder.contextTokens = facts.at("contextTokens").get<std::uint64_t>();
    folder.vocabSize = facts.at("vocabSize").get<std::uint64_t>();
    require(folder.layerCount > 0 && folder.layerCount <= 4096 &&
            folder.contextTokens > 0 && folder.vocabSize > 0 &&
            folder.contextTokens <= std::numeric_limits<std::int32_t>::max() &&
            folder.vocabSize <= std::numeric_limits<std::int32_t>::max());
    auto catalog = NativeRequestCatalog::loadStoredGgufChat(configuration, folder, control);
    require(catalog.model.descriptor.modelDigest() == objects.modelDigest());
    return {std::move(catalog), std::nullopt, std::move(objects), configuration, {}};
  }
  const auto& publicationConfig = config.at("publication");
  const bool canonicalLayout = publicationConfig.contains("stored_part_material_bytes");
  const auto partBudget = publicationConfig.value("stored_part_material_bytes", std::uint64_t{0});
  require(!canonicalLayout || manifest.has_value());
  NativePreparedCanonicalPublication publication;
  publication.canonicalManifestJson = read("business-root");
  publication.manifestDigest = nativePlanningDigest(publication.canonicalManifestJson);
  const auto root = nativeParseJson(publication.canonicalManifestJson);
  require(root.at("schema") == "ndnsf-di-canonical-model-manifest-v1" &&
          root.at("state") == "ACTIVE");
  const auto& facts = root.at("metadata");
  const auto tokenizerDigest = publicationConfig.value("tokenizer_digest", std::string{});
  const auto tokenizerObject = objects.objects().find("tokenizer");
  require(facts.value("tokenizerDigest", std::string{}) == tokenizerDigest &&
          facts.contains("tokenizerDataName") == !tokenizerDigest.empty() &&
          facts.contains("tokenizerBytes") == !tokenizerDigest.empty() &&
          (tokenizerObject != objects.objects().end()) == !tokenizerDigest.empty());
  if (tokenizerObject != objects.objects().end()) {
    const auto& object = tokenizerObject->second.object;
    require(facts.at("tokenizerDataName") == object.name.toUri(ndn::name::UriFormat::CANONICAL) &&
            facts.at("tokenizerBytes") == object.plaintextBytes &&
            object.plaintextBytes > 0 && tokenizerDigest == object.plaintextDigest);
  }
  const auto objectText = [&](const std::string& id, const char* prefix) {
    const auto& object = objects.objects().at(id).object;
    require(facts.at(std::string(prefix) + "DataName") ==
              object.name.toUri(ndn::name::UriFormat::CANONICAL) &&
            facts.at(std::string(prefix) + "Digest") == object.plaintextDigest &&
            facts.at(std::string(prefix) + "Bytes") == object.plaintextBytes);
    return read(id);
  };
  const auto materialJson = objectText("material-manifest", "materialManifest");
  const auto receiptJson = objectText("material-receipt", "materialReceipt");
  publication.preparedMetadataJson = objectText("prepared-metadata", "preparedMetadata");
  validateNativePreparedMetadataVersion(nativeParseJson(publication.preparedMetadataJson), control);
  NativeCanonicalSource source;
  source.preparedMetadataJson = publication.preparedMetadataJson;
  source.materialManifest = parseNativeCanonicalMaterialManifest(bytes(materialJson));
  const auto receipt = nativeParseJson(receiptJson);
  require(receipt.at("schema") == "ndnsf-di-canonical-material-receipt-v1" &&
          receipt.at("sourceDigest") == source.materialManifest->sourceDigest &&
          receipt.at("graphDigest") == source.materialManifest->graphDigest &&
          receipt.at("materialIdentityDigest") == source.materialManifest->manifestDigest &&
          receipt.at("materialManifestDigest") == nativePlanningDigest(materialJson));
  require(receipt.at("materialObjects").is_array());
  std::map<std::string, const NativeJson*> rows;
  for (const auto& row : receipt.at("materialObjects"))
    require(rows.emplace(row.at("payloadId").get<std::string>(), &row).second);
  std::set<std::string> requiredIds;
  for (const auto& reference : source.materialManifest->references) {
    auto ids = reference.chunkPayloadIds;
    ids.push_back(reference.payloadId);
    for (const auto& id : ids) {
      require(rows.count(id));
      requiredIds.insert(id);
    }
    require(rows.at(reference.payloadId)->at("digest") == reference.digest &&
            rows.at(reference.payloadId)->at("bytes") == reference.bytes);
  }
  require(requiredIds.size() == rows.size());
  publication.materialManifest = source.materialManifest;
  auto catalogConfiguration = configuration;
  if (!localConfigurationJson.empty()) {
    const auto local = nativeParseJson(localConfigurationJson);
    if (const auto profiles = local.find("request_transfer_profiles"); profiles != local.end()) {
      auto requestCatalog = config;
      requestCatalog["request_transfer_profiles"] = *profiles;
      catalogConfiguration = nativeCanonicalJson(requestCatalog);
    }
  }
  auto catalog = NativeRequestCatalog::load(catalogConfiguration, std::move(source), control);
  if (manifest) {
    require(manifest->canonicalGraphDigest == catalog.model.canonicalGraphDigest &&
            manifest->initializerDigest == catalog.model.canonicalInitializerDigest &&
            manifest->sourceRevision == catalog.model.descriptor.sourceRevision);
  }
  const auto audiences = payloadAudiences(*publication.materialManifest, config, catalog,
    [&] { control.requireActive(); });
  require(audiences.size() == rows.size());
  struct BundleReceipt
  {
    std::uint64_t size;
    std::string digest;
    const Audience* audience;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
  };
  std::map<ndn::Name, BundleReceipt> bundles;
  for (const auto& item : rows) {
    control.requireActive();
    const auto& row = *item.second;
    const auto& name = row.at("dataName").get_ref<const std::string&>();
    const ndn::Name dataName(name);
    if (manifest)
      require(name == dataName.toUri(ndn::name::UriFormat::CANONICAL));
    const auto bundleBytes = row.at("bundleBytes").get<std::uint64_t>();
    const auto& bundleDigest = row.at("bundleDigest").get_ref<const std::string&>();
    const auto offset = row.at("bundleOffset").get<std::uint64_t>();
    const auto size = row.at("bytes").get<std::uint64_t>();
    require(size && size <= NativeCanonicalMaterialBundleMaxBytes &&
            offset <= bundleBytes && size <= bundleBytes - offset);
    const auto& audience = audiences.at(item.first);
    auto [bundle, inserted] = bundles.try_emplace(dataName,
      BundleReceipt{bundleBytes, bundleDigest, &audience, {}});
    require(inserted || (bundle->second.size == bundleBytes &&
                         bundle->second.digest == bundleDigest &&
                         *bundle->second.audience == audience));
    bundle->second.ranges.emplace_back(offset, size);
    publication.materialPayloadIds.push_back(item.first);
    publication.materialDataNames.push_back(dataName.toUri(ndn::name::UriFormat::CANONICAL));
    publication.materialDigests.push_back(row.at("digest").get<std::string>());
  }
  struct PartInventory
  {
    const NativeStoredModelPart* reference;
    std::uint64_t count = 0;
    std::uint64_t bytes = 0;
  };
  std::map<ndn::Name, PartInventory> parts;
  if (manifest) {
    const auto metaPrefix = objects.publication().rootName.getPrefix(-1);
    std::size_t nextBundleId = 0;
    for (const auto& part : manifest->parts) {
      const auto prefix = part.root.getPrefix(-1);
      require(part.producer == handle.producer && part.root[-1] == ndn::name::Component("root") &&
              !metaPrefix.isPrefixOf(prefix) && !prefix.isPrefixOf(metaPrefix) &&
              parts.emplace(prefix, PartInventory{&part}).second);
      if (!canonicalLayout)
        continue;
      require(part.materialBytes <= partBudget &&
              part.objectCount <= bundles.size() - nextBundleId);
      const auto firstId = "material-bundle-" + std::to_string(nextBundleId);
      const auto end = nextBundleId + part.objectCount;
      const auto lastId = "material-bundle-" + std::to_string(end - 1);
      require(part.objectIdRanges == std::vector<std::string>{firstId + ".." + lastId});
      auto coverage = NativeJson::array();
      while (nextBundleId < end) {
        control.requireActive();
        const auto id = "material-bundle-" + std::to_string(nextBundleId++);
        const auto object = bundles.find(nativeStoredModelObjectName(prefix, id));
        require(object != bundles.end());
        coverage.push_back({id, object->second.size, object->second.digest});
      }
      if (part.catalogDigest != nativePlanningDigest(nativeCanonicalJson(coverage)))
        throw std::invalid_argument("DI_STORED_PREPARATION_PART_COVERAGE_DIGEST");
    }
    require(!canonicalLayout || nextBundleId == bundles.size());
    for (const auto& item : parts) {
      for (auto parent = item.first.getPrefix(-1); parent.size() >= handle.producer.size();
           parent = parent.getPrefix(-1))
        require(parts.count(parent) == 0);
    }
  }
  NativeStoredModelBundleReceipts bundleReceipts;
  for (auto& [name, bundle] : bundles) {
    control.requireActive();
    std::sort(bundle.ranges.begin(), bundle.ranges.end());
    std::uint64_t next = 0;
    for (const auto& range : bundle.ranges) {
      require(range.first == next);
      next += range.second;
    }
    require(next == bundle.size);
    if (!manifest) {
      const auto found = std::find_if(objects.objects().begin(), objects.objects().end(),
        [&](const auto& value) { return value.second.object.name == name; });
      require(found != objects.objects().end() &&
              found->first.compare(0, 16, "material-bundle-") == 0 &&
              found->second.object.plaintextBytes == bundle.size &&
              found->second.object.plaintextDigest == bundle.digest);
      continue;
    }
    // The meta receipt admits the plaintext identity and part namespace only.
    // Exact ciphertext index membership is established for the assigned parts at Selection.
    auto owner = parts.end();
    for (auto prefix = name.getPrefix(-1); prefix.size() >= handle.producer.size();
         prefix = prefix.getPrefix(-1)) {
      owner = parts.find(prefix);
      if (owner != parts.end())
        break;
    }
    require(owner != parts.end());
    auto& [reference, count, bytes] = owner->second;
    require(bundle.size <= reference->bundleObjectMaxBytes &&
            bundle.digest.size() == 71 && bundle.digest.compare(0, 7, "sha256:") == 0 &&
            std::all_of(bundle.digest.begin() + 7, bundle.digest.end(), [](char c) {
              return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            }));
    require(count < reference->objectCount && bundle.size <= reference->materialBytes - bytes);
    ++count;
    bytes += bundle.size;
    bundleReceipts.emplace(name.toUri(ndn::name::UriFormat::CANONICAL),
      NativeStoredModelBundleReceipt{reference->partId, std::move(bundle.digest), bundle.size});
  }
  for (const auto& item : parts) {
    const auto& [reference, count, bytes] = item.second;
    require(count == reference->objectCount && bytes == reference->materialBytes);
  }
  const auto setReference = [&](const std::string& id, std::string& name, std::string& digest,
                                std::uint64_t& size) {
    const auto& object = objects.objects().at(id).object;
    name = object.name.toUri(ndn::name::UriFormat::CANONICAL);
    digest = object.plaintextDigest;
    size = object.plaintextBytes;
  };
  setReference("material-manifest", publication.materialManifestDataName,
    publication.materialManifestDigest, publication.materialManifestBytes);
  setReference("material-receipt", publication.materialReceiptDataName,
    publication.materialReceiptDigest, publication.materialReceiptBytes);
  setReference("prepared-metadata", publication.preparedMetadataDataName,
    publication.preparedMetadataDigest, publication.preparedMetadataBytes);
  publication.rootDataName = objects.objects().at("business-root").object.name.toUri(
    ndn::name::UriFormat::CANONICAL);
  publication.artifactProfileDigest = root.at("artifactProfileDigest");
  publication.rollbackOwned = false;
  publication.validate();
  if (catalog.model.canonicalInitializerBytes) {
    require(facts.at("canonicalInitializerBytes") == catalog.model.canonicalInitializerBytes &&
            facts.at("canonicalInitializerObjectDigest") ==
              catalog.model.canonicalInitializerObjectDigest);
  }
  else {
    require(!facts.contains("canonicalInitializerBytes") &&
            !facts.contains("canonicalInitializerObjectDigest"));
  }
  require(catalog.model.descriptor.modelDigest() == objects.modelDigest() &&
          root.at("modelSemanticIdentityDigest") == objects.modelDigest() &&
          root.at("modelIdentityDigest") == catalog.model.descriptor.contentDigest &&
          root.at("modelName") == catalog.model.descriptor.modelName &&
          facts.at("canonicalSourceDigest") == catalog.model.canonicalSourceDigest &&
          facts.at("canonicalSourceBytes") == catalog.model.canonicalSourceBytes &&
          facts.at("packageManifestDigest") == catalog.model.modelManifestDigest &&
          facts.at("materialIdentityDigest") == publication.materialManifest->manifestDigest &&
          publication.artifactProfileDigest ==
            catalog.preparation->publicationFor(catalog.model.descriptor).artifactProfileDigest);
  return {std::move(catalog), std::move(publication), std::move(objects), configuration,
          std::move(bundleReceipts)};
}

} // namespace ndnsf::di
