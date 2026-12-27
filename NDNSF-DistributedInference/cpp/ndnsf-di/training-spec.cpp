#include "NDNSF-DistributedInference/cpp/ndnsf-di/training.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/training-bindings.hpp"

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

namespace ndnsf::di {
namespace {

constexpr std::pair<TrainingOptimizerKind, const char*> OPTIMIZERS[]{
  {TrainingOptimizerKind::Sgd, "SGD"},
  {TrainingOptimizerKind::AdamW, "AdamW"},
  {TrainingOptimizerKind::LocalAdamW, "LocalAdamW"},
};

TrainingOptimizerKind
optimizerKind(std::string_view name)
{
  for (const auto& [kind, label] : OPTIMIZERS)
    if (name == label)
      return kind;
  throw std::invalid_argument("training optimizer kind is unsupported");
}

void
validateOptimizerScope(TrainingOptimizerKind kind, bool fedAvg, std::uint64_t replicas,
                       bool hierarchical, bool checkpointing)
{
  if (kind == TrainingOptimizerKind::LocalAdamW &&
      (!fedAvg || replicas < 2 || hierarchical || checkpointing))
    throw std::invalid_argument("LocalAdamW requires flat multi-role FedAvg without checkpoints");
  if (fedAvg && kind == TrainingOptimizerKind::AdamW)
    throw std::invalid_argument("federated training requires no-momentum local SGD without decay");
}

bool
isDigest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [](char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

void
requireFinite(double value, const char* name)
{
  if (!std::isfinite(value))
    throw std::invalid_argument(std::string("training optimizer ") + name + " is not finite");
}

std::uint64_t
addChecked(std::uint64_t left, std::uint64_t right, const char* what)
{
  if (left > std::numeric_limits<std::uint64_t>::max() - right)
    throw std::overflow_error(std::string("training resource ") + what + " overflows uint64");
  return left + right;
}

std::uint64_t
mulChecked(std::uint64_t left, std::uint64_t right, const char* what)
{
  if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left)
    throw std::overflow_error(std::string("training resource ") + what + " overflows uint64");
  return left * right;
}

bool
readEnabledFlag(const NativeJson& root, std::set<std::string>& keys, const std::string& name)
{
  if (!root.contains(name))
    return false;
  if (!root.at(name).is_boolean() || !root.at(name).get<bool>())
    throw std::invalid_argument("training " + name + " flag must be true when present");
  keys.insert(name);
  return true;
}

void
validateHierarchy(bool hierarchical, std::uint64_t replicas)
{
  if (hierarchical && replicas != 4)
    throw std::invalid_argument("hierarchical training requires four replicas");
}

/** Deterministic training increment from the sealed fields the formula reads.
 *
 * A sealed role binding carries mode, replica count, optimizer kind and
 * checkpoint interval without the full role table, so the recomputation shared
 * by binding validation, placement, lease charge and Provider recheck must not
 * require a complete TrainingSpec. Every caller still validates its own inputs.
 */
TrainingResourceIncrement
trainingResourceIncrementFromSealedFields(TrainingReplicaMode mode, std::uint64_t replicas,
                                          bool hierarchical,
                                          TrainingOptimizerKind optimizer,
                                          std::uint64_t checkpointEvery,
                                          std::uint64_t restoreBytes,
                                          std::size_t parameterCount, std::size_t sampleCapacity,
                                          std::size_t featureWidth, std::size_t labelWidth)
{
  if (replicas == 0 || replicas > 64)
    throw std::invalid_argument("training replica count is out of range");
  if (parameterCount == 0 || sampleCapacity == 0)
    throw std::invalid_argument("training resource geometry is empty");
  const auto parameterBytes = mulChecked(static_cast<std::uint64_t>(parameterCount), 4,
                                         "parameter bytes");
  const auto elements = addChecked(static_cast<std::uint64_t>(featureWidth),
                                   static_cast<std::uint64_t>(labelWidth), "sample width");
  const auto rowBytes = mulChecked(addChecked(elements, 1, "sample mask"), 4, "sample row bytes");
  const auto sampleBytes = mulChecked(static_cast<std::uint64_t>(sampleCapacity), rowBytes,
                                      "sample bytes");
  const bool adamw = optimizer == TrainingOptimizerKind::AdamW;
  const bool fedavg = mode == TrainingReplicaMode::FedAvg;
  const bool multi = replicas > 1;
  std::uint64_t host = 0;
  host = addChecked(host, mulChecked(4, parameterBytes, "parameter buffers"), "host bytes");
  if (adamw)
    host = addChecked(host, mulChecked(2, parameterBytes, "AdamW moments"), "host bytes");
  if (optimizer == TrainingOptimizerKind::LocalAdamW) {
    // The round's private m/v and the next pair coexist until the update succeeds.
    host = addChecked(host, mulChecked(4, parameterBytes, "local AdamW moments"), "host bytes");
  }
  host = addChecked(host, sampleBytes, "host bytes");
  if (fedavg)
    host = addChecked(host, parameterBytes, "federated work copy");
  if (multi)
    host = addChecked(host, mulChecked(2, parameterBytes, "aggregation buffers"), "host bytes");
  // Every training request stages at least its bounded control and decision
  // objects, including a single-replica plan that publishes no network object.
  // A zero staging increment would make the sealed resource view incomplete.
  std::uint64_t staging = addChecked(0, 4096, "staging bytes");
  if (hierarchical) {
    // Reserve the leader peak on every eligible Provider. Sync DP can retain
    // two sums. FedAvg accumulates in FP64 and releases the input buckets
    // before staging the FP32 group delta.
    host = addChecked(host, mulChecked(2, parameterBytes, "hierarchical sums"), "host bytes");
    staging = addChecked(staging, parameterBytes, "hierarchical publication");
  }
  if (checkpointEvery > 0) {
    // JSON encodes each FP32 as a decimal with a delimiter. Allow 32 bytes
    // per number and space for the envelope, credentials and completion proof.
    // The previous ciphertext, new plaintext and new ciphertext can coexist.
    const auto numbers = mulChecked(parameterCount, adamw ? 3 : 1, "snapshot values");
    const auto extent = addChecked(mulChecked(numbers, 32, "snapshot decimals"), 8192,
                                   "snapshot envelope");
    staging = addChecked(staging, mulChecked(extent, 3, "snapshot files"), "staging bytes");
  }
  // Restore retains the admitted bundle while decoding the snapshot.
  if (restoreBytes != 0) {
    staging = addChecked(staging, mulChecked(2, restoreBytes, "restore files"),
                         "restore staging");
    host = addChecked(host, mulChecked(2, restoreBytes, "restore buffers"), "host bytes");
  }
  if (fedavg && multi)
    staging = addChecked(staging, parameterBytes, "staging bytes");
  // The execution lease proof requires host >= staging. A tiny program's
  // staging control cost can exceed its host buffers, so charge the staging
  // peak as the host floor; for larger programs the host bound already covers
  // it and neither value is inflated.
  if (staging > host)
    host = staging;
  return {host, staging};
}

NativeJson
shardJson(const TrainingShardRange& shard)
{
  return NativeJson{{"id", shard.id}, {"version", shard.version}, {"digest", shard.digest},
                    {"begin", shard.begin}, {"count", shard.count},
                    {"batch_rows", shard.batchRows}};
}

TrainingShardRange
shardFromJson(const NativeJson& value)
{
  if (!value.is_object())
    throw std::invalid_argument("training shard range is not an object");
  std::set<std::string> keys{"id", "version", "digest", "begin", "count", "batch_rows"};
  if (value.size() != keys.size())
    throw std::invalid_argument("training shard range field cover is invalid");
  for (const auto& key : keys)
    if (!value.contains(key))
      throw std::invalid_argument("training shard range omits a field");
  TrainingShardRange shard;
  shard.id = value.at("id").get<std::string>();
  shard.version = value.at("version").get<std::string>();
  shard.digest = value.at("digest").get<std::string>();
  shard.begin = value.at("begin").get<std::uint64_t>();
  shard.count = value.at("count").get<std::uint64_t>();
  shard.batchRows = value.at("batch_rows").get<std::uint64_t>();
  return shard;
}

void
validateShard(const TrainingShardRange& shard, const char* context)
{
  if (shard.id.empty() || shard.version.empty() || !isDigest(shard.digest) ||
      shard.count == 0 || shard.batchRows == 0)
    throw std::invalid_argument(std::string(context) + " shard range is incomplete");
  if (shard.id.find('/') != std::string::npos || shard.id.find('\\') != std::string::npos ||
      shard.id.find('\0') != std::string::npos || shard.id.size() > 256)
    throw std::invalid_argument(std::string(context) + " shard id is not an opaque identifier");
  if (shard.version.size() > 256)
    throw std::invalid_argument(std::string(context) + " shard version exceeds bound");
  if (shard.begin > std::numeric_limits<std::uint64_t>::max() - shard.count)
    throw std::overflow_error(std::string(context) + " shard range overflows uint64");
}

bool
sameShardIdentity(const TrainingShardRange& left, const TrainingShardRange& right)
{
  return left.id == right.id && left.version == right.version && left.digest == right.digest;
}


bool
isCanonicalRequesterIdentity(const std::string& value)
{
  if (value.empty() || value.front() != '/' || value.size() > 1024)
    return false;
  try {
    const ndn::Name name(value);
    return !name.empty() && name.toUri() == value;
  }
  catch (const std::exception&) {
    return false;
  }
}

void
validateRequesterIdentity(const std::string& value, const char* context)
{
  if (!isCanonicalRequesterIdentity(value))
    throw std::invalid_argument(std::string(context) + " requester identity is not canonical");
}

/** Reject a name that is not a canonical NDN name or that carries a traversal
 *  component, so a sealed restore reference can never name a foreign prefix. */
bool
isCanonicalRestoreName(const std::string& value)
{
  if (value.empty() || value.size() > 4096)
    return false;
  try {
    const ndn::Name name(value);
    if (name.empty() || name.toUri() != value)
      return false;
    for (const auto& component : name) {
      const auto text = component.toUri();
      if (text == "." || text == "..")
        return false;
    }
    return true;
  }
  catch (const std::exception&) {
    return false;
  }
}

void
validateReceiverList(const std::vector<std::string>& receivers, const char* context)
{
  std::set<std::string> ordered;
  for (const auto& receiver : receivers) {
    if (!isCanonicalRequesterIdentity(receiver))
      throw std::invalid_argument(std::string(context) + " update receiver is not canonical");
    if (!ordered.insert(receiver).second)
      throw std::invalid_argument(std::string(context) + " repeats an update receiver");
  }
  if (!std::is_sorted(receivers.begin(), receivers.end()))
    throw std::invalid_argument(std::string(context) + " update receivers are not sorted");
}

std::vector<std::string>
parseReceiverList(const NativeJson& value)
{
  if (!value.is_array())
    throw std::invalid_argument("training update receiver list is not an array");
  std::vector<std::string> result;
  for (const auto& entry : value) {
    if (!entry.is_string())
      throw std::invalid_argument("training update receiver entry is not a string");
    result.push_back(entry.get<std::string>());
  }
  validateReceiverList(result, "training update receiver list");
  return result;
}

void
validateGeometry(const NativeTrainingGeometryV1& geometry)
{
  geometry.validate();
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
parseGeometry(const NativeJson& value)
{
  if (!value.is_object() || value.size() != 4 || !value.contains("parameter_count") ||
      !value.contains("sample_capacity") || !value.contains("feature_width") ||
      !value.contains("label_width"))
    throw std::invalid_argument("training discovery geometry is invalid");
  NativeTrainingGeometryV1 geometry;
  geometry.parameterCount = value.at("parameter_count").get<std::uint64_t>();
  geometry.sampleCapacity = value.at("sample_capacity").get<std::uint64_t>();
  geometry.featureWidth = value.at("feature_width").get<std::uint64_t>();
  geometry.labelWidth = value.at("label_width").get<std::uint64_t>();
  geometry.validate();
  return geometry;
}

} // namespace

const char*
detail::trainingOptimizerName(TrainingOptimizerKind kind)
{
  for (const auto& [value, label] : OPTIMIZERS)
    if (value == kind)
      return label;
  throw std::invalid_argument("training optimizer kind is unsupported");
}

void
TrainingRestoreReferenceV1::validate() const
{
  for (const auto* value : {&saverIdentity, &producerPrefix, &ownerCertificateName,
                            &originalRequestId}) {
    if (!isCanonicalRestoreName(*value))
      throw std::invalid_argument("training restore reference name is not canonical");
  }
  const ndn::Name saver(saverIdentity);
  const ndn::Name prefix(producerPrefix);
  const ndn::Name certificate(ownerCertificateName);
  // The immutable object is published under its own saver's prefix, and the
  // owner certificate belongs to that same saver.
  if (!saver.isPrefixOf(prefix))
    throw std::invalid_argument("training restore reference prefix escapes its saver identity");
  if (!saver.isPrefixOf(certificate) || certificate.size() <= saver.size()) {
    throw std::invalid_argument(
      "training restore reference certificate escapes its saver identity");
  }
  for (const auto* value : {&ownerCertificateDigest, &checkpointIdentityDigest,
                            &protectedWireDigest, &snapshotDigest}) {
    if (!isDigest(*value))
      throw std::invalid_argument("training restore reference digest is invalid");
  }
  if (protectedWireBytes == 0)
    throw std::invalid_argument("training restore reference carries no protected wire extent");
  if (keyEnvelope.empty() || keyEnvelope.size() > 16384)
    throw std::invalid_argument("training restore reference key envelope is out of range");
  if (originalAttemptEpoch == 0)
    throw std::invalid_argument("training restore reference lacks its original attempt");
  // The published object is protected; it is never the plaintext snapshot wire.
  if (protectedWireDigest == snapshotDigest)
    throw std::invalid_argument("training restore reference names an unprotected snapshot wire");
}

std::string
TrainingRestoreReferenceV1::canonicalJson() const
{
  validate();
  return nativeCanonicalJson(NativeJson{
    {"saver_identity", saverIdentity},
    {"producer_prefix", producerPrefix},
    {"owner_certificate_name", ownerCertificateName},
    {"owner_certificate_digest", ownerCertificateDigest},
    {"checkpoint_identity_digest", checkpointIdentityDigest},
    {"protected_wire_digest", protectedWireDigest},
    {"protected_wire_bytes", protectedWireBytes},
    {"key_envelope", keyEnvelope},
    {"snapshot_digest", snapshotDigest},
    {"original_request_id", originalRequestId},
    {"original_attempt_epoch", originalAttemptEpoch}});
}

TrainingRestoreReferenceV1
TrainingRestoreReferenceV1::fromCanonicalJson(const std::string& json)
{
  const auto root = nativeParseJson(json);
  const std::set<std::string> keys{"saver_identity", "producer_prefix",
    "owner_certificate_name", "owner_certificate_digest", "checkpoint_identity_digest",
    "protected_wire_digest", "protected_wire_bytes", "key_envelope", "snapshot_digest",
    "original_request_id", "original_attempt_epoch"};
  if (!root.is_object() || root.size() != keys.size())
    throw std::invalid_argument("training restore reference field cover is invalid");
  for (const auto& key : keys)
    if (!root.contains(key))
      throw std::invalid_argument("training restore reference omits a field");
  if (nativeCanonicalJson(root) != json)
    throw std::invalid_argument("training restore reference is not canonically encoded");
  TrainingRestoreReferenceV1 reference;
  reference.saverIdentity = root.at("saver_identity").get<std::string>();
  reference.producerPrefix = root.at("producer_prefix").get<std::string>();
  reference.ownerCertificateName = root.at("owner_certificate_name").get<std::string>();
  reference.ownerCertificateDigest = root.at("owner_certificate_digest").get<std::string>();
  reference.checkpointIdentityDigest = root.at("checkpoint_identity_digest").get<std::string>();
  reference.protectedWireDigest = root.at("protected_wire_digest").get<std::string>();
  reference.protectedWireBytes = root.at("protected_wire_bytes").get<std::uint64_t>();
  reference.keyEnvelope = root.at("key_envelope").get<std::string>();
  reference.snapshotDigest = root.at("snapshot_digest").get<std::string>();
  reference.originalRequestId = root.at("original_request_id").get<std::string>();
  reference.originalAttemptEpoch = root.at("original_attempt_epoch").get<std::uint64_t>();
  reference.validate();
  return reference;
}

std::uint64_t
TrainingSpec::totalSteps() const
{
  return mode == TrainingReplicaMode::SyncDp ? steps.size() : rounds;
}

std::uint64_t
TrainingSpec::fedAvgBaseVersion(std::uint64_t roleIndex, std::uint64_t parentVersion) const
{
  if (mode != TrainingReplicaMode::FedAvg || roleIndex >= replicas || parentVersion >= rounds)
    throw std::invalid_argument("federated contribution is outside the role or round table");
  if (parentVersion > 0 &&
      std::binary_search(lookaheadRoles.begin(), lookaheadRoles.end(), roleIndex))
    return parentVersion - 1;
  return parentVersion;
}

std::map<std::uint64_t, std::vector<std::string>>
TrainingSpec::roleShardIds() const
{
  std::map<std::uint64_t, std::vector<std::string>> result;
  for (const auto& role : roles) {
    auto& ids = result[role.roleIndex];
    if (std::find(ids.begin(), ids.end(), role.shard.id) == ids.end())
      ids.push_back(role.shard.id);
  }
  for (const auto& step : steps)
    for (const auto& range : step.ranges) {
      auto& ids = result[range.roleIndex];
      if (std::find(ids.begin(), ids.end(), range.range.id) == ids.end())
        ids.push_back(range.range.id);
    }
  for (auto& [role, ids] : result)
    std::sort(ids.begin(), ids.end());
  return result;
}

void
TrainingSpec::validate() const
{
  validateHierarchy(hierarchical, replicas);
  if (binaryOptimizerDigest && (!hierarchical || optimizer.kind != TrainingOptimizerKind::AdamW))
    throw std::invalid_argument("binary optimizer digest requires hierarchical AdamW");
  if (replicas == 0 || replicas > 64)
    throw std::invalid_argument("training replica count is out of range");
  if (roles.size() != replicas)
    throw std::invalid_argument("training role table does not match the replica count");
  const bool checkpointing = checkpointEvery != 0 || checkpointOnce || restore ||
                             !restoreReference.empty();
  validateOptimizerScope(optimizer.kind, mode == TrainingReplicaMode::FedAvg, replicas,
                         hierarchical, checkpointing);
  if (optimizer.kind == TrainingOptimizerKind::LocalAdamW &&
      (steps.empty() || !lookaheadRoles.empty()))
    throw std::invalid_argument("LocalAdamW requires explicit rounds without lookahead");
  if (!lookaheadRoles.empty()) {
    if (mode != TrainingReplicaMode::FedAvg || hierarchical || steps.empty() || rounds < 2 ||
        checkpointing)
      throw std::invalid_argument(
        "lookahead requires flat segmented FedAvg without checkpoints or restore");
    std::uint64_t previous = 0;
    for (const auto index : lookaheadRoles) {
      if (index <= previous || index >= replicas)
        throw std::invalid_argument("lookahead roles must be increasing member indexes");
      previous = index;
    }
  }
  for (std::size_t index = 0; index < roles.size(); ++index) {
    const auto& role = roles[index];
    if (role.roleIndex != index)
      throw std::invalid_argument("training role indexes are not contiguous and ascending");
    validateShard(role.shard, "training role");
    if (role.shard.count > 1ULL << 32)
      throw std::invalid_argument("training role sample count exceeds bound");
  }
  if (maxResultBytes == 0 || maxResultBytes > (64ULL << 20))
    throw std::invalid_argument("training result bound is out of range");
  if (!restoreReference.empty() && !isDigest(restoreReference))
    throw std::invalid_argument("training restore reference is not a digest");
  if (restore) {
    restore->validate();
    // The digest a restore reads and the snapshot its structured reference
    // names must be the same object.
    if (restore->snapshotDigest != restoreReference) {
      throw std::invalid_argument(
        "training restore reference digest differs from its structured reference");
    }
  }
  if (accumulation == 0 || accumulation > 4096)
    throw std::invalid_argument("training accumulation is out of range");
  optimizer.validate();
  for (const auto& value : {optimizer.learningRate, optimizer.beta1, optimizer.beta2,
                            optimizer.epsilon, optimizer.weightDecay})
    requireFinite(value, "hyperparameter");
  if (optimizer.learningRate <= 0.0 || optimizer.epsilon <= 0.0)
    throw std::invalid_argument("training optimizer learning rate and epsilon must be positive");
  if (optimizer.beta1 < 0.0 || optimizer.beta1 >= 1.0 ||
      optimizer.beta2 < 0.0 || optimizer.beta2 >= 1.0)
    throw std::invalid_argument("training optimizer betas must lie in [0, 1)");
  if (optimizer.weightDecay < 0.0)
    throw std::invalid_argument("training optimizer weight decay must be non-negative");

  if (mode == TrainingReplicaMode::SyncDp) {
    if (rounds != 0)
      throw std::invalid_argument("synchronous DP training does not take rounds");
    if (steps.empty() || steps.size() > 100000)
      throw std::invalid_argument("synchronous DP training requires bounded steps");
  }
  else {
    if (mode != TrainingReplicaMode::FedAvg)
      throw std::invalid_argument("training replica mode is unsupported");
    if (rounds == 0 || rounds > 100000)
      throw std::invalid_argument("federated training requires bounded rounds");
    if (!steps.empty() && steps.size() != rounds)
      throw std::invalid_argument("federated range table must cover every round");
    if (accumulation != 1)
      throw std::invalid_argument("federated training does not accumulate gradients");
    if (optimizer.weightDecay != 0.0)
      throw std::invalid_argument("federated training requires zero weight decay");
  }
  if (!steps.empty()) {
    std::vector<std::vector<TrainingShardRange>> perRole(roles.size());
    for (std::size_t index = 0; index < steps.size(); ++index) {
      const auto& step = steps[index];
      if (step.stepIndex != index || step.ranges.size() != replicas)
        throw std::invalid_argument("training step table is incomplete");
      for (std::size_t role = 0; role < step.ranges.size(); ++role) {
        const auto& range = step.ranges[role].range;
        if (step.ranges[role].roleIndex != role)
          throw std::invalid_argument("training step role ranges are not ascending");
        validateShard(range, "training step");
        if (!sameShardIdentity(range, roles[role].shard))
          throw std::invalid_argument("training step range differs from the role's shard identity");
        if (range.begin < roles[role].shard.begin ||
            range.begin + range.count > roles[role].shard.begin + roles[role].shard.count)
          throw std::invalid_argument("training step range exceeds its role's owned range");
        if (mode == TrainingReplicaMode::FedAvg && range.batchRows != roles[role].shard.batchRows)
          throw std::invalid_argument("federated round batch size differs from the owned shard");
        if (mode == TrainingReplicaMode::SyncDp &&
            1 + (range.count - 1) / range.batchRows > accumulation)
          throw std::invalid_argument("training step batch count exceeds accumulation");
        perRole[role].push_back(range);
      }
    }
    for (std::size_t role = 0; role < roles.size(); ++role) {
      const auto& owned = roles[role].shard;
      auto& ranges = perRole[role];
      // Only synchronous DP may visit disjoint ranges out of shard order.
      if (mode == TrainingReplicaMode::SyncDp) {
        std::sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) {
          return std::tie(a.begin, a.count) < std::tie(b.begin, b.count);
        });
      }
      auto next = owned.begin;
      for (const auto& range : ranges) {
        if (range.begin < next)
          throw std::invalid_argument("training step ranges overlap within a role");
        if (range.begin > next)
          throw std::invalid_argument("training step ranges leave a gap within a role");
        next = range.begin + range.count;
      }
      if (next != owned.begin + owned.count)
        throw std::invalid_argument("training step ranges do not cover the role's owned range");
    }
  }
  // Compare ownership across the whole plan. Two roles can revisit the same
  // sample in different steps even when each individual step is disjoint.
  for (std::size_t left = 0; left < roles.size(); ++left) {
    const auto& a = roles[left].shard;
    for (std::size_t right = left + 1; right < roles.size(); ++right) {
      const auto& b = roles[right].shard;
      if (!sameShardIdentity(a, b))
        continue;
      if (mode == TrainingReplicaMode::FedAvg)
        throw std::invalid_argument("federated training roles must own distinct local shards");
      if (a.begin < b.begin + b.count && b.begin < a.begin + a.count)
        throw std::invalid_argument("training step assigns an overlapping sample range");
    }
  }
  if (checkpointOnce && checkpointEvery == 0)
    throw std::invalid_argument("training single checkpoint requires a save interval");
  if (checkpointEvery > totalSteps())
    throw std::invalid_argument("training checkpoint interval exceeds the total steps");
}

