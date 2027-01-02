#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeJointSplitPlacementCoordinator.hpp"
#include "detail/placement-host-memory.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace ndnsf::di {
namespace {

constexpr double INF = std::numeric_limits<double>::infinity();
constexpr double LOSS_RETX_BETA = 1.0;
constexpr double MIN_RETX_RTT_MS = 1.0;
constexpr double SEGMENT_PAYLOAD_BYTES = 1200.0;
constexpr std::uint64_t FEEDBACK_TOKEN_BYTES = 64;
constexpr std::size_t MAX_SEQUENCE_ENUMERATION = 20000;
constexpr std::size_t MAX_FRONTIER_STATES = 32;

std::uint64_t
checkedAdd(std::uint64_t left, std::uint64_t right, const char* what)
{
  if (left > std::numeric_limits<std::uint64_t>::max() - right)
    throw std::overflow_error(std::string(what) + " overflows uint64");
  return left + right;
}

std::uint64_t
checkedMul(std::uint64_t left, std::uint64_t right, const char* what)
{
  if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left)
    throw std::overflow_error(std::string(what) + " overflows uint64");
  return left * right;
}

} // namespace

void
NativeJointSkeleton::validate() const
{
  if (stageCount == 0 || stageCount > 4)
    throw std::invalid_argument("joint skeleton stage count is out of range");
  if (stageTensorDegrees.size() != stageCount)
    throw std::invalid_argument("joint skeleton tensor degree cover is incomplete");
  if (!stageRankWeights.empty() && stageRankWeights.size() != stageCount)
    throw std::invalid_argument("joint skeleton rank weight cover is incomplete");
  for (std::size_t i = 0; i < stageCount; ++i) {
    const auto degree = stageTensorDegrees[i];
    if (degree == 0 || degree > 4)
      throw std::invalid_argument("joint skeleton tensor degree is out of range");
    if (!stageRankWeights.empty()) {
      const auto& weights = stageRankWeights[i];
      if (weights.size() != degree ||
          std::any_of(weights.begin(), weights.end(),
                      [](auto weight) { return weight == 0; }))
        throw std::invalid_argument("joint skeleton rank weights disagree with degree");
    }
  }
  if (mode == NativeJointSkeletonMode::SINGLE &&
      (stageCount != 1 || stageTensorDegrees.front() != 1))
    throw std::invalid_argument("joint skeleton SINGLE must be one unsharded stage");
  if (mode == NativeJointSkeletonMode::TENSOR_PARALLEL &&
      (stageCount != 1 || stageTensorDegrees.front() < 2))
    throw std::invalid_argument("joint skeleton TENSOR_PARALLEL needs one sharded stage");
  if (mode == NativeJointSkeletonMode::PIPELINE &&
      (stageCount < 2 ||
       std::any_of(stageTensorDegrees.begin(), stageTensorDegrees.end(),
                   [](auto degree) { return degree != 1; })))
    throw std::invalid_argument("joint skeleton PIPELINE needs unsharded stages");
  if (mode == NativeJointSkeletonMode::HYBRID &&
      (stageCount < 2 ||
       std::none_of(stageTensorDegrees.begin(), stageTensorDegrees.end(),
                    [](auto degree) { return degree > 1; })))
    throw std::invalid_argument("joint skeleton HYBRID needs a sharded stage");
}

bool
NativeJointLayerResourceProfile::mayFitRole(const NativeJointProviderProfile& p) const
{
  if (!p.acceptsRoles || !p.roleCpuMillicores || p.cpuMillicores < p.roleCpuMillicores ||
      !p.hostMemoryBytes || !p.stagingBytes ||
      !(p.prefillMsPerLayer > 0) || !(p.decodeMsPerLayer > 0))
    return false;
  const bool isCuda = detail::isCudaBackend(p.backend);
  if (isCuda) {
    if (p.deviceId.rfind("cuda:", 0) != 0 || p.deviceMemoryBytes == 0 ||
        p.totalDeviceMemoryBytes < p.deviceMemoryBytes)
      return false;
  }
  else if (p.hostMemoryBytes < p.runtimeMemoryBytes) {
    return false;
  }
  if (!sourceLimitBytes)
    return true;

  // Even a fractional tensor rank stages the source. Zero consumed weights
  // give a lower bound without assuming a cut, rank ratio or endpoint role.
  const auto minimumPeak = pipelineMemory ? runtimeFixedDeviceBytes : runtimePeakBytes;
  const auto floor = pipelineMemory && !assemblyLimitBytes ? 0 :
    detail::roleMaxAssembledBytes(0, minimumPeak, assemblyLimitBytes);
  return p.stagingBytes >= floor && p.hostMemoryBytes >= sourceLimitBytes &&
         p.hostMemoryBytes - sourceLimitBytes >= floor;
}

void
NativeJointLayerResourceProfile::validate() const
{
  if (totalLayers == 0 || totalLayers > 4096)
    throw std::invalid_argument("joint layer profile layer count is out of range");
  if (weightBytesPerLayer == 0 || hiddenBytes == 0)
    throw std::invalid_argument("joint layer profile weight or hidden width is missing");
  if (assemblyHeadroomFactor < 1.0 || !std::isfinite(assemblyHeadroomFactor))
    throw std::invalid_argument("joint layer profile assembly headroom is invalid");
}

std::uint64_t
NativeJointLayerResourceProfile::assembledBytes(std::uint64_t layers,
                                                std::uint64_t contextTokens) const
{
  if (layers > totalLayers)
    throw std::invalid_argument("joint stage layer count exceeds the model");
  const auto weight = checkedMul(weightBytesPerLayer, layers, "joint stage weight bytes");
  // KV scales with the stage's layer share and the expected context length.
  const auto kvPerLayer = checkedMul(kvBytesPerTokenFullModel, contextTokens,
                                     "joint stage KV bytes");
  const auto kv = checkedMul(kvPerLayer, layers, "joint stage KV bytes") / totalLayers;
  const auto act = checkedMul(activationBytesPerLayer, layers, "joint stage activation bytes");
  const auto ws = checkedMul(workspaceBytesPerLayer, layers, "joint stage workspace bytes");
  const auto trans = checkedMul(transientBytesPerLayer, layers, "joint stage transient bytes");
  auto base = weight;
  base = checkedAdd(base, kv, "joint stage bytes");
  base = checkedAdd(base, act, "joint stage bytes");
  base = checkedAdd(base, ws, "joint stage bytes");
  base = checkedAdd(base, trans, "joint stage bytes");
  base = checkedAdd(base, fixedBytes, "joint stage bytes");
  base = checkedAdd(base, embeddingBytes, "joint stage bytes");
  base = checkedAdd(base, headBytes, "joint stage bytes");
  const auto scaled = static_cast<std::uint64_t>(
    std::ceil(static_cast<double>(base) * assemblyHeadroomFactor));
  const auto withOverhead = checkedAdd(scaled, perStageOverheadBytes,
                                       "joint stage assembled bytes");
  return std::max(withOverhead, base);
}

