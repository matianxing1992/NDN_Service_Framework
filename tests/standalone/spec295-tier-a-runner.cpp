#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeJointSplitPlacementCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-host-memory.hpp"

#include "ndn-service-framework/NetworkProbeCachePolicy.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace ndnsf::di;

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
  bool simulateRanks = false;
  bool dropProbe = false;
  bool ablate = false;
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
    else if (arg == "--ablate")
      opts.ablate = true;
    else if (arg == "--drop-probe")
      opts.dropProbe = true;
    else if (arg == "--simulate-ranks")
      opts.simulateRanks = true;
    else if (arg == "--limit")
      opts.limit = static_cast<std::size_t>(std::stoull(next()));
    else
      throw std::invalid_argument("unknown argument: " + arg);
  }
  if (opts.datasetPath.empty() || opts.calibrationPath.empty() || opts.outputPath.empty())
    throw std::invalid_argument(
      "usage: spec295-tier-a-runner --dataset PATH --calibration PATH --output PATH "
      "[--limit N] [--simulate-ranks] [--drop-probe] [--ablate]");
  return opts;
}

NativeJointLayerResourceProfile
studyProfile(const NativePlacementCalibration& calibration)
{
  NativeJointLayerResourceProfile profile;
  const bool large = calibration.totalLayers == 64;
  const std::string digest = large
    ? "sha256:5f6ebabfc1d433115bcffcf6e8e00717ba1680e9b52859ccb99776f749c1624c"
    : "sha256:8eb17a80e52cbf79110c881ecf0fcaa5df36304792666e0a50381333f28a6ad5";
  if (calibration.sourceDigest != digest || (!large && calibration.totalLayers != 28))
    throw std::invalid_argument("calibration does not match a study source");
  profile.totalLayers = calibration.totalLayers;
  profile.weightBytesPerLayer = large ? 12946796416ULL / 64 : 9839616ULL;
  // Pinned ONNX initializers consumed only by final-norm-head, including
  // final normalization. The small model shares its embedding weights.
  profile.headBytes = large ? 675450880ULL : 4096ULL;
  profile.embeddingBytes = (large ? 5828163340ULL : 622329856ULL) - profile.headBytes;
  profile.hiddenBytes = (large ? 5120 : 1024) * sizeof(float);
  profile.kvBytesPerTokenFullModel = 131072;
  profile.sourceLimitBytes = large ? 18792569480ULL : kProfileMaxSource;
  profile.assemblyLimitBytes = large ? 37585138960ULL : kProfileMaxAssembled;
  const uint64_t weight = large ? profile.sourceLimitBytes : kGiB;
  const uint64_t kv = large ? 165281792 : 134217728;
  profile.runtimePeakBytes = static_cast<uint64_t>((weight + 2 * kGiB + kv) * 1.1);
  // Match catalog runtime fixed overhead (2 GiB in both qwen06b-full-catalog.json
  // and 27B catalogs) without double-counting per-layer act/ws/tr terms.
  profile.runtimeFixedDeviceBytes = 2ULL * kGiB;
  profile.deviceHeadroomFactor = 1.10;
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
           double intraGpuBwMbps = 0.0,
           double intraGpuDelayMs = 0.0)
{
  std::map<std::pair<std::string, std::string>, NativeJointEdgeObservation> edges;
  const double p90Rtt = 2.0 * oneWayDelayMs + 1.28 * jitterMs;
  const bool measured = (obsState != "expired");
  for (std::size_t i = 0; i < providers.size(); ++i) {
    for (std::size_t j = 0; j < providers.size(); ++j) {
      if (i == j)
        continue;
      const bool splitSites = topology == "site-star";
      const bool localSource = providers[i].backend == "onnxruntime-cpu";
      const bool localTarget = providers[j].backend == "onnxruntime-cpu";
      if (splitSites && localSource && localTarget) {
        edges.emplace(std::make_pair(providers[i].provider, providers[j].provider),
                      NativeJointEdgeObservation{1000, 0.2, 0, kDefaultWireOverhead, 4096, measured});
        continue;
      }
      const bool bothCuda = intraGpuBwMbps > 0.0 &&
        providers[i].backend == "onnxruntime-cuda" &&
        providers[j].backend == "onnxruntime-cuda";
      if (bothCuda) {
        NativeJointEdgeObservation edge;
        edge.bandwidthMbps = intraGpuBwMbps;
        edge.rttMs = std::max(0.05, 2.0 * intraGpuDelayMs);
        edge.lossRatio = 0.0;
        edge.wireOverheadRatio = kDefaultWireOverhead;
        edge.payloadBytes = 4096;
        edge.measured = measured;
        edges.emplace(std::make_pair(providers[i].provider, providers[j].provider), edge);
        continue;
      }
      double hops = topology == "star" ? 2.0 : 1.0;
      if (topology == "chain")
        hops = static_cast<double>(std::abs(static_cast<long>(i) - static_cast<long>(j)));
      else if (topology == "tree")
        hops = (i == 0 || j == 0) ? 1.0 : 2.0;
      else if (topology == "dumbbell")
        hops = ((i < providers.size() / 2) == (j < providers.size() / 2)) ? 1.0 : 3.0;
      else if (topology == "near-far")
        hops = (i == 0 || j == 0) ? 1.0 : 2.0;

      const bool reverse = splitSites ? !localSource && localTarget : i > j;
      const double dirBw = (reverse && (topology == "asymmetric" || asymRatio > 1.0))
                             ? std::max(0.5, bwMbps / asymRatio)
                             : bwMbps;
      NativeJointEdgeObservation edge;
      edge.bandwidthMbps = measured ? dirBw : std::max(1.0, dirBw * 0.5);
      edge.rttMs = p90Rtt * hops + (splitSites ? 0.2 : 0.0);
      edge.lossRatio = lossRatio;
      edge.wireOverheadRatio = kDefaultWireOverhead;
      edge.payloadBytes = 4096;
      edge.measured = measured;
      edges.emplace(std::make_pair(providers[i].provider, providers[j].provider), edge);
    }
  }
  return edges;
}

/** Model one successful reply per requested direction at the observation
 * boundary. No probe signatures, timers or network RTT are simulated here. */
