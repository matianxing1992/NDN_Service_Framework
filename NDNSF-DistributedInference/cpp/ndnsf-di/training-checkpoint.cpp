#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-checkpoint.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-private-checkpoint-file.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/training-bindings.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/protected-kv-checkpoint.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-decision-log.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace ndnsf::di {

namespace {

constexpr char SNAPSHOT_FILE_NAME[] = "latest-snapshot.json";
constexpr char PROTECTED_FILE_NAME[] = "latest-snapshot.ndkve";
constexpr char COMPLETION_FILE_NAME[] = "latest-snapshot.completed";

/** The private writer creates <destination>.tmp-<pid>-<sequence>. */
bool
isCheckpointStagingName(std::string_view name)
{
  if (name == SNAPSHOT_FILE_NAME)
    return true;
  for (std::string_view base : {SNAPSHOT_FILE_NAME, PROTECTED_FILE_NAME, COMPLETION_FILE_NAME}) {
    if (name.substr(0, base.size()) != base || name.substr(base.size(), 5) != ".tmp-")
      continue;
    name.remove_prefix(base.size() + 5);
    const auto end = name.data() + name.size();
    pid_t pid = 0;
    const auto first = std::from_chars(name.data(), end, pid);
    if (first.ec != std::errc{} || pid <= 0 || name.front() == '0' ||
        first.ptr == end || *first.ptr != '-')
      return false;
    const auto start = first.ptr + 1;
    unsigned long sequence = 0;
    const auto last = std::from_chars(start, end, sequence);
    return last.ec == std::errc{} && last.ptr == end && (*start != '0' || start + 1 == end);
  }
  return false;
}

/** Only the exclusive saver may discard an interrupted private write. */
void
discardInterruptedCheckpoints(const std::filesystem::path& directory, int lock)
{
  bool removed = false;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    const auto name = entry.path().filename().string();
    if (!isCheckpointStagingName(name))
      continue;
    struct stat info{};
    if (::fstatat(lock, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1 ||
        (info.st_mode & 07777) != 0600)
      throw std::runtime_error("unsafe interrupted training checkpoint");
    if (::unlinkat(lock, name.c_str(), 0) != 0)
      throw std::runtime_error("cannot remove interrupted training checkpoint");
    removed = true;
  }
  if (removed && ::fsync(lock) != 0)
    throw std::runtime_error("cannot sync training checkpoint cleanup");
}

/** Account for every live file, including the prior checkpoint while the
 *  replacement is being staged. Refuse links and non-private files. */
std::uint64_t
availableCheckpointBytes(const std::filesystem::path& directory, std::uint64_t quota)
{
  for (const auto* name : {SNAPSHOT_FILE_NAME, PROTECTED_FILE_NAME, COMPLETION_FILE_NAME}) {
    struct stat info{};
    if (::lstat((directory / name).c_str(), &info) != 0) {
      if (errno == ENOENT)
        continue;
      throw std::runtime_error("training checkpoint file cannot be inspected");
    }
    if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1 ||
        (info.st_mode & 077) != 0 || static_cast<std::uint64_t>(info.st_size) > quota)
      throw std::runtime_error("training checkpoint file is unsafe or exceeds its quota");
    quota -= static_cast<std::uint64_t>(info.st_size);
  }
  return quota;
}

std::uint64_t
defaultNowMs()
{
  return static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
}

