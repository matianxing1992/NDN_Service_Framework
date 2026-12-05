#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeTokenizer.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-onnx-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-step-template-json.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/material-receipt.hpp"

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ndnsf::di;
namespace fs = std::filesystem;

constexpr std::uint64_t MAX_METADATA_BYTES = 1U << 20;
constexpr std::uint64_t MAX_GRAPH_BYTES = 64U << 20;
constexpr std::uint64_t FULL_CPU_BUDGET_BYTES = 200'000'000'000;
constexpr char ABI[] = "qwen4-onnxruntime-cpu-v1";

volatile std::sig_atomic_t interrupted = 0;

void
interruptPreparation(int)
{
  interrupted = 1;
}

struct FileCommitment
{
  fs::path path;
  std::uint64_t bytes;
  std::string digest;
};

std::uint64_t
fileSize(const fs::path& path, std::uint64_t limit)
{
  if (!fs::is_regular_file(fs::symlink_status(path)))
    throw std::invalid_argument("QWEN4_CATALOG_FILE: " + path.string());
  const auto size = fs::file_size(path);
  if (size == 0 || size > limit)
    throw std::invalid_argument("QWEN4_CATALOG_FILE_SIZE: " + path.string());
  return size;
}

FileCommitment
commitment(const fs::path& parent, const NativeJson& row, std::uint64_t limit)
{
  const auto name = row.at("path").get<std::string>();
  const fs::path relative(name);
  const auto& size = row.at("bytes");
  const auto sha = row.at("sha256").get<std::string>();
  if (name.empty() || relative.filename() != relative || name == "." || name == ".." ||
      !size.is_number_unsigned() || sha.size() != 64 ||
      sha.find_first_not_of("0123456789abcdef") != std::string::npos)
    throw std::invalid_argument("QWEN4_CATALOG_FILE_COMMITMENT");
  const auto path = parent / relative;
  const auto actual = fileSize(path, limit);
  if (actual != size.get<std::uint64_t>())
    throw std::invalid_argument("QWEN4_CATALOG_FILE_SIZE: " + name);
  return {path, actual, "sha256:" + sha};
}

template<typename Bytes>
Bytes
readFile(const fs::path& path, std::uint64_t size)
{
  std::ifstream stream(path, std::ios::binary);
  Bytes bytes(static_cast<std::size_t>(size), 0);
  if (!stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)) ||
      stream.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("QWEN4_CATALOG_FILE_READ: " + path.string());
  return bytes;
}

template<typename Bytes>
Bytes
readCommittedFile(const FileCommitment& file)
{
  auto bytes = readFile<Bytes>(file.path, file.bytes);
  if (nativePlanningDigest(reinterpret_cast<const std::uint8_t*>(bytes.data()),
                           bytes.size()) != file.digest)
    throw std::invalid_argument("QWEN4_CATALOG_FILE_DIGEST: " + file.path.filename().string());
  return bytes;
}

std::string
digest(const NativeJson& facts)
{
  return nativePlanningDigest(nativeCanonicalJson(facts));
}

NativeModelDescriptor
makeDescriptor(const NativeJson& manifest, const FileCommitment& graph,
               const FileCommitment& weights, const FileCommitment& tokenizer)
{
  NativeModelDescriptor model;
  model.modelName = manifest.at("repository");
  model.sourceRevision = manifest.at("revision");
  model.modelFormat = "onnx";
  model.precision = "bf16";
  model.contentDigest = digest({{"graph", graph.digest}, {"weights", weights.digest}});
  model.semanticsDigest = digest({{"revision", model.sourceRevision}, {"tokenizer", tokenizer.digest},
                                 {"modelContract", manifest.at("modelContract")}});
  model.graphDigest = graph.digest; // Replaced by inspected graph identity below.
  auto& adapter = model.adapter;
  model.adapterId = adapter.name = "qwen4";
  model.adapterVersion = adapter.version = "1";
  adapter.abi = ABI;
  adapter.stateDigest = digest({{"abi", ABI}, {"semantics", model.semanticsDigest}});
  adapter.modelFormats = {model.modelFormat};
  adapter.tasks = {"text-generation"};
  adapter.backends = {"onnxruntime"};
  adapter.precisions = {model.precision};
  adapter.inputSchemaDigest = digest({{"input_ids", {"int64", 1, "seq"}}});
  adapter.optionsSchemaDigest = nativePlanningDigest("ndnsf-di-generation-options-v1");
  adapter.resultSchemaDigest = digest({{"logits", {"float32", "seq", "vocab"}}});
  adapter.graphSchemaDigest = nativePlanningDigest("native-source-graph-v1");
  adapter.splitSchemaDigest = nativePlanningDigest("ndnsf-di-step-plan-v2");
  adapter.stateSchemaDigest = nativePlanningDigest("qwen4-explicit-session-state-v1");
  adapter.graphInspectable = true;
  adapter.splittable = true;
  return model;
}

