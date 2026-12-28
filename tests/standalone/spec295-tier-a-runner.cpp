#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeJointSplitPlacementCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-host-memory.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace ndnsf::di;

constexpr std::uint64_t kModelLayers = 28;
constexpr std::uint64_t kGiB = 1ULL << 30;
constexpr std::uint64_t kMiB = 1ULL << 20;
constexpr double kDefaultWireOverhead = 1.31;
constexpr double kSegmentPayloadBytes = 1200.0;
constexpr std::uint64_t kProfileMaxAssembled = 3392676128ULL;
constexpr std::uint64_t kProfileMaxSource = 985894912ULL;

struct ScenarioOptions
{
  std::string datasetPath;
  std::string calibrationPath;
  std::string outputPath;
  std::size_t limit = 0;
};

ScenarioOptions
parseArgs(int argc, char** argv)
{
  ScenarioOptions opts;
  for (int i = 1; i < argc; ++i) {
    const std::string arg(argv[i]);
    const auto next = [&]() -> std::string {
      if (i + 1 >= argc)
        throw std::invalid_argument("missing value for " + arg);
      return argv[++i];
    };
    if (arg == "--dataset")
      opts.datasetPath = next();
    else if (arg == "--calibration")
      opts.calibrationPath = next();
    else if (arg == "--output")
      opts.outputPath = next();
    else if (arg == "--limit")
      opts.limit = static_cast<std::size_t>(std::stoull(next()));
    else
      throw std::invalid_argument("unknown argument: " + arg);
  }
  if (opts.datasetPath.empty() || opts.calibrationPath.empty() || opts.outputPath.empty())
    throw std::invalid_argument(
      "usage: spec295-tier-a-runner --dataset PATH --calibration PATH --output PATH [--limit N]");
  return opts;
}

NativeJointLayerResourceProfile
qwen06bLayerProfile()
{
  NativeJointLayerResourceProfile profile;
  profile.totalLayers = kModelLayers;
  // Derived from qwen3-0.6b-int4 canonical weights (918.8 MB across 28 layers + emb/head).
  profile.weightBytesPerLayer = 26ULL * kMiB;
  profile.kvBytesPerTokenFullModel = 112ULL * 1024ULL;
  profile.activationBytesPerLayer = 1ULL * kMiB;
  profile.workspaceBytesPerLayer = 2ULL * kMiB;
  profile.transientBytesPerLayer = 1ULL * kMiB;
  profile.fixedBytes = 64ULL * kMiB;
  profile.embeddingBytes = 96ULL * kMiB;
  profile.headBytes = 96ULL * kMiB;
  profile.perStageOverheadBytes = 16ULL * kMiB;
  profile.hiddenBytes = 2048; // 1024 * fp16 / compact transport proxy
  profile.assemblyHeadroomFactor = 1.25;
  profile.validate();
  return profile;
}

double
parseAsymmetryRatio(const std::string& text)
{
  const auto colon = text.find(':');
  if (colon == std::string::npos)
    return 1.0;
  const double a = std::stod(text.substr(0, colon));
  const double b = std::stod(text.substr(colon + 1));
  if (a <= 0.0 || b <= 0.0)
    return 1.0;
  return std::max(a / b, b / a);
}

std::string
mapRateSource(const std::string& obsState)
{
  if (obsState == "complete")
    return "ACTIVE_PROBE_GOODPUT";
  if (obsState == "probe_span_goodput")
    return "PROBE_SPAN_GOODPUT";
  if (obsState == "data_fetch")
    return "DATA_FETCH";
  return "";
}

