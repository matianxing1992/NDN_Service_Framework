#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-object-delivery.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace ndnsf::di {

namespace {

constexpr std::size_t FLOAT32_BYTES = 4;

bool
isGenericComponent(const ndn::name::Component& component, std::string_view value)
{
  if (component.type() != ndn::tlv::GenericNameComponent ||
      component.value_size() != value.size()) {
    return false;
  }
  return std::string_view(reinterpret_cast<const char*>(component.value()),
                          component.value_size()) == value;
}

std::uint64_t
decimalComponent(const ndn::name::Component& component, const char* what)
{
  const std::string text(reinterpret_cast<const char*>(component.value()),
                         component.value_size());
  if (text.empty() || text.size() > 20 ||
      !std::all_of(text.begin(), text.end(),
                   [] (unsigned char c) { return c >= '0' && c <= '9'; })) {
    throw std::invalid_argument(std::string("training object ") + what +
                                " is not a canonical decimal component");
  }
  std::uint64_t value = 0;
  for (const auto digit : text) {
    const auto next = value * 10 + static_cast<std::uint64_t>(digit - '0');
    if (next < value) {
      throw std::invalid_argument(std::string("training object ") + what + " overflows");
    }
    value = next;
  }
  return value;
}

/** The semantic facts one sealed training edge commits to, for one instance. */
NativeTensorSemanticFacts
trainingObjectFacts(const DependencyEdge& edge, std::uint64_t rank,
                    std::uint64_t microbatch, const std::string& port)
{
  if (edge.namingOperationStride != 0) {
    throw std::invalid_argument("training object edge carries a generation stride");
  }
  if (edge.round != edge.collectiveOperationIndex) {
    throw std::invalid_argument("training object edge round differs from its operation");
  }
  NativeTensorSemanticFacts facts;
  facts.requestId = edge.requestId;
  facts.attempt = edge.attemptEpoch;
  // A training plan carries no generation contract, so the round coordinate is
  // the execution phase and the index is the sealed edge's operation index.
  facts.round = 0;
  facts.index = edge.round;
  facts.phase = "execute";
  facts.role = edge.producerRole;
  facts.step = edge.namingStepId;
  facts.layerBegin = edge.namingLayerBegin;
  facts.layerEnd = edge.namingLayerEnd;
  facts.port = port;
  facts.operation = edge.operationKind;
  facts.rank = rank;
  facts.microbatch = microbatch;
  facts.tensorId = edge.tensors.front();
  facts.tensorDigest = edge.tensorDigest;
  facts.layoutDigest = edge.layoutDigest;
  facts.targetLayoutDigest = edge.collectiveTargetLayoutDigest;
  facts.securityProfile = edge.securityProfile;
  facts.segmentCount = edge.maxSegments;
  facts.bundleTensorNamesDigest = computeTensorBundleNamesDigest(edge);
  facts.inlineFirstSegment = edge.inlineFirstSegment ? 1 : 0;
  facts.segmentManifest = edge.segmentManifest;
  facts.namingCapabilityDigest = edge.namingCapabilityDigest;
  facts.publicRequestId = edge.publicRequestId;
  return facts;
}

std::vector<std::uint8_t>
float32Bytes(const std::vector<float>& values)
{
  std::vector<std::uint8_t> payload(values.size() * FLOAT32_BYTES);
  if (!values.empty()) {
    std::memcpy(payload.data(), values.data(), payload.size());
  }
  return payload;
}

void
requireField(const NativeJson& control, const char* key)
{
  if (!control.is_object() || !control.contains(key)) {
    throw std::invalid_argument(std::string("training object control lacks ") + key);
  }
}

std::string
stringField(const NativeJson& control, const char* key)
{
  requireField(control, key);
  const auto& value = control.at(key);
  if (!value.is_string()) {
    throw std::invalid_argument(std::string("training object control ") + key +
                                " is not a string");
  }
  return value.get<std::string>();
}

std::uint64_t
unsignedField(const NativeJson& control, const char* key)
{
  requireField(control, key);
  const auto& value = control.at(key);
  if (!value.is_number_unsigned()) {
    throw std::invalid_argument(std::string("training object control ") + key +
                                " is not an unsigned integer");
  }
  return value.get<std::uint64_t>();
}

double
numberField(const NativeJson& control, const char* key)
{
  requireField(control, key);
  const auto& value = control.at(key);
  if (!value.is_number()) {
    throw std::invalid_argument(std::string("training object control ") + key +
                                " is not a number");
  }
  const auto number = value.get<double>();
  if (!std::isfinite(number)) {
    throw std::invalid_argument(std::string("training object control ") + key +
                                " is not finite");
  }
  return number;
}

bool
boolField(const NativeJson& control, const char* key)
{
  requireField(control, key);
  const auto& value = control.at(key);
  if (!value.is_boolean()) {
    throw std::invalid_argument(std::string("training object control ") + key +
                                " is not a boolean");
  }
  return value.get<bool>();
}

std::vector<std::string>
stringArrayField(const NativeJson& control, const char* key)
{
  requireField(control, key);
  const auto& value = control.at(key);
  if (!value.is_array()) {
    throw std::invalid_argument(std::string("training object control ") + key +
                                " is not an array");
  }
  std::vector<std::string> result;
  result.reserve(value.size());
  for (const auto& item : value) {
    if (!item.is_string()) {
      throw std::invalid_argument(std::string("training object control ") + key +
                                  " holds a non-string member");
    }
    result.push_back(item.get<std::string>());
  }
  return result;
}

std::vector<std::uint64_t>
unsignedArrayField(const NativeJson& control, const char* key)
{
  requireField(control, key);
  const auto& value = control.at(key);
  if (!value.is_array()) {
    throw std::invalid_argument(std::string("training object control ") + key +
                                " is not an array");
  }
  std::vector<std::uint64_t> result;
  result.reserve(value.size());
  for (const auto& item : value) {
    if (!item.is_number_unsigned()) {
      throw std::invalid_argument(std::string("training object control ") + key +
                                  " holds a non-unsigned member");
    }
    result.push_back(item.get<std::uint64_t>());
  }
  return result;
}

bool
isReductionSum(const std::string& kind)
{
  return kind == "GRADIENT_GROUP" || kind == "GRADIENT_DOWN" || kind == "DELTA_GROUP";
}

bool
kindCarriesValues(const std::string& kind)
{
  return kind == "GRADIENT" || kind == "GRADIENT_UP" || isReductionSum(kind) ||
         kind == "DELTA" || kind == "CANDIDATE";
}

void
validateDeltaBaseVersion(const TrainingObjectFacts& facts)
{
  if (!facts.deltaBaseVersion)
    return;
  if ((facts.kind != "DELTA" && facts.kind != "READY") ||
      !facts.gradientDigest.empty() || !facts.optimizerDigest.empty())
    throw std::invalid_argument("delta base version requires a federated DELTA or READY");
  const auto base = *facts.deltaBaseVersion;
  if (base > facts.parentVersion || facts.parentVersion - base > 1)
    throw std::invalid_argument("delta base version is outside the one-version window");
}

/** The exact field set of one kind. An unknown or extra field is refused. */
const std::set<std::string>&
kindFields(const std::string& kind, bool hierarchicalReady)
{
  static const std::set<std::string> common{
    "schema", "kind", "plan_digest", "request_id", "attempt_epoch", "parent_version",
    "writer", "bucket", "bucket_count"};
  static const std::map<std::string, std::set<std::string>> extra{
    {"START", {"state_digest", "parameter_count", "members"}},
    {"GRADIENT", {"element_offset", "element_count", "contribution_digest", "bucket_digest",
                  "valid_samples", "loss_sum"}},
    {"DELTA", {"element_offset", "element_count", "contribution_digest", "bucket_digest",
               "valid_samples", "loss_sum"}},
    {"CANDIDATE", {"element_offset", "element_count", "bucket_digest", "candidate_digest",
                   "parameter_count", "contribution_digests", "contribution_samples",
                   "total_valid_samples"}},
    {"READY", {"candidate_digest", "contribution_digest", "valid_samples", "loss_sum",
               "previous_advance_digest"}},
    {"DECISION", {"version", "decision", "candidate_digest", "members", "total_valid_samples"}},
    {"APPLIED", {"version", "candidate_digest"}},
    {"ADVANCE", {"version", "candidate_digest", "final"}},
    {"COMPLETE", {"version", "advance_digest"}}};
  static const auto fields = [] {
    auto result = extra;
    result["GRADIENT_UP"] = result.at("GRADIENT");
    result["GRADIENT_GROUP"] = {"element_offset", "element_count", "bucket_digest",
                                "contribution_digest", "members", "contribution_digests",
                                "contribution_samples", "contribution_losses"};
    result["GRADIENT_DOWN"] = result.at("GRADIENT_GROUP");
    result["DELTA_GROUP"] = result.at("GRADIENT_GROUP");
    for (auto& entry : result)
      entry.second.insert(common.begin(), common.end());
    return result;
  }();
  if (hierarchicalReady) {
    static const auto ready = [] {
      auto result = fields.at("READY");
      result.insert({"gradient_digest", "optimizer_digest"});
      return result;
    }();
    return ready;
  }
  const auto found = fields.find(kind);
  if (found == fields.end())
    throw std::invalid_argument("training object kind is unsupported: " + kind);
  return found->second;
}

} // namespace