NativeJson
detail::trainingSpecValue(const TrainingSpec& input)
{
  NativeJson roleRows = NativeJson::array();
  for (const auto& role : input.roles)
    roleRows.push_back(NativeJson{{"role_index", role.roleIndex}, {"shard", shardJson(role.shard)}});
  NativeJson stepRows = NativeJson::array();
  for (const auto& step : input.steps) {
    NativeJson ranges = NativeJson::array();
    for (const auto& range : step.ranges)
      ranges.push_back(NativeJson{{"role_index", range.roleIndex},
                                  {"shard", shardJson(range.range)}});
    stepRows.push_back(NativeJson{{"step_index", step.stepIndex}, {"ranges", std::move(ranges)}});
  }
  NativeJson spec{
    {"schema", "ndnsf-di-training-spec-v1"},
    {"mode", input.mode == TrainingReplicaMode::SyncDp ? "sync-dp" : "fedavg"},
    {"replicas", input.replicas},
    {"roles", std::move(roleRows)},
    {"steps", std::move(stepRows)},
    {"rounds", input.rounds},
    {"accumulation", input.accumulation},
    {"optimizer", NativeJson{
      {"kind", detail::trainingOptimizerName(input.optimizer.kind)},
      {"learning_rate", input.optimizer.learningRate}, {"beta1", input.optimizer.beta1},
      {"beta2", input.optimizer.beta2}, {"epsilon", input.optimizer.epsilon},
      {"weight_decay", input.optimizer.weightDecay}}},
    {"checkpoint_every", input.checkpointEvery},
    {"restore_reference", input.restoreReference},
    {"max_result_bytes", input.maxResultBytes}};
  // Absent options retain their original canonical bytes and digest.
  if (input.hierarchical)
    spec["hierarchical"] = true;
  if (input.binaryOptimizerDigest)
    spec["binary_optimizer_digest"] = true;
  if (!input.lookaheadRoles.empty())
    spec["lookahead_roles"] = input.lookaheadRoles;
  if (input.checkpointOnce)
    spec["checkpoint_once"] = true;
  if (input.restore)
    spec["restore_object"] = nativeParseJson(input.restore->canonicalJson());
  return spec;
}