/** Build directed edge observations honoring topology hops and asymmetry. */
std::map<std::pair<std::string, std::string>, NativeJointEdgeObservation>
buildEdges(const std::vector<NativeJointProviderProfile>& providers,
           const std::string& topology,
           double bwMbps,
           double oneWayDelayMs,
           double jitterMs,
           double lossRatio,
           double asymRatio,
           const std::string& obsState,
           bool legacyMode)
{
  std::map<std::pair<std::string, std::string>, NativeJointEdgeObservation> edges;
  const double p90Rtt = 2.0 * oneWayDelayMs + 1.28 * jitterMs;
  const bool measured = (obsState != "expired");
  for (std::size_t i = 0; i < providers.size(); ++i) {
    for (std::size_t j = 0; j < providers.size(); ++j) {
      if (i == j)
        continue;
      double hops = 1.0;
      if (topology == "chain")
        hops = static_cast<double>(std::abs(static_cast<long>(i) - static_cast<long>(j)));
      else if (topology == "tree")
        hops = (i == 0 || j == 0) ? 1.0 : 2.0;
      else if (topology == "dumbbell")
        hops = ((i < providers.size() / 2) == (j < providers.size() / 2)) ? 1.0 : 3.0;
      else if (topology == "near-far")
        hops = (i == 0 || j == 0) ? 1.0 : 2.0;

      const bool reverse = i > j;
      const double dirBw = (reverse && (topology == "asymmetric" || asymRatio > 1.0))
                             ? std::max(0.5, bwMbps / asymRatio)
                             : bwMbps;
      NativeJointEdgeObservation edge;
      edge.bandwidthMbps = measured ? dirBw : std::max(1.0, dirBw * 0.5);
      edge.rttMs = legacyMode ? (2.0 * oneWayDelayMs * hops) : (p90Rtt * hops);
      edge.lossRatio = legacyMode ? 0.0 : lossRatio;
      edge.wireOverheadRatio = legacyMode ? 1.0 : kDefaultWireOverhead;
      edge.payloadBytes = 4096;
      edge.measured = measured;
      edges.emplace(std::make_pair(providers[i].provider, providers[j].provider), edge);
    }
  }
  return edges;
}

/** Independent physical reference cost for a materialized joint candidate. */
double
evaluateGroundTruthCostMs(
  const NativeJointCandidate& candidate,
  const std::vector<NativeJointProviderProfile>& providers,
  const std::map<std::pair<std::string, std::string>, NativeJointEdgeObservation>& trueEdges,
  const NativeJointLayerResourceProfile& profile,
  std::uint64_t inputTokens,
  std::uint64_t generatedTokens,
  std::uint64_t expectedTurns)
{
  std::map<std::string, const NativeJointProviderProfile*> byId;
  for (const auto& p : providers)
    byId.emplace(p.provider, &p);

  double prepareMs = 0.0;
  double waitMs = 0.0;
  double prefillMs = 0.0;
  double decodeMs = 0.0;
  for (const auto& role : candidate.roles) {
    const auto* p = byId.at(role.provider);
    const double layers = static_cast<double>(role.layerEnd - role.layerBegin);
    const double share = role.tensorDegree > 1
                           ? static_cast<double>(role.rankWeight) /
                               static_cast<double>(std::max<std::uint64_t>(1, role.tensorDegree))
                           : 1.0;
    prepareMs = std::max(prepareMs, p->coldMs / static_cast<double>(std::max<std::uint64_t>(1, expectedTurns)));
    waitMs = std::max(waitMs, p->estimatedWaitMs);
    prefillMs += p->prefillMsPerLayer * layers * share;
    decodeMs += p->decodeMsPerLayer * layers * share *
                static_cast<double>(std::max<std::uint64_t>(1, generatedTokens));
  }
  double transferMs = 0.0;
  for (std::size_t i = 1; i < candidate.stageProviders.size(); ++i) {
    const auto& src = candidate.stageProviders[i - 1];
    const auto& dst = candidate.stageProviders[i];
    if (src == dst || src.find('+') != std::string::npos || dst.find('+') != std::string::npos)
      continue;
    const auto it = trueEdges.find({src, dst});
    if (it == trueEdges.end())
      continue;
    const auto& edge = it->second;
    const double bytes = static_cast<double>(profile.hiddenBytes) *
                         static_cast<double>(inputTokens + generatedTokens) *
                         edge.wireOverheadRatio;
    const double tx = (bytes * 8.0) / (1000.0 * std::max(0.5, edge.bandwidthMbps));
    const double segs = std::max(1.0, std::ceil(bytes / kSegmentPayloadBytes));
    const double pLoss = std::min(edge.lossRatio, 0.5);
    const double retx = segs * (pLoss / (1.0 - pLoss)) * std::max(edge.rttMs, 1.0);
    transferMs += edge.rttMs + tx + retx;
  }
  return prepareMs + waitMs + prefillMs + decodeMs + transferMs;
}