TrainingBucketLayout
makeTrainingBucketLayout(const std::vector<std::uint64_t>& bucketBytes,
                         std::uint64_t parameterCount)
{
  if (bucketBytes.empty() || parameterCount == 0) {
    throw std::invalid_argument("training bucket table is incomplete");
  }
  TrainingBucketLayout layout;
  layout.parameterCount = parameterCount;
  std::uint64_t offset = 0;
  for (const auto bytes : bucketBytes) {
    if (bytes == 0 || bytes % FLOAT32_BYTES != 0) {
      throw std::invalid_argument("training bucket is not a whole number of float32 elements");
    }
    const auto count = bytes / FLOAT32_BYTES;
    if (count > parameterCount - offset) {
      throw std::invalid_argument("training bucket table exceeds the parameter count");
    }
    layout.offsets.push_back(offset);
    layout.counts.push_back(count);
    offset += count;
  }
  if (offset != parameterCount) {
    throw std::invalid_argument("training bucket table does not cover the parameters");
  }
  return layout;
}

DependencyEdge
deriveTrainingObjectEdge(const DependencyEdge& sealed, std::uint64_t step,
                         std::uint64_t bucket)
{
  if (sealed.plannedDataName.empty() || sealed.manifestDataName.empty() ||
      sealed.namingStepId.empty() || sealed.namingPortId.empty() ||
      sealed.tensors.size() != 1 || sealed.producerRole.empty()) {
    throw std::invalid_argument("training object edge lacks its sealed naming coordinates");
  }
  static const auto manifestSuffix =
    ndn::Name().append("MANIFEST").toUri(ndn::name::UriFormat::CANONICAL);
  if (sealed.manifestDataName != sealed.plannedDataName + manifestSuffix) {
    throw std::invalid_argument("training object edge manifest name is not its sealed child");
  }

  const ndn::Name name(sealed.plannedDataName);
  // The N5 tail is fixed: op/<Op>/rank/<Rank>/batch/<M>/port/<Port>/rep/<Rep>.
  if (name.size() < 11) {
    throw std::invalid_argument("training object name is too short for its sealed schema");
  }
  const auto size = name.size();
  const auto commitmentAt = size - 1;
  const auto portValueAt = size - 3;
  const auto batchValueAt = size - 5;
  const auto rankValueAt = size - 7;
  if (!isGenericComponent(name.get(size - 2), "rep") ||
      !isGenericComponent(name.get(size - 4), "port") ||
      !isGenericComponent(name.get(size - 6), "batch") ||
      !isGenericComponent(name.get(size - 8), "rank") ||
      !isGenericComponent(name.get(size - 10), "op")) {
    throw std::invalid_argument("training object name does not follow its sealed schema");
  }
  const auto rank = decimalComponent(name.get(rankValueAt), "rank");
  if (!sealed.collectiveProducerRank.empty() &&
      sealed.collectiveProducerRank != std::to_string(rank)) {
    throw std::invalid_argument("training object rank differs from its sealed edge");
  }

  // The sealed name must be exactly what the sealed edge's own facts commit to,
  // otherwise no instance of it could be verified by a reader.
  const auto sealedFacts = trainingObjectFacts(sealed, rank, sealed.microbatch,
                                               sealed.namingPortId);
  if (computeTensorRepresentationCommitmentComponent(sealedFacts) != name.get(commitmentAt)) {
    throw std::invalid_argument("training object name differs from its sealed edge facts");
  }

  auto edge = sealed;
  edge.microbatch = bucket;
  edge.namingPortId = detail::nativeTensorNamingCoordinate(
    sealed.namingPortId + "/step/" + std::to_string(step));
  edge.projectedTensorName.reset();
  const auto facts = trainingObjectFacts(sealed, rank, bucket, edge.namingPortId);
  const auto commitment = computeTensorRepresentationCommitmentComponent(facts);

  ndn::Name instance;
  for (std::size_t index = 0; index < size; ++index) {
    if (index == commitmentAt) {
      instance.append(commitment);
    }
    else if (index == portValueAt) {
      instance.append(ndn::name::Component(edge.namingPortId));
    }
    else if (index == batchValueAt) {
      instance.append(ndn_service_framework::makeNamingDecimalComponent(bucket));
    }
    else {
      instance.append(name.get(index));
    }
  }
  ndn_service_framework::checkNamingNameSize(instance);
  edge.plannedDataName = instance.toUri(ndn::name::UriFormat::CANONICAL);
  edge.manifestDataName = edge.plannedDataName + manifestSuffix;
  edge.scope = sealed.scope + "/step/" + std::to_string(step) + "/bucket/" +
               std::to_string(bucket);
  return edge;
}

