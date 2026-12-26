#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-checkpoint.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-decision-log.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace ndnsf::di {
namespace {

constexpr std::size_t SHARD_MAX_DEPTH = 32;
constexpr std::size_t SHARD_COMPONENT_MAX_LENGTH = 128;

bool
isSafeComponent(const std::string& value)
{
  return !value.empty() && value.size() <= SHARD_COMPONENT_MAX_LENGTH &&
    std::all_of(value.begin(), value.end(), [] (unsigned char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
             (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
    });
}

/** Reject any resolved path that leaves the configured root. */
bool
staysInsideRoot(const std::filesystem::path& root, const std::filesystem::path& candidate)
{
  std::error_code error;
  const auto canonicalRoot = std::filesystem::weakly_canonical(root, error);
  if (error) return false;
  const auto canonicalCandidate = std::filesystem::weakly_canonical(candidate, error);
  if (error) return false;
  const auto relative = canonicalCandidate.lexically_relative(canonicalRoot);
  if (relative.empty()) return false;
  return std::none_of(relative.begin(), relative.end(), [] (const auto& part) {
    return part == "..";
  });
}

std::vector<float>
readRow(const NativeJson& row, const char* what)
{
  if (!row.is_array())
    throw std::invalid_argument(std::string("training shard ") + what + " is not an array");
  std::vector<float> values;
  values.reserve(row.size());
  for (const auto& entry : row) {
    if (!entry.is_number())
      throw std::invalid_argument(std::string("training shard ") + what + " is not numeric");
    const auto value = entry.get<double>();
    if (!std::isfinite(value))
      throw std::invalid_argument(std::string("training shard ") + what + " is not finite");
    values.push_back(static_cast<float>(value));
  }
  return values;
}

/** Reject a path that is not absolute or that could escape its own spelling. */
bool
isContainedAbsolutePath(const std::filesystem::path& value)
{
  if (value.empty() || !value.is_absolute())
    return false;
  return std::none_of(value.begin(), value.end(), [] (const auto& part) {
    return part == "..";
  });
}

/** Reject a name that is not a canonical slash-separated NDN name. */
bool
isCanonicalName(const std::string& value)
{
  if (value.empty() || value.front() != '/' || value.back() == '/')
    return false;
  return std::all_of(value.begin(), value.end(), [] (unsigned char c) {
    return c > 0x20 && c != 0x7f;
  }) && value.find("//") == std::string::npos;
}

/** Component-wise prefix test of two canonical NDN names. */
bool
isNamePrefix(const std::string& prefix, const std::string& name)
{
  if (prefix.empty() || name.size() < prefix.size() ||
      name.compare(0, prefix.size(), prefix) != 0) {
    return false;
  }
  return name.size() == prefix.size() || name[prefix.size()] == '/';
}

} // namespace

NativeTrainingShardAdmission::NativeTrainingShardAdmission(std::string shardId)
  : m_shardId(std::move(shardId))
  , m_ready(m_promise.get_future().share())
{
}

void
NativeTrainingShardAdmission::settle()
{
  if (m_settled.exchange(true)) return;
  m_promise.set_value();
}

NativeTrainingDirectoryShardSource::NativeTrainingDirectoryShardSource(
  std::filesystem::path root, std::vector<NativeTrainingShardIdentityV1> authorized,
  NativeTrainingGeometryV1 geometry, Limits limits)
  : m_root(std::move(root))
  , m_authorized(std::move(authorized))
  , m_geometry(std::move(geometry))
  , m_limits(limits)
{
  std::error_code error;
  if (m_root.empty() || !std::filesystem::is_directory(m_root, error) || error)
    throw std::invalid_argument("training shard root is not an existing directory");
  m_geometry.validate();
  if (m_limits.maxSamples == 0 || m_limits.maxShardBytes == 0)
    throw std::invalid_argument("training shard limits must be positive");
  if (m_authorized.empty())
    throw std::invalid_argument("training shard source requires an authorized identity");
  for (const auto& shard : m_authorized) {
    shard.validate();
    if (!isSafeComponent(shard.id) || !isSafeComponent(shard.version))
      throw std::invalid_argument("training shard identity is not a safe path component");
  }
}

NativeTrainingDirectoryShardSource::~NativeTrainingDirectoryShardSource()
{
  std::map<std::string, std::shared_ptr<NativeTrainingShardAdmission>> admissions;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    admissions.swap(m_admissions);
  }
  for (auto& entry : admissions) entry.second->settle();
}