std::string
TrainingSpec::canonicalJson() const
{
  return nativeCanonicalJson(detail::trainingSpecValue(*this));
}

std::string
TrainingSpec::digest() const
{
  return nativePlanningDigest(canonicalJson());
}

TrainingSpec
TrainingSpec::fromCanonicalJson(const std::string& json)
{
  const auto root = nativeParseJson(json);
  if (!root.is_object() || root.value("schema", std::string{}) != "ndnsf-di-training-spec-v1")
    throw std::invalid_argument("training spec schema is unsupported");
  std::set<std::string> keys{"schema", "mode", "replicas", "roles", "steps", "rounds",
    "accumulation", "optimizer", "checkpoint_every", "restore_reference", "max_result_bytes"};
  TrainingSpec spec;
  spec.hierarchical = readEnabledFlag(root, keys, "hierarchical");
  spec.binaryOptimizerDigest = readEnabledFlag(root, keys, "binary_optimizer_digest");
  if (root.contains("lookahead_roles")) {
    keys.insert("lookahead_roles");
    const auto& members = root.at("lookahead_roles");
    if (!members.is_array() || members.empty() || members.size() >= 64)
      throw std::invalid_argument("lookahead roles must be a bounded nonempty array");
    for (const auto& member : members) {
      if (!member.is_number_unsigned())
        throw std::invalid_argument("lookahead role index must be an unsigned integer");
      spec.lookaheadRoles.push_back(member.get<std::uint64_t>());
    }
  }
  if (root.contains("checkpoint_once"))
    keys.insert("checkpoint_once");
  if (root.contains("restore_object"))
    keys.insert("restore_object");
  if (root.size() != keys.size())
    throw std::invalid_argument("training spec field cover is invalid");
  for (const auto& key : keys)
    if (!root.contains(key))
      throw std::invalid_argument("training spec omits a field");
  if (nativeCanonicalJson(root) != json)
    throw std::invalid_argument("training spec is not canonically encoded");
  const auto& mode = root.at("mode").get<std::string>();
  if (mode == "sync-dp") spec.mode = TrainingReplicaMode::SyncDp;
  else if (mode == "fedavg") spec.mode = TrainingReplicaMode::FedAvg;
  else throw std::invalid_argument("training spec mode is unsupported");
  spec.replicas = root.at("replicas").get<std::uint64_t>();
  for (const auto& entry : root.at("roles")) {
    if (!entry.is_object() || entry.size() != 2 || !entry.contains("role_index") ||
        !entry.contains("shard"))
      throw std::invalid_argument("training role entry is invalid");
    spec.roles.push_back({entry.at("role_index").get<std::uint64_t>(),
                          shardFromJson(entry.at("shard"))});
  }
  for (const auto& entry : root.at("steps")) {
    if (!entry.is_object() || entry.size() != 2 || !entry.contains("step_index") ||
        !entry.contains("ranges"))
      throw std::invalid_argument("training step entry is invalid");
    TrainingStepAssignment step;
    step.stepIndex = entry.at("step_index").get<std::uint64_t>();
    for (const auto& item : entry.at("ranges")) {
      if (!item.is_object() || item.size() != 2 || !item.contains("role_index") ||
          !item.contains("shard"))
        throw std::invalid_argument("training step range entry is invalid");
      step.ranges.push_back({item.at("role_index").get<std::uint64_t>(),
                             shardFromJson(item.at("shard"))});
    }
    spec.steps.push_back(std::move(step));
  }
  spec.rounds = root.at("rounds").get<std::uint64_t>();
  spec.accumulation = root.at("accumulation").get<std::uint64_t>();
  const auto& optimizer = root.at("optimizer");
  std::set<std::string> optimizerKeys{"kind", "learning_rate", "beta1", "beta2", "epsilon",
                                      "weight_decay"};
  if (!optimizer.is_object() || optimizer.size() != optimizerKeys.size())
    throw std::invalid_argument("training optimizer entry is invalid");
  for (const auto& key : optimizerKeys)
    if (!optimizer.contains(key))
      throw std::invalid_argument("training optimizer omits a field");
  spec.optimizer.kind = optimizerKind(optimizer.at("kind").get<std::string>());
  spec.optimizer.learningRate = optimizer.at("learning_rate").get<double>();
  spec.optimizer.beta1 = optimizer.at("beta1").get<double>();
  spec.optimizer.beta2 = optimizer.at("beta2").get<double>();
  spec.optimizer.epsilon = optimizer.at("epsilon").get<double>();
  spec.optimizer.weightDecay = optimizer.at("weight_decay").get<double>();
  spec.checkpointEvery = root.at("checkpoint_every").get<std::uint64_t>();
  if (root.contains("checkpoint_once")) {
    if (!root.at("checkpoint_once").is_boolean() || !root.at("checkpoint_once").get<bool>())
      throw std::invalid_argument("training single checkpoint flag must be true when present");
    spec.checkpointOnce = true;
  }
  spec.restoreReference = root.at("restore_reference").get<std::string>();
  if (root.contains("restore_object")) {
    spec.restore = TrainingRestoreReferenceV1::fromCanonicalJson(
      nativeCanonicalJson(root.at("restore_object")));
  }
  spec.maxResultBytes = root.at("max_result_bytes").get<std::uint64_t>();
  spec.validate();
  return spec;
}