NativeJson
encodeTrainingObjectFacts(const TrainingObjectFacts& facts)
{
  validateDeltaBaseVersion(facts);
  const bool hierarchicalReady = facts.kind == "READY" &&
    (!facts.gradientDigest.empty() || !facts.optimizerDigest.empty());
  const auto& fields = kindFields(facts.kind, hierarchicalReady);
  NativeJson control{
    {"schema", TRAINING_OBJECT_SCHEMA_V1},
    {"kind", facts.kind},
    {"plan_digest", facts.planDigest},
    {"request_id", facts.requestId},
    {"attempt_epoch", facts.attemptEpoch},
    {"parent_version", facts.parentVersion},
    {"writer", facts.writer},
    {"bucket", facts.bucket},
    {"bucket_count", facts.bucketCount}};
  const auto has = [&fields] (const char* key) { return fields.count(key) != 0; };
  if (facts.deltaBaseVersion) control["delta_base_version"] = *facts.deltaBaseVersion;
  if (has("state_digest")) control["state_digest"] = facts.stateDigest;
  if (has("parameter_count")) control["parameter_count"] = facts.parameterCount;
  if (has("members")) control["members"] = facts.members;
  if (has("element_offset")) control["element_offset"] = facts.elementOffset;
  if (has("element_count")) control["element_count"] = facts.elementCount;
  if (has("contribution_digest")) control["contribution_digest"] = facts.contributionDigest;
  if (has("bucket_digest")) control["bucket_digest"] = facts.bucketDigest;
  if (has("valid_samples")) control["valid_samples"] = facts.validSamples;
  if (has("loss_sum")) {
    // Refuse a non-finite loss at the producer boundary instead of letting the
    // canonical serializer reject the object later.
    if (!std::isfinite(facts.lossSum))
      throw std::invalid_argument("canonical JSON requires finite numbers");
    control["loss_sum"] = facts.lossSum;
  }
  if (has("candidate_digest")) control["candidate_digest"] = facts.candidateDigest;
  if (has("contribution_digests")) control["contribution_digests"] = facts.contributionDigests;
  if (has("contribution_samples")) control["contribution_samples"] = facts.contributionSamples;
  if (has("contribution_losses")) {
    for (double loss : facts.contributionLosses) {
      if (!std::isfinite(loss))
        throw std::invalid_argument("training gradient contribution loss is not finite");
    }
    control["contribution_losses"] = facts.contributionLosses;
  }
  if (hierarchicalReady) {
    if (facts.gradientDigest.empty() || facts.optimizerDigest.empty())
      throw std::invalid_argument("training READY is missing a gradient or optimizer digest");
    control["gradient_digest"] = facts.gradientDigest;
    control["optimizer_digest"] = facts.optimizerDigest;
  }
  if (has("version")) control["version"] = facts.version;
  if (has("decision")) control["decision"] = facts.decision;
  if (has("total_valid_samples")) control["total_valid_samples"] = facts.totalValidSamples;
  if (has("final")) control["final"] = facts.final;
  if (has("advance_digest")) control["advance_digest"] = facts.advanceDigest;
  if (has("previous_advance_digest")) {
    control["previous_advance_digest"] = facts.previousAdvanceDigest;
  }
  return control;
}