std::shared_ptr<NativeTrainingShardAdmission>
NativeTrainingDirectoryShardSource::openAdmission(const std::string& shardId)
{
  const auto found = std::find_if(m_authorized.begin(), m_authorized.end(),
    [&shardId] (const NativeTrainingShardIdentityV1& shard) { return shard.id == shardId; });
  if (found == m_authorized.end())
    throw std::invalid_argument("training shard admission names an unauthorized shard");
  auto admission = std::make_shared<NativeTrainingShardAdmission>(shardId);
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!m_admissions.emplace(shardId, admission).second)
    throw std::invalid_argument("training shard admission is already open");
  return admission;
}

void
NativeTrainingDirectoryShardSource::settleAdmission(const std::string& shardId)
{
  std::shared_ptr<NativeTrainingShardAdmission> admission;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_admissions.find(shardId);
    if (found == m_admissions.end()) return;
    admission = found->second;
    m_admissions.erase(found);
  }
  admission->settle();
}

NativeTrainingShardLoad
NativeTrainingDirectoryShardSource::load(const NativeTrainingShardIdentityV1& shard) const
{
  return loadObserved(shard, nullptr);
}

NativeTrainingShardLoad
NativeTrainingDirectoryShardSource::loadObserved(
  const NativeTrainingShardIdentityV1& shard,
  const std::shared_ptr<NativeWorkStatistics>& statistics) const
{
  shard.validate();
  if (std::find(m_authorized.begin(), m_authorized.end(), shard) == m_authorized.end())
    throw std::invalid_argument("training shard is not authorized for this Provider");
  if (!isSafeComponent(shard.id) || !isSafeComponent(shard.version))
    throw std::invalid_argument("training shard identity is not a safe path component");
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_admissions.find(shard.id);
    if (found != m_admissions.end() && !found->second->settled()) {
      // The shard is still being admitted: park the session instead of reading.
      return NativeTrainingShardLoad{std::nullopt, found->second->ready()};
    }
  }

  NativeWorkScope readWork(statistics, "training-shard-read", NativeWorkKind::LOCAL);
  const auto path = m_root / shard.id / (shard.version + ".shard");
  if (!staysInsideRoot(m_root, path))
    throw std::invalid_argument("training shard path escapes the configured root");
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (error || size == 0 || size > m_limits.maxShardBytes)
    throw std::invalid_argument("training shard is missing or exceeds its byte bound");
  std::ifstream stream(path, std::ios::binary);
  if (!stream)
    throw std::invalid_argument("training shard cannot be opened for reading");
  std::string wire(static_cast<std::size_t>(size), '\0');
  stream.read(wire.data(), static_cast<std::streamsize>(size));
  if (stream.gcount() != static_cast<std::streamsize>(size))
    throw std::invalid_argument("training shard read is incomplete");

  // Re-read and hash the current file even on a hit. Only canonical bytes
  // matching the previously validated identity can skip JSON decoding.
  if (nativePlanningDigest(wire) == shard.digest) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_last && m_last->first == shard)
      return NativeTrainingShardLoad{m_last->second, {}};
  }

  readWork.finish();
  NativeWorkScope parseWork(statistics, "training-shard-parse", NativeWorkKind::LOCAL);
  const auto document = nativeParseJson(wire, SHARD_MAX_DEPTH);
  if (!document.is_object() || document.size() != 6 ||
      !document.contains("schema") || !document.contains("id") ||
      !document.contains("version") || !document.contains("feature_width") ||
      !document.contains("label_width") || !document.contains("samples") ||
      document.at("schema") != TRAINING_PROVIDER_SHARD_SCHEMA_V1 ||
      document.at("id") != shard.id || document.at("version") != shard.version ||
      !document.at("feature_width").is_number_unsigned() ||
      !document.at("label_width").is_number_unsigned() ||
      !document.at("samples").is_array())
    throw std::invalid_argument("training shard document is invalid");
  if (document.at("feature_width").get<std::uint64_t>() != m_geometry.featureWidth ||
      document.at("label_width").get<std::uint64_t>() != m_geometry.labelWidth)
    throw std::invalid_argument("training shard widths differ from the sealed geometry");
  const auto& rows = document.at("samples");
  if (rows.empty() || rows.size() > m_limits.maxSamples)
    throw std::invalid_argument("training shard sample count exceeds its bound");
  parseWork.finish();

  // The full-shard digest is verified before a single sample becomes readable.
  NativeWorkScope digestWork(statistics, "training-shard-canonical", NativeWorkKind::LOCAL);
  if (nativePlanningDigest(nativeCanonicalJson(document)) != shard.digest)
    throw std::invalid_argument("training shard digest differs from the admitted identity");
  digestWork.finish();

  NativeWorkScope rowWork(statistics, "training-shard-rows", NativeWorkKind::LOCAL);
  std::vector<TrainingSample> samples;
  samples.reserve(rows.size());
  for (const auto& row : rows) {
    if (!row.is_object() || row.size() != 2 || !row.contains("features") ||
        !row.contains("labels"))
      throw std::invalid_argument("training shard sample row is invalid");
    TrainingSample sample;
    sample.features = readRow(row.at("features"), "feature row");
    sample.labels = readRow(row.at("labels"), "label row");
    samples.push_back(std::move(sample));
  }
  TrainingShardReader reader(std::move(samples),
                             static_cast<std::size_t>(m_geometry.featureWidth),
                             static_cast<std::size_t>(m_geometry.labelWidth),
                             static_cast<std::size_t>(m_geometry.sampleCapacity),
                             shard.version, shard.digest);
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_last.emplace(shard, reader);
  }
  return NativeTrainingShardLoad{std::move(reader), {}};
}