bool
isDigest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [] (char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

void
require(bool condition, const char* message)
{
  if (!condition)
    throw std::invalid_argument(message);
}

void
requireObject(const NativeJson& value, const std::set<std::string>& keys, const char* what)
{
  require(value.is_object() && value.size() == keys.size(), what);
  for (const auto& key : keys)
    require(value.contains(key), what);
}

const std::set<std::string> RANGE_KEYS{"id", "version", "digest", "begin", "count", "batch_rows"};

NativeJson
rangeJson(const TrainingShardRange& range)
{
  return NativeJson{{"id", range.id}, {"version", range.version}, {"digest", range.digest},
                    {"begin", range.begin}, {"count", range.count},
                    {"batch_rows", range.batchRows}};
}

TrainingShardRange
rangeFromJson(const NativeJson& value)
{
  requireObject(value, RANGE_KEYS, "training snapshot shard range is invalid");
  TrainingShardRange range;
  range.id = value.at("id").get<std::string>();
  range.version = value.at("version").get<std::string>();
  range.digest = value.at("digest").get<std::string>();
  range.begin = value.at("begin").get<std::uint64_t>();
  range.count = value.at("count").get<std::uint64_t>();
  range.batchRows = value.at("batch_rows").get<std::uint64_t>();
  return range;
}

NativeJson
valuesJson(const std::vector<float>& values)
{
  NativeJson array = NativeJson::array();
  for (const auto value : values)
    array.push_back(static_cast<double>(value));
  return array;
}

std::vector<float>
valuesFromJson(const NativeJson& value, const char* what)
{
  require(value.is_array(), what);
  std::vector<float> values;
  values.reserve(value.size());
  for (const auto& entry : value) {
    require(entry.is_number(), what);
    const auto number = entry.get<double>();
    require(std::isfinite(number), what);
    values.push_back(static_cast<float>(number));
  }
  return values;
}

NativeJson
decisionJson(const TrainingDecisionRecord& decision)
{
  return NativeJson{{"plan_digest", decision.planDigest},
                    {"request_id", decision.requestId},
                    {"attempt_epoch", decision.attemptEpoch},
                    {"version", decision.version},
                    {"members", decision.members},
                    {"parameter_digest", decision.parameterDigest}};
}

TrainingDecisionRecord
decisionFromJson(const NativeJson& value)
{
  requireObject(value, {"plan_digest", "request_id", "attempt_epoch", "version", "members",
                        "parameter_digest"},
                "training snapshot decision credential is invalid");
  TrainingDecisionRecord decision;
  decision.planDigest = value.at("plan_digest").get<std::string>();
  decision.requestId = value.at("request_id").get<std::string>();
  decision.attemptEpoch = value.at("attempt_epoch").get<std::uint64_t>();
  decision.version = value.at("version").get<std::uint64_t>();
  decision.members = value.at("members").get<std::vector<std::string>>();
  decision.parameterDigest = value.at("parameter_digest").get<std::string>();
  return decision;
}

NativeJson
contractJson(const TrainingCheckpointContract& contract)
{
  NativeJson roles = NativeJson::array();
  for (const auto& role : contract.roles) {
    roles.push_back(NativeJson{{"role_index", role.roleIndex}, {"shard", rangeJson(role.shard)}});
  }
  NativeJson steps = NativeJson::array();
  for (const auto& step : contract.steps) {
    NativeJson ranges = NativeJson::array();
    for (const auto& entry : step.ranges) {
      ranges.push_back(NativeJson{{"role_index", entry.roleIndex},
                                  {"range", rangeJson(entry.range)}});
    }
    steps.push_back(NativeJson{{"step_index", step.stepIndex}, {"ranges", std::move(ranges)}});
  }
  NativeJson value{
    {"schema", TRAINING_CHECKPOINT_CONTRACT_SCHEMA_V1},
    {"program_digest", contract.programDigest},
    {"layout_digest", contract.layoutDigest},
    {"initializer_digest", contract.initializerDigest},
    {"frozen_base_digest", contract.frozenBaseDigest},
    {"training_source_digest", contract.trainingSourceDigest},
    {"training_graph_digest", contract.trainingGraphDigest},
    {"mode", contract.mode},
    {"replicas", contract.replicas},
    {"accumulation", contract.accumulation},
    {"total_steps", contract.totalSteps},
    {"geometry", NativeJson{{"parameter_count", contract.geometry.parameterCount},
                            {"sample_capacity", contract.geometry.sampleCapacity},
                            {"feature_width", contract.geometry.featureWidth},
                            {"label_width", contract.geometry.labelWidth}}},
    {"role_order", contract.roleOrder},
    {"roles", std::move(roles)},
    {"steps", std::move(steps)},
    {"optimizer", NativeJson{
      {"kind", detail::trainingOptimizerName(contract.optimizer.kind)},
      {"learning_rate", contract.optimizer.learningRate},
      {"beta1", contract.optimizer.beta1},
      {"beta2", contract.optimizer.beta2},
      {"epsilon", contract.optimizer.epsilon},
      {"weight_decay", contract.optimizer.weightDecay}}}};
  if (contract.hierarchical)
    value["hierarchical"] = true;
  return value;
}

TrainingCheckpointContract
contractFromJson(const NativeJson& value)
{
  std::set<std::string> keys{
    "schema", "program_digest", "layout_digest", "initializer_digest", "frozen_base_digest",
    "training_source_digest", "training_graph_digest", "mode", "replicas", "accumulation",
    "total_steps", "geometry", "role_order", "roles", "steps", "optimizer"};
  TrainingCheckpointContract contract;
  if (value.contains("hierarchical")) {
    require(value.at("hierarchical").is_boolean() && value.at("hierarchical").get<bool>(),
            "training snapshot hierarchical flag must be true when present");
    keys.insert("hierarchical");
    contract.hierarchical = true;
  }
  requireObject(value, keys, "training snapshot contract is invalid");
  require(value.at("schema").get<std::string>() == TRAINING_CHECKPOINT_CONTRACT_SCHEMA_V1,
          "training snapshot contract schema is invalid");
  contract.programDigest = value.at("program_digest").get<std::string>();
  contract.layoutDigest = value.at("layout_digest").get<std::string>();
  contract.initializerDigest = value.at("initializer_digest").get<std::string>();
  contract.frozenBaseDigest = value.at("frozen_base_digest").get<std::string>();
  contract.trainingSourceDigest = value.at("training_source_digest").get<std::string>();
  contract.trainingGraphDigest = value.at("training_graph_digest").get<std::string>();
  contract.mode = value.at("mode").get<std::string>();
  contract.replicas = value.at("replicas").get<std::uint64_t>();
  contract.accumulation = value.at("accumulation").get<std::uint64_t>();
  contract.totalSteps = value.at("total_steps").get<std::uint64_t>();
  const auto& geometry = value.at("geometry");
  requireObject(geometry, {"parameter_count", "sample_capacity", "feature_width", "label_width"},
                "training snapshot geometry is invalid");
  contract.geometry.parameterCount = geometry.at("parameter_count").get<std::uint64_t>();
  contract.geometry.sampleCapacity = geometry.at("sample_capacity").get<std::uint64_t>();
  contract.geometry.featureWidth = geometry.at("feature_width").get<std::uint64_t>();
  contract.geometry.labelWidth = geometry.at("label_width").get<std::uint64_t>();
  contract.roleOrder = value.at("role_order").get<std::vector<std::string>>();
  for (const auto& entry : value.at("roles")) {
    requireObject(entry, {"role_index", "shard"}, "training snapshot role entry is invalid");
    TrainingRoleAssignment role;
    role.roleIndex = entry.at("role_index").get<std::uint64_t>();
    role.shard = rangeFromJson(entry.at("shard"));
    contract.roles.push_back(std::move(role));
  }
  for (const auto& entry : value.at("steps")) {
    requireObject(entry, {"step_index", "ranges"}, "training snapshot step entry is invalid");
    TrainingStepAssignment step;
    step.stepIndex = entry.at("step_index").get<std::uint64_t>();
    for (const auto& range : entry.at("ranges")) {
      requireObject(range, {"role_index", "range"}, "training snapshot step range is invalid");
      TrainingStepRoleRange entryRange;
      entryRange.roleIndex = range.at("role_index").get<std::uint64_t>();
      entryRange.range = rangeFromJson(range.at("range"));
      step.ranges.push_back(std::move(entryRange));
    }
    contract.steps.push_back(std::move(step));
  }
  const auto& optimizer = value.at("optimizer");
  requireObject(optimizer, {"kind", "learning_rate", "beta1", "beta2", "epsilon", "weight_decay"},
                "training snapshot optimizer is invalid");
  const auto kind = optimizer.at("kind").get<std::string>();
  require(kind == "SGD" || kind == "AdamW", "training snapshot optimizer kind is invalid");
  contract.optimizer.kind = kind == "SGD" ? TrainingOptimizerKind::Sgd
                                          : TrainingOptimizerKind::AdamW;
  contract.optimizer.learningRate = optimizer.at("learning_rate").get<double>();
  contract.optimizer.beta1 = optimizer.at("beta1").get<double>();
  contract.optimizer.beta2 = optimizer.at("beta2").get<double>();
  contract.optimizer.epsilon = optimizer.at("epsilon").get<double>();
  contract.optimizer.weightDecay = optimizer.at("weight_decay").get<double>();
  contract.validate();
  return contract;
}

const std::set<std::string> BODY_KEYS{
  "schema", "contract", "contract_digest", "completed_version", "parent_version", "parameters",
  "parameter_digest", "adam_m", "adam_v", "adam_step", "updates", "next_ranges", "decisions",
  "original_request_id", "original_attempt_epoch", "saver_identity", "created_at_ms",
  "valid_until_ms"};

} // namespace

