#include "wan-video-reference.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionEvidence.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "examples/deployment-evidence-oracle.hpp"

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

using namespace ndnsf::di;
namespace fixture = wan::fixture;
namespace fs = std::filesystem;

constexpr std::size_t MIB = 1U << 20;
constexpr std::size_t MAX_EVIDENCE_ROW_BYTES = 64 * MIB;

void
require(bool condition, const std::string& failure)
{
  if (!condition) throw std::runtime_error(failure);
}

std::string
readFile(const fs::path& path, std::uintmax_t limit = MIB)
{
  const auto size = fs::file_size(path);
  require(size <= limit && fs::is_regular_file(path), "receipt file exceeds its bound");
  std::string data(size, '\0');
  std::ifstream stream(path, std::ios::binary);
  require(bool(stream.read(data.data(), data.size())) && stream.peek() == EOF,
          "invalid receipt file: " + path.string());
  return data;
}

NativeJson
readJson(const fs::path& path)
{
  return nativeParseJson(readFile(path));
}

template<typename T>
ndn::span<const std::uint8_t>
bytes(ndn::span<const T> data)
{
  return {reinterpret_cast<const std::uint8_t*>(data.data()), data.size_bytes()};
}

std::string
inputDigest(const std::vector<NamedTensorView>& values)
{
  const auto wire = encodeTensorBundleViews(values);
  return nativePlanningDigest(wire.data(), wire.size());
}

using RequestRows = std::map<std::string, std::map<std::string, NativeJson>>;

struct ProviderTrace
{
  bool expectedSession = false;
  std::set<std::pair<std::string, std::string>> calls;
  // Session, producing role and consuming role -> matching original DATA_V1 names.
  using EdgeNames = std::map<std::array<std::string, 3>, std::set<std::string>>;
  EdgeNames sent;
  EdgeNames received;
};

struct DeploymentEvidence
{
  RequestRows requests;
  std::map<std::string, ProviderTrace> traces;
  std::map<std::string, std::string> cudaHosts;
};

// Provider logs live under storage.actor_log_root when the deployment configures
// it (host-side actor logging).  Resolve that layout first so the native oracle
// can read the same files in a standalone job; fall back to the evidence-local
// runtime path used when actor_log_root is absent.
fs::path
providerLogPath(const NativeJson& state, const NativeJson& configuration,
                const NativeJson& actor, const fs::path& runtime, const fs::path& root)
{
  const auto& storage = configuration.at("storage");
  const auto configured = storage.find("actor_log_root");
  if (configured != storage.end() && configured->is_string()) {
    const auto id = actor.at("id").get<std::string>();
    const auto base = fs::path(configured->get<std::string>()) /
      configuration.at("deployment_id").get<std::string>() /
      state.at("boot_id").get<std::string>() /
      actor.at("node").get<std::string>() / id;
    auto candidate = base / (id + ".log");
    if (fs::exists(candidate)) return candidate;
    const auto phases = base / "phases";
    if (fs::is_directory(phases)) {
      for (const auto& entry : fs::directory_iterator(phases)) {
        candidate = entry.path() / (id + ".log");
        if (fs::exists(candidate)) return candidate;
      }
    }
    throw std::runtime_error("missing actor log under storage.actor_log_root: " + candidate.string());
  }
  const auto id = actor.at("id").get<std::string>();
  auto candidate = runtime / (id + ".log");
  if (fs::exists(candidate)) return candidate;
  return root / (id + ".log");
}
ProviderTrace
readProviderTrace(const fs::path& path, const ndn::Name& producer, std::size_t byteLimit,
                  bool cuda, bool checkSegmentManifests = false)
{
  require(fs::file_size(path) <= byteLimit, "Provider timing exceeds fixture budget");
  ProviderTrace result;
  // Any exact_segments receipt proves the object passed an authenticated
  // delivery path; a multi-segment object additionally needs its manifest.
  bool verifiedSegmentReceipt = false;
  std::set<std::string> fetchedObjectScopes;
  std::set<std::string> receiptScopes;
  std::ifstream log(path);
  std::vector<char> rowBuffer(MAX_EVIDENCE_ROW_BYTES + 1);
  while (log.getline(rowBuffer.data(), rowBuffer.size())) {
    const auto rowLength = static_cast<std::size_t>(log.gcount()) - (log.eof() ? 0 : 1);
    const std::string_view line(rowBuffer.data(), rowLength);
    constexpr std::string_view LOAD = "NDNSF_DI_ONNX_SESSION_LOAD ";
    constexpr std::string_view CALL = "NDNSF_DI_ONNX_TIMING ";
    constexpr std::string_view OBJECT = "NDNSF_DI_DEPENDENCY_OBJECT ";
    constexpr std::string_view FETCH = "NDNSF_DI_DEPENDENCY_FETCH_PHASE ";
    if (const auto at = line.find(LOAD); at != std::string_view::npos) {
      result.expectedSession |= line.find(cuda ? " provider=cuda " : " provider=cpu ", at) !=
                                std::string_view::npos;
      continue;
    }
    const auto call = line.find(CALL);
    const auto object = line.find(OBJECT);
    const auto fetch = checkSegmentManifests ? line.find(FETCH) : std::string_view::npos;
    if (call == std::string_view::npos && object == std::string_view::npos &&
        fetch == std::string_view::npos) continue;
    const auto offset = fetch != std::string_view::npos ? fetch + FETCH.size() :
                        call != std::string_view::npos ? call + CALL.size() :
                        object + OBJECT.size();
    std::istringstream fields{std::string(line.substr(offset))};
    std::map<std::string, std::string> row;
    for (std::string field; fields >> field;) {
      const auto split = field.find('=');
      if (split != std::string::npos) row.emplace(field.substr(0, split), field.substr(split + 1));
    }
    if (fetch != std::string_view::npos) {
      if (row.at("phase") == "exact_segments") {
        const auto count = std::stoull(row.at("segment_count"));
        // Grouped manifests can validate more than one certificate for one
        // dependency object, so require at least one rather than exactly one.
        require(count == 1 ? row.at("segment_manifest") == "0" :
                count > 1 && row.at("segment_manifest") == "1" &&
                std::stoull(row.at("manifest_certificate_validations")) >= 1 &&
                std::stoull(row.at("manifest_hash_verified_members")) >= count,
                "invalid authenticated segment receipt: " + row.at("scope"));
        receiptScopes.insert(row.at("scope"));
        verifiedSegmentReceipt = true;
      }
      continue;
    }
    const auto& session = row.at("session");
    if (call != std::string_view::npos) {
      if (session != "native-runtime-warmup") result.calls.emplace(session, row.at("role"));
      continue;
    }
    const auto& direction = row.at("direction");
    if (row.at("status") != "ok" ||
        (direction != "publish-exact-ndn" && direction != "fetch-exact-ndn")) continue;
    if (direction == "fetch-exact-ndn" && row.count("scope") != 0)
      fetchedObjectScopes.insert(row.at("scope"));
    const auto& name = row.at("planned_name");
    const std::array<std::string, 3> key{session, row.at("producer"), row.at("consumer")};
    if (direction == "publish-exact-ndn") {
      require(producer.isPrefixOf(ndn::Name(name)), "exact publication outside Provider namespace");
      result.sent[key].insert(name);
    }
    else {
      result.received[key].insert(name);
    }
  }
  require(log.eof() && !log.bad(), "Provider timing log read failed or has an oversized row");
  require(result.expectedSession && !result.calls.empty(), "missing actual ORT session or calls");
  require(!checkSegmentManifests || result.received.empty() || verifiedSegmentReceipt,
          "missing authenticated segment receipts");
  // Bind each fetched object to its own exact_segments receipt when the logs
  // carry scopes; older logs without a scope keep the aggregate check above.
  if (checkSegmentManifests) {
    for (const auto& scope : fetchedObjectScopes)
      require(receiptScopes.count(scope) != 0, "object has no authenticated segment receipt");
  }
  return result;
}

void
verifyCudaRequest(const NativeJson& row, const NativeJson& process,
                  const std::string& uuid, const std::string& visibility,
                  const std::set<std::pair<std::string, std::string>>& admittedRequests)
{
  require(!row.at("finalExecutionEvidence").is_null(), "missing CUDA request evidence");
  const auto evidence = executionEvidenceFromJson(row.at("finalExecutionEvidence").dump());
  const auto role = row.at("role").get<std::string>();
  const auto artifact = evidence.artifactDigests.find(role);
  require(evidence.runnerKind == RunnerKind::OnnxRuntimeCuda && evidence.deviceKind == "cuda" &&
          evidence.deviceId == "0" && evidence.realCompute && !evidence.cpuFallbackUsed &&
          evidence.loadCompleted && evidence.warmupReady() && evidence.executionCompleted &&
          !evidence.exactForwardCacheHit && evidence.gpuUuid == uuid &&
          evidence.gpuIdentitySource == "cuda-runtime-pci+driver-uuid" &&
          evidence.gpuUuids == std::vector<std::string>{uuid} &&
          evidence.cudaVisibleDevices == visibility && evidence.processId == process.at("pid") &&
          evidence.requestId == row.at("requestId") && evidence.attemptEpoch == 1 &&
          evidence.providerName == row.at("provider") &&
          evidence.providerBootId == row.at("providerBootId") &&
          evidence.planDigest == row.at("planDigest") &&
          evidence.modelDigest == row.at("admittedModelDigest") &&
          evidence.roles == std::vector<std::string>{role} &&
          artifact != evidence.artifactDigests.end() &&
          artifact->second == row.at("admittedArtifactDigest"),
          "CUDA request, device or artifact evidence mismatch");

  const auto entries = row.at("sealedComputeEntries").get<std::vector<std::string>>();
  const std::set<std::string> expected(entries.begin(), entries.end());
  std::set<std::string> profiles, calls, kernels;
  require(!expected.empty() && expected.size() == entries.size(), "missing sealed CUDA entries");
  for (const auto& profile : evidence.entryProfiles) {
    require(profile.attemptEpoch == 1 &&
            admittedRequests.count({profile.requestId, artifact->second}) != 0 &&
            profiles.insert(profile.entryId).second, "CUDA profile request or entry mismatch");
  }
  for (const auto& metrics : row.at("runtimeMetrics")) {
    for (const auto& step : metrics.at("stepBackendExecutions")) {
      if (step.at("operation") != "CALL_SUBGRAPH") continue;
      require(step.at("completed") == true, "incomplete CUDA entry call");
      calls.insert(step.at("entryId").get<std::string>());
    }
  }
  for (const auto& node : evidence.getNodeProviderAssignments()) {
    if (!node.modelNode) continue;
    require(!node.nodeName.empty() && node.provider == "CUDAExecutionProvider",
            "model node executed outside CUDA EP");
    kernels.insert(node.role);
  }
  require(profiles == expected && calls == expected && kernels == expected,
          "incomplete sealed CUDA entry evidence");
}