void
validateLayout(const qwen4::Qwen4OnnxLayout& physical, const std::string& mode,
               std::int64_t hiddenSize)
{
  const auto& plan = physical.plan;
  if (mode == "ep2") {
    if (plan.roles.size() != 2 || plan.steps.size() != 240 || plan.dependencies.size() != 82 ||
        physical.state.inputs.at(plan.roles.front()).size() != 92 ||
        physical.state.inputs.at(plan.roles.back()).size() != 92)
      throw std::invalid_argument("QWEN4_CATALOG_EP2_CLOSURE");
    return;
  }
  const bool pipeline = mode == "pp2";
  const auto& first = plan.steps.front();
  const auto& last = plan.steps.back();
  using Shape = std::vector<std::variant<std::int64_t, std::string>>;
  if (plan.steps.size() != (pipeline ? 2U : 1U) || first.inputSlots.size() != 1 ||
      first.inputSlots.front().slotId != "input_ids" ||
      first.inputSlots.front().source != "EPOCH_INPUT" ||
      first.inputSlots.front().dtype != "int64" ||
      first.inputSlots.front().shape != Shape{1, "seq"} || last.outputSlots.size() != 1 ||
      last.outputSlots.front().slotId != "logits")
    throw std::invalid_argument(pipeline ? "QWEN4_CATALOG_PP2_PORTS" : "QWEN4_CATALOG_FULL_PORTS");
  const auto layers = std::pair<std::uint64_t, std::uint64_t>{0, pipeline ? 20 : 40};
  if (first.sourceLayers != layers ||
      physical.state.inputs.at(plan.roles.front()).size() != (pipeline ? 47U : 92U))
    throw std::invalid_argument(pipeline ? "QWEN4_CATALOG_PP2_CLOSURE" : "QWEN4_CATALOG_FULL_CLOSURE");

  if (!pipeline) {
    if (!plan.dependencies.empty())
      throw std::invalid_argument("QWEN4_CATALOG_FULL_CLOSURE");
    return;
  }
  if (hiddenSize <= 0 || last.sourceLayers != std::pair<std::uint64_t, std::uint64_t>{20, 40} ||
      physical.state.inputs.at(plan.roles.back()).size() != 45 ||
      first.outputSlots.size() != 3 || last.inputSlots.size() != 3 || plan.dependencies.size() != 3)
    throw std::invalid_argument("QWEN4_CATALOG_PP2_CLOSURE");

  const std::map<std::string, std::pair<std::string, Shape>> frontier{
    {"layer19.hidden0", {"float32", {"seq", 4, hiddenSize}}},
    {"ple_input_ids", {"int64", {"seq"}}},
    {"position_ids", {"int64", {4, "seq"}}},
  };
  std::set<std::string> names;
  for (const auto& slot : last.inputSlots) {
    const auto spec = frontier.find(slot.slotId);
    if (spec == frontier.end() || !names.insert(slot.slotId).second || slot.source != "REMOTE_STEP" ||
        slot.producerStepId != first.stepId || slot.producerSlotId != slot.slotId ||
        slot.dtype != spec->second.first || slot.shape != spec->second.second)
      throw std::invalid_argument("QWEN4_CATALOG_PP2_FRONTIER: " + slot.slotId);
  }
}