TrainingObjectFacts
decodeTrainingObjectFacts(const NativeJson& control, const std::string& expectedKind)
{
  if (!control.is_object()) {
    throw std::invalid_argument("training object control is not an object");
  }
  const bool hierarchicalReady = expectedKind == "READY" && control.contains("gradient_digest");
  const auto& fields = kindFields(expectedKind, hierarchicalReady);
  std::set<std::string> present;
  for (const auto& item : control.items()) {
    if (item.key() != "delta_base_version")
      present.insert(item.key());
  }
  if (present != fields) {
    throw std::invalid_argument("training object control fields differ from kind " +
                                expectedKind);
  }
  if (stringField(control, "schema") != TRAINING_OBJECT_SCHEMA_V1) {
    throw std::invalid_argument("training object control schema is not admitted");
  }
  if (stringField(control, "kind") != expectedKind) {
    throw std::invalid_argument("training object kind differs from its edge");
  }
  TrainingObjectFacts facts;
  facts.kind = expectedKind;
  facts.planDigest = stringField(control, "plan_digest");
  facts.requestId = stringField(control, "request_id");
  facts.attemptEpoch = unsignedField(control, "attempt_epoch");
  facts.parentVersion = unsignedField(control, "parent_version");
  facts.writer = stringField(control, "writer");
  facts.bucket = unsignedField(control, "bucket");
  facts.bucketCount = unsignedField(control, "bucket_count");
  if (expectedKind == "START") {
    facts.stateDigest = stringField(control, "state_digest");
    facts.parameterCount = unsignedField(control, "parameter_count");
    facts.members = stringArrayField(control, "members");
  }
  else if (kindCarriesValues(expectedKind)) {
    facts.elementOffset = unsignedField(control, "element_offset");
    facts.elementCount = unsignedField(control, "element_count");
    facts.bucketDigest = stringField(control, "bucket_digest");
    if (expectedKind != "CANDIDATE")
      facts.contributionDigest = stringField(control, "contribution_digest");
    if (expectedKind == "CANDIDATE" || isReductionSum(expectedKind)) {
      facts.contributionDigests = stringArrayField(control, "contribution_digests");
      facts.contributionSamples = unsignedArrayField(control, "contribution_samples");
    }
    if (isReductionSum(expectedKind)) {
      facts.members = stringArrayField(control, "members");
      const auto& losses = control.at("contribution_losses");
      if (!losses.is_array())
        throw std::invalid_argument("training contribution losses are not an array");
      for (const auto& loss : losses) {
        if (!loss.is_number() || !std::isfinite(loss.get<double>()))
          throw std::invalid_argument("training contribution loss is not finite");
        facts.contributionLosses.push_back(loss.get<double>());
      }
    }
    else if (expectedKind == "CANDIDATE") {
      facts.candidateDigest = stringField(control, "candidate_digest");
      facts.parameterCount = unsignedField(control, "parameter_count");
      facts.totalValidSamples = unsignedField(control, "total_valid_samples");
    }
    else {
      facts.validSamples = unsignedField(control, "valid_samples");
      facts.lossSum = numberField(control, "loss_sum");
    }
  }
  else if (expectedKind == "READY") {
    facts.candidateDigest = stringField(control, "candidate_digest");
    facts.contributionDigest = stringField(control, "contribution_digest");
    facts.validSamples = unsignedField(control, "valid_samples");
    facts.lossSum = numberField(control, "loss_sum");
    facts.previousAdvanceDigest = stringField(control, "previous_advance_digest");
    if (hierarchicalReady) {
      facts.gradientDigest = stringField(control, "gradient_digest");
      facts.optimizerDigest = stringField(control, "optimizer_digest");
      if (facts.gradientDigest.empty() || facts.optimizerDigest.empty())
        throw std::invalid_argument("training READY lacks a gradient or optimizer digest");
    }
  }
  else if (expectedKind == "DECISION") {
    facts.version = unsignedField(control, "version");
    facts.decision = stringField(control, "decision");
    facts.candidateDigest = stringField(control, "candidate_digest");
    facts.members = stringArrayField(control, "members");
    facts.totalValidSamples = unsignedField(control, "total_valid_samples");
  }
  else if (expectedKind == "APPLIED") {
    facts.version = unsignedField(control, "version");
    facts.candidateDigest = stringField(control, "candidate_digest");
  }
  else if (expectedKind == "ADVANCE") {
    facts.version = unsignedField(control, "version");
    facts.candidateDigest = stringField(control, "candidate_digest");
    facts.final = boolField(control, "final");
  }
  else if (expectedKind == "COMPLETE") {
    facts.version = unsignedField(control, "version");
    facts.advanceDigest = stringField(control, "advance_digest");
  }
  else {
    throw std::invalid_argument("training object kind is unsupported: " + expectedKind);
  }
  if (control.contains("delta_base_version")) {
    facts.deltaBaseVersion = unsignedField(control, "delta_base_version");
    validateDeltaBaseVersion(facts);
  }
  return facts;
}