NativeJson
makeResultRow(const std::string& scenarioId,
              const std::string& strategy,
              const std::string& status,
              std::optional<double> costMs,
              double planningMs,
              const std::optional<std::string>& fallbackReason,
              const std::string& rateSource,
              const std::string& waitSource,
              bool leaseParity,
              const std::optional<NativeJointCandidate>& chosen = std::nullopt)
{
  NativeJson row = {
    {"schema", "ndnsf-spec295-tier-a-result-v1"},
    {"scenario_id", scenarioId},
    {"strategy", strategy},
    {"status", status},
    {"cost_ms", costMs ? NativeJson(*costMs) : NativeJson(nullptr)},
    {"planning_ms", planningMs},
    {"fallback_reason", fallbackReason ? NativeJson(*fallbackReason) : NativeJson(nullptr)},
    {"rate_source", rateSource.empty() ? NativeJson(nullptr) : NativeJson(rateSource)},
    {"wait_source", waitSource.empty() ? NativeJson(nullptr) : NativeJson(waitSource)},
    {"lease_charge_parity", leaseParity},
  };
  if (chosen) {
    row["skeleton"] = chosen->skeletonLabel;
    row["merged_adjacent"] = chosen->mergedAdjacentStages;
    row["predicted_cost_ms"] = chosen->estimatedCostMs;
  }
  return row;
}

} // namespace