static NativeProtectedKvCheckpointReferenceV1
protectedReferenceOf(const TrainingRestoreReferenceV1& reference)
{
  reference.validate();
  // The sealed reference must describe one protected object of the existing
  // protected KV path; the envelope rules are not restated here.
  NativeProtectedKvCheckpointReferenceV1 protectedReference;
  protectedReference.ownerIdentity = ndn::Name(reference.saverIdentity);
  protectedReference.producerPrefix = ndn::Name(reference.producerPrefix);
  protectedReference.ownerCertificateName = ndn::Name(reference.ownerCertificateName);
  protectedReference.ownerCertificateDigest = reference.ownerCertificateDigest;
  protectedReference.checkpointIdentityDigest = reference.checkpointIdentityDigest;
  protectedReference.wireDigest = reference.protectedWireDigest;
  protectedReference.wireBytes = reference.protectedWireBytes;
  protectedReference.keyEnvelope = reference.keyEnvelope;
  return protectedReference;
}

void
nativeValidateTrainingRestoreReference(const TrainingRestoreReferenceV1& reference)
{
  nativeValidateProtectedKvKeyEnvelope(protectedReferenceOf(reference));
  // The protected object must hold exactly the snapshot this restore names, so
  // an authorized read of the object cannot yield a different snapshot.
  const auto metadata = nativeParseJson(reference.keyEnvelope);
  if (!metadata.is_object() || !metadata.contains("plaintextDigest") ||
      !metadata.at("plaintextDigest").is_string() ||
      metadata.at("plaintextDigest").get<std::string>() != reference.snapshotDigest) {
    throw std::invalid_argument(
      "training restore reference does not protect the snapshot it names");
  }
}

void
TrainingCheckpointContract::validate() const
{
  require(isDigest(programDigest) && isDigest(layoutDigest) && isDigest(initializerDigest) &&
          isDigest(frozenBaseDigest) && isDigest(trainingSourceDigest) &&
          isDigest(trainingGraphDigest),
          "training snapshot contract lacks a sealed program identity");
  require(mode == "sync-dp" || mode == "fedavg", "training snapshot contract mode is invalid");
  require(!hierarchical || replicas == 4, "hierarchical training requires four replicas");
  require(replicas >= 1 && roleOrder.size() == replicas && roles.size() == replicas,
          "training snapshot contract role table differs from the replica count");
  require(totalSteps >= 1, "training snapshot contract has no step");
  require(accumulation >= 1, "training snapshot contract accumulation is invalid");
  geometry.validate();
  require(optimizer.kind != TrainingOptimizerKind::LocalAdamW,
          "LocalAdamW does not support training checkpoints");
  optimizer.validate();
  for (std::size_t index = 0; index < roles.size(); ++index) {
    require(roles[index].roleIndex == index, "training snapshot contract role order is invalid");
    require(!roles[index].shard.id.empty() && !roles[index].shard.version.empty() &&
            isDigest(roles[index].shard.digest),
            "training snapshot contract shard identity is invalid");
  }
  for (std::size_t index = 0; index < steps.size(); ++index) {
    require(steps[index].stepIndex == index, "training snapshot contract step order is invalid");
    require(!steps[index].ranges.empty(), "training snapshot contract step has no range");
  }
}

NativeJson
TrainingCheckpointContract::canonicalJson() const
{
  return contractJson(*this);
}

std::string
TrainingCheckpointContract::digest() const
{
  return nativePlanningDigest(nativeCanonicalJson(canonicalJson()));
}

TrainingCheckpointContract
TrainingCheckpointContract::fromPlan(const NativeTrainingPlanV1& plan)
{
  TrainingCheckpointContract contract;
  contract.programDigest = plan.programDigest;
  contract.layoutDigest = plan.layoutDigest;
  contract.initializerDigest = plan.initializerDigest;
  contract.frozenBaseDigest = plan.frozenBaseDigest;
  contract.trainingSourceDigest = plan.trainingSourceDigest;
  contract.trainingGraphDigest = plan.trainingGraphDigest;
  contract.mode = plan.spec.mode == TrainingReplicaMode::SyncDp ? "sync-dp" : "fedavg";
  contract.hierarchical = plan.spec.hierarchical;
  contract.replicas = plan.spec.replicas;
  contract.accumulation = plan.spec.accumulation;
  contract.totalSteps = plan.totalSteps();
  contract.geometry = plan.geometry;
  contract.roleOrder = plan.roles();
  contract.roles = plan.spec.roles;
  contract.steps = plan.spec.steps;
  contract.optimizer = plan.spec.optimizer;
  std::sort(contract.roles.begin(), contract.roles.end(),
            [] (const TrainingRoleAssignment& left, const TrainingRoleAssignment& right) {
              return left.roleIndex < right.roleIndex;
            });
  contract.validate();
  return contract;
}

