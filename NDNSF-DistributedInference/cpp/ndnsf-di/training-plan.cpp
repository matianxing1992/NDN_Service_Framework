#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <set>
#include <stdexcept>

namespace ndnsf::di {
namespace {

bool
isDigest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [](char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

constexpr std::uint64_t TRAINING_BUCKET_MAX_BYTES = 65536;

// The order also fixes the dependency projection. Discovery, sealing and
// admission use the same writer/reader relation for each numerical object.
struct GradientTransfer
{
  const char* kind;
  std::uint64_t writer;
  std::uint64_t reader;
};

constexpr std::array<GradientTransfer, 6> HIERARCHICAL_TRANSFERS{{
  {"GRADIENT_UP", 1, 0}, {"GRADIENT_UP", 3, 2},
  {"GRADIENT_GROUP", 0, 2}, {"GRADIENT_GROUP", 2, 0},
  {"GRADIENT_DOWN", 0, 1}, {"GRADIENT_DOWN", 2, 3},
}};

NativeJson
edgeJson(const NativeTrainingPlanEdgeV1& edge)
{
  return NativeJson{{"operation_kind", edge.operationKind}, {"writers", edge.writers},
                    {"readers", edge.readers}, {"protection", edge.protection}};
}

NativeTrainingPlanEdgeV1
edgeFromJson(const NativeJson& value)
{
  if (!value.is_object() || value.size() != 4 || !value.contains("operation_kind") ||
      !value.contains("writers") || !value.contains("readers") || !value.contains("protection"))
    throw std::invalid_argument("training plan edge entry is invalid");
  NativeTrainingPlanEdgeV1 edge;
  edge.operationKind = value.at("operation_kind").get<std::string>();
  edge.writers = value.at("writers").get<std::vector<std::string>>();
  edge.readers = value.at("readers").get<std::vector<std::string>>();
  edge.protection = value.at("protection").get<std::string>();
  return edge;
}

void
appendEdge(NativeTrainingPlanV1& plan, std::string kind, std::string writer,
           std::vector<std::string> readers)
{
  NativeTrainingPlanEdgeV1 edge;
  edge.operationKind = std::move(kind);
  edge.writers.push_back(std::move(writer));
  edge.readers = std::move(readers);
  edge.protection = edge.readers.empty() ? std::string{} : std::string("ecdsa-manifest");
  plan.edges.push_back(std::move(edge));
}

std::vector<std::string>
allExcept(const std::vector<std::string>& roles, const std::string& excluded)
{
  std::vector<std::string> result;
  for (const auto& role : roles)
    if (role != excluded) result.push_back(role);
  return result;
}

NativeJson
geometryJson(const NativeTrainingGeometryV1& geometry)
{
  return NativeJson{{"parameter_count", geometry.parameterCount},
                    {"sample_capacity", geometry.sampleCapacity},
                    {"feature_width", geometry.featureWidth},
                    {"label_width", geometry.labelWidth}};
}

NativeTrainingGeometryV1
geometryFromJson(const NativeJson& value)
{
  if (!value.is_object() || value.size() != 4 || !value.contains("parameter_count") ||
      !value.contains("sample_capacity") || !value.contains("feature_width") ||
      !value.contains("label_width"))
    throw std::invalid_argument("training plan geometry is invalid");
  NativeTrainingGeometryV1 geometry;
  geometry.parameterCount = value.at("parameter_count").get<std::uint64_t>();
  geometry.sampleCapacity = value.at("sample_capacity").get<std::uint64_t>();
  geometry.featureWidth = value.at("feature_width").get<std::uint64_t>();
  geometry.labelWidth = value.at("label_width").get<std::uint64_t>();
  geometry.validate();
  return geometry;
}

} // namespace

std::vector<std::uint64_t>
nativeTrainingReaderRoleIndexes(TrainingReplicaMode mode, std::uint64_t replicas,
                                bool hierarchical, std::uint64_t writerRoleIndex)
{
  if (mode != TrainingReplicaMode::SyncDp && mode != TrainingReplicaMode::FedAvg)
    throw std::invalid_argument("training reader mode is unsupported");
  if (replicas == 0 || replicas > 64 || writerRoleIndex >= replicas)
    throw std::invalid_argument("training writer role is out of range");
  if (hierarchical && (mode != TrainingReplicaMode::SyncDp || replicas != 4))
    throw std::invalid_argument("hierarchical training requires four synchronous replicas");

  // The coordinator sends controls to all members. Ordinary synchronous DP
  // also sends each gradient to every other role.
  if (writerRoleIndex == 0 || (mode == TrainingReplicaMode::SyncDp && !hierarchical)) {
    std::vector<std::uint64_t> readers;
    for (std::uint64_t i = 0; i < replicas; ++i)
      if (i != writerRoleIndex)
        readers.push_back(i);
    return readers;
  }
  // Every member sends controls to the coordinator. In FedAvg that is also
  // the only reader of its delta. A hierarchical member may have a second peer.
  std::set<std::uint64_t> readers{0};
  if (hierarchical) {
    for (const auto& transfer : HIERARCHICAL_TRANSFERS)
      if (transfer.writer == writerRoleIndex)
        readers.insert(transfer.reader);
  }
  return {readers.begin(), readers.end()};
}

std::vector<std::string>
NativeTrainingPlanV1::roles() const
{
  std::vector<std::string> result;
  result.reserve(spec.replicas);
  for (std::uint64_t index = 0; index < spec.replicas; ++index)
    result.push_back("trainer-" + std::to_string(index));
  return result;
}

const std::string&
NativeTrainingPlanV1::coordinatorRole() const
{
  static const std::string coordinator = "trainer-0";
  return coordinator;
}

void
NativeTrainingPlanV1::validate() const
{
  if (schema != "ndnsf-di-training-plan-v1")
    throw std::invalid_argument("training plan schema is unsupported");
  for (const auto* value : {&specDigest, &programDigest, &layoutDigest, &initializerDigest,
                            &frozenBaseDigest, &trainingSourceDigest, &trainingGraphDigest})
    if (!isDigest(*value))
      throw std::invalid_argument("training plan identity digest is invalid");
  geometry.validate();
  spec.validate();
  if (specDigest != spec.digest())
    throw std::invalid_argument("training plan spec digest differs from its computation table");
  if (spec.replicas == 0 || spec.replicas > 64)
    throw std::invalid_argument("training plan role cover is incomplete");
  if (spec.maxResultBytes < nativeTrainingResultBytes(geometry))
    throw std::invalid_argument("training plan result bound is below the encoded result lower bound");
  if (spec.checkpointEvery > spec.totalSteps())
    throw std::invalid_argument("training plan checkpoint interval exceeds total steps");
  // A sealed restore names an immutable protected object of an earlier attempt.
  // The sealed plan re-checks that reference at its own boundary, against the
  // protected envelope rules the object was published with.
  if (spec.restore)
    nativeValidateTrainingRestoreReference(*spec.restore);
  if (bucketBytes.empty())
    throw std::invalid_argument("training plan bucket table is incomplete");
  std::uint64_t bucketTotal = 0;
  for (const auto byteCount : bucketBytes) {
    if (byteCount == 0)
      throw std::invalid_argument("training plan bucket is empty");
    if (byteCount > std::numeric_limits<std::uint64_t>::max() - bucketTotal)
      throw std::overflow_error("training plan bucket total overflows uint64");
    bucketTotal += byteCount;
  }
  const auto parameterBytes = geometry.parameterCount * 4;
  if (bucketTotal != parameterBytes)
    throw std::invalid_argument("training plan buckets do not cover the parameter bytes");
  if (spec.mode == TrainingReplicaMode::FedAvg && spec.optimizer.kind != TrainingOptimizerKind::Sgd)
    throw std::invalid_argument("federated training plan requires SGD");
  if (spec.replicas == 1) {
    if (!edges.empty())
      throw std::invalid_argument("single-role training plan cannot carry network edges");
    return;
  }
  if (edges.empty())
    throw std::invalid_argument("multi-role training plan has no dependency edges");

  const auto names = roles();
  std::set<std::string> declared;
  std::map<std::string, std::vector<const NativeTrainingPlanEdgeV1*>> byKind;
  std::set<std::tuple<std::string, std::string, std::string>> triples;
  for (const auto& role : names)
    declared.insert(role);
  const auto coordinator = coordinatorRole();
  const auto nonCoordinator = allExcept(names, coordinator);
  for (const auto& edge : edges) {
    if (edge.writers.size() != 1 || !declared.count(edge.writers.front()) ||
        edge.readers.empty() || edge.protection != "ecdsa-manifest")
      throw std::invalid_argument("training plan edge binding is invalid");
    if (edge.operationKind.empty())
      throw std::invalid_argument("training plan edge kind is empty");
    std::set<std::string> readers;
    for (const auto& reader : edge.readers)
      if (!declared.count(reader) || reader == edge.writers.front() ||
          !readers.insert(reader).second)
        throw std::invalid_argument("training plan edge reader is invalid");
    for (const auto& reader : edge.readers)
      if (!triples.emplace(edge.operationKind, edge.writers.front(), reader).second)
        throw std::invalid_argument("training plan repeats a dependency triple");
    byKind[edge.operationKind].push_back(&edge);
  }
  const auto expect = [&](const char* kind, std::size_t count) -> const auto& {
    const auto found = byKind.find(kind);
    if (found == byKind.end() || found->second.size() != count)
      throw std::invalid_argument(std::string("training plan edge count is invalid for ") +
                                  kind);
    return found->second;
  };
  for (const auto& entry : byKind) {
    const auto& kind = entry.first;
    if (spec.hierarchical &&
        std::any_of(HIERARCHICAL_TRANSFERS.begin(), HIERARCHICAL_TRANSFERS.end(),
                    [&kind](const auto& transfer) { return kind == transfer.kind; }))
      continue;
    if (kind != "START" && kind != "GRADIENT" && kind != "DELTA" && kind != "CANDIDATE" &&
        kind != "READY" && kind != "DECISION" && kind != "APPLIED" && kind != "ADVANCE" &&
        kind != "COMPLETE")
      throw std::invalid_argument("training plan edge kind is unsupported: " + kind);
  }
  const auto& start = expect("START", 1);
  if (start.front()->writers.front() != coordinator ||
      start.front()->readers != nonCoordinator)
    throw std::invalid_argument("training plan START edge has the wrong endpoints");
  const auto& decision = expect("DECISION", 1);
  if (decision.front()->writers.front() != coordinator ||
      decision.front()->readers != nonCoordinator)
    throw std::invalid_argument("training plan DECISION edge has the wrong endpoints");
  const auto& advance = expect("ADVANCE", 1);
  if (advance.front()->writers.front() != coordinator ||
      advance.front()->readers != nonCoordinator)
    throw std::invalid_argument("training plan ADVANCE edge has the wrong endpoints");
  if (spec.hierarchical) {
    if (byKind.count("GRADIENT") || byKind.count("DELTA") || byKind.count("CANDIDATE"))
      throw std::invalid_argument("hierarchical training plan carries other numerical edges");
    for (const auto& transfer : HIERARCHICAL_TRANSFERS) {
      const auto& candidates = expect(transfer.kind, 2);
      const auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto* edge) {
        return edge->writers.front() == names[transfer.writer] && edge->readers.size() == 1 &&
               edge->readers.front() == names[transfer.reader];
      });
      if (found == candidates.end())
        throw std::invalid_argument("hierarchical gradient edge has the wrong endpoints");
    }
  }
  else if (spec.mode == TrainingReplicaMode::SyncDp) {
    if (byKind.count("DELTA") != 0 || byKind.count("CANDIDATE") != 0)
      throw std::invalid_argument("synchronous DP training plan carries federated edges");
    const auto& gradients = expect("GRADIENT", spec.replicas);
    for (const auto& role : names) {
      const auto found = std::find_if(gradients.begin(), gradients.end(),
        [&](const auto* edge) { return edge->writers.front() == role; });
      if (found == gradients.end() || (*found)->readers != allExcept(names, role))
        throw std::invalid_argument("training plan GRADIENT edge has the wrong endpoints");
    }
  }
  else {
    if (byKind.count("GRADIENT") != 0)
      throw std::invalid_argument("federated training plan carries DP gradient edges");
    const auto& deltas = expect("DELTA", nonCoordinator.size());
    for (const auto& role : nonCoordinator) {
      const auto found = std::find_if(deltas.begin(), deltas.end(),
        [&](const auto* edge) { return edge->writers.front() == role; });
      if (found == deltas.end() ||
          (*found)->readers != std::vector<std::string>{coordinator})
        throw std::invalid_argument("training plan DELTA edge has the wrong endpoints");
    }
    const auto& candidate = expect("CANDIDATE", 1);
    if (candidate.front()->writers.front() != coordinator ||
        candidate.front()->readers != nonCoordinator)
      throw std::invalid_argument("training plan CANDIDATE edge has the wrong endpoints");
  }
  // READY and APPLIED are member-to-coordinator credentials. The coordinator's
  // own readiness and application are local state transitions, so they carry no
  // network object and no edge; a self edge would name the writer as its only
  // reader, which no sealed dependency may do.
  const auto& ready = expect("READY", nonCoordinator.size());
  const auto& applied = expect("APPLIED", nonCoordinator.size());
  const auto& complete = expect("COMPLETE", nonCoordinator.size());
  for (const auto& role : nonCoordinator) {
    const auto readyEdge = std::find_if(ready.begin(), ready.end(),
      [&](const auto* edge) { return edge->writers.front() == role; });
    if (readyEdge == ready.end() ||
        (*readyEdge)->readers != std::vector<std::string>{coordinator})
      throw std::invalid_argument("training plan READY edge has the wrong endpoints");
    const auto appliedEdge = std::find_if(applied.begin(), applied.end(),
      [&](const auto* edge) { return edge->writers.front() == role; });
    if (appliedEdge == applied.end() ||
        (*appliedEdge)->readers != std::vector<std::string>{coordinator})
      throw std::invalid_argument("training plan APPLIED edge has the wrong endpoints");
  }
  for (const auto& role : nonCoordinator) {
    const auto found = std::find_if(complete.begin(), complete.end(),
      [&](const auto* edge) { return edge->writers.front() == role; });
    if (found == complete.end() ||
        (*found)->readers != std::vector<std::string>{coordinator})
      throw std::invalid_argument("training plan COMPLETE edge has the wrong endpoints");
  }
}