std::uint64_t
NativeJointLayerResourceProfile::hostBytes(std::uint64_t layers,
                                           std::uint64_t contextTokens,
                                           std::uint64_t runtimeMemoryBytes) const
{
  const auto assembled = assembledBytes(layers, contextTokens);
  const auto weight = checkedMul(weightBytesPerLayer, layers, "joint stage source bytes");
  const auto fixed = checkedAdd(embeddingBytes, headBytes, "joint stage fixed bytes");
  const auto source = checkedAdd(weight, fixed, "joint stage source bytes");
  const auto material = checkedAdd(source, assembled, "joint stage host bytes");
  return std::max(material, runtimeMemoryBytes);
}

std::uint64_t
NativeJointLayerResourceProfile::deviceBytes(std::uint64_t layers,
                                             std::uint64_t contextTokens,
                                             bool isFirst, bool isLast,
                                             double rankFraction) const
{
  if (layers > totalLayers)
    throw std::invalid_argument("joint stage layer count exceeds the model");
  if (!std::isfinite(rankFraction) || rankFraction <= 0.0 || rankFraction > 1.0)
    throw std::invalid_argument("joint stage rank fraction is out of range");
  const auto weight = static_cast<std::uint64_t>(
    std::ceil(static_cast<double>(checkedMul(weightBytesPerLayer, layers,
                                             "joint device weight bytes")) * rankFraction));
  const auto kvFull = checkedMul(
    checkedMul(kvBytesPerTokenFullModel, contextTokens, "joint device KV bytes"),
    layers, "joint device KV bytes") / totalLayers;
  const auto kv = static_cast<std::uint64_t>(std::ceil(static_cast<double>(kvFull) * rankFraction));
  const auto fixed = checkedAdd(isFirst ? embeddingBytes : 0,
                                isLast ? checkedAdd(headBytes, isFirst ? 0 : tiedHeadBytes,
                                                    "joint device tied head bytes") : 0,
                                "joint device fixed bytes");
  auto base = weight;
  base = checkedAdd(base, kv, "joint device bytes");
  base = checkedAdd(base, fixed, "joint device bytes");
  if (runtimeFixedDeviceBytes > 0) {
    // Catalog-sourced runtimeFixedDeviceBytes already covers full runtime
    // activation/workspace/transient overhead; do not double-count per-layer terms.
    base = checkedAdd(base, runtimeFixedDeviceBytes, "joint device bytes");
  }
  else {
    base = checkedAdd(base, checkedMul(activationBytesPerLayer, layers,
                                       "joint device activation bytes"), "joint device bytes");
    base = checkedAdd(base, checkedMul(workspaceBytesPerLayer, layers,
                                       "joint device workspace bytes"), "joint device bytes");
    base = checkedAdd(base, checkedMul(transientBytesPerLayer, layers,
                                       "joint device transient bytes"), "joint device bytes");
  }
  const double headroom = (std::isfinite(deviceHeadroomFactor) && deviceHeadroomFactor >= 1.0)
    ? deviceHeadroomFactor : 1.0;
  const auto scaled = std::max(base,
    static_cast<std::uint64_t>(std::ceil(static_cast<double>(base) * headroom)));
  constexpr std::uint64_t kMiB = 1ULL << 20;
  if (scaled > std::numeric_limits<std::uint64_t>::max() - (kMiB - 1))
    throw std::overflow_error("joint device bytes overflow uint64");
  return ((scaled + kMiB - 1) / kMiB) * kMiB;
}

std::string
nativeJointSkeletonLabel(const NativeJointSkeleton& skeleton)
{
  skeleton.validate();
  std::ostringstream out;
  switch (skeleton.mode) {
    case NativeJointSkeletonMode::SINGLE: out << "Single"; break;
    case NativeJointSkeletonMode::PIPELINE: out << "PP-" << skeleton.stageCount; break;
    case NativeJointSkeletonMode::TENSOR_PARALLEL:
      out << "TP-" << skeleton.stageTensorDegrees.front();
      if (!skeleton.stageRankWeights.empty()) {
        out << "(";
        const auto& weights = skeleton.stageRankWeights.front();
        for (std::size_t i = 0; i < weights.size(); ++i) {
          if (i != 0) out << ":";
          out << weights[i];
        }
        out << ")";
      }
      break;
    case NativeJointSkeletonMode::HYBRID:
      out << "Hybrid(";
      for (std::size_t i = 0; i < skeleton.stageTensorDegrees.size(); ++i) {
        if (i != 0) out << "-";
        out << skeleton.stageTensorDegrees[i];
      }
      out << ")";
      break;
  }
  return out.str();
}

std::vector<NativeJointSkeleton>
NativeJointSplitPlacementCoordinator::defaultSkeletons(std::uint64_t layers)
{
  std::vector<NativeJointSkeleton> result;
  result.push_back({NativeJointSkeletonMode::SINGLE, 1, {1}, {}});
  for (std::size_t stages = 2; stages <= 4; ++stages) {
    if (layers < stages) break;
    result.push_back({NativeJointSkeletonMode::PIPELINE, stages,
                      std::vector<std::uint64_t>(stages, 1), {}});
  }
  if (layers >= 2) {
    // TP-2 symmetric plus the maintained asymmetric 1:2 and 1:3 rank weights.
    result.push_back({NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {2}, {{1, 1}}});
    result.push_back({NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {2}, {{1, 2}}});
    result.push_back({NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {2}, {{1, 3}}});
    // Higher-degree symmetric tensor parallelism when enough Providers exist.
    result.push_back({NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {3}, {{1, 1, 1}}});
    result.push_back({NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {4}, {{1, 1, 1, 1}}});
    // Hybrid: one tensor-parallel stage plus one pipeline stage.
    result.push_back({NativeJointSkeletonMode::HYBRID, 2, {2, 1}, {{1, 1}, {1}}});
    result.push_back({NativeJointSkeletonMode::HYBRID, 2, {1, 2}, {{1}, {1, 1}}});
  }
  return result;
}

NativeJointSplitPlacementCoordinator::NativeJointSplitPlacementCoordinator(
  std::size_t maxStages, std::size_t maxProviders)
  : m_maxStages(std::max<std::size_t>(1, std::min<std::size_t>(maxStages, 4)))
  , m_maxProviders(std::max<std::size_t>(1, std::min<std::size_t>(maxProviders, 16)))
{
}

namespace {

struct ProviderRuntime
{
  const NativeJointProviderProfile* profile = nullptr;
  std::uint64_t cpu = 0;
  std::uint64_t host = 0;
  std::uint64_t staging = 0;
};

struct RoleRuntime
{
  std::uint64_t layerBegin = 0;
  std::uint64_t layerEnd = 0;
  std::uint64_t rank = 0;
  std::size_t providerIndex = 0;
  std::uint64_t cpu = 0;
  std::uint64_t host = 0;
  std::uint64_t staging = 0;
  double prepareMs = 0.0;
  double waitMs = 0.0;
  std::uint64_t tensorDegree = 1;
  std::uint64_t rankWeight = 1;
};

struct StageRuntime
{
  std::uint64_t materialBytes = 0;
  std::uint64_t layerBegin = 0;
  std::uint64_t layerEnd = 0;
  std::vector<std::size_t> providers;
  std::vector<std::uint64_t> rankWeights;
  std::vector<RoleRuntime> roles;
  double prefillMs = 0.0;
  double decodeMs = 0.0;
  double prepareMs = 0.0;
  double waitMs = 0.0;
};

struct Solver
{
  const NativeJointSplitPlacementRequest& request;
  std::vector<ProviderRuntime> providers;
  double contextTokens = 0.0;
  std::size_t maxStages = 4;
  const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