std::vector<TrainingShardRange>
trainingNextRanges(const NativeTrainingPlanV1& plan, std::uint64_t completedVersion)
{
  std::vector<TrainingShardRange> ranges;
  if (!plan.spec.steps.empty()) {
    if (completedVersion >= plan.spec.steps.size())
      return ranges;
    const auto& step = plan.spec.steps[static_cast<std::size_t>(completedVersion)];
    std::vector<TrainingShardRange> ordered(plan.spec.replicas);
    std::vector<bool> present(static_cast<std::size_t>(plan.spec.replicas), false);
    for (const auto& entry : step.ranges) {
      if (entry.roleIndex >= plan.spec.replicas)
        throw std::invalid_argument("training step table names an unknown role");
      ordered[static_cast<std::size_t>(entry.roleIndex)] = entry.range;
      present[static_cast<std::size_t>(entry.roleIndex)] = true;
    }
    for (const auto seen : present) {
      if (!seen)
        throw std::invalid_argument("training step table has no range for a role");
    }
    return ordered;
  }
  std::vector<TrainingShardRange> ordered(plan.spec.replicas);
  std::vector<bool> present(static_cast<std::size_t>(plan.spec.replicas), false);
  for (const auto& role : plan.spec.roles) {
    if (role.roleIndex >= plan.spec.replicas)
      throw std::invalid_argument("training role table names an unknown role");
    ordered[static_cast<std::size_t>(role.roleIndex)] = role.shard;
    present[static_cast<std::size_t>(role.roleIndex)] = true;
  }
  for (const auto seen : present) {
    if (!seen)
      throw std::invalid_argument("training role table has no shard for a role");
  }
  return ordered;
}

void
TrainingCheckpointSnapshot::validate() const
{
  contract.validate();
  require(completedVersion >= 1, "training snapshot holds no committed version");
  require(parentVersion == completedVersion - 1,
          "training snapshot parent version does not precede its completed version");
  require(completedVersion <= contract.totalSteps,
          "training snapshot completed version exceeds the contract");
  require(parameters.size() == static_cast<std::size_t>(contract.geometry.parameterCount),
          "training snapshot parameter count differs from the contract layout");
  for (const auto value : parameters) {
    require(std::isfinite(value), "training snapshot holds a non-finite parameter");
  }
  require(isDigest(parameterDigest), "training snapshot parameter digest is invalid");
  // One committed version applies at least one optimizer update; a federated
  // local epoch may apply several.
  require(updates >= completedVersion,
          "training snapshot update count precedes its completed version");
  const bool adamw = contract.optimizer.kind == TrainingOptimizerKind::AdamW;
  if (adamw) {
    require(adam.m.size() == parameters.size() && adam.v.size() == parameters.size(),
            "training snapshot AdamW moments differ from the parameter count");
    for (const auto value : adam.m)
      require(std::isfinite(value), "training snapshot AdamW first moment is non-finite");
    for (const auto value : adam.v)
      require(std::isfinite(value), "training snapshot AdamW second moment is non-finite");
    require(adam.step == updates, "training snapshot AdamW step differs from its update count");
  }
  else {
    require(adam.m.empty() && adam.v.empty() && adam.step == 0,
            "training snapshot carries AdamW moments for an SGD contract");
  }
  if (completedVersion < contract.totalSteps) {
    require(nextRanges.size() == contract.replicas,
            "training snapshot next ranges differ from the logical role count");
  }
  for (const auto& range : nextRanges) {
    require(!range.id.empty() && !range.version.empty() && isDigest(range.digest),
            "training snapshot next range identity is invalid");
  }
  require(!decisions.empty(), "training snapshot carries no applied decision credential");
  for (std::size_t index = 0; index < decisions.size(); ++index) {
    const auto& decision = decisions[index];
    require(!decision.planDigest.empty() && !decision.requestId.empty() &&
            isDigest(decision.parameterDigest),
            "training snapshot decision credential is invalid");
    require(decision.attemptEpoch != 0 && decision.version != 0,
            "training snapshot decision credential lacks an attempt or version");
    require(!decision.members.empty() &&
            std::is_sorted(decision.members.begin(), decision.members.end()) &&
            std::adjacent_find(decision.members.begin(), decision.members.end()) ==
              decision.members.end(),
            "training snapshot decision member set is not sorted and unique");
    if (index != 0)
      require(decision.version > decisions[index - 1].version,
              "training snapshot decision credentials are not in ascending version order");
  }
  require(decisions.back().version == completedVersion,
          "training snapshot decision credential does not describe its completed version");
  require(decisions.back().parameterDigest == parameterDigest,
          "training snapshot decision credential does not describe its parameters");
  require(!originalRequestId.empty() && originalAttemptEpoch != 0,
          "training snapshot lacks its original request or attempt");
  require(!saverIdentity.empty(), "training snapshot lacks its saver identity");
  require(validUntilMs >= createdAtMs, "training snapshot validity precedes its creation");
}