void
NativeTrainingProviderConfig::validate() const
{
  const bool saves = !checkpointDirectory.empty() || checkpointQuotaBytes != 0 ||
    checkpointValidityMs != 0 || !saverIdentity.empty() || !producerPrefix.empty();
  if (saves) {
    if (!isContainedAbsolutePath(checkpointDirectory) || checkpointQuotaBytes == 0 ||
        checkpointValidityMs == 0) {
      throw std::invalid_argument(
        "training snapshot configuration requires a contained directory, a quota and a validity");
    }
    // A snapshot may only be published under its own saver's complete prefix,
    // so a configured publication without a Producer identity is refused.
    if (!isCanonicalName(saverIdentity) || !isCanonicalName(producerPrefix) ||
        !isNamePrefix(saverIdentity, producerPrefix)) {
      throw std::invalid_argument(
        "training snapshot publication requires a Producer identity and its own prefix");
    }
  }
  const bool logs = !decisionLogDirectory.empty() || decisionRequestValidityMs != 0 ||
    decisionReplayWindowMs != 0 || decisionMaxRecords != 0;
  if (logs) {
    if (!isContainedAbsolutePath(decisionLogDirectory) || decisionRequestValidityMs == 0 ||
        decisionMaxRecords == 0) {
      throw std::invalid_argument(
        "training decision log configuration requires a contained directory, a request validity "
        "and a reserved record capacity");
    }
    // The retained bound is the request validity plus the replay window; it must
    // be computable before any record is written.
    (void)TrainingDecisionRetention{decisionRequestValidityMs, decisionReplayWindowMs}.boundMs();
  }
}

bool
NativeTrainingProviderConfig::authorizesRole(
  const std::string& requester, const NativeTrainingRoleBindingV1& binding,
  const std::map<std::string, std::string>& providerByRole) const
{
  const auto mode = binding.mode == "sync-dp" ? TrainingReplicaMode::SyncDp :
                                               TrainingReplicaMode::FedAvg;
  const auto readers = nativeTrainingReaderRoleIndexes(mode, binding.replicas,
                                                       binding.hierarchical, binding.roleIndex);
  for (const auto& grant : shardPermissions) {
    if (grant.requesterIdentity != requester || grant.programDigest != binding.programDigest ||
        grant.trainingSourceDigest != binding.trainingSourceDigest ||
        grant.trainingGraphDigest != binding.trainingGraphDigest)
      continue;
    if (!std::all_of(binding.shards.begin(), binding.shards.end(), [&](const auto& shard) {
          return std::find(grant.shards.begin(), grant.shards.end(), shard) != grant.shards.end();
        }))
      continue;
    if (std::all_of(readers.begin(), readers.end(), [&](auto index) {
          const auto peer = providerByRole.find("trainer-" + std::to_string(index));
          return peer != providerByRole.end() &&
                 std::binary_search(grant.updateReceivers.begin(), grant.updateReceivers.end(),
                                    peer->second);
        }))
      return true;
  }
  return false;
}

