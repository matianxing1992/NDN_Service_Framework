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
  // "bool" is the C14 candidate-mask dtype; the remaining formats are the
  // frozen state/tensor formats of the official export.
  static const std::set<std::string> value{"float32", "float16", "bfloat16", "int64",
                                           "int32", "uint8", "int8", "bool"};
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
const char*
toString(DeepSeekV41CarriedTensorKind kind) noexcept
{
  switch (kind) {
  case DeepSeekV41CarriedTensorKind::COMPRESS_KV:
    return "compress_kv";
  case DeepSeekV41CarriedTensorKind::INDEX_K:
    return "index_k";
  case DeepSeekV41CarriedTensorKind::TOPK_IDX:
    return "topk_idx";
  case DeepSeekV41CarriedTensorKind::CANDIDATE_MASK:
    return "candidate_mask";
  case DeepSeekV41CarriedTensorKind::COUNTERS:
    return "counters";
  }
  return "compress_kv";
}

std::optional<DeepSeekV41CarriedTensorKind>
carriedKind(const std::string& value)
{
  if (value == "compress_kv") return DeepSeekV41CarriedTensorKind::COMPRESS_KV;
  if (value == "index_k") return DeepSeekV41CarriedTensorKind::INDEX_K;
  if (value == "topk_idx") return DeepSeekV41CarriedTensorKind::TOPK_IDX;
  if (value == "candidate_mask") return DeepSeekV41CarriedTensorKind::CANDIDATE_MASK;
  if (value == "counters") return DeepSeekV41CarriedTensorKind::COUNTERS;
  return std::nullopt;
}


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

namespace {

std::optional<std::uint64_t>
lastIndexProducer(const std::vector<DeepSeekV41LayerFacts>& layers,
                  const DeepSeekV41LayerFacts& consumer)
{
  for (auto index = consumer.index; index > 0; --index) {
    const auto& layer = layers.at(index - 1);
    if (layer.kvProducer == consumer.kvProducer && layer.indexSource)
      return layer.index;
  }
  return std::nullopt;
}

bool
carriedCoversProducerField(const std::vector<DeepSeekV41CarriedTensorFacts>& carried,
                           std::uint64_t producer, std::uint64_t consumer,
                           std::initializer_list<DeepSeekV41CarriedTensorKind> kinds)
{
  for (const auto& entry : carried) {
    if (entry.producerLayer != producer)
      continue;
    if (std::find(kinds.begin(), kinds.end(), entry.kind) == kinds.end())
      continue;
    if (std::find(entry.consumers.begin(), entry.consumers.end(), consumer) !=
        entry.consumers.end())
      return true;
  }
  return false;
}

bool
carriedResolvesCut(const std::vector<DeepSeekV41LayerFacts>& layers,
                   const std::vector<DeepSeekV41CarriedTensorFacts>& carried,
                   std::uint64_t cut)
{
  if (carried.empty())
    return false;
  const bool live = !carried.front().liveTensor.empty();
  for (std::uint64_t consumer = cut; consumer < layers.size(); ++consumer) {
    const auto& layer = layers.at(static_cast<std::size_t>(consumer));
    if (layer.kvProducer && *layer.kvProducer < cut &&
        (!carriedCoversProducerField(carried, *layer.kvProducer, consumer,
                                     {DeepSeekV41CarriedTensorKind::COMPRESS_KV}) ||
         (live && !carriedCoversProducerField(carried, *layer.kvProducer, consumer,
                                             {DeepSeekV41CarriedTensorKind::COUNTERS}))))
      return false;
    if ((!live || layer.indexSource) && layer.indexKProducer && *layer.indexKProducer < cut &&
        !carriedCoversProducerField(carried, *layer.indexKProducer, consumer,
                                    {DeepSeekV41CarriedTensorKind::INDEX_K}))
      return false;
    if (live && layer.attention == DeepSeekV41AttentionMode::REUSE) {
      const auto producer = lastIndexProducer(layers, layer);
      if (!producer || (*producer < cut &&
          !carriedCoversProducerField(carried, *producer, consumer,
                                      {DeepSeekV41CarriedTensorKind::TOPK_IDX})))
        return false;
    }
    if (layer.candidateMaskProducer && *layer.candidateMaskProducer < cut &&
        !carriedCoversProducerField(carried,
                                    *layer.candidateMaskProducer, consumer,
                                    {DeepSeekV41CarriedTensorKind::CANDIDATE_MASK,
                                     DeepSeekV41CarriedTensorKind::TOPK_IDX}))
      return false;
  }
  return true;
}

} // namespace