NativeJson
NativeTrainingPlanV1::canonicalJson() const
{
  auto edgesJson = NativeJson::array();
  for (const auto& edge : edges)
    edgesJson.push_back(edgeJson(edge));
  return NativeJson{{"schema", schema}, {"spec_digest", specDigest},
    {"program_digest", programDigest}, {"layout_digest", layoutDigest},
    {"initializer_digest", initializerDigest}, {"frozen_base_digest", frozenBaseDigest},
    {"training_source_digest", trainingSourceDigest},
    {"training_graph_digest", trainingGraphDigest},
    {"geometry", geometryJson(geometry)}, {"spec", nativeParseJson(spec.canonicalJson())},
    {"bucket_bytes", bucketBytes}, {"edges", std::move(edgesJson)}};
}

NativeJson
nativeTrainingPlanJson(const NativeTrainingPlanV1& plan)
{
  plan.validate();
  return plan.canonicalJson();
}

NativeTrainingPlanV1
nativeTrainingPlanFromJson(const NativeJson& value)
{
  if (!value.is_object())
    throw std::invalid_argument("training plan template is not an object");
  std::set<std::string> keys{"schema", "spec_digest", "program_digest", "layout_digest",
    "initializer_digest", "frozen_base_digest", "training_source_digest",
    "training_graph_digest", "geometry", "spec", "bucket_bytes", "edges"};
  if (value.size() != keys.size())
    throw std::invalid_argument("training plan template field cover is invalid");
  for (const auto& key : keys)
    if (!value.contains(key))
      throw std::invalid_argument("training plan template omits a field");
  NativeTrainingPlanV1 plan;
  plan.schema = value.at("schema").get<std::string>();
  plan.specDigest = value.at("spec_digest").get<std::string>();
  plan.programDigest = value.at("program_digest").get<std::string>();
  plan.layoutDigest = value.at("layout_digest").get<std::string>();
  plan.initializerDigest = value.at("initializer_digest").get<std::string>();
  plan.frozenBaseDigest = value.at("frozen_base_digest").get<std::string>();
  plan.trainingSourceDigest = value.at("training_source_digest").get<std::string>();
  plan.trainingGraphDigest = value.at("training_graph_digest").get<std::string>();
  plan.geometry = geometryFromJson(value.at("geometry"));
  if (!value.at("spec").is_object())
    throw std::invalid_argument("training plan spec is not an object");
  plan.spec = TrainingSpec::fromCanonicalJson(nativeCanonicalJson(value.at("spec")));
  plan.bucketBytes = value.at("bucket_bytes").get<std::vector<std::uint64_t>>();
  const auto& edges = value.at("edges");
  if (!edges.is_array())
    throw std::invalid_argument("training plan edges are not an array");
  for (const auto& entry : edges)
    plan.edges.push_back(edgeFromJson(entry));
  plan.validate();
  return plan;
}