void
NativeTrainingShardIdentityV1::validate() const
{
  if (id.empty() || version.empty() || !isDigest(digest))
    throw std::invalid_argument("training shard identity is incomplete");
  if (id.find('/') != std::string::npos || id.find('\\') != std::string::npos ||
      id.find('\0') != std::string::npos || id.size() > 256)
    throw std::invalid_argument("training shard identity id is not an opaque identifier");
  if (version.size() > 256)
    throw std::invalid_argument("training shard identity version exceeds bound");
}

void
NativeTrainingGeometryV1::validate() const
{
  if (parameterCount == 0 || sampleCapacity == 0 || featureWidth == 0 || labelWidth == 0)
    throw std::invalid_argument("training resource geometry is empty");
}

std::uint64_t
nativeTrainingResultBytes(const NativeTrainingGeometryV1& geometry)
{
  geometry.validate();
  const auto parameterBytes = mulChecked(geometry.parameterCount, 4, "result parameter bytes");
  return addChecked(parameterBytes, 4096, "result control bytes");
}

NativeTrainingGeometryV1
nativeTrainingGeometryFromLayout(const TrainingLayout& layout)
{
  layout.validate();
  const auto width = [] (const TrainingInputPort& input, const char* label) {
    if (input.shape.empty())
      throw std::invalid_argument(std::string("training ") + label + " shape is empty");
    std::uint64_t result = 1;
    // A rank-one input is one scalar per row; larger ranks carry trailing
    // feature/label dimensions after the leading row/batch dimension.
    for (std::size_t index = input.shape.size() > 1 ? 1 : 0; index < input.shape.size(); ++index) {
      const auto dimension = input.shape[index];
      if (dimension <= 0)
        throw std::invalid_argument(std::string("training ") + label +
                                    " width is not a positive fixed dimension");
      result = mulChecked(result, static_cast<std::uint64_t>(dimension), "sample width");
    }
    return result;
  };
  NativeTrainingGeometryV1 geometry;
  geometry.parameterCount = layout.parameterCount();
  geometry.sampleCapacity = layout.sampleCapacity;
  geometry.featureWidth = width(layout.input(TRAINING_FEATURES_INPUT), "feature");
  geometry.labelWidth = width(layout.input(TRAINING_LABELS_INPUT), "label");
  geometry.validate();
  return geometry;
}