NativeJson
TrainingCheckpointSnapshot::canonicalJson() const
{
  NativeJson ranges = NativeJson::array();
  for (const auto& range : nextRanges)
    ranges.push_back(rangeJson(range));
  NativeJson credentials = NativeJson::array();
  for (const auto& decision : decisions)
    credentials.push_back(decisionJson(decision));
  NativeJson body{
    {"schema", TRAINING_CHECKPOINT_SCHEMA_V1},
    {"contract", contract.canonicalJson()},
    {"contract_digest", contract.digest()},
    {"completed_version", completedVersion},
    {"parent_version", parentVersion},
    {"parameters", valuesJson(parameters)},
    {"parameter_digest", parameterDigest},
    {"adam_m", valuesJson(adam.m)},
    {"adam_v", valuesJson(adam.v)},
    {"adam_step", adam.step},
    {"updates", updates},
    {"next_ranges", std::move(ranges)},
    {"decisions", std::move(credentials)},
    {"original_request_id", originalRequestId},
    {"original_attempt_epoch", originalAttemptEpoch},
    {"saver_identity", saverIdentity},
    {"created_at_ms", createdAtMs},
    {"valid_until_ms", validUntilMs}};
  if (originalRequestDeadlineMs != 0)
    body["original_request_deadline_ms"] = originalRequestDeadlineMs;
  return body;
}

std::vector<std::uint8_t>
encodeTrainingCheckpoint(const TrainingCheckpointSnapshot& snapshot)
{
  snapshot.validate();
  const auto body = snapshot.canonicalJson();
  const auto wire = nativeCanonicalJson(NativeJson{
    {"schema", TRAINING_CHECKPOINT_ENVELOPE_SCHEMA_V1},
    {"body_digest", nativePlanningDigest(nativeCanonicalJson(body))},
    {"body", body}});
  return std::vector<std::uint8_t>(wire.begin(), wire.end());
}

std::string
nativeTrainingCheckpointReference(const std::vector<std::uint8_t>& wire)
{
  return nativePlanningDigest(wire.data(), wire.size());
}

TrainingCheckpointSnapshot
decodeTrainingCheckpoint(const std::vector<std::uint8_t>& wire,
                         const TrainingCheckpointContract& expectedContract)
{
  require(!wire.empty(), "training snapshot wire is empty");
  expectedContract.validate();
  const auto text = std::string(wire.begin(), wire.end());
  const auto envelope = nativeParseJson(text);
  requireObject(envelope, {"schema", "body_digest", "body"},
                "training snapshot envelope is invalid");
  require(envelope.at("schema").get<std::string>() == TRAINING_CHECKPOINT_ENVELOPE_SCHEMA_V1,
          "training snapshot envelope schema is invalid");
  const auto& body = envelope.at("body");
  // The checksum covers the exact body bytes, so a half-written or truncated
  // file is rejected before any field is trusted.
  require(envelope.at("body_digest").get<std::string>() ==
          nativePlanningDigest(nativeCanonicalJson(body)),
          "training snapshot body differs from its checksum");
  auto keys = BODY_KEYS;
  if (body.contains("original_request_deadline_ms"))
    keys.emplace("original_request_deadline_ms");
  requireObject(body, keys, "training snapshot body is invalid");
  require(body.at("schema").get<std::string>() == TRAINING_CHECKPOINT_SCHEMA_V1,
          "training snapshot schema is invalid");

  TrainingCheckpointSnapshot snapshot;
  snapshot.contract = contractFromJson(body.at("contract"));
  require(body.at("contract_digest").get<std::string>() == snapshot.contract.digest(),
          "training snapshot contract differs from its digest");
  require(snapshot.contract.digest() == expectedContract.digest(),
          "training snapshot contract differs from the restore contract");
  snapshot.completedVersion = body.at("completed_version").get<std::uint64_t>();
  snapshot.parentVersion = body.at("parent_version").get<std::uint64_t>();
  snapshot.parameters = valuesFromJson(body.at("parameters"),
                                       "training snapshot parameters are invalid");
  snapshot.parameterDigest = body.at("parameter_digest").get<std::string>();
  snapshot.adam.m = valuesFromJson(body.at("adam_m"),
                                    "training snapshot AdamW moments are invalid");
  snapshot.adam.v = valuesFromJson(body.at("adam_v"),
                                    "training snapshot AdamW moments are invalid");
  snapshot.adam.step = body.at("adam_step").get<std::uint64_t>();
  snapshot.updates = body.at("updates").get<std::uint64_t>();
  for (const auto& range : body.at("next_ranges"))
    snapshot.nextRanges.push_back(rangeFromJson(range));
  for (const auto& decision : body.at("decisions"))
    snapshot.decisions.push_back(decisionFromJson(decision));
  snapshot.originalRequestId = body.at("original_request_id").get<std::string>();
  snapshot.originalAttemptEpoch = body.at("original_attempt_epoch").get<std::uint64_t>();
  snapshot.originalRequestDeadlineMs = body.value("original_request_deadline_ms", std::uint64_t{0});
  snapshot.saverIdentity = body.at("saver_identity").get<std::string>();
  snapshot.createdAtMs = body.at("created_at_ms").get<std::uint64_t>();
  snapshot.validUntilMs = body.at("valid_until_ms").get<std::uint64_t>();
  snapshot.validate();
  return snapshot;
}

void
TrainingCheckpointReference::validate() const
{
  require(!saverIdentity.empty(), "training snapshot reference lacks its Producer identity");
  require(!producerPrefix.empty(), "training snapshot reference lacks its Producer prefix");
  require(isDigest(reference), "training snapshot reference is not a content digest");
  require(wireBytes != 0, "training snapshot reference carries no wire extent");
}

std::string
TrainingCheckpointReference::objectName() const
{
  validate();
  // The immutable object lives under its own Producer's prefix; the content
  // digest is its identity, so a changed snapshot never reuses a name.
  return producerPrefix + "/training-checkpoint/" + reference.substr(7);
}

TrainingCheckpointStore::TrainingCheckpointStore(Options options)
  : m_options(std::move(options))
{
  if (m_options.quotaBytes == 0)
    throw std::invalid_argument("training checkpoint store requires a reserved quota");
  if (m_options.validityMs == 0)
    throw std::invalid_argument("training checkpoint store requires a snapshot validity");
  if (!m_options.nowMs)
    m_options.nowMs = defaultNowMs;
  nativeTrainingRequireRestrictedDirectory(m_options.directory);
}