  bool
  expired() const
  {
    return std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count() >= request.maxPolicyMs;
  }

  explicit Solver(const NativeJointSplitPlacementRequest& value,
                  std::size_t maxStagesValue = 4)
    : request(value), maxStages(maxStagesValue)
  {
    request.layerProfile.validate();
    if (request.providers.empty() || request.providers.size() > 16)
      throw std::invalid_argument("joint coordinator provider roster is out of range");
    if (request.expectedTurns == 0 || request.inputTokens == 0 ||
        request.generatedTokens == 0)
      throw std::invalid_argument("joint coordinator workload bounds are invalid");
    if (request.maxCandidates == 0 || !std::isfinite(request.maxPolicyMs) || request.maxPolicyMs <= 0)
      throw std::invalid_argument("joint coordinator budget is invalid");
    contextTokens = static_cast<double>(request.inputTokens + request.generatedTokens);
    std::set<std::string> seen;
    for (const auto& profile : request.providers) {
      if (profile.provider.empty() || !seen.insert(profile.provider).second)
        throw std::invalid_argument("joint coordinator provider identity is empty or duplicated");
      ProviderRuntime runtime;
      runtime.profile = &profile;
      runtime.cpu = profile.cpuMillicores;
      runtime.host = profile.hostMemoryBytes;
      runtime.staging = profile.stagingBytes;
      if (!std::isfinite(profile.rttMs) || profile.rttMs < 0)
        throw std::invalid_argument("invalid joint requester RTT");
      if (profile.estimatedWaitMs &&
          (!std::isfinite(*profile.estimatedWaitMs) || *profile.estimatedWaitMs < 0.0))
        throw std::invalid_argument("joint coordinator provider wait estimate is invalid");
      providers.push_back(runtime);
    }
  }

  std::size_t providerIndex(const std::string& name) const
  {
    for (std::size_t i = 0; i < request.providers.size(); ++i)
      if (request.providers[i].provider == name) return i;
    return request.providers.size();
  }

  /** Directed transfer cost from `from` to `to` for `payloadBytes`, or INF when
   * no measured observation exists for a cross-provider direction. */
  double
  transferMs(std::size_t from, std::size_t to, double payloadBytes) const
  {
    if (from == to) return 0.0;
    if (payloadBytes <= 0.0) return 0.0;
    const auto& source = *providers[from].profile;
    const auto& target = *providers[to].profile;
    const auto found = request.edges.find({source.provider, target.provider});
    if (found == request.edges.end()) return INF;
    const auto& edge = found->second;
    if (!edge.measured || edge.bandwidthMbps <= 0.0 || edge.rttMs <= 0.0 ||
        edge.lossRatio < 0.0 || edge.lossRatio >= 1.0 ||
        edge.wireOverheadRatio < 1.0 || !std::isfinite(edge.bandwidthMbps) ||
        !std::isfinite(edge.rttMs) || !std::isfinite(edge.lossRatio) ||
        !std::isfinite(edge.wireOverheadRatio))
      return INF;
    double rate = edge.bandwidthMbps;
    if (source.bandwidthMbps > 0.0) rate = std::min(rate, source.bandwidthMbps);
    if (target.bandwidthMbps > 0.0) rate = std::min(rate, target.bandwidthMbps);
    if (rate <= 0.0) return INF;
    const auto wireBytes = payloadBytes * edge.wireOverheadRatio;
    const auto transmission = 8.0 * wireBytes / (1000.0 * rate);
    const auto segments = std::ceil(wireBytes / SEGMENT_PAYLOAD_BYTES);
    const auto loss = std::min(edge.lossRatio, 0.5);
    const auto retransmission = segments * (edge.lossRatio / (1.0 - loss)) *
      LOSS_RETX_BETA * std::max(edge.rttMs, MIN_RETX_RTT_MS);
    const auto total = edge.rttMs + transmission + retransmission;
    return std::isfinite(total) && total >= 0.0 ? total : INF;
  }

  const NativeJointAnchor*
  findAnchor(std::size_t provider, std::uint64_t begin, std::uint64_t end,
             std::uint64_t rank, std::size_t degree) const
  {
    const auto& providerName = providers[provider].profile->provider;
    const NativeJointAnchor* best = nullptr;
    for (const auto& anchor : request.anchors) {
      if (!anchor.provider.empty() && anchor.provider != providerName) continue;
      if (anchor.degree != degree) continue;
      if (anchor.layerBegin != begin || anchor.layerEnd != end || anchor.rank != rank)
        continue;
      if (!best || static_cast<int>(anchor.tier) > static_cast<int>(best->tier))
        best = &anchor;
    }
    return best;
  }

  double
  prepareMs(std::size_t provider, std::uint64_t begin, std::uint64_t end,
            std::uint64_t rank, std::size_t degree) const
  {
    const auto& profile = *providers[provider].profile;
    const auto degIt = degree > 1 ? profile.timingByDegree.find(degree) :
      profile.timingByDegree.end();
    const bool hasDeg = degIt != profile.timingByDegree.end();
    const double cold = hasDeg && degIt->second.coldMs > 0.0 ?
      degIt->second.coldMs : profile.coldMs;
    const double assembled = hasDeg && degIt->second.assembledMs > 0.0 ?
      degIt->second.assembledMs : profile.assembledMs;
    const double warm = hasDeg && degIt->second.warmMs > 0.0 ?
      degIt->second.warmMs : profile.warmMs;
    double acquisition = 0;
    if (const auto* anchor = findAnchor(provider, begin, end, rank, degree)) {
      if (anchor->tier == detail::RoleResidencyTier::EXACT_LOADED) {
        if (warm > 0.0) return warm;
        if (assembled > 0.0) return assembled;
      }
      else if (anchor->tier == detail::RoleResidencyTier::ASSEMBLED) {
        if (assembled > 0.0) return assembled;
      }
      else {
        acquisition = anchor->acquisitionMs;
      }
    }
    if (degree == 1) {
      const auto fit = profile.pipelineColdMs.find({begin, end});
      if (fit != profile.pipelineColdMs.end())
        return acquisition + fit->second;
    }
    if (cold > 0.0) return acquisition + cold;
    if (assembled > 0.0) return acquisition + assembled;
    return acquisition + std::max(0.0, warm);
  }

  double
  pipelineBytes(std::uint64_t cut) const
  {
    const auto& profile = request.layerProfile;
    const auto& facts = profile.pipelineBytesPerToken;
    return static_cast<double>(cut < facts.size() && facts[cut] ? facts[cut] : profile.hiddenBytes);
  }