std::string
trainingObjectValueTensorName(const std::string& bundleName)
{
  return bundleName + "/values";
}

std::string
trainingObjectControlTensorName(const std::string& bundleName)
{
  return bundleName + "/control";
}

std::string
trainingContributionDigest(const TrainingObjectFacts& facts,
                           const std::vector<std::string>& buckets)
{
  NativeJson commitment{{"parent_version", facts.parentVersion}, {"buckets", buckets}};
  if (facts.deltaBaseVersion) {
    validateDeltaBaseVersion(facts);
    commitment["delta_base_version"] = *facts.deltaBaseVersion;
  }
  if (facts.members.empty()) {
    commitment["writer"] = facts.writer;
    commitment["valid_samples"] = facts.validSamples;
    commitment["loss_sum"] = facts.lossSum;
  }
  else {
    // Bind the ordered inputs and the reduction kind. Both gradient leaders
    // can commit to the same global sum under distinct Producer names.
    commitment["kind"] = facts.kind;
    commitment["members"] = facts.members;
    commitment["contribution_digests"] = facts.contributionDigests;
    commitment["contribution_samples"] = facts.contributionSamples;
    commitment["contribution_losses"] = facts.contributionLosses;
  }
  return nativePlanningDigest(nativeCanonicalJson(commitment));
}