NativeJson
sealCatalog(const fs::path& manifestPath, const fs::path& receiptPath, const ndn::Name& producer)
{
  const auto parent = fs::absolute(manifestPath).parent_path();
  const auto manifestWire =
    readFile<std::string>(manifestPath, fileSize(manifestPath, MAX_METADATA_BYTES));
  const auto manifest = nativeParseJson(manifestWire, 32);
  const auto receipt = nativeParseJson(
    readFile<std::string>(receiptPath, fileSize(receiptPath, MAX_METADATA_BYTES)), 32);
  if (producer.empty() || manifest.at("schema") != "ndnsf-model-assets-v1" ||
      manifest.at("state") != "SEALED" || manifest.at("revision") != receipt.at("revision") ||
      receipt.at("layers") != 40)
    throw std::invalid_argument("QWEN4_CATALOG_SOURCE_IDENTITY");
  const auto& files = manifest.at("files");
  if (files.at("canonicalGraph") != receipt.at("graph") ||
      files.at("canonicalWeights") != receipt.at("weights"))
    throw std::invalid_argument("QWEN4_CATALOG_RECEIPT_MISMATCH");

  const auto graph = commitment(parent, files.at("canonicalGraph"), MAX_GRAPH_BYTES);
  const auto weights = commitment(parent, files.at("canonicalWeights"), FULL_CPU_BUDGET_BYTES);
  const auto tokenizer = commitment(parent, files.at("tokenizer"), 32U << 20);
  const auto layoutFile = commitment(parent, receipt.at("layout"), MAX_METADATA_BYTES);
  const auto layout = nativeParseJson(readCommittedFile<std::string>(layoutFile), 32);
  const auto mode = layout.at("mode").get<std::string>();
  const bool expert = mode == "ep2";
  const bool pipeline = mode == "pp2";
  const auto stateCount = expert ? 184U : 92U;
  if ((!expert && !pipeline && mode != "full") || layout.at("layers") != 40 ||
      receipt.at("states") != stateCount || layout.at("groups").size() != (expert ? 240U : pipeline ? 2U : 1U))
    throw std::invalid_argument("QWEN4_CATALOG_LAYOUT");
  const qwen::NativeTokenizer tokenizerCheck(tokenizer.path.string(), tokenizer.digest);

  const auto sourceBytes = graph.bytes + weights.bytes;
  if (sourceBytes >= FULL_CPU_BUDGET_BYTES)
    throw std::invalid_argument("QWEN4_CATALOG_CPU_BUDGET");
  // The Provider charges the parser reservation and the selected material against
  // the same assembly limit. The filesystem publisher bounds each metadata object
  // independently, and a receipt's size can vary with the Requester namespace.
  constexpr auto materialMetadataBudget = nativeCanonicalMaterialParseReservation(
    NativeCanonicalMaterialPublicationMaxBytes, NativeCanonicalMaterialPublicationMaxBytes,
    std::numeric_limits<std::uint64_t>::max()).value();
  const auto assembledBytes = sourceBytes + materialMetadataBudget;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::hours(2);
  const NativeAssemblyControl control{deadline, [deadline] {
    if (interrupted || std::chrono::steady_clock::now() >= deadline)
      throw std::runtime_error("QWEN4_CATALOG_CANCELLED");
  }, sourceBytes, assembledBytes};
  NativeCanonicalSource source;
  source.modelBytes = readCommittedFile<std::vector<std::uint8_t>>(graph);
  source.initializerRangeSource =
    openNativeCanonicalInitializerFile(weights.path.string(), weights.bytes, weights.digest, control);
  auto model = makeDescriptor(manifest, graph, weights, tokenizer);
  const auto inspection = inspectNativeOnnxSourceGraph(source, model, control);
  model.graphDigest = inspection.graph.graphDigest;
  const auto vocab = manifest.at("modelContract").at("vocabularySize").get<std::int64_t>();
  const auto logits = std::find_if(inspection.graph.modelOutputs.begin(),
      inspection.graph.modelOutputs.end(), [] (const auto& port) { return port.name == "logits"; });
  if (vocab <= 0 || logits == inspection.graph.modelOutputs.end() || logits->dtype != "float32" ||
      logits->shape != std::vector<std::variant<std::int64_t, std::string>>{"seq", vocab})
    throw std::invalid_argument("QWEN4_CATALOG_LOGITS_CONTRACT");
  auto physical = qwen4::buildQwen4OnnxLayout(inspection, source.modelBytes, layout,
                                              control.requireActive);
  if (inspection.graph.modelInputs.size() != stateCount + 1 ||
      inspection.graph.modelOutputs.size() != stateCount + 1)
    throw std::invalid_argument("QWEN4_CATALOG_MODEL_PORT_CLOSURE");
  validateLayout(physical, mode, manifest.at("modelContract").value("hiddenSize", 0));
  std::map<std::uint64_t, std::string> roleByNode;
  std::map<std::string, std::uint64_t> bytesByRole;
  for (const auto& step : physical.plan.steps) {
    bytesByRole.try_emplace(step.unitId, 0);
    for (const auto ordinal : step.onnxNodeIndices) roleByNode.emplace(ordinal, step.unitId);
  }
  for (const auto& role : physical.plan.roles) {
    for (const auto& [state, successor] : physical.state.outputs.at(role)) {
      if (successor.size() != 1 || successor.front() != state + ".next")
        throw std::invalid_argument("QWEN4_CATALOG_STATE_SUCCESSOR: " + state);
    }
  }

  const auto metadata = nativeParseJson(inspection.graphMetadataJson);
  std::uint64_t consumedBytes = 0;
  for (const auto& [name, users] : inspection.initializerConsumers) {
    if (users.empty())
      continue;
    const auto& field = metadata.at("tensors").at(name).at("sizeBytes");
    if (!field.is_number_unsigned())
      throw std::invalid_argument("QWEN4_CATALOG_WEIGHT_BUDGET");
    const auto size = field.get<std::uint64_t>();
    std::set<std::string> consumers;
    for (const auto node : users) consumers.insert(roleByNode.at(node));
    for (const auto& role : consumers) {
      if (size > FULL_CPU_BUDGET_BYTES - consumedBytes)
        throw std::invalid_argument("QWEN4_CATALOG_WEIGHT_BUDGET");
      consumedBytes += size;
      bytesByRole.at(role) += size;
    }
  }
  // Charge replicated initializers to every consumer role. Divide the remainder
  // of the shared runtime envelope among live activation, state and workspaces.
  const auto workspace = (FULL_CPU_BUDGET_BYTES - consumedBytes) / bytesByRole.size();
  NativeJson resourcesByRole = NativeJson::object();
  for (const auto& [role, bytes] : bytesByRole) {
    const NativeRoleResourceRequirement resources{
      {"onnxruntime"}, bytes, workspace, 0, 0, 0, 1.0, {}, {}};
    resourcesByRole[role] = nativeParseJson(resources.canonicalJson());
  }
  const auto uri = [](ndn::Name name) { return name.toUri(ndn::name::UriFormat::ALTERNATE); };
  const auto manifestDigest = nativePlanningDigest(manifestWire);
  const auto profileDigest = digest({{"backend", ABI}, {"cpuBudgetBytes", FULL_CPU_BUDGET_BYTES},
                                     {"graph", model.graphDigest}, {"layout", layoutFile.digest}});
  const NativeJson catalog{
    {"schema", "ndnsf-di-native-request-catalog-v1"},
    {"model", nativeParseJson(model.canonicalJson())},
    {"source", {{"file", graph.path.filename().string()}, {"bytes", graph.bytes},
      {"data_name", uri(ndn::Name(producer).append("source").append(graph.digest.substr(7)))},
      {"initializer_file", weights.path.filename().string()}, {"initializer_digest", weights.digest},
      {"initializer_bytes", weights.bytes}, {"digest", graph.digest},
      {"model_manifest_digest", manifestDigest},
      {"canonical_graph_digest", inspection.canonicalIdentity.graphDigest}}},
    {"recipe", {{"artifact_profile_digest", profileDigest},
      {"assembler_descriptor_digest", nativePlanningDigest("ndnsf-canonical-onnx-role-v1")},
      {"backend_abi", ABI}, {"precision", model.precision}, {"quantization", "none"},
      {"layout", "NCHW"}, {"padding", "none"}, {"protection_epoch", "epoch-1"},
      {"max_source_bytes", sourceBytes}, {"max_assembled_bytes", assembledBytes},
      {"max_nodes", inspection.graph.nodes.size()}}},
    {"publication", {{"artifact_root",
      uri(ndn::Name(producer).append("model-artifacts").append(graph.digest.substr(7)))},
      {"material_bundle_policy", "prepared-role-v1"}}},
    {"input_format", "OPAQUE"}, {"max_payload_bytes", 32768},
    {"state_inputs", physical.state.inputs}, {"state_outputs", physical.state.outputs},
    {"splitter", {{"kind", "ONNX_SOURCE"}, {"service_name", uri(ndn::Name(producer).append("Qwen4"))},
      {"resources_by_role", std::move(resourcesByRole)},
      {"step_template_v2", nativeV2StepTemplateJson(physical.plan)},
      {"dependencies", nativeDependenciesJson(physical.plan.dependencies)}}}
  };
  const auto loaded = NativeRequestCatalog::load(nativeCanonicalJson(catalog), std::move(source), control);
  if (!loaded.planningCache || loaded.planningCache->candidates.size() != 1)
    throw std::runtime_error("QWEN4_CATALOG_PLANNING_SEAL");
  const auto& candidate = loaded.planningCache->candidates.at(0);
  const auto& initial = candidate.candidate.executionPlan.stateInitialValues;
  if (candidate.roles.size() != bytesByRole.size() || initial.size() != (expert ? 2U : 1U))
    throw std::runtime_error("QWEN4_CATALOG_STATE_SEAL");
  for (const auto& role : physical.plan.roles) {
    const auto& inputs = physical.state.inputs.at(role);
    const auto count = std::count_if(initial.begin(), initial.end(), [&] (const auto& entry) {
      return inputs.count(entry.first) != 0;
    });
    if (count != (expert || role == physical.plan.roles.front() ? 1 : 0))
      throw std::runtime_error("QWEN4_CATALOG_STATE_SEAL");
  }
  const auto prepared = loaded.preparation->sourceRefFor(loaded.model.descriptor);
  if (!prepared || !prepared->materialManifest || prepared->materialManifest->payloads.size() >
      NATIVE_FILESYSTEM_MATERIAL_RECEIPT_MAX_OBJECTS)
    throw std::runtime_error("QWEN4_CATALOG_MATERIAL_SEAL");
  return catalog;
}

} // namespace

int
main(int argc, char** argv)
try {
  constexpr std::string_view usage =
    "usage: ndnsf-di-qwen4-catalog ASSET-MANIFEST.json GRAPH-RECEIPT.json REQUESTER-PREFIX";
  if (argc == 2 && std::string_view(argv[1]) == "--help") {
    std::cout << usage << '\n';
    return 0;
  }
  if (argc != 4)
    throw std::invalid_argument(std::string(usage));
  if (std::signal(SIGINT, interruptPreparation) == SIG_ERR ||
      std::signal(SIGTERM, interruptPreparation) == SIG_ERR)
    throw std::runtime_error("QWEN4_CATALOG_SIGNAL_HANDLER");
  std::cout << nativeCanonicalJson(sealCatalog(argv[1], argv[2], ndn::Name(argv[3]))) << '\n';
  if (!std::cout)
    throw std::runtime_error("QWEN4_CATALOG_OUTPUT");
  return 0;
}
catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