  /** Build one stage's roles and compute/memory costs. Returns false when the
   * stage cannot fit any involved provider. */
  bool buildStage(std::uint64_t begin, std::uint64_t end,
                  const std::vector<std::size_t>& stageProviders,
                  const std::vector<std::uint64_t>& weights,
                  bool isFirst, bool isLast, StageRuntime& out,
                  bool admissionOnly = false) const
  {
    if (begin >= end || stageProviders.empty() ||
        stageProviders.size() != weights.size())
      return false;
    const auto layers = end - begin;
    const auto& layerProfile = request.layerProfile;
    std::uint64_t weightTotal = 0;
    for (const auto weight : weights)
      weightTotal = checkedAdd(weightTotal, weight, "joint rank weight");
    if (weightTotal == 0) return false;
    out.layerBegin = begin;
    out.layerEnd = end;
    out.providers = stageProviders;
    out.rankWeights = weights;
    out.roles.clear();
    double maxPrefill = 0.0;
    double maxDecode = 0.0;
    double maxPrepare = 0.0;
    double maxWait = 0.0;
    bool allMeasuredDegree = stageProviders.size() > 1;
    double minMeasuredSyncMs = std::numeric_limits<double>::infinity();
    // Tensor-parallel stages synchronize partial activations every layer and
    // require a homogeneous execution backend within the stage. Pipeline and
    // hybrid stages may freely mix CPU and CUDA across distinct stages.
    if (stageProviders.size() > 1) {
      const auto& firstBackend = providers[stageProviders.front()].profile->backend;
      for (std::size_t r = 1; r < stageProviders.size(); ++r) {
        if (providers[stageProviders[r]].profile->backend != firstBackend)
          return false;
      }
    }
    // Use the same source interval and rank peak in search and post-ACK admission.
    std::optional<NativeJointLayerResourceProfile::PipelineMemory> exact;
    if (stageProviders.size() == 1 && layerProfile.pipelineMemory) {
      exact = layerProfile.pipelineMemory(begin, end);
    }
    else if (stageProviders.size() > 1 && layerProfile.tensorMemory) {
      try {
        exact = layerProfile.tensorMemory(begin, end, weights);
      }
      catch (const std::invalid_argument&) {
        // A mixed-attention cut may lack one of the required tensor axes.
        return false;
      }
    }
    for (std::size_t rank = 0; rank < stageProviders.size(); ++rank) {
      const auto provider = stageProviders[rank];
      if (provider >= providers.size()) return false;
      const auto& runtime = providers[provider];
      const auto& profile = *runtime.profile;
      const auto fraction = static_cast<double>(weights[rank]) /
                            static_cast<double>(weightTotal);
      // Weight and KV bytes follow the rank's shard fraction; working set and
      // boundary fixed terms stay conservative per rank.
      const auto weightBytes = static_cast<std::uint64_t>(
        std::ceil(static_cast<double>(checkedMul(layerProfile.weightBytesPerLayer,
                                                 layers, "joint rank weight bytes")) *
                  fraction));
      const auto kvFull = checkedMul(
        checkedMul(layerProfile.kvBytesPerTokenFullModel,
                   static_cast<std::uint64_t>(std::ceil(contextTokens)),
                   "joint rank KV bytes"),
        layers, "joint rank KV bytes") / layerProfile.totalLayers;
      const auto kvBytes = static_cast<std::uint64_t>(
        std::ceil(static_cast<double>(kvFull) * fraction));
      auto base = weightBytes;
      base = checkedAdd(base, kvBytes, "joint rank bytes");
      base = checkedAdd(base, checkedMul(layerProfile.activationBytesPerLayer, layers,
                                         "joint rank activation bytes"), "joint rank bytes");
      base = checkedAdd(base, checkedMul(layerProfile.workspaceBytesPerLayer, layers,
                                         "joint rank workspace bytes"), "joint rank bytes");
      base = checkedAdd(base, checkedMul(layerProfile.transientBytesPerLayer, layers,
                                         "joint rank transient bytes"), "joint rank bytes");
      const auto fixed = checkedAdd(isFirst ? layerProfile.embeddingBytes : 0,
                                    isLast ? checkedAdd(layerProfile.headBytes,
                                                        isFirst ? 0 : layerProfile.tiedHeadBytes,
                                                        "joint rank tied head bytes") : 0,
                                    "joint rank fixed bytes");
      base = checkedAdd(base, fixed, "joint rank bytes");
      const auto scaled = static_cast<std::uint64_t>(
        std::ceil(static_cast<double>(base) * layerProfile.assemblyHeadroomFactor));
      auto assembled = std::max(
        checkedAdd(scaled, layerProfile.perStageOverheadBytes, "joint rank assembled bytes"),
        base);
      auto consumed = checkedAdd(weightBytes, fixed, "joint rank source bytes");
      auto peak = layerProfile.runtimePeakBytes;
      if (exact) {
        consumed = exact->initializerBytes;
        peak = exact->peakBytes;
      }
      out.materialBytes = std::max(out.materialBytes, consumed);
      auto source = consumed;
      if (layerProfile.sourceLimitBytes != 0) {
        source = layerProfile.sourceLimitBytes;
        assembled = exact && !consumed ? layerProfile.assemblyLimitBytes :
          detail::roleMaxAssembledBytes(consumed, peak, layerProfile.assemblyLimitBytes);
      }
      const auto material = checkedAdd(source, assembled, "joint rank host bytes");
      const bool isCuda = detail::isCudaBackend(profile.backend);
      constexpr auto mib = 1ULL << 20;
      const auto peakMiB = peak / mib + (peak % mib != 0);
      if (exact && peakMiB > std::numeric_limits<std::uint64_t>::max() / mib)
        return false;
      if (isCuda) {
        const auto vramBytes = exact ? peakMiB * mib : layerProfile.deviceBytes(
          layers, static_cast<std::uint64_t>(std::ceil(contextTokens)),
          isFirst, isLast, fraction);
        if (profile.deviceId.rfind("cuda:", 0) != 0 || !profile.deviceMemoryBytes ||
            profile.deviceMemoryBytes > profile.totalDeviceMemoryBytes ||
            vramBytes > profile.deviceMemoryBytes)
          return false;
      }
      // Match detail::roleHostMemoryCharge: CUDA runtime memory lives in VRAM,
      // so host RAM carries only source + assembled material.
      const std::uint64_t runtimeBytes = exact ? peakMiB * mib : profile.runtimeMemoryBytes;
      const auto host = isCuda ? material : std::max(material, runtimeBytes);
      const auto cpu = profile.roleCpuMillicores;
      if (cpu == 0 || cpu > runtime.cpu || host > runtime.host ||
          assembled > runtime.staging)
        return false;
      RoleRuntime role;
      role.layerBegin = begin;
      role.layerEnd = end;
      role.rank = rank;
      role.providerIndex = provider;
      role.cpu = cpu;
      role.host = host;
      role.staging = assembled;
      if (admissionOnly) {
        role.tensorDegree = stageProviders.size();
        role.rankWeight = weights[rank];
        out.roles.push_back(role);
        continue;
      }
      role.prepareMs = prepareMs(provider, begin, end, rank, stageProviders.size());
      const double rankLayers = fraction * static_cast<double>(layers);
      double prefill = rankLayers * profile.prefillMsPerLayer;
      double decode = rankLayers * profile.decodeMsPerLayer;
      const auto degree = stageProviders.size();
      if (degree > 1) {
        const auto degIt = profile.timingByDegree.find(degree);
        if (degIt != profile.timingByDegree.end() &&
            degIt->second.prefillMsPerLayer > 0.0 &&
            degIt->second.decodeMsPerLayer > 0.0) {
          const double scale = fraction * static_cast<double>(degree);
          prefill = scale * static_cast<double>(layers) * degIt->second.prefillMsPerLayer +
            static_cast<double>(layers) * degIt->second.tpSyncMs;
          decode = scale * static_cast<double>(layers) * degIt->second.decodeMsPerLayer +
            static_cast<double>(layers) * degIt->second.tpSyncMs;
          minMeasuredSyncMs = std::min(minMeasuredSyncMs, degIt->second.tpSyncMs);
        }
        else {
          allMeasuredDegree = false;
        }
      }
      role.waitMs = profile.estimatedWaitMs.value_or(detail::calibratedQueueWait(
        prefill, decode, request.generatedTokens, profile.queueDepth, profile.workerCount));
      role.tensorDegree = stageProviders.size();
      role.rankWeight = weights[rank];
      out.roles.push_back(role);
      maxPrefill = std::max(maxPrefill, prefill);
      maxDecode = std::max(maxDecode, decode);
      maxPrepare = std::max(maxPrepare, role.prepareMs);
      maxWait = std::max(maxWait, role.waitMs);
    }
    if (admissionOnly) return true;
    // A tensor-parallel stage runs an all-reduce per layer over its ranks.
    double collectivePrefill = 0.0;
    double collectiveDecode = 0.0;
    if (stageProviders.size() > 1) {
      for (std::size_t i = 0; i < stageProviders.size(); ++i) {
        for (std::size_t j = 0; j < stageProviders.size(); ++j) {
          if (i == j) continue;
          const auto prefill = transferMs(stageProviders[i], stageProviders[j],
            static_cast<double>(layerProfile.hiddenBytes) *
              static_cast<double>(request.inputTokens));
          const auto decode = transferMs(stageProviders[i], stageProviders[j],
            static_cast<double>(layerProfile.hiddenBytes));
          if (!std::isfinite(prefill) || !std::isfinite(decode)) return false;
          collectivePrefill = std::max(collectivePrefill, prefill);
          collectiveDecode = std::max(collectiveDecode, decode);
        }
      }
    }
    // Measured per-degree timings only capture compute + baseline sync from the
    // calibration network. Add any live excess collective transfer time so a
    // fast-LAN TP calibration cannot hide WAN RTT/bandwidth penalties.
    const double baselineSync =
      allMeasuredDegree && std::isfinite(minMeasuredSyncMs) ? minMeasuredSyncMs : 0.0;
    const double extraPrefill = allMeasuredDegree
      ? std::max(0.0, collectivePrefill - baselineSync)
      : collectivePrefill;
    const double extraDecode = allMeasuredDegree
      ? std::max(0.0, collectiveDecode - baselineSync)
      : collectiveDecode;
    out.prefillMs = maxPrefill + static_cast<double>(layers) * extraPrefill;
    out.decodeMs = maxDecode + static_cast<double>(layers) * extraDecode;
    out.prepareMs = maxPrepare;
    out.waitMs = maxWait;
    if (!std::isfinite(out.prefillMs) || !std::isfinite(out.decodeMs))
      return false;
    return true;
  }