NativeTrainingPlanV1
buildNativeTrainingPlanV1(const TrainingSpec& spec,
                          const NativeTrainingGeometryV1& geometry,
                          const std::string& programDigest,
                          const std::string& layoutDigest,
                          const std::string& initializerDigest,
                          const std::string& frozenBaseDigest,
                          const std::string& trainingSourceDigest,
                          const std::string& trainingGraphDigest,
                          const std::vector<std::uint64_t>& parameterByteSizes)
{
  spec.validate();
  geometry.validate();
  if (!isDigest(programDigest) || !isDigest(layoutDigest) || !isDigest(initializerDigest) ||
      !isDigest(frozenBaseDigest) || !isDigest(trainingSourceDigest) ||
      !isDigest(trainingGraphDigest))
    throw std::invalid_argument("training plan identity digest is invalid");
  if (parameterByteSizes.empty())
    throw std::invalid_argument("training plan parameter table is empty");
  if (spec.maxResultBytes < nativeTrainingResultBytes(geometry))
    throw std::invalid_argument("training result bound is below the encoded result lower bound");
  NativeTrainingPlanV1 plan;
  plan.specDigest = spec.digest();
  plan.programDigest = programDigest;
  plan.layoutDigest = layoutDigest;
  plan.initializerDigest = initializerDigest;
  plan.frozenBaseDigest = frozenBaseDigest;
  plan.trainingSourceDigest = trainingSourceDigest;
  plan.trainingGraphDigest = trainingGraphDigest;
  plan.geometry = geometry;
  plan.spec = spec;
  std::uint64_t bucket = 0;
  std::uint64_t total = 0;
  for (const auto size : parameterByteSizes) {
    if (size == 0 || size > std::numeric_limits<std::uint64_t>::max() - total)
      throw std::invalid_argument("training parameter byte size is invalid");
    total += size;
    if (bucket == 0 || size > TRAINING_BUCKET_MAX_BYTES ||
        bucket > TRAINING_BUCKET_MAX_BYTES - size) {
      plan.bucketBytes.push_back(size);
      bucket = size;
    }
    else {
      plan.bucketBytes.back() += size;
      bucket += size;
    }
  }
  if (total != geometry.parameterCount * 4)
    throw std::invalid_argument("training parameter bytes differ from the layout parameter count");
  if (spec.replicas >= 2) {
    const auto names = plan.roles();
    const auto coordinator = plan.coordinatorRole();
    const auto nonCoordinator = allExcept(names, coordinator);
    appendEdge(plan, "START", coordinator, nonCoordinator);
    if (spec.hierarchical) {
      for (const auto& transfer : HIERARCHICAL_TRANSFERS)
        appendEdge(plan, transfer.kind, names[transfer.writer], {names[transfer.reader]});
    }
    else if (spec.mode == TrainingReplicaMode::SyncDp) {
      for (const auto& role : names)
        appendEdge(plan, "GRADIENT", role, allExcept(names, role));
    }
    else {
      for (const auto& role : nonCoordinator)
        appendEdge(plan, "DELTA", role, {coordinator});
      appendEdge(plan, "CANDIDATE", coordinator, nonCoordinator);
    }
    // The coordinator's own READY/APPLIED are local; only members publish them.
    for (const auto& role : nonCoordinator)
      appendEdge(plan, "READY", role, {coordinator});
    appendEdge(plan, "DECISION", coordinator, nonCoordinator);
    for (const auto& role : nonCoordinator)
      appendEdge(plan, "APPLIED", role, {coordinator});
    appendEdge(plan, "ADVANCE", coordinator, nonCoordinator);
    for (const auto& role : nonCoordinator)
      appendEdge(plan, "COMPLETE", role, {coordinator});
  }
  plan.validate();
  return plan;
}