void
verifyCpuRequest(const NativeJson& row, const NativeJson& launch,
                 const std::set<std::pair<std::string, std::string>>& admittedRequests)
{
  require(!row.at("finalExecutionEvidence").is_null(), "missing CPU request evidence");
  const auto evidence = executionEvidenceFromJson(row.at("finalExecutionEvidence").dump());
  const auto role = row.at("role").get<std::string>();
  const auto artifact = evidence.artifactDigests.find(role);
  require(evidence.runnerKind == RunnerKind::OnnxRuntimeCpu && evidence.deviceKind == "cpu" &&
          evidence.gpuUuid.empty() && evidence.gpuUuids.empty() &&
          evidence.realCompute && !evidence.cpuFallbackUsed &&
          evidence.loadCompleted && evidence.warmupCompleted && evidence.executionCompleted &&
          evidence.requestId == row.at("requestId") && evidence.attemptEpoch == 1 &&
          evidence.providerName == row.at("provider") &&
          evidence.providerBootId == row.at("providerBootId") &&
          evidence.planDigest == row.at("planDigest") &&
          evidence.modelDigest == row.at("admittedModelDigest") &&
          evidence.roles == std::vector<std::string>{role} &&
          artifact != evidence.artifactDigests.end() &&
          artifact->second == row.at("admittedArtifactDigest"),
          "CPU request, device or artifact evidence mismatch");
  const auto entries = row.at("sealedComputeEntries").get<std::vector<std::string>>();
  const std::set<std::string> expected(entries.begin(), entries.end());
  std::set<std::string> calls, kernels;
  require(!expected.empty() && expected.size() == entries.size(), "missing sealed CPU entries");
  for (const auto& metrics : row.at("runtimeMetrics")) {
    for (const auto& step : metrics.at("stepBackendExecutions")) {
      if (step.at("operation") != "CALL_SUBGRAPH") continue;
      require(step.at("completed") == true, "incomplete CPU entry call");
      calls.insert(step.at("entryId").get<std::string>());
    }
  }
  for (const auto& node : evidence.getNodeProviderAssignments()) {
    if (!node.modelNode) continue;
    require(!node.nodeName.empty() && node.provider == "CPUExecutionProvider",
            "model node executed outside the CPU EP");
    kernels.insert(node.role);
  }
  require(calls == expected && kernels == expected, "incomplete sealed CPU entry evidence");
}

void
readProviderStatistics(DeploymentEvidence& result, const fs::path& statistics,
                       const std::string& provider, const NativeJson& launch,
                       std::size_t byteLimit, const std::string& uuid = "",
                       const std::string& visibility = "", bool cpuExpected = false)
{
  require(fs::file_size(statistics) <= byteLimit, "Provider statistics exceed fixture budget");
  std::ifstream stats(statistics);
  require(bool(stats), "missing Provider runtime statistics");
  std::vector<char> rowBuffer(MAX_EVIDENCE_ROW_BYTES + 1);
  std::set<std::pair<std::string, std::string>> admittedRequests;
  while (stats.getline(rowBuffer.data(), rowBuffer.size())) {
    const auto rowLength = static_cast<std::size_t>(stats.gcount()) - (stats.eof() ? 0 : 1);
    const auto row = nativeParseJson(std::string(rowBuffer.data(), rowLength));
    require(row.at("schema") == "ndnsf-di-native-request-statistics-v1" &&
            row.at("provider") == provider && row.at("providerBootId") == launch.at("native_boot_id"),
            "Provider statistics identity");
    if (row.at("type") != "request") continue;
    const auto request = row.at("requestId").get<std::string>();
    const auto artifact = row.at("admittedArtifactDigest").get<std::string>();
    NativeJson completedEntries = NativeJson::array();
    for (const auto& metrics : row.at("runtimeMetrics")) {
      for (const auto& call : metrics.at("stepBackendExecutions")) {
        if (call.at("operation") == "CALL_SUBGRAPH" && call.at("completed") == true)
          completedEntries.push_back(call.at("entryId"));
      }
    }
    require(!request.empty() && row.at("completionAdmitted") == true &&
            row.at("failureReason").is_null() && row.at("attemptEpoch") == 1 &&
            !artifact.empty() && row.at("role").is_string() && row.at("planDigest").is_string() &&
            result.requests[request].emplace(provider, NativeJson{
              {"role", row.at("role")}, {"planDigest", row.at("planDigest")},
              {"modelDigest", row.at("admittedModelDigest")},
              {"completedEntries", std::move(completedEntries)}}).second,
            "Provider completion or artifact binding");
    admittedRequests.emplace(request, artifact);
    if (cpuExpected) {
      verifyCpuRequest(row, launch, admittedRequests);
    }
    else if (!uuid.empty()) {
      verifyCudaRequest(row, launch.at(launch.contains("namespace_proof") ?
                                      "namespace_proof" : "proof"),
                        uuid, visibility, admittedRequests);
    }
  }
  require(stats.eof() && !stats.bad(), "Provider statistics read failed or has an oversized row");
  require(!admittedRequests.empty(), "missing Provider runtime statistics");
}

DeploymentEvidence
readSlurmDeployment(const NativeJson& state, const NativeJson& config, const fs::path& root,
                    std::size_t logByteLimit, std::size_t statisticsByteLimit,
                    bool requireCrossNodeEdge)
{
  const auto boot = state.at("boot_id").get<std::string>();
  const auto digest = state.at("configuration_sha256").get<std::string>();
  require(state.at("schema") == "ndnsf-di-host-operation-v1" && state.at("status") == "STOPPED" &&
          state.at("execution") == "COMPLETE" && state.at("external_references").empty() &&
          state.at("failure").is_null() && state.at("deployment_id") == config.at("deployment_id") &&
          digest == nativePlanningDigest(nativeCanonicalJson(config)).substr(7),
          "invalid Slurm allocation state");
  oracle::readPrivateJson(root / "allocation.json");
  oracle::readPrivateJson(root / "configuration.json");
  oracle::validateDeploymentGroups(state, boot, digest, true);
  const auto receipts = oracle::validateAllocation(root, state, config, boot, digest);
  DeploymentEvidence result;
  std::set<std::string> nodes, devices;
  std::size_t providerCount = 0;
  for (const auto& actor : config.at("actors")) {
    require(actor.at("kind") != "repo", "unexpected Repo in Wan deployment");
    if (actor.at("kind") != "provider") continue;
    const auto id = actor.at("id").get<std::string>();
    const auto provider = actor.at("identity").get<std::string>();
    const auto& receipt = receipts.at(id);
    const auto backend = actor.at("parameters").value(
      "offer-backend", std::string("onnxruntime-cuda"));
    const auto& providerDevices = actor.at("resources").at("gpu_devices");
    ++providerCount;
    nodes.insert(actor.at("node").get<std::string>());
    std::string uuid;
    if (backend == "onnxruntime-cpu") {
      require(providerDevices.empty(), "CPU Wan Provider must not bind a GPU");
      require(receipt.at("gpu_visibility").get<std::string>().empty(),
              "CPU Wan Provider must not report GPU visibility");
    }
    else {
      require(backend == "onnxruntime-cuda" && providerDevices.size() == 1 &&
              receipt.at("gpu_visibility").get<std::string>().size() > 0,
              "CUDA Wan Provider requires one bound GPU");
      const auto admission = oracle::validateGpuAdmission(root, state, config, actor, receipt);
      require(admission.size() == 1 && devices.insert(admission.front()).second,
              "Wan Providers require distinct devices");
      uuid = admission.front();
    }
    const auto launches = receipt.at("launches");
    const auto launch = std::find_if(launches.begin(), launches.end(),
                                     [&] (const auto& row) { return row.at("id") == id; });
    require(launch != launches.end() && launch->at("native_identity") == provider,
            "missing Slurm native Provider launch");
    const auto runtime = root / "actors" / id / "runtime" / config.at("deployment_id").get<std::string>();
    const auto statistics = actor.at("parameters").value(
      "statistics-file", (runtime / (id + "-statistics.jsonl")).string());
    readProviderStatistics(result, statistics, provider, *launch, statisticsByteLimit, uuid,
                           receipt.at("gpu_visibility").get<std::string>(),
                           backend == "onnxruntime-cpu");
    result.traces.emplace(provider, readProviderTrace(
      providerLogPath(state, config, actor, runtime, root), ndn::Name(provider), logByteLimit,
      backend != "onnxruntime-cpu"));
  }
  // The formal checkpoint layouts keep their physical-node handoff, while a
  // diagnostic run may place several Providers on one allocation node through
  // the explicit flag. GPU UUID exclusivity is checked for every mode above.
  require(!requireCrossNodeEdge || providerCount < 2 || nodes.size() >= 2,
          "Wan checkpoint Providers require a cross-node NDN edge");
  return result;
}