void
refreshExpired(NativeJointSplitPlacementRequest& request, bool drop)
{
  NativeOfferBindingContext context;
  context.placementObservationSnapshot = NativeJson::object();
  for (const auto& [edge, sample] : request.edges) {
    const NativeJson pair{{"src_provider", edge.first}, {"dst_provider", edge.second}};
    context.allowedGoodputEdges.push_back(pair);
    context.allowedRttPairs.push_back(pair);
  }
  auto observations = std::move(request.edges);
  const auto intent = bindJointPlacementLinks(request, context, 1);
  if (drop)
    return;
  for (const auto& observer : intent.observers) {
    for (const auto& entry : observer.goodputEdges) {
      const auto& from = entry.sourceProvider;
      const auto& to = entry.destinationProvider;
      const auto& pairs = observer.rttPairs;
      if (std::any_of(pairs.begin(), pairs.end(), [&](const auto& pair) {
            return pair.sourceProvider == to && pair.destinationProvider == from;
          })) {
        auto& link = request.edges[{from, to}] = observations.at({from, to});
        link.measured = true;
      }
    }
  }
}

/** Bind the native request budget before revealing any observations to the solver.
 * The fixture's full graph is retained only for offline outcome evaluation. */
NativeJson
observeTrainingPaths(const NativeJson& row, NativeJointSplitPlacementRequest& req)
{
  const auto n = req.providers.size();
  const auto& paths = row.at("paths");
  if (paths.size() != n * (n - 1))
    throw std::invalid_argument("training path count mismatch");
  const auto& net = row.at("network");
  if (net.at("sites").size() != n || !(net.at("background").get<double>() >= 0 &&
      net.at("background").get<double>() < 1 && net.at("bridge_mbps").get<double>() > 0))
    throw std::invalid_argument("invalid training network");
  const auto loss = net.at("loss_percent").get<double>() / 100;
  if (loss < 0 || loss >= 1)
    throw std::invalid_argument("invalid training loss");
  for (const auto& path : paths) {
    const auto i = path.at("src").get<size_t>();
    const auto j = path.at("dst").get<size_t>();
    const auto& from = req.providers.at(i).provider;
    const auto& to = req.providers.at(j).provider;
    const auto rate = path.at("goodput_mbps").get<double>();
    const auto rtt = path.at("rtt_ms").get<double>();
    if (i == j || !(rate > 0 && rtt > 0) || req.edges.count({from, to}))
      throw std::invalid_argument("invalid training path");
    req.edges[{from, to}] = {rate, rtt, loss, kDefaultWireOverhead, 4096, true};
  }
  refreshExpired(req, false);
  for (size_t i = 0; i < n; ++i)
    req.providers[i].rttMs = row.at("resources").at(i).at("user_rtt_ms").get<double>();
  NativeJson samples = NativeJson::array();
  const auto jitter = row.at("network").at("jitter_ms").get<double>();
  for (const auto& path : paths) {
    const auto i = path.at("src").get<size_t>();
    const auto j = path.at("dst").get<size_t>();
    const auto key = std::make_pair(req.providers[i].provider, req.providers[j].provider);
    auto it = req.edges.find(key);
    if (it == req.edges.end())
      continue;
    NativeJson sample{{"src", i}, {"dst", j}, {"state", path.at("state")},
                      {"period_ms", path.at("period_ms")}, {"age_ms", path.at("age_ms")},
                      {"method", path.at("method")}};
    if (path.at("state") == "fresh" && path.at("age_ms").get<unsigned>() <=
        ndn_service_framework::NETWORK_PROBE_CACHE_MAX_AGE_MS) {
      it->second.rttMs += 1.28 * jitter;
      sample["rtt_ms"] = it->second.rttMs;
      sample["goodput_mbps"] = it->second.bandwidthMbps;
      sample["loss_ratio"] = loss;
    }
    else {
      req.edges.erase(it);
    }
    samples.push_back(std::move(sample));
  }
  return samples;
}

struct TrainingCost
{
  const NativeJson& scene;
  std::string status = "CAPACITY";
  double networkMs = 0;
  double computeMs = 0;
  double prefillMs = 0;
  double waitMs = 0;
  double controlMs = 0;
  double prepareMs = 0;
  double fetchMs = 0;
  uint64_t missingBytes = 0;
  bool scaledDegree = false;
};

/** Exhaust the small domain independently. A stage is one contiguous range
 * on one Provider or a two-rank group. No planner, DP table, top-B candidate,
 * lease helper or strategy label supplies the reference optimum. */
struct Layout
{
  std::vector<std::size_t> providers;
  std::vector<unsigned> ends;
  std::vector<unsigned> degrees;
  unsigned secondWeight = 1;
};

struct Best
{
  Layout layout;
  double cost = std::numeric_limits<double>::infinity();
  uint64_t count = 0;

  void
  observe(const Layout& plan, double ms)
  {
    ++count;
    if (ms < cost) {
      cost = ms;
      layout = plan;
    }
  }
};

NativeJson
describe(const Layout& plan)
{
  return {{"providers", plan.providers}, {"ends", plan.ends},
          {"degrees", plan.degrees}, {"second_weight", plan.secondWeight}};
}

struct Reference
{
  const NativeJointSplitPlacementRequest& input;
  const NativeJointLayerResourceProfile& model;
  std::vector<double> compute;
  std::vector<std::vector<double>> forward;
  std::vector<std::vector<double>> feedback;
  Best optimum;
  std::map<std::string, Best> fixed;

  explicit Reference(const NativeJointSplitPlacementRequest& request, bool sampled = false)
    : input(request)
    , model(request.layerProfile)
  {
    const auto n = input.providers.size();
    if (n < 1 || n > (sampled ? 10U : 6U) || model.totalLayers > 64)
      throw std::runtime_error("invalid reference domain");
    forward.assign(n, std::vector<double>(n));
    feedback = forward;
    const auto steps = input.generatedTokens - 1;
    for (size_t i = 0; i < n; ++i) {
      const auto& p = input.providers[i];
      compute.push_back(p.prefillMsPerLayer + steps * p.decodeMsPerLayer);
      for (size_t j = 0; j < n; ++j) {
        if (i == j) continue;
        const auto& q = input.providers[j];
        const auto& edge = input.edges.at({p.provider, q.provider});
        const auto rate = std::min({p.bandwidthMbps, q.bandwidthMbps, edge.bandwidthMbps});
        const auto transmit = [&](double bytes) {
          const auto wire = bytes * edge.wireOverheadRatio;
          const auto retries = std::ceil(wire / kSegmentPayloadBytes) *
                               edge.lossRatio / (1.0 - edge.lossRatio);
          return edge.rttMs + wire / (rate * 125) + retries * std::max(1.0, edge.rttMs);
        };
        forward[i][j] = transmit(model.hiddenBytes * input.inputTokens) +
                        steps * transmit(model.hiddenBytes);
        feedback[i][j] = steps * transmit(64);
      }
    }
  }