  /** Cross-stage transfer time: every producer rank sends to every consumer
   * rank (the conservative worst case for a hybrid stage boundary). */
  double
  boundaryMs(const StageRuntime& producer, const StageRuntime& consumer,
             std::uint64_t sequenceTokens) const
  {
    double worst = 0.0;
    for (const auto& source : producer.roles) {
      for (const auto& target : consumer.roles) {
        const auto payload = pipelineBytes(producer.layerEnd) * static_cast<double>(sequenceTokens);
        const auto ms = transferMs(source.providerIndex, target.providerIndex, payload);
        if (!std::isfinite(ms)) return INF;
        worst = std::max(worst, ms);
      }
    }
    return worst;
  }

  double
  feedbackMs(const StageRuntime& first, const StageRuntime& last) const
  {
    // Decode feeds the sampled token from the egress rank back to the ingress
    // rank, so a cross-provider loop pays one directed transfer per token.
    const auto source = last.roles.back().providerIndex;
    const auto target = first.roles.front().providerIndex;
    return transferMs(source, target, static_cast<double>(FEEDBACK_TOKEN_BYTES));
  }

  NativeJointCandidate
  finishCandidate(NativeJointSkeletonMode mode,
                  const std::vector<StageRuntime>& stages,
                  const NativeJointSkeleton& skeleton, std::uint32_t skeletonIndex,
                  bool mergedAdjacent, bool admissionOnly = false) const
  {
    NativeJointCandidate candidate;
    candidate.mode = mode;
    candidate.skeletonIndex = skeletonIndex;
    candidate.skeletonLabel = nativeJointSkeletonLabel(skeleton);
    candidate.mergedAdjacentStages = mergedAdjacent;
    double prefill = 0.0;
    double decode = 0.0;
    double prepare = 0.0;
    double wait = 0.0;
    double transfer = 0.0;
    double control = 0.0;
    for (std::size_t s = 0; s < stages.size(); ++s) {
      const auto& stage = stages[s];
      const auto base = "stage-" + std::to_string(s);
      candidate.stageOrder.push_back(base);
      candidate.stageLayers.emplace_back(stage.layerBegin, stage.layerEnd);
      std::string providerLabel;
      for (std::size_t rank = 0; rank < stage.roles.size(); ++rank) {
        const auto& role = stage.roles[rank];
        NativeJointRolePlacement placement;
        placement.stage = base;
        placement.role = stage.roles.size() == 1 ? base : base + "/Rank/" + std::to_string(rank);
        placement.rank = rank;
        placement.layerBegin = role.layerBegin;
        placement.layerEnd = role.layerEnd;
        control = std::max(control, providers[role.providerIndex].profile->rttMs);
        placement.provider = providers[role.providerIndex].profile->provider;
        placement.backend = providers[role.providerIndex].profile->backend;
        placement.deviceId = providers[role.providerIndex].profile->deviceId;
        placement.cpuMillicores = role.cpu;
        placement.hostBytes = role.host;
        placement.stagingBytes = role.staging;
        placement.estimatedWaitMs = role.waitMs;
        placement.tensorDegree = role.tensorDegree;
        placement.rankWeight = role.rankWeight;
        candidate.roles.push_back(std::move(placement));
        if (!providerLabel.empty()) providerLabel += "+";
        providerLabel += providers[role.providerIndex].profile->provider;
      }
      candidate.stageProviders.push_back(std::move(providerLabel));
      if (admissionOnly) continue;
      prefill += stage.prefillMs;
      decode += stage.decodeMs;
      prepare = std::max(prepare, stage.prepareMs);
      // A sequence uses distinct Providers, which drain their queues concurrently.
      wait = std::max(wait, stage.waitMs);
      if (s != 0) {
        const auto forward = boundaryMs(stages[s - 1], stage, request.inputTokens);
        const auto forwardDecode = boundaryMs(stages[s - 1], stage, 1);
        if (!std::isfinite(forward) || !std::isfinite(forwardDecode)) return {};
        prefill += forward;
        decode += forwardDecode;
        transfer += forward + forwardDecode * static_cast<double>(request.generatedTokens - 1);
      }
    }
    if (admissionOnly) return candidate;
    const auto feedback = feedbackMs(stages.front(), stages.back());
    if (!std::isfinite(feedback)) return {};
    decode += feedback;
    const auto decodeSteps = static_cast<double>(request.generatedTokens - 1);
    const auto amortizedPrepare = prepare / static_cast<double>(request.expectedTurns);
    candidate.estimatedPrepareMs = amortizedPrepare;
    candidate.estimatedQueueWaitMs = wait;
    candidate.estimatedPrefillMs = prefill;
    candidate.estimatedDecodeMs = decode * decodeSteps;
    candidate.estimatedTransferMs = transfer + feedback * decodeSteps;
    const auto cost = control + amortizedPrepare + wait + prefill + decode * decodeSteps;
    if (!std::isfinite(cost) || cost < 0.0) return {};
    candidate.estimatedCostMs = cost;
    return candidate;
  }