DeploymentEvidence
readDeployment(const NativeJson& state, const NativeJson& configuration, const fs::path& root,
               std::size_t logByteLimit = 64 * MIB,
               std::size_t statisticsByteLimit = 8 * MIB, bool requireCrossNodeEdge = true)
{
  if (configuration.at("platform").at("kind") == "slurm-apptainer") {
    return readSlurmDeployment(state, configuration, root, logByteLimit, statisticsByteLimit,
                               requireCrossNodeEdge);
  }
  const auto boot = state.at("boot_id");
  const auto digest = state.at("configuration_sha256");
  require(state.at("schema") == "ndnsf-di-host-operation-v1" &&
          state.at("execution") == "COMPLETE" && state.at("status") == "STOPPED" &&
          state.value("failure", NativeJson(nullptr)).is_null() &&
          !state.at("needs_closeout").get<bool>() &&
          state.at("external_references").empty() &&
          configuration.at("platform").at("kind") == "minindn" &&
          digest == nativePlanningDigest(nativeCanonicalJson(configuration)).substr(7) &&
          state.at("deployment_id") == configuration.at("deployment_id") &&
          state.at("requester").at("completion") == "EXITED" &&
          state.at("requester").at("exit_code") == 0, "deployment state or config binding");
  const auto& facility = state.at("facility");
  require(facility.at("status") == "STOPPED" && facility.at("failure").is_null() &&
          facility.at("namespace_survivors").empty() &&
          facility.at("remaining_interfaces").empty(), "MiniNDN facility closeout");
  const auto checkCleanup = [] (const NativeJson& receipts, const NativeJson& launches) {
    std::map<int, std::string> pending;
    for (const auto& launch : launches) {
      const auto& proof = launch.at("proof");
      const auto pid = proof.at("pid").get<int>();
      require(pid > 0 && proof.at("start_ticks").get<std::uint64_t>() > 0 &&
              pending.emplace(pid, launch.at("id").get<std::string>()).second,
              "launch process identity");
    }
    for (const auto& receipt : receipts) {
      const auto pid = receipt.at("pid").get<int>();
      require(receipt.at("status") == "ZERO" && receipt.at("forced") == false &&
              pending.count(pid) && receipt.at("id") == pending.at(pid), "forced or unmatched cleanup");
      pending.erase(pid);
    }
    require(pending.empty(), "missing process cleanup receipt");
  };
  checkCleanup(state.at("cleanup"), state.at("launches"));
  checkCleanup(facility.at("cleanup"), facility.at("launches"));
  std::map<std::string, std::string> namespaces;
  std::set<std::string> uniqueNamespaces;
  for (const auto& node : configuration.at("nodes")) {
    const auto id = node.at("id").get<std::string>();
    const auto& hosted = facility.at("nodes").at(id);
    const auto ns = hosted.at("network_namespace").get<std::string>();
    require(ns.compare(0, 5, "net:[") == 0 && uniqueNamespaces.insert(ns).second &&
            hosted.at("host") == node.at("host"), "MiniNDN namespace identity");
    namespaces.emplace(id, ns);
  }
  require(namespaces.size() == 4 && facility.at("nodes").size() == namespaces.size(),
          "MiniNDN topology size");
  std::map<std::string, NativeJson> launches;
  for (const auto& launch : state.at("launches")) {
    const auto id = launch.at("id").get<std::string>();
    const auto& proof = launch.at("proof");
    const auto& binding = proof.at("bindings");
    require(binding.at("NDNSF_DEPLOYMENT_ACTOR_ID") == id &&
            binding.at("NDNSF_DEPLOYMENT_BOOT_ID") == boot &&
            binding.at("NDNSF_DEPLOYMENT_CONFIG_SHA256") == digest &&
            launch.at("expected_exe") == proof.at("exe") &&
            launches.emplace(id, launch).second, "launch/configuration binding");
  }
  for (const auto& [id, ns] : namespaces)
    require(launches.at("nfd." + id).at("network_namespace") == ns, "NFD namespace binding");

  const auto routes = readJson(root / "routes.json");
  std::set<std::string> routed;
  for (const auto& command : routes.at("commands")) {
    require(command.at("exit_code") == 0, "MiniNDN route setup failed");
    const auto& args = command.at("arguments");
    if (args.size() > 3 && args[1] == "route" && args[2] == "add")
      routed.insert(args[3].get<std::string>());
  }
  DeploymentEvidence result;
  std::set<std::string> providerNamespaces;
  for (const auto& actor : configuration.at("actors")) {
    const auto id = actor.at("id").get<std::string>();
    const auto& launch = launches.at(id);
    const auto& node = actor.at("node").get<std::string>();
    require(launch.at("network_namespace") == namespaces.at(node), "actor network namespace");
    if (actor.at("kind") != "provider") continue;
    const auto provider = actor.at("identity").get<std::string>();
    const auto exe = fs::path(launch.at("proof").at("exe").get<std::string>());
    const auto prefix = fs::path(configuration.at("release").at("prefix").get<std::string>());
    require(exe == prefix / "bin/di-native-provider" && launch.at("native_identity") == provider &&
            providerNamespaces.insert(namespaces.at(node)).second && routed.count(provider) &&
            routed.count(provider + "/KEY"), "Provider identity, route or executable");
    readProviderStatistics(result, root / (id + "-statistics.jsonl"), provider, launch,
                           statisticsByteLimit);
    result.traces.emplace(provider, readProviderTrace(providerLogPath(state, configuration, actor, root, root),
                                                    ndn::Name(provider), logByteLimit, false));
  }
  require(launches.size() == configuration.at("actors").size() + namespaces.size(),
          "unexpected actor launches");
  return result;
}

void
verifyRoles(const std::string& phase, const NativeJson& receipt, const NativeJson& mode,
            const NativeJson& placement, DeploymentEvidence& observed, bool checkPipeline = false,
            bool requireCrossHost = true)
{
  const auto id = receipt.at("request_id").get<std::string>();
  const auto component = phase.compare(0, 5, "text/") == 0 ? "umt5" :
                         phase == "decode" ? "vae" : "dit";
  const auto& actual = observed.requests.at(id);
  const auto sessionFor = [&] (const ProviderTrace& trace, const std::string& role) {
    if (trace.calls.count({id, role})) return id;
    const auto scoped = ExecutionAttemptKey{id, 1}.scopedSessionId();
    require(trace.calls.count({scoped, role}) != 0, "missing actual ORT role call: " + role);
    return scoped;
  };
  const auto hasTransfer = [&](const std::string& sender, const std::string& receiver) {
    const auto& senderTrace = observed.traces.at(placement.at(sender).get<std::string>());
    const auto& receiverTrace = observed.traces.at(placement.at(receiver).get<std::string>());
    const auto sent = senderTrace.sent.find({sessionFor(senderTrace, sender), sender, receiver});
    const auto received = receiverTrace.received.find(
      {sessionFor(receiverTrace, receiver), sender, receiver});
    return sent != senderTrace.sent.end() && received != receiverTrace.received.end() &&
           std::any_of(sent->second.begin(), sent->second.end(), [&](const std::string& name) {
             return received->second.count(name) != 0;
           });
  };
  std::set<std::string> wanted;
  bool crossHost = false;
  const auto noteCrossHost = [&](const std::string& sender, const std::string& receiver) {
    const auto from = observed.cudaHosts.find(placement.at(sender).get<std::string>());
    const auto to = observed.cudaHosts.find(placement.at(receiver).get<std::string>());
    crossHost |= from != observed.cudaHosts.end() && to != observed.cudaHosts.end() &&
                 from->second != to->second;
  };
  const auto& componentLayout = mode.at(component);
  const auto& stages = componentLayout.at("stages");
  for (const auto& stage : stages) {
    for (const auto& role : stage) {
      const auto roleName = role.get<std::string>();
      const auto provider = placement.at(roleName).get<std::string>();
      const auto& report = actual.at(provider);
      require(wanted.insert(provider).second && report.at("role") == role &&
              report.at("planDigest") == receipt.at("plan_digest"),
              "selected Provider binding: " + phase);
      (void)sessionFor(observed.traces.at(provider), roleName);
      if (componentLayout.contains("single_gpu_layout")) {
        const auto& expected = componentLayout.at("ordered_entries");
        require(component == std::string_view("dit") && stages.size() == 1 &&
                stage.size() == 1 && expected.is_array() && expected.size() >= 2,
                "invalid local DiT layout");
        require(report.at("completedEntries") == expected,
                "local DiT entry order or coverage differs: " + phase);
      }
    }
    if (stage.size() == 2) {
      for (std::size_t rank = 0; rank < 2; ++rank) {
        const auto sender = stage.at(rank).get<std::string>();
        const auto receiver = stage.at(1 - rank).get<std::string>();
        require(hasTransfer(sender, receiver),
                "missing paired rank dependency: " + phase + "/" + sender);
        noteCrossHost(sender, receiver);
      }
    }
  }
  if (checkPipeline && stages.size() == 2) {
    bool handoff = false;
    for (const auto& sender : stages.at(0)) {
      for (const auto& receiver : stages.at(1)) {
        const auto from = sender.get<std::string>();
        const auto to = receiver.get<std::string>();
        if (hasTransfer(from, to)) {
          handoff = true;
          noteCrossHost(from, to);
        }
      }
    }
    require(handoff, "missing paired pipeline dependency: " + phase);
  }
  if (checkPipeline && requireCrossHost && component == std::string_view("dit") &&
      !observed.cudaHosts.empty()) {
    require(crossHost, "missing cross-physical CUDA dependency: " + phase);
  }
  require(wanted.size() == actual.size(), "unexpected Provider completion: " + phase);
  observed.requests.erase(id);
}

class ClipVerifier
{
public:
  ClipVerifier(fs::path path, NativeJson manifest, std::size_t byteLimit = MIB)
    : m_path(std::move(path))
    , m_manifest(std::move(manifest))
    , m_byteLimit(byteLimit)
  {
  }

