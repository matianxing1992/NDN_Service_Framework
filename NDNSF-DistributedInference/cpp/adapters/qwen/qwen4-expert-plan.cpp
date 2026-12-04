#include "qwen4-expert-plan.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-step-template-json.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"

#include <onnx/onnx_pb.h>

#include <algorithm>
#include <array>
#include <limits>
#include <set>

namespace ndnsf::di::qwen4 {
namespace {

constexpr std::string_view QWEN4_DOMAIN = "ndnsf.qwen4";
constexpr std::int64_t EXPERTS_PER_RANK = 128;
constexpr auto MAX_INT64 = std::numeric_limits<std::int64_t>::max();

void
require(bool condition, const std::string& reason)
{
  if (!condition) throw std::invalid_argument("QWEN4_EP_PLAN: " + reason);
}

const onnx::TensorProto&
findWeight(const onnx::GraphProto& graph, const std::string& name)
{
  const auto found = std::find_if(graph.initializer().begin(), graph.initializer().end(),
                                  [&] (const auto& value) { return value.name() == name; });
  require(found != graph.initializer().end(), "missing initializer " + name);
  return *found;
}

template<std::size_t Size>
std::array<std::int64_t, Size>
readIntConfiguration(const onnx::TensorProto& config)
{
  std::array<std::int64_t, Size> fields{};
  require(config.data_type() == onnx::TensorProto::INT64 && config.dims_size() == 1 &&
          config.dims(0) == static_cast<std::int64_t>(fields.size()) &&
          config.external_data_size() == 0,
          "invalid Qwen4 configuration shape");
  if (config.raw_data().empty()) {
    require(config.int64_data_size() == static_cast<int>(fields.size()),
            "invalid Qwen4 configuration length");
    std::copy(config.int64_data().begin(), config.int64_data().end(), fields.begin());
  }
  else {
    require(config.int64_data_size() == 0 && config.raw_data().size() == sizeof(fields),
            "invalid raw Qwen4 configuration length");
    for (std::size_t index = 0; index < fields.size(); ++index) {
      std::uint64_t value = 0;
      for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
        value |= std::uint64_t{static_cast<std::uint8_t>(
          config.raw_data()[index * sizeof(value) + byte])} << (8 * byte);
      }
      require(value <= static_cast<std::uint64_t>(MAX_INT64), "invalid Qwen4 configuration value");
      fields[index] = static_cast<std::int64_t>(value);
    }
  }
  return fields;
}

std::size_t
validateExpert(const onnx::GraphProto& graph, const onnx::NodeProto& node,
               std::optional<std::size_t> expectedRank)
{
  require(node.input_size() == 5 && node.output_size() == 1, "invalid local expert operator");
  const auto fields = readIntConfiguration<10>(findWeight(graph, node.input(4)));
  require(fields[6] == 0 || fields[6] == EXPERTS_PER_RANK, "invalid expert start");
  const auto rank = static_cast<std::size_t>(fields[6] / EXPERTS_PER_RANK);
  require(!expectedRank || rank == *expectedRank,
          "expert range does not match the assigned rank");
  const auto begin = static_cast<std::int64_t>(rank) * EXPERTS_PER_RANK;
  require(fields[0] == 10 && fields[1] >= 0 && fields[2] > 0 && fields[3] > 0 &&
          fields[3] <= MAX_INT64 / 2 && fields[4] == EXPERTS_PER_RANK && fields[5] == 8 &&
          fields[6] == begin && fields[7] == begin && fields[8] == begin + EXPERTS_PER_RANK &&
          fields[9] == 2 * EXPERTS_PER_RANK, "expert range does not match the assigned rank");
  const auto& gate = findWeight(graph, node.input(2));
  const auto& down = findWeight(graph, node.input(3));
  require(gate.data_type() == onnx::TensorProto::BFLOAT16 && gate.dims_size() == 3 &&
          gate.dims(0) == EXPERTS_PER_RANK && gate.dims(1) == 2 * fields[3] &&
          gate.dims(2) == fields[2] &&
          down.data_type() == onnx::TensorProto::BFLOAT16 && down.dims_size() == 3 &&
          down.dims(0) == EXPERTS_PER_RANK && down.dims(1) == fields[2] &&
          down.dims(2) == fields[3],
          "expert weights must contain only the assigned rank's rows");
  return rank;
}

} // namespace