NativeTrainingRoleBindingV1
nativeTrainingRoleBindingFor(const NativeTrainingPlanV1& plan, std::uint64_t roleIndex)
{
  plan.validate();
  if (roleIndex >= plan.spec.replicas)
    throw std::invalid_argument("training role index exceeds the replica count");
  const auto shardIds = plan.spec.roleShardIds();
  const auto found = shardIds.find(roleIndex);
  if (found == shardIds.end() || found->second.empty())
    throw std::invalid_argument("training role has no authorized data shard");
  NativeTrainingRoleBindingV1 binding;
  binding.programDigest = plan.programDigest;
  binding.layoutDigest = plan.layoutDigest;
  binding.initializerDigest = plan.initializerDigest;
  binding.frozenBaseDigest = plan.frozenBaseDigest;
  binding.trainingSourceDigest = plan.trainingSourceDigest;
  binding.trainingGraphDigest = plan.trainingGraphDigest;
  binding.specDigest = plan.specDigest;
  binding.planDigest = nativePlanningDigest(nativeCanonicalJson(plan.canonicalJson()));
  binding.roleIndex = roleIndex;
  binding.replicas = plan.spec.replicas;
  binding.hierarchical = plan.spec.hierarchical;
  binding.mode = plan.spec.mode == TrainingReplicaMode::SyncDp ? "sync-dp" : "fedavg";
  binding.accumulation = plan.spec.accumulation;
  binding.optimizer = plan.spec.optimizer.kind == TrainingOptimizerKind::Sgd ? "SGD" : "AdamW";
  binding.checkpointEvery = plan.spec.checkpointEvery;
  binding.restoreBytes = plan.spec.restore ? plan.spec.restore->protectedWireBytes : 0;
  binding.geometry = plan.geometry;
  // Bind each authorized shard id to the exact opaque version/digest the
  // spec assigns to that id. TrainingSpec::validate already binds every step
  // range to its role's shard identity, so any disagreement here would mean
  // the spec and its shard map diverged.
  for (const auto& id : found->second) {
    std::optional<NativeTrainingShardIdentityV1> identity;
    const auto bind = [&](const TrainingShardRange& shard) {
      if (shard.id != id) return;
      const NativeTrainingShardIdentityV1 candidate{shard.id, shard.version, shard.digest};
      if (identity && !(*identity == candidate))
        throw std::invalid_argument("training shard id carries inconsistent version or digest");
      identity = candidate;
    };
    for (const auto& assignment : plan.spec.roles) bind(assignment.shard);
    for (const auto& step : plan.spec.steps)
      for (const auto& range : step.ranges) bind(range.range);
    if (!identity)
      throw std::invalid_argument("training role shard identity is unresolved");
    binding.shards.push_back(*identity);
  }
  std::sort(binding.shards.begin(), binding.shards.end());
  binding.shards.erase(std::unique(binding.shards.begin(), binding.shards.end()),
                       binding.shards.end());
  const auto increment = trainingResourceIncrement(plan.spec, plan.geometry);
  binding.trainingHostBytes = increment.trainingHostBytes;
  binding.trainingStagingBytes = increment.trainingStagingBytes;
  binding.validate();
  return binding;
}

