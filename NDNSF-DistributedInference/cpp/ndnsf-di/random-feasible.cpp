#include "random-feasible.hpp"

#include "NativePlanning.hpp"
#include "NativeRequestCatalog.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <numeric>
#include <random>
#include <set>

namespace ndnsf::di {
namespace {

using Mode = NativeJointSkeletonMode;
using Counts = std::vector<std::uint64_t>;
using Pool = std::map<NativeJson, NativeJointCandidate>;

void
require(bool ok)
{
  if (!ok) throw std::invalid_argument("DI_INVALID_FEASIBLE_SAMPLING");
}

// Rejection sampling avoids modulo bias and implementation-specific shuffles.
class Random
{
public:
  Random(const std::string& seed, const std::string& domain)
    : m_engine(std::stoull(nativePlanningDigest(seed + "/" + domain).substr(7, 16), nullptr, 16))
  {
  }

  std::uint64_t operator()(std::uint64_t n)
  {
    require(n > 0);
    const auto threshold = -n % n;
    auto x = m_engine();
    while (x < threshold) x = m_engine();
    return x % n;
  }

private:
  std::mt19937_64 m_engine;
};

struct Axis
{
  Counts weights;
  Counts boundaries;
};

using Menu = std::array<std::vector<Axis>, 5>;

std::uint64_t
combinations(std::uint64_t n, std::uint64_t k)
{
  std::uint64_t result = 1;
  for (std::uint64_t i = 1; i <= k; ++i)
    result = result * (n - i + 1) / i;
  return result;
}

// Decode a lexicographic combination of k-1 internal cuts in (0,n).
Counts
ends(std::uint64_t n, std::size_t k, std::uint64_t index)
{
  Counts result;
  std::uint64_t cut = 1;
  for (; k > 1; --k) {
    while (cut < n) {
      const auto count = combinations(n - cut - 1, k - 2);
      if (index < count) break;
      index -= count;
      ++cut;
    }
    result.push_back(cut++);
  }
  result.push_back(n);
  return result;
}

Menu
rankMenu(const NativeJointLayerResourceProfile& profile, std::size_t peers,
         const std::function<void()>& active, Random& random, bool& complete)
{
  Menu menu;
  menu[1].push_back({{1}, {}});
  if (!profile.tensorSlices) return menu;
  const auto units = profile.tensorUnits;
  require(units > 0 && units <= 4096);
  for (std::size_t d = 2; d <= std::min<std::uint64_t>({4, peers, units}); ++d) {
    std::set<Counts> seen;
    auto add = [&](Counts weights) {
      try {
        auto slices = profile.tensorSlices(weights);
        if (!slices.empty() && seen.insert(slices).second)
          menu[d].push_back({std::move(weights), std::move(slices)});
      }
      catch (const std::invalid_argument&) {
        // No aligned nonempty sharding for this ratio.
      }
    };
    add(Counts(d, 1));
    // Relative weights on the inspected head grid. The adapter resolves the
    // actual KV, FFN and linear ranges. Aliases have one sampling opportunity.
    std::uint64_t total = 0;
    for (auto sum = d; sum <= units; ++sum)
      total += combinations(sum - 1, d - 1);
    constexpr std::uint64_t LIMIT = 512;
    if (total > LIMIT) complete = false;
    for (std::uint64_t i = 0; i < std::min(total, LIMIT); ++i) {
      if (i % 32 == 0) active();
      auto index = total > LIMIT ? random(total) : i;
      std::size_t sum = d;
      for (; sum < units; ++sum) {
        const auto count = combinations(sum - 1, d - 1);
        if (index < count) break;
        index -= count;
      }
      auto weights = ends(sum, d, index);
      std::adjacent_difference(weights.begin(), weights.end(), weights.begin());
      add(std::move(weights));
    }
  }
  return menu;
}

struct Family
{
  NativeJointSkeleton shape;
  std::size_t roles;
  std::uint64_t remaining;
  std::map<std::uint64_t, std::uint64_t> swaps;

