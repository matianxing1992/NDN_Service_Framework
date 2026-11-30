#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"

#include <set>

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

namespace ndnsf::di::deepseek {
namespace {

using ndnsf::di::NativeJson;

[[noreturn]] void
fail(const std::string& message)
{
  throw std::invalid_argument("deepseek v41 facts: " + message);
}

void
requireObject(const NativeJson& value, const std::string& where)
{
  if (!value.is_object())
    fail("field '" + where + "' is not an object");
}

void
requireExactKeys(const NativeJson& object, const std::string& where,
                 std::initializer_list<const char*> keys)
{
  std::set<std::string> allowed;
  for (const auto* key : keys)
    allowed.insert(key);
  for (const auto& item : object.items()) {
    if (!allowed.count(item.key()))
      fail("unknown field '" + item.key() + "' in '" + where + "'");
  }
  for (const auto* key : keys) {
    if (!object.count(key))
      fail("missing field '" + std::string(key) + "' in '" + where + "'");
  }
}

void
requireKeysExcept(const NativeJson& object, const std::string& where,
                  std::initializer_list<const char*> required,
                  std::initializer_list<const char*> optional)
{
  std::set<std::string> allowed;
  for (const auto* key : required) allowed.insert(key);
  for (const auto* key : optional) allowed.insert(key);
  for (const auto& item : object.items()) {
    if (!allowed.count(item.key()))
      fail("unknown field '" + item.key() + "' in '" + where + "'");
  }
  for (const auto* key : required) {
    if (!object.count(key))
      fail("missing field '" + std::string(key) + "' in '" + where + "'");
  }
}

void
requireAllowedKeys(const NativeJson& object, const std::string& where,
                   std::initializer_list<const char*> keys)
{
  for (const auto& item : object.items()) {
    bool allowed = false;
    for (const auto* key : keys) {
      if (item.key() == key) {
        allowed = true;
        break;
      }
    }
    if (!allowed)
      fail("unknown field '" + item.key() + "' in '" + where + "'");
  }
}

std::string
requireString(const NativeJson& object, const std::string& where, const char* key){
  const auto& value = object.at(key);
  if (!value.is_string())
    fail("field '" + where + "." + key + "' is not a string");
  auto text = value.get<std::string>();
  if (text.empty())
    fail("field '" + where + "." + key + "' is empty");
  return text;
}

std::uint64_t
requireUint(const NativeJson& object, const std::string& where, const char* key,
            bool allowZero)
{
  const auto& value = object.at(key);
  if (!value.is_number_unsigned())
    fail("field '" + where + "." + key + "' is not an unsigned integer");
  const auto number = value.get<std::uint64_t>();
  if (!allowZero && number == 0)
    fail("field '" + where + "." + key + "' is zero");
  return number;
}

bool
requireBool(const NativeJson& object, const std::string& where, const char* key)
{
  const auto& value = object.at(key);
  if (!value.is_boolean())
    fail("field '" + where + "." + key + "' is not a boolean");
  return value.get<bool>();
}

std::optional<std::uint64_t>
requireOptionalLayer(const NativeJson& object, const std::string& where, const char* key)
{
  const auto& value = object.at(key);
  if (value.is_null())
    return std::nullopt;
  if (!value.is_number_unsigned())
    fail("field '" + where + "." + key + "' is neither null nor an unsigned integer");
  return value.get<std::uint64_t>();
}

std::vector<std::int64_t>
requireShape(const NativeJson& value, const std::string& where)
{
  if (!value.is_array() || value.empty())
    fail("field '" + where + "' is not a non-empty shape array");
  std::vector<std::int64_t> shape;
  shape.reserve(value.size());
  for (const auto& dimension : value) {
    if (!dimension.is_number_unsigned())
      fail("field '" + where + "' has a non-unsigned dimension");
    const auto size = dimension.get<std::uint64_t>();
    if (size == 0)
      fail("field '" + where + "' has a zero dimension");
    if (size > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
      fail("field '" + where + "' has a dimension that does not fit int64");
    shape.push_back(static_cast<std::int64_t>(size));
  }
  return shape;
}

DeepSeekV41AttentionMode
decodeAttention(const std::string& text, const std::string& where)
{
  if (text == "SWA")
    return DeepSeekV41AttentionMode::SWA;
  if (text == "FULL")
    return DeepSeekV41AttentionMode::FULL;
  if (text == "REUSE")
    return DeepSeekV41AttentionMode::REUSE;
  if (text == "REINDEX")
    return DeepSeekV41AttentionMode::REINDEX;
  fail("field '" + where + "' has unsupported attention mode '" + text + "'");
}

DeepSeekV41CompressionMode
decodeCompression(const std::string& text, const std::string& where)
{
  if (text == "none")
    return DeepSeekV41CompressionMode::NONE;
  if (text == "ratio1")
    return DeepSeekV41CompressionMode::RATIO_1;
  if (text == "ratio2")
    return DeepSeekV41CompressionMode::RATIO_2;
  fail("field '" + where + "' has unsupported compression mode '" + text + "'");
}

DeepSeekV41ValidRegionKind
decodeRegionKind(const std::string& text, const std::string& where)
{
  if (text == "window")
    return DeepSeekV41ValidRegionKind::WINDOW;
  if (text == "compressed-group")
    return DeepSeekV41ValidRegionKind::COMPRESSED_GROUP;
  if (text == "count")
    return DeepSeekV41ValidRegionKind::COUNT;
  if (text == "prefix-tail")
    return DeepSeekV41ValidRegionKind::PREFIX_TAIL;
  fail("field '" + where + "' has unsupported valid-region kind '" + text + "'");
}

DeepSeekV41StateInitKind
decodeInitKind(const std::string& text, const std::string& where)
{
  if (text == "zeros")
    return DeepSeekV41StateInitKind::ZEROS;
  if (text == "value")
    return DeepSeekV41StateInitKind::VALUE;
  if (text == "neg_inf")
    return DeepSeekV41StateInitKind::NEG_INF;
  fail("field '" + where + "' has unsupported initial-value kind '" + text + "'");
}

void
decodeStateInit(const NativeJson& value, const std::string& where,
                DeepSeekV41StateSlot& slot)
{
  requireObject(value, where);
  slot.initKind = decodeInitKind(requireString(value, where, "kind"), where + ".kind");
  if (slot.initKind != DeepSeekV41StateInitKind::VALUE) {
    requireExactKeys(value, where, {"kind"});
    slot.initValue = 0;
    return;
  }
  requireExactKeys(value, where, {"kind", "value"});
  const auto& number = value.at("value");
  if (!number.is_number_integer() ||
      (number.is_number_unsigned() &&
       number.get<std::uint64_t>() >
         static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
    fail("field '" + where + ".value' is not an int64 integer");
  slot.initValue = number.get<std::int64_t>();
}

DeepSeekV41StateSlot
decodeStateSlot(const NativeJson& value, const std::string& where)
{
  requireObject(value, where);
  // `init` is optional so a canonical facts document that only declares the
  // default all-zero initialization keeps its exact bytes and digest.
  requireAllowedKeys(value, where, {"name", "dtype", "shape", "validRegion", "init"});
  for (const auto* key : {"name", "dtype", "shape", "validRegion"}) {
    if (!value.count(key))
      fail("missing field '" + std::string(key) + "' in '" + where + "'");
  }
  DeepSeekV41StateSlot slot;
  slot.name = requireString(value, where, "name");
  slot.dtype = requireString(value, where, "dtype");
  slot.shape = requireShape(value.at("shape"), where + ".shape");
  const auto& region = value.at("validRegion");
  const auto regionWhere = where + ".validRegion";
  requireObject(region, regionWhere);
  requireExactKeys(region, regionWhere, {"kind", "capacity", "ratio"});
  slot.validRegion = decodeRegionKind(requireString(region, regionWhere, "kind"), regionWhere);
  slot.capacity = requireUint(region, regionWhere, "capacity", true);
  slot.ratio = requireUint(region, regionWhere, "ratio", true);
  if (value.contains("init"))
    decodeStateInit(value.at("init"), where + ".init", slot);
  return slot;
}

DeepSeekV41LayerFacts
decodeLayer(const NativeJson& value, const std::string& where)
{
  requireObject(value, where);
  requireExactKeys(value, where,
                   {"index", "attention", "compression", "engram", "nodes", "kvProducer",
                    "indexKProducer", "candidateMaskProducer", "indexSource",
                    "candidateSource", "candidateConsumer", "stateSlots"});
  DeepSeekV41LayerFacts layer;
  layer.index = requireUint(value, where, "index", true);
  layer.attention =
    decodeAttention(requireString(value, where, "attention"), where + ".attention");
  layer.compression =
    decodeCompression(requireString(value, where, "compression"), where + ".compression");
  layer.engram = requireBool(value, where, "engram");
  const auto& nodes = value.at("nodes");
  if (!nodes.is_array() || nodes.empty())
    fail("field '" + where + ".nodes' is not a non-empty node array");
  for (const auto& node : nodes) {
    if (!node.is_string() || node.get<std::string>().empty())
      fail("field '" + where + ".nodes' has an empty node id");
    layer.nodes.push_back(node.get<std::string>());
  }
  layer.kvProducer = requireOptionalLayer(value, where, "kvProducer");
  layer.indexKProducer = requireOptionalLayer(value, where, "indexKProducer");
  layer.candidateMaskProducer = requireOptionalLayer(value, where, "candidateMaskProducer");
  layer.indexSource = requireBool(value, where, "indexSource");
  layer.candidateSource = requireBool(value, where, "candidateSource");
  layer.candidateConsumer = requireBool(value, where, "candidateConsumer");
  const auto& slots = value.at("stateSlots");
  if (!slots.is_array() || slots.empty())
    fail("field '" + where + ".stateSlots' is not a non-empty slot array");
  for (std::size_t index = 0; index < slots.size(); ++index)
    layer.stateSlots.push_back(
      decodeStateSlot(slots.at(index), where + ".stateSlots[" + std::to_string(index) + "]"));
  return layer;
}

std::string
join(const std::vector<std::string>& parts)
{
  std::string result;
  for (std::size_t index = 0; index < parts.size(); ++index) {
    if (index != 0)
      result += " and ";
    result += parts.at(index);
  }
  return result;
}

/** Nearest earlier full-attention owner of the same compression group. */
std::optional<std::uint64_t>
previousFullOwner(const std::vector<DeepSeekV41LayerFacts>& layers, std::uint64_t index,
                  DeepSeekV41CompressionMode compression)
{
  for (std::uint64_t candidate = index; candidate > 0; --candidate) {
    const auto& layer = layers.at(candidate - 1);
    if (layer.attention == DeepSeekV41AttentionMode::FULL &&
        layer.compression == compression)
      return layer.index;
  }
  return std::nullopt;
}

const std::set<std::string>&
knownDtypes()
{
  static const std::set<std::string> value{"float32", "float16", "bfloat16", "int64",
                                           "int32", "uint8", "int8"};
  return value;
}

} // namespace

const char*
toString(DeepSeekV41AttentionMode mode) noexcept
{
  switch (mode) {
  case DeepSeekV41AttentionMode::SWA:
    return "SWA";
  case DeepSeekV41AttentionMode::FULL:
    return "FULL";
  case DeepSeekV41AttentionMode::REUSE:
    return "REUSE";
  case DeepSeekV41AttentionMode::REINDEX:
    return "REINDEX";
  }
  return "SWA";
}

const char*
toString(DeepSeekV41CompressionMode mode) noexcept
{
  switch (mode) {
  case DeepSeekV41CompressionMode::NONE:
    return "none";
  case DeepSeekV41CompressionMode::RATIO_1:
    return "ratio1";
  case DeepSeekV41CompressionMode::RATIO_2:
    return "ratio2";
  }
  return "none";
}

const char*
toString(DeepSeekV41ValidRegionKind kind) noexcept
{
  switch (kind) {
  case DeepSeekV41ValidRegionKind::WINDOW:
    return "window";
  case DeepSeekV41ValidRegionKind::COMPRESSED_GROUP:
    return "compressed-group";
  case DeepSeekV41ValidRegionKind::COUNT:
    return "count";
  case DeepSeekV41ValidRegionKind::PREFIX_TAIL:
    return "prefix-tail";
  }
  return "count";
}

const char*
toString(DeepSeekV41ShardAxisKind kind) noexcept
{
  switch (kind) {
  case DeepSeekV41ShardAxisKind::QUERY_HEADS:
    return "query_heads";
  case DeepSeekV41ShardAxisKind::KV_HEADS:
    return "kv_heads";
  case DeepSeekV41ShardAxisKind::INDEX_HEADS:
    return "index_heads";
  case DeepSeekV41ShardAxisKind::HIDDEN:
    return "hidden";
  case DeepSeekV41ShardAxisKind::INTERMEDIATE:
    return "intermediate";
  case DeepSeekV41ShardAxisKind::EXPERTS:
    return "experts";
  case DeepSeekV41ShardAxisKind::OUTPUT_GROUPS:
    return "output_groups";
  }
  return "hidden";
}

namespace {

std::optional<DeepSeekV41ShardAxisKind>
shardAxisKind(const std::string& value)
{
  for (const auto* candidate : {"query_heads", "kv_heads", "index_heads", "hidden",
                                "intermediate", "experts", "output_groups"}) {
    if (value == candidate) {
      if (value == "query_heads") return DeepSeekV41ShardAxisKind::QUERY_HEADS;
      if (value == "kv_heads") return DeepSeekV41ShardAxisKind::KV_HEADS;
      if (value == "index_heads") return DeepSeekV41ShardAxisKind::INDEX_HEADS;
      if (value == "intermediate") return DeepSeekV41ShardAxisKind::INTERMEDIATE;
      if (value == "experts") return DeepSeekV41ShardAxisKind::EXPERTS;
      if (value == "output_groups") return DeepSeekV41ShardAxisKind::OUTPUT_GROUPS;
      return DeepSeekV41ShardAxisKind::HIDDEN;
    }
  }
  return std::nullopt;
}

} // namespace

std::uint64_t
compressionRatio(DeepSeekV41CompressionMode mode) noexcept
{
  switch (mode) {
  case DeepSeekV41CompressionMode::NONE:
    return 0;
  case DeepSeekV41CompressionMode::RATIO_1:
    return 1;
  case DeepSeekV41CompressionMode::RATIO_2:
    return 2;
  }
  return 0;
}

const DeepSeekV41LayerFacts&
DeepSeekV41Facts::layerAt(std::uint64_t index) const
{
  if (index >= layers.size())
    fail("layer " + std::to_string(index) + " is outside the layer table");
  return layers.at(static_cast<std::size_t>(index));
}

std::string
DeepSeekV41Facts::dependencyConflict(std::uint64_t cut) const
{
  std::vector<std::string> parts;
  std::set<std::uint64_t> namedCompression;
  std::set<std::uint64_t> namedMask;
  bool indexKConflict = false;
  std::uint64_t indexKOwner = 0;
  for (std::uint64_t index = cut; index < layers.size(); ++index) {
    const auto& layer = layers.at(index);
    if (layer.kvProducer && *layer.kvProducer < cut &&
        namedCompression.insert(*layer.kvProducer).second) {
      parts.push_back("splits the compression group owned by layer " +
                      std::to_string(*layer.kvProducer));
    }
    if (layer.indexKProducer && *layer.indexKProducer < cut && !indexKConflict &&
        (!layer.kvProducer || layer.indexKProducer != layer.kvProducer)) {
      indexKConflict = true;
      indexKOwner = *layer.indexKProducer;
    }
    if (layer.candidateMaskProducer && *layer.candidateMaskProducer < cut &&
        namedMask.insert(*layer.candidateMaskProducer).second) {
      parts.push_back("splits the candidate mask dependency on layer " +
                      std::to_string(*layer.candidateMaskProducer));
    }
  }
  if (indexKConflict)
    parts.push_back("splits the index K dependency on layer " + std::to_string(indexKOwner));
  return join(parts);
}

std::vector<std::uint64_t>
DeepSeekV41Facts::derivedLegalWholeLayerCuts() const
{
  std::vector<std::uint64_t> result;
  if (layers.size() != layerCount)
    return result;
  for (std::uint64_t cut = 1; cut < layerCount; ++cut) {
    if (!dependencyConflict(cut).empty())
      continue;
    bool starts = layers.at(static_cast<std::size_t>(cut)).attention ==
                  DeepSeekV41AttentionMode::FULL;
    if (!starts) {
      starts = true;
      for (std::uint64_t index = cut; index < layerCount; ++index) {
        if (layers.at(static_cast<std::size_t>(index)).attention !=
            DeepSeekV41AttentionMode::SWA) {
          starts = false;
          break;
        }
      }
    }
    if (starts)
      result.push_back(cut);
  }
  return result;
}

void
DeepSeekV41Facts::validateParallel() const
{
  if (!parallel)
    fail("facts v2 requires the parallel section");
  if (parallel->shardableAxes.empty())
    fail("the parallel section declares no shardable axis");
  if (parallel->expertParallel.count == 0 || parallel->expertParallel.topK == 0 ||
      parallel->expertParallel.topK > parallel->expertParallel.count)
    fail("the expert-parallel count/topK declaration is invalid");
  if (parallel->expertParallel.shardMultiple == 0)
    fail("the expert-parallel shard multiple is zero");
  if (parallel->blockMultiple == 0)
    fail("the quantization block multiple is zero");
  if (parallel->engramMode != "host-gather" && parallel->engramMode != "tp-row-shard" &&
      parallel->engramMode != "none")
    fail("the Engram mode '" + parallel->engramMode + "' is not a known placement");
  if (parallel->legalDegrees.empty())
    fail("the parallel section declares no legal degree");
  std::set<std::string> names;
  for (const auto& axis : parallel->shardableAxes) {
    if (axis.name.empty())
      fail("a shardable axis has an empty name");
    if (!names.insert(axis.name).second)
      fail("the shardable axis '" + axis.name + "' is declared twice");
    if (axis.extent == 0)
      fail("the shardable axis '" + axis.name + "' has zero extent");
    if (axis.blockMultiple == 0 || axis.extent % axis.blockMultiple != 0)
      fail("the shardable axis '" + axis.name + "' is not block aligned");
  }
  std::uint64_t previousDegree = 0;
  for (const auto degree : parallel->legalDegrees) {
    if (degree != 1 && degree != 2 && degree != 4 && degree != 8)
      fail("legal degree " + std::to_string(degree) + " is not one of 1/2/4/8");
    if (degree <= previousDegree)
      fail("the legal-degree list is not strictly increasing");
    previousDegree = degree;
    for (const auto& axis : parallel->shardableAxes) {
      if (axis.replicable)
        continue;
      if (axis.extent % degree != 0)
        fail("degree " + std::to_string(degree) + " does not divide axis '" + axis.name + "'");
      if ((axis.extent / degree) % axis.blockMultiple != 0)
        fail("degree " + std::to_string(degree) + " leaves axis '" + axis.name +
             "' outside its block multiple");
    }
    if (parallel->expertParallel.count % degree != 0 ||
        (parallel->expertParallel.count / degree) % parallel->expertParallel.shardMultiple != 0)
      fail("degree " + std::to_string(degree) + " does not shard the expert axis evenly");
    if (parallel->blockMultiple % 1 != 0)
      fail("the quantization block multiple is invalid for degree " + std::to_string(degree));
  }
}

void
DeepSeekV41Facts::validate() const
{
  if (schema != SCHEMA && schema != SCHEMA_V2)
    fail("unsupported schema '" + schema + "'");
  if ((schema == SCHEMA_V2) != parallel.has_value()) {
    if (schema == SCHEMA)
      fail("facts v1 must not carry a parallel section");
    fail("facts v2 requires the parallel section");
  }
  if (parallel)
    validateParallel();
  if (adapterId != "deepseek-v41")
    fail("only the deepseek-v41 adapter is admitted, not '" + adapterId + "'");
  if (modelName.empty())
    fail("the model name is empty");
  if (revision.empty())
    fail("the source revision is empty");
  if (layerCount == 0)
    fail("the layer count is zero");
  if (hiddenSize == 0)
    fail("the hidden size is zero");
  if (nonModelInputMaxBytes == 0)
    fail("the non-model input byte cap is zero");
  if (nonModelInputMaxTensors == 0)
    fail("the non-model input tensor cap is zero");
  if (engram.layout.empty())
    fail("the Engram layout identity is empty");
  if (generation.tokenInputName.empty())
    fail("the generation token input name is empty");
  for (const auto* reserved : {"attention_mask", "position_ids", "cache_position"}) {
    if (generation.tokenInputName == reserved)
      fail(std::string("the generation token input uses the reserved name '") + reserved + "'");
  }
  if (generation.vocabularySize == 0)
    fail("the frozen vocabulary bound is zero");
  if (generation.eosTokenIds.empty())
    fail("the frozen EOS list is empty");
  for (std::size_t index = 0; index < generation.eosTokenIds.size(); ++index) {
    const auto token = generation.eosTokenIds.at(index);
    if (token < 0 || static_cast<std::uint64_t>(token) >= generation.vocabularySize)
      fail("frozen EOS token " + std::to_string(token) + " is outside the vocabulary");
    if (index != 0 && generation.eosTokenIds.at(index - 1) >= token)
      fail("the frozen EOS list is not strictly increasing");
  }
  if (!generation.positionInputPolicy.empty())
    fail("the DeepSeek position/cursor convention is graph-internal; "
         "facts.generation.positionInputPolicy must be empty");
  if (generation.maxContextTokens == 0)
    fail("the frozen context limit is zero");
  if (layers.size() != layerCount)
    fail("the layer count does not match the layer table");

  std::set<std::string> nodeOwners;
  std::set<std::string> stateNames;
  std::set<std::uint64_t> engramLayers;
  for (std::uint64_t index = 0; index < layerCount; ++index) {
    const auto& layer = layers.at(static_cast<std::size_t>(index));
    if (layer.index != index)
      fail("layer table entry " + std::to_string(index) + " declares layer " +
           std::to_string(layer.index));
    if (layer.nodes.empty())
      fail("layer " + std::to_string(index) + " owns no graph node");
    for (const auto& node : layer.nodes) {
      if (!nodeOwners.insert(node).second)
        fail("node '" + node + "' has more than one layer owner");
    }
    if (layer.engram && !engramLayers.insert(index).second)
      fail("layer " + std::to_string(index) + " is declared Engram twice");

    switch (layer.attention) {
    case DeepSeekV41AttentionMode::SWA:
      if (layer.compression != DeepSeekV41CompressionMode::NONE)
        fail("SWA layer " + std::to_string(index) + " declares a compression group");
      if (layer.kvProducer || layer.indexKProducer || layer.candidateMaskProducer)
        fail("SWA layer " + std::to_string(index) + " declares a compression producer");
      if (layer.indexSource || layer.candidateSource || layer.candidateConsumer)
        fail("SWA layer " + std::to_string(index) + " declares a CSA2 source");
      break;
    case DeepSeekV41AttentionMode::FULL:
      if (layer.compression == DeepSeekV41CompressionMode::NONE)
        fail("FULL layer " + std::to_string(index) + " declares no compression group");
      if (!layer.kvProducer || *layer.kvProducer != index)
        fail("FULL layer " + std::to_string(index) + " does not own its compressed KV");
      if (!layer.indexKProducer || *layer.indexKProducer != index)
        fail("FULL layer " + std::to_string(index) + " does not own its index K");
      if (!layer.indexSource)
        fail("FULL layer " + std::to_string(index) + " does not source index K");
      if (layer.candidateConsumer)
        fail("FULL layer " + std::to_string(index) + " consumes its own candidate mask");
      break;
    case DeepSeekV41AttentionMode::REUSE:
    case DeepSeekV41AttentionMode::REINDEX: {
      if (layer.compression == DeepSeekV41CompressionMode::NONE)
        fail("compressed layer " + std::to_string(index) + " declares no compression group");
      const auto owner = previousFullOwner(layers, index, layer.compression);
      if (!owner)
        fail("compressed layer " + std::to_string(index) +
             " has no earlier full-attention owner");
      if (!layer.kvProducer || *layer.kvProducer != *owner)
        fail("compressed layer " + std::to_string(index) +
             " names another compressed KV producer");
      if (!layer.indexKProducer || *layer.indexKProducer != *owner)
        fail("compressed layer " + std::to_string(index) + " names another index K producer");
      const bool reindex = layer.attention == DeepSeekV41AttentionMode::REINDEX;
      if (layer.indexSource != reindex)
        fail("layer " + std::to_string(index) + " has an inconsistent index-source mode");
      if (layer.candidateSource)
        fail("compressed layer " + std::to_string(index) + " produces a candidate mask");
      break;
    }
    }
    const bool producedMask = layer.candidateMaskProducer &&
                              *layer.candidateMaskProducer == index;
    const bool consumedMask = layer.candidateMaskProducer &&
                              *layer.candidateMaskProducer != index;
    if (layer.candidateSource != producedMask)
      fail("layer " + std::to_string(index) + " has an inconsistent candidate-mask source");
    if (layer.candidateConsumer != consumedMask)
      fail("layer " + std::to_string(index) + " has an inconsistent candidate-mask consumer");
    if (layer.candidateMaskProducer) {
      const auto producer = *layer.candidateMaskProducer;
      if (producer >= layerCount)
        fail("layer " + std::to_string(index) + " names a candidate-mask producer out of range");
      if (producer > index)
        fail("layer " + std::to_string(index) + " names a future candidate-mask producer");
      if (!layers.at(static_cast<std::size_t>(producer)).candidateSource)
        fail("layer " + std::to_string(index) +
             " names a layer that does not produce a candidate mask");
    }

    if (layer.stateSlots.empty())
      fail("layer " + std::to_string(index) + " declares no state slot");
    bool window = false;
    bool count = false;
    bool compressed = false;
    bool prefixTail = false;
    for (const auto& slot : layer.stateSlots) {
      if (slot.name.empty())
        fail("layer " + std::to_string(index) + " declares an unnamed state slot");
      if (!stateNames.insert(slot.name).second)
        fail("state slot '" + slot.name + "' has more than one owner");
      if (!knownDtypes().count(slot.dtype))
        fail("state slot '" + slot.name + "' has unsupported dtype '" + slot.dtype + "'");
      if (slot.shape.empty())
        fail("state slot '" + slot.name + "' has an empty shape");
      for (const auto dimension : slot.shape) {
        if (dimension <= 0)
          fail("state slot '" + slot.name + "' has a non-positive dimension");
      }
      switch (slot.validRegion) {
      case DeepSeekV41ValidRegionKind::WINDOW:
        if (slot.capacity == 0 || slot.ratio != 0)
          fail("window state slot '" + slot.name + "' has an invalid region rule");
        window = true;
        break;
      case DeepSeekV41ValidRegionKind::COMPRESSED_GROUP:
        if (slot.ratio == 0 || slot.capacity != 0)
          fail("compressed state slot '" + slot.name + "' has an invalid region rule");
        if (slot.ratio != compressionRatio(layer.compression))
          fail("compressed state slot '" + slot.name + "' has another compression ratio");
        compressed = true;
        break;
      case DeepSeekV41ValidRegionKind::COUNT:
        if (slot.capacity == 0 || slot.ratio != 0)
          fail("count state slot '" + slot.name + "' has an invalid region rule");
        count = true;
        break;
      case DeepSeekV41ValidRegionKind::PREFIX_TAIL:
        if (slot.capacity == 0 || slot.ratio != 0)
          fail("Engram state slot '" + slot.name + "' has an invalid region rule");
        if (!layer.engram)
          fail("non-Engram layer " + std::to_string(index) +
               " declares an Engram prefix tail");
        prefixTail = true;
        break;
      }
      switch (slot.initKind) {
      case DeepSeekV41StateInitKind::ZEROS:
        if (slot.initValue != 0)
          fail("state slot '" + slot.name + "' declares a value for its zero default");
        break;
      case DeepSeekV41StateInitKind::VALUE:
        if (slot.dtype != "int64" && slot.dtype != "int32" &&
            slot.dtype != "int8" && slot.dtype != "uint8")
          fail("state slot '" + slot.name +
               "' declares an integer initial value for dtype '" + slot.dtype + "'");
        if (slot.dtype == "int8" &&
            (slot.initValue < -128 || slot.initValue > 127))
          fail("state slot '" + slot.name + "' initial value does not fit int8");
        if (slot.dtype == "uint8" &&
            (slot.initValue < 0 || slot.initValue > 255))
          fail("state slot '" + slot.name + "' initial value does not fit uint8");
        if (slot.dtype == "int32" &&
            (slot.initValue < std::numeric_limits<std::int32_t>::min() ||
             slot.initValue > std::numeric_limits<std::int32_t>::max()))
          fail("state slot '" + slot.name + "' initial value does not fit int32");
        break;
      case DeepSeekV41StateInitKind::NEG_INF:
        if (slot.dtype != "float32" && slot.dtype != "float16" &&
            slot.dtype != "bfloat16")
          fail("state slot '" + slot.name +
               "' declares a negative-infinity initial value for dtype '" +
               slot.dtype + "'");
        break;
      }
    }
    if (!window)
      fail("layer " + std::to_string(index) + " declares no window state slot");
    // A sliding-window layer owns its own position cursor, and the FULL owner
    // of a compression group owns the group's count.  REUSE/REINDEX layers read
    // the owner's compressed history and need not own a second count state; the
    // generated export only declares a cursor on the first layer of each role.
    if ((layer.attention == DeepSeekV41AttentionMode::SWA ||
         layer.attention == DeepSeekV41AttentionMode::FULL) && !count)
      fail("layer " + std::to_string(index) + " declares no count state slot");
    if (layer.attention == DeepSeekV41AttentionMode::SWA) {
      if (compressed)
        fail("SWA layer " + std::to_string(index) + " declares compressed-group state");
    }
    else if (layer.attention == DeepSeekV41AttentionMode::FULL && !compressed) {
      // Only the FULL owner of a compression group owns compress_kv/index_k and
      // its length state; REUSE/REINDEX layers read that owner's buffer.  The
      // real export therefore declares compressed-group state only on owner
      // layers, and a synthetic layout may still declare a per-layer copy.
      fail("FULL layer " + std::to_string(index) +
           " declares no compressed-group state");
    }
    if (prefixTail && !layer.engram)
      fail("layer " + std::to_string(index) +
           " declares an Engram prefix tail without Engram facts");
  }

  std::vector<std::uint64_t> declaredEngram(engramLayers.begin(), engramLayers.end());
  if (declaredEngram != engram.layers)
    fail("the Engram layer list contradicts the layer table");
  for (const auto layer : engram.layers) {
    if (layer >= layerCount)
      fail("Engram layer " + std::to_string(layer) + " is out of range");
  }

  if (legalWholeLayerCuts.empty())
    fail("no whole-layer cut is admitted");
  std::uint64_t previous = 0;
  const auto derived = derivedLegalWholeLayerCuts();
  const std::set<std::uint64_t> derivedSet(derived.begin(), derived.end());
  for (const auto cut : legalWholeLayerCuts) {
    if (cut == 0 || cut >= layerCount)
      fail("declared whole-layer cut " + std::to_string(cut) + " is out of range");
    if (cut <= previous)
      fail("declared whole-layer cuts are not strictly increasing");
    previous = cut;
    if (derivedSet.count(cut))
      continue;
    const auto conflict = dependencyConflict(cut);
    if (!conflict.empty())
      fail("declared whole-layer cut " + std::to_string(cut) + " " + conflict);
    fail("declared whole-layer cut " + std::to_string(cut) +
         " does not begin a full-attention or terminal-SWA horizon");
  }
}

std::string
DeepSeekV41Facts::canonicalJson() const
{
  validate();
  NativeJson layersJson = NativeJson::array();
  for (const auto& layer : layers) {
    NativeJson slotsJson = NativeJson::array();
    for (const auto& slot : layer.stateSlots) {
      NativeJson slotJson{
        {"name", slot.name},
        {"dtype", slot.dtype},
        {"shape", slot.shape},
        {"validRegion", NativeJson{{"kind", toString(slot.validRegion)},
                                   {"capacity", slot.capacity},
                                   {"ratio", slot.ratio}}}};
      // The all-zero default is the historical canonical form: omitting it
      // keeps every facts document that declares no initial value byte-identical.
      if (slot.initKind == DeepSeekV41StateInitKind::VALUE) {
        slotJson["init"] = NativeJson{{"kind", "value"}, {"value", slot.initValue}};
      }
      else if (slot.initKind == DeepSeekV41StateInitKind::NEG_INF) {
        slotJson["init"] = NativeJson{{"kind", "neg_inf"}};
      }
      slotsJson.push_back(std::move(slotJson));
    }
    layersJson.push_back(NativeJson{
      {"index", layer.index},
      {"attention", toString(layer.attention)},
      {"compression", toString(layer.compression)},
      {"engram", layer.engram},
      {"nodes", layer.nodes},
      {"kvProducer", layer.kvProducer ? NativeJson(*layer.kvProducer) : NativeJson(nullptr)},
      {"indexKProducer",
       layer.indexKProducer ? NativeJson(*layer.indexKProducer) : NativeJson(nullptr)},
      {"candidateMaskProducer",
       layer.candidateMaskProducer ? NativeJson(*layer.candidateMaskProducer)
                                   : NativeJson(nullptr)},
      {"indexSource", layer.indexSource},
      {"candidateSource", layer.candidateSource},
      {"candidateConsumer", layer.candidateConsumer},
      {"stateSlots", std::move(slotsJson)}});
  }
  NativeJson value{
    {"schema", schema},
    {"adapterId", adapterId},
    {"modelName", modelName},
    {"revision", revision},
    {"layerCount", layerCount},
    {"hiddenSize", hiddenSize},
    {"engram", NativeJson{{"layers", engram.layers}, {"layout", engram.layout}}},
    {"generation", NativeJson{{"tokenInputName", generation.tokenInputName},
                              {"vocabularySize", generation.vocabularySize},
                              {"eosTokenIds", generation.eosTokenIds},
                              {"positionInputPolicy", generation.positionInputPolicy},
                              {"maxContextTokens", generation.maxContextTokens}}},
    {"nonModelInputMaxBytes", nonModelInputMaxBytes},
    {"nonModelInputMaxTensors", nonModelInputMaxTensors},
    {"layers", std::move(layersJson)},
    {"legalWholeLayerCuts", legalWholeLayerCuts}};
  if (parallel) {
    NativeJson axes = NativeJson::array();
    for (const auto& axis : parallel->shardableAxes) {
      axes.push_back(NativeJson{{"name", axis.name},
                                {"kind", toString(axis.kind)},
                                {"extent", axis.extent},
                                {"blockMultiple", axis.blockMultiple},
                                {"replicable", axis.replicable},
                                {"stateOwner", axis.stateOwner}});
    }
    value["parallel"] = NativeJson{
      {"shardableAxes", std::move(axes)},
      {"expertParallel", NativeJson{{"count", parallel->expertParallel.count},
                                    {"topK", parallel->expertParallel.topK},
                                    {"shardMultiple", parallel->expertParallel.shardMultiple}}},
      {"blockMultiple", parallel->blockMultiple},
      {"legalDegrees", parallel->legalDegrees},
      {"engramMode", parallel->engramMode}};
  }
  return nativeCanonicalJson(value);
}

std::string
DeepSeekV41Facts::digest() const
{
  return nativePlanningDigest(canonicalJson());
}

DeepSeekV41Facts
DeepSeekV41Facts::fromJson(const std::string& json)
{
  const auto root = nativeParseJson(json);
  requireObject(root, "root");
  requireKeysExcept(root, "root",
                    {"schema", "adapterId", "modelName", "revision", "layerCount",
                     "hiddenSize", "engram", "generation", "nonModelInputMaxBytes",
                     "nonModelInputMaxTensors", "layers", "legalWholeLayerCuts"},
                    {"parallel"});
  DeepSeekV41Facts facts;
  facts.schema = requireString(root, "root", "schema");
  if (facts.schema != SCHEMA && facts.schema != SCHEMA_V2)
    fail("unsupported schema '" + facts.schema + "'");
  if (root.contains("parallel")) {
    if (facts.schema != SCHEMA_V2)
      fail("facts v1 must not carry a parallel section");
    const auto& parallelJson = root.at("parallel");
    requireObject(parallelJson, "root.parallel");
    requireExactKeys(parallelJson, "root.parallel",
                     {"shardableAxes", "expertParallel", "blockMultiple", "legalDegrees",
                      "engramMode"});
    DeepSeekV41ParallelFacts parallel;
    parallel.blockMultiple = requireUint(parallelJson, "root.parallel", "blockMultiple", false);
    parallel.engramMode = requireString(parallelJson, "root.parallel", "engramMode");
    const auto& axes = parallelJson.at("shardableAxes");
    if (!axes.is_array() || axes.empty())
      fail("field 'root.parallel.shardableAxes' is not a non-empty array");
    for (std::size_t index = 0; index < axes.size(); ++index) {
      const auto& axis = axes.at(index);
      requireObject(axis, "root.parallel.shardableAxes");
      requireExactKeys(axis, "root.parallel.shardableAxes",
                       {"name", "kind", "extent", "blockMultiple", "replicable", "stateOwner"});
      DeepSeekV41ShardableAxis parsed;
      parsed.name = requireString(axis, "root.parallel.shardableAxes", "name");
      const auto kind = shardAxisKind(requireString(axis, "root.parallel.shardableAxes", "kind"));
      if (!kind)
        fail("field 'root.parallel.shardableAxes.kind' is not a known axis kind");
      parsed.kind = *kind;
      parsed.extent = requireUint(axis, "root.parallel.shardableAxes", "extent", false);
      parsed.blockMultiple =
        requireUint(axis, "root.parallel.shardableAxes", "blockMultiple", false);
      if (!axis.at("replicable").is_boolean() || !axis.at("stateOwner").is_boolean())
        fail("field 'root.parallel.shardableAxes' has a non-boolean flag");
      parsed.replicable = axis.at("replicable").get<bool>();
      parsed.stateOwner = axis.at("stateOwner").get<bool>();
      parallel.shardableAxes.push_back(std::move(parsed));
    }
    const auto& experts = parallelJson.at("expertParallel");
    requireObject(experts, "root.parallel.expertParallel");
    requireExactKeys(experts, "root.parallel.expertParallel", {"count", "topK", "shardMultiple"});
    parallel.expertParallel.count =
      requireUint(experts, "root.parallel.expertParallel", "count", false);
    parallel.expertParallel.topK =
      requireUint(experts, "root.parallel.expertParallel", "topK", false);
    parallel.expertParallel.shardMultiple =
      requireUint(experts, "root.parallel.expertParallel", "shardMultiple", false);
    const auto& degrees = parallelJson.at("legalDegrees");
    if (!degrees.is_array() || degrees.empty())
      fail("field 'root.parallel.legalDegrees' is not a non-empty array");
    for (const auto& degree : degrees) {
      if (!degree.is_number_unsigned())
        fail("field 'root.parallel.legalDegrees' has a non-unsigned degree");
      parallel.legalDegrees.push_back(degree.get<std::uint64_t>());
    }
    facts.parallel = std::move(parallel);
  }
  else if (facts.schema == SCHEMA_V2) {
    fail("facts v2 requires the parallel section");
  }
  facts.adapterId = requireString(root, "root", "adapterId");
  facts.modelName = requireString(root, "root", "modelName");
  facts.revision = requireString(root, "root", "revision");
  facts.layerCount = requireUint(root, "root", "layerCount", false);
  facts.hiddenSize = requireUint(root, "root", "hiddenSize", false);
  facts.nonModelInputMaxBytes = requireUint(root, "root", "nonModelInputMaxBytes", false);
  facts.nonModelInputMaxTensors = requireUint(root, "root", "nonModelInputMaxTensors", false);

  const auto& generation = root.at("generation");
  requireObject(generation, "root.generation");
  requireExactKeys(generation, "root.generation",
                   {"tokenInputName", "vocabularySize", "eosTokenIds",
                    "positionInputPolicy", "maxContextTokens"});
  facts.generation.tokenInputName =
    requireString(generation, "root.generation", "tokenInputName");
  facts.generation.vocabularySize =
    requireUint(generation, "root.generation", "vocabularySize", false);
  if (!generation.at("positionInputPolicy").is_string())
    fail("field 'root.generation.positionInputPolicy' is not a string");
  facts.generation.positionInputPolicy =
    generation.at("positionInputPolicy").get<std::string>();
  facts.generation.maxContextTokens =
    requireUint(generation, "root.generation", "maxContextTokens", false);
  const auto& eos = generation.at("eosTokenIds");
  if (!eos.is_array() || eos.empty())
    fail("field 'root.generation.eosTokenIds' is not a non-empty token array");
  for (const auto& token : eos) {
    if (!token.is_number_integer() || token.get<std::int64_t>() < 0)
      fail("field 'root.generation.eosTokenIds' has a non-token entry");
    facts.generation.eosTokenIds.push_back(token.get<std::int64_t>());
  }

  const auto& engram = root.at("engram");
  requireObject(engram, "root.engram");
  requireExactKeys(engram, "root.engram", {"layers", "layout"});
  facts.engram.layout = requireString(engram, "root.engram", "layout");
  const auto& engramLayers = engram.at("layers");
  // A bounded component may legitimately contain no Engram layer at all (the
  // A-route cut-1 stage0 component is the frozen embedding + backbone layer 0,
  // and the official checkpoint places its Engram tables on layers 1 and 14);
  // an empty list is only accepted when no layer declares Engram, which the
  // cross-check below still enforces.
  if (!engramLayers.is_array())
    fail("field 'root.engram.layers' is not a layer array");
  for (const auto& layer : engramLayers) {
    if (!layer.is_number_unsigned())
      fail("field 'root.engram.layers' has a non-unsigned layer index");
    facts.engram.layers.push_back(layer.get<std::uint64_t>());
  }

  const auto& layers = root.at("layers");
  if (!layers.is_array())
    fail("field 'root.layers' is not an array");
  for (std::size_t index = 0; index < layers.size(); ++index) {
    facts.layers.push_back(
      decodeLayer(layers.at(index), "root.layers[" + std::to_string(index) + "]"));
  }

  const auto& cuts = root.at("legalWholeLayerCuts");
  if (!cuts.is_array())
    fail("field 'root.legalWholeLayerCuts' is not an array");
  for (const auto& cut : cuts) {
    if (!cut.is_number_unsigned())
      fail("field 'root.legalWholeLayerCuts' has a non-unsigned cut");
    facts.legalWholeLayerCuts.push_back(cut.get<std::uint64_t>());
  }
  facts.validate();
  return facts;
}

} // namespace ndnsf::di::deepseek