  bool
  fits(size_t provider, unsigned begin, unsigned end, unsigned weight, unsigned total) const
  {
    const auto& p = input.providers[provider];
    const auto layers = end - begin;
    const auto consumed = (layers * model.weightBytesPerLayer * weight + total - 1) / total +
                          (begin == 0 ? model.embeddingBytes : 0) +
                          (end == model.totalLayers ? model.headBytes : 0);
    const auto bound = (consumed * 29 + 19) / 20 + (32ULL << 20);
    const auto disk = std::min<uint64_t>(model.assemblyLimitBytes,
      std::max<uint64_t>({64ULL << 20, model.runtimePeakBytes, bound}));
    const bool isCuda = p.backend == "onnxruntime-cuda";
    if (isCuda) {
      // Independent integer arithmetic for the study's 10% headroom and MiB rounding.
      const auto kv = model.kvBytesPerTokenFullModel * (input.inputTokens + input.generatedTokens)
                      * layers / model.totalLayers;
      const auto bytes = consumed + (kv * weight + total - 1) / total + model.runtimeFixedDeviceBytes;
      const auto vram = ((bytes * 11 + 10 * kMiB - 1) / (10 * kMiB)) * kMiB;
      if (vram > p.deviceMemoryBytes || vram > p.totalDeviceMemoryBytes)
        return false;
    }
    const auto minHost = isCuda ? (model.sourceLimitBytes + disk)
                                : std::max(model.sourceLimitBytes + disk, p.runtimeMemoryBytes);
    return p.cpuMillicores >= p.roleCpuMillicores && p.stagingBytes >= disk &&
           p.hostMemoryBytes >= minHost;
  }

  double
  evaluate(const Layout& plan, double* amortized = nullptr,
           TrainingCost* cost = nullptr) const
  {
    unsigned begin = 0;
    size_t offset = 0;
    double ready = 0, elapsed = 0, wait = 0, control = 0;
    const auto& ids = plan.providers;
    if (cost && ids.size() > 1 && cost->scene.at("fault") == "unreachable") {
      cost->status = "UNREACHABLE";
      return std::numeric_limits<double>::infinity();
    }
    const auto missing = [&](size_t id) {
      const auto& res = cost->scene.at("resources").at(id);
      const auto pct = res.at("cache_pct").get<unsigned>();
      if (pct > 100)
        throw std::invalid_argument("invalid material coverage");
      return model.sourceLimitBytes * (100 - pct) / 100;
    };
    size_t readers = 0;
    if (cost) {
      for (auto id : ids)
        readers += missing(id) > 0;
    }
    for (size_t i = 0; i < plan.ends.size(); ++i) {
      const auto degree = plan.degrees[i];
      const auto end = plan.ends[i];
      double transfer = 0, service = 0, collective = 0;
      double stagePrefill = 0, stageDecode = 0;
      double baselineSync = std::numeric_limits<double>::infinity();
      const auto total = degree == 2 ? 1 + plan.secondWeight : degree;
      if (degree > 1) {
        const auto& firstBackend = input.providers[plan.providers[offset]].backend;
        for (unsigned rank = 1; rank < degree; ++rank) {
          if (input.providers[plan.providers[offset + rank]].backend != firstBackend) {
            if (cost) cost->status = "MIXED_TP";
            return std::numeric_limits<double>::infinity();
          }
        }
      }
      for (unsigned rank = 0; rank < degree; ++rank) {
        const auto id = plan.providers[offset + rank];
        const auto weight = rank ? plan.secondWeight : 1;
        if (!fits(id, begin, end, weight, total))
          return std::numeric_limits<double>::infinity();
        const auto& p = input.providers[id];
        bool isWarm = false;
        for (const auto& a : input.anchors) {
          if (a.degree == degree && (a.provider.empty() || a.provider == p.provider) &&
              a.layerBegin == begin && a.layerEnd == end && a.rank == rank &&
              a.tier == detail::RoleResidencyTier::EXACT_LOADED) {
            isWarm = true;
            break;
          }
        }
        control = std::max(control, p.rttMs);
        auto duration = compute[id] * weight / total;
        double prefill = p.prefillMsPerLayer * weight / total;
        double setup = isWarm ? p.warmMs : p.coldMs;
        if (degree > 1) {
          const auto it = p.timingByDegree.find(degree);
          if (it != p.timingByDegree.end()) {
            const auto& timing = it->second;
            setup = timing.coldMs;
            prefill = timing.prefillMsPerLayer * degree * weight / total + timing.tpSyncMs;
            duration = (timing.prefillMsPerLayer +
                        (input.generatedTokens - 1) * timing.decodeMsPerLayer) *
                       degree * weight / total + timing.tpSyncMs * input.generatedTokens;
            baselineSync = std::min(baselineSync, timing.tpSyncMs);
          }
        }
        if (cost) {
          stagePrefill = std::max(stagePrefill, prefill);
          stageDecode = std::max(stageDecode, duration - prefill);
          // The current cold recipe stages the full source on every new host.
          // Fair-share Repo rate is a sensitivity assumption, not a measured fetch.
          const auto& res = cost->scene.at("resources").at(id);
          const auto& net = cost->scene.at("network");
          const auto bytes = missing(id);
          cost->missingBytes += bytes;
          if (bytes > 0) {
            const auto shared = net.at("repo_mbps").get<double>() *
                                (1 - net.at("background").get<double>()) / readers;
            const auto rate = std::min(shared, res.at("repo_goodput_mbps").get<double>());
            if (!(rate > 0))
              throw std::invalid_argument("missing Repo rate");
            const auto fetch = bytes / (125 * rate) + res.at("repo_rtt_ms").get<double>();
            cost->fetchMs = std::max(cost->fetchMs, fetch);
            setup += fetch;
          }
          // Sensitivity to storage relative to a reference 500 MiB/s device.
          const auto disk = res.at("disk_mib_s").get<double>();
          if (!(disk > 0))
            throw std::invalid_argument("invalid disk rate");
          if (!isWarm) {
            setup += model.sourceLimitBytes * 1000.0 / kMiB * (1 / disk - 1.0 / 500);
            if (degree == 1 && res.at("material") == "assembled" &&
                res.at("resident_range") == NativeJson::array({begin, end}))
              setup = p.assembledMs * 0.5 + model.sourceLimitBytes * 1000.0 / kMiB / disk;
            setup = std::max(setup, p.warmMs);
          }
          cost->scaledDegree |= degree == 3 || (degree == 4 && p.backend == "onnxruntime-cuda");
        }
        ready = std::max(ready, setup);
        const double queued = duration * (end - begin) * p.queueDepth / p.workerCount;
        wait = std::max(wait, p.estimatedWaitMs.value_or(queued));
        service = std::max(service, duration);
        if (i != 0) {
          for (auto j = offset - plan.degrees[i - 1]; j < offset; ++j)
            transfer = std::max(transfer, forward[plan.providers[j]][id]);
        }
        for (unsigned other = 0; other < degree; ++other) {
          if (other == rank) continue;
          const auto dst = ids[offset + other];
          auto ms = forward[id][dst];
          if (cost && degree > 2) {
            // Concurrent distinct producers compete at each receiver. Never
            // multiply RTT or count duplicate Interests as separate payloads.
            const auto bytes = model.hiddenBytes * (input.inputTokens + input.generatedTokens - 1);
            const auto& link = input.edges.at({p.provider, input.providers[dst].provider});
            double cap = input.providers[dst].bandwidthMbps;
            const auto& net = cost->scene.at("network");
            const auto& sites = net.at("sites");
            unsigned crossing = 0;
            for (unsigned r = 0; r < degree; ++r)
              crossing += sites.at(ids[offset + r]) != sites.at(dst);
            auto share = cap / (degree - 1);
            if (sites.at(id) != sites.at(dst))
              share = std::min(share, net.at("bridge_mbps").get<double>() / crossing);
            share *= 1 - net.at("background").get<double>();
            const auto base = std::min({cap, p.bandwidthMbps, link.bandwidthMbps});
            ms += bytes * link.wireOverheadRatio / 125 * std::max(0.0, 1 / share - 1 / base);
          }
          collective = std::max(collective, ms);
        }
      }
      if (std::isfinite(baselineSync))
        collective = std::max(0.0, collective - baselineSync * input.generatedTokens);
      if (cost) {
        service = stagePrefill + stageDecode;
        cost->prefillMs += (end - begin) * stagePrefill;
        cost->computeMs += (end - begin) * service;
        cost->networkMs += transfer + (end - begin) * collective;
      }
      elapsed += transfer + (end - begin) * (service + collective);
      begin = end;
      offset += degree;
    }
    if (cost) {
      cost->status = "OK";
      cost->waitMs = wait;
      cost->controlMs = control;
      cost->prepareMs = ready;
      cost->networkMs += feedback[ids.back()][ids.front()];
    }
    if (amortized)
      *amortized = ready / input.expectedTurns;
    return control + elapsed + wait + ready / input.expectedTurns +
           feedback[plan.providers.back()][plan.providers.front()];
  }