std::shared_ptr<NativeTrainingDirectoryShardSource>
makeNativeTrainingShardSource(const NativeTrainingProviderConfig& config,
                              const NativeTrainingRoleBindingV1& binding)
{
  binding.validate();
  if (config.shardRoot.empty())
    throw std::invalid_argument("training shard root is not configured");
  if (config.shardPermissions.empty())
    throw std::invalid_argument("training shard permissions are not configured");
  std::vector<NativeTrainingShardIdentityV1> authorized;
  for (const auto& identity : binding.shards) {
    const auto permitted = std::any_of(config.shardPermissions.begin(),
      config.shardPermissions.end(), [&] (const NativeTrainingOfferGrantV1& grant) {
        return grant.programDigest == binding.programDigest &&
          std::find(grant.shards.begin(), grant.shards.end(), identity) != grant.shards.end();
      });
    if (!permitted)
      throw std::invalid_argument("no local training grant permits an authorized shard");
    authorized.push_back(identity);
  }
  NativeTrainingDirectoryShardSource::Limits limits;
  limits.maxSamples = config.maxShardSamples;
  limits.maxShardBytes = config.maxShardBytes;
  return std::make_shared<NativeTrainingDirectoryShardSource>(
    config.shardRoot, std::move(authorized), binding.geometry, limits);
}

std::shared_ptr<NativeTrainingSessionRunner>
makeNativeTrainingSessionRunner(NativeTrainingRoleAdmission admission,
                                const NativeTrainingProviderConfig& config)
{
  if (!admission.plan)
    throw std::invalid_argument("training role admission requires a sealed plan");
  if (admission.role.empty() || admission.requestId.empty() ||
      admission.attemptEpoch == 0 || admission.adapterId.empty())
    throw std::invalid_argument("training role admission requires its role identity");
  if (!admission.trainingRunner)
    throw std::invalid_argument("training role admission requires a prepared training runner");
  if (!admission.shards)
    throw std::invalid_argument("training role admission requires a local shard source");
  if (admission.programMaterial.empty())
    throw std::invalid_argument("training role admission requires its program material");
  config.validate();

  const auto& plan = *admission.plan;
  plan.validate();
  plan.spec.validate();
  // The binding must be exactly what this plan seals for this role position.
  validateNativeTrainingRoleBinding(plan, admission.binding, admission.role);

  // The delivered program material is reconstructed and verified against the
  // sealed binding before it is used.
  auto program = reconstructTrainingProgram(admission.programMaterial, admission.binding);

  // The binding was just required to equal the one this plan seals for this
  // role position, and that binding carries exactly the plan's assigned
  // shards, so no separate shard-authorization check is needed here.

  // Only the sealed terminal owner may claim to answer the requester.
  if (admission.answers && plan.coordinatorRole() != admission.role)
    throw std::invalid_argument("training role is not the sealed terminal owner");

  NativeTrainingSession::Admission sessionAdmission;
  sessionAdmission.plan = admission.plan;
  sessionAdmission.binding = admission.binding;
  sessionAdmission.program = std::move(program);
  sessionAdmission.role = admission.role;
  sessionAdmission.requestId = admission.requestId;
  sessionAdmission.attemptEpoch = admission.attemptEpoch;
  sessionAdmission.adapterId = admission.adapterId;
  sessionAdmission.checkpointing = makeNativeTrainingCheckpointing(admission, config);
  sessionAdmission.trainingRunner = std::move(admission.trainingRunner);
  sessionAdmission.shards = std::move(admission.shards);
  sessionAdmission.executionGuard = std::move(admission.executionGuard);
  sessionAdmission.progressSink = std::move(admission.progressSink);

  // Every wait of the session is bounded by the earliest admitted deadline; a
  // timeout implies nothing about any other node.
  std::optional<std::chrono::steady_clock::time_point> earliest;
  for (const auto& deadline : {admission.deadlines.request, admission.deadlines.lease,
                               admission.deadlines.local}) {
    if (deadline && (!earliest || *deadline < *earliest))
      earliest = deadline;
  }
  if (earliest) {
    sessionAdmission.waitDeadline = [earliest] {
      return *earliest;
    };
  }
  return std::make_shared<NativeTrainingSessionRunner>(
    std::make_shared<NativeTrainingSession>(std::move(sessionAdmission)));
}

} // namespace ndnsf::di
