#include "tests/fixtures/spec182/native-model-fixture.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-onnx-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/native-onnx-entry-extraction.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalRolePreparer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-step-template-json.hpp"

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
    auto physical = qwen4::buildQwen4OnnxLayout(inspection, source.modelBytes, layout,
                                               control.requireActive);
    auto& plan = physical.plan;
    if (ep) plan.stageLayout.front().sourceRegionDigest = nativePlanningDigest("qwen4-toy-stack-stage");
    const auto& roles = plan.roles;
    const auto& statePairs = layout.at("state_pairs");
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
      {"state_inputs", physical.state.inputs}, {"state_outputs", physical.state.outputs},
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