  void
  search(bool simulateRanks)
  {
    Layout layout;
    const auto layers = static_cast<unsigned>(model.totalLayers);
    const auto n = input.providers.size();
    const auto enumerate = [&](std::vector<unsigned> degrees, unsigned secondWeight) {
      const unsigned ranks = std::accumulate(degrees.begin(), degrees.end(), 0U);
      if (ranks > n) return;
      layout.degrees = degrees;
      layout.ends.resize(degrees.size());
      layout.secondWeight = secondWeight;
      const auto visit = [&](auto&& self, size_t stage, unsigned start) -> void {
        if (stage == degrees.size()) {
          const double ms = evaluate(layout);
          if (!std::isfinite(ms)) return;
          optimum.observe(layout, ms);
          if (degrees.size() == 1) {
            if (ranks == 1) fixed["single"].observe(layout, ms);
            else if (secondWeight <= 2)
              fixed[secondWeight == 1 ? "tp-2-sym" : "tp-2-asym"].observe(layout, ms);
          }
          else if (degrees.size() == ranks) {
            for (size_t i = 1; i < ranks; ++i) {
              if (layout.ends[i - 1] != (layers * i + (layers == 28 ? ranks / 2 : 0)) / ranks)
                return;
            }
            fixed[ranks == 2 ? "pp-equal" : ranks == 3 ? "pp-3-equal" : "pp-4-equal"]
              .observe(layout, ms);
          }
          return;
        }
        const auto count = degrees[stage];
        const auto offset = layout.providers.size();
        const auto choose = [&](auto&& next) -> void {
          if (layout.providers.size() < offset + count) {
            for (size_t id = 0; id < n; ++id) {
              if (std::find(layout.providers.begin(), layout.providers.end(), id) !=
                  layout.providers.end()) continue;
              layout.providers.push_back(id);
              next(next);
              layout.providers.pop_back();
            }
            return;
          }
          const auto left = degrees.size() - stage - 1;
          for (unsigned end = left ? start + 1 : layers; end + left <= layers; ++end) {
            if (!fits(layout.providers[offset], start, end, 1, count == 1 ? 1 : 1 + secondWeight))
              break;
            if (count == 2 && !fits(layout.providers.back(), start, end,
                                    secondWeight, 1 + secondWeight))
              break;
            layout.ends[stage] = end;
            self(self, stage + 1, end);
          }
        };
        choose(choose);
      };
      visit(visit, 0, 0);
    };
    for (unsigned count = 1; count <= 4; ++count)
      enumerate(std::vector<unsigned>(count, 1), 1);
    if (simulateRanks) {
      for (unsigned weight = 1; weight <= 3; ++weight)
        enumerate({2}, weight);
      enumerate({1, 2}, 1);
      enumerate({2, 1}, 1);
    }
  }
};

Layout
readLayout(const NativeJointCandidate& chosen, const NativeJointSplitPlacementRequest& request)
{
  Layout plan;
  for (const auto& role : chosen.roles) {
    const auto found = std::find_if(request.providers.begin(), request.providers.end(),
      [&](const auto& p) { return role.provider == p.provider; });
    const auto id = static_cast<size_t>(found - request.providers.begin());
    if (found == request.providers.end() ||
        std::find(plan.providers.begin(), plan.providers.end(), id) != plan.providers.end())
      throw std::runtime_error("unexpected or repeated provider");
    if (!role.rank) {
      if (role.layerBegin != (plan.ends.empty() ? 0 : plan.ends.back()) ||
          role.layerEnd <= role.layerBegin || role.tensorDegree > 4 || role.rankWeight != 1)
        throw std::runtime_error("invalid stage or cut");
      plan.ends.push_back(role.layerEnd);
      plan.degrees.push_back(role.tensorDegree);
    }
    else {
      if (role.rank >= role.tensorDegree || plan.ends.empty() ||
          plan.degrees.back() != role.tensorDegree ||
          role.layerBegin != (plan.ends.size() == 1 ? 0 : plan.ends[plan.ends.size() - 2]) ||
          role.layerEnd != plan.ends.back() || role.rankWeight < 1 || role.rankWeight > 3)
        throw std::runtime_error("invalid TP rank");
      plan.secondWeight = role.rankWeight;
    }
    plan.providers.push_back(id);
  }
  if (plan.ends.empty() || plan.ends.back() != request.layerProfile.totalLayers ||
      plan.providers.size() != std::accumulate(plan.degrees.begin(), plan.degrees.end(), 0U))
    throw std::runtime_error("incomplete placement");
  return plan;
}