std::string
trainingValueDigest(const std::vector<float>& values)
{
  return sha256TensorBytes(float32Bytes(values));
}

TensorBundle
encodeTrainingObject(const std::string& bundleName, const TrainingObjectFacts& facts,
                     const std::vector<float>& values,
                     const std::shared_ptr<NativeWorkStatistics>& statistics,
                     const std::vector<std::uint8_t>& snapshot)
{
  const auto controlWire = nativeCanonicalJson(encodeTrainingObjectFacts(facts));
  if (controlWire.size() > TRAINING_OBJECT_CONTROL_MAX_BYTES) {
    throw std::invalid_argument("training object control exceeds its bound");
  }
  std::vector<NamedTensor> tensors;
  if (!snapshot.empty()) {
    if (facts.kind != "START" || facts.parentVersion != 0 || !values.empty())
      throw std::invalid_argument("only the initial training START can carry a snapshot");
    NamedTensor value;
    value.name = trainingObjectValueTensorName(bundleName);
    value.elementType = TensorElementType::UInt8;
    value.shape = {static_cast<std::int64_t>(snapshot.size())};
    value.payload = snapshot;
    tensors.push_back(std::move(value));
  }
  else if (!values.empty()) {
    if (values.size() != facts.elementCount) {
      throw std::invalid_argument("training object value count differs from its control");
    }
    NamedTensor value;
    value.name = trainingObjectValueTensorName(bundleName);
    value.elementType = TensorElementType::Float32;
    value.shape = {static_cast<std::int64_t>(values.size())};
    value.payload = float32Bytes(values);
    tensors.push_back(std::move(value));
  }
  else if (facts.kind == "GRADIENT") {
    throw std::invalid_argument("training gradient object requires its values");
  }
  else if (kindCarriesValues(facts.kind)) {
    throw std::invalid_argument("training value object requires its values");
  }
  NamedTensor control;
  control.name = trainingObjectControlTensorName(bundleName);
  control.elementType = TensorElementType::UInt8;
  control.shape = {static_cast<std::int64_t>(controlWire.size())};
  control.payload.assign(controlWire.begin(), controlWire.end());
  tensors.push_back(std::move(control));

  TensorBundle bundle;
  bundle.name = bundleName;
  bundle.payload = encodeTensorBundle(tensors, statistics);
  bundle.expectedBytes = bundle.payload.size();
  return bundle;
}