  /** Enumerate ordered distinct-provider tuples of length `degree`. */
  void
  providerTuples(std::size_t degree, std::vector<std::vector<std::size_t>>& out) const
  {
    out.clear();
    if (degree == 0 || degree > request.providers.size()) return;
    std::vector<std::size_t> current;
    std::vector<bool> used(request.providers.size(), false);
    const std::function<void()> visit = [&] {
      if (out.size() >= MAX_SEQUENCE_ENUMERATION || expired()) return;
      if (current.size() == degree) {
        out.push_back(current);
        return;
      }
      for (std::size_t i = 0; i < request.providers.size(); ++i) {
        if (used[i] || !request.layerProfile.mayFitRole(*providers[i].profile)) continue;
        used[i] = true;
        current.push_back(i);
        visit();
        current.pop_back();
        used[i] = false;
      }
    };
    visit();
  }

  std::optional<NativeJointCandidate>
  solvePipeline(const NativeJointSkeleton& skeleton, std::uint32_t skeletonIndex,
                bool equalCuts = false) const
  {
    const auto layers = request.layerProfile.totalLayers;
    if (skeleton.stageCount > maxStages || skeleton.stageCount > layers)
      return std::nullopt;
    // Stage cost cache: [provider][begin][end] -> StageRuntime for a single
    // unsharded stage. The DP visits O(K * L^2) transitions per sequence.
    std::map<std::tuple<std::size_t, std::uint64_t, std::uint64_t>, StageRuntime> cache;
    const auto stageFor = [&](std::size_t provider, std::uint64_t begin, std::uint64_t end)
      -> const StageRuntime* {
      const auto key = std::make_tuple(provider, begin, end);
      const auto found = cache.find(key);
      if (found != cache.end()) return &found->second;
      StageRuntime stage;
      if (!buildStage(begin, end, {provider}, {1}, begin == 0, end == layers, stage))
        return nullptr;
      return &cache.emplace(key, std::move(stage)).first->second;
    };

    std::vector<std::vector<std::size_t>> sequences;
    providerTuples(skeleton.stageCount, sequences);
    std::optional<NativeJointCandidate> best;
    double bestCost = INF;
    std::uint64_t bestPeak = 0;
    // Shorter layouts already have their own skeleton. Keep a real split
    // available if the whole-model candidate fails exact material admission.
    for (const auto& sequence : sequences) {
      const auto segmentCount = sequence.size();
      // A missing return path rules out every cut of this provider sequence.
      if (segmentCount > 1 &&
          !std::isfinite(transferMs(sequence.back(), sequence.front(), FEEDBACK_TOKEN_BYTES)))
        continue;
      // Keep the cheapest prefix for each endpoint. Charge only increases
      // in the maximum wait and preparation times, as in finishCandidate.
      // For three or more stages a later maximum may mask a prefix cost,
      // so pruning to one prefix can miss a better tradeoff.
      // Keep a bounded Pareto frontier of nondominated prefixes per (s, end)
      // because wait and prepare take the cross-stage maximum: a slightly
      // costlier prefix with higher wait/prepare can become optimal when a
      // later stage dominates those maxima.
      struct FrontierState
      {
        double computeTransferMs = 0.0;
        double maxWaitMs = 0.0;
        double maxPrepareMs = 0.0;
        double totalCostMs = 0.0;
        std::uint64_t peakMaterialBytes = 0;
        std::uint64_t prevBegin = 0;
        std::size_t prevIndex = 0;
      };
      const auto leq = [](double a, double b) {
        return a < b || detail::equivalentPlacementCost(a, b);
      };
      const auto eq = [](double a, double b) {
        return detail::equivalentPlacementCost(a, b);
      };
      const auto dominates = [&](const FrontierState& a, const FrontierState& b) {
        if (!leq(a.computeTransferMs, b.computeTransferMs) ||
            !leq(a.maxWaitMs, b.maxWaitMs) ||
            !leq(a.maxPrepareMs, b.maxPrepareMs))
          return false;
        if (eq(a.computeTransferMs, b.computeTransferMs) &&
            eq(a.maxWaitMs, b.maxWaitMs) &&
            eq(a.maxPrepareMs, b.maxPrepareMs))
          return a.peakMaterialBytes <= b.peakMaterialBytes;
        return true;
      };
      const auto betterTotal = [](const FrontierState& a, const FrontierState& b) {
        const bool tied = detail::equivalentPlacementCost(a.totalCostMs, b.totalCostMs);
        return tied ? a.peakMaterialBytes < b.peakMaterialBytes : a.totalCostMs < b.totalCostMs;
      };
      std::vector<std::vector<std::vector<FrontierState>>> dp(
        segmentCount + 1, std::vector<std::vector<FrontierState>>(layers + 1));
      dp[0][0].push_back(FrontierState{});
      const auto insertState = [&](std::vector<FrontierState>& frontier,
                                   const FrontierState& candidateState) {
        for (const auto& existing : frontier) {
          if (dominates(existing, candidateState))
            return;
        }
        frontier.erase(std::remove_if(frontier.begin(), frontier.end(),
          [&](const FrontierState& existing) {
            return dominates(candidateState, existing);
          }), frontier.end());
        frontier.push_back(candidateState);
        if (frontier.size() > MAX_FRONTIER_STATES) {
          std::stable_sort(frontier.begin(), frontier.end(), betterTotal);
          frontier.resize(MAX_FRONTIER_STATES);
        }
      };
      for (std::size_t s = 1; s <= segmentCount; ++s) {
        const auto provider = sequence[s - 1];
        std::vector<double> edgeCosts(layers, 0.0);
        if (s > 1) {
          const auto prev = sequence[s - 2];
          double previousBytes = -1;
          for (auto cut = s - 1; cut < layers; ++cut) {
            const auto bytes = pipelineBytes(cut);
            if (bytes == previousBytes) {
              edgeCosts[cut] = edgeCosts[cut - 1];
              continue;
            }
            previousBytes = bytes;
            edgeCosts[cut] = transferMs(prev, provider, bytes * request.inputTokens) +
                             transferMs(prev, provider, bytes) * (request.generatedTokens - 1);
          }
        }
        const auto last = equalCuts ? layers * s / segmentCount : layers - (segmentCount - s);
        for (auto end = equalCuts || s == segmentCount ? last : s; end <= last; ++end) {
          if (expired()) return std::nullopt;
          const auto first = s - 1;
          const auto stop = s == 1 ? 1 : end;
          for (std::uint64_t begin = first; begin < stop; ++begin) {
            const auto& prevFrontier = dp[s - 1][begin];
            if (prevFrontier.empty() || !std::isfinite(edgeCosts[begin])) continue;
            const auto* stage = stageFor(provider, begin, end);
            if (stage == nullptr) continue;
            const double stageWork = edgeCosts[begin] + stage->prefillMs +
              stage->decodeMs * static_cast<double>(request.generatedTokens - 1);
            for (std::size_t prevIdx = 0; prevIdx < prevFrontier.size(); ++prevIdx) {
              const auto& prev = prevFrontier[prevIdx];
              FrontierState next;
              next.computeTransferMs = prev.computeTransferMs + stageWork;
              next.maxWaitMs = std::max(prev.maxWaitMs, stage->waitMs);
              next.maxPrepareMs = std::max(prev.maxPrepareMs, stage->prepareMs);
              next.totalCostMs = next.computeTransferMs + next.maxWaitMs +
                next.maxPrepareMs / static_cast<double>(request.expectedTurns);
              next.peakMaterialBytes = std::max(prev.peakMaterialBytes, stage->materialBytes);
              next.prevBegin = begin;
              next.prevIndex = prevIdx;
              if (!std::isfinite(next.totalCostMs)) continue;
              insertState(dp[s][end], next);
            }
          }
        }
      }
      const auto s = segmentCount;
      const auto& finalFrontier = dp[s][layers];
      if (!finalFrontier.empty()) {
        std::size_t bestIdx = 0;
        for (std::size_t i = 1; i < finalFrontier.size(); ++i) {
          if (betterTotal(finalFrontier[i], finalFrontier[bestIdx]))
            bestIdx = i;
        }
        const auto finalPeak = finalFrontier[bestIdx].peakMaterialBytes;
        // Reconstruct the cuts for this sequence and segment count.
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges(s);
        std::uint64_t cursor = layers;
        std::size_t stateIdx = bestIdx;
        for (std::size_t index = s; index >= 1; --index) {
          const auto& st = dp[index][cursor][stateIdx];
          ranges[index - 1] = {st.prevBegin, cursor};
          cursor = st.prevBegin;
          stateIdx = st.prevIndex;
        }
        std::vector<StageRuntime> stages;
        bool valid = true;
        for (std::size_t index = 0; index < s; ++index) {
          const auto* stage = stageFor(sequence[index], ranges[index].first,
                                       ranges[index].second);
          if (stage == nullptr) {
            valid = false;
            break;
          }
          stages.push_back(*stage);
        }
        if (!valid) continue;
        auto candidate = finishCandidate(skeleton.mode, stages, skeleton, skeletonIndex, false);
        if (candidate.roles.empty()) continue;
        if (request.expectedCostOracle) {
          auto scored = request.expectedCostOracle(candidate);
          if (!scored) continue;
          candidate.estimatedCostMs = *scored;
        }
        const auto tied = detail::equivalentPlacementCost(candidate.estimatedCostMs, bestCost);
        if (!best || (tied ? finalPeak < bestPeak : candidate.estimatedCostMs < bestCost)) {
          bestPeak = finalPeak;
          best = std::move(candidate);
          bestCost = best->estimatedCostMs;
        }
      }
    }
    return best;
  }