std::vector<std::uint64_t>
DeepSeekV41Facts::derivedLegalWholeLayerCuts() const
{
  std::vector<std::uint64_t> result;
  if (layers.size() != layerCount)
    return result;
  for (std::uint64_t cut = 1; cut < layerCount; ++cut) {
    const auto conflict = dependencyConflict(cut);
    if (!conflict.empty()) {
      // A cut that separates a declared producer from its declared consumers is
      // admitted by C14; an undeclared crossing remains illegal.
      if (carriedResolvesCut(layers, carriedState, cut))
        result.push_back(cut);
      continue;
    }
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
  }
}

void
DeepSeekV41Facts::validateCarriedState() const
{
  if (carriedState.empty())
    return;
  if (schema != SCHEMA_V2)
    fail("carriedState requires the facts v2 schema");
  const bool live = !carriedState.front().liveTensor.empty();
  std::set<std::string> liveTensors;
  std::set<std::pair<std::uint64_t, std::uint64_t>> declared;
  for (const auto& item : carriedState) {
    const std::string kindName = toString(item.kind);
    if (live != !item.liveTensor.empty())
      fail("carriedState mixes live graph tensors and persistent slot declarations");
    if (live && !liveTensors.insert(item.liveTensor).second)
      fail("carriedState repeats live tensor '" + item.liveTensor + "'");
    if (item.producerLayer >= layerCount)
      fail("carried state '" + kindName + "' names a producer layer out of range");
    if (item.consumers.empty())
      fail("carried state '" + kindName + "' declares no consumer");
    if (!declared.insert({item.producerLayer,
                          static_cast<std::uint64_t>(item.kind)}).second)
      fail("carried state '" + kindName + "' is declared twice for producer layer " +
           std::to_string(item.producerLayer));
    const auto& producerLayer = layers.at(static_cast<std::size_t>(item.producerLayer));
    std::set<std::uint64_t> consumers;
    std::uint64_t previous = 0;
    bool first = true;
    for (const auto consumer : item.consumers) {
      if (consumer >= layerCount)
        fail("carried state '" + kindName + "' names a consumer layer out of range");
      if (consumer <= item.producerLayer)
        fail("carried state '" + kindName + "' consumer " + std::to_string(consumer) +
             " does not follow producer " + std::to_string(item.producerLayer));
      if (!first && consumer <= previous)
        fail("carried state '" + kindName + "' consumers are not strictly increasing");
      previous = consumer;
      first = false;
      if (!consumers.insert(consumer).second)
        fail("carried state '" + kindName + "' declares a duplicate consumer");
    }
    if (!knownDtypes().count(item.dtype))
      fail("carried state '" + kindName + "' has unsupported dtype '" + item.dtype + "'");
    if (item.shape.empty())
      fail("carried state '" + kindName + "' has an empty shape");
    const bool tokenIndexed = live && item.kind == DeepSeekV41CarriedTensorKind::TOPK_IDX;
    if (tokenIndexed && (item.shape.size() != 3 || item.shape[0] != 1 ||
        item.shape[1] != DeepSeekV41CarriedTensorFacts::TOKEN_SEQUENCE_DIMENSION))
      fail("live topk_idx must have shape [1, seq, topK]");
    for (std::size_t axis = 0; axis < item.shape.size(); ++axis) {
      if (item.shape[axis] <= 0 && !(tokenIndexed && axis == 1))
        fail("carried state '" + kindName + "' has an invalid tensor dimension");
    }
    const auto integerDtype = [&] {
      return item.dtype == "int32" || item.dtype == "int64" ||
             item.dtype == "uint8" || item.dtype == "int8" || item.dtype == "bool";
    };
    switch (item.kind) {
    case DeepSeekV41CarriedTensorKind::COMPRESS_KV:
    case DeepSeekV41CarriedTensorKind::INDEX_K:
      if (producerLayer.attention != DeepSeekV41AttentionMode::FULL)
        fail("carried state '" + kindName + "' producer layer " +
             std::to_string(item.producerLayer) + " is not a full-attention owner");
      if (item.validRegion != DeepSeekV41ValidRegionKind::COMPRESSED_GROUP ||
          item.capacity != 0 || item.ratio != compressionRatio(producerLayer.compression))
        fail("carried state '" + kindName +
             "' must use the compressed-group validity rule of its owner group");
      break;
    case DeepSeekV41CarriedTensorKind::TOPK_IDX:
      if (!(live ? producerLayer.indexSource : producerLayer.candidateSource))
        fail("carried state 'topk_idx' producer does not produce routing state");
      if (!integerDtype())
        fail("carried state 'topk_idx' must use an integer dtype");
      if (item.validRegion != DeepSeekV41ValidRegionKind::COMPRESSED_GROUP ||
          item.capacity != 0 || item.ratio == 0 ||
          (live && item.ratio != compressionRatio(producerLayer.compression)))
        fail("carried state 'topk_idx' must declare a non-zero compressed-group ratio");
      break;
    case DeepSeekV41CarriedTensorKind::CANDIDATE_MASK:
      if (!producerLayer.candidateSource)
        fail("carried candidate-mask producer layer " + std::to_string(item.producerLayer) +
             " does not produce a candidate mask");
      if (!integerDtype())
        fail("carried state 'candidate_mask' must use an integer/bool dtype");
      if (item.validRegion != DeepSeekV41ValidRegionKind::COMPRESSED_GROUP ||
          item.capacity != 0 || item.ratio == 0)
        fail("carried state 'candidate_mask' must declare a non-zero compressed-group ratio");
      break;
    case DeepSeekV41CarriedTensorKind::COUNTERS:
      if (!integerDtype())
        fail("carried state 'counters' must use an integer dtype");
      if (item.validRegion != DeepSeekV41ValidRegionKind::COUNT || item.capacity == 0 ||
          item.ratio != 0)
        fail("carried state 'counters' must declare a count validity rule");
      break;
    }
    if (item.counters.empty())
      fail("carried state '" + kindName + "' declares no counter slot");
    const auto slotNamed = [&producerLayer] (const std::string& name)
      -> const DeepSeekV41StateSlot* {
      for (const auto& slot : producerLayer.stateSlots) {
        if (slot.name == name)
          return &slot;
      }
      return nullptr;
    };
    const auto slotWithSuffix = [&producerLayer] (const std::string& suffix)
      -> const DeepSeekV41StateSlot* {
      for (const auto& slot : producerLayer.stateSlots) {
        if (slot.name.size() >= suffix.size() &&
            slot.name.compare(slot.name.size() - suffix.size(), suffix.size(), suffix) == 0)
          return &slot;
      }
      return nullptr;
    };
    // The carried declaration must reference a real producer state slot with the
    // same validity rule and dtype; otherwise the "carried" tensor is a second
    // invention next to the sealed state contract.
    if (item.kind != DeepSeekV41CarriedTensorKind::COUNTERS && !tokenIndexed) {
      const std::string suffix = std::string(".") + toString(item.kind);
      const auto* slot = slotWithSuffix(suffix);
      if (slot == nullptr)
        fail("carried state '" + kindName + "' has no producer state slot with suffix '" +
             suffix + "'");
      if (slot->validRegion != item.validRegion || slot->capacity != item.capacity ||
          slot->ratio != item.ratio)
        fail("carried state '" + kindName + "' validity differs from producer slot '" +
             slot->name + "'");
      if (slot->dtype != item.dtype)
        fail("carried state '" + kindName + "' dtype differs from producer slot '" +
             slot->name + "'");
      if (slot->shape != item.shape)
        fail("carried state '" + kindName + "' shape differs from producer slot '" +
             slot->name + "'");
    }
    for (const auto& counter : item.counters) {
      const auto* slot = slotNamed(counter);
      if (slot == nullptr || slot->validRegion != DeepSeekV41ValidRegionKind::COUNT)
        fail("carried state '" + kindName + "' counter '" + counter +
             "' is not a count state of the producer layer");
      if (slot->capacity == 0 || slot->ratio != 0)
        fail("carried state '" + kindName + "' counter '" + counter +
             "' has an invalid count region");
      if (live && item.kind == DeepSeekV41CarriedTensorKind::COUNTERS &&
          (item.counters.size() != 1 || item.dtype != slot->dtype ||
           item.shape != slot->shape || item.capacity != slot->capacity))
        fail("live counter contract differs from state slot '" + counter + "'");
    }
    const auto readsProducer = [&] (const DeepSeekV41LayerFacts& layer) {
      switch (item.kind) {
      case DeepSeekV41CarriedTensorKind::COMPRESS_KV:
      case DeepSeekV41CarriedTensorKind::COUNTERS:
        return layer.kvProducer && *layer.kvProducer == item.producerLayer;
      case DeepSeekV41CarriedTensorKind::INDEX_K:
        return (!live || layer.indexSource) && layer.indexKProducer &&
               *layer.indexKProducer == item.producerLayer;
      case DeepSeekV41CarriedTensorKind::TOPK_IDX:
        if (live)
          return layer.attention == DeepSeekV41AttentionMode::REUSE &&
                 lastIndexProducer(layers, layer) == item.producerLayer;
        [[fallthrough]];
      case DeepSeekV41CarriedTensorKind::CANDIDATE_MASK:
        return layer.candidateMaskProducer &&
               *layer.candidateMaskProducer == item.producerLayer;
      }
      return false;
    };
    for (std::uint64_t index = 0; index < layerCount; ++index) {
      if (index == item.producerLayer)
        continue;
      if (readsProducer(layers.at(static_cast<std::size_t>(index))) &&
          consumers.count(index) == 0) {
        fail("carried state '" + kindName + "' consumer closure omits layer " +
             std::to_string(index));
      }
    }
    for (const auto consumer : item.consumers) {
      if (!readsProducer(layers.at(static_cast<std::size_t>(consumer))))
        fail("carried state '" + kindName + "' consumer " + std::to_string(consumer) +
             " does not read producer " + std::to_string(item.producerLayer));
    }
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

  validateCarriedState();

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
  if (!carriedState.empty()) {
    auto sorted = carriedState;
    std::sort(sorted.begin(), sorted.end(), [](const auto& left, const auto& right) {
      return std::make_pair(left.producerLayer, static_cast<std::uint64_t>(left.kind)) <
             std::make_pair(right.producerLayer, static_cast<std::uint64_t>(right.kind));
    });
    NativeJson carried = NativeJson::array();
    for (const auto& item : sorted) {
      NativeJson encoded{
        {"producerLayer", item.producerLayer},
        {"tensorKind", toString(item.kind)},
        {"consumers", item.consumers},
        {"dtype", item.dtype},
        {"shape", item.shape},
        {"validRegion", NativeJson{{"kind", toString(item.validRegion)},
                                   {"capacity", item.capacity},
                                   {"ratio", item.ratio}}},
        {"counters", item.counters}};
      if (!item.liveTensor.empty()) {
        encoded["liveTensor"] = item.liveTensor;
        for (std::size_t axis = 0; axis < item.shape.size(); ++axis) {
          if (item.shape[axis] == DeepSeekV41CarriedTensorFacts::TOKEN_SEQUENCE_DIMENSION)
            encoded["shape"][axis] = "seq";
        }
      }
      carried.push_back(std::move(encoded));
    }
    value["carriedState"] = std::move(carried);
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
                    {"parallel", "carriedState"});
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
  if (root.contains("carriedState")) {
    const auto& carried = root.at("carriedState");
    if (!carried.is_array() || carried.empty())
      fail("field 'root.carriedState' is not a non-empty array");
    for (const auto& item : carried) {
      requireObject(item, "root.carriedState");
      requireKeysExcept(item, "root.carriedState",
                        {"producerLayer", "tensorKind", "consumers", "dtype", "shape",
                         "validRegion", "counters"}, {"liveTensor"});
      const auto kind = carriedKind(requireString(item, "root.carriedState", "tensorKind"));
      if (!kind)
        fail("field 'root.carriedState.tensorKind' is not a known carried tensor kind");
      DeepSeekV41CarriedTensorFacts entry;
      entry.kind = *kind;
      entry.producerLayer = requireUint(item, "root.carriedState", "producerLayer", true);
      entry.dtype = requireString(item, "root.carriedState", "dtype");
      if (item.contains("liveTensor"))
        entry.liveTensor = requireString(item, "root.carriedState", "liveTensor");
      const auto& consumers = item.at("consumers");
      if (!consumers.is_array() || consumers.empty())
        fail("field 'root.carriedState.consumers' is not a non-empty array");
      for (const auto& consumer : consumers) {
        if (!consumer.is_number_unsigned())
          fail("field 'root.carriedState.consumers' has a non-unsigned layer");
        entry.consumers.push_back(consumer.get<std::uint64_t>());
      }
      const auto& shape = item.at("shape");
      if (!shape.is_array() || shape.empty())
        fail("field 'root.carriedState.shape' is not a non-empty array");
      for (const auto& dimension : shape) {
        if (!entry.liveTensor.empty() && dimension == "seq")
          entry.shape.push_back(DeepSeekV41CarriedTensorFacts::TOKEN_SEQUENCE_DIMENSION);
        else if (!dimension.is_number_integer() || dimension.get<std::int64_t>() <= 0)
          fail("field 'root.carriedState.shape' has a non-positive dimension");
        else
          entry.shape.push_back(dimension.get<std::int64_t>());
      }
      const auto& region = item.at("validRegion");
      requireObject(region, "root.carriedState.validRegion");
      requireExactKeys(region, "root.carriedState.validRegion",
                       {"kind", "capacity", "ratio"});
      const auto regionKind = requireString(region, "root.carriedState.validRegion", "kind");
      if (regionKind == "window")
        entry.validRegion = DeepSeekV41ValidRegionKind::WINDOW;
      else if (regionKind == "compressed-group")
        entry.validRegion = DeepSeekV41ValidRegionKind::COMPRESSED_GROUP;
      else if (regionKind == "count")
        entry.validRegion = DeepSeekV41ValidRegionKind::COUNT;
      else if (regionKind == "prefix-tail")
        entry.validRegion = DeepSeekV41ValidRegionKind::PREFIX_TAIL;
      else
        fail("field 'root.carriedState.validRegion.kind' is not a known region kind");
      entry.capacity = requireUint(region, "root.carriedState.validRegion", "capacity", true);
      entry.ratio = requireUint(region, "root.carriedState.validRegion", "ratio", true);
      const auto& counters = item.at("counters");
      if (!counters.is_array() || counters.empty())
        fail("field 'root.carriedState.counters' is not a non-empty array");
      for (const auto& counter : counters) {
        if (!counter.is_string() || counter.get<std::string>().empty())
          fail("field 'root.carriedState.counters' has an invalid name");
        entry.counters.push_back(counter.get<std::string>());
      }
      facts.carriedState.push_back(std::move(entry));
    }
  }
  facts.validate();
  return facts;
}

} // namespace ndnsf::di::deepseek