TrainingCheckpointFile
TrainingCheckpointStore::saveCheckpoint(TrainingCheckpointSnapshot snapshot,
                                        const TrainingCheckpointPublication& publication)
{
  if (snapshot.createdAtMs != 0 || snapshot.validUntilMs != 0)
    throw std::invalid_argument("training snapshot timestamps are stamped by the store");
  if (publication.publisher &&
      (publication.saverIdentity.empty() || publication.producerPrefix.empty())) {
    // A snapshot that cannot be published under its saver's own Producer
    // identity is refused before anything is written.
    throw std::invalid_argument(
      "training snapshot publication requires a Producer identity and prefix");
  }
  const auto now = m_options.nowMs();
  if (now > std::numeric_limits<std::uint64_t>::max() - m_options.validityMs)
    throw std::overflow_error("training snapshot validity deadline overflows");
  snapshot.createdAtMs = now;
  snapshot.validUntilMs = now + m_options.validityMs;
  snapshot.originalRequestDeadlineMs = m_options.requestDeadlineMs;
  auto wire = encodeTrainingCheckpoint(snapshot);

  const auto path = m_options.directory / SNAPSHOT_FILE_NAME;
  // The replaced snapshot and the new temporary file coexist during the atomic
  // replace, so both count against the reserved quota.
  if (wire.size() > availableCheckpointBytes(m_options.directory, m_options.quotaBytes)) {
    throw std::runtime_error("training snapshot exceeds the reserved checkpoint quota");
  }

  detail::writePrivateCheckpointBytes(path,
                                      std::string_view(reinterpret_cast<const char*>(wire.data()),
                                                       wire.size()));
  TrainingCheckpointFile file;
  file.reference = nativeTrainingCheckpointReference(wire);
  file.path = path;
  file.wire = std::move(wire);
  file.validUntilMs = snapshot.validUntilMs;
  if (publication.publisher) {
    // The file is complete and atomically in place, so this is the first moment
    // a reference to it may exist.
    TrainingCheckpointReference reference;
    reference.saverIdentity = publication.saverIdentity;
    reference.producerPrefix = publication.producerPrefix;
    reference.reference = file.reference;
    reference.wireBytes = file.wire.size();
    reference.validUntilMs = file.validUntilMs;
    reference.validate();
    publication.publisher->publish(reference);
  }
  return file;
}

TrainingCheckpointSnapshot
TrainingCheckpointStore::loadCheckpoint(const std::string& reference,
                                        const TrainingCheckpointContract& expectedContract,
                                        std::vector<std::uint8_t>* verifiedWire) const
{
  require(isDigest(reference), "training snapshot reference is not a content digest");
  const auto path = m_options.directory / SNAPSHOT_FILE_NAME;
  struct stat existing{};
  if (::lstat(path.c_str(), &existing) != 0)
    throw std::runtime_error("training snapshot is not retained by this store");
  if (!S_ISREG(existing.st_mode) || existing.st_uid != ::geteuid())
    throw std::runtime_error("training snapshot file is not an owned regular file");
  if (static_cast<std::uint64_t>(existing.st_size) > m_options.quotaBytes)
    throw std::runtime_error("training snapshot file exceeds the reserved checkpoint quota");
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("training snapshot file cannot be read");
  std::vector<std::uint8_t> wire(static_cast<std::size_t>(existing.st_size));
  if (!input.read(reinterpret_cast<char*>(wire.data()), existing.st_size) ||
      input.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("training snapshot file extent changed");
  if (nativeTrainingCheckpointReference(wire) != reference)
    throw std::invalid_argument("retained training snapshot differs from the named reference");
  auto snapshot = decodeTrainingCheckpoint(wire, expectedContract);
  if (m_options.nowMs() > snapshot.validUntilMs)
    throw std::runtime_error("training snapshot validity has ended");
  if (verifiedWire)
    *verifiedWire = std::move(wire);
  return snapshot;
}

namespace {

/** Only the ciphertext survives a successful publication or recovery. */
struct StagedSnapshot
{
  std::filesystem::path path;

  ~StagedSnapshot()
  {
    ::unlink(path.c_str());
  }
};

std::string
checkpointIdentity(const std::string& requester, const std::string& requestId,
                   std::uint64_t attempt, const std::string& snapshotDigest)
{
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", TRAINING_CHECKPOINT_SCHEMA_V1}, {"requester", requester},
    {"request_id", requestId}, {"attempt", attempt}, {"snapshot_digest", snapshotDigest}}));
}

/** One online coordinator owns the directory until the session drains. A
 *  restarted Provider requires its own key and the original decision evidence
 *  before it can release a snapshot to a newly admitted group. */
