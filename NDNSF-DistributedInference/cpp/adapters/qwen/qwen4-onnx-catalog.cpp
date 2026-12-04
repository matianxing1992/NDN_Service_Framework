#include "qwen4-onnx-catalog.hpp"

#include <onnx/onnx_pb.h>

#include <limits>
#include <set>
#include <stdexcept>

namespace ndnsf::di::qwen4 {
namespace {

NativeStepSlotSpec
makeSlot(const NativeJson& metadata, const std::string& name)
{
  const auto& tensor = metadata.at("tensors").at(name);
  std::vector<std::variant<std::int64_t, std::string>> shape;
  for (const auto& dim : tensor.at("shape")) {
    if (dim.is_string())
      shape.emplace_back(dim.get<std::string>());
    else
      shape.emplace_back(dim.get<std::int64_t>());
  }
  const auto dtype = tensor.at("dtype").get<std::string>();
  return {name, dtype, std::move(shape), nativePlanningDigest(nativeCanonicalJson(
    NativeJson{{"dtype", dtype}, {"shape", tensor.at("shape")}})), {}, {}, {}};
}

} // namespace

Qwen4OnnxLayout
buildQwen4OnnxLayout(const NativeOnnxGraphInspection& inspection,
                     const std::vector<std::uint8_t>& graphBytes, const NativeJson& layout,
                     const std::function<void()>& requireActive)
{
  requireActive();
  onnx::ModelProto proto;
  if (graphBytes.empty() || graphBytes.size() > std::numeric_limits<int>::max() ||
      !proto.ParseFromArray(graphBytes.data(), static_cast<int>(graphBytes.size())))
    throw std::invalid_argument("QWEN4_LAYOUT_GRAPH");
  const auto mode = layout.value("mode", std::string("ep2"));
  const bool ep = mode == "ep2";
  const bool pp = mode == "pp2";
  if (!ep && !pp && mode != "full")
    throw std::invalid_argument("QWEN4_LAYOUT_MODE");
  const auto layerCount = layout.at("layers").get<std::uint64_t>();
  const auto metadata = nativeParseJson(inspection.graphMetadataJson);
  const auto& producers = metadata.at("tensorProducers");
  const auto& groups = layout.at("groups");
  std::map<std::uint64_t, std::size_t> groupByNode;
  for (std::size_t index = 0; index < groups.size(); ++index) {
    for (const auto& node : groups.at(index).at("nodes")) {
      const auto ordinal = node.get<std::uint64_t>();
      if (ordinal >= static_cast<std::uint64_t>(proto.graph().node_size()) ||
          !groupByNode.emplace(ordinal, index).second)
        throw std::invalid_argument("QWEN4_LAYOUT_NODE_OWNERSHIP");
    }
  }
  if (groupByNode.size() != static_cast<std::size_t>(proto.graph().node_size()))
    throw std::invalid_argument("QWEN4_LAYOUT_NODE_COVER");

  Qwen4OnnxLayout result;
  auto& plan = result.plan;
  plan.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  plan.tensorDegree = ep ? 2 : 1;
  if (ep) {
    plan.roles = {"/Layer/Tensor/Rank/0", "/Layer/Tensor/Rank/1"};
    plan.stageLayout = {{"/Layer", nativePlanningDigest("/Layer"), plan.roles}};
  }
  else {
    for (std::size_t i = 0; i < (pp ? 2U : 1U); ++i) {
      const auto role = "/Layer/Stage/" + std::to_string(i);
      plan.roles.push_back(role);
      plan.stageLayout.push_back({role, nativePlanningDigest(role), {role}});
    }
  }
  const auto& statePairs = layout.at("state_pairs");
  if (!statePairs.is_array() || statePairs.size() != plan.roles.size())
    throw std::invalid_argument("QWEN4_LAYOUT_STATE_ROLES");
  for (std::size_t index = 0; index < groups.size(); ++index) {
    requireActive();
    const auto& group = groups.at(index);
    const auto stepId = group.at("id").get<std::string>();
    const auto rank = group.at("rank").get<std::size_t>();
    const auto& role = plan.roles.at(rank);
    const auto layer = group.at("layer").get<std::uint64_t>();
    const auto end = group.value("end", layer + 1);
    const auto nodes = group.at("nodes").get<std::vector<std::uint64_t>>();
    const auto states = group.at("state").get<std::vector<std::string>>();
    if (nodes.empty() || layer >= end || end > layerCount)
      throw std::invalid_argument("QWEN4_LAYOUT_REGION");
    std::vector<std::string> stateOutputs;
    for (const auto& state : states) {
      const auto successor = statePairs.at(rank).at(state).get<std::string>();
      if (!result.state.inputs[role].emplace(state, std::vector<std::string>{state}).second)
        throw std::invalid_argument("QWEN4_LAYOUT_DUPLICATE_STATE");
      result.state.outputs[role][state] = {successor};
      stateOutputs.push_back(successor);
    }
    const auto& first = proto.graph().node(static_cast<int>(nodes.front()));
    const bool sum = nodes.size() == 1 && first.op_type() == "Add" &&
      stepId.find(".sum") != std::string::npos;
    std::vector<std::string> read;
    std::vector<std::string> write;
    if (sum) {
      read.assign(first.input().begin(), first.input().end());
      write.assign(first.output().begin(), first.output().end());
    }
    else {
      auto boundary = inspectNativeSourceBoundary(inspection.graph, metadata,
        std::set<std::uint64_t>(nodes.begin(), nodes.end()), stateOutputs, requireActive);
      for (const auto& state : states) boundary.inputs.erase(state);
      for (const auto& state : stateOutputs) boundary.outputs.erase(state);
      for (const auto& port : boundary.inputs) read.push_back(port.first);
      for (const auto& port : boundary.outputs) write.push_back(port.first);
    }
    NativeExecutionStepSpec step{stepId, role, sum ? "SUM" : "CALL_SUBGRAPH",
      sum ? "" : stepId + "-graph", {}, {}, states, {layer, end},
      sum ? std::vector<std::uint64_t>{} : nodes};
    for (const auto& name : read) {
      auto binding = makeSlot(metadata, name);
      const auto producer = producers.find(name);
      if (producer == producers.end()) {
        binding.source = "EPOCH_INPUT";
      }
      else {
        const auto owner = groupByNode.at(producer->get<std::uint64_t>());
        if (owner >= index)
          throw std::invalid_argument("QWEN4_LAYOUT_DEPENDENCY_ORDER");
        const auto& preceding = plan.steps.at(owner);
        binding.producerStepId = preceding.stepId;
        binding.producerSlotId = name;
        binding.source = preceding.unitId == role ? "LOCAL_STEP" : "REMOTE_STEP";
        if (binding.source == "REMOTE_STEP") {
          NativeDependencySpec edge;
          edge.dependencyId = edge.keyScope = "edge-" + std::to_string(plan.dependencies.size());
          edge.producers = {preceding.unitId};
          edge.consumers = {role};
          edge.topicPrefix = "/NDNSF/DI/Qwen4";
          edge.objectNameTemplate = "{producerProvider}/NDNSF/DI/Qwen4/"
                                    "{sessionId}/{producerRole}/{keyScope}/{sequence}";
          edge.useNdnsfDataV1 = true;
          edge.operationKind = sum ? "TENSOR_PARTIAL" : "ACTIVATION";
          edge.producerStepId = preceding.stepId;
          edge.consumerStepId = stepId;
          edge.producerSlotId = edge.consumerSlotId = name;
          edge.tensors = {name};
          plan.dependencies.push_back(std::move(edge));
        }
      }
      step.inputSlots.push_back(std::move(binding));
    }
    for (const auto& name : write) {
      auto binding = makeSlot(metadata, name);
      binding.source = "LOCAL_STEP";
      step.outputSlots.push_back(std::move(binding));
    }
    plan.steps.push_back(std::move(step));
  }
  for (std::size_t rank = 0; rank < plan.roles.size(); ++rank) {
    if (result.state.inputs[plan.roles[rank]].size() != statePairs.at(rank).size())
      throw std::invalid_argument("QWEN4_LAYOUT_STATE_COVER");
  }
  return result;
}

} // namespace ndnsf::di::qwen4