TrainingResourceIncrement
trainingResourceIncrement(const TrainingSpec& spec, const NativeTrainingGeometryV1& geometry)
{
  return trainingResourceIncrement(spec, geometry.parameterCount, geometry.sampleCapacity,
                                   geometry.featureWidth, geometry.labelWidth);
}

void
NativeTrainingRoleBindingV1::validate() const
{
  validateHierarchy(hierarchical, replicas);
  for (const auto* value : {&programDigest, &layoutDigest, &initializerDigest, &frozenBaseDigest,
                            &trainingSourceDigest, &trainingGraphDigest, &specDigest,
                            &planDigest})
    if (!isDigest(*value))
      throw std::invalid_argument("training role binding identity digest is invalid");
  if (replicas == 0 || replicas > 64 || roleIndex >= replicas)
    throw std::invalid_argument("training role binding role position is out of range");
  if (mode != "sync-dp" && mode != "fedavg")
    throw std::invalid_argument("training role binding mode is unsupported");
  const auto kind = optimizerKind(optimizer);
  validateOptimizerScope(kind, mode == "fedavg", replicas, hierarchical,
                         checkpointEvery != 0 || restoreBytes != 0);
  if (accumulation == 0 || accumulation > 4096 || (mode == "fedavg" && accumulation != 1))
    throw std::invalid_argument("training role binding accumulation is out of range");
  if (shards.empty())
    throw std::invalid_argument("training role binding has no data shard");
  std::set<NativeTrainingShardIdentityV1> ordered;
  for (const auto& shard : shards) {
    shard.validate();
    if (!ordered.insert(shard).second)
      throw std::invalid_argument("training role binding repeats a shard identity");
  }
  geometry.validate();
  auto expected = trainingResourceIncrementFromSealedFields(
    mode == "sync-dp" ? TrainingReplicaMode::SyncDp : TrainingReplicaMode::FedAvg,
    replicas, hierarchical, kind,
    checkpointEvery, restoreBytes, geometry.parameterCount, geometry.sampleCapacity,
    geometry.featureWidth, geometry.labelWidth);
  // A role alone has the geometry and a digest of the step table. Validate
  // its floor here. validateNativeTrainingRoleBinding recomputes the exact
  // variable-length contract and decision reservation from the full plan.
  if (checkpointEvery && trainingStagingBytes > expected.trainingStagingBytes) {
    expected.trainingStagingBytes = trainingStagingBytes;
    expected.trainingHostBytes = std::max(expected.trainingHostBytes, trainingStagingBytes);
  }
  if (trainingHostBytes != expected.trainingHostBytes ||
      trainingStagingBytes != expected.trainingStagingBytes)
    throw std::invalid_argument("training role resource increment differs from its computation table");
}

std::string
NativeTrainingRoleBindingV1::canonicalJson() const
{
  validate();
  NativeJson shardRows = NativeJson::array();
  for (const auto& shard : shards)
    shardRows.push_back(NativeJson{{"id", shard.id}, {"version", shard.version},
                                   {"digest", shard.digest}});
  NativeJson role{
    {"schema", "ndnsf-di-training-role-v1"},
    {"program_digest", programDigest}, {"layout_digest", layoutDigest},
    {"initializer_digest", initializerDigest}, {"frozen_base_digest", frozenBaseDigest},
    {"training_source_digest", trainingSourceDigest},
    {"training_graph_digest", trainingGraphDigest},
    {"spec_digest", specDigest}, {"plan_digest", planDigest},
    {"role_index", roleIndex}, {"replicas", replicas}, {"mode", mode},
    {"accumulation", accumulation}, {"optimizer", optimizer},
    {"checkpoint_every", checkpointEvery}, {"shards", std::move(shardRows)},
    {"geometry", NativeJson{{"parameter_count", geometry.parameterCount},
      {"sample_capacity", geometry.sampleCapacity},
      {"feature_width", geometry.featureWidth}, {"label_width", geometry.labelWidth}}},
    {"training_host_bytes", trainingHostBytes},
    {"training_staging_bytes", trainingStagingBytes}};
  if (restoreBytes)
    role["restore_bytes"] = restoreBytes;
  if (hierarchical)
    role["hierarchical"] = true;
  return nativeCanonicalJson(role);
}

NativeTrainingRoleBindingV1
NativeTrainingRoleBindingV1::fromCanonicalJson(const std::string& json)
{
  const auto root = nativeParseJson(json);
  if (!root.is_object() || root.value("schema", std::string{}) != "ndnsf-di-training-role-v1")
    throw std::invalid_argument("training role binding schema is unsupported");
  std::set<std::string> keys{"schema", "program_digest", "layout_digest", "initializer_digest",
    "frozen_base_digest", "training_source_digest", "training_graph_digest",
    "spec_digest", "plan_digest", "role_index",
    "replicas", "mode", "accumulation", "optimizer", "checkpoint_every", "shards",
    "geometry", "training_host_bytes", "training_staging_bytes"};
  NativeTrainingRoleBindingV1 binding;
  binding.hierarchical = readEnabledFlag(root, keys, "hierarchical");
  if (root.contains("restore_bytes"))
    keys.insert("restore_bytes");
  if (root.size() != keys.size())
    throw std::invalid_argument("training role binding field cover is invalid");
  for (const auto& key : keys)
    if (!root.contains(key))
      throw std::invalid_argument("training role binding omits a field");
  if (nativeCanonicalJson(root) != json)
    throw std::invalid_argument("training role binding is not canonically encoded");
  binding.programDigest = root.at("program_digest").get<std::string>();
  binding.layoutDigest = root.at("layout_digest").get<std::string>();
  binding.initializerDigest = root.at("initializer_digest").get<std::string>();
  binding.frozenBaseDigest = root.at("frozen_base_digest").get<std::string>();
  binding.trainingSourceDigest = root.at("training_source_digest").get<std::string>();
  binding.trainingGraphDigest = root.at("training_graph_digest").get<std::string>();
  binding.specDigest = root.at("spec_digest").get<std::string>();
  binding.planDigest = root.at("plan_digest").get<std::string>();
  binding.roleIndex = root.at("role_index").get<std::uint64_t>();
  binding.replicas = root.at("replicas").get<std::uint64_t>();
  binding.mode = root.at("mode").get<std::string>();
  binding.accumulation = root.at("accumulation").get<std::uint64_t>();
  binding.optimizer = root.at("optimizer").get<std::string>();
  binding.checkpointEvery = root.at("checkpoint_every").get<std::uint64_t>();
  if (root.contains("restore_bytes")) {
    if (!root.at("restore_bytes").is_number_unsigned() || root.at("restore_bytes") == 0)
      throw std::invalid_argument("training restore extent must be positive");
    binding.restoreBytes = root.at("restore_bytes").get<std::uint64_t>();
  }
  const auto& shards = root.at("shards");
  if (!shards.is_array())
    throw std::invalid_argument("training role binding shards are not an array");
  for (const auto& entry : shards) {
    if (!entry.is_object() || entry.size() != 3 || !entry.contains("id") ||
        !entry.contains("version") || !entry.contains("digest"))
      throw std::invalid_argument("training role binding shard entry is invalid");
    binding.shards.push_back({entry.at("id").get<std::string>(),
                             entry.at("version").get<std::string>(),
                             entry.at("digest").get<std::string>()});
  }
  const auto& geometry = root.at("geometry");
  if (!geometry.is_object() || geometry.size() != 4)
    throw std::invalid_argument("training role binding geometry is invalid");
  binding.geometry.parameterCount = geometry.at("parameter_count").get<std::uint64_t>();
  binding.geometry.sampleCapacity = geometry.at("sample_capacity").get<std::uint64_t>();
  binding.geometry.featureWidth = geometry.at("feature_width").get<std::uint64_t>();
  binding.geometry.labelWidth = geometry.at("label_width").get<std::uint64_t>();
  binding.trainingHostBytes = root.at("training_host_bytes").get<std::uint64_t>();
  binding.trainingStagingBytes = root.at("training_staging_bytes").get<std::uint64_t>();
  binding.validate();
  return binding;
}