void
validateNativeTrainingRoleBinding(const NativeTrainingPlanV1& plan,
                                  const NativeTrainingRoleBindingV1& binding,
                                  const std::string& role)
{
  plan.validate();
  binding.validate();
  const auto roles = plan.roles();
  const auto position = std::find(roles.begin(), roles.end(), role);
  if (position == roles.end() || static_cast<std::uint64_t>(position - roles.begin()) !=
      binding.roleIndex)
    throw std::invalid_argument("training role name differs from its sealed role position");
  if (binding.specDigest != plan.specDigest ||
      binding.planDigest != nativePlanningDigest(nativeCanonicalJson(plan.canonicalJson())))
    throw std::invalid_argument("training role binding differs from its sealed plan contract");
  const auto expected = nativeTrainingRoleBindingFor(plan, binding.roleIndex);
  if (expected.canonicalJson() != binding.canonicalJson())
    throw std::invalid_argument("training role binding differs from its sealed plan contract");
}

std::vector<NativeDependencySpec>
nativeTrainingDependenciesFor(const NativeTrainingPlanV1& plan)
{
  plan.validate();
  std::vector<NativeDependencySpec> dependencies;
  dependencies.reserve(plan.edges.size());
  for (const auto& edge : plan.edges) {
    NativeDependencySpec dependency;
    dependency.producers = edge.writers;
    dependency.consumers = edge.readers;
    dependency.operationKind = edge.operationKind;
    // (kind, writer) is unique in a valid plan, so the scope is unique too.
    dependency.keyScope = "training/" + edge.operationKind + "/" + edge.writers.front();
    dependency.topicPrefix = "/tensor";
    dependency.objectNameTemplate = "NDNSF-DI/training/" + edge.operationKind;
    dependency.tensors = {"training/" + edge.operationKind};
    dependency.useNdnsfDataV1 = true;
    // No step binding, dependency id, redistribution or sizing: a training
    // plan carries no step template and no transport sizing.
    dependencies.push_back(std::move(dependency));
  }
  return dependencies;
}

} // namespace ndnsf::di