NativeSplitCandidate
bindQwen4ExpertPlan(const NativeInspectedModel& model, const NativeOnnxGraphInspection& inspection,
                    const NativeCanonicalSource& source, NativeExecutionPlan plan,
                    const NativeStateTensorMapping& states,
                    std::map<std::string, NativeRoleResourceRequirement> resources,
                    const NativeRequestControl& control)
{
  control.requireActive();
  plan.validateSteps();
  const bool expertParallel = plan.tensorDegree == 2;
  require(!plan.serviceName.empty() &&
          ((expertParallel && plan.stageLayout.size() == 1 && plan.roles.size() == 2) ||
           (plan.tensorDegree == 1 && !plan.roles.empty() && plan.roles.size() <= 2 &&
            plan.roles.size() == plan.stageLayout.size())),
          "expected full, two pipeline stages, or a single stage with two expert ranks");
  require(inspection.canonicalIdentity.graphDigest == model.canonicalGraphDigest &&
          inspection.canonicalIdentity.initializerDigest == model.canonicalInitializerDigest,
          "source identity differs");
  onnx::ModelProto onnxModel;
  require(source.modelBytes.size() <= static_cast<std::size_t>(std::numeric_limits<int>::max()) &&
          onnxModel.ParseFromArray(source.modelBytes.data(),
                                   static_cast<int>(source.modelBytes.size())),
          "source graph cannot be read");
  const auto& graph = onnxModel.graph();
  const auto metadata = nativeParseJson(inspection.graphMetadataJson);
  const auto& producers = metadata.at("tensorProducers");
  const auto& consumers = metadata.at("tensorConsumers");
  const auto graphInputs = metadata.at("inputs").get<std::set<std::string>>();
  auto resultPorts = metadata.at("outputs").get<std::set<std::string>>();
  const auto& rank0 = plan.roles.front();
  const auto& egress = expertParallel ? rank0 : plan.roles.back();
  std::map<std::string, std::map<std::string, std::string>> successors;
  for (const auto& role : plan.roles) {
    require(states.inputs.count(role) == 1 && states.outputs.count(role) == 1,
            "missing rank state mapping");
    auto& pairs = successors[role];
    for (const auto& [key, inputs] : states.inputs.at(role)) {
      const auto found = states.outputs.at(role).find(key);
      require(inputs.size() == 1 && found != states.outputs.at(role).end() &&
              found->second.size() == 1 && graphInputs.count(inputs.front()) == 1 &&
              resultPorts.erase(found->second.front()) == 1 &&
              pairs.emplace(inputs.front(), found->second.front()).second,
              "invalid rank state successor");
    }
    require(!pairs.empty() && pairs.size() == states.outputs.at(role).size(),
            "incomplete rank state successor cover");
  }
  require(states.inputs.size() == plan.roles.size() &&
          states.outputs.size() == plan.roles.size() && !resultPorts.empty(),
          "foreign state role or missing result");

  NativeSplitCandidate candidate;
  candidate.model = model.descriptor;
  candidate.graphDigest = model.graph.graphDigest;
  candidate.source = "GENERATED";
  candidate.inputIngressRole = rank0;
  candidate.resultEgressRole = egress;
  candidate.customOpDomains = {std::string(QWEN4_DOMAIN)};
  candidate.requirementsByRole = std::move(resources);
  std::map<std::string, std::size_t> position;
  for (std::size_t index = 0; index < plan.steps.size(); ++index)
    position.emplace(plan.steps[index].stepId, index);
  std::set<std::string> crossing;
  for (const auto& edge : plan.dependencies) {
    require(edge.useNdnsfDataV1 && edge.producers.size() == 1 && edge.consumers.size() == 1 &&
            !edge.producerStepId.empty() && edge.redistributions.empty() &&
            edge.producerSlotId == edge.consumerSlotId &&
            edge.tensors == std::vector<std::string>{edge.producerSlotId},
            "dependency does not carry its canonical Named Data port");
    const auto& producer = plan.steps.at(position.at(edge.producerStepId));
    const auto& consumer = plan.steps.at(position.at(edge.consumerStepId));
    const auto findPort = [] (const auto& slots, const auto& name) {
      return std::find_if(slots.begin(), slots.end(), [&] (const auto& slot) {
        return slot.slotId == name;
      });
    };
    const auto output = findPort(producer.outputSlots, edge.producerSlotId);
    const auto input = findPort(consumer.inputSlots, edge.consumerSlotId);
    require(edge.producers.front() == producer.unitId && edge.consumers.front() == consumer.unitId &&
            output != producer.outputSlots.end() && input != consumer.inputSlots.end() &&
            output->dtype == input->dtype && output->shape == input->shape &&
            output->layoutDigest == input->layoutDigest,
            "dependency endpoints differ from the canonical step owners or ports");
    crossing.insert(edge.producerSlotId);
  }
  candidate.crossPartitionTensors.assign(crossing.begin(), crossing.end());
  std::vector<std::string> nodeIds(static_cast<std::size_t>(graph.node_size()));
  for (const auto& [id, ordinal] : inspection.canonicalNodeIndices) {
    require(ordinal < nodeIds.size() && nodeIds[ordinal].empty(), "ambiguous canonical ordinal");
    nodeIds[ordinal] = id;
  }
  using Scope = std::pair<std::size_t, std::uint64_t>;
  std::map<Scope, std::pair<std::string, std::string>> partials;
  struct LocalPartial {
    const onnx::NodeProto* node;
    std::size_t rank;
    std::uint64_t ordinal;
  };
  std::map<std::string, LocalPartial> localPartials;
  std::set<std::string> locallyReduced;
  std::vector<const NativeExecutionStepSpec*> sums;
  std::set<std::string> exportedResults;
  for (const auto& step : plan.steps) {
    control.requireActive();
    const auto rank = step.unitId == rank0 ? std::size_t{0} : std::size_t{1};
    for (const auto& slot : step.inputSlots) {
      if (slot.source == "EPOCH_INPUT") {
        require(rank == 0 && graphInputs.count(slot.slotId) == 1, "unexpected epoch input");
      }
      else {
        require(!slot.producerStepId.empty() && slot.producerSlotId == slot.slotId &&
                position.at(slot.producerStepId) < position.at(step.stepId),
                "step depends on a different or unavailable source port");
      }
    }
    const auto claim = [&] (std::uint64_t ordinal, bool call) {
      const auto& id = nodeIds.at(ordinal);
      require(!id.empty() && candidate.nodeRoles.emplace(id, step.unitId).second,
              "node has repeated or missing ownership");
      if (call) candidate.roleNodeIdsByRole[step.unitId].push_back(id);
    };
    if (step.operation == "SUM") {
      require(expertParallel && step.inputSlots.size() == 2 && step.outputSlots.size() == 1 &&
              step.localStateSlots.empty(), "invalid SUM frontier");
      const auto ordinal = producers.at(step.outputSlots.front().slotId).get<std::uint64_t>();
      const auto& node = graph.node(static_cast<int>(ordinal));
      require(node.domain().empty() && node.op_type() == "Add" && node.attribute_size() == 0 &&
              node.input_size() == 2 && node.input(0) == step.inputSlots[0].slotId &&
              node.input(1) == step.inputSlots[1].slotId, "SUM differs from its canonical Add");
      claim(ordinal, false);
      sums.push_back(&step);
      continue;
    }
    std::vector<std::string> stateOutputs;
    std::set<std::uint64_t> nodes(step.onnxNodeIndices.begin(), step.onnxNodeIndices.end());
    const auto isOwned = [&] (const auto& index) {
      return nodes.count(index.template get<std::uint64_t>()) != 0;
    };
    for (const auto& state : step.localStateSlots) {
      auto& pairs = successors.at(step.unitId);
      const auto found = pairs.find(state);
      require(found != pairs.end(), "state port has a foreign or duplicate CALL owner");
      const auto& readers = consumers.at(state);
      require(std::all_of(readers.begin(), readers.end(), isOwned),
              "state input crosses CALL owners");
      const auto outputProducer = producers.find(found->second);
      require(outputProducer != producers.end() && isOwned(*outputProducer),
              "state output is not produced by its source role");
      const auto outputReaders = consumers.find(found->second);
      require(outputReaders == consumers.end() ||
              std::all_of(outputReaders->begin(), outputReaders->end(), isOwned),
              "state output escapes the local lifecycle");
      stateOutputs.push_back(found->second);
      pairs.erase(found);
    }
    auto frontier = inspectNativeSourceBoundary(inspection.graph, metadata, nodes, stateOutputs,
                                                 [&] { control.requireActive(); });
    for (const auto& state : step.localStateSlots)
      require(frontier.inputs.erase(state) == 1, "missing local state input");
    for (const auto& state : stateOutputs)
      require(frontier.outputs.erase(state) == 1, "missing local state output");
    const auto verify = [&] (const auto& slots, const auto& ports) {
      require(slots.size() == ports.size(), "incomplete canonical CALL frontier");
      for (const auto& slot : slots) {
        const auto& port = ports.at(slot.slotId);
        require(slot.dtype == port.dtype && slot.shape == port.shape, "CALL type or shape differs");
      }
    };
    verify(step.inputSlots, frontier.inputs);
    verify(step.outputSlots, frontier.outputs);
    for (const auto node : nodes) {
      claim(node, true);
      const auto& op = graph.node(static_cast<int>(node));
      if (!expertParallel && op.domain().empty() && op.op_type() == "Add" &&
          op.input_size() == 2) {
        const auto left = localPartials.find(op.input(0));
        const auto right = localPartials.find(op.input(1));
        if (left != localPartials.end() || right != localPartials.end()) {
          require(left != localPartials.end() && right != localPartials.end() &&
                  left->second.rank == 0 && right->second.rank == 1 &&
                  nodes.count(left->second.ordinal) == 1 && nodes.count(right->second.ordinal) == 1 &&
                  left->second.node->input(0) == right->second.node->input(0) &&
                  left->second.node->input(1) == right->second.node->input(1) &&
                  consumers.at(op.input(0)) == NativeJson::array({node}) &&
                  consumers.at(op.input(1)) == NativeJson::array({node}) &&
                  locallyReduced.insert(op.input(0)).second &&
                  locallyReduced.insert(op.input(1)).second,
                  "local reduction must pair the two expert ranges from one CALL and router");
        }
      }
      if (op.domain() != QWEN4_DOMAIN) continue;
      if (op.op_type() == "PleNgramContext") {
        require(op.input_size() == 3 &&
                std::find(step.localStateSlots.begin(), step.localStateSlots.end(), op.input(1)) !=
                  step.localStateSlots.end(),
                "PLE token context must be owned by its CALL");
        const auto fields = readIntConfiguration<8>(findWeight(graph, op.input(2)));
        const auto eos = fields[1];
        require(eos >= 0 && eos < fields[0] && fields[3] == 3 && fields[4] == 8,
                "invalid layer PLE context configuration");
        const NativeStateInitialValue initialValue{NativeStateInitialValue::Kind::Value, eos};
        const auto inserted = plan.stateInitialValues.emplace(op.input(1), initialValue);
        require(inserted.first->second == initialValue, "conflicting PLE state initial values");
      }
      else if (op.op_type() == "MoeExpertPartialBf16Local") {
        const auto expertRank = validateExpert(graph, op, expertParallel ? std::optional{rank}
                                                                       : std::nullopt);
        if (expertParallel) {
          require(step.sourceLayers.second == step.sourceLayers.first + 1 &&
                  frontier.outputs.count(op.output(0)) == 1 &&
                  partials.emplace(Scope{rank, step.sourceLayers.first},
                                   std::make_pair(step.stepId, op.output(0))).second,
                  "local expert output does not identify one layer and rank");
        }
        else {
          require(frontier.outputs.count(op.output(0)) == 0 &&
                  localPartials.emplace(op.output(0), LocalPartial{&op, expertRank, node}).second,
                  "local expert partial escapes its CALL");
        }
      }
    }
    for (const auto& output : step.outputSlots) {
      if (resultPorts.count(output.slotId) != 0)
        require(step.unitId == egress && exportedResults.insert(output.slotId).second,
                "result belongs to the wrong role or has multiple producers");
    }
  }
  const bool expertCover = expertParallel ? !partials.empty() && partials.size() == sums.size()
    : !localPartials.empty() && locallyReduced.size() == localPartials.size();
  require(expertCover &&
          candidate.nodeRoles.size() == nodeIds.size() && exportedResults == resultPorts,
          "incomplete expert, node or result cover");
  std::set<Scope> reductions;
  for (const auto* sum : sums) {
    const auto layer = sum->sourceLayers.first;
    require(sum->sourceLayers.second == layer + 1 &&
            reductions.emplace(sum->unitId == rank0 ? 0 : 1, layer).second,
            "invalid or repeated layer reduction");
    for (std::size_t rank = 0; rank < 2; ++rank) {
      const auto& slot = sum->inputSlots[rank];
      const auto partial = partials.find({rank, layer});
      require(partial != partials.end() &&
              partial->second == std::make_pair(slot.producerStepId, slot.slotId) &&
              slot.dtype == "float32", "SUM input must bind that layer's routed expert partial");
      if (slot.source == "REMOTE_STEP") {
        const auto edge = std::find_if(plan.dependencies.begin(), plan.dependencies.end(),
          [&] (const auto& item) {
            return item.consumerStepId == sum->stepId && item.consumerSlotId == slot.slotId;
          });
        require(edge != plan.dependencies.end() && edge->useNdnsfDataV1 &&
                edge->operationKind == "TENSOR_PARTIAL",
                "remote SUM input is not a Named Data partial");
      }
    }
  }
  for (const auto& entry : partials) {
    const auto& scope = entry.first;
    require(reductions.count(scope) == 1 && reductions.count({1 - scope.first, scope.second}) == 1,
            "missing reciprocal reduction");
  }
  const auto stepsDigest = nativePlanningDigest(nativeCanonicalJson(nativeV2StepTemplateJson(plan)));
  for (std::size_t rank = 0; rank < plan.roles.size(); ++rank) {
    const auto& role = plan.roles[rank];
    require(successors.at(role).empty(), "state pair has no CALL owner");
    const auto digest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
      {"source", model.canonicalSourceDigest}, {"role", role}, {"steps", stepsDigest},
      {"nodes", candidate.roleNodeIdsByRole.at(role)}}));
    candidate.fragmentsByRole[role] = digest;
    candidate.artifactsByRole[role] = {digest};
    if (expertParallel) candidate.tensorIdentityByRole[role] = {2, rank, {}};
  }
  plan.modelName = model.descriptor.modelName;
  plan.modelFormat = model.descriptor.modelFormat;
  plan.modelFamily = "qwen";
  plan.plannerKind = expertParallel ? "native-qwen4-expert" : "native-qwen4-pipeline";
  plan.executionPolicy = "DATA_DRIVEN_V2";
  candidate.splitter = {plan.plannerKind, "1", nativePlanningDigest(model.canonicalSourceDigest)};
  candidate.executionPlan = std::move(plan);
  candidate.candidateDigest = candidate.computedDigest();
  candidate.validate(inspection.graph);
  return candidate;
}