TrainingObjectAdmission
admitTrainingObject(const TensorBundle& bundle, const std::string& expectedKind,
                    std::uint64_t snapshotBound)
{
  if (bundle.localTensors) {
    throw std::invalid_argument("training object must be admitted as its wire form");
  }
  const auto tensors = decodeTensorBundleViews(bundle);
  const auto controlName = trainingObjectControlTensorName(bundle.name);
  const auto valueName = trainingObjectValueTensorName(bundle.name);
  const auto expectTensors = (snapshotBound || kindCarriesValues(expectedKind)) ? 2U : 1U;
  if (tensors.size() != expectTensors) {
    throw std::invalid_argument("training object tensor count differs from its kind");
  }
  TrainingObjectAdmission admission;
  admission.tensors = tensors;
  const NamedTensorView* control = nullptr;
  const NamedTensorView* values = nullptr;
  for (const auto& tensor : tensors) {
    if (tensor.name == controlName) {
      control = &tensor;
    }
    else if (tensor.name == valueName) {
      values = &tensor;
    }
    else {
      throw std::invalid_argument("training object carries an unexpected tensor");
    }
  }
  if (control == nullptr || control->elementType != TensorElementType::UInt8 ||
      control->payload.size() > TRAINING_OBJECT_CONTROL_MAX_BYTES) {
    throw std::invalid_argument("training object control tensor is not admitted");
  }
  const std::string wire(reinterpret_cast<const char*>(control->payload.data()),
                         control->payload.size());
  admission.facts = decodeTrainingObjectFacts(nativeParseJson(wire), expectedKind);
  if (snapshotBound) {
    if (expectedKind != "START" || admission.facts.parentVersion != 0 ||
        values == nullptr || values->elementType != TensorElementType::UInt8 ||
        values->shape.size() != 1 || values->shape.front() <= 0 ||
        static_cast<std::uint64_t>(values->shape.front()) != values->payload.size() ||
        values->payload.size() > snapshotBound)
      throw std::invalid_argument("training START snapshot exceeds its sealed extent or type");
  }
  else if (kindCarriesValues(expectedKind)) {
    if (values == nullptr || values->elementType != TensorElementType::Float32 ||
        values->shape.size() != 1 || values->shape.front() < 0 ||
        static_cast<std::uint64_t>(values->shape.front()) != admission.facts.elementCount ||
        values->payload.size() != admission.facts.elementCount * FLOAT32_BYTES) {
      throw std::invalid_argument(expectedKind == "GRADIENT"
        ? "training gradient values differ from its control"
        : "training object values differ from its control");
    }
  }
  return admission;
}

std::vector<std::vector<NamedTensorView>>
trainingValueContributions(const std::vector<TrainingObjectAdmission>& admissions,
                           const std::string& valueName)
{
  std::vector<std::vector<NamedTensorView>> contributions;
  contributions.reserve(admissions.size());
  for (const auto& admission : admissions) {
    const NamedTensorView* values = nullptr;
    for (const auto& tensor : admission.tensors) {
      if (tensor.name == valueName) {
        values = &tensor;
      }
    }
    if (values == nullptr || values->elementType != TensorElementType::Float32 ||
        values->payload.size() % FLOAT32_BYTES != 0) {
      throw std::invalid_argument("training contribution has no admitted float32 values");
    }
    const auto count = values->payload.size() / FLOAT32_BYTES;
    for (std::size_t index = 0; index < count; ++index) {
      float value = 0.0f;
      std::memcpy(&value, values->payload.data() + index * FLOAT32_BYTES, FLOAT32_BYTES);
      if (!std::isfinite(value)) {
        throw std::invalid_argument("training contribution holds a non-finite value");
      }
    }
    contributions.push_back({*values});
  }
  return contributions;
}

} // namespace ndnsf::di