  std::vector<float>
  tensor(const std::string& phase, const std::string& name,
         const std::vector<std::int64_t>& shape, const std::vector<double>& expected,
         double absolute, double relative, const NativeJson& binding)
  {
    const auto& entry = m_manifest.at("fixture_trace").at(m_index);
    const auto filename = "trace-" + std::to_string(m_index++) + ".bundle";
    const auto wire = readFile(m_path / filename, std::min(512 * MIB, m_byteLimit - m_total));
    m_total += wire.size();
    require(entry.size() == 3 + binding.size() && entry.at("phase") == phase &&
            entry.at("file") == filename && entry.at("digest") == nativePlanningDigest(wire),
            "invalid trace receipt: " + phase);
    for (const auto& [key, value] : binding.items())
      require(entry.at(key) == value, "trace context mismatch: " + phase);
    const std::vector<std::uint8_t> payload(wire.begin(), wire.end());
    const auto decoded = decodeTensorBundleViews(payload);
    require(decoded.size() == 1 && decoded[0].name == name &&
            decoded[0].elementType == TensorElementType::Float32 && decoded[0].shape == shape &&
            decoded[0].payload.size() == expected.size() * sizeof(float),
            "invalid trace tensor: " + phase);
    std::vector<float> actual(expected.size());
    std::memcpy(actual.data(), decoded[0].payload.data(), decoded[0].payload.size());
    double maximum = 0;
    std::size_t failures = 0;
    for (std::size_t i = 0; i < expected.size(); ++i) {
      const auto error = std::abs(actual[i] - expected[i]);
      if (!std::isfinite(actual[i]) || !std::isfinite(expected[i]))
        throw std::runtime_error("nonfinite tensor value: " + phase + "/" + std::to_string(i));
      if (error > absolute + relative * std::abs(expected[i])) {
        ++failures;
        if (m_firstNumericalFailure.empty())
          m_firstNumericalFailure = phase + "/" + std::to_string(i);
      }
      maximum = std::max(maximum, error);
    }
    std::cout << phase << " max_abs=" << maximum << " cells=" << actual.size()
              << " out_of_tolerance=" << failures << '\n';
    return actual;
  }

  void
  requireNumericalMatch() const
  {
    require(m_firstNumericalFailure.empty(),
            "FP32 value differs from the independent oracle: " + m_firstNumericalFailure);
  }

  void
  frames(const std::vector<double>& expected,
         const std::array<std::int64_t, 3>& geometry = {9, 32, 32}, std::int64_t fps = 16,
         bool float32Conversion = false) const
  {
    require(m_manifest.at("fixture_trace").size() == m_index &&
            m_manifest.at("schema") == "ndnsf-di-wan-rgb24-v1" &&
            m_manifest.at("file") == "frames.rgb24" && m_manifest.at("format") == "rgb24" &&
            m_manifest.at("frames") == geometry[0] && m_manifest.at("height") == geometry[1] &&
            m_manifest.at("width") == geometry[2] && m_manifest.at("first_pts") == 0 &&
            m_manifest.at("ticks_per_frame") == 1 &&
            m_manifest.at("time_base") == NativeJson::array({1, fps}), "RGB frame manifest");
    const auto wire = readFile(m_path / "frames.rgb24", expected.size());
    require(wire.size() == expected.size() && m_manifest.at("bytes") == wire.size() &&
            m_manifest.at("digest") == nativePlanningDigest(wire), "RGB file binding");
    const auto pixels = expected.size() / 3;
    for (std::size_t i = 0; i < pixels; ++i) {
      for (std::size_t c = 0; c < 3; ++c) {
        unsigned char value;
        if (float32Conversion) {
          const float sample = static_cast<float>(expected[c * pixels + i]);
          const float normalized = (std::clamp(sample, -1.0f, 1.0f) + 1.0f) * 0.5f;
          value = static_cast<unsigned char>(normalized * 255.0f);
        }
        else {
          const auto sample = (std::clamp(expected[c * pixels + i], -1.0, 1.0) + 1) * 127.5;
          value = static_cast<unsigned char>(sample);
        }
        require(static_cast<unsigned char>(wire[3 * i + c]) == value,
                "RGB24 byte differs from the verified tensor: " + std::to_string(3 * i + c));
      }
    }
  }

private:
  fs::path m_path;
  NativeJson m_manifest;
  std::size_t m_index = 0;
  std::size_t m_total = 0;
  std::size_t m_byteLimit;
  std::string m_firstNumericalFailure;
};

std::size_t
referenceTensorBytes(const std::vector<std::int64_t>& shape)
{
  require(!shape.empty() && shape.size() <= 5, "reference tensor rank");
  std::size_t size = sizeof(float);
  for (const auto extent : shape) {
    require(extent > 0 && static_cast<std::uint64_t>(extent) <= 512 * MIB / size,
            "reference tensor byte bound");
    size *= static_cast<std::size_t>(extent);
  }
  return size;
}

std::vector<double>
referenceValues(const NativeJson& row, const fs::path& root)
{
  require(row.at("dtype") == "float32", "reference tensor dtype");
  const auto shape = row.at("shape").get<std::vector<std::int64_t>>();
  const auto wire = readFile(root / row.at("file").get<std::string>(), referenceTensorBytes(shape));
  require(wire.size() == referenceTensorBytes(shape) &&
          row.at("digest") == nativePlanningDigest(wire), "reference tensor identity");
  std::vector<double> result(wire.size() / sizeof(float));
  for (std::size_t i = 0; i < result.size(); ++i) {
    float value;
    std::memcpy(&value, wire.data() + i * sizeof(float), sizeof(float));
    require(std::isfinite(value), "nonfinite reference tensor");
    result[i] = value;
  }
  return result;
}

DeploymentEvidence
readExternalCudaDeployment(const fs::path& root, const NativeJson& state,
                           const NativeJson& config, std::size_t logByteLimit,
                           std::size_t statisticsByteLimit, bool requireCrossNodeEdge = true,
                           std::size_t gpuProviders = 2)
{
  const auto closeout = readJson(root / "closeout.json");
  const auto& window = state.at("service_window");
  const auto& scheduler = closeout.at("scheduler");
  require(state.at("schema") == "ndnsf-di-host-operation-v1" &&
          state.at("status") == "STOPPED" && state.at("execution") == "COMPLETE" &&
          state.at("failure").is_null() && closeout.at("actor_cleanup") == "ZERO" &&
          closeout.at("execution") == "COMPLETE" && closeout.at("failure").is_null() &&
          scheduler.at("terminal") == true && scheduler.at("state") == "COMPLETED" &&
          scheduler.at("exit_code") == "0:0" && scheduler.at("job_id") == state.at("job_id") &&
          closeout.at("boot_id") == state.at("boot_id") &&
          state.at("deployment_id") == config.at("deployment_id") &&
          state.at("configuration_sha256") == nativePlanningDigest(nativeCanonicalJson(config)).substr(7),
          "unbound CUDA batch closeout");
  const auto checkBinding = [&](const NativeJson& value) {
    for (const auto* key : {"job_id", "boot_id", "configuration_sha256", "release_sha256"}) {
      require(value.at(key) == state.at(key), "unbound external CUDA evidence");
    }
  };
  checkBinding(window);
  checkBinding(closeout.at("job_reference"));
  const auto boot = state.at("boot_id").get<std::string>();
  const auto digest = state.at("configuration_sha256").get<std::string>();
  oracle::validateDeploymentGroups(state, boot, digest, false);
  for (const auto& node : config.at("nodes")) {
    const auto id = node.at("id").get<std::string>();
    const auto audit = oracle::readPrivateJson(root / "nodes" / id / "host-audit-final.json");
    checkBinding(audit);
    require(audit.at("schema") == "ndnsf-di-host-node-audit-v1" && audit.at("node_id") == id &&
            audit.at("status") == "ZERO" && audit.at("cleanup_scope") == "HOST_UID_JOB" &&
            audit.at("processes") == NativeJson::array() && audit.at("errors") == NativeJson::array() &&
            oracle::matchesHost(node.at("host"), audit.at("host")) &&
            oracle::matchesJob(audit.at("auditor_cgroup"), audit.at("job_id"),
                               audit.at("auditor_step_id")),
            "external CUDA node cleanup: " + id);
  }

  DeploymentEvidence observed;
  std::set<std::string> hosts, devices;
  for (const auto& actor : config.at("actors")) {
    if (actor.at("kind") != "provider" || actor.value("external", false)) continue;
    const auto id = actor.at("id").get<std::string>();
    const auto provider = actor.at("identity").get<std::string>();
    const auto receipt = oracle::readPrivateJson(root / (id + "-receipt.json"));
    checkBinding(receipt);
    require(receipt.at("role_id") == id && receipt.at("role_kind") == "provider" &&
            receipt.at("node_id") == actor.at("node") && receipt.at("status") == "STOPPED" &&
            receipt.at("failure").is_null() && receipt.at("execution") == "SERVICE_STOPPED",
            "CUDA batch Provider closeout");
    oracle::validateDeploymentGroups(receipt, boot, digest, false);
    const auto uuid = oracle::validateGpuAdmission(root, state, config, actor, receipt);
    require(uuid.size() == 1 && devices.insert(uuid.front()).second,
            "CUDA batch must use distinct GPUs");
    const auto host = receipt.at("host").get<std::string>();
    hosts.insert(host);
    if (requireCrossNodeEdge) observed.cudaHosts.emplace(provider, host);
    const auto& launches = receipt.at("launches");
    const auto launch = std::find_if(launches.begin(), launches.end(),
                                    [&] (const auto& row) { return row.at("id") == id; });
    require(launch != launches.end() && launch->at("native_identity") == provider,
            "CUDA batch Provider launch binding");
    readProviderStatistics(observed, root / (id + "-statistics.jsonl"), provider, *launch,
                           statisticsByteLimit, uuid.front(), receipt.at("gpu_visibility").get<std::string>());
    observed.traces.emplace(provider,
      readProviderTrace(providerLogPath(state, config, actor, root, root), ndn::Name(provider),
                         logByteLimit, true, true));
  }
  require(devices.size() == gpuProviders, "external CUDA deployment Provider count");
  require(!requireCrossNodeEdge || hosts.size() >= 2,
          "external CUDA deployment requires multiple physical hosts");
  return observed;
}