  // Sparse Fisher-Yates. Allocate only positions touched by this batch.
  std::uint64_t take(Random& random, bool exhaustive)
  {
    const auto last = --remaining;
    if (exhaustive) return last;
    const auto pos = random(last + 1);
    auto value = [&](auto i) { return swaps.count(i) ? swaps.at(i) : i; };
    const auto result = value(pos);
    if (pos != last) swaps[pos] = value(last);
    swaps.erase(last);
    return result;
  }
};

constexpr auto OVERFLOW = std::numeric_limits<std::uint64_t>::max();

std::uint64_t
product(std::uint64_t a, std::uint64_t b)
{
  return a > OVERFLOW / b ? OVERFLOW : a * b;
}

std::vector<Family>
families(const Menu& menu, std::uint64_t layers, std::size_t peers, bool pipelineOnly)
{
  std::vector<Family> all;
  Counts degrees;
  auto visit = [&](auto& self, std::size_t roles, std::uint64_t choices) -> void {
    if (degrees.size() >= std::min<std::uint64_t>(layers, pipelineOnly ? 2 : 4))
      return;
    for (std::size_t d = 1; d <= 4 && roles + d <= peers; ++d) {
      if (menu[d].empty() || (pipelineOnly && d > 1)) continue;
      degrees.push_back(d);
      const auto stages = degrees.size();
      Mode mode = stages == 1 ? (d == 1 ? Mode::SINGLE : Mode::TENSOR_PARALLEL) :
        (roles + d == stages ? Mode::PIPELINE : Mode::HYBRID);
      auto size = product(choices, menu[d].size());
      for (std::size_t j = 0; j < d; ++j)
        size = product(size, peers - roles - j);
      all.push_back({{mode, stages, degrees, {}}, roles + d,
                     product(size, combinations(layers - 1, stages - 1)), {}});
      self(self, roles + d, size);
      degrees.pop_back();
    }
  };
  visit(visit, 0, 1);
  return all;
}

NativeJson
action(const NativeJointCandidate& candidate, const NativeJson& partition, const Counts& degrees)
{
  NativeJson placement = NativeJson::array();
  for (const auto& role : candidate.roles)
    placement.push_back(NativeJson::array({role.provider, role.backend, role.deviceId}));
  const auto mode = candidate.mode == Mode::SINGLE ? "Single" :
    candidate.mode == Mode::PIPELINE ? "PP" :
    candidate.mode == Mode::TENSOR_PARALLEL ? "TP" : "Hybrid";
  return NativeJson::array({mode, degrees, partition, placement});
}

bool
paired(const NativeJson& a, const NativeJson& b, bool split)
{
  return a[0] == b[0] && a[1] == b[1] && (a[2] != b[2]) == split &&
         (a[3] == b[3]) == split;
}

NativeJson
pick(const Pool& pool, const NativeJson& history, const std::string& purpose,
     Random& random, NativeJson& receipt)
{
  using Key = const NativeJson*;
  std::vector<Key> remaining;
  std::set<NativeJson> used;
  for (const auto& previous : history)
    require(pool.count(previous) && used.insert(previous).second);
  for (const auto& [key, candidate] : pool) {
    if (!used.count(key)) remaining.push_back(&key);
  }
  if (remaining.empty()) throw std::runtime_error("DI_SAMPLING_POOL_EXHAUSTED");
  std::uint64_t denominator = 1;
  if (purpose == "primary") {
    auto counts = NativeJson::array();
    for (std::size_t level = 0; level < 4; ++level) {
      std::vector<Key> branches;
      for (const auto key : remaining) {
        if (branches.empty() || (*key)[level] != (*branches.back())[level])
          branches.push_back(key);
      }
      counts.push_back(branches.size());
      denominator *= branches.size();
      const auto selected = branches[random(branches.size())];
      remaining.erase(std::remove_if(remaining.begin(), remaining.end(), [&](auto key) {
        return (*key)[level] != (*selected)[level];
      }), remaining.end());
    }
    receipt["branch_counts"] = std::move(counts);
    receipt["probability"] = {1, denominator};
    return *remaining.front();
  }

  const bool split = purpose == "change_split";
  std::vector<std::pair<Key, std::vector<Key>>> anchors;
  for (const auto& anchor : history) {
    for (const auto& other : history) {
      if (paired(anchor, other, split))
        throw std::runtime_error("DI_SAMPLING_PAIR_ALREADY_PRESENT");
    }
    std::vector<Key> alternatives;
    for (auto key : remaining) {
      if (paired(anchor, *key, split)) alternatives.push_back(key);
    }
    if (!alternatives.empty()) anchors.emplace_back(&anchor, std::move(alternatives));
  }
  if (anchors.empty()) throw std::runtime_error("DI_SAMPLING_PAIR_UNAVAILABLE");
  const auto& [anchor, choices] = anchors[random(anchors.size())];
  const auto selected = choices[random(choices.size())];
  // At most four primary draws, each branch contains at most 4096 actions.
  std::uint64_t numerator = 0;
  for (const auto& item : anchors) {
    if (paired(*item.first, *selected, split)) {
      numerator = numerator * item.second.size() + denominator;
      denominator *= item.second.size();
    }
  }
  denominator *= anchors.size();
  const auto divisor = std::gcd(numerator, denominator);
  receipt["anchor"] = *anchor;
  receipt["branch_counts"] = {anchors.size(), choices.size()};
  receipt["probability"] = {numerator / divisor, denominator / divisor};
  return *selected;
}

NativeJson
replayReceipt(NativeJson receipt, std::size_t providers)
{
  for (auto field : {"branch_counts", "probability", "anchor", "domain_size", "complete"})
    receipt.erase(field);
  receipt.update(NativeJson{{"replay", true}, {"providers", providers}, {"checked", 1},
    {"rejected", 0}, {"incompatible", 0}, {"duplicates", 0}, {"unique", 1}});
  return receipt;
}

NativeFeasibleSampler::Draw
selectAction(const NativeJson& c, Pool& pool, const std::string& digest,
             std::size_t providerCount, bool complete, std::size_t checks,
             std::size_t rejected, std::size_t incompatible, NativeJson receipt)
{
  const auto seed = c.at("seed_hex").get<std::string>();
  const auto purpose = c.at("purpose").get<std::string>();
  const auto prior = c.value("prior_attempts", c.at("history").size());
  receipt.update(NativeJson{
    {"version", 1}, {"environment", c.at("environment")}, {"group", c.at("group")},
    {"prior_attempts", prior},
    {"split", c.at("split")}, {"initial_digest", c.at("initial_digest")}, {"purpose", purpose},
    {"draw", c.at("draw")}, {"seed_hex", seed}, {"pool_digest", digest},
    {"order_seed_hex", c.at("order_seed_hex")}, {"batch", c.value("batch", 0U)},
    {"check_budget", c.at("check_budget")},
    {"providers", providerCount}, {"complete", complete}, {"checked", checks},
    {"rejected", rejected}, {"incompatible", incompatible}, {"unique", pool.size()},
    {"duplicates", checks - rejected - incompatible - pool.size()}, {"replay", false}});
  if (c.contains("pool_digest") && c.at("pool_digest") != digest)
    throw std::runtime_error("DI_SAMPLING_SNAPSHOT_DRIFT");
  Random draw(seed, purpose + "/" + std::to_string(prior));
  // No draw probability is defined for an action assigned by the experiment.
  auto selected = purpose == "control" ? c.at("control_action") :
    pick(pool, c.at("history"), purpose, draw, receipt);
  if (pool.count(selected) == 0)
    throw std::runtime_error(complete ? "DI_CONTROL_ACTION_INFEASIBLE" :
                                        "DI_CONTROL_ACTION_NOT_COVERED");
  auto candidate = std::move(pool.at(selected));
  receipt["action"] = std::move(selected);
  return {std::move(candidate), std::move(receipt)};
}

} // namespace

NativeFeasibleSampler::NativeFeasibleSampler(NativeJson config)
  : m_config(std::move(config))
{
  const auto& c = m_config;
  const bool fixed = c.is_object() && c.at("mode") == "FIXED_CONTROL";
  require(c.is_object() && (fixed || c.at("mode") == "RANDOM_FEASIBLE") &&
          c.at("version") == 1 &&
          c.at("phase") == "AFTER_ACK" && c.at("without_replacement") == true &&
          c.at("use_policy_scores") == false && c.at("frozen_only") == false &&
          c.at("levels") == NativeJson::array(
            {"mode", "stage_degrees", "partition", "ordered_placement"}));
  for (auto field : {"seed_hex", "order_seed_hex"}) {
    const auto seed = c.at(field).get<std::string>();
    require(seed.size() == 16 && seed.find_first_not_of("0123456789abcdef") == std::string::npos);
  }
  for (auto field : {"environment", "group", "initial_digest", "split", "purpose"})
    require(c.at(field).is_string() && !c.at(field).get_ref<const std::string&>().empty() &&
            c.at(field).get_ref<const std::string&>().size() <= 256);
  const auto purpose = c.at("purpose").get<std::string>();
  require(fixed == (purpose == "control") && fixed == c.contains("control_action"));
  require(fixed ? c.at("split") == "control" :
          (c.at("split") == "train" || c.at("split") == "val"));
  const auto& history = c.at("history");
  require(c.at("primary_cap").is_number_integer() && c.at("primary_cap") > 0 &&
          c.at("primary_cap") <= 4 && c.at("draw").is_number_integer() &&
          c.at("draw") >= 0 && history.is_array() && history.size() <= 4 &&
          c.at("draw") == history.size() &&
          (history.empty() || c.contains("pool_digest")));
  if (c.contains("prior_attempts"))
    require(c.at("prior_attempts").is_number_integer() &&
            c.at("prior_attempts") >= history.size() && c.at("prior_attempts") <= 4);
  const auto prior = c.value("prior_attempts", history.size());
  if (fixed)
    require(prior == 0 && c.at("control_action").is_array() &&
            c.at("control_action").size() == 4);
  else if (purpose == "primary")
    require(prior < c.at("primary_cap").get<std::size_t>());
  else
    require((purpose == "change_split" || purpose == "change_placement") &&
            c.at("pair_caps").at(purpose) == 1 && prior == c.at("primary_cap"));
  if (c.contains("batch"))
    require(c.at("batch").is_number_integer() && c.at("batch") >= 0 && c.at("batch") <= 65535);
  require(!c.contains("automatic") && !c.contains("candidates") &&
          c.at("check_budget").is_number_integer() && c.at("check_budget") > 0 &&
          c.at("check_budget") <= 4096);
}

std::vector<NativePlacementProbeEdgeV1>
NativeFeasibleSampler::fixedProbePairs() const
{
  if (!m_config.contains("control_action"))
    return {};
  const auto& key = m_config.at("control_action");
  const auto& widths = key.at(1);
  const auto& roles = key.at(3);
  require(roles.is_array() && !roles.empty() && roles.size() <= 16 &&
          widths.is_array() && !widths.empty() && widths.size() <= roles.size());
  std::vector<std::string> peers;
  for (const auto& role : roles) {
    require(role.is_array() && role.size() == 3 && role.at(0).is_string());
    peers.push_back(role.at(0).get<std::string>());
  }

  // Each pair covers both Data directions. Include token feedback, TP ranks
  // in the same stage and the transfers across adjacent pipeline stages.
  std::vector<NativePlacementProbeEdgeV1> pairs;
  auto add = [&](std::size_t i, std::size_t j) {
    if (i != j && peers[i] != peers[j])
      pairs.push_back({peers[i], peers[j]});
  };
  std::size_t previous = 0;
  std::size_t first = 0;
  for (const auto& width : widths) {
    require(width.is_number_integer() && width > 0 && width <= peers.size() - first);
    const auto end = first + width.get<std::size_t>();
    for (auto i = first; i < end; ++i) {
      for (auto j = previous; j < i; ++j)
        add(j, i);
    }
    previous = first;
    first = end;
  }
  require(first == peers.size());
  if (widths.size() > 2)
    add(first - 1, 0);
  return pairs;
}

NativeFeasibleSampler::Draw
NativeFeasibleSampler::choose(NativeJointSplitPlacementRequest request, bool pipelineOnly,
                              const std::function<void()>& requireActive)
{
  std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
  if (!lock) throw std::runtime_error("DI_SAMPLING_CONCURRENT_DRAW");
  requireActive();
  const auto& c = m_config;
  auto& providers = request.providers;
  if (providers.empty()) throw std::runtime_error("DI_SAMPLING_NO_ADMITTED_ACK");
  require(providers.size() <= 16);
  std::sort(providers.begin(), providers.end(), [](const auto& a, const auto& b) {
    return a.provider < b.provider;
  });
  request.layerProfile.validate();
  const auto layers = request.layerProfile.totalLayers;
  NativeJointSplitPlacementCoordinator coordinator;
  if (m_draw) {
    // A changed roster must not reshuffle a truncated pool under a warm
    // request. Recheck only the admitted action against this ACK closure.
    require(!m_draw->receipt.contains("prepared_candidate"));
    const auto& original = m_draw->candidate;
    const auto& key = m_draw->receipt.at("action");
    NativeJointSkeleton shape{original.mode, original.stageLayers.size(),
                              key.at(1).get<Counts>(), {}};
    std::vector<std::size_t> owners;
    for (const auto& role : original.roles) {
      auto found = std::find_if(providers.begin(), providers.end(), [&](const auto& p) {
        return p.provider == role.provider && p.deviceId == role.deviceId &&
               p.backend == role.backend;
      });
      if (found == providers.end()) throw std::runtime_error("DI_SAMPLING_REPLAY_INFEASIBLE");
      owners.push_back(found - providers.begin());
      if (!role.rank) shape.stageRankWeights.emplace_back();
      shape.stageRankWeights.back().push_back(role.rankWeight);
    }
    auto candidate = coordinator.admit(request, shape, key.at(2).at(0).get<Counts>(), owners);
    if (!candidate) throw std::runtime_error("DI_SAMPLING_REPLAY_INFEASIBLE");
    auto replay = replayReceipt(m_draw->receipt, providers.size());
    replay.update(NativeJson{{"input_tokens", request.inputTokens},
                             {"generated_tokens", request.generatedTokens}});
    requireActive();
    return Draw{std::move(*candidate), std::move(replay)};
  }
  const auto budget = c.at("check_budget").get<std::size_t>();
  const auto seed = c.at("seed_hex").get<std::string>();
  const auto purpose = c.at("purpose").get<std::string>();
  Random batch(seed, "pool/" + std::to_string(c.value("batch", 0U)));
  bool complete = true;
  const auto menu = rankMenu(request.layerProfile, providers.size(), requireActive, batch, complete);
  auto shapes = families(menu, layers, providers.size(), pipelineOnly);
  std::uint64_t total = 0;
  for (const auto& shape : shapes) {
    total = total >= OVERFLOW - shape.remaining ? OVERFLOW : total + shape.remaining;
  }
  const bool knownSize = complete && total != OVERFLOW;
  const bool exhaustive = total <= budget;
  const bool directed = !exhaustive && purpose == "control";
  const bool axesComplete = complete;
  complete = complete && exhaustive;
  if (!exhaustive && !directed) {
    for (auto n = shapes.size(); n > 1; --n)
      std::swap(shapes[n - 1], shapes[batch(n)]);
  }
  Pool pool;
  std::size_t rejected = 0;
  std::size_t incompatible = 0;
  auto check = [&] (const NativeJointSkeleton& shape, const Counts& cuts,
                    const std::vector<std::size_t>& owners, const std::vector<Counts>& axes) {
    try {
      auto admitted = coordinator.admit(request, shape, cuts, owners);
      if (!admitted) {
        ++rejected;
        return;
      }
      const auto key = action(*admitted, NativeJson::array({cuts, axes}), shape.stageTensorDegrees);
      pool.emplace(key, std::move(*admitted));
    }
    catch (const std::invalid_argument&) {
      ++incompatible;
    }
  };
  // A fixed measurement is not a random draw. In a truncated domain spend one
  // check on the requested tuple, using the same families, axes and admission.
  if (directed) {
    const auto& key = c.at("control_action");
    const auto& split = key.at(2);
    const auto it = std::find_if(shapes.begin(), shapes.end(), [&] (const auto& f) {
      return key.at(1) == f.shape.stageTensorDegrees;
    });
    if (it == shapes.end())
      throw std::runtime_error("DI_CONTROL_ACTION_INFEASIBLE");
    auto shape = it->shape;
    require(split.is_array() && split.size() == 2 &&
            split.at(0).is_array() && split.at(0).size() == shape.stageCount &&
            split.at(1).is_array() && split.at(1).size() == shape.stageCount &&
            key.at(3).is_array() && key.at(3).size() == it->roles);
    Counts cuts;
    std::vector<Counts> axes;
    for (std::size_t i = 0; i < shape.stageCount; ++i) {
      const auto& end = split.at(0).at(i);
      require(end.is_number_integer() && end > 0 && end <= layers);
      cuts.push_back(end.get<std::uint64_t>());
      const auto& choices = menu[shape.stageTensorDegrees[i]];
      const auto axis = std::find_if(choices.begin(), choices.end(), [&] (const Axis& a) {
        return split.at(1).at(i) == a.boundaries;
      });
      if (axis == choices.end())
        throw std::runtime_error(axesComplete ? "DI_CONTROL_ACTION_INFEASIBLE" :
                                             "DI_CONTROL_ACTION_NOT_COVERED");
      shape.stageRankWeights.push_back(axis->weights);
      axes.push_back(axis->boundaries);
    }
    std::vector<std::size_t> owners;
    for (const auto& owner : key.at(3)) {
      const auto provider = std::find_if(providers.begin(), providers.end(), [&] (const auto& p) {
        return owner == NativeJson::array({p.provider, p.backend, p.deviceId});
      });
      if (provider == providers.end())
        throw std::runtime_error("DI_CONTROL_ACTION_INFEASIBLE");
      owners.push_back(provider - providers.begin());
    }
    check(shape, cuts, owners, axes);
  }
  const auto checks = directed ? 1 : (exhaustive ? total : budget);
  std::size_t family = 0;
  for (std::size_t i = directed ? 1 : 0; i < checks; ++i) {
    if (i % 16 == 0) requireActive();
    while (shapes[family].remaining == 0)
      family = (family + 1) % shapes.size();
    auto& spec = shapes[family];
    family = (family + 1) % shapes.size();
    auto shape = spec.shape;
    // A Cartesian product larger than uint64 cannot be indexed. Sample each
    // dimension independently so even its last placement remains reachable.
    const bool indexed = spec.remaining != OVERFLOW;
    auto ordinal = indexed ? spec.take(batch, exhaustive) : 0;
    auto select = [&](std::uint64_t n) {
      if (!indexed) return batch(n);
      const auto result = ordinal % n;
      ordinal /= n;
      return result;
    };
    std::vector<std::size_t> owners(providers.size());
    std::iota(owners.begin(), owners.end(), 0);
    for (std::size_t j = 0; j < spec.roles; ++j)
      std::swap(owners[j], owners[j + select(owners.size() - j)]);
    owners.resize(spec.roles);
    std::vector<Counts> axes;
    for (auto degree : shape.stageTensorDegrees) {
      const auto& choice = menu[degree].at(select(menu[degree].size()));
      shape.stageRankWeights.push_back(choice.weights);
      axes.push_back(choice.boundaries);
    }
    const auto cuts = ends(layers, shape.stageCount,
                           select(combinations(layers - 1, shape.stageCount - 1)));
    check(shape, cuts, owners, axes);
  }
  requireActive();
  if (directed && !pool.count(c.at("control_action")))
    throw std::runtime_error("DI_CONTROL_ACTION_INFEASIBLE");
  if (pool.empty())
    throw std::runtime_error(complete ? "DI_SAMPLING_NO_FEASIBLE_ACTION" :
                                        "DI_SAMPLING_CHECK_BUDGET_EXHAUSTED");
  NativeJson inventory = NativeJson::array();
  for (const auto& item : pool) inventory.push_back(item.first);
  const auto digest = nativePlanningDigest(nativeCanonicalJson(NativeJson::array({
    c.at("initial_digest"), layers, request.inputTokens, request.generatedTokens, inventory})));
  NativeJson receipt = {
    {"domain_size", knownSize ? NativeJson(total) : NativeJson(nullptr)},
    {"input_tokens", request.inputTokens}, {"generated_tokens", request.generatedTokens},
    {"layers", layers}};
  auto result = selectAction(c, pool, digest, providers.size(), complete, checks,
                             rejected, incompatible, std::move(receipt));
  requireActive();
  m_draw.emplace(std::move(result));
  return *m_draw;
}

void
NativeFeasibleSampler::bindPreparedFilter(PreparedFilter filter)
{
  std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
  if (!lock || m_filter || m_draw || !filter)
    throw std::invalid_argument("DI_SAMPLING_ATTEMPT_ALREADY_BOUND");
  m_filter = std::move(filter);
}

NativeFeasibleSampler::Draw
NativeFeasibleSampler::choosePrepared(
  const std::vector<NativePreparedPlanningCandidate>& layouts,
  std::vector<std::string> providers, const PreparedAdmission& admit,
  const std::function<void()>& requireActive)
{
  std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
  if (!lock) throw std::runtime_error("DI_SAMPLING_CONCURRENT_DRAW");
  requireActive();
  if (providers.empty()) throw std::runtime_error("DI_SAMPLING_NO_ADMITTED_ACK");
  std::sort(providers.begin(), providers.end());
  require(providers.size() <= 16 && !layouts.empty() &&
          std::adjacent_find(providers.begin(), providers.end()) == providers.end());
  const auto budget = m_config.at("check_budget").get<std::size_t>();
  Pool pool;
  std::size_t checked = 0;
  std::vector<std::string> owners;
  for (std::size_t i = 0; i < layouts.size(); ++i) {
    requireActive();
    const auto& layout = layouts[i].candidate;
    if (m_draw && m_draw->receipt.at("prepared_candidate") != layout.candidateDigest)
      continue;
    Counts degrees;
    std::vector<std::string> order;
    for (const auto& stage : layout.executionPlan.stageLayout) {
      degrees.push_back(stage.degree());
      order.insert(order.end(), stage.unitRoleIds.begin(), stage.unitRoleIds.end());
    }
    require(!order.empty() && order.size() == layouts[i].roles.size());
    if (order.size() > providers.size()) continue;
    auto check = [&] {
      requireActive();
      if (++checked > budget)
        throw std::runtime_error("DI_SAMPLING_CHECK_BUDGET_EXHAUSTED");
      if (m_filter && !m_filter(degrees, owners)) return;
      auto accepted = admit(i, owners);
      if (!accepted) return;
      require(accepted->size() == order.size());
      for (std::size_t r = 0; r < order.size(); ++r)
        require(accepted->at(r).role == order[r] && accepted->at(r).provider == owners[r]);
      NativeJointCandidate placement;
      placement.roles = std::move(*accepted);
      placement.mode = degrees.size() == 1 ?
        (degrees.front() == 1 ? Mode::SINGLE : Mode::TENSOR_PARALLEL) :
        (order.size() == degrees.size() ? Mode::PIPELINE : Mode::HYBRID);
      auto key = action(placement, layout.candidateDigest, degrees);
      require(pool.emplace(std::move(key), std::move(placement)).second);
    };
    if (m_draw) {
      for (const auto& role : m_draw->candidate.roles) {
        if (!std::binary_search(providers.begin(), providers.end(), role.provider))
          throw std::runtime_error("DI_SAMPLING_REPLAY_INFEASIBLE");
        owners.push_back(role.provider);
      }
      if (owners.size() == order.size()) check();
      break;
    }
    // Enumerate only injections, never all permutations of unused Providers.
    const auto visit = [&](const auto& self) -> void {
      if (owners.size() == order.size()) return check();
      for (const auto& provider : providers) {
        if (std::find(owners.begin(), owners.end(), provider) != owners.end()) continue;
        owners.push_back(provider);
        self(self);
        owners.pop_back();
      }
    };
    visit(visit);
  }
  requireActive();
  if (m_draw) {
    const auto selected = pool.find(m_draw->receipt.at("action"));
    if (selected == pool.end()) throw std::runtime_error("DI_SAMPLING_REPLAY_INFEASIBLE");
    return {std::move(selected->second), replayReceipt(m_draw->receipt, providers.size())};
  }
  if (pool.empty()) throw std::runtime_error("DI_SAMPLING_NO_FEASIBLE_ACTION");
  auto inventory = NativeJson::array();
  for (const auto& item : pool) inventory.push_back(item.first);
  const auto digest = nativePlanningDigest(nativeCanonicalJson(NativeJson::array({
    m_config.at("initial_digest"), "prepared-v1", inventory})));
  auto result = selectAction(m_config, pool, digest, providers.size(), true, checked,
                             checked - pool.size(), 0, {{"domain_size", checked}});
  result.receipt["prepared_candidate"] = result.receipt.at("action").at(2);
  requireActive();
  m_draw.emplace(std::move(result));
  return *m_draw;
}

} // namespace ndnsf::di