namespace {

NativeJson
shardIdentityJson(const NativeTrainingShardIdentityV1& shard)
{
  return NativeJson{{"id", shard.id}, {"version", shard.version}, {"digest", shard.digest}};
}

void
validateShardIdentityList(const std::vector<NativeTrainingShardIdentityV1>& shards,
                          bool allowEmpty)
{
  if (shards.empty() && !allowEmpty)
    throw std::invalid_argument("training grant has no authorized data shard");
  std::set<NativeTrainingShardIdentityV1> ordered;
  for (const auto& shard : shards) {
    shard.validate();
    if (!ordered.insert(shard).second)
      throw std::invalid_argument("training grant repeats a shard identity");
  }
}

std::vector<NativeTrainingShardIdentityV1>
parseShardIdentityList(const NativeJson& values, bool allowEmpty)
{
  if (!values.is_array())
    throw std::invalid_argument("training shard identity list is not an array");
  std::vector<NativeTrainingShardIdentityV1> shards;
  for (const auto& entry : values) {
    if (!entry.is_object() || entry.size() != 3 || !entry.contains("id") ||
        !entry.contains("version") || !entry.contains("digest"))
      throw std::invalid_argument("training shard identity entry is invalid");
    shards.push_back({entry.at("id").get<std::string>(),
                      entry.at("version").get<std::string>(),
                      entry.at("digest").get<std::string>()});
  }
  validateShardIdentityList(shards, allowEmpty);
  return shards;
}

NativeJson
shardIdentityRows(const std::vector<NativeTrainingShardIdentityV1>& shards)
{
  NativeJson rows = NativeJson::array();
  for (const auto& shard : shards)
    rows.push_back(shardIdentityJson(shard));
  return rows;
}

} // namespace

void
NativeTrainingOfferGrantV1::validate() const
{
  validateRequesterIdentity(requesterIdentity, "training offer grant");
  for (const auto* value : {&programDigest, &trainingSourceDigest, &trainingGraphDigest})
    if (!isDigest(*value))
      throw std::invalid_argument("training offer grant identity digest is invalid");
  validateShardIdentityList(shards, false);
  validateReceiverList(updateReceivers, "training offer grant");
}

std::string
NativeTrainingOfferGrantV1::canonicalJson() const
{
  validate();
  return nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-training-grant-v1"},
    {"requester_identity", requesterIdentity},
    {"program_digest", programDigest},
    {"training_source_digest", trainingSourceDigest},
    {"training_graph_digest", trainingGraphDigest},
    {"shards", shardIdentityRows(shards)},
    {"update_receivers", updateReceivers}});
}

NativeTrainingOfferGrantV1
NativeTrainingOfferGrantV1::fromCanonicalJson(const std::string& json)
{
  const auto root = nativeParseJson(json);
  if (!root.is_object() || root.value("schema", std::string{}) != "ndnsf-di-training-grant-v1" ||
      root.size() != 7 || !root.contains("requester_identity") ||
      !root.contains("program_digest") ||
      !root.contains("training_source_digest") || !root.contains("training_graph_digest") ||
      !root.contains("shards") || !root.contains("update_receivers") ||
      nativeCanonicalJson(root) != json)
    throw std::invalid_argument("training offer grant schema is unsupported");
  NativeTrainingOfferGrantV1 grant;
  grant.requesterIdentity = root.at("requester_identity").get<std::string>();
  grant.programDigest = root.at("program_digest").get<std::string>();
  grant.trainingSourceDigest = root.at("training_source_digest").get<std::string>();
  grant.trainingGraphDigest = root.at("training_graph_digest").get<std::string>();
  grant.shards = parseShardIdentityList(root.at("shards"), false);
  grant.updateReceivers = parseReceiverList(root.at("update_receivers"));
  grant.validate();
  return grant;
}

void
NativeTrainingOfferBlockV1::validate() const
{
  if (schema != NATIVE_TRAINING_OFFER_SCHEMA_V1)
    throw std::invalid_argument("training offer block schema is unsupported");
  validateRequesterIdentity(requesterIdentity, "training offer block");
  for (const auto* value : {&programDigest, &trainingSourceDigest, &trainingGraphDigest})
    if (!isDigest(*value))
      throw std::invalid_argument("training offer block identity digest is invalid");
  validateShardIdentityList(shards, false);
  validateReceiverList(updateReceivers, "training offer block");
}

std::string
NativeTrainingOfferBlockV1::canonicalJson() const
{
  validate();
  return nativeCanonicalJson(NativeJson{
    {"schema", schema}, {"requester_identity", requesterIdentity},
    {"program_digest", programDigest},
    {"training_source_digest", trainingSourceDigest},
    {"training_graph_digest", trainingGraphDigest},
    {"shards", shardIdentityRows(shards)},
    {"update_receivers", updateReceivers}});
}

NativeTrainingOfferBlockV1
NativeTrainingOfferBlockV1::fromCanonicalJson(const std::string& json)
{
  const auto root = nativeParseJson(json);
  if (!root.is_object() || root.size() != 7 || !root.contains("schema") ||
      !root.contains("requester_identity") ||
      !root.contains("program_digest") || !root.contains("training_source_digest") ||
      !root.contains("training_graph_digest") || !root.contains("shards") ||
      !root.contains("update_receivers") ||
      nativeCanonicalJson(root) != json)
    throw std::invalid_argument("training offer block field cover is invalid");
  NativeTrainingOfferBlockV1 block;
  block.schema = root.at("schema").get<std::string>();
  block.requesterIdentity = root.at("requester_identity").get<std::string>();
  block.programDigest = root.at("program_digest").get<std::string>();
  block.trainingSourceDigest = root.at("training_source_digest").get<std::string>();
  block.trainingGraphDigest = root.at("training_graph_digest").get<std::string>();
  block.shards = parseShardIdentityList(root.at("shards"), false);
  block.updateReceivers = parseReceiverList(root.at("update_receivers"));
  block.validate();
  return block;
}

void
NativeTrainingRequestBinding::validate() const
{
  validateRequesterIdentity(requesterIdentity, "training request binding");
  for (const auto* value : {&programDigest, &layoutDigest, &initializerDigest, &frozenBaseDigest,
                            &trainingSourceDigest, &trainingGraphDigest})
    if (!isDigest(*value))
      throw std::invalid_argument("training request binding identity digest is invalid");
  geometry.validate();
  spec.validate();
  if (spec.maxResultBytes < nativeTrainingResultBytes(geometry))
    throw std::invalid_argument("training request result bound is below the encoded result lower bound");
  if (parameterByteSizes.empty())
    throw std::invalid_argument("training request binding parameter table is empty");
  std::uint64_t total = 0;
  for (const auto size : parameterByteSizes) {
    if (size == 0 || size > std::numeric_limits<std::uint64_t>::max() - total)
      throw std::invalid_argument("training request binding parameter byte size is invalid");
    total += size;
  }
  if (total != geometry.parameterCount * 4)
    throw std::invalid_argument("training request binding parameter bytes differ from its geometry");
}

std::string
NativeTrainingRequestBinding::canonicalJson() const
{
  validate();
  return nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-training-request-v1"},
    {"requester_identity", requesterIdentity},
    {"program_digest", programDigest}, {"layout_digest", layoutDigest},
    {"initializer_digest", initializerDigest}, {"frozen_base_digest", frozenBaseDigest},
    {"training_source_digest", trainingSourceDigest},
    {"training_graph_digest", trainingGraphDigest},
    {"geometry", NativeJson{{"parameter_count", geometry.parameterCount},
      {"sample_capacity", geometry.sampleCapacity},
      {"feature_width", geometry.featureWidth}, {"label_width", geometry.labelWidth}}},
    {"parameter_byte_sizes", parameterByteSizes},
    {"spec", detail::trainingSpecValue(spec)}});
}