class ProtectedTrainingCheckpoint final : public TrainingCheckpointPublisher,
                                          public TrainingCheckpointSource
{
public:
  ProtectedTrainingCheckpoint(const NativeTrainingRoleAdmission& admission,
                              const NativeTrainingProviderConfig& config,
                              std::shared_ptr<TrainingDecisionLog> decisions,
                              std::shared_ptr<TrainingCheckpointStore> store)
    : m_directory(config.checkpointDirectory)
    , m_quota(admission.binding.trainingStagingBytes)
    , m_keys(*config.checkpointKeys)
    , m_prefix(config.producerPrefix)
    , m_requester(admission.requesterIdentity)
    , m_requestId(admission.requestId)
    , m_attempt(admission.attemptEpoch)
    , m_planDigest(admission.binding.planDigest)
    , m_contract(TrainingCheckpointContract::fromPlan(*admission.plan))
    , m_restore(admission.plan->spec.restore)
    , m_decisions(std::move(decisions))
    , m_store(std::move(store))
    , m_guard(admission.executionGuard)
  {
    if (m_restore) {
      const auto& ref = *m_restore;
      nativeValidateTrainingRestoreReference(ref);
      require(ref.saverIdentity == config.saverIdentity && ref.producerPrefix == m_prefix &&
              ref.ownerCertificateName == m_keys.certificate.getName().toUri() &&
              ref.originalRequestId != m_requestId && ref.originalAttemptEpoch < m_attempt &&
              ref.checkpointIdentityDigest == checkpointIdentity(m_requester,
                ref.originalRequestId, ref.originalAttemptEpoch, ref.snapshotDigest),
              "training restore does not belong to this requester, saver or attempt");
    }
    m_lock = ::open(m_directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (m_lock < 0 || ::flock(m_lock, LOCK_EX | LOCK_NB) < 0) {
      if (m_lock >= 0)
        ::close(m_lock);
      throw std::runtime_error("training snapshot directory unavailable or in use");
    }
    try {
      discardInterruptedCheckpoints(m_directory, m_lock);
    }
    catch (...) {
      ::close(m_lock);
      throw;
    }
  }

  ~ProtectedTrainingCheckpoint() override
  {
    ::close(m_lock);
  }

  void
  publish(const TrainingCheckpointReference& reference) override
  {
    const StagedSnapshot plain{m_directory / SNAPSHOT_FILE_NAME};
    require(reference.saverIdentity == m_keys.certificate.getIdentity().toUri() &&
            reference.producerPrefix == m_prefix && reference.validUntilMs > defaultNowMs(),
            "training snapshot publication does not match its online saver");
    const auto identity = checkpointIdentity(m_requester, m_requestId, m_attempt,
                                             reference.reference);
    const auto available = availableCheckpointBytes(m_directory, m_quota);
    const auto protectedRef = nativeProtectPortableKvCheckpoint(
      plain.path, m_directory / PROTECTED_FILE_NAME, m_keys.certificate, ndn::Name(m_prefix),
      identity, limits(reference.wireBytes, available));
    TrainingRestoreReferenceV1 result;
    result.saverIdentity = reference.saverIdentity;
    result.producerPrefix = m_prefix;
    result.ownerCertificateName = protectedRef.ownerCertificateName.toUri();
    result.ownerCertificateDigest = protectedRef.ownerCertificateDigest;
    result.checkpointIdentityDigest = identity;
    result.protectedWireDigest = protectedRef.wireDigest;
    result.protectedWireBytes = protectedRef.wireBytes;
    result.keyEnvelope = protectedRef.keyEnvelope;
    result.snapshotDigest = reference.reference;
    result.originalRequestId = m_requestId;
    result.originalAttemptEpoch = m_attempt;
    nativeValidateTrainingRestoreReference(result);
    m_published = std::move(result);
  }

  std::optional<TrainingRestoreReferenceV1>
  publishedReference() const override
  {
    return m_published;
  }

  void
  markCompleted() const
  {
    if (!m_published)
      return;
    if (m_guard)
      m_guard();
    const auto proof = completionProof(*m_published, m_planDigest);
    if (proof.size() > availableCheckpointBytes(m_directory, m_quota))
      throw std::runtime_error("training completion record exceeds its quota");
    detail::writePrivateCheckpointBytes(m_directory / COMPLETION_FILE_NAME, proof);
  }

  bool
  originalAttemptActive()
  {
    if (!m_restore)
      throw std::logic_error("training restore requires a sealed protected reference");
    const auto& ref = *m_restore;
    const auto available = availableCheckpointBytes(m_directory, m_quota);
    ndn::security::KeyChain keys(m_keys.pibLocator, m_keys.tpmLocator);
    const auto path = m_directory / SNAPSHOT_FILE_NAME;
    nativeRecoverProtectedPortableKvCheckpoint(
      m_directory / PROTECTED_FILE_NAME, path, protectedReferenceOf(ref), m_keys.certificate,
      keys, limits(available, ref.protectedWireBytes));
    const StagedSnapshot plain{path};
    std::vector<std::uint8_t> wire;
    const auto snapshot = m_store->loadCheckpoint(ref.snapshotDigest, m_contract, &wire);
    require(snapshot.originalRequestId == ref.originalRequestId &&
            snapshot.originalAttemptEpoch == ref.originalAttemptEpoch &&
            snapshot.saverIdentity == ref.saverIdentity,
            "training snapshot differs from its original attempt");
    const auto& last = snapshot.decisions.back();
    TrainingDecisionRecord saved;
    require(last.requestId == ref.originalRequestId &&
            last.attemptEpoch == ref.originalAttemptEpoch &&
            m_decisions->lookup({last.planDigest, last.requestId, last.attemptEpoch,
                                 last.version}, &saved) == TrainingDecisionLookup::Decided &&
            nativeTrainingDecisionRecordCanonical(saved) ==
              nativeTrainingDecisionRecordCanonical(last),
            "training snapshot lacks its durable decision");

    // A final commit alone says nothing about Applied or COMPLETE. Only the
    // exact post-confirmation marker or the old Selection's authenticated
    // expiry proves the old attempt cannot advance.
    if (snapshot.originalRequestDeadlineMs == 0 ||
        defaultNowMs() < snapshot.originalRequestDeadlineMs) {
      std::ifstream marker(m_directory / COMPLETION_FILE_NAME, std::ios::binary);
      if (!marker)
        return true;
      const auto proof = completionProof(ref, last.planDigest);
      std::string actual(proof.size(), '\0');
      if (!marker.read(actual.data(), static_cast<std::streamsize>(actual.size())) ||
          actual != proof || marker.peek() != std::char_traits<char>::eof())
        return true;
    }
    m_validUntilMs = snapshot.validUntilMs;
    m_recovered = std::move(wire);
    return false;
  }

  std::vector<std::uint8_t>
  recover(const std::string& reference) override
  {
    if (!m_restore || reference != m_restore->snapshotDigest ||
        (m_recovered.empty() && originalAttemptActive()) || defaultNowMs() >= m_validUntilMs)
      throw std::runtime_error("training snapshot is unauthorized, active or expired");
    if (m_guard)
      m_guard();
    return std::exchange(m_recovered, {});
  }

private:
  NativeProtectedKvCheckpointLimitsV1
  limits(std::uint64_t plain, std::uint64_t wire) const
  {
    constexpr std::uint64_t MAX_PROTECTED_BYTES = 1'000'000'000;
    return {std::min(plain, MAX_PROTECTED_BYTES), std::min(wire, MAX_PROTECTED_BYTES),
            [this] {
              if (m_guard)
                m_guard();
              return false;
            }};
  }

  std::string
  completionProof(const TrainingRestoreReferenceV1& ref, const std::string& planDigest) const
  {
    TrainingDecisionRecord terminal;
    const TrainingDecisionKey key{planDigest, ref.originalRequestId, ref.originalAttemptEpoch,
                                  m_contract.totalSteps};
    require(m_decisions->lookup(key, &terminal) == TrainingDecisionLookup::Decided,
            "training completion lacks the final durable decision");
    return nativePlanningDigest(ref.canonicalJson() +
                                nativeTrainingDecisionRecordCanonical(terminal));
  }

  std::filesystem::path m_directory;
  std::uint64_t m_quota;
  NativeTrainingProviderConfig::CheckpointKeys m_keys;
  std::string m_prefix;
  std::string m_requester;
  std::string m_requestId;
  std::uint64_t m_attempt;
  std::string m_planDigest;
  TrainingCheckpointContract m_contract;
  std::optional<TrainingRestoreReferenceV1> m_restore;
  std::shared_ptr<TrainingDecisionLog> m_decisions;
  std::shared_ptr<TrainingCheckpointStore> m_store;
  std::function<void()> m_guard;
  int m_lock = -1;
  std::optional<TrainingRestoreReferenceV1> m_published;
  std::vector<std::uint8_t> m_recovered;
  std::uint64_t m_validUntilMs = 0;
};

} // namespace