/** Keep all assignments for one and two peers. Beyond that, cover every
 * skeleton with seeded permutations and cuts, including the actual top B. */
NativeJson
trainingActions(const NativeJson& row, const NativeJointSplitPlacementRequest& req,
                const NativeJointSplitPlacementResult& result, const Reference& ref)
{
  const auto n = req.providers.size();
  const auto layers = static_cast<unsigned>(req.layerProfile.totalLayers);
  std::mt19937 rng(row.at("seed").get<unsigned>());
  NativeJson actions = NativeJson::array();
  std::set<std::string> seen;
  const auto record = [&](const Layout& layout, size_t retained) {
    auto action = describe(layout);
    if (!seen.insert(nativeCanonicalJson(action)).second)
      return;
    TrainingCost cost{row};
    const auto ms = ref.evaluate(layout, nullptr, &cost);
    NativeJson entry{{"action", std::move(action)}, {"status", cost.status},
                     {"planner_rank", retained}};
    if (std::isfinite(ms)) {
      if (cost.status != "OK")
        throw std::logic_error("unclassified training label");
      entry["cost"] = {{"prefill_ms", cost.prefillMs},
                       {"decode_ms", cost.computeMs - cost.prefillMs},
                       {"transfer_ms", cost.networkMs},
                       {"control_ms", cost.controlMs}, {"wait_ms", cost.waitMs},
                       {"prepare_ms", cost.prepareMs}, {"fetch_max_ms", cost.fetchMs},
                       {"missing_bytes", cost.missingBytes}, {"scaled_degree", cost.scaledDegree},
                       {"first_ms", cost.controlMs + cost.computeMs + cost.networkMs +
                                    cost.waitMs + cost.prepareMs}, {"amortized_ms", ms}};
    }
    actions.push_back(std::move(entry));
  };
  for (size_t i = 0; i < result.candidates.size(); ++i)
    record(readLayout(result.candidates[i], req), i + 1);

  std::vector<size_t> ids(n);
  std::iota(ids.begin(), ids.end(), 0);
  for (auto id : ids)
    record({{id}, {layers}, {1}, 1}, 0);
  for (const auto& sk : req.skeletons) {
    const auto& degrees = sk.stageTensorDegrees;
    const auto ranks = std::accumulate(degrees.begin(), degrees.end(), 0U);
    if (ranks < 2 || ranks > n)
      continue;
    Layout plan;
    plan.degrees.assign(degrees.begin(), degrees.end());
    if (degrees.front() == 2)
      plan.secondWeight = sk.stageRankWeights.front().back();
    if (n == 2) {
      for (size_t first : ids) {
        plan.providers = {first, 1 - first};
        if (degrees.size() == 1) {
          plan.ends = {layers};
          record(plan, 0);
        }
        else {
          for (unsigned cut = 1; cut < layers; ++cut) {
            plan.ends = {cut, layers};
            record(plan, 0);
          }
        }
      }
      continue;
    }
    for (size_t trial = 0; trial < 12; ++trial) {
      std::shuffle(ids.begin(), ids.end(), rng);
      plan.providers.assign(ids.begin(), ids.begin() + ranks);
      std::set<unsigned> cuts;
      while (cuts.size() + 1 < degrees.size()) {
        cuts.insert(trial % 2 ? std::uniform_int_distribution<unsigned>(1, layers - 1)(rng)
                             : layers * (cuts.size() + 1) / degrees.size());
      }
      plan.ends.assign(cuts.begin(), cuts.end());
      plan.ends.push_back(layers);
      record(plan, 0);
    }
  }
  // Candidate index must not encode the planner's recommendation.
  std::shuffle(actions.begin(), actions.end(), rng);
  return actions;
}

/** Vary the information available at decision time only. Always evaluate the
 * resulting placement under the original resource, queue and link conditions. */
NativeJson
ablationCosts(const NativeJointSplitPlacementRequest& request,
              const NativeJointSplitPlacementResult& baseline, const Reference& ref)
{
  NativeJson costs = NativeJson::object();
  const auto measure = [&](const char* name, const NativeJointSplitPlacementRequest& variant) {
    const auto run = NativeJointSplitPlacementCoordinator().run(variant);
    if (run.budgetExhausted)
      throw std::runtime_error("incomplete ablation search");
    costs[name] = nullptr;
    if (!run.candidates.empty()) {
      const double cost = ref.evaluate(readLayout(run.candidates.front(), variant));
      if (!std::isfinite(cost))
        throw std::runtime_error("ablation selected an infeasible assignment");
      costs[name] = cost;
    }
  };
  auto variant = request;
  // Without role-sized cold admission every slice pays the whole-model ceiling.
  const auto& model = request.layerProfile;
  variant.layerProfile.runtimePeakBytes = detail::roleMaxAssembledBytes(
    model.weightBytesPerLayer * model.totalLayers + model.embeddingBytes + model.headBytes,
    model.runtimePeakBytes, model.assemblyLimitBytes);
  measure("ablate-cold-capacity", variant);

  variant = request;
  for (auto& peer : variant.providers) {
    const double ratio = 1.0 - detail::CPU_THROTTLE_SCALE * peer.cpuThrottledRatio;
    peer.prefillMsPerLayer *= ratio;
    peer.decodeMsPerLayer *= ratio;
    peer.cpuThrottledRatio = 0;
  }
  measure("ignore-throttling", variant);

  variant = request;
  for (auto& [edge, link] : variant.edges) {
    link.lossRatio = 0;
    link.wireOverheadRatio = 1;
  }
  measure("ablate-network-loss-wire", variant);

  // The production list is ranked and retains the equal PP fallback.
  costs["only-single-and-equal-pp2"] = nullptr;
  for (const auto& candidate : baseline.candidates) {
    const auto layout = readLayout(candidate, request);
    if (layout.degrees == std::vector<unsigned>{1} ||
        (layout.degrees == std::vector<unsigned>{1, 1} &&
         layout.ends.front() == model.totalLayers / 2)) {
      costs["only-single-and-equal-pp2"] = ref.evaluate(layout);
      break;
    }
  }
  variant = request;
  variant.anchors.clear();
  variant.expectedTurns = 1;
  measure("one-turn-horizon", variant);
  return costs;
}

} // namespace