  std::optional<NativeJointCandidate>
  solveTensorParallel(const NativeJointSkeleton& skeleton, std::uint32_t skeletonIndex) const
  {
    const auto layers = request.layerProfile.totalLayers;
    const auto degree = skeleton.stageTensorDegrees.front();
    std::vector<std::uint64_t> weights = skeleton.stageRankWeights.empty() ?
      std::vector<std::uint64_t>(degree, 1) : skeleton.stageRankWeights.front();
    std::vector<std::vector<std::size_t>> tuples;
    providerTuples(degree, tuples);
    std::optional<NativeJointCandidate> best;
    for (const auto& tuple : tuples) {
      if (expired()) return std::nullopt;
      StageRuntime stage;
      if (!buildStage(0, layers, tuple, weights, true, true, stage)) continue;
      auto candidate = finishCandidate(skeleton.mode, {stage}, skeleton,
                                       skeletonIndex, false);
      if (candidate.roles.empty()) continue;
      if (request.expectedCostOracle) {
        auto scored = request.expectedCostOracle(candidate);
        if (!scored) continue;
        candidate.estimatedCostMs = *scored;
      }
      if (!best || candidate.estimatedCostMs < best->estimatedCostMs)
        best = std::move(candidate);
    }
    return best;
  }

  std::optional<NativeJointCandidate>
  solveHybrid(const NativeJointSkeleton& skeleton, std::uint32_t skeletonIndex) const
  {
    const auto layers = request.layerProfile.totalLayers;
    const auto stageCount = skeleton.stageCount;
    if (layers < stageCount) return std::nullopt;
    // Enumerate each stage's provider tuples; all providers across the candidate
    // must be distinct so per-Provider cold capacity stays exact and no host
    // double-charges two stages.
    std::vector<std::vector<std::vector<std::size_t>>> stageTuples(stageCount);
    std::vector<std::vector<std::uint64_t>> stageWeights(stageCount);
    for (std::size_t s = 0; s < stageCount; ++s) {
      const auto degree = skeleton.stageTensorDegrees[s];
      if (degree > request.providers.size()) return std::nullopt;
      stageWeights[s] = skeleton.stageRankWeights.empty() ?
        std::vector<std::uint64_t>(degree, 1) : skeleton.stageRankWeights[s];
      providerTuples(degree, stageTuples[s]);
      if (stageTuples[s].empty()) return std::nullopt;
    }
    std::optional<NativeJointCandidate> best;
    std::vector<StageRuntime> chosen(stageCount);
    std::vector<std::size_t> used;
    const std::function<void(std::size_t)> assign = [&](std::size_t s) {
      if (s == stageCount) {
        auto candidate = finishCandidate(skeleton.mode, chosen, skeleton,
                                         skeletonIndex, false);
        if (candidate.roles.empty()) return;
        if (request.expectedCostOracle) {
          auto scored = request.expectedCostOracle(candidate);
          if (!scored) return;
          candidate.estimatedCostMs = *scored;
        }
        if (!best || candidate.estimatedCostMs < best->estimatedCostMs)
          best = std::move(candidate);
        return;
      }
      for (const auto& tuple : stageTuples[s]) {
        if (expired()) return;
        bool disjoint = true;
        for (const auto provider : tuple) {
          if (std::find(used.begin(), used.end(), provider) != used.end()) {
            disjoint = false;
            break;
          }
        }
        if (!disjoint) continue;
        // Boundary cuts: enumerate every contiguous split of the layers across
        // the stage count once, then assign providers. This keeps the hybrid
        // search exact and bounded for the small maintained stage counts.
        for (const auto provider : tuple) used.push_back(provider);
        const auto begin = s == 0 ? std::uint64_t{0} : chosen[s - 1].layerEnd;
        const auto lastEnd = layers - (stageCount - s - 1);
        const auto firstEnd = s + 1 == stageCount ? layers : begin + 1;
        for (auto end = firstEnd; end <= lastEnd; ++end) {
          if (expired()) return;
          StageRuntime stage;
          if (!buildStage(begin, end, tuple, stageWeights[s], s == 0,
                          s + 1 == stageCount, stage)) {
            continue;
          }
          chosen[s] = std::move(stage);
          assign(s + 1);
          chosen[s] = StageRuntime{};
        }
        for (std::size_t i = 0; i < tuple.size(); ++i) used.pop_back();
      }
    };
    assign(0);
    return best;
  }

};

} // namespace

