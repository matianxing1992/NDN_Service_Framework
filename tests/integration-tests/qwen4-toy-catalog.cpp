#include "tests/fixtures/spec182/native-model-fixture.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/native-onnx-entry-extraction.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalRolePreparer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-step-template-json.hpp"

#include <onnx/onnx_pb.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>

using namespace ndnsf::di;

int
main(int argc, char** argv)
{
  if (argc != 4) {
    std::cerr << "usage: qwen4-toy-catalog GRAPH.onnx LAYOUT.json CATALOG.json\n";
    return 2;
  }
  try {
    const auto initializerPath = std::filesystem::absolute(argv[1]).parent_path() /
                                 "model.onnx.data";
    std::ifstream graphFile(argv[1], std::ios::binary);
    NativeCanonicalSource source;
    source.modelBytes.assign(std::istreambuf_iterator<char>(graphFile), {});
    onnx::ModelProto proto;
    if (!proto.ParseFromArray(source.modelBytes.data(), source.modelBytes.size()))
      throw std::invalid_argument("cannot parse toy stack graph");
    std::ifstream layoutFile(argv[2]);
    const auto layout = NativeJson::parse(layoutFile);
    const auto layers = layout.at("layers").get<std::uint64_t>();
    const auto mode = layout.value("mode", std::string("ep2"));
    const bool ep = mode == "ep2";
    const bool pp = mode == "pp2";
    if (!ep && !pp && mode != "full") throw std::invalid_argument("invalid Qwen4 toy mode");
    const auto sha = nativePlanningDigest(source.modelBytes.data(), source.modelBytes.size());
    auto model = fixture::completeModel({"qwen4-stack-" + mode + "-toy", sha,
      nativePlanningDigest("toy-stack"),
      nativePlanningDigest("placeholder-toy-stack"), "onnx", "float32", "qwen4", "1"});
    model.adapter.tasks = {"text-generation"};
    const NativeAssemblyControl control{std::chrono::steady_clock::now() + std::chrono::seconds(90),
      [] {}, 48U << 20, 64U << 20};
    std::ifstream initializerFile(initializerPath, std::ios::binary);
    if (!initializerFile || std::filesystem::file_size(initializerPath) > control.maxSourceBytes)
      throw std::invalid_argument("toy initializer file is missing or exceeds its bound");
    const std::vector<std::uint8_t> initializer{std::istreambuf_iterator<char>(initializerFile), {}};
    const auto weightDigest = nativePlanningDigest(initializer.data(), initializer.size());
    source.initializerRangeSource = openNativeCanonicalInitializerFile(
      initializerPath.string(), initializer.size(), weightDigest, control);
    const auto inspection = inspectNativeOnnxSourceGraph(source, model, control);
    model.graphDigest = inspection.graph.graphDigest;
    const auto metadata = nativeParseJson(inspection.graphMetadataJson);
    const auto& producers = metadata.at("tensorProducers");
    const auto& groups = layout.at("groups");
    std::map<std::uint64_t, std::size_t> groupByNode;
    for (std::size_t index = 0; index < groups.size(); ++index) {
      for (const auto& node : groups[index].at("nodes")) {
        if (!groupByNode.emplace(node.get<std::uint64_t>(), index).second)
          throw std::invalid_argument("node belongs to two toy groups");
      }
    }
    if (groupByNode.size() != static_cast<std::size_t>(proto.graph().node_size()))
      throw std::invalid_argument("toy groups do not cover graph");
    NativeExecutionPlan plan;
    plan.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
    plan.tensorDegree = ep ? 2 : 1;
    if (ep) {
      plan.roles = {"/Layer/Tensor/Rank/0", "/Layer/Tensor/Rank/1"};
      plan.stageLayout = {{"/Layer", nativePlanningDigest("qwen4-toy-stack-stage"), plan.roles}};
    }
    else {
      for (std::size_t i = 0; i < (pp ? 2U : 1U); ++i) {
        auto role = "/Layer/Stage/" + std::to_string(i);
        plan.roles.push_back(role);
        plan.stageLayout.push_back({role, nativePlanningDigest(role), {role}});
      }
    }
    const auto& roles = plan.roles;
    NativeJson statesIn = NativeJson::object(), statesOut = NativeJson::object();
    const auto& statePairs = layout.at("state_pairs");
    for (std::size_t index = 0; index < groups.size(); ++index) {
      const auto& group = groups[index];
      const auto stepId = group.at("id").get<std::string>();
      const auto rank = group.at("rank").get<std::size_t>();
      const auto layer = group.at("layer").get<std::uint64_t>();
      const auto nodes = group.at("nodes").get<std::vector<std::uint64_t>>();
      const auto states = group.at("state").get<std::vector<std::string>>();
      std::vector<std::string> stateOutputs;
      for (const auto& state : states) {
        const auto successor = statePairs.at(rank).at(state).get<std::string>();
        statesIn[roles.at(rank)][state] = {state};
        statesOut[roles.at(rank)][state] = {successor};
        stateOutputs.push_back(successor);
      }
      const auto slot = [&] (const std::string& name) {
        const auto& tensor = metadata.at("tensors").at(name);
        std::vector<std::variant<std::int64_t, std::string>> shape;
        for (const auto& dim : tensor.at("shape")) {
          if (dim.is_string()) shape.emplace_back(dim.get<std::string>());
          else shape.emplace_back(dim.get<std::int64_t>());
        }
        const auto dtype = tensor.at("dtype").get<std::string>();
        return NativeStepSlotSpec{name, dtype, shape, nativePlanningDigest(nativeCanonicalJson(
          NativeJson{{"dtype", dtype}, {"shape", tensor.at("shape")}}))};
      };
      const auto& first = proto.graph().node(nodes.front());
      const bool sum = nodes.size() == 1 && first.op_type() == "Add" &&
        stepId.find(".sum") != std::string::npos;
      std::vector<std::string> read, write;
      if (sum) {
        read.assign(first.input().begin(), first.input().end());
        write.assign(first.output().begin(), first.output().end());
      }
      else {
        auto boundary = inspectNativeSourceBoundary(inspection.graph, metadata,
          std::set<std::uint64_t>(nodes.begin(), nodes.end()), stateOutputs, control.requireActive);
        for (const auto& state : states) boundary.inputs.erase(state);
        for (const auto& state : stateOutputs) boundary.outputs.erase(state);
        for (const auto& port : boundary.inputs) read.push_back(port.first);
        for (const auto& port : boundary.outputs) write.push_back(port.first);
      }
      NativeExecutionStepSpec step{stepId, roles.at(rank), sum ? "SUM" : "CALL_SUBGRAPH",
        sum ? "" : stepId + "-graph", {}, {}, states, {layer, group.value("end", layer + 1)},
        sum ? std::vector<std::uint64_t>{} : nodes};
      for (const auto& name : read) {
        auto binding = slot(name);
        const auto producer = producers.find(name);
        if (producer == producers.end()) {
          binding.source = "EPOCH_INPUT";
        }
        else {
          const auto owner = groupByNode.at(producer->get<std::uint64_t>());
          const auto& preceding = plan.steps.at(owner);
          binding.producerStepId = preceding.stepId;
          binding.producerSlotId = name;
          binding.source = preceding.unitId == step.unitId ? "LOCAL_STEP" : "REMOTE_STEP";
          if (binding.source == "REMOTE_STEP") {
            NativeDependencySpec edge;
            edge.dependencyId = edge.keyScope = "edge-" + std::to_string(plan.dependencies.size());
            edge.producers = {preceding.unitId};
            edge.consumers = {step.unitId};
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
        auto binding = slot(name);
        binding.source = "LOCAL_STEP";
        step.outputSlots.push_back(std::move(binding));
      }
      plan.steps.push_back(std::move(step));
    }
    const auto digest = [] (std::string_view value) { return nativePlanningDigest(std::string(value)); };
    const auto resources = nativeParseJson(NativeRoleResourceRequirement{
      {"onnxruntime"}, 64U << 20, 64U << 20, 0, 32U << 20, 128U << 20, 1.0}.canonicalJson());
    NativeJson resourcesByRole = NativeJson::object();
    for (const auto& role : roles) resourcesByRole[role] = resources;
    if (pp) {
      const std::set<std::string> expected{"layer19.hidden0", "ple_input_ids", "position_ids"};
      std::set<std::string> actual;
      for (const auto& edge : plan.dependencies) actual.insert(edge.producerSlotId);
      if (actual != expected || plan.dependencies.size() != expected.size())
        throw std::runtime_error("unexpected PP2 cut20 frontier");
    }
    const NativeJson catalog{
      {"schema", "ndnsf-di-native-request-catalog-v1"},
      {"model", nativeParseJson(model.canonicalJson())},
      {"source", {{"file", "stack-" + mode + ".onnx"},
        {"data_name", ep ? "/fixture/qwen4/stack" : "/fixture/qwen4/serial-stack"},
        {"initializer_file", "model.onnx.data"}, {"initializer_digest", weightDigest},
        {"initializer_bytes", initializer.size()},
        {"digest", sha}, {"model_manifest_digest", digest("toy-stack-manifest")},
        {"canonical_graph_digest", inspection.canonicalIdentity.graphDigest}}},
      {"recipe", {{"artifact_profile_digest", digest("toy-stack-profile")},
        {"assembler_descriptor_digest", digest("toy-stack-assembly")},
        {"backend_abi", "qwen4-onnxruntime-cpu-v1"}, {"precision", "float32"},
        {"quantization", "none"}, {"layout", "NCHW"}, {"padding", "none"},
        {"protection_epoch", "epoch-1"}, {"max_source_bytes", 48U << 20},
        {"max_assembled_bytes", 64U << 20}, {"max_nodes", 2048}}},
      {"publication", {{"artifact_root", "/fixture/qwen4/artifacts"},
                       {"material_bundle_policy", "prepared-role-v1"}}},
      {"input_format", "OPAQUE"}, {"max_payload_bytes", 32768},
      {"state_inputs", statesIn}, {"state_outputs", statesOut},
      {"splitter", {{"kind", "ONNX_SOURCE"}, {"service_name", "/fixture/qwen4"},
        {"resources_by_role", resourcesByRole},
        {"step_template_v2", nativeV2StepTemplateJson(plan)},
        {"dependencies", nativeDependenciesJson(plan.dependencies)}}}
    };
    const auto wire = nativeCanonicalJson(catalog);
    const auto loaded = NativeRequestCatalog::load(wire, source, control);
    const auto& prepared = loaded.planningCache->candidates.at(0);
    if (prepared.candidate.executionPlan.stateInitialValues.size() != (ep ? 2 : 1))
      throw std::runtime_error("unexpected number of PLE EOS seeds");
    const auto material = loaded.preparation->sourceRefFor(loaded.model.descriptor);
    if (!material || !material->materialManifest)
      throw std::runtime_error("toy stack did not seal canonical material");
    NativeSelectionProjectionV3 projection;
    projection.plan = prepared.candidate.executionPlan;
    projection.generationContract.enabled = true;
    for (const auto& rank : statePairs) {
      for (const auto& [input, output] : rank.items()) {
        const auto name = output.get<std::string>();
        projection.generationContract.stateInputNames.push_back(input);
        projection.generationContract.stateOutputNames.push_back(name);
        auto& mapping = projection.generationContract.stateSuccessorMap;
        if (!mapping.empty()) mapping += ',';
        mapping += input + '=' + name;
      }
    }
    for (const auto& role : prepared.roles) {
      NativeCanonicalSource selected;
      const auto wire = material->materialManifest->canonicalJson();
      selected.materialManifest = parseNativeCanonicalMaterialManifest({wire.begin(), wire.end()});
      const auto closure = selectNativeCanonicalMaterialPayloads(*selected.materialManifest,
        role.nodeIndices, {}, control.requireActive);
      for (const auto& payload : material->materialManifest->payloads) {
        if (closure.count(payload.payloadId)) selected.materialPayloads.push_back(payload);
      }
      const auto files = materializeNativeCanonicalModelFiles(selected, role.nodeIndices,
        role.expectedInputs, role.expectedOutputs, control, [] (const auto&) {});
      if (files.initializerBytes == 0)
        throw std::runtime_error("toy stack role did not preserve shared initializer ranges");
      projection.assembly = role;
      projection.dataflow.terminalResponseOwner = role.selectedRole == (ep ? roles.front()
                                                                          : roles.back());
      auto entryBytes = files.modelBytes.size() + files.initializerBytes;
      extractNativeOnnxEntryGraphs(projection, files.modelBytes, files.initializerBytes, control,
        [&] (const auto&, const auto& entry) { entryBytes += entry.size(); });
      std::cout << role.selectedRole << " graph and entry closure " << entryBytes << " B\n";
    }
    std::ofstream out(argv[3]);
    out << catalog.dump(2) << '\n';
    if (!out) throw std::runtime_error("cannot save toy catalog");
    std::cout << layers << " layers, " << prepared.roles.size() << " roles, " << plan.steps.size()
              << " steps, " << plan.dependencies.size() << " cross-role edges\n";
  }
  catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