void
readExternalCpuProvider(DeploymentEvidence& observed, const fs::path& root,
                        const NativeJson& externalActor, const NativeJson& requester,
                        std::size_t logByteLimit, std::size_t statisticsByteLimit)
{
  const auto state = oracle::readPrivateJson(root / "operation.json");
  const auto config = oracle::readPrivateJson(root / "configuration.json");
  const auto& boot = state.at("boot_id").get<std::string>();
  const auto digest = nativePlanningDigest(nativeCanonicalJson(config)).substr(7);
  const auto& id = externalActor.at("id");
  const auto provider = externalActor.at("identity").get<std::string>();
  require(config.at("platform").at("kind") == "host" &&
          state.at("schema") == "ndnsf-di-host-operation-v1" &&
          state.at("status") == "STOPPED" && !state.at("needs_closeout").get<bool>() &&
          state.value("failure", NativeJson(nullptr)).is_null() &&
          state.at("configuration_sha256") == digest &&
          state.at("deployment_id") == config.at("deployment_id") &&
          state.at("requester").at("completion") == "EXITED" &&
          state.at("requester").at("exit_code") == 0 && config.at("requester") == requester,
          "workstation run or Requester configuration binding");
  const auto launched = oracle::validateDeploymentGroups(state, boot, digest, false);
  const auto localCpu = std::find_if(config.at("actors").begin(), config.at("actors").end(),
    [&](const auto& actor) { return actor.at("id") == id; });
  require(localCpu != config.at("actors").end() && localCpu->at("kind") == "provider" &&
          localCpu->at("identity") == provider && !localCpu->at("external").template get<bool>() &&
          localCpu->at("resources").at("gpu_devices").empty() &&
          localCpu->at("parameters").at("offer-backend") == "onnxruntime-cpu" &&
          launched.count(id.get<std::string>()) == 1,
          "workstation CPU Provider placement binding");
  const auto& launches = state.at("launches");
  const auto launch = std::find_if(launches.begin(), launches.end(),
    [&](const auto& row) { return row.at("id") == id; });
  require(launch != launches.end() && launch->at("kind") == "provider" &&
          launch->at("native_identity") == provider, "workstation CPU Provider launch binding");
  const auto actorId = id.get<std::string>();
  auto statistics = root / (actorId + "-statistics.jsonl");
  const auto& parameters = localCpu->at("parameters");
  if (parameters.contains("statistics-file")) {
    statistics = parameters.at("statistics-file").get<std::string>();
  }
  readProviderStatistics(observed, statistics, provider, *launch, statisticsByteLimit, "", "", true);
  observed.traces.emplace(provider, readProviderTrace(root / (actorId + ".log"),
    ndn::Name(provider), logByteLimit, false));
}

/** Match the Requester draw to a separately recorded binding and actual ORT calls. */
struct SampledVideo
{
  std::map<std::string, NativeJson> draws;
  std::map<std::string, NativeJson> bindings;
  std::map<std::string, NativeJson> first;

  void
  read(const fs::path& path, std::size_t expected);

  void
  verify(const std::string& phase, const NativeJson& receipt, const NativeJson& fixtureInput,
         DeploymentEvidence& observed, bool requireCrossHost = false);

  void
  finish() const
  {
    require(first.size() == 3 &&
            std::count_if(first.begin(), first.end(), [](const auto& entry) {
              return entry.second.at("purpose") == "control";
            }) == 2, "expected one sampled component and two controls");
  }
};