NativeTrainingRequestBinding
NativeTrainingRequestBinding::fromCanonicalJson(const std::string& json)
{
  const auto root = nativeParseJson(json);
  if (!root.is_object() || root.value("schema", std::string{}) != "ndnsf-di-training-request-v1" ||
      root.size() != 11 || !root.contains("requester_identity") ||
      !root.contains("program_digest") || !root.contains("layout_digest") ||
      !root.contains("initializer_digest") || !root.contains("frozen_base_digest") ||
      !root.contains("training_source_digest") || !root.contains("training_graph_digest") ||
      !root.contains("geometry") || !root.contains("parameter_byte_sizes") ||
      !root.contains("spec") ||
      nativeCanonicalJson(root) != json)
    throw std::invalid_argument("training request binding field cover is invalid");
  NativeTrainingRequestBinding binding;
  binding.requesterIdentity = root.at("requester_identity").get<std::string>();
  binding.programDigest = root.at("program_digest").get<std::string>();
  binding.layoutDigest = root.at("layout_digest").get<std::string>();
  binding.initializerDigest = root.at("initializer_digest").get<std::string>();
  binding.frozenBaseDigest = root.at("frozen_base_digest").get<std::string>();
  binding.trainingSourceDigest = root.at("training_source_digest").get<std::string>();
  binding.trainingGraphDigest = root.at("training_graph_digest").get<std::string>();
  const auto& geometry = root.at("geometry");
  if (!geometry.is_object() || geometry.size() != 4)
    throw std::invalid_argument("training request binding geometry is invalid");
  binding.geometry.parameterCount = geometry.at("parameter_count").get<std::uint64_t>();
  binding.geometry.sampleCapacity = geometry.at("sample_capacity").get<std::uint64_t>();
  binding.geometry.featureWidth = geometry.at("feature_width").get<std::uint64_t>();
  binding.geometry.labelWidth = geometry.at("label_width").get<std::uint64_t>();
  const auto& sizes = root.at("parameter_byte_sizes");
  if (!sizes.is_array())
    throw std::invalid_argument("training request binding parameter table is not an array");
  for (const auto& entry : sizes) {
    if (!entry.is_number_unsigned())
      throw std::invalid_argument("training request binding parameter byte size is invalid");
    binding.parameterByteSizes.push_back(entry.get<std::uint64_t>());
  }
  binding.spec = TrainingSpec::fromCanonicalJson(nativeCanonicalJson(root.at("spec")));
  binding.validate();
  return binding;
}

TrainingResourceIncrement
trainingResourceIncrement(const TrainingSpec& spec, std::size_t parameterCount,
                          std::size_t sampleCapacity, std::size_t featureWidth,
                          std::size_t labelWidth)
{
  spec.validate();
  auto charge = trainingResourceIncrementFromSealedFields(
    spec.mode, spec.replicas, spec.hierarchical, spec.optimizer.kind, spec.checkpointEvery,
    spec.restore ? spec.restore->protectedWireBytes : 0, parameterCount, sampleCapacity,
    featureWidth, labelWidth);
  if (spec.checkpointEvery) {
    // The serialized contract repeats the ranges and escapes their JSON.
    // Each committed decision includes fixed digests and the trainer role list.
    const auto ranges = mulChecked(3, spec.canonicalJson().size(), "snapshot ranges");
    const auto perDecision = addChecked(1024, 16 * spec.replicas, "snapshot decision");
    const auto history = mulChecked(spec.totalSteps(), perDecision, "decision history");
    const auto metadata = addChecked(ranges, history, "snapshot metadata");
    charge.trainingStagingBytes = addChecked(charge.trainingStagingBytes,
      mulChecked(3, metadata, "snapshot files"), "staging bytes");
    charge.trainingHostBytes = std::max(charge.trainingHostBytes, charge.trainingStagingBytes);
  }
  return charge;
}


std::map<std::uint64_t, std::vector<NativeTrainingShardIdentityV1>>
nativeTrainingRoleShardIdentities(const TrainingSpec& spec)
{
  spec.validate();
  std::map<std::uint64_t, std::vector<NativeTrainingShardIdentityV1>> result;
  const auto bind = [&](std::uint64_t roleIndex, const TrainingShardRange& shard) {
    NativeTrainingShardIdentityV1 identity{shard.id, shard.version, shard.digest};
    identity.validate();
    auto& list = result[roleIndex];
    const auto found = std::find_if(list.begin(), list.end(), [&](const auto& value) {
      return value.id == identity.id;
    });
    if (found == list.end()) list.push_back(std::move(identity));
    else if (!(*found == identity))
      throw std::invalid_argument("training shard id carries inconsistent version or digest");
  };
  for (const auto& role : spec.roles) bind(role.roleIndex, role.shard);
  for (const auto& step : spec.steps)
    for (const auto& range : step.ranges) bind(range.roleIndex, range.range);
  for (auto& item : result) {
    std::sort(item.second.begin(), item.second.end());
    if (item.second.empty())
      throw std::invalid_argument("training role has no authorized data shard");
  }
  return result;
}

void
NativeTrainingRoleShardsV1::validate() const
{
  if (shards.empty())
    throw std::invalid_argument("training role shard view is empty");
  std::set<NativeTrainingShardIdentityV1> ordered;
  for (const auto& shard : shards) {
    shard.validate();
    if (!ordered.insert(shard).second)
      throw std::invalid_argument("training role shard view repeats a shard identity");
  }
}

void
NativeTrainingDiscoveryV1::validate() const
{
  validateHierarchy(hierarchical, replicas);
  if (schema != NATIVE_TRAINING_DISCOVERY_SCHEMA_V1)
    throw std::invalid_argument("training discovery schema is unsupported");
  validateRequesterIdentity(requesterIdentity, "training discovery");
  for (const auto* value : {&specDigest, &programDigest, &trainingSourceDigest,
                            &trainingGraphDigest})
    if (!isDigest(*value))
      throw std::invalid_argument("training discovery identity digest is invalid");
  if (mode != "sync-dp" && mode != "fedavg")
    throw std::invalid_argument("training discovery mode is unsupported");
  if (replicas == 0 || replicas > 64 || roles.size() != replicas)
    throw std::invalid_argument("training discovery role cover is incomplete");
  geometry.validate();
  std::set<std::uint64_t> seen;
  for (const auto& role : roles) {
    if (role.roleIndex >= replicas || !seen.insert(role.roleIndex).second)
      throw std::invalid_argument("training discovery role is duplicated or out of range");
    role.validate();
    if (!std::is_sorted(role.shards.begin(), role.shards.end()))
      throw std::invalid_argument("training discovery role shards are not sorted");
  }
  if (seen.size() != replicas)
    throw std::invalid_argument("training discovery role cover is incomplete");
  if (trainingHostBytes == 0 || trainingStagingBytes == 0 ||
      trainingStagingBytes > trainingHostBytes)
    throw std::invalid_argument("training discovery resource increment is incomplete");
}

std::string
NativeTrainingDiscoveryV1::canonicalJson() const
{
  validate();
  auto roleRows = NativeJson::array();
  for (const auto& role : roles)
    roleRows.push_back(NativeJson{{"role_index", role.roleIndex},
                                  {"shards", shardIdentityRows(role.shards)}});
  NativeJson discovery{
    {"schema", schema}, {"requester_identity", requesterIdentity},
    {"spec_digest", specDigest}, {"mode", mode},
    {"program_digest", programDigest},
    {"training_source_digest", trainingSourceDigest},
    {"training_graph_digest", trainingGraphDigest},
    {"replicas", replicas}, {"geometry", geometryJson(geometry)},
    {"roles", std::move(roleRows)},
    {"training_host_bytes", trainingHostBytes},
    {"training_staging_bytes", trainingStagingBytes}};
  if (hierarchical)
    discovery["hierarchical"] = true;
  return nativeCanonicalJson(discovery);
}

NativeTrainingDiscoveryV1
NativeTrainingDiscoveryV1::fromCanonicalJson(const std::string& json)
{
  const auto root = nativeParseJson(json);
  std::set<std::string> keys{"schema", "requester_identity", "spec_digest", "mode",
    "program_digest", "training_source_digest", "training_graph_digest", "replicas",
    "geometry", "roles", "training_host_bytes", "training_staging_bytes"};
  NativeTrainingDiscoveryV1 discovery;
  discovery.hierarchical = readEnabledFlag(root, keys, "hierarchical");
  if (!root.is_object() || root.size() != keys.size())
    throw std::invalid_argument("training discovery field cover is invalid");
  for (const auto& key : keys)
    if (!root.contains(key))
      throw std::invalid_argument("training discovery omits a field");
  if (nativeCanonicalJson(root) != json)
    throw std::invalid_argument("training discovery is not canonically encoded");
  discovery.schema = root.at("schema").get<std::string>();
  discovery.requesterIdentity = root.at("requester_identity").get<std::string>();
  discovery.specDigest = root.at("spec_digest").get<std::string>();
  discovery.mode = root.at("mode").get<std::string>();
  discovery.programDigest = root.at("program_digest").get<std::string>();
  discovery.trainingSourceDigest = root.at("training_source_digest").get<std::string>();
  discovery.trainingGraphDigest = root.at("training_graph_digest").get<std::string>();
  discovery.replicas = root.at("replicas").get<std::uint64_t>();
  discovery.geometry = parseGeometry(root.at("geometry"));
  discovery.trainingHostBytes = root.at("training_host_bytes").get<std::uint64_t>();
  discovery.trainingStagingBytes = root.at("training_staging_bytes").get<std::uint64_t>();
  const auto& roles = root.at("roles");
  if (!roles.is_array())
    throw std::invalid_argument("training discovery roles are not an array");
  for (const auto& entry : roles) {
    if (!entry.is_object() || entry.size() != 2 || !entry.contains("role_index") ||
        !entry.contains("shards"))
      throw std::invalid_argument("training discovery role entry is invalid");
    NativeTrainingRoleShardsV1 role;
    role.roleIndex = entry.at("role_index").get<std::uint64_t>();
    role.shards = parseShardIdentityList(entry.at("shards"), false);
    discovery.roles.push_back(std::move(role));
  }
  discovery.validate();
  return discovery;
}