NativeTrainingCheckpointing
makeNativeTrainingCheckpointing(const NativeTrainingRoleAdmission& admission,
                                const NativeTrainingProviderConfig& config)
{
  NativeTrainingCheckpointing ports;
  const auto& plan = *admission.plan;
  if (admission.requestDeadlineMs != 0) {
    require(!config.decisionLogDirectory.empty(),
            "training Selection requires a durable decision log");
    const auto now = defaultNowMs();
    const auto remaining =
      admission.requestDeadlineMs > now ? admission.requestDeadlineMs - now : 0;
    require(config.decisionRequestValidityMs >= remaining,
            "training decision validity does not cover the Selection lifetime");
    // A restore reference does not expose the cursor. record() enforces the
    // actual remaining quota under the cross-process lock on every write.
    if (plan.spec.restoreReference.empty()) {
      require(config.decisionMaxRecords >= plan.totalSteps(),
              "training decision log capacity is smaller than the plan");
    }
  }
  if (!config.decisionLogDirectory.empty()) {
    TrainingDecisionLog::Options options;
    options.directory = config.decisionLogDirectory;
    options.retention.requestValidityMs = config.decisionRequestValidityMs;
    options.retention.replayWindowMs = config.decisionReplayWindowMs;
    options.maxRecords = config.decisionMaxRecords;
    ports.decisions = std::make_shared<TrainingDecisionLog>(std::move(options));
  }
  const auto& spec = plan.spec;
  if (admission.role != plan.coordinatorRole() ||
      (spec.checkpointEvery == 0 && spec.restoreReference.empty()))
    return ports;
  require(config.checkpointKeys && !config.checkpointDirectory.empty() && ports.decisions &&
          config.checkpointKeys->certificate.getIdentity().toUri() == config.saverIdentity &&
          config.checkpointKeys->certificate.isValid() &&
          !config.checkpointKeys->pibLocator.empty() && !config.checkpointKeys->tpmLocator.empty(),
          "training checkpoint requires the serving Provider's RSA identity and decision log");
  require(spec.restoreReference.empty() || spec.restore.has_value(),
          "training restore requires a protected reference");
  require(std::any_of(config.shardPermissions.begin(), config.shardPermissions.end(),
    [&] (const NativeTrainingOfferGrantV1& grant) {
      return grant.requesterIdentity == admission.requesterIdentity &&
             grant.programDigest == plan.programDigest &&
             grant.trainingSourceDigest == plan.trainingSourceDigest &&
             grant.trainingGraphDigest == plan.trainingGraphDigest &&
             std::includes(grant.shards.begin(), grant.shards.end(),
                           admission.binding.shards.begin(), admission.binding.shards.end());
    }), "training checkpoint requires the current requester's shard authorization");

  TrainingCheckpointStore::Options options;
  options.directory = config.checkpointDirectory;
  require(config.checkpointQuotaBytes >= admission.binding.trainingStagingBytes,
          "training checkpoint exceeds the local staging quota");
  options.quotaBytes = admission.binding.trainingStagingBytes;
  options.validityMs = config.checkpointValidityMs;
  options.requestDeadlineMs = admission.requestDeadlineMs;
  auto store = std::make_shared<TrainingCheckpointStore>(std::move(options));
  const auto owner = std::make_shared<ProtectedTrainingCheckpoint>(
    admission, config, ports.decisions, store);
  if (spec.checkpointEvery != 0) {
    ports.store = std::move(store);
    ports.publisher = owner;
    ports.saverIdentity = config.saverIdentity;
    ports.producerPrefix = config.producerPrefix;
    ports.markCompleted = [owner] { owner->markCompleted(); };
  }
  if (spec.restore) {
    ports.source = owner;
    ports.originalAttemptActive = [owner] { return owner->originalAttemptActive(); };
  }
  return ports;
}

} // namespace ndnsf::di