void
validateCheckpoint(const fs::path& operation, const fs::path& referenceFile,
                   const fs::path& workloadFile, const fs::path& initialFile, bool conditioned,
                   const fs::path& externalRequesterFile)
{
  static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
  const std::uint16_t endian = 1;
  require(*reinterpret_cast<const std::uint8_t*>(&endian) == 1, "reference needs little-endian FP32");
  const auto reference = readJson(referenceFile);
  const auto workloadWire = readFile(workloadFile);
  const auto workload = nativeParseJson(workloadWire);
  const auto* schema = conditioned ? "ndnsf-di-wan22-conditioned-trajectory-reference-v1" :
                                     "ndnsf-di-wan22-trajectory-reference-v1";
  require(reference.at("schema") == schema &&
          workload.at("schema") == "ndnsf-di-wan-checkpoint-workload-v1" &&
          reference.at("generation") == workload.at("generation"), "checkpoint reference workload");
  if (conditioned) {
    require(reference.at("provenance").at("workload_digest") == nativePlanningDigest(workloadWire),
            "conditioned reference workload digest differs");
  }
  require(reference.at("absolute_tolerance") == 2e-4 &&
          reference.at("relative_tolerance") == 2e-4, "checkpoint reference criterion");
  const auto& generation = reference.at("generation");
  const auto shape = generation.at("latent_shape").get<std::array<std::int64_t, 4>>();
  const bool compactGeometry = shape[2] >= 2 && shape[2] <= 20 && shape[2] % 2 == 0 &&
                               shape[3] >= 2 && shape[3] <= 20 && shape[3] % 2 == 0;
  const bool qualityGeometry = shape[1] == 7 &&
    ((shape[2] == 22 && shape[3] == 40) || (shape[2] == 44 && shape[3] == 80));
  require(shape[0] == 48 && shape[1] > 0 && shape[1] <= 91 &&
          (compactGeometry || qualityGeometry) &&
          generation.at("vae_spatial_stride") == 16 && generation.at("text_width") == 4096 &&
          generation.at("frames_per_second") == 24 && generation.at("shift") == 5 &&
          generation.at("guidance") == 5, "checkpoint geometry or sampler profile");
  const auto steps = generation.at("steps").get<std::size_t>();
  require(steps > 0 && steps <= 50 && reference.at("tensors").size() == 3 + 3 * steps,
          "incomplete checkpoint reference trajectory");
  const std::vector<std::int64_t> latentShape{1, shape[0], shape[1], shape[2], shape[3]};
  const auto& initial = reference.at("initial");
  const auto initialWire = readFile(initialFile, referenceTensorBytes(latentShape));
  require(initialWire.size() == referenceTensorBytes(latentShape) &&
          initial.at("shape") == latentShape && initial.at("bytes") == initialWire.size() &&
          initial.at("seed") == generation.at("seed") && initial.at("dtype") == "float32" &&
          initial.at("byte_order") == "little" &&
          initial.at("digest") == nativePlanningDigest(initialWire), "frozen initial input binding");
  std::vector<float> latent(initialWire.size() / sizeof(float));
  std::memcpy(latent.data(), initialWire.data(), initialWire.size());
  require(std::all_of(latent.begin(), latent.end(), [] (float value) { return std::isfinite(value); }),
          "nonfinite frozen initial input");
  const auto state = readJson(operation);
  const auto root = operation.parent_path();
  const auto config = readJson(root / "configuration.json");
  const bool slurm = config.at("platform").at("kind") == "slurm-apptainer";
  require(slurm ? operation.filename() == "allocation.json" :
          fs::equivalent(root, state.at("evidence_root").get<std::string>()),
          "unexpected operation evidence root");
  const bool external = !externalRequesterFile.empty();
  const auto externalReceipt = external ? readJson(externalRequesterFile) : NativeJson();
  const auto layout = workload.at("mode").get<std::string>();
  const auto& actors = config.at("actors");
  const auto cpu = std::find_if(actors.begin(), actors.end(), [](const auto& actor) {
    return actor.at("kind") == "provider" && actor.value("external", false);
  });
  const bool mixedExternal = external && cpu != actors.end();
  const auto gpuProviders = (layout == "pp-tp" || layout == "tp-pp") ? 3 :
                            layout == "single" ? 1 : 2;
  if (external) {
    // A single-card mixed run has one workstation CPU UMT5 Provider and one
    // Tiger CUDA Provider; the other accepted layouts keep their old counts.
    require(slurm && config.at("requester").empty() &&
            (layout == "pp" || (mixedExternal &&
              (layout == "single" || layout == "tp" || layout == "pp-tp" ||
               layout == "tp-pp"))),
            "unsupported external checkpoint layout");
    if (layout == "single") {
      const auto& allocation = config.at("platform").at("slurm");
      require(config.at("nodes").size() == 1 && allocation.at("nodes") == 1 &&
              allocation.at("gpu").at("count") == 1,
              "external single checkpoint requires one allocated GPU on one node");
    }
    for (const auto* key : {"job_id", "boot_id", "configuration_sha256", "release_sha256"}) {
      require(externalReceipt.at(key) == state.at(key), "unbound external Requester");
    }
    const auto& requesterIdentity = externalReceipt.at("requester").at("core").at("requester_identity");
    require(std::count_if(config.at("actors").begin(), config.at("actors").end(),
      [&](const auto& actor) {
        return actor.at("kind") == "requester" && actor.value("external", false) &&
               actor.at("identity") == requesterIdentity;
      }) == 1, "external Requester identity");
  }
  const auto& requester = external ? externalReceipt.at("requester") : config.at("requester");
  require(requester.at("test_only") == true && requester.at("test_wan_fixture_trace") == true,
          "checkpoint trace profile");
  const auto& options = requester.at("wan_generation");
  for (const auto& [key, value] : generation.items()) {
    auto actual = options.at(key);
    if (external && key == "tokenizer") {
      // The reference host mounts the same tokenizer under a different path.
      actual.at("file") = value.at("file");
    }
    require(actual == value, "checkpoint generation option: " + key);
  }
  const auto deployment = state.at("deployment_id").get<std::string>();
  const bool sampled = slurm && !external && requester.contains("request") &&
                       requester.at("request").contains("sampling");
  const bool sameNode = sampled && workload.value("topology", "") == "TIGER_SINGLE_HOST";
  require(!sameNode || config.at("nodes").size() == 1, "expected one Slurm node");
  require((external || sampled) ? options.at("generation_id") == "wan-video-" + layout :
          deployment == "wan-video-" + layout, "checkpoint layout binding");
  const auto storageLimit = config.at("storage").at("max_bytes").get<std::size_t>();
  require(storageLimit > 0 &&
          (slurm || state.at("storage_bytes").get<std::size_t>() <= storageLimit),
          "checkpoint evidence exceeds deployment storage budget");
  // One readiness record, two text requests, two requests per denoising step,
  // and one decode. Keep the file budget tied to the frozen trajectory.
  const auto statisticsLimit = std::min(storageLimit,
    (4 + 2 * steps) * (MAX_EVIDENCE_ROW_BYTES + 1));
  auto observed = external ?
    readExternalCudaDeployment(root, state, config, storageLimit, statisticsLimit,
                               layout != "single", gpuProviders) :
    readDeployment(state, config, root, storageLimit, statisticsLimit, !sameNode);
  const auto& mode = workload.at("modes").at(layout);
  SampledVideo collection;
  if (sampled) {
    require(!requester.contains("fixed_placement"), "ambiguous checkpoint placement");
    const auto actor = std::find_if(actors.begin(), actors.end(), [](const auto& row) {
      return row.at("kind") == "requester";
    });
    require(actor != actors.end(), "missing sampled Requester");
    const auto runtime = root / "actors" / actor->at("id").get<std::string>() / "runtime" / deployment;
    const auto log = providerLogPath(state, config, *actor, runtime, root);
    require(fs::file_size(log) <= storageLimit, "Requester log exceeds evidence budget");
    collection.read(log, 3 + 2 * steps);
  }
  const auto& placement = sampled ? NativeJson::object() :
                                    requester.at("fixed_placement").at("role_providers");
  if (mixedExternal) {
    require(reference.at("provenance").at("umt5_device") == "cpu" &&
            reference.at("provenance").contains("cuda_adaptation"),
            "workstation CPU UMT5 requires a mixed independent reference");
    const auto& identity = cpu->at("identity");
    const auto& stages = mode.at("umt5").at("stages");
    require(stages.size() == 1 && stages.front().size() == 1 &&
            placement.at(stages.front().front().get<std::string>()) == identity &&
            std::count_if(placement.begin(), placement.end(),
                          [&](const auto& provider) { return provider == identity; }) == 1,
            "external CPU Provider must own only the single UMT5 role");
    const auto& prefixes = state.at("service_window").at("requester_edge").at("prefixes");
    require(std::find(prefixes.begin(), prefixes.end(), identity) != prefixes.end(),
            "workstation CPU Provider route was not verified");
    const auto path = externalReceipt.at("workstation_evidence").get<std::string>();
    readExternalCpuProvider(observed, externalRequesterFile.parent_path() / path, *cpu,
                            requester, storageLimit, statisticsLimit);
  }
  const fs::path clip = options.at("output_directory").get<std::string>();
  const auto manifestWire = readFile(clip / "manifest.json");
  const auto manifest = nativeParseJson(manifestWire);
  if (conditioned) {
    require(reference.at("native_clip_manifest_digest") == nativePlanningDigest(manifestWire),
            "conditioned reference clip manifest digest differs");
  }
  require(manifest.at("initial_latent_digest") == initial.at("digest"), "initial latent seed binding");
  const auto& receipts = manifest.at("children");
  require(receipts.size() == 3 + 2 * steps && observed.requests.size() == receipts.size(),
          "missing or surplus checkpoint child requests");
  std::size_t child = 0, point = 0;
  const auto bindChild = [&] (const std::string& phase, const std::string& digest) {
    const auto& receipt = receipts.at(child++);
    require(receipt.at("phase") == phase && receipt.at("input_digest") == digest,
            "checkpoint child input: " + phase);
    if (external) {
      const auto* component = phase.compare(0, 5, "text/") == 0 ? "umt5" :
                              phase == "decode" ? "vae" : "dit";
      const auto& model = externalReceipt.at("model_roots").at(component);
      for (const auto& [provider, row] :
           observed.requests.at(receipt.at("request_id").get<std::string>())) {
        require(row.at("modelDigest") == model, "external model binding: " + phase + "/" + provider);
      }
    }
    if (sampled)
      collection.verify(phase, receipt, workload, observed, !sameNode);
    else
      verifyRoles(phase, receipt, mode, placement, observed, external);
    return NativeJson{{"request_id", receipt.at("request_id")},
                      {"plan_digest", receipt.at("plan_digest")}};
  };
  ClipVerifier verifier(clip, manifest, 2ULL << 30);
  const auto check = [&] (const std::string& phase, const std::string& name,
                          const std::vector<std::int64_t>& expectedShape, const NativeJson& binding) {
    const auto& row = reference.at("tensors").at(point++);
    require(row.at("phase") == phase && row.at("name") == name && row.at("shape") == expectedShape,
            "checkpoint reference phase or shape: " + phase);
    return verifier.tensor(phase, name, expectedShape, referenceValues(row, referenceFile.parent_path()),
                            2e-4, 2e-4, binding);
  };
  const std::array<std::string, 2> branches{"positive", "negative"};
  std::array<std::int64_t, 2> valid{};
  std::array<std::vector<float>, 2> contexts;
  for (std::size_t branch = 0; branch < branches.size(); ++branch) {
    const auto& prompt = reference.at(branches[branch] + "_tokens");
    const auto ids = prompt.at("ids").get<std::vector<std::int64_t>>();
    valid[branch] = prompt.at("valid_tokens").get<std::int64_t>();
    require(ids.size() == 512 && valid[branch] > 0 && valid[branch] <= 512 &&
            ids.at(valid[branch] - 1) == 1, "checkpoint text input");
    std::vector<std::uint8_t> mask(512, 0);
    std::fill_n(mask.begin(), valid[branch], 1);
    const auto phase = "text/" + branches[branch];
    const auto binding = bindChild(phase, inputDigest({
      {"token-ids", TensorElementType::Int64, {1, 512}, bytes<std::int64_t>(ids)},
      {"key-mask", TensorElementType::Bool, {1, 512}, mask}}));
    contexts[branch] = check(phase, "text-context", {1, valid[branch], 4096}, binding);
  }
  const auto videoTokens = shape[1] * (shape[2] / 2) * (shape[3] / 2);
  const auto padded = generation.at("padded_video_tokens").get<std::int64_t>();
  require(padded == (videoTokens + 127) / 128 * 128, "checkpoint video padding");
  std::vector<std::uint8_t> mask(padded, 0);
  std::fill_n(mask.begin(), videoTokens, 1);
  for (std::size_t step = 0; step < steps; ++step) {
    const auto& row = reference.at("tensors").at(point + 2);
    const std::array<std::int64_t, 1> timestep{row.at("timestep").get<std::int64_t>()};
    for (std::size_t branch = 0; branch < branches.size(); ++branch) {
      const auto phase = "denoise/" + std::to_string(step) + "/" + branches[branch];
      // The Requester relays the observed UMT5 context in a separate DiT request.
      const auto binding = bindChild(phase, inputDigest({
        {"latent", TensorElementType::Float32, latentShape, bytes<float>(latent)},
        {"context", TensorElementType::Float32, {1, valid[branch], 4096}, bytes<float>(contexts[branch])},
        {"timestep", TensorElementType::Int64, {1}, bytes<std::int64_t>(timestep)},
        {"video-valid", TensorElementType::Bool, {1, 1, 1, padded}, mask}}));
      (void)check(phase, "prediction", latentShape, binding);
    }
    latent = check("latent/" + std::to_string(step), "latent", latentShape,
      {{"timestep", row.at("timestep")}, {"predictor_order", row.at("predictor_order")},
       {"corrector_order", row.at("corrector_order")}});
  }
  const auto binding = bindChild("decode", inputDigest({
    {"latent-clip", TensorElementType::Float32, latentShape, bytes<float>(latent)}}));
  const std::array<std::int64_t, 3> geometry{4 * (shape[1] - 1) + 1, shape[2] * 16, shape[3] * 16};
  const auto rgb = check("decode", "rgb", {1, 3, geometry[0], geometry[1], geometry[2]}, binding);
  require(std::all_of(rgb.begin(), rgb.end(), [] (float value) { return value >= -1 && value <= 1; }),
          "checkpoint RGB output is not clamped");
  verifier.frames(std::vector<double>(rgb.begin(), rgb.end()), geometry, 24, true);
  require(point == reference.at("tensors").size() && child == receipts.size() &&
          observed.requests.empty(), "unmatched checkpoint trajectory records");
  if (sampled) collection.finish();
  verifier.requireNumericalMatch();
  std::cout << deployment << " checkpoint " << (conditioned ? "same-input " : "")
            << "trajectory verified, boot=" << state.at("boot_id") << '\n';
}