int
main(int argc, char** argv)
{
  try {
    const auto opts = parseArgs(argc, argv);
    if (opts.ablate && opts.simulateRanks)
      throw std::invalid_argument("fixed PP controls require the degree-one study");

    std::ifstream calStream(opts.calibrationPath);
    if (!calStream)
      throw std::runtime_error("failed to open calibration: " + opts.calibrationPath);
    std::string calText((std::istreambuf_iterator<char>(calStream)),
                        std::istreambuf_iterator<char>());
    const auto calibration = NativePlacementCalibration::parse(nativeParseJson(calText));
    for (const auto& entry : calibration.byDegreeAndThreads) {
      if (!entry.second.pipelineColdMs.empty())
        throw std::invalid_argument("Tier A requires the base calibration without PP pilots");
    }

    const auto profile = studyProfile(calibration);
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
      const bool training = row.at("schema") == "ndnsf-spec295-training-v3";
      if (training && (!opts.simulateRanks || opts.dropProbe || profile.totalLayers != 64 ||
          row.at("resources").size() > 10 || row.at("resources").empty() ||
          row.at("provider_count") != row.at("resources").size()))
        throw std::invalid_argument("training requires 1..10 peers, 27B and --simulate-ranks");
      const bool paired = training || row.at("schema") == "ndnsf-spec295-hetero-scenario-v2";
      const std::string topology = paired ? "site-star" : row.at("topology").get<std::string>();
      const auto& wl = row.at("workload");
      const auto inputTokens = wl.at("input_tokens").get<std::uint64_t>();
      const auto generatedTokens = wl.at("generated_tokens").get<std::uint64_t>();
      const auto contextTokens = wl.at("context_tokens").get<std::uint64_t>();
      const auto expectedTurns = wl.at("expected_turns").get<std::uint64_t>();
      if (contextTokens != inputTokens + generatedTokens && paired)
        throw std::invalid_argument("inconsistent study token counts");
      const auto& net = row.at("network");
      const double bwMbps = training ? 0.0 : net.at("bandwidth_mbps").get<double>();
      const double delayMs = training ? 0.0 : net.at("delay_ms").get<double>();
      const double lossRatio = net.at("loss_percent").get<double>() / 100.0;
      const double jitterMs = net.at("jitter_ms").get<double>();
      const double asymRatio = training ? 1.0 :
        parseAsymmetryRatio(net.at("asymmetry_ratio").get<std::string>());
      const auto obsState = training ? "budget" : net.at("observation_state").get<std::string>();
      const double intraGpuBwMbps = net.value("intra_gpu_bandwidth_mbps", 0.0);
      const double intraGpuDelayMs = net.value("intra_gpu_delay_ms", 0.0);
      auto rateSource = mapRateSource(obsState);

      std::vector<NativeJointProviderProfile> providers;
      std::vector<NativeJointAnchor> anchors;
      std::string waitSource = "offer_estimated_wait_ms";
      bool sawNullWait = false;
      bool sawZeroWait = true;
      std::size_t pid = 0;
      for (const auto& res : row.at("resources")) {
        const auto backend = res.value("backend", std::string("onnxruntime-cpu"));
        const bool isCuda = backend == "onnxruntime-cuda";
        const auto deviceId = res.value("device_id", isCuda ? std::string("cuda:0") : std::string("cpu"));
        const auto threads = res.at("cpu_threads").get<std::uint64_t>();
        const auto cpuMillicores = res.at("cpu_millicores").get<std::uint64_t>();
        const double throttled = res.at("cpu_throttled_ratio").get<double>();
        const auto hostBytes = static_cast<std::uint64_t>(res.at("host_memory_gib").get<double>() * kGiB);
        const auto stagingBytes = static_cast<std::uint64_t>(res.at("staging_gib").get<double>() * kGiB);
        const auto devBytes = static_cast<std::uint64_t>(res.value("device_memory_gib", 0.0) * kGiB);
        const auto totalDevBytes = static_cast<std::uint64_t>(res.value("total_device_memory_gib", 0.0) * kGiB);
        const auto queueDepth = res.at("queue_depth").get<std::uint64_t>();

        const auto* bucket = isCuda
          ? calibration.timingFor("onnxruntime-cuda", 1, 1)
          : calibration.timingFor("onnxruntime-cpu", 1, threads);
        if (!bucket && !isCuda)
          bucket = calibration.timingFor("onnxruntime-cpu", 1, 1);
        if (!bucket)
          throw std::runtime_error("calibration missing degree-1 bucket for backend: " + backend);

        const double scale = isCuda ? 1.0 :
          detail::effectiveCpuQuotaScale(threads, cpuMillicores, throttled);
        const double mult = isCuda ? 1.0 : static_cast<double>(bucket->threads) / scale;
        const double basePrefill = bucket->prefillMsPerLayer * mult;
        const double baseDecode = bucket->decodeMsPerLayer * mult;

        double waitMs = 0.0;
        if (res.contains("estimated_wait_ms") && res.at("estimated_wait_ms").is_number()) {
          waitMs = res.at("estimated_wait_ms").get<double>();
          if (waitMs > 0.0)
            sawZeroWait = false;
        }
        else if (queueDepth > 0) {
          sawNullWait = true;
          sawZeroWait = false;
        }

        NativeJointProviderProfile p;
        p.provider = "/p/" + std::to_string(pid);
        p.backend = backend;
        p.deviceId = deviceId;
        p.deviceMemoryBytes = devBytes;
        if (isCuda && (!devBytes || devBytes > totalDevBytes))
          throw std::invalid_argument("invalid available GPU memory");
        p.totalDeviceMemoryBytes = totalDevBytes;
        p.cpuMillicores = cpuMillicores;
        p.roleCpuMillicores = detail::roleCpuMillicores(
          backend, static_cast<std::uint32_t>(isCuda ? 1 : threads));
        p.hostMemoryBytes = hostBytes;
        p.stagingBytes = stagingBytes;
        p.runtimeMemoryBytes = isCuda ? 0ULL : (profile.runtimePeakBytes + kMiB - 1) / kMiB * kMiB;
        p.workerCount = res.value("worker_count", 1U);
        p.prefillMsPerLayer = basePrefill;
        p.decodeMsPerLayer = baseDecode;
        p.coldMs = bucket->coldMs;
        p.assembledMs = bucket->assembledMs;
        p.warmMs = bucket->warmMs;
        p.bandwidthMbps = res.value("nic_mbps", bwMbps);
        if (paired) {
          if (res.at("provider") != p.provider ||
              (!training && res.at("site") != (isCuda ? "tiger" : "local")) ||
              (backend != "onnxruntime-cpu" && !isCuda))
            throw std::invalid_argument("invalid study site or provider identity");
          p.rttMs = 0.2 + (isCuda ? 2.0 * delayMs + 1.28 * jitterMs : 0.0);
          if (training)
            p.rttMs = res.at("user_rtt_ms").get<double>();
          // Explicit sensitivity assumptions. Never load these as production pilots.
          const double factor = res.at("compute_time_factor").get<double>();
          if (!std::isfinite(factor) || factor <= 0 || p.bandwidthMbps <= 0)
            throw std::invalid_argument("invalid study throughput");
          p.prefillMsPerLayer *= factor * (static_cast<double>(inputTokens) / 4.0);
          p.decodeMsPerLayer *= factor;
          if (opts.simulateRanks) {
            const auto* tp = calibration.timingFor(backend, 2, threads);
            if (!tp)
              throw std::invalid_argument("missing TP-2 timing for study backend");
            const double scaleTp = factor * (isCuda ? 1.0 : tp->threads / scale);
            p.timingByDegree[2] = {
              tp->prefillMsPerLayer * scaleTp * inputTokens / 4.0,
              tp->decodeMsPerLayer * scaleTp, tp->coldMs, tp->assembledMs, tp->warmMs,
              tp->tpSyncMs};
            if (training) {
              for (unsigned degree : {3U, 4U}) {
                const auto* measured = calibration.timingFor(backend, degree, threads);
                auto timing = p.timingByDegree.at(2);
                if (measured) {
                  const auto speed = factor * (isCuda ? 1.0 : measured->threads / scale);
                  timing = {measured->prefillMsPerLayer * speed * inputTokens / 4.0,
                            measured->decodeMsPerLayer * speed, measured->coldMs,
                            measured->assembledMs, measured->warmMs, measured->tpSyncMs};
                }
                else {
                  timing.prefillMsPerLayer *= 2.0 / degree;
                  timing.decodeMsPerLayer *= 2.0 / degree;
                }
                p.timingByDegree[degree] = timing;
              }
            }
          }
        }
        p.lossRatio = lossRatio;
        p.queueDepth = queueDepth;
        if (res.contains("estimated_wait_ms") && res.at("estimated_wait_ms").is_number())
          p.estimatedWaitMs = waitMs;
        p.cpuThrottledRatio = isCuda ? 0.0 : throttled;
        if (res.value("residency", std::string("COLD")) == "EXACT_LOADED") {
          anchors.push_back(NativeJointAnchor{
            "stage-0", 0, profile.totalLayers, 0, p.provider,
            detail::RoleResidencyTier::EXACT_LOADED});
        }
        if (training && !res.at("resident_range").is_null()) {
          const auto& range = res.at("resident_range");
          const auto first = range.at(0).get<unsigned>();
          const auto last = range.at(1).get<unsigned>();
          if (first >= last || last > profile.totalLayers || res.at("cache_pct") != 100 ||
              (res.at("material") != "loaded" && res.at("material") != "assembled"))
            throw std::invalid_argument("invalid training material");
          const auto tier = res.at("material") == "loaded" ?
            detail::RoleResidencyTier::EXACT_LOADED : detail::RoleResidencyTier::ASSEMBLED;
          anchors.push_back({"stage", first, last, 0, p.provider, tier});
        }
        providers.push_back(p);
        ++pid;
      }
      if (sawNullWait)
        waitSource = "calibrated_queue_bound";
      else if (sawZeroWait)
        waitSource = "";

      NativeJointSplitPlacementRequest req;
      req.layerProfile = profile;
      req.providers = providers;
      req.anchors = anchors;
      if (!training)
        req.edges = buildEdges(providers, topology, bwMbps, delayMs, jitterMs,
                               lossRatio, asymRatio, "complete", intraGpuBwMbps, intraGpuDelayMs);
      req.inputTokens = inputTokens;
      req.generatedTokens = generatedTokens;
      req.expectedTurns = expectedTurns;
      // Only the planner sees the supplied pilot. The independent reference
      // keeps its original base buckets and hidden execution factors.
      for (std::size_t i = 0; i < req.providers.size(); ++i) {
        auto& p = req.providers[i];
        const auto threads = row.at("resources").at(i).at("cpu_threads").get<std::uint64_t>();
        const auto* bucket = calibration.timingFor(p.backend, 1, threads);
        if (!bucket || bucket->providerCompute.empty())
          continue;
        const auto compute = bucket->computeFor(p.provider, threads, inputTokens,
                                                generatedTokens, row.value("captured_at_ms", 0ULL));
        if (compute.observedAtMs) {
          p.prefillMsPerLayer *= compute.prefillMsPerLayer / bucket->prefillMsPerLayer;
          p.decodeMsPerLayer *= compute.decodeMsPerLayer / bucket->decodeMsPerLayer;
        }
      }
      req.maxCandidates = 8;
      req.maxPolicyMs = 2000;
      // Match Reference::search exactly. Larger ranks need separate calibration.
      for (const auto& sk : NativeJointSplitPlacementCoordinator::defaultSkeletons(profile.totalLayers)) {
        const auto degree = *std::max_element(sk.stageTensorDegrees.begin(),
                                              sk.stageTensorDegrees.end());
        if (training || degree <= (opts.simulateRanks ? 2U : 1U))
          req.skeletons.push_back(sk);
      }
      const auto start = std::chrono::steady_clock::now();
      NativeJson samples;
      if (training)
        samples = observeTrainingPaths(row, req);
      if (obsState == "expired") {
        refreshExpired(req, opts.dropProbe);
        if (!req.edges.empty())
          rateSource = "SIMULATED_REFRESH";
      }
      const auto result = coordinator.run(req);
      const auto planning = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();

      // The reference sees all directions, including lost probes. Apply the
      // hidden per-machine slowdown only after the native decision is frozen.
      auto truth = req;
      truth.providers = providers;
      truth.anchors = anchors;
      if (training) {
        truth.edges.clear();
        for (const auto& path : row.at("paths")) {
          const auto& src = providers.at(path.at("src").get<size_t>()).provider;
          const auto& dst = providers.at(path.at("dst").get<size_t>()).provider;
          const auto rate = path.at("goodput_mbps").get<double>() * path.at("factor").get<double>();
          if (!(rate > 0))
            throw std::invalid_argument("invalid execution rate");
          truth.edges[{src, dst}] = {rate, path.at("rtt_ms").get<double>() + jitterMs,
                                     lossRatio, kDefaultWireOverhead, 4096, true};
        }
      }
      else {
        truth.edges = buildEdges(providers, topology, bwMbps, delayMs, jitterMs,
                                 lossRatio, asymRatio, "complete", intraGpuBwMbps, intraGpuDelayMs);
      }
      for (size_t i = 0; i < providers.size(); ++i) {
        const double factor = training ? row.at("execution_factors").at(i).get<double>() :
                                         row.at("resources").at(i).value("execution_factor", 1.0);
        if (!std::isfinite(factor) || factor <= 0)
          throw std::invalid_argument("invalid execution factor");
        truth.providers[i].prefillMsPerLayer *= factor;
        truth.providers[i].decodeMsPerLayer *= factor;
        for (auto& entry : truth.providers[i].timingByDegree) {
          entry.second.prefillMsPerLayer *= factor;
          entry.second.decodeMsPerLayer *= factor;
        }
      }
      Reference ref(truth, training);
      if (training) {
        NativeJson sample{{"scenario_id", scenarioId}, {"source", "SIM"},
                          {"model_digest", calibration.sourceDigest},
                          {"observations", std::move(samples)}, {"planning_ms", planning},
                          {"budget_exhausted", result.budgetExhausted},
                          {"actions", trainingActions(row, req, result, ref)}};
        out << nativeCanonicalJson(sample) << '\n';
        ++rowsWritten;
        continue;
      }
      ref.search(opts.simulateRanks);
      NativeJson scores = NativeJson::array();
      bool parity = true;
      double retained = std::numeric_limits<double>::infinity();
      const auto emit = [&](const std::string& name, const Best& best, bool planned) {
        const bool ok = std::isfinite(best.cost);
        NativeJson sample{
          {"schema", "ndnsf-spec295-tier-a-result-v1"}, {"scenario_id", scenarioId},
          {"split", row.at("split")}, {"strategy", name}, {"simulated_ranks", opts.simulateRanks},
          {"status", ok ? "COMPLETE" : "FAILED"}, {"cost_ms", ok ? NativeJson(best.cost) : nullptr},
          {"planning_ms", planned ? NativeJson(planning) : nullptr},
          {"context_tokens", contextTokens}, {"rate_source", rateSource}, {"wait_source", waitSource},
          {"fallback_reason", ok ? NativeJson(nullptr) : NativeJson("NO_FEASIBLE_LAYOUT")},
          {"oracle_feasible_count", ref.optimum.count}, {"candidate_count", best.count}};
        if (ok) {
          sample["layout"] = describe(best.layout);
          double setup = 0;
          ref.evaluate(best.layout, &setup);
          if (setup > best.cost)
            throw std::logic_error("amortized preparation exceeds total cost");
          sample["amortized_prepare_ms"] = setup;
          sample["service_ms"] = best.cost - setup;
        }
        if (planned) {
          sample["candidate_scores"] = scores;
          if (opts.ablate)
            sample["ablation_costs_ms"] = ablationCosts(req, result, ref);
          if (std::isfinite(retained))
            sample["best_retained_ms"] = retained;
          sample["observed_edges"] = req.edges.size();
          sample["budget_exhausted"] = result.budgetExhausted;
          sample["lease_charge_parity"] = parity;
          if (!result.candidates.empty()) {
            const auto& selected = result.candidates.front();
            sample["skeleton"] = selected.skeletonLabel;
            sample["predicted_cost_ms"] = selected.estimatedCostMs;
            sample["predicted_service_ms"] = selected.estimatedCostMs - selected.estimatedPrepareMs;
            if (!ok) sample["fallback_reason"] = "FALSE_ADMIT";
            if (ok && ref.optimum.count && best.cost + 1e-5 < ref.optimum.cost)
              throw std::logic_error("chosen candidate outside reference domain");
          }
          else if (ref.optimum.count) {
            sample["fallback_reason"] = obsState == "expired" ? "EXPIRED_LINKS" : "FALSE_REJECT";
          }
        }
        out << nativeCanonicalJson(sample) << '\n';
        ++rowsWritten;
      };
      Best joint;
      for (const auto& candidate : result.candidates) {
        const auto layout = readLayout(candidate, req);
        const auto cost = ref.evaluate(layout);
        scores.push_back({candidate.estimatedCostMs, cost});
        retained = std::min(retained, cost);
        if (!joint.count) {
          joint.cost = cost;
          joint.layout = layout;
        }
        ++joint.count;
        for (const auto& role : candidate.roles) {
          const auto charge = detail::roleHostMemoryCharge(
            profile.sourceLimitBytes, role.stagingBytes, role.backend,
            (profile.runtimePeakBytes + kMiB - 1) / kMiB);
          parity &= charge && charge->hostBytes == role.hostBytes &&
                    charge->stagingBytes == role.stagingBytes;
          if (role.backend == "onnxruntime-cuda") {
            const auto found = std::find_if(req.providers.begin(), req.providers.end(),
              [&](const auto& p) { return p.provider == role.provider; });
            if (found != req.providers.end()) {
              const double share = role.tensorDegree == 1 ? 1.0 :
                static_cast<double>(role.rankWeight) / (1 + layout.secondWeight);
              const auto vram = profile.deviceBytes(
                role.layerEnd - role.layerBegin, inputTokens + generatedTokens,
                role.layerBegin == 0, role.layerEnd == profile.totalLayers,
                share);
              parity &= (vram <= found->deviceMemoryBytes);
            }
          }
        }
        parity &= std::isfinite(cost);
      }
      if (!parity) ++parityFailures;
      emit("spec295-joint", joint, true);
      emit("oracle-best", ref.optimum, false);
      for (const auto* baseline : {"single", "pp-equal", "pp-3-equal", "pp-4-equal"})
        emit(baseline, ref.fixed[baseline], false);
      if (opts.simulateRanks) {
        emit("tp-2-sym", ref.fixed["tp-2-sym"], false);
        emit("tp-2-asym", ref.fixed["tp-2-asym"], false);
      }
    }

    out.flush();
    if (!out)
      throw std::runtime_error("incomplete Tier A output");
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
