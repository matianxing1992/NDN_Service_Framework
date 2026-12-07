#include "onnx-rank-region.hpp"

#include <algorithm>
#include <filesystem>
#include <set>
#include <stdexcept>

namespace ndnsf::di {
namespace {

using Value = onnx::ValueInfoProto;

/** One Identity alias that bindOutput inserted for a renamed export. */
struct OutputAlias
{
  std::size_t nodeIndex;
  std::string sourceName;
  std::string targetName;
};

/**
 * Move single aliases of node-produced values onto their producers.
 *
 * A node-produced value that is exported once under a different name can use
 * that exported name directly: renaming the producer output and every consumer
 * preserves topology and removes the compiler-inserted Identity. Inputs,
 * initializers, directly exported values and values with several aliases keep
 * the explicit Identity so every public name remains available.
 */
void
eliminateOutputAliases(onnx::GraphProto& graph, const std::vector<OutputAlias>& aliases)
{
  if (aliases.empty()) return;

  std::set<std::string> inputs;
  for (const auto& input : graph.input()) inputs.insert(input.name());
  std::set<std::string> initializers;
  for (const auto& initializer : graph.initializer())
    initializers.insert(initializer.name());
  std::set<std::string> outputs;
  for (const auto& output : graph.output()) outputs.insert(output.name());

  std::map<std::string, std::size_t> nodeOutputs;
  for (const auto& node : graph.node()) {
    for (const auto& output : node.output())
      if (!output.empty()) ++nodeOutputs[output];
  }

  std::map<std::string, std::vector<std::size_t>> aliasesBySource;
  for (std::size_t i = 0; i < aliases.size(); ++i)
    aliasesBySource[aliases[i].sourceName].push_back(i);

  std::map<std::string, std::string> retargeted;
  std::set<std::size_t> removed;
  for (const auto& [source, indices] : aliasesBySource) {
    const auto produced = nodeOutputs.find(source);
    if (indices.size() != 1 || inputs.count(source) != 0 ||
        initializers.count(source) != 0 || outputs.count(source) != 0 ||
        produced == nodeOutputs.end() || produced->second != 1)
      continue;
    const auto& alias = aliases[indices.front()];
    retargeted.emplace(source, alias.targetName);
    removed.insert(alias.nodeIndex);
  }
  if (retargeted.empty()) return;

  for (auto& node : *graph.mutable_node()) {
    for (auto& input : *node.mutable_input()) {
      const auto found = retargeted.find(input);
      if (found != retargeted.end()) input = found->second;
    }
    for (auto& output : *node.mutable_output()) {
      const auto found = retargeted.find(output);
      if (found != retargeted.end()) output = found->second;
    }
  }

  // The graph output already carries the full type; a value_info for the same
  // value would be a stale duplicate after the producer moves to that name.
  auto* valueInfo = graph.mutable_value_info();
  google::protobuf::RepeatedPtrField<Value> keptValueInfo;
  keptValueInfo.Reserve(valueInfo->size());
  for (int i = 0; i < valueInfo->size(); ++i) {
    const auto& name = valueInfo->Get(i).name();
    if (retargeted.count(name) == 0)
      keptValueInfo.Add()->Swap(valueInfo->Mutable(i));
  }
  valueInfo->Swap(&keptValueInfo);

  // Compact the node list in one pass so removing aliases stays linear and
  // does not disturb the relative order of the remaining nodes.
  google::protobuf::RepeatedPtrField<onnx::NodeProto> keptNodes;
  keptNodes.Reserve(graph.node_size() - static_cast<int>(removed.size()));
  for (int i = 0; i < graph.node_size(); ++i) {
    if (removed.count(static_cast<std::size_t>(i)) == 0)
      keptNodes.Add()->Swap(graph.mutable_node(i));
  }
  graph.mutable_node()->Swap(&keptNodes);
}

[[noreturn]] void
reject(const std::string& detail)
{
  throw std::invalid_argument("ONNX rank interval: " + detail);
}

const onnx::TypeProto_Tensor&
tensorType(const Value& value)
{
  if (!value.type().has_tensor_type() || value.type().tensor_type().elem_type() == 0)
    reject("missing tensor type for " + value.name());
  return value.type().tensor_type();
}

void
requireCompatible(const Value& source, const Value& consumer)
{
  const auto& from = tensorType(source);
  const auto& to = tensorType(consumer);
  if (from.elem_type() != to.elem_type())
    reject("dtype mismatch at " + consumer.name());
  if (!from.has_shape() || !to.has_shape()) return;
  if (from.shape().dim_size() != to.shape().dim_size())
    reject("rank mismatch at " + consumer.name());
  for (int i = 0; i < from.shape().dim_size(); ++i) {
    const auto& a = from.shape().dim(i);
    const auto& b = to.shape().dim(i);
    if (a.has_dim_value() && b.has_dim_value() && a.dim_value() != b.dim_value())
      reject("shape mismatch at " + consumer.name());
  }
}

const NativeStepSlotSpec&
inputSlot(const NativeExecutionStepSpec& step, const std::string& id)
{
  const auto slot = std::find_if(step.inputSlots.begin(), step.inputSlots.end(),
    [&](const auto& value) { return value.slotId == id; });
  if (slot == step.inputSlots.end()) reject("unknown input slot " + step.stepId + "/" + id);
  return *slot;
}

void
requireFlatFragment(const onnx::ModelProto& model)
{
  if (!model.has_graph() || model.ir_version() <= 0 || model.functions_size() != 0 ||
      model.training_info_size() != 0 || model.graph().sparse_initializer_size() != 0 ||
      model.graph().quantization_annotation_size() != 0)
    reject("unsupported fragment model");
  for (const auto& node : model.graph().node()) {
    if (node.domain() == "ndnsf.di")
      reject("source fragment uses the reserved exchange operator domain");
    for (const auto& attribute : node.attribute()) {
      if (attribute.has_g() || attribute.graphs_size() != 0)
        reject("nested source graphs are unsupported");
    }
  }
  for (const auto& init : model.graph().initializer()) {
    if (init.data_location() != onnx::TensorProto::EXTERNAL) continue;
    bool found = false;
    for (const auto& entry : init.external_data()) {
      if (entry.key() != "location") continue;
      const std::filesystem::path location(entry.value());
      if (found || location.empty() || location.is_absolute() || location.has_parent_path() ||
          location == "." || location == "..")
        reject("initializer does not refer to a single file in the rank directory");
      found = true;
    }
    if (!found) reject("external initializer has no location");
  }
}

} // namespace

OnnxRankRegion
compileOnnxRankRegion(
  const std::vector<NativeExecutionStepSpec>& orderedSteps,
  const std::map<std::string, NativeSubgraphEntryContract>& entries,
  const std::map<OnnxRankSlot, std::string>& inputPorts,
  const std::map<OnnxRankSlot, std::string>& outputPorts,
  const std::function<onnx::ModelProto(const NativeSubgraphEntryContract&)>& loadEntry)
{
  if (orderedSteps.empty() || outputPorts.empty() || !loadEntry)
    reject("missing template, output ports or fragment loader");

  OnnxRankRegion result;
  auto& graph = *result.model.mutable_graph();
  graph.set_name("ndnsf-rank-interval");
  const auto& unit = orderedSteps.front().unitId;
  std::set<std::string> steps;
  for (const auto& step : orderedSteps) {
    step.validate();
    if (step.unitId != unit || !steps.insert(step.stepId).second)
      reject("template mixes ranks or repeats a step");
  }
  std::set<std::string> names;
  std::map<std::string, Value> graphInputs;
  std::map<OnnxRankSlot, Value> produced;
  std::map<OnnxRankSlot, std::string> producerTensorNames;
  std::set<OnnxRankSlot> usedInputs;
  std::set<std::string> usedEntries;
  std::map<std::string, std::int64_t> opsets;
  std::map<std::string, const onnx::TensorProto*> initializers;
  const auto reserve = [&](const std::string& name) {
    if (name.empty() || !names.insert(name).second)
      reject("reused graph value name " + name);
  };
  const auto external = [&](const std::string& name, const Value& declaration) {
    const auto existing = graphInputs.find(name);
    if (existing != graphInputs.end()) {
      requireCompatible(existing->second, declaration);
      return existing->second;
    }
    auto info = declaration;
    info.set_name(name);
    reserve(name);
    *graph.add_input() = info;
    graphInputs.emplace(name, info);
    return info;
  };
  std::vector<OutputAlias> aliases;
  const auto bindOutput = [&](std::string name, const Value& source) {
    auto value = source;
    if (name != source.name()) {
      reserve(name);
      const auto nodeIndex = static_cast<std::size_t>(graph.node_size());
      auto& alias = *graph.add_node();
      alias.set_name("copy-" + name);
      alias.set_op_type("Identity");
      alias.add_input(source.name());
      alias.add_output(name);
      aliases.push_back(OutputAlias{nodeIndex, source.name(), name});
      value.set_name(name);
    }
    *graph.add_output() = std::move(value);
  };
  std::set<std::string> outputs;
  for (std::size_t i = 0; i < orderedSteps.size(); ++i) {
    const auto& step = orderedSteps[i];
    const auto prefix = "ndnsf-region-" + std::to_string(i) + "/";
    if (step.operation == "SUM") {
      const NativeStepSlotSpec* local = nullptr;
      std::size_t peers = 0;
      for (const auto& slot : step.inputSlots) {
        if (slot.source == "LOCAL_STEP" && local == nullptr) {
          local = &slot;
          continue;
        }
        if (slot.source != "REMOTE_STEP" || steps.count(slot.producerStepId) != 0)
          reject("SUM must have one local partial and remote peers");
        ++peers;
      }
      if (local == nullptr || peers == 0 || step.outputSlots.size() != 1)
        reject("invalid SUM geometry at " + step.stepId);
      const OnnxRankSlot localPort{local->producerStepId, local->producerSlotId};
      auto value = produced.at(localPort);
      const auto type = tensorType(value).elem_type();
      if (type != onnx::TensorProto::FLOAT && type != onnx::TensorProto::FLOAT16)
        reject("unsupported SUM tensor dtype");
      auto& node = *graph.add_node();
      node.set_name(prefix + "exchange");
      node.set_domain("ndnsf.di");
      node.set_op_type(type == onnx::TensorProto::FLOAT ? "TensorExchangeFloat" :
                                                         "TensorExchangeFloat16");
      node.add_input(value.name());
      value.set_name(prefix + "result");
      reserve(value.name());
      node.add_output(value.name());
      auto& attribute = *node.add_attribute();
      attribute.set_name("step_id");
      attribute.set_type(onnx::AttributeProto::STRING);
      attribute.set_s(step.stepId);
      auto& name = *node.add_attribute();
      name.set_name("tensor_name");
      name.set_type(onnx::AttributeProto::STRING);
      name.set_s(producerTensorNames.at(localPort));
      *graph.add_value_info() = value;
      produced.emplace(OnnxRankSlot{step.stepId, step.outputSlots.front().slotId}, value);
      result.exchangeSteps.push_back(step.stepId);
      continue;
    }
    if (step.operation != "CALL_SUBGRAPH" || !usedEntries.insert(step.artifactEntry).second)
      reject("unsupported or duplicate CALL");
    const auto& entry = entries.at(step.artifactEntry);
    entry.validate();
    if (entry.entryId != step.artifactEntry || entry.unitId != unit)
      reject("fragment does not match its CALL");
    auto model = loadEntry(entry);
    requireFlatFragment(model);
    if (result.model.ir_version() == 0) result.model.set_ir_version(model.ir_version());
    if (result.model.ir_version() != model.ir_version())
      reject("fragment IR versions differ");
    for (const auto& opset : model.opset_import()) {
      if (opset.domain() == "ndnsf.di" || opset.version() <= 0)
        reject("invalid fragment opset");
      const auto [found, inserted] = opsets.emplace(opset.domain(), opset.version());
      if (!inserted && found->second != opset.version())
        reject("fragment opset versions differ");
    }

    std::map<std::string, Value> inputs;
    std::map<std::string, std::string> mapped;
    for (const auto& input : model.graph().input()) {
      if (std::find(entry.inputNames.begin(), entry.inputNames.end(), input.name()) ==
          entry.inputNames.end())
        reject("unadmitted fragment input " + input.name());
      if (entry.stateSuccessorByInputGraphName.count(input.name()) != 0) {
        if (graphInputs.count(input.name()) != 0)
          reject("duplicate state predecessor port " + input.name());
        inputs.emplace(input.name(), external(input.name(), input));
      }
      else {
        const auto& slot = inputSlot(step, entry.inputSlotByGraphName.at(input.name()));
        const auto linked = produced.find({slot.producerStepId, slot.producerSlotId});
        if (slot.source == "LOCAL_STEP" && steps.count(slot.producerStepId) != 0) {
          if (linked == produced.end()) reject("missing sealed local producer");
          requireCompatible(linked->second, input);
          inputs.emplace(input.name(), linked->second);
        }
        else {
          const OnnxRankSlot key{step.stepId, slot.slotId};
          inputs.emplace(input.name(), external(inputPorts.at(key), input));
          usedInputs.insert(key);
        }
      }
      if (!mapped.emplace(input.name(), inputs.at(input.name()).name()).second)
        reject("duplicate fragment input");
    }
    if (inputs.size() != entry.inputNames.size())
      reject("fragment input set differs from its contract");

    for (auto& data : *model.mutable_graph()->mutable_initializer()) {
      const auto original = data.name();
      const auto saved = initializers.find(original);
      auto name = original;
      if (saved != initializers.end() &&
          data.SerializeAsString() == saved->second->SerializeAsString()) {
        name = saved->second->name();
      }
      else {
        if (names.count(name) != 0) name = prefix + original;
        reserve(name);
        data.set_name(name);
        auto* stored = graph.add_initializer();
        stored->Swap(&data);
        if (name == original) initializers.emplace(original, stored);
      }
      if (!mapped.emplace(original, name).second)
        reject("initializer conflicts with another fragment value");
    }

    for (auto& node : *model.mutable_graph()->mutable_node()) {
      node.set_name(prefix + std::to_string(graph.node_size()));
      for (auto& input : *node.mutable_input())
        if (!input.empty()) input = mapped.at(input);
      for (auto& output : *node.mutable_output()) {
        if (output.empty()) continue;
        const auto name = prefix + output;
        reserve(name);
        if (!mapped.emplace(output, name).second)
          reject("fragment defines a value twice");
        output = name;
      }
      graph.add_node()->Swap(&node);
    }

    std::set<std::string> fragmentOutputs;
    for (const auto& original : model.graph().output()) {
      if (!fragmentOutputs.insert(original.name()).second ||
          std::find(entry.outputNames.begin(), entry.outputNames.end(), original.name()) ==
            entry.outputNames.end())
        reject("unadmitted fragment output " + original.name());
      auto value = original;
      value.set_name(mapped.at(original.name()));
      if (const auto slot = entry.outputSlotByGraphName.find(original.name());
          slot != entry.outputSlotByGraphName.end()) {
        const OnnxRankSlot port{step.stepId, slot->second};
        produced.emplace(port, value);
        producerTensorNames.emplace(port, original.name());
      }
      for (const auto& [stateInput, stateOutput] : entry.stateSuccessorByInputGraphName) {
        if (stateOutput != original.name()) continue;
        if (inputs.count(stateInput) == 0 || !outputs.insert(stateOutput).second ||
            !result.stateSuccessors.emplace(stateInput, stateOutput).second)
          reject("duplicate or incomplete state binding");
        bindOutput(stateOutput, value);
      }
    }
    if (fragmentOutputs.size() != entry.outputNames.size())
      reject("fragment output set differs from its contract");
    for (const auto& [name, slot] : entry.passthroughSlotByInputGraphName)
      produced.emplace(OnnxRankSlot{step.stepId, slot}, inputs.at(name));
  }

  if (usedInputs.size() != inputPorts.size() || usedEntries.size() != entries.size() ||
      result.exchangeSteps.empty())
    reject("unused fragment or input port, or no reductions");
  for (const auto& [slot, name] : outputPorts) {
    if (!outputs.insert(name).second)
      reject("duplicate exported port " + name);
    bindOutput(name, produced.at(slot));
  }
  eliminateOutputAliases(graph, aliases);
  opsets.emplace("ndnsf.di", 1);
  for (const auto& [domain, version] : opsets) {
    auto* import = result.model.add_opset_import();
    import->set_domain(domain);
    import->set_version(version);
  }
  return result;
}

} // namespace ndnsf::di