template<typename CheckRoles>
void
validateFixtureClip(const fs::path& clip, const NativeJson& fixtureInput,
                    const CheckRoles& checkRoles, bool providerLoop = false)
{
  const auto redBias = fixtureInput.value("decoder_red_bias", 0.0);
  require(redBias == 0.0 || redBias == -0.25, "unknown fixture decoder weights");
  const auto reference = fixture::referenceWanVideo(0.25, redBias);
  const auto manifest = readJson(clip / "manifest.json");
  ClipVerifier verifier(clip, manifest);
  const auto& receipts = manifest.at("children");
  require(receipts.size() == (providerLoop ? 4 : 9), "missing or surplus child requests");
  std::set<std::string> seenRequests;
  std::size_t child = 0;
  const auto bindChild = [&] (const std::string& phase, const std::string& input) {
    const auto& receipt = receipts.at(child++);
    require(receipt.at("phase") == phase && receipt.at("input_digest") == input,
            "child input binding: " + phase);
    const auto requestId = receipt.at("request_id").get<std::string>();
    require(!requestId.empty() && seenRequests.insert(requestId).second,
            "missing or duplicate child request identity");
    checkRoles(phase, receipt);
    return NativeJson{{"request_id", receipt.at("request_id")},
                      {"plan_digest", receipt.at("plan_digest")}};
  };

  const auto initial = bytes<float>(reference.initialLatent);
  require(manifest.at("initial_latent_digest") == nativePlanningDigest(initial.data(), initial.size()),
          "initial latent seed binding");
  std::vector<float> latent = reference.initialLatent;
  const std::vector<std::int64_t> latentShape{1, 2, 3, 4, 4};
  const std::array<std::string, 2> branches{"positive", "negative"};
  const std::array<std::int64_t, 2> valid{3, 1};
  const std::array<std::array<std::int64_t, 3>, 2> tokens{{{2, 0, 1}, {1, 0, 0}}};
  std::array<std::vector<float>, 2> contexts;
  for (std::size_t branch = 0; branch < branches.size(); ++branch) {
    std::array<std::uint8_t, 3> mask{};
    std::fill_n(mask.begin(), valid[branch], 1);
    const auto phase = "text/" + branches[branch];
    const auto binding = bindChild(phase, inputDigest({
      {"token-ids", TensorElementType::Int64, {1, 3}, bytes<std::int64_t>(tokens[branch])},
      {"key-mask", TensorElementType::Bool, {1, 3}, mask}}));
    contexts[branch] = verifier.tensor(phase, "text-context", {1, valid[branch], 2},
                                      reference.textContexts[branch], 2e-6, 0, binding);
  }
  constexpr std::array<int, 3> predictor{1, 2, 1}, corrector{0, 1, 2};
  std::array<std::uint8_t, 12> keyMask;
  keyMask.fill(1);
  if (providerLoop) {
    const std::array<std::int64_t, 1> timestep{reference.steps.front().timestep};
    const auto binding = bindChild("denoise/all", inputDigest({
      {"latent", TensorElementType::Float32, latentShape, bytes<float>(latent)},
      {"context", TensorElementType::Float32, {1, valid[0], 2}, bytes<float>(contexts[0])},
      {"context-negative", TensorElementType::Float32, {1, valid[1], 2},
       bytes<float>(contexts[1])},
      {"timestep", TensorElementType::Int64, {1}, bytes<std::int64_t>(timestep)},
      {"video-valid", TensorElementType::Bool, {1, 1, 1, 12}, keyMask}}));
    latent = verifier.tensor("denoise/all", "latent", latentShape, reference.steps.back().latent,
                             2e-6, 2e-6, binding);
  }
  else {
    for (std::size_t index = 0; index < reference.steps.size(); ++index) {
      const auto& step = reference.steps[index];
      const std::array<std::int64_t, 1> timestep{step.timestep};
      for (std::size_t branch = 0; branch < branches.size(); ++branch) {
        const auto phase = "denoise/" + std::to_string(index) + "/" + branches[branch];
        const auto binding = bindChild(phase, inputDigest({
          {"latent", TensorElementType::Float32, latentShape, bytes<float>(latent)},
          {"context", TensorElementType::Float32, {1, valid[branch], 2},
                       bytes<float>(contexts[branch])},
          {"timestep", TensorElementType::Int64, {1}, bytes<std::int64_t>(timestep)},
          {"video-valid", TensorElementType::Bool, {1, 1, 1, 12}, keyMask}}));
        verifier.tensor(phase, "prediction", latentShape, step.predictions[branch], 2e-6, 2e-6,
                        binding);
      }
      latent = verifier.tensor("latent/" + std::to_string(index), "latent", latentShape, step.latent,
                               2e-6, 2e-6, {{"timestep", step.timestep},
                                {"predictor_order", predictor[index]},
                                {"corrector_order", corrector[index]}});
    }
  }
  const auto binding = bindChild("decode", inputDigest({
    {"latent-clip", TensorElementType::Float32, latentShape, bytes<float>(latent)}}));
  verifier.tensor("decode", "rgb", {1, 3, 9, 32, 32}, reference.rgb, 1e-6, 0, binding);
  verifier.frames(reference.rgb);
  require(child == receipts.size(), "unmatched child receipts");
  verifier.requireNumericalMatch();
}

void
validateFixtureCudaBatch(const fs::path& batchFile)
{
  const auto batch = readJson(batchFile);
  const auto root = batchFile.parent_path();
  const auto state = readJson(root / "allocation.json");
  const auto config = readJson(root / "configuration.json");
  auto observed = readExternalCudaDeployment(root, state, config, 64 * MIB, 64 * MIB, false);
  require(batch.at("cases").size() == 3 && observed.requests.size() == 27,
          "CUDA batch requires three cases and 27 child requests");
  std::set<std::pair<std::string, double>> cases;
  std::map<double, std::string> decoders;
  for (const auto& sample : batch.at("cases")) {
    const auto fixtureInput = readJson(root / sample.at("fixture").get<std::string>());
    const auto requester = readJson(root / sample.at("requester").get<std::string>());
    const auto layout = sample.at("layout").get<std::string>();
    const auto bias = fixtureInput.value("decoder_red_bias", 0.0);
    require(cases.emplace(layout, bias).second, "duplicate CUDA batch case");
    const auto& mode = fixtureInput.at("modes").at(layout);
    const auto& placement = requester.at("fixed_placement").at("role_providers");
    const auto& modelRoots = sample.at("model_roots");
    const auto decoder = modelRoots.at("vae").get<std::string>();
    const auto decoderBinding = decoders.emplace(bias, decoder);
    require(decoderBinding.first->second == decoder, "original decoder identity changed by layout");
    validateFixtureClip(root / sample.at("clip").get<std::string>(), fixtureInput,
      [&](const std::string& phase, const NativeJson& receipt) {
        const auto component = phase.compare(0, 5, "text/") == 0 ? "umt5" :
                               phase == "decode" ? "vae" : "dit";
        for (const auto& [provider, row] :
             observed.requests.at(receipt.at("request_id").get<std::string>())) {
          require(row.at("modelDigest") == modelRoots.at(component),
                  "wrong admitted model for " + phase + "/" + provider);
        }
        verifyRoles(phase, receipt, mode, placement, observed, true);
      });
  }
  require(cases == std::set<std::pair<std::string, double>>{{"pp", -0.25}, {"pp", 0}, {"tp", 0}} &&
          observed.requests.empty() && decoders.at(0) != decoders.at(-0.25),
          "unmatched CUDA batch cases, weights or Provider requests");
  std::cout << "Wan CUDA batch pixels, trajectory, roles and execution verified\n";
}

void
validateExternalFixture(const fs::path& allocation, const fs::path& fixtureFile,
                        const fs::path& requesterFile)
{
  const auto state = oracle::readPrivateJson(allocation);
  const auto root = allocation.parent_path();
  const auto config = oracle::readPrivateJson(root / "configuration.json");
  const auto external = oracle::readPrivateJson(requesterFile);
  const auto& gpu = config.at("platform").at("slurm");
  require(allocation.filename() == "allocation.json" &&
          config.at("platform").at("kind") == "slurm-apptainer" &&
          config.at("requester").empty() && config.at("nodes").size() == 1 &&
          gpu.at("nodes") == 1 && gpu.at("gpu").at("count") == 1,
          "external fixture requires one allocated GPU on one node");
  for (const auto* key : {"job_id", "boot_id", "configuration_sha256", "release_sha256"})
    require(external.at(key) == state.at(key), "unbound external fixture Requester");

  const auto& requester = external.at("requester");
  const auto& identity = requester.at("core").at("requester_identity");
  const auto& actors = config.at("actors");
  const auto cpu = std::find_if(actors.begin(), actors.end(), [] (const auto& actor) {
    return actor.at("kind") == "provider" && actor.value("external", false);
  });
  require(cpu != actors.end() && std::count_if(actors.begin(), actors.end(), [&](const auto& actor) {
            return actor.at("kind") == "requester" && actor.value("external", false) &&
                   actor.at("identity") == identity;
          }) == 1, "external fixture placement");
  const auto& edge = state.at("service_window").at("requester_edge");
  const std::set<std::string> reversePrefixes{config.at("network").at("group").get<std::string>(),
    identity.get<std::string>(), cpu->at("identity").get<std::string>()};
  require(edge.at("node") == config.at("nodes").at(0).at("id") &&
          edge.at("face_id").get<std::uint64_t>() > 0 &&
          edge.at("prefixes").get<std::set<std::string>>() == reversePrefixes,
          "external fixture reverse routes");
  auto observed = readExternalCudaDeployment(root, state, config, 64 * MIB, 64 * MIB, false, 1);
  readExternalCpuProvider(observed,
    fs::path(external.at("workstation_evidence").get<std::string>()), *cpu, requester,
    64 * MIB, 64 * MIB);

  const auto fixture = readJson(fixtureFile);
  const auto& mode = fixture.at("modes").at("single");
  const auto& placement = requester.at("fixed_placement").at("role_providers");
  const auto& options = requester.at("wan_generation");
  require(requester.at("test_only") == true && requester.at("test_wan_fixture_trace") == true &&
          options.at("generation_id") == "wan-video-single" && observed.requests.size() == 9,
          "external fixture trace profile");
  for (const auto* key : {"latent_shape", "seed", "shift", "guidance", "text_width",
                          "padded_video_tokens", "steps", "positive_tokens", "negative_tokens"})
    require(options.at(key) == fixture.at(key), std::string("fixture input: ") + key);
  validateFixtureClip(fs::path(options.at("output_directory").get<std::string>()), fixture,
    [&](const auto& phase, const auto& receipt) {
      verifyRoles(phase, receipt, mode, placement, observed);
    });
  require(observed.requests.empty(), "unmatched external fixture requests");
  std::cout << "Wan workstation CPU and Tiger CUDA fixture verified\n";
}

