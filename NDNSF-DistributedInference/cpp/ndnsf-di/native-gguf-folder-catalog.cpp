#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder-catalog.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalOnnxAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"

#include <optional>
#include <stdexcept>

namespace ndnsf::di {

deepseek::GgufPipelineCatalogLayout
buildNativeGgufFolderCatalog(const NativeJson& root, NativeModelDescriptor descriptor,
  std::map<std::string, NativeRoleResourceRequirement> resources,
  const NativeAssemblyControl& control, const NativeGgufFolder* storedGguf)
{
  control.requireActive();
  const auto& source = root.at("source");
  const auto& split = root.at("splitter");
  const auto& recipe = root.at("recipe");
  const auto roleNames = split.at("roles").get<std::vector<std::string>>();
  const bool pipeline = roleNames.size() == 2;
  if (roleNames.empty() || roleNames.size() > 2 ||
      pipeline != split.contains("cuts") || recipe.contains("backend_abi_by_role"))
    throw std::invalid_argument("DI_GGUF_FOLDER_ROLE_COVER");
  const auto backendAbi = recipe.at("backend_abi").get<std::string>();
  const bool chat = backendAbi == GGUF_CHAT_ABI;
  const bool strataRange = backendAbi == GGUF_STRATA_RANGE_ABI;
  const bool strata = strataRange || backendAbi == GGUF_STRATA_WHOLE_ABI;
  if (pipeline ? !isGgufFolderRangeAbi(backendAbi) :
                 (!chat && backendAbi != GGUF_STRATA_WHOLE_ABI && backendAbi != GGUF_FOLDER_WHOLE_ABI))
    throw std::invalid_argument("DI_GGUF_FOLDER_ABI");
  for (const auto& name : roleNames) {
    const auto& budget = resources.at(name);
    if (budget.backends.size() != 1 ||
        (chat ? budget.backends.front() != GGUF_CHAT_CPU_BACKEND :
                !isGgufFolderBackend(budget.backends.front())) ||
        (budget.backends.front() == GGUF_STRATA_CUDA_BACKEND) != strata ||
        !budget.estimatedPeakGpuMemoryBytes())
      throw std::invalid_argument("DI_GGUF_FOLDER_ROLE_RESOURCES");
  }

  deepseek::GgufPipelineCatalogLayout result;
  auto& model = result.model;
  model.descriptor = std::move(descriptor);
  model.canonicalSourceName = source.at("data_name").get<std::string>();
  model.canonicalSourceDigest = source.at("digest").get<std::string>();
  model.modelManifestDigest = source.at("model_manifest_digest").get<std::string>();
  model.canonicalGraphDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-gguf-folder-graph-v1"}, {"manifest", model.canonicalSourceDigest}}));
  if (model.descriptor.adapterId != (chat ? GGUF_CHAT_ADAPTER : GGUF_FOLDER_ADAPTER) ||
      model.descriptor.modelFormat != "gguf" ||
      model.descriptor.contentDigest != model.canonicalSourceDigest ||
      model.descriptor.graphDigest != model.canonicalGraphDigest ||
      source.at("canonical_graph_digest") != model.canonicalGraphDigest ||
      model.modelManifestDigest != model.canonicalSourceDigest)
    throw std::invalid_argument("DI_GGUF_FOLDER_CATALOG_IDENTITY");
  if (storedGguf && (!chat || pipeline || source.contains("gguf_folder") ||
                     storedGguf->digest != model.canonicalSourceDigest ||
                     storedGguf->sourceBytes == 0 ||
                     storedGguf->sourceBytes > control.maxSourceBytes))
    throw std::invalid_argument("DI_GGUF_STORED_CATALOG_IDENTITY");
  std::optional<NativeGgufFolder> localFolder;
  if (!storedGguf)
    localFolder = openNativeGgufFolder(
      source.at("gguf_folder").get<std::string>(), model.canonicalSourceDigest,
      control.maxSourceBytes, false, [&] { control.requireActive(); });
  const auto& folder = storedGguf ? *storedGguf : *localFolder;
  model.canonicalSourceBytes = folder.sourceBytes;
  std::optional<GgufStrataGeometry> strataGeometry;
  if (strataRange)
    strataGeometry = nativeGgufStrataGeometry(folder);
  const auto contextBudget = recipe.at("context_tokens").get<std::uint64_t>();
  if (!recipe.at("context_tokens").is_number_unsigned() || contextBudget == 0 ||
      contextBudget > folder.contextTokens)
    throw std::invalid_argument("DI_GGUF_FOLDER_CATALOG_CONTEXT");
  if (!chat) {
    result.generation = {"input_ids", folder.vocabSize, {folder.eosTokenId}, {}, contextBudget,
                         folder.tokenizerDigest};
  }

  auto& graph = model.graph;
  graph.graphDigest = model.canonicalGraphDigest;
  const std::string tokens = "tokens";
  const auto vocabulary = static_cast<std::int64_t>(folder.vocabSize);
  if (chat) {
    graph.modelInputs = {{"chat_request", "uint8", {std::string{"request_bytes"}}, {}}};
    graph.modelOutputs = {{"chat_response", "uint8", {std::string{"response_bytes"}}, {}}};
  }
  else {
    graph.modelInputs = {{"input_ids", "int64", {std::int64_t{1}, tokens}, {}}};
    graph.modelOutputs = {{"logits", "float32", {std::int64_t{1}, std::int64_t{1}, vocabulary}, {}}};
  }

  std::vector<std::uint64_t> ranges{0};
  if (pipeline) {
    const auto cuts = split.at("cuts").get<std::vector<std::uint64_t>>();
    if (cuts.size() != 1)
      throw std::invalid_argument("DI_GGUF_FOLDER_ROLE_COVER");
    (void)nativeGgufFolderRangeDigest(folder, 0, cuts.front());
    (void)nativeGgufFolderRangeDigest(folder, cuts.front(), folder.layerCount);
    ranges.push_back(cuts.front());
  }
  ranges.push_back(folder.layerCount);

  auto& candidate = result.candidate;
  candidate.model = model.descriptor;
  candidate.graphDigest = graph.graphDigest;
  candidate.source = "PRE_SPLIT";
  candidate.inputIngressRole = roleNames.front();
  candidate.resultEgressRole = roleNames.back();
  candidate.requirementsByRole = std::move(resources);
  result.recipeDigest = nativePlanningDigest(nativeCanonicalJson(recipe));
  auto& plan = candidate.executionPlan;
  plan.modelName = model.descriptor.modelName;
  plan.modelFamily = model.descriptor.adapterId;
  plan.modelFormat = "gguf";
  plan.plannerKind = chat ? GGUF_CHAT_ADAPTER : (pipeline ? "gguf-folder-pp" : "gguf-folder-whole");
  plan.roles = roleNames;
  candidate.splitter = {plan.plannerKind, "1", nativePlanningDigest(nativeCanonicalJson(
    NativeJson{{"graph", graph.graphDigest}, {"split", split}, {"recipe", result.recipeDigest}}))};
  for (std::uint64_t layer = 0; layer < folder.layerCount; ++layer) {
    const auto name = "layer." + std::to_string(layer);
    graph.nodes.push_back({name, "GgufDecoderLayer", layer});
    graph.topologicalOrder.push_back(name);
    candidate.nodeRoles.emplace(name, pipeline && layer >= ranges[1] ? roleNames[1] :
                                                                      roleNames[0]);
  }
  std::vector<NativeTensorContract> boundary;
  if (pipeline) {
    const auto cut = ranges[1];
    const auto suffix = "." + std::to_string(cut);
    boundary = {{"h" + suffix, "float32",
                 {tokens, std::int64_t{4}, static_cast<std::int64_t>(folder.embeddingWidth)}, {}},
                {"position_ids" + suffix, "int64", {tokens}, {}},
                {"input_ids" + suffix, "int64", {std::int64_t{1}, tokens}, {}}};
    if (strataRange) {
      // One signed row schema serves both phases. Prefill rows use a zero
      // tail in place of the decode hand-off's pending write and injection.
      boundary.front().shape = {tokens, std::int64_t{1},
                                 std::int64_t{strataGeometry->verifyWidth}};
    }
    for (const auto& port : boundary) {
      graph.edges.push_back({port.name, graph.topologicalOrder[cut - 1],
                             {graph.topologicalOrder[cut]}, port});
      graph.legalCutEdges.push_back(port.name);
      candidate.crossPartitionTensors.push_back(port.name);
    }
    const auto scope = "gguf-stage-" + std::to_string(cut);
    plan.dependencies.emplace_back(std::vector<std::string>{roleNames[0]},
      std::vector<std::string>{roleNames[1]}, scope, "/NDNSF/DI/GgufFolder/Pipeline",
      "{producerProvider}/NDNSF/DI/GgufFolder/Pipeline/"
      "{sessionId}/{producerRole}/{keyScope}/{sequence}", 0, 0, candidate.crossPartitionTensors);
    plan.dependencies.back().dependencyId = scope;
    plan.dependencies.back().operationKind = "PIPELINE";
  }

  constexpr std::uint64_t MIB = 1 << 20;
  for (std::size_t stage = 0; stage < roleNames.size(); ++stage) {
    const auto& roleName = roleNames[stage];
    const auto begin = ranges[stage];
    const auto end = ranges[stage + 1];
    const auto& budget = candidate.requirementsByRole.at(roleName);
    const auto peak = *budget.estimatedPeakGpuMemoryBytes();
    NativeSelectionRoleV3 role;
    role.role = role.selectedRole = roleName;
    role.roleKind = "PIPELINE_RANGE";
    role.layerBegin = begin;
    role.layerEnd = end;
    role.backend = budget.backends.front();
    role.requiredDeviceMemoryMb = peak / MIB + (peak % MIB != 0);
    role.recipeDigest = result.recipeDigest;
    role.adapterId = model.descriptor.adapterId;
    role.adapterVersion = model.descriptor.adapterVersion;
    role.adapterDescriptorDigest = model.descriptor.adapter.descriptorDigest();
    role.modelManifestDigest = model.modelManifestDigest;
    role.artifactProfileDigest = recipe.at("artifact_profile_digest").get<std::string>();
    role.graphDigest = graph.graphDigest;
    role.ggufMaterialIndexDigest = folder.digest;
    role.artifactDigest = nativeGgufFolderRangeDigest(folder, begin, end);
    role.backendAbi = backendAbi;
    const auto& inputs = stage == 0 ? graph.modelInputs : boundary;
    const auto& outputs = stage + 1 == roleNames.size() ? graph.modelOutputs : boundary;
    for (const auto& port : inputs)
      role.expectedInputs.push_back({port.name, port.dtype, port.shape});
    for (const auto& port : outputs)
      role.expectedOutputs.push_back({port.name, port.dtype, port.shape});
    if (!chat) {
      auto [stateInput, stateOutput] = deepseek::ggufPipelineStatePorts(begin);
      role.expectedInputs.push_back({stateInput.name, stateInput.dtype, stateInput.shape});
      role.expectedOutputs.push_back({stateOutput.name, stateOutput.dtype, stateOutput.shape});
      candidate.roleStateInputsByRole.emplace(roleName,
        std::vector<NativeTensorContract>{std::move(stateInput)});
      candidate.roleStateOutputsByRole.emplace(roleName,
        std::vector<NativeTensorContract>{std::move(stateOutput)});
    }
    role.precision = model.descriptor.precision;
    role.quantization = recipe.at("quantization").get<std::string>();
    role.layout = "native";
    role.padding = "none";
    role.protectionEpoch = recipe.at("protection_epoch").get<std::string>();
    role.maxSourceBytes = folder.sourceBytes;
    candidate.fragmentsByRole.emplace(roleName, graph.graphDigest);
    candidate.artifactsByRole.emplace(roleName, std::vector<std::string>{role.artifactDigest});
    result.roles.push_back(std::move(role));
  }
  candidate.candidateDigest = candidate.computedDigest();
  NativeRequestPreparation::validateRoles(model, candidate, result.roles);
  control.requireActive();
  return result;
}

} // namespace ndnsf::di