NativeTrainingDiscoveryV1
nativeTrainingDiscoveryFor(const NativeTrainingRequestBinding& binding)
{
  binding.validate();
  const auto identities = nativeTrainingRoleShardIdentities(binding.spec);
  const auto increment = trainingResourceIncrement(binding.spec, binding.geometry);
  NativeTrainingDiscoveryV1 discovery;
  discovery.requesterIdentity = binding.requesterIdentity;
  discovery.specDigest = binding.spec.digest();
  discovery.hierarchical = binding.spec.hierarchical;
  discovery.mode = binding.spec.mode == TrainingReplicaMode::SyncDp ? "sync-dp" : "fedavg";
  discovery.programDigest = binding.programDigest;
  discovery.trainingSourceDigest = binding.trainingSourceDigest;
  discovery.trainingGraphDigest = binding.trainingGraphDigest;
  discovery.replicas = binding.spec.replicas;
  discovery.geometry = binding.geometry;
  for (std::uint64_t roleIndex = 0; roleIndex < binding.spec.replicas; ++roleIndex) {
    const auto found = identities.find(roleIndex);
    if (found == identities.end())
      throw std::invalid_argument("training role has no authorized data shard");
    discovery.roles.push_back({roleIndex, found->second});
  }
  discovery.trainingHostBytes = increment.trainingHostBytes;
  discovery.trainingStagingBytes = increment.trainingStagingBytes;
  discovery.validate();
  return discovery;
}

namespace {

bool
matchesTrainingShard(const NativeTrainingOfferGrantV1& grant,
                     const std::string& id, const std::string& version,
                     const std::string& digest)
{
  return std::any_of(grant.shards.begin(), grant.shards.end(), [&](const auto& shard) {
    return shard.id == id && shard.version == version && shard.digest == digest;
  });
}

NativeTrainingOfferBlockV1
makeTrainingOfferBlock(const NativeTrainingOfferGrantV1& grant,
                       const std::string& requesterIdentity,
                       const std::string& programDigest,
                       const std::string& trainingSourceDigest,
                       const std::string& trainingGraphDigest,
                       const std::vector<NativeTrainingShardIdentityV1>& requested)
{
  NativeTrainingOfferBlockV1 block;
  block.requesterIdentity = requesterIdentity;
  block.programDigest = programDigest;
  block.trainingSourceDigest = trainingSourceDigest;
  block.trainingGraphDigest = trainingGraphDigest;
  for (const auto& shard : requested)
    if (matchesTrainingShard(grant, shard.id, shard.version, shard.digest))
      block.shards.push_back(shard);
  std::sort(block.shards.begin(), block.shards.end());
  block.updateReceivers = grant.updateReceivers;
  block.validate();
  return block;
}

} // namespace

std::optional<NativeTrainingOfferBlockV1>
nativeTrainingOfferBlockFor(const std::vector<NativeTrainingOfferGrantV1>& permissions,
                            const std::string& requesterIdentity,
                            const NativeTrainingRequestBinding& binding,
                            std::string* diagnostic)
{
  binding.validate();
  validateRequesterIdentity(requesterIdentity, "training offer matching");
  const auto discovery = nativeTrainingDiscoveryFor(binding);
  const auto identitySet = nativeTrainingRoleShardIdentities(binding.spec);
  std::map<std::string, NativeTrainingShardIdentityV1> requested;
  for (const auto& item : identitySet)
    for (const auto& shard : item.second)
      requested.emplace(shard.id, shard);
  std::string mismatch;
  const auto note = [&mismatch] (const char* reason) {
    if (mismatch.empty()) mismatch = reason;
  };
  for (const auto& grant : permissions) {
    grant.validate();
    if (grant.requesterIdentity != requesterIdentity) { note("requesterIdentity"); continue; }
    if (grant.programDigest != discovery.programDigest) { note("programDigest"); continue; }
    if (grant.trainingSourceDigest != discovery.trainingSourceDigest) {
      note("trainingSourceDigest");
      continue;
    }
    if (grant.trainingGraphDigest != discovery.trainingGraphDigest) {
      note("trainingGraphDigest");
      continue;
    }
    std::vector<NativeTrainingShardIdentityV1> values;
    for (const auto& grantShard : grant.shards) {
      const auto found = requested.find(grantShard.id);
      if (found != requested.end() && found->second == grantShard)
        values.push_back(grantShard);
    }
    // A grant that authorizes none of the requested shards discloses nothing
    // for this request. Skip it instead of building an empty block, which is
    // not a valid signed permission view.
    if (values.empty()) {
      note("shardIdentity");
      continue;
    }
    return makeTrainingOfferBlock(grant, requesterIdentity,
      discovery.programDigest, discovery.trainingSourceDigest,
      discovery.trainingGraphDigest, values);
  }
  if (diagnostic != nullptr)
    *diagnostic = mismatch.empty() ? "no training grant configured" : mismatch;
  return std::nullopt;
}

std::optional<NativeTrainingOfferBlockV1>
nativeTrainingOfferBlockFor(const std::vector<NativeTrainingOfferGrantV1>& permissions,
                            const std::string& requesterIdentity,
                            const NativeTrainingDiscoveryV1& discovery,
                            std::string* diagnostic)
{
  discovery.validate();
  validateRequesterIdentity(requesterIdentity, "training offer matching");
  if (requesterIdentity != discovery.requesterIdentity) {
    if (diagnostic != nullptr) *diagnostic = "requesterIdentity differs from the discovery";
    return std::nullopt;
  }
  std::set<NativeTrainingShardIdentityV1> requested;
  for (const auto& role : discovery.roles)
    for (const auto& shard : role.shards) requested.insert(shard);
  std::string mismatch;
  const auto note = [&mismatch] (const char* reason) {
    if (mismatch.empty()) mismatch = reason;
  };
  for (const auto& grant : permissions) {
    grant.validate();
    if (grant.requesterIdentity != requesterIdentity) { note("requesterIdentity"); continue; }
    if (grant.programDigest != discovery.programDigest) { note("programDigest"); continue; }
    if (grant.trainingSourceDigest != discovery.trainingSourceDigest) {
      note("trainingSourceDigest");
      continue;
    }
    if (grant.trainingGraphDigest != discovery.trainingGraphDigest) {
      note("trainingGraphDigest");
      continue;
    }
    std::vector<NativeTrainingShardIdentityV1> values;
    for (const auto& grantShard : grant.shards)
      if (requested.count(grantShard) != 0) values.push_back(grantShard);
    if (values.empty()) {
      note("shardIdentity");
      continue;
    }
    return makeTrainingOfferBlock(grant, requesterIdentity,
      discovery.programDigest, discovery.trainingSourceDigest,
      discovery.trainingGraphDigest, values);
  }
  if (diagnostic != nullptr)
    *diagnostic = mismatch.empty() ? "no training grant configured" : mismatch;
  return std::nullopt;
}

std::vector<std::uint64_t>
nativeTrainingReaderRoleIndexes(const NativeTrainingDiscoveryV1& discovery,
                                std::uint64_t writerRoleIndex)
{
  discovery.validate();
  const auto mode = discovery.mode == "sync-dp" ? TrainingReplicaMode::SyncDp :
                                                 TrainingReplicaMode::FedAvg;
  return nativeTrainingReaderRoleIndexes(mode, discovery.replicas, discovery.hierarchical,
                                         writerRoleIndex);
}

TrainingResourceIncrement
trainingResourceIncrementForRole(const NativeTrainingRoleBindingV1& binding)
{
  binding.validate();
  return {binding.trainingHostBytes, binding.trainingStagingBytes};
}

} // namespace ndnsf::di