std::optional<NativeJointCandidate>
NativeJointSplitPlacementCoordinator::admit(
  const NativeJointSplitPlacementRequest& request, const NativeJointSkeleton& shape,
  const std::vector<std::uint64_t>& ends, const std::vector<std::size_t>& owners) const
{
  shape.validate();
  if (shape.stageCount > m_maxStages || request.providers.size() > m_maxProviders ||
      shape.stageCount != ends.size() || shape.stageRankWeights.size() != ends.size() ||
      !ends.front() || ends.back() != request.layerProfile.totalLayers ||
      std::adjacent_find(ends.begin(), ends.end(), std::greater_equal<>()) != ends.end() ||
      owners.size() != std::accumulate(shape.stageTensorDegrees.begin(),
                                       shape.stageTensorDegrees.end(), std::size_t{0}))
    return std::nullopt;
  std::set<std::size_t> distinct;
  for (auto index : owners) {
    if (index >= request.providers.size() || !request.providers[index].acceptsRoles ||
        !distinct.insert(index).second)
      return std::nullopt;
  }
  Solver solver(request, m_maxStages);
  std::vector<StageRuntime> stages(ends.size());
  auto next = owners.begin();
  for (std::size_t i = 0; i < ends.size(); ++i) {
    const auto last = next + shape.stageTensorDegrees[i];
    if (!solver.buildStage(i ? ends[i - 1] : 0, ends[i], {next, last},
                           shape.stageRankWeights[i], !i, i + 1 == ends.size(), stages[i], true))
      return std::nullopt;
    next = last;
  }
  return solver.finishCandidate(shape.mode, stages, shape, 0, false, true);
}

NativeJointSplitPlacementResult
NativeJointSplitPlacementCoordinator::run(const NativeJointSplitPlacementRequest& request) const
{
  if (request.providers.size() > m_maxProviders)
    throw std::invalid_argument("joint coordinator provider limit exceeded");
  Solver solver(request, m_maxStages);
  NativeJointSplitPlacementResult result;
  auto skeletons = request.skeletons.empty() ?
    defaultSkeletons(request.layerProfile.totalLayers) : request.skeletons;
  for (std::size_t index = 0; index < skeletons.size(); ++index) {
    if (solver.expired()) {
      result.budgetExhausted = true;
      break;
    }
    const auto& skeleton = skeletons[index];
    skeleton.validate();
    if (skeleton.stageCount > m_maxStages) continue;
    std::optional<NativeJointCandidate> candidate;
    switch (skeleton.mode) {
      case NativeJointSkeletonMode::SINGLE:
      case NativeJointSkeletonMode::PIPELINE:
        candidate = solver.solvePipeline(skeleton, static_cast<std::uint32_t>(index));
        if (candidate && skeleton.stageCount > 1 && request.layerProfile.sourceLimitBytes) {
          auto balanced = solver.solvePipeline(skeleton, static_cast<std::uint32_t>(index), true);
          if (balanced && balanced->stageLayers != candidate->stageLayers) {
            // Retain the equal cut for exact admission, after the DP optimum.
            if (detail::equivalentPlacementCost(candidate->estimatedCostMs,
                                                balanced->estimatedCostMs))
              balanced->estimatedCostMs = candidate->estimatedCostMs;
            result.candidates.push_back(std::move(*candidate));
            candidate = std::move(balanced);
          }
        }
        break;
      case NativeJointSkeletonMode::TENSOR_PARALLEL:
        candidate = solver.solveTensorParallel(skeleton, static_cast<std::uint32_t>(index));
        break;
      case NativeJointSkeletonMode::HYBRID:
        candidate = solver.solveHybrid(skeleton, static_cast<std::uint32_t>(index));
        break;
    }
    ++result.skeletonsEvaluated;
    if (candidate) result.candidates.push_back(std::move(*candidate));
  }
  result.budgetExhausted |= solver.expired();
  // Deterministic Top-B ranking, then deduplicate identical physical layouts.
  std::stable_sort(result.candidates.begin(), result.candidates.end(),
    [](const auto& left, const auto& right) {
      if (left.estimatedCostMs != right.estimatedCostMs)
        return left.estimatedCostMs < right.estimatedCostMs;
      return left.skeletonIndex < right.skeletonIndex;
    });
  std::vector<NativeJointCandidate> unique;
  std::set<std::string> seen;
  for (auto& candidate : result.candidates) {
    std::ostringstream signature;
    for (const auto& role : candidate.roles) {
      signature << role.provider << '|' << role.layerBegin << '-' << role.layerEnd
                << '|' << role.rank << '|' << role.tensorDegree << '|'
                << role.rankWeight << ';';
    }
    if (!seen.insert(signature.str()).second) continue;
    unique.push_back(std::move(candidate));
    if (unique.size() >= request.maxCandidates) break;
  }
  // Defense-in-depth: if Top-B is filled exclusively with TP/Hybrid candidates,
  // retain the best feasible non-TP candidate (SINGLE or PIPELINE) so the
  // authoritative V4 scorer can always compare against a low-communication option.
  const auto isNonTp = [] (const NativeJointCandidate& c) {
    return c.mode == NativeJointSkeletonMode::SINGLE ||
           c.mode == NativeJointSkeletonMode::PIPELINE;
  };
  if (request.maxCandidates >= 2 && unique.size() == request.maxCandidates &&
      std::none_of(unique.begin(), unique.end(), isNonTp)) {
    std::set<std::string> uniqueSigs;
    for (const auto& c : unique) {
      std::ostringstream sig;
      for (const auto& role : c.roles) {
        sig << role.provider << '|' << role.layerBegin << '-' << role.layerEnd
            << '|' << role.rank << '|' << role.tensorDegree << '|'
            << role.rankWeight << ';';
      }
      uniqueSigs.insert(sig.str());
    }
    for (const auto& candidate : result.candidates) {
      if (!isNonTp(candidate)) continue;
      std::ostringstream sig;
      for (const auto& role : candidate.roles) {
        sig << role.provider << '|' << role.layerBegin << '-' << role.layerEnd
            << '|' << role.rank << '|' << role.tensorDegree << '|'
            << role.rankWeight << ';';
      }
      if (uniqueSigs.count(sig.str())) continue;
      unique.back() = candidate;
      break;
    }
  }
  result.candidates = std::move(unique);
  return result;
}

std::optional<NativeJointCandidate>
NativeJointSplitPlacementCoordinator::solve(
  const NativeJointSplitPlacementRequest& request, const NativeJointSkeleton& skeleton,
  const std::vector<NativeJointAnchor>& anchors) const
{
  skeleton.validate();
  if (skeleton.stageCount > m_maxStages) return std::nullopt;
  auto scoped = request;
  scoped.anchors = anchors;
  scoped.maxCandidates = 1;
  if (request.providers.size() > m_maxProviders) return std::nullopt;
  scoped.skeletons = {skeleton};
  Solver solver(scoped, m_maxStages);
  switch (skeleton.mode) {
    case NativeJointSkeletonMode::SINGLE:
    case NativeJointSkeletonMode::PIPELINE:
      return solver.solvePipeline(skeleton, 0);
    case NativeJointSkeletonMode::TENSOR_PARALLEL:
      return solver.solveTensorParallel(skeleton, 0);
    case NativeJointSkeletonMode::HYBRID:
      return solver.solveHybrid(skeleton, 0);
  }
  return std::nullopt;
}

} // namespace ndnsf::di