int
main(int argc, char** argv)
{
  try {
    const auto opts = parseArgs(argc, argv);

    std::ifstream calStream(opts.calibrationPath);
    if (!calStream)
      throw std::runtime_error("failed to open calibration: " + opts.calibrationPath);
    std::string calText((std::istreambuf_iterator<char>(calStream)),
                        std::istreambuf_iterator<char>());
    const auto calibration = NativePlacementCalibration::parse(nativeParseJson(calText));

    const auto profile = qwen06bLayerProfile();
    NativeJointSplitPlacementCoordinator coordinator(4, 16);

    std::ifstream in(opts.datasetPath);
    if (!in)
      throw std::runtime_error("failed to open dataset: " + opts.datasetPath);
    std::ofstream out(opts.outputPath, std::ios::trunc);
    if (!out)
      throw std::runtime_error("failed to open output: " + opts.outputPath);

    std::string line;
    std::size_t scenarios = 0;
    std::size_t rowsWritten = 0;
    std::size_t parityFailures = 0;

    while (std::getline(in, line)) {
      if (line.empty())
        continue;
      if (opts.limit != 0 && scenarios >= opts.limit)
        break;
      ++scenarios;
      const auto row = nativeParseJson(line);
      const auto scenarioId = row.at("scenario_id").get<std::string>();
      const auto topology = row.at("topology").get<std::string>();
      const auto& wl = row.at("workload");
      const auto inputTokens = wl.at("input_tokens").get<std::uint64_t>();
      const auto generatedTokens = wl.at("generated_tokens").get<std::uint64_t>();
      const auto contextTokens = wl.at("context_tokens").get<std::uint64_t>();
      const auto expectedTurns = wl.at("expected_turns").get<std::uint64_t>();
      const auto& net = row.at("network");
      const double bwMbps = net.at("bandwidth_mbps").get<double>();
      const double delayMs = net.at("delay_ms").get<double>();
      const double lossRatio = net.at("loss_percent").get<double>() / 100.0;
      const double jitterMs = net.at("jitter_ms").get<double>();
      const double asymRatio = parseAsymmetryRatio(net.at("asymmetry_ratio").get<std::string>());
      const auto obsState = net.at("observation_state").get<std::string>();
      const auto rateSource = mapRateSource(obsState);

      std::vector<NativeJointProviderProfile> providers;
      std::vector<NativeJointProviderProfile> legacyProviders;
      std::string waitSource = "offer_estimated_wait_ms";
      bool sawNullWait = false;
      bool sawZeroWait = true;
      std::size_t pid = 0;
      for (const auto& res : row.at("resources")) {
        const auto threads = res.at("cpu_threads").get<std::uint64_t>();
        const auto cpuMillicores = res.at("cpu_millicores").get<std::uint64_t>();
        const double throttled = res.at("cpu_throttled_ratio").get<double>();
        const auto hostBytes = static_cast<std::uint64_t>(res.at("host_memory_gib").get<double>() * kGiB);
        const auto stagingBytes = static_cast<std::uint64_t>(res.at("staging_gib").get<double>() * kGiB);
        const auto residency = res.at("residency").get<std::string>();
        const auto queueDepth = res.at("queue_depth").get<std::uint64_t>();

        const auto* bucket = calibration.timingFor(1, threads);
        if (!bucket)
          bucket = calibration.timingFor(1, 1);
        if (!bucket)
          throw std::runtime_error("calibration missing degree-1 fallback bucket");

        const double scale = detail::effectiveCpuQuotaScale(threads, cpuMillicores, throttled);
        const double basePrefill = bucket->prefillMsPerLayer;
        const double baseDecode = bucket->decodeMsPerLayer;

        double waitMs = 0.0;
        if (res.contains("estimated_wait_ms") && res.at("estimated_wait_ms").is_number()) {
          waitMs = res.at("estimated_wait_ms").get<double>();
          if (waitMs > 0.0)
            sawZeroWait = false;
        }
        else if (queueDepth > 0) {
          sawNullWait = true;
          sawZeroWait = false;
          // C9 deterministic calibrated queue bound.
          const double singleReqMs =
            (basePrefill * static_cast<double>(kModelLayers)) +
            (baseDecode * static_cast<double>(kModelLayers) *
             static_cast<double>(std::max<std::uint64_t>(1, generatedTokens)));
          waitMs = singleReqMs * static_cast<double>(queueDepth);
        }

        NativeJointProviderProfile p;
        p.provider = "/p/" + std::to_string(pid);
        p.cpuMillicores = cpuMillicores;
        p.roleCpuMillicores = detail::roleCpuMillicores("onnxruntime-cpu",
                                                        static_cast<std::uint32_t>(threads));
        p.hostMemoryBytes = hostBytes;
        p.stagingBytes = stagingBytes;
        p.runtimeMemoryBytes = 256ULL * kMiB;
        p.workerCount = 1;
        p.prefillMsPerLayer = basePrefill / std::max(0.1, scale);
        p.decodeMsPerLayer = baseDecode / std::max(0.1, scale);
        p.coldMs = bucket->coldMs;
        p.assembledMs = bucket->assembledMs;
        p.warmMs = bucket->warmMs;
        p.bandwidthMbps = bwMbps;
        p.rttMs = 2.0 * delayMs + 1.28 * jitterMs;
        p.lossRatio = lossRatio;
        p.queueDepth = queueDepth;
        p.estimatedWaitMs = waitMs;
        p.cpuThrottledRatio = throttled;
        p.artifactBytes = (residency == "COLD") ? kProfileMaxSource : 0;
        providers.push_back(p);

        auto lp = p;
        lp.prefillMsPerLayer = basePrefill;
        lp.decodeMsPerLayer = baseDecode;
        lp.assembledMs = bucket->coldMs; // legacy v1 alias
        lp.lossRatio = 0.0;
        lp.rttMs = 2.0 * delayMs;
        legacyProviders.push_back(lp);
        ++pid;
      }
      if (sawNullWait)
        waitSource = "calibrated_queue_bound";
      else if (sawZeroWait)
        waitSource = "";

      const auto v2Edges = buildEdges(providers, topology, bwMbps, delayMs, jitterMs,
                                      lossRatio, asymRatio, obsState, false);
      const auto trueEdges = buildEdges(providers, topology, bwMbps, delayMs, jitterMs,
                                        lossRatio, asymRatio, "complete", false);
      const auto legacyEdges = buildEdges(legacyProviders, topology, bwMbps, delayMs, jitterMs,
                                          lossRatio, asymRatio, obsState, true);

      // Verify C1/C2 deterministic cold-capacity parity against detail helper.
      const auto sampleMaxAsm = detail::roleMaxAssembledBytes(
        profile.weightBytesPerLayer * 14ULL, 512ULL * kMiB, kProfileMaxAssembled);
      const auto sampleCharge = detail::roleHostMemoryCharge(
        kProfileMaxSource, sampleMaxAsm, "onnxruntime-cpu", 512);
      const bool leaseParity = sampleCharge.has_value() &&
                               sampleCharge->stagingBytes == sampleMaxAsm &&
                               sampleCharge->hostBytes >= kProfileMaxSource + sampleMaxAsm;
      if (!leaseParity)
        ++parityFailures;

      const auto makeRequest = [&](const std::vector<NativeJointProviderProfile>& provs,
                                   const auto& edges,
                                   const std::vector<NativeJointSkeleton>& skels,
                                   std::size_t maxCands) {
        NativeJointSplitPlacementRequest req;
        req.layerProfile = profile;
        req.providers = provs;
        req.edges = edges;
        req.inputTokens = inputTokens;
        req.generatedTokens = generatedTokens;
        req.expectedTurns = expectedTurns;
        req.maxCandidates = maxCands;
        req.maxPolicyMs = 1000.0;
        req.skeletons = skels;
        return req;
      };

      const auto runStrategy = [&](const std::string& name,
                                   const NativeJointSplitPlacementRequest& req,
                                   bool expiredFallback = false) {
        const auto t0 = std::chrono::steady_clock::now();
        const auto res = coordinator.run(req);
        const auto t1 = std::chrono::steady_clock::now();
        const double planningMs =
          std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (expiredFallback && obsState == "expired") {
          return makeResultRow(scenarioId, name, "FAILED", std::nullopt, planningMs,
                               std::string("SNAPSHOT_STALE"), "", waitSource, leaseParity);
        }
        if (res.candidates.empty()) {
          return makeResultRow(scenarioId, name, "FAILED", std::nullopt, planningMs,
                               std::string("NO_FEASIBLE_LAYOUT"), rateSource, waitSource,
                               leaseParity);
        }
        const auto& chosen = res.candidates.front();
        const double gtCost = evaluateGroundTruthCostMs(
          chosen, providers, trueEdges, profile, inputTokens, generatedTokens, expectedTurns);
        return makeResultRow(scenarioId, name, "COMPLETE", gtCost, planningMs,
                             std::nullopt, rateSource, waitSource, leaseParity, chosen);
      };

      const auto sSingle = NativeJointSkeleton{NativeJointSkeletonMode::SINGLE, 1, {1}, {}};
      const auto sPp2 = NativeJointSkeleton{NativeJointSkeletonMode::PIPELINE, 2, {1, 1}, {}};
      const auto sPp3 = NativeJointSkeleton{NativeJointSkeletonMode::PIPELINE, 3, {1, 1, 1}, {}};
      const auto sPp4 = NativeJointSkeleton{NativeJointSkeletonMode::PIPELINE, 4, {1, 1, 1, 1}, {}};
      const auto sTpSym = NativeJointSkeleton{
        NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {2}, {{1, 1}}};
      const auto sTpAsym = NativeJointSkeleton{
        NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {2}, {{1, 2}}};
      const auto sHybrid = NativeJointSkeleton{
        NativeJointSkeletonMode::HYBRID, 2, {2, 1}, {{1, 1}, {1}}};

      const std::vector<std::pair<std::string, NativeJson>> outputs = {
        {"single", runStrategy("single", makeRequest(providers, v2Edges, {sSingle}, 1))},
        {"pp-equal", runStrategy("pp-equal", makeRequest(providers, v2Edges, {sPp2}, 1))},
        {"pp-2", runStrategy("pp-2", makeRequest(providers, v2Edges, {sPp2}, 4))},
        {"pp-3-equal", runStrategy("pp-3-equal", makeRequest(providers, v2Edges, {sPp3}, 4))},
        {"pp-4", runStrategy("pp-4", makeRequest(providers, v2Edges, {sPp4}, 4))},
        {"tp-2-sym", runStrategy("tp-2-sym", makeRequest(providers, v2Edges, {sTpSym}, 2))},
        {"tp-2-asym", runStrategy("tp-2-asym", makeRequest(providers, v2Edges, {sTpAsym}, 2))},
        {"hybrid", runStrategy("hybrid", makeRequest(providers, v2Edges, {sHybrid}, 2))},
        {"v4-legacy", runStrategy("v4-legacy",
          makeRequest(legacyProviders, legacyEdges, {sSingle, sPp2}, 4), true)},
        {"spec295-joint", runStrategy("spec295-joint",
          makeRequest(providers, v2Edges, {}, 8))},
      };

      for (const auto& [name, resultRow] : outputs) {
        (void)name;
        out << nativeCanonicalJson(resultRow) << '\n';
        ++rowsWritten;
      }
      (void)contextTokens;
    }

    std::cout << "SPEC295_TIER_A_DONE scenarios=" << scenarios
              << " rows=" << rowsWritten
              << " parityFailures=" << parityFailures << std::endl;
    return parityFailures == 0 ? 0 : 1;
  }
  catch (const std::exception& error) {
    std::cerr << "SPEC295_TIER_A_ERROR: " << error.what() << std::endl;
    return 1;
  }
}