void
validateQwen4ExpertGenerationState(const NativeSplitCandidate& candidate,
                                  const NativeGenerationExecutionContractV1& generation)
{
  std::map<std::string, std::string> certified;
  std::set<std::string> outputs;
  for (const auto& [role, inputs] : candidate.roleStateInputsByRole) {
    const auto& successors = candidate.roleStateOutputsByRole.at(role);
    require(inputs.size() == successors.size(), "incomplete sealed state pairs");
    // Catalog binding traverses both sides in the order of the same semantic keys.
    for (std::size_t index = 0; index < inputs.size(); ++index) {
      const auto& output = successors[index].name;
      require(certified.emplace(inputs[index].name, output).second && outputs.insert(output).second,
              "duplicate sealed state port");
    }
  }
  const auto pairs = parseNativeStateSuccessorMap(generation.stateSuccessorMap);
  const std::map<std::string, std::string> declared(pairs.begin(), pairs.end());
  const std::set<std::string> inputs(generation.stateInputNames.begin(),
                                     generation.stateInputNames.end());
  require(!certified.empty() && certified == declared &&
          generation.stateInputNames.size() == certified.size() &&
          inputs.size() == certified.size() &&
          generation.stateOutputNames.size() == certified.size() &&
          std::all_of(inputs.begin(), inputs.end(),
            [&] (const auto& input) { return certified.count(input) == 1; }) &&
          std::set<std::string>(generation.stateOutputNames.begin(),
                                generation.stateOutputNames.end()) == outputs,
          "generation state pairs differ from the catalog");
}

} // namespace ndnsf::di::qwen4