void
SampledVideo::read(const fs::path& path, std::size_t expected)
{
  std::ifstream log(path);
  require(log.is_open(), "missing Wan sampling log");
  std::string line;
  while (std::getline(log, line)) {
    constexpr std::string_view DRAW = "NDNSF_DI_SAMPLING_DRAW requestId=";
    constexpr std::string_view BOUND = "NDNSF_DI_SAMPLING_BOUND requestId=";
    const auto pos = line.find(DRAW);
    const bool draw = pos != std::string::npos;
    const auto marker = draw ? pos : line.find(BOUND);
    if (marker == std::string::npos) continue;
    const auto begin = marker + (draw ? DRAW : BOUND).size();
    const auto end = line.find(' ', begin);
    require(end != std::string::npos && end > begin, "missing sampling request ID");
    const auto id = line.substr(begin, end - begin);
    if (draw) {
      const auto json = line.find(" receiptJson=", end);
      require(json != std::string::npos &&
              draws.emplace(id, nativeParseJson(line.substr(json + 13))).second,
              "missing or duplicate sampling receipt");
    }
    else {
      const auto candidate = line.find(" candidate=", end);
      const auto order = line.find(" order=", end);
      const auto roles = line.find(" roles=", end);
      require(candidate != std::string::npos && candidate + 11 < order &&
              order < roles && roles != std::string::npos, "malformed sampling binding");
      NativeJson binding = {{"digest", line.substr(candidate + 11, order - candidate - 11)},
                            {"order", nativeParseJson(line.substr(order + 7, roles - order - 7))},
                            {"roles", nativeParseJson(line.substr(roles + 7))}};
      require(bindings.emplace(id, std::move(binding)).second, "duplicate sampling binding");
    }
  }
  require(log.eof() && !log.bad() && draws.size() == expected && bindings.size() == expected,
          "incomplete Wan sampling log");
}

void
SampledVideo::verify(const std::string& phase, const NativeJson& receipt,
                     const NativeJson& fixtureInput, DeploymentEvidence& observed,
                     bool requireCrossHost)
{
  const auto id = receipt.at("request_id").get<std::string>();
  const std::string component = phase.compare(0, 5, "text/") == 0 ? "umt5" :
                                phase == "decode" ? "vae" : "dit";
  const auto& draw = draws.at(id);
  const auto& binding = bindings.at(id);
  const auto& action = draw.at("action");
  const auto [previous, fresh] = first.emplace(component, draw);
  require(draw.at("replay") == !fresh && previous->second.at("action") == action &&
          previous->second.at("pool_digest") == draw.at("pool_digest") &&
          draw.at("prepared_candidate") == binding.at("digest") &&
          action.at(2) == binding.at("digest"), "changed Wan action or component");
  require(draw.contains("probability") == (fresh && draw.at("purpose") != "control"),
          "Wan replay or fixed control has a draw probability");
  // The source fixture fixes role IDs and order for each supported shape.
  const auto& shape = action.at(0);
  require(shape == "Single" || shape == "PP" || shape == "TP", "unsupported video shape");
  const auto& mode = fixtureInput.at("modes").at(
    shape == "Single" ? "single" : shape == "PP" ? "pp" : "tp");
  if (shape == "Single")
    require(action.at(1) == NativeJson::array({1}), "invalid single-Provider degree");
  auto order = NativeJson::array();
  auto degrees = NativeJson::array();
  auto placement = NativeJson::object();
  const auto& layout = mode.at(component);
  if (layout.contains("candidate_digest"))
    require(layout.at("candidate_digest") == action.at(2), "unexpected Wan partition");
  for (const auto& stage : layout.at("stages")) {
    degrees.push_back(stage.size());
    for (const auto& role : stage) {
      placement[role.get<std::string>()] = action.at(3).at(order.size()).at(0);
      order.push_back(role);
    }
  }
  require(order == binding.at("order") && action.at(1) == degrees &&
          action.at(3).size() == order.size() && placement == binding.at("roles"),
          "Wan sampled assignment differs from the fixture");
  verifyRoles(phase, receipt, mode, placement, observed, true, requireCrossHost);
}

void
validate(const fs::path& operation, const fs::path& fixtureFile)
{
  const auto state = readJson(operation);
  const auto root = operation.parent_path();
  const auto config = readJson(root / "configuration.json");
  const bool slurm = config.at("platform").at("kind") == "slurm-apptainer";
  require(slurm ? operation.filename() == "allocation.json" :
          fs::equivalent(root, state.at("evidence_root").get<std::string>()),
          "unexpected operation evidence root");
  // A tiny diagnostic can use different devices in the same allocation node.
  // A checkpoint requires distinct nodes unless explicitly sampled on one host.
  auto observed = readDeployment(state, config, root, 64 * MIB, 8 * MIB, false);
  const auto& requester = config.at("requester");
  const auto& options = requester.at("wan_generation");
  const auto fixtureInput = readJson(fixtureFile);
  const std::string deployment = state.at("deployment_id");
  require(deployment.compare(0, 10, "wan-video-") == 0 &&
          requester.at("test_only") == true && requester.at("test_wan_fixture_trace") == true,
          "requester fixture profile");
  for (const auto* key : {"latent_shape", "seed", "shift", "guidance", "text_width",
                          "padded_video_tokens", "steps", "positive_tokens", "negative_tokens"})
    require(options.at(key) == fixtureInput.at(key), std::string("fixture input: ") + key);
  const bool sampled = requester.at("request").contains("sampling");
  SampledVideo collection;
  if (sampled) collection.read(root / "requester.log", 9);
  const fs::path clip = options.at("output_directory").get<std::string>();
  const bool providerLoop = options.value("single_request", false);
  require(observed.requests.size() == (providerLoop ? 4 : 9),
          "missing or surplus Provider requests");
  validateFixtureClip(clip, fixtureInput, [&](const auto& phase, const auto& receipt) {
    if (sampled)
      collection.verify(phase, receipt, fixtureInput, observed);
    else
      verifyRoles(phase, receipt, fixtureInput.at("modes").at(deployment.substr(10)),
                  requester.at("fixed_placement").at("role_providers"), observed);
  }, providerLoop);
  if (sampled) collection.finish();
  if (providerLoop) {
    const auto manifest = readJson(clip / "manifest.json");
    const auto appId = options.at("generation_id");
    require(manifest.at("request_id") == appId, "clip request identity");
    std::ifstream log(root / "requester.log");
    require(log.is_open(), "Provider loop Requester progress log missing");
    constexpr std::string_view prefix = "NATIVE_REQUEST_PROGRESS ";
    const auto total = options.at("steps").get<std::uint64_t>();
    auto completed = std::uint64_t{0};
    bool observedInFlight = false;
    bool terminal = false;
    std::string line;
    while (std::getline(log, line)) {
      if (line.compare(0, prefix.size(), prefix) != 0)
        continue;
      const auto row = nativeParseJson(line.substr(prefix.size()));
      require(!terminal && row.at("requestId") == appId && row.at("total") == total,
              "Provider loop progress identity, count, or terminal ordering");
      const auto phase = row.at("phase").get<std::string>();
      const auto next = row.at("completed").get<std::uint64_t>();
      require(next >= completed && next <= total, "Provider loop progress regressed");
      completed = next;
      observedInFlight |= phase == "EXECUTING" && completed > 0 && completed < total;
      if (row.at("boundary") == "wan-result") {
        require(phase == "SUCCEEDED" && completed == total, "Provider loop terminal failure");
        terminal = true;
      }
    }
    require(observedInFlight && terminal, "Provider loop live progress or terminal missing");
  }
  require(observed.requests.empty(), "unmatched Provider requests");
  std::cout << deployment << " verified, boot=" << state.at("boot_id") << '\n';
}

} // namespace

int
main(int argc, char** argv)
{
  if (argc == 3 && std::string_view(argv[1]) == "--fixture-cuda-batch") {
    try {
      validateFixtureCudaBatch(fs::absolute(argv[2]));
      return 0;
    }
    catch (const std::exception& error) {
      std::cerr << "Wan CUDA batch: " << error.what() << '\n';
      return 1;
    }
  }
  const bool external = argc == 11 && std::string_view(argv[9]) == "--external-requester";
  const bool checkpoint = argc == 9 || external;
  const bool conditioned = checkpoint && std::string_view(argv[3]) == "--conditioned-reference";
  if (checkpoint && std::string_view(argv[1]) == "--deployment-state" &&
      (conditioned || std::string_view(argv[3]) == "--reference") &&
      std::string_view(argv[5]) == "--workload" &&
      std::string_view(argv[7]) == "--initial-latent") {
    try {
      validateCheckpoint(fs::absolute(argv[2]), fs::absolute(argv[4]),
                          fs::absolute(argv[6]), fs::absolute(argv[8]), conditioned,
                          external ? fs::absolute(argv[10]) : fs::path{});
      return 0;
    }
    catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if (argc == 5 && std::string_view(argv[1]) == "--fixture-clip" &&
      std::string_view(argv[3]) == "--fixture") {
    try {
      validateFixtureClip(fs::absolute(argv[2]), readJson(argv[4]), [](const auto&, const auto&) {});
      std::cout << "Wan fixture pixels and trajectory verified\n";
      return 0;
    }
    catch (const std::exception& error) {
      std::cerr << "Wan fixture clip: " << error.what() << '\n';
      return 1;
    }
  }
  if (argc == 7 && std::string_view(argv[1]) == "--deployment-state" &&
      std::string_view(argv[3]) == "--fixture" && std::string_view(argv[5]) == "--external-requester") {
    try {
      validateExternalFixture(fs::absolute(argv[2]), fs::absolute(argv[4]), fs::absolute(argv[6]));
      return 0;
    }
    catch (const std::exception& error) {
      std::cerr << "Wan external fixture: " << error.what() << '\n';
      return 1;
    }
  }
  if (argc != 5 || std::string_view(argv[1]) != "--deployment-state" ||
      std::string_view(argv[3]) != "--fixture") {
    std::cerr << "usage: di-wan-video-oracle --deployment-state OPERATION --fixture FIXTURE "
                 "[--external-requester RECEIPT]\n"
                 "       di-wan-video-oracle --fixture-clip CLIP --fixture FIXTURE\n"
                 "       di-wan-video-oracle --fixture-cuda-batch BATCH\n"
                 "       di-wan-video-oracle --deployment-state OPERATION "
                 "(--reference | --conditioned-reference) REFERENCE "
                 "--workload WORKLOAD --initial-latent INPUT "
                 "[--external-requester RECEIPT]\n";
    return 2;
  }
  try {
    validate(fs::absolute(argv[2]), argv[4]);
    return 0;
  }
  catch (const std::exception& error) {
    std::cerr << "Wan video oracle: " << error.what() << '\n';
    return 1;
  }
}
