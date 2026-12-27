// Spec 294 T004: the protected training object delivery — the sealed bucket
// layout, the instantiation of one sealed training edge for a step and bucket,
// the canonical control facts and the admission of one fetched object.
//
// Every case asserts a specific value or a specific rejection. The suite is
// pure in-memory: it owns no temporary directory and never writes a file, so it
// cannot touch the checkout.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanProjectionBuilder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/dataflow-types.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-object-delivery.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "tests/fixtures/spec294/training-plan-fixture.hpp"

#include <boost/test/unit_test.hpp>

#include <ndn-cxx/name.hpp>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace ndnsf::di::test {

namespace {

using namespace ndnsf::di::training_fixture;

constexpr std::uint64_t SMALL_PARAMETER_COUNT = 8;
constexpr std::uint64_t SAMPLE_CAPACITY = 64;
constexpr char PRODUCER_NAMESPACE[] = "/provider-jia";
constexpr char REQUESTER_IDENTITY[] = "/requester";
constexpr char REQUEST_ID[] = "/request";
constexpr char WRITER[] = "trainer-1";
constexpr char READER[] = "trainer-0";
constexpr char OBJECT_NAME[] = "training/GRADIENT";

std::string
digestOf(const std::string& value)
{
  return nativePlanningDigest(value);
}

/** The exact rejection message of one call, or a marker when it is admitted. */
std::string
rejectionOf(const std::function<void()>& call)
{
  try {
    call();
  }
  catch (const std::invalid_argument& error) {
    return error.what();
  }
  catch (const std::exception& error) {
    return std::string("unexpected exception: ") + error.what();
  }
  return "no rejection";
}

std::string
canonicalUri(const ndn::Name& name)
{
  return name.toUri(ndn::name::UriFormat::CANONICAL);
}

std::string
componentText(const ndn::name::Component& component)
{
  return std::string(reinterpret_cast<const char*>(component.value()), component.value_size());
}

/** Replace the sealed name of one edge and keep its manifest name its child. */
void
resealName(DependencyEdge& edge, const ndn::Name& name)
{
  edge.plannedDataName = canonicalUri(name);
  edge.manifestDataName = canonicalUri(ndn::Name(name).append(ndn::name::Component("MANIFEST")));
}

/** One sealed training plan whose bucket table is the authority of case 1. */
NativeTrainingPlanV1
buildPlan(const std::vector<std::uint64_t>& parameterByteSizes, std::uint64_t parameterCount)
{
  return buildNativeTrainingPlanV1(makeSyncDpSpec(2, 1, 1),
    makeTrainingGeometry(parameterCount, SAMPLE_CAPACITY), digestOf("spec294-t004-program"),
    digestOf("spec294-t004-layout"), digestOf("spec294-t004-initializer"),
    digestOf("spec294-t004-frozen-base"), digestOf("spec294-t004-source"),
    digestOf("spec294-t004-graph"), parameterByteSizes);
}

/** Two full 65536-byte buckets plus one 8-byte parameter: three sealed buckets. */
std::vector<std::uint64_t>
threeBucketParameterBytes()
{
  return {65536, 8, 65536};
}

constexpr std::uint64_t THREE_BUCKET_BYTES = 65536 + 8 + 65536;
constexpr std::uint64_t THREE_BUCKET_PARAMETER_COUNT = THREE_BUCKET_BYTES / 4;

/** One sealed ROLE endpoint of the training GRADIENT edge of `WRITER`.
 *
 *  It mirrors the T002 training projection: the logical `training/GRADIENT`
 *  tensor, no step binding, so the naming coordinates are `role-execution`. */
NativeTensorEndpointV3
trainingGradientEndpoint()
{
  NativeTensorEndpointV3 endpoint;
  endpoint.producerNamespace = PRODUCER_NAMESPACE;
  endpoint.requester = REQUESTER_IDENTITY;
  endpoint.requestId = REQUEST_ID;
  endpoint.attempt = 1;
  endpoint.planDigest = digestOf("spec294-t004-plan");
  endpoint.groupId = "spec294-training-group";
  endpoint.groupEpoch = "attempt-1";
  endpoint.dependencyId = "training/GRADIENT/" + std::string(WRITER);
  endpoint.operation = "GRADIENT";
  endpoint.sourceKind = "ROLE";
  endpoint.producerRole = WRITER;
  // Every training replica is a full rank-zero copy of the planning graph.
  endpoint.producerRank = 0;
  endpoint.consumerRole = READER;
  endpoint.consumerRoles = {READER};
  endpoint.tensorId = OBJECT_NAME;
  endpoint.bundleTensorNames = {OBJECT_NAME};
  endpoint.tensorDigest = digestOf("spec294-t004-tensor");
  endpoint.layoutDigest = digestOf("spec294-t004-layout");
  endpoint.targetLayoutDigest = endpoint.layoutDigest;
  endpoint.round = 0;
  endpoint.microbatch = 0;
  endpoint.segmentCount = 1;
  endpoint.securityProfile = "NDNSF_DATA_V1";
  endpoint.noProgressDeadlineMs = 500;
  endpoint.hardDeadlineMs = 5000;
  endpoint.namingStepId = "role-execution";
  endpoint.namingPortId = "role-execution";
  endpoint.namingCapabilityDigest = digestOf("spec294-t004-capability");
  return endpoint;
}

/** The sealed edge of one training GRADIENT object, produced by the production
 *  endpoint projection so its name is exactly what its own facts commit to. */
DependencyEdge
sealedTrainingEdge()
{
  auto endpoint = trainingGradientEndpoint();
  NativePlanProjectionBuilder::certifyEndpoint(endpoint);
  return projectTensorEndpoint(endpoint, "training/GRADIENT/" + std::string(WRITER),
                               endpoint.producerNamespace);
}

TrainingObjectFacts
commonFacts(const std::string& kind)
{
  TrainingObjectFacts facts;
  facts.kind = kind;
  facts.planDigest = digestOf("spec294-t004-plan");
  facts.requestId = REQUEST_ID;
  facts.attemptEpoch = 1;
  facts.parentVersion = 4;
  facts.writer = WRITER;
  facts.bucket = 0;
  facts.bucketCount = 2;
  return facts;
}

TrainingObjectFacts
startFacts()
{
  auto facts = commonFacts("START");
  facts.stateDigest = digestOf("spec294-t004-state");
  facts.parameterCount = SMALL_PARAMETER_COUNT;
  facts.members = {READER, WRITER};
  return facts;
}

/** One GRADIENT control of `writer` for `bucket`, with its own slice values. */
TrainingObjectFacts
gradientFacts(std::uint64_t bucket, const std::string& writer = WRITER)
{
  auto facts = commonFacts("GRADIENT");
  facts.writer = writer;
  facts.bucket = bucket;
  facts.elementOffset = bucket * 4;
  facts.elementCount = 4;
  facts.contributionDigest = digestOf(std::string("spec294-t004-contribution-") + writer);
  facts.bucketDigest = trainingValueDigest({0.5f, -1.25f, 2.0f, 3.75f});
  facts.validSamples = 8;
  facts.lossSum = 12.5;
  return facts;
}

TrainingObjectFacts
readyFacts()
{
  auto facts = commonFacts("READY");
  facts.candidateDigest = digestOf("spec294-t004-candidate");
  facts.contributionDigest = digestOf("spec294-t004-contribution-trainer-1");
  facts.validSamples = 8;
  facts.lossSum = 12.5;
  facts.previousAdvanceDigest = digestOf("spec294-t004-previous-advance");
  return facts;
}

TrainingObjectFacts
decisionFacts()
{
  auto facts = commonFacts("DECISION");
  facts.version = 5;
  facts.decision = "COMMIT";
  facts.candidateDigest = digestOf("spec294-t004-candidate");
  facts.members = {READER, WRITER};
  facts.totalValidSamples = 16;
  return facts;
}

TrainingObjectFacts
appliedFacts()
{
  auto facts = commonFacts("APPLIED");
  facts.version = 5;
  facts.candidateDigest = digestOf("spec294-t004-candidate");
  return facts;
}

TrainingObjectFacts
advanceFacts()
{
  auto facts = commonFacts("ADVANCE");
  facts.version = 5;
  facts.candidateDigest = digestOf("spec294-t004-candidate");
  facts.final = true;
  return facts;
}

TrainingObjectFacts
completeFacts()
{
  auto facts = commonFacts("COMPLETE");
  facts.version = 5;
  facts.advanceDigest = digestOf("spec294-t004-advance");
  return facts;
}

const std::set<std::string>&
commonControlKeys()
{
  static const std::set<std::string> keys{
    "schema", "kind", "plan_digest", "request_id", "attempt_epoch", "parent_version",
    "writer", "bucket", "bucket_count"};
  return keys;
}

std::set<std::string>
controlKeysOf(const std::set<std::string>& extra)
{
  auto keys = commonControlKeys();
  keys.insert(extra.begin(), extra.end());
  return keys;
}

std::set<std::string>
keysOf(const NativeJson& control)
{
  std::set<std::string> keys;
  for (const auto& item : control.items())
    keys.insert(item.key());
  return keys;
}

/** The exact field cover of one kind and the exact round trip of its facts. */
void
checkFactsRoundTrip(const TrainingObjectFacts& facts, const std::set<std::string>& extraKeys)
{
  const auto control = encodeTrainingObjectFacts(facts);
  BOOST_CHECK(keysOf(control) == controlKeysOf(extraKeys));
  BOOST_CHECK_EQUAL(control.at("schema").get<std::string>(), TRAINING_OBJECT_SCHEMA_V1);
  BOOST_CHECK_EQUAL(control.at("kind").get<std::string>(), facts.kind);

  const auto decoded = decodeTrainingObjectFacts(control, facts.kind);
  BOOST_CHECK_EQUAL(decoded.kind, facts.kind);
  BOOST_CHECK_EQUAL(decoded.planDigest, facts.planDigest);
  BOOST_CHECK_EQUAL(decoded.requestId, facts.requestId);
  BOOST_CHECK_EQUAL(decoded.attemptEpoch, facts.attemptEpoch);
  BOOST_CHECK_EQUAL(decoded.parentVersion, facts.parentVersion);
  BOOST_CHECK_EQUAL(decoded.writer, facts.writer);
  BOOST_CHECK_EQUAL(decoded.bucket, facts.bucket);
  BOOST_CHECK_EQUAL(decoded.bucketCount, facts.bucketCount);
  // Re-encoding the decoded facts must reproduce the very same control bytes:
  // every field of the kind survived the round trip unchanged.
  BOOST_CHECK_EQUAL(nativeCanonicalJson(encodeTrainingObjectFacts(decoded)),
                    nativeCanonicalJson(control));
}

std::vector<std::uint8_t>
float32BytesOf(const std::vector<float>& values)
{
  std::vector<std::uint8_t> bytes(values.size() * sizeof(float));
  if (!bytes.empty())
    std::memcpy(bytes.data(), values.data(), bytes.size());
  return bytes;
}

std::vector<std::uint8_t>
bytesOf(const NamedTensorView& view)
{
  return std::vector<std::uint8_t>(view.payload.begin(), view.payload.end());
}

std::vector<float>
floatsOf(const NamedTensorView& view)
{
  std::vector<float> values(view.payload.size() / sizeof(float));
  if (!values.empty())
    std::memcpy(values.data(), view.payload.data(), values.size() * sizeof(float));
  return values;
}

NamedTensor
controlTensor(const std::string& bundleName, const TrainingObjectFacts& facts)
{
  const auto wire = nativeCanonicalJson(encodeTrainingObjectFacts(facts));
  NamedTensor control;
  control.name = trainingObjectControlTensorName(bundleName);
  control.elementType = TensorElementType::UInt8;
  control.shape = {static_cast<std::int64_t>(wire.size())};
  control.payload.assign(wire.begin(), wire.end());
  return control;
}

NamedTensor
valueTensor(const std::string& bundleName, const std::vector<float>& values)
{
  NamedTensor value;
  value.name = trainingObjectValueTensorName(bundleName);
  value.elementType = TensorElementType::Float32;
  value.shape = {static_cast<std::int64_t>(values.size())};
  value.payload = float32BytesOf(values);
  return value;
}

TensorBundle
wireBundle(const std::string& bundleName, const std::vector<NamedTensor>& tensors)
{
  TensorBundle bundle;
  bundle.name = bundleName;
  bundle.payload = encodeTensorBundle(tensors);
  bundle.expectedBytes = bundle.payload.size();
  return bundle;
}

/** The one value tensor of an admitted GRADIENT object. */
const NamedTensorView&
valueViewOf(const TrainingObjectAdmission& admission, const std::string& bundleName)
{
  const auto valueName = trainingObjectValueTensorName(bundleName);
  for (const auto& tensor : admission.tensors) {
    if (tensor.name == valueName)
      return tensor;
  }
  throw std::logic_error("admitted training object has no value tensor");
}

const NamedTensorView&
controlViewOf(const TrainingObjectAdmission& admission, const std::string& bundleName)
{
  const auto controlName = trainingObjectControlTensorName(bundleName);
  for (const auto& tensor : admission.tensors) {
    if (tensor.name == controlName)
      return tensor;
  }
  throw std::logic_error("admitted training object has no control tensor");
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingObjectDelivery)

// ---------------------------------------------------------------------------
// 1. makeTrainingBucketLayout
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(BucketLayoutTilesTheSealedTableWithoutSplittingAParameter)
{
  const auto plan = buildPlan(threeBucketParameterBytes(), THREE_BUCKET_PARAMETER_COUNT);
  BOOST_REQUIRE_EQUAL(plan.bucketBytes.size(), 3U);
  BOOST_CHECK_EQUAL(plan.bucketBytes[0], 65536U);
  BOOST_CHECK_EQUAL(plan.bucketBytes[1], 8U);
  BOOST_CHECK_EQUAL(plan.bucketBytes[2], 65536U);

  const auto layout = makeTrainingBucketLayout(plan.bucketBytes, plan.geometry.parameterCount);
  BOOST_CHECK_EQUAL(layout.parameterCount, THREE_BUCKET_PARAMETER_COUNT);
  BOOST_REQUIRE_EQUAL(layout.bucketCount(), 3U);
  BOOST_CHECK_EQUAL(layout.offsets[0], 0U);
  BOOST_CHECK_EQUAL(layout.offsets[1], 16384U);
  BOOST_CHECK_EQUAL(layout.offsets[2], 16386U);
  BOOST_CHECK_EQUAL(layout.counts[0], 16384U);
  BOOST_CHECK_EQUAL(layout.counts[1], 2U);
  BOOST_CHECK_EQUAL(layout.counts[2], 16384U);

  // The slices tile the parameter vector in bucket order: every bucket starts
  // where the previous one ends, every bucket is a whole number of float32
  // elements of the sealed byte extent, and the last one ends at the end.
  std::uint64_t expectedOffset = 0;
  std::uint64_t elementTotal = 0;
  for (std::size_t bucket = 0; bucket < layout.bucketCount(); ++bucket) {
    BOOST_CHECK_EQUAL(layout.offsets[bucket], expectedOffset);
    BOOST_CHECK_EQUAL(layout.counts[bucket] * 4U, plan.bucketBytes[bucket]);
    expectedOffset += layout.counts[bucket];
    elementTotal += layout.counts[bucket];
  }
  BOOST_CHECK_EQUAL(expectedOffset, layout.parameterCount);
  BOOST_CHECK_EQUAL(elementTotal, THREE_BUCKET_PARAMETER_COUNT);

  // No bucket splits a parameter: every sealed parameter byte range lies
  // completely inside exactly one bucket.
  const auto parameterBytes = threeBucketParameterBytes();
  std::uint64_t parameterOffset = 0;
  for (const auto bytes : parameterBytes) {
    const auto begin = parameterOffset / 4;
    const auto end = (parameterOffset + bytes) / 4;
    std::size_t owner = layout.bucketCount();
    for (std::size_t bucket = 0; bucket < layout.bucketCount(); ++bucket) {
      const auto bucketBegin = layout.offsets[bucket];
      const auto bucketEnd = bucketBegin + layout.counts[bucket];
      if (begin >= bucketBegin && end <= bucketEnd) {
        owner = bucket;
        break;
      }
    }
    BOOST_CHECK(owner != layout.bucketCount());
    parameterOffset += bytes;
  }
  BOOST_CHECK_EQUAL(parameterOffset, THREE_BUCKET_BYTES);

  // The single-bucket table of a small program tiles the whole vector as well.
  const auto small = buildPlan(makeParameterByteSizes(SMALL_PARAMETER_COUNT),
                               SMALL_PARAMETER_COUNT);
  const auto smallLayout = makeTrainingBucketLayout(small.bucketBytes,
                                                    small.geometry.parameterCount);
  BOOST_REQUIRE_EQUAL(smallLayout.bucketCount(), 1U);
  BOOST_CHECK_EQUAL(smallLayout.offsets[0], 0U);
  BOOST_CHECK_EQUAL(smallLayout.counts[0], SMALL_PARAMETER_COUNT);
}

BOOST_AUTO_TEST_CASE(BucketLayoutRejectsEmptyFractionalAndUncoveredTables)
{
  const std::vector<std::uint64_t> emptyTable;
  BOOST_CHECK_EQUAL(rejectionOf([&emptyTable] {
    makeTrainingBucketLayout(emptyTable, SMALL_PARAMETER_COUNT);
  }), "training bucket table is incomplete");

  BOOST_CHECK_EQUAL(rejectionOf([] {
    makeTrainingBucketLayout({16, 0, 16}, std::uint64_t{8});
  }), "training bucket is not a whole number of float32 elements");

  BOOST_CHECK_EQUAL(rejectionOf([] {
    makeTrainingBucketLayout({12, 18}, std::uint64_t{8});
  }), "training bucket is not a whole number of float32 elements");

  BOOST_CHECK_EQUAL(rejectionOf([] {
    makeTrainingBucketLayout({16, 8}, std::uint64_t{8});
  }), "training bucket table does not cover the parameters");

  BOOST_CHECK_EQUAL(rejectionOf([] {
    makeTrainingBucketLayout({16, 32}, std::uint64_t{8});
  }), "training bucket table exceeds the parameter count");

  BOOST_CHECK_EQUAL(rejectionOf([] {
    makeTrainingBucketLayout({32}, std::uint64_t{0});
  }), "training bucket table is incomplete");

  // The admitted table of the same shape still tiles the vector.
  const auto layout = makeTrainingBucketLayout({16, 8, 8}, std::uint64_t{8});
  BOOST_CHECK_EQUAL(layout.bucketCount(), 3U);
  BOOST_CHECK_EQUAL(layout.offsets[2], 6U);
  BOOST_CHECK_EQUAL(layout.counts[2], 2U);
}

// ---------------------------------------------------------------------------
// 2. deriveTrainingObjectEdge
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(DerivedEdgeKeepsEverySealedFactAndChangesOnlyBucketAndPort)
{
  const auto sealed = sealedTrainingEdge();
  const auto sealedName = ndn::Name(sealed.plannedDataName);
  BOOST_REQUIRE(sealedName.size() >= 11);
  BOOST_CHECK_EQUAL(sealed.manifestDataName,
                    canonicalUri(ndn::Name(sealedName).append(ndn::name::Component("MANIFEST"))));
  BOOST_CHECK_EQUAL(sealed.operationKind, "GRADIENT");
  BOOST_CHECK_EQUAL(sealed.securityProfile, "NDNSF_DATA_V1");

  const auto derived = deriveTrainingObjectEdge(sealed, 3, 2);
  const auto derivedName = ndn::Name(derived.plannedDataName);

  // Only the bucket and the naming-port coordinates change.
  BOOST_CHECK_EQUAL(derived.microbatch, 2U);
  BOOST_CHECK_EQUAL(derived.namingPortId, "role-execution/step/3");
  BOOST_CHECK_EQUAL(derived.scope, sealed.scope + "/step/3/bucket/2");

  // The sealed Producer prefix, readers, protection profile and capability
  // operation survive the instantiation.
  BOOST_CHECK_EQUAL(derived.producerRole, sealed.producerRole);
  BOOST_CHECK_EQUAL(derived.consumerRole, sealed.consumerRole);
  BOOST_CHECK(derived.consumerRoles == sealed.consumerRoles);
  BOOST_CHECK_EQUAL(derived.securityProfile, sealed.securityProfile);
  BOOST_CHECK_EQUAL(derived.operationKind, sealed.operationKind);
  BOOST_CHECK_EQUAL(derived.namingCapabilityDigest, sealed.namingCapabilityDigest);
  BOOST_CHECK_EQUAL(derived.producerProvider, sealed.producerProvider);
  BOOST_CHECK_EQUAL(derived.transportScope, sealed.transportScope);
  BOOST_CHECK_EQUAL(derived.topicPrefix, sealed.topicPrefix);
  BOOST_CHECK_EQUAL(derived.requestId, sealed.requestId);
  BOOST_CHECK_EQUAL(derived.attemptEpoch, sealed.attemptEpoch);
  BOOST_CHECK_EQUAL(derived.planDigest, sealed.planDigest);
  BOOST_CHECK_EQUAL(derived.endpointDigest, sealed.endpointDigest);
  BOOST_CHECK_EQUAL(derived.executionObjectDigest, sealed.executionObjectDigest);
  BOOST_CHECK_EQUAL(derived.manifestContractDigest, sealed.manifestContractDigest);
  BOOST_CHECK_EQUAL(derived.tensorDigest, sealed.tensorDigest);
  BOOST_CHECK_EQUAL(derived.layoutDigest, sealed.layoutDigest);
  BOOST_CHECK_EQUAL(derived.collectiveSourceLayoutDigest, sealed.collectiveSourceLayoutDigest);
  BOOST_CHECK_EQUAL(derived.collectiveTargetLayoutDigest, sealed.collectiveTargetLayoutDigest);
  BOOST_CHECK_EQUAL(derived.collectiveTensorDigest, sealed.collectiveTensorDigest);
  BOOST_CHECK_EQUAL(derived.collectiveProducerRank, sealed.collectiveProducerRank);
  BOOST_CHECK_EQUAL(derived.collectiveOperationIndex, sealed.collectiveOperationIndex);
  BOOST_CHECK_EQUAL(derived.round, sealed.round);
  BOOST_CHECK_EQUAL(derived.namingOperationStride, sealed.namingOperationStride);
  BOOST_CHECK_EQUAL(derived.namingStepId, sealed.namingStepId);
  BOOST_CHECK_EQUAL(derived.namingLayerBegin, sealed.namingLayerBegin);
  BOOST_CHECK_EQUAL(derived.namingLayerEnd, sealed.namingLayerEnd);
  BOOST_CHECK_EQUAL(derived.maxSegments, sealed.maxSegments);
  BOOST_CHECK_EQUAL(derived.expectedSegments, sealed.expectedSegments);
  BOOST_CHECK_EQUAL(derived.expectedBytes, sealed.expectedBytes);
  BOOST_CHECK_EQUAL(derived.inlineFirstSegment, sealed.inlineFirstSegment);
  BOOST_CHECK_EQUAL(derived.useNdnsfDataV1, sealed.useNdnsfDataV1);
  BOOST_CHECK_EQUAL(derived.declaredByV3, sealed.declaredByV3);
  BOOST_CHECK(derived.tensors == sealed.tensors);
  BOOST_CHECK(derived.bundleTensorNames == sealed.bundleTensorNames);
  BOOST_CHECK(!derived.segmentManifest.has_value());
  // The compact sidecar of the sealed name must not survive a changed name.
  BOOST_CHECK(!derived.projectedTensorName);

  // The derived manifest name stays the child of the derived object name.
  BOOST_CHECK_EQUAL(derived.manifestDataName,
                    canonicalUri(ndn::Name(derivedName).append(ndn::name::Component("MANIFEST"))));

  // Every component but the bucket value, the port value and the representation
  // commitment is the sealed component: the Producer prefix, the operation, the
  // rank and every sealed coordinate are unchanged.
  BOOST_REQUIRE_EQUAL(derivedName.size(), sealedName.size());
  const auto size = sealedName.size();
  for (std::size_t index = 0; index < size; ++index) {
    if (index == size - 1 || index == size - 3 || index == size - 5)
      continue;
    BOOST_CHECK(derivedName.get(index) == sealedName.get(index));
  }
  BOOST_CHECK_EQUAL(componentText(derivedName.get(size - 9)), "GRADIENT");
  BOOST_CHECK_EQUAL(componentText(derivedName.get(size - 7)), "0");
  BOOST_CHECK_EQUAL(componentText(derivedName.get(size - 3)), derived.namingPortId);
  BOOST_CHECK_EQUAL(componentText(derivedName.get(size - 5)), "2");
  BOOST_CHECK(!(derivedName.get(size - 1) == sealedName.get(size - 1)));

  // The sealed edge itself is never mutated by the instantiation.
  BOOST_CHECK_EQUAL(sealed.plannedDataName, canonicalUri(sealedName));
  BOOST_CHECK_EQUAL(sealed.microbatch, 0U);
  BOOST_CHECK_EQUAL(sealed.namingPortId, "role-execution");
}

BOOST_AUTO_TEST_CASE(DerivedNamesAreDistinctPerStepAndBucketAndRebuildFromTheirFacts)
{
  const auto sealed = sealedTrainingEdge();
  std::set<std::string> names;
  for (std::uint64_t step = 0; step < 3; ++step) {
    for (std::uint64_t bucket = 0; bucket < 3; ++bucket) {
      const auto derived = deriveTrainingObjectEdge(sealed, step, bucket);
      BOOST_CHECK_EQUAL(derived.microbatch, bucket);
      BOOST_CHECK_EQUAL(derived.namingPortId, "role-execution/step/" + std::to_string(step));
      BOOST_CHECK(names.insert(derived.plannedDataName).second);
    }
  }
  BOOST_CHECK_EQUAL(names.size(), 9U);

  // One (step, bucket) pair always produces the same sealed name.
  const auto first = deriveTrainingObjectEdge(sealed, 1, 2);
  const auto second = deriveTrainingObjectEdge(sealed, 1, 2);
  BOOST_CHECK_EQUAL(first.plannedDataName, second.plannedDataName);
  BOOST_CHECK_EQUAL(first.manifestDataName, second.manifestDataName);

  // Every derived edge rebuilds from its own facts: instantiating it again
  // verifies its sealed name against those facts and produces the next
  // instance.
  const auto rebuilt = deriveTrainingObjectEdge(first, 0, 0);
  BOOST_CHECK_EQUAL(rebuilt.microbatch, 0U);
  BOOST_CHECK_EQUAL(rebuilt.namingPortId, "role-execution/step/1/step/0");
  BOOST_CHECK(rebuilt.plannedDataName != first.plannedDataName);
  const auto rebuiltName = ndn::Name(rebuilt.plannedDataName);
  BOOST_CHECK_EQUAL(rebuiltName.size(), ndn::Name(first.plannedDataName).size());
  BOOST_CHECK_EQUAL(componentText(rebuiltName.get(rebuiltName.size() - 5)), "0");
}

BOOST_AUTO_TEST_CASE(DerivedEdgeRefusesAnEdgeWhoseNameIsNotItsOwnFacts)
{
  const auto sealed = sealedTrainingEdge();
  const auto sealedName = ndn::Name(sealed.plannedDataName);
  const auto size = sealedName.size();

  // A rewritten representation commitment is not what the edge's facts commit to.
  {
    auto tampered = sealed;
    ndn::Name rewritten;
    for (std::size_t index = 0; index < size; ++index) {
      rewritten.append(index == size - 1 ? ndn::name::Component("tampered-commitment")
                                         : sealedName.get(index));
    }
    resealName(tampered, rewritten);
    BOOST_CHECK_EQUAL(rejectionOf([&tampered] {
      deriveTrainingObjectEdge(tampered, 0, 0);
    }), "training object name differs from its sealed edge facts");
  }

  // A fact that no longer matches the sealed name is refused as well.
  {
    auto tampered = sealed;
    tampered.tensorDigest = digestOf("spec294-t004-other-tensor");
    BOOST_CHECK_EQUAL(rejectionOf([&tampered] {
      deriveTrainingObjectEdge(tampered, 0, 0);
    }), "training object name differs from its sealed edge facts");
  }

  // A name that does not follow the sealed schema is refused.
  {
    auto tampered = sealed;
    ndn::Name rewritten;
    for (std::size_t index = 0; index < size; ++index) {
      rewritten.append(index == size - 6 ? ndn::name::Component("batches")
                                         : sealedName.get(index));
    }
    resealName(tampered, rewritten);
    BOOST_CHECK_EQUAL(rejectionOf([&tampered] {
      deriveTrainingObjectEdge(tampered, 0, 0);
    }), "training object name does not follow its sealed schema");
  }

  // A name that is too short for the sealed schema is refused.
  {
    auto tampered = sealed;
    ndn::Name truncated;
    for (std::size_t index = 0; index < 5; ++index)
      truncated.append(sealedName.get(index));
    resealName(tampered, truncated);
    BOOST_CHECK_EQUAL(rejectionOf([&tampered] {
      deriveTrainingObjectEdge(tampered, 0, 0);
    }), "training object name is too short for its sealed schema");
  }

  // A manifest name that is not the sealed child of the object name is refused.
  {
    auto tampered = sealed;
    tampered.manifestDataName = tampered.plannedDataName + "/OTHER";
    BOOST_CHECK_EQUAL(rejectionOf([&tampered] {
      deriveTrainingObjectEdge(tampered, 0, 0);
    }), "training object edge manifest name is not its sealed child");
  }

  // A rank that is not the sealed producer rank is refused.
  {
    auto tampered = sealed;
    ndn::Name rewritten;
    for (std::size_t index = 0; index < size; ++index) {
      rewritten.append(index == size - 7 ? ndn::name::Component("7") : sealedName.get(index));
    }
    resealName(tampered, rewritten);
    BOOST_CHECK_EQUAL(rejectionOf([&tampered] {
      deriveTrainingObjectEdge(tampered, 0, 0);
    }), "training object rank differs from its sealed edge");
  }

  // A rank that is not a canonical decimal component is refused.
  {
    auto tampered = sealed;
    ndn::Name rewritten;
    for (std::size_t index = 0; index < size; ++index) {
      rewritten.append(index == size - 7 ? ndn::name::Component("0x1") : sealedName.get(index));
    }
    resealName(tampered, rewritten);
    BOOST_CHECK_EQUAL(rejectionOf([&tampered] {
      deriveTrainingObjectEdge(tampered, 0, 0);
    }), "training object rank is not a canonical decimal component");
  }

  // An edge without its sealed naming coordinates is refused.
  {
    auto tampered = sealed;
    tampered.namingPortId.clear();
    BOOST_CHECK_EQUAL(rejectionOf([&tampered] {
      deriveTrainingObjectEdge(tampered, 0, 0);
    }), "training object edge lacks its sealed naming coordinates");
  }

  // A generation stride and a round that differs from its operation are refused.
  {
    auto tampered = sealed;
    tampered.namingOperationStride = 4;
    BOOST_CHECK_EQUAL(rejectionOf([&tampered] {
      deriveTrainingObjectEdge(tampered, 0, 0);
    }), "training object edge carries a generation stride");
  }
  {
    auto tampered = sealed;
    tampered.round = tampered.collectiveOperationIndex + 1;
    BOOST_CHECK_EQUAL(rejectionOf([&tampered] {
      deriveTrainingObjectEdge(tampered, 0, 0);
    }), "training object edge round differs from its operation");
  }

  // Every refusal happened before anything was published or fetched: the
  // sealed edge still carries its own sealed name and manifest name.
  BOOST_CHECK_EQUAL(sealed.plannedDataName, canonicalUri(sealedName));
  BOOST_CHECK_EQUAL(sealed.manifestDataName,
                    canonicalUri(ndn::Name(sealedName).append(ndn::name::Component("MANIFEST"))));
  BOOST_CHECK_EQUAL(sealed.tensors.size(), 1U);
}

// ---------------------------------------------------------------------------
// 3. encodeTrainingObjectFacts / decodeTrainingObjectFacts
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(ControlFactsRoundTripEveryKindExactly)
{
  checkFactsRoundTrip(startFacts(), {"state_digest", "parameter_count", "members"});
  checkFactsRoundTrip(gradientFacts(1),
    {"element_offset", "element_count", "contribution_digest", "bucket_digest",
     "valid_samples", "loss_sum"});
  checkFactsRoundTrip(readyFacts(),
    {"candidate_digest", "contribution_digest", "valid_samples", "loss_sum",
     "previous_advance_digest"});
  checkFactsRoundTrip(decisionFacts(),
    {"version", "decision", "candidate_digest", "members", "total_valid_samples"});
  checkFactsRoundTrip(appliedFacts(), {"version", "candidate_digest"});
  checkFactsRoundTrip(advanceFacts(), {"version", "candidate_digest", "final"});
  checkFactsRoundTrip(completeFacts(), {"version", "advance_digest"});

  // The exact field set and the exact values of each kind.
  {
    const auto control = encodeTrainingObjectFacts(startFacts());
    BOOST_CHECK(keysOf(control) == controlKeysOf({"state_digest", "parameter_count", "members"}));
    const auto decoded = decodeTrainingObjectFacts(control, "START");
    BOOST_CHECK_EQUAL(decoded.stateDigest, digestOf("spec294-t004-state"));
    BOOST_CHECK_EQUAL(decoded.parameterCount, SMALL_PARAMETER_COUNT);
    BOOST_CHECK(decoded.members == std::vector<std::string>({READER, WRITER}));
  }
  {
    const auto control = encodeTrainingObjectFacts(gradientFacts(1));
    const auto decoded = decodeTrainingObjectFacts(control, "GRADIENT");
    BOOST_CHECK_EQUAL(decoded.elementOffset, 4U);
    BOOST_CHECK_EQUAL(decoded.elementCount, 4U);
    BOOST_CHECK_EQUAL(decoded.contributionDigest,
                      digestOf("spec294-t004-contribution-trainer-1"));
    BOOST_CHECK_EQUAL(decoded.bucketDigest, trainingValueDigest({0.5f, -1.25f, 2.0f, 3.75f}));
    BOOST_CHECK_EQUAL(decoded.validSamples, 8U);
    BOOST_CHECK_EQUAL(decoded.lossSum, 12.5);
  }
  {
    const auto control = encodeTrainingObjectFacts(readyFacts());
    const auto decoded = decodeTrainingObjectFacts(control, "READY");
    BOOST_CHECK_EQUAL(decoded.candidateDigest, digestOf("spec294-t004-candidate"));
    BOOST_CHECK_EQUAL(decoded.previousAdvanceDigest, digestOf("spec294-t004-previous-advance"));
    BOOST_CHECK_EQUAL(decoded.validSamples, 8U);
    BOOST_CHECK_EQUAL(decoded.lossSum, 12.5);
  }
  {
    const auto control = encodeTrainingObjectFacts(decisionFacts());
    const auto decoded = decodeTrainingObjectFacts(control, "DECISION");
    BOOST_CHECK_EQUAL(decoded.version, 5U);
    BOOST_CHECK_EQUAL(decoded.decision, "COMMIT");
    BOOST_CHECK_EQUAL(decoded.totalValidSamples, 16U);
    BOOST_CHECK(decoded.members == std::vector<std::string>({READER, WRITER}));
  }
  {
    const auto control = encodeTrainingObjectFacts(appliedFacts());
    const auto decoded = decodeTrainingObjectFacts(control, "APPLIED");
    BOOST_CHECK_EQUAL(decoded.version, 5U);
    BOOST_CHECK_EQUAL(decoded.candidateDigest, digestOf("spec294-t004-candidate"));
  }
  {
    const auto control = encodeTrainingObjectFacts(advanceFacts());
    const auto decoded = decodeTrainingObjectFacts(control, "ADVANCE");
    BOOST_CHECK_EQUAL(decoded.version, 5U);
    BOOST_CHECK_EQUAL(decoded.final, true);
  }
  {
    const auto control = encodeTrainingObjectFacts(completeFacts());
    const auto decoded = decodeTrainingObjectFacts(control, "COMPLETE");
    BOOST_CHECK_EQUAL(decoded.version, 5U);
    BOOST_CHECK_EQUAL(decoded.advanceDigest, digestOf("spec294-t004-advance"));
  }
}

BOOST_AUTO_TEST_CASE(DeltaGroupBindsBothOriginalContributionsToItsOwnKind)
{
  const std::vector<float> values{3.0f, -2.0f};
  auto facts = commonFacts("DELTA_GROUP");
  facts.writer = "trainer-2";
  facts.bucketCount = 1;
  facts.elementCount = values.size();
  facts.bucketDigest = trainingValueDigest(values);
  facts.members = {"trainer-2", "trainer-3"};
  facts.contributionDigests = {digestOf("delta-2"), digestOf("delta-3")};
  facts.contributionSamples = {2, 3};
  facts.contributionLosses = {0.5, 1.25};
  facts.contributionDigest = trainingContributionDigest(facts, {facts.bucketDigest});
  checkFactsRoundTrip(facts, {"element_offset", "element_count", "bucket_digest",
                                "contribution_digest", "members", "contribution_digests",
                                "contribution_samples", "contribution_losses"});
  const auto bundle = encodeTrainingObject("training/DELTA_GROUP/step/4", facts, values);
  const auto admission = admitTrainingObject(bundle, facts.kind);
  const auto payload = trainingValueContributions({admission},
    trainingObjectValueTensorName(bundle.name));
  BOOST_CHECK(floatsOf(payload.at(0).at(0)) == values);
  BOOST_CHECK_THROW(admitTrainingObject(bundle, "DELTA"), std::invalid_argument);
  BOOST_CHECK_THROW(admitTrainingObject(bundle, "GRADIENT_GROUP"), std::invalid_argument);
  for (const auto* field : {"members", "contribution_digests", "contribution_samples",
                            "contribution_losses"}) {
    auto control = encodeTrainingObjectFacts(facts);
    control.erase(field);
    BOOST_CHECK_THROW(decodeTrainingObjectFacts(control, facts.kind), std::invalid_argument);
  }
  auto altered = facts;
  altered.contributionSamples[1] += 1;
  BOOST_CHECK_NE(trainingContributionDigest(altered, {facts.bucketDigest}),
                 facts.contributionDigest);
  altered.contributionLosses[1] = std::numeric_limits<double>::infinity();
  BOOST_CHECK_THROW(encodeTrainingObjectFacts(altered), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(LookaheadBindsTheDeltaBaseWithoutChangingLegacyContributions)
{
  auto delta = gradientFacts(0);
  delta.kind = "DELTA";
  const std::vector<std::string> buckets{delta.bucketDigest, digestOf("other-bucket")};
  NativeJson commitment{{"parent_version", delta.parentVersion}, {"buckets", buckets},
                        {"writer", delta.writer}, {"valid_samples", delta.validSamples},
                        {"loss_sum", delta.lossSum}};
  BOOST_CHECK(!encodeTrainingObjectFacts(delta).contains("delta_base_version"));
  BOOST_CHECK_EQUAL(trainingContributionDigest(delta, buckets),
                    digestOf(nativeCanonicalJson(commitment)));
  auto ready = readyFacts();
  for (const auto base : {3U, 4U}) {
    delta.deltaBaseVersion = base;
    commitment["delta_base_version"] = base;
    delta.contributionDigest = trainingContributionDigest(delta, buckets);
    BOOST_CHECK_EQUAL(delta.contributionDigest, digestOf(nativeCanonicalJson(commitment)));
    ready.deltaBaseVersion = base;
    ready.contributionDigest = delta.contributionDigest;
    checkFactsRoundTrip(delta, {"element_offset", "element_count", "contribution_digest",
                                "bucket_digest", "valid_samples", "loss_sum",
                                "delta_base_version"});
    checkFactsRoundTrip(ready, {"candidate_digest", "contribution_digest", "valid_samples",
                                "loss_sum", "previous_advance_digest", "delta_base_version"});
  }
  for (auto facts : {delta, ready}) {
    const auto control = encodeTrainingObjectFacts(facts);
    for (const auto& invalid : {"2", "5", "3.0", "true", "-1", "\"3\"", "null"}) {
      auto wrong = control;
      wrong["delta_base_version"] = nativeParseJson(invalid);
      BOOST_CHECK_THROW(decodeTrainingObjectFacts(wrong, facts.kind), std::invalid_argument);
    }
    facts.deltaBaseVersion = 2;
    BOOST_CHECK_THROW(encodeTrainingObjectFacts(facts), std::invalid_argument);
    facts.parentVersion = 0;
    facts.deltaBaseVersion = 0;
    const auto first = decodeTrainingObjectFacts(encodeTrainingObjectFacts(facts), facts.kind);
    BOOST_REQUIRE(first.deltaBaseVersion);
    BOOST_CHECK_EQUAL(*first.deltaBaseVersion, 0U);
  }
  auto gradientReady = readyFacts();
  gradientReady.gradientDigest = digestOf("gradient");
  gradientReady.optimizerDigest = digestOf("optimizer");
  for (auto facts : {gradientFacts(0), gradientReady, startFacts(), decisionFacts()}) {
    auto wire = encodeTrainingObjectFacts(facts);
    wire["delta_base_version"] = facts.parentVersion;
    BOOST_CHECK_THROW(decodeTrainingObjectFacts(wire, facts.kind), std::invalid_argument);
    facts.deltaBaseVersion = facts.parentVersion;
    BOOST_CHECK_THROW(encodeTrainingObjectFacts(facts), std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(ControlFactsRejectUnknownMissingExtraMistypedAndNonFiniteFields)
{
  // An unknown kind is refused on both sides of the wire.
  auto unknown = commonFacts("BOGUS");
  BOOST_CHECK_EQUAL(rejectionOf([&unknown] {
    encodeTrainingObjectFacts(unknown);
  }), "training object kind is unsupported: BOGUS");
  const auto gradientControl = encodeTrainingObjectFacts(gradientFacts(0));
  BOOST_CHECK_EQUAL(rejectionOf([&gradientControl] {
    decodeTrainingObjectFacts(gradientControl, "BOGUS");
  }), "training object kind is unsupported: BOGUS");

  // A control that is not an object is refused.
  BOOST_CHECK_EQUAL(rejectionOf([] {
    decodeTrainingObjectFacts(NativeJson::array(), "GRADIENT");
  }), "training object control is not an object");

  // A missing field breaks the exact field cover.
  {
    auto control = gradientControl;
    control.erase("loss_sum");
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "GRADIENT");
    }), "training object control fields differ from kind GRADIENT");
  }

  // An extra field breaks the exact field cover.
  {
    auto control = gradientControl;
    control["extra"] = 1;
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "GRADIENT");
    }), "training object control fields differ from kind GRADIENT");
  }

  // A wrong field type is refused with the field's own message.
  {
    auto control = gradientControl;
    control["valid_samples"] = std::string("8");
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "GRADIENT");
    }), "training object control valid_samples is not an unsigned integer");
  }
  {
    auto control = gradientControl;
    control["attempt_epoch"] = 1;
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "GRADIENT");
    }), "training object control attempt_epoch is not an unsigned integer");
  }
  {
    auto control = gradientControl;
    control["writer"] = 5;
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "GRADIENT");
    }), "training object control writer is not a string");
  }
  {
    auto control = gradientControl;
    control["loss_sum"] = std::string("12.5");
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "GRADIENT");
    }), "training object control loss_sum is not a number");
  }
  {
    auto control = encodeTrainingObjectFacts(advanceFacts());
    control["final"] = 1;
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "ADVANCE");
    }), "training object control final is not a boolean");
  }
  {
    auto control = encodeTrainingObjectFacts(startFacts());
    control["members"] = std::string("trainer-0");
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "START");
    }), "training object control members is not an array");
  }
  {
    auto control = encodeTrainingObjectFacts(startFacts());
    control["members"] = NativeJson::array({1});
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "START");
    }), "training object control members holds a non-string member");
  }

  // A non-finite number is refused on both sides of the wire.
  {
    auto control = gradientControl;
    control["loss_sum"] = std::numeric_limits<double>::quiet_NaN();
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "GRADIENT");
    }), "training object control loss_sum is not finite");
  }
  {
    auto control = gradientControl;
    control["loss_sum"] = std::numeric_limits<double>::infinity();
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "GRADIENT");
    }), "training object control loss_sum is not finite");
  }
  {
    // The canonical control of a non-finite number cannot be encoded at all,
    // so no object carrying it can reach a reader.
    auto facts = gradientFacts(0);
    facts.lossSum = std::numeric_limits<double>::quiet_NaN();
    const std::string bundleName = "training/GRADIENT/step/0";
    const std::vector<float> values{0.5f, -1.25f, 2.0f, 3.75f};
    BOOST_CHECK_EQUAL(rejectionOf([&] {
      encodeTrainingObject(bundleName, facts, values);
    }), "canonical JSON requires finite numbers");
  }

  // An unknown schema and a kind that differs from its edge are refused.
  {
    auto control = gradientControl;
    control["schema"] = "ndnsf-di-training-object-v0";
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "GRADIENT");
    }), "training object control schema is not admitted");
  }
  {
    auto control = encodeTrainingObjectFacts(startFacts());
    control["kind"] = "GRADIENT";
    BOOST_CHECK_EQUAL(rejectionOf([&control] {
      decodeTrainingObjectFacts(control, "START");
    }), "training object kind differs from its edge");
  }
}

BOOST_AUTO_TEST_CASE(ControlFactsRejectAPayloadDecodedAsAnotherKind)
{
  const auto gradientControl = encodeTrainingObjectFacts(gradientFacts(0));
  const auto startControl = encodeTrainingObjectFacts(startFacts());

  // The field cover of one kind is not the field cover of another kind.
  BOOST_CHECK_EQUAL(rejectionOf([&gradientControl] {
    decodeTrainingObjectFacts(gradientControl, "READY");
  }), "training object control fields differ from kind READY");
  BOOST_CHECK_EQUAL(rejectionOf([&gradientControl] {
    decodeTrainingObjectFacts(gradientControl, "START");
  }), "training object control fields differ from kind START");
  BOOST_CHECK_EQUAL(rejectionOf([&startControl] {
    decodeTrainingObjectFacts(startControl, "DECISION");
  }), "training object control fields differ from kind DECISION");
  BOOST_CHECK_EQUAL(rejectionOf([&gradientControl] {
    decodeTrainingObjectFacts(gradientControl, "ADVANCE");
  }), "training object control fields differ from kind ADVANCE");

  // The admitted object of one kind is not the object of another kind.
  const std::string bundleName = "training/GRADIENT/step/0";
  const auto bundle = encodeTrainingObject(bundleName, gradientFacts(0),
                                           {0.5f, -1.25f, 2.0f, 3.75f});
  BOOST_CHECK_EQUAL(rejectionOf([&bundle] {
    admitTrainingObject(bundle, "READY");
  }), "training object tensor count differs from its kind");

  const auto startBundle = encodeTrainingObject(bundleName, startFacts(), {});
  BOOST_CHECK_EQUAL(rejectionOf([&startBundle] {
    admitTrainingObject(startBundle, "GRADIENT");
  }), "training object tensor count differs from its kind");
  BOOST_CHECK_EQUAL(rejectionOf([&startBundle] {
    admitTrainingObject(startBundle, "COMPLETE");
  }), "training object control fields differ from kind COMPLETE");
}

// ---------------------------------------------------------------------------
// 4. encodeTrainingObject / admitTrainingObject
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(GradientObjectCarriesControlAndExactlyOneValueTensor)
{
  const std::string bundleName = "training/GRADIENT/trainer-1/step/0/bucket/0";
  const auto facts = gradientFacts(0);
  const std::vector<float> values{0.5f, -1.25f, 2.0f, 3.75f};
  const auto bundle = encodeTrainingObject(bundleName, facts, values);

  BOOST_CHECK_EQUAL(bundle.name, bundleName);
  BOOST_CHECK_EQUAL(bundle.expectedBytes, bundle.payload.size());
  BOOST_CHECK(!bundle.localTensors);

  const auto admission = admitTrainingObject(bundle, "GRADIENT");
  BOOST_REQUIRE_EQUAL(admission.tensors.size(), 2U);

  const auto& control = controlViewOf(admission, bundleName);
  BOOST_CHECK_EQUAL(control.name, trainingObjectControlTensorName(bundleName));
  BOOST_CHECK(control.elementType == TensorElementType::UInt8);
  const auto expectedWire = nativeCanonicalJson(encodeTrainingObjectFacts(facts));
  BOOST_CHECK(bytesOf(control) ==
              std::vector<std::uint8_t>(expectedWire.begin(), expectedWire.end()));
  BOOST_CHECK(control.payload.size() <= TRAINING_OBJECT_CONTROL_MAX_BYTES);

  // Exactly one float32 value tensor of the sealed element count.
  std::size_t valueTensors = 0;
  for (const auto& tensor : admission.tensors) {
    if (tensor.name == trainingObjectValueTensorName(bundleName))
      ++valueTensors;
  }
  BOOST_CHECK_EQUAL(valueTensors, 1U);
  const auto& value = valueViewOf(admission, bundleName);
  BOOST_CHECK(value.elementType == TensorElementType::Float32);
  BOOST_CHECK(value.shape == std::vector<std::int64_t>({4}));
  BOOST_CHECK_EQUAL(value.payload.size(), 16U);
  BOOST_CHECK(floatsOf(value) == values);

  // The admitted control is the encoded control, field for field.
  BOOST_CHECK_EQUAL(admission.facts.kind, "GRADIENT");
  BOOST_CHECK_EQUAL(admission.facts.writer, WRITER);
  BOOST_CHECK_EQUAL(admission.facts.bucket, 0U);
  BOOST_CHECK_EQUAL(admission.facts.bucketCount, 2U);
  BOOST_CHECK_EQUAL(admission.facts.elementOffset, 0U);
  BOOST_CHECK_EQUAL(admission.facts.elementCount, 4U);
  BOOST_CHECK_EQUAL(admission.facts.contributionDigest, facts.contributionDigest);
  BOOST_CHECK_EQUAL(admission.facts.bucketDigest, facts.bucketDigest);
  BOOST_CHECK_EQUAL(admission.facts.validSamples, 8U);
  BOOST_CHECK_EQUAL(admission.facts.lossSum, 12.5);

  // trainingValueDigest is the digest of the encoded float32 payload bytes.
  BOOST_CHECK_EQUAL(trainingValueDigest(values), sha256TensorBytesView(value.payload));
  BOOST_CHECK_EQUAL(trainingValueDigest(values), admission.facts.bucketDigest);
  BOOST_CHECK(trainingValueDigest({0.5f, -1.25f, 2.0f, 3.75f}) !=
              trainingValueDigest({0.5f, -1.25f, 2.0f, 4.75f}));

  // The encoder refuses a value slice that is not the sealed element count and
  // a GRADIENT object without values.
  BOOST_CHECK_EQUAL(rejectionOf([&] {
    encodeTrainingObject(bundleName, facts, {0.5f, -1.25f, 2.0f});
  }), "training object value count differs from its control");
  BOOST_CHECK_EQUAL(rejectionOf([&] {
    encodeTrainingObject(bundleName, facts, {});
  }), "training gradient object requires its values");
}

BOOST_AUTO_TEST_CASE(OnlyAnExplicitRestoreAcceptsSnapshotBytesOnTheInitialStart)
{
  const std::string name = "training/START/step/0";
  auto facts = startFacts();
  facts.parentVersion = 0;
  const std::vector<std::uint8_t> snapshot{1, 0, 255, 4};
  const auto bundle = encodeTrainingObject(name, facts, {}, {}, snapshot);
  const auto admission = admitTrainingObject(bundle, "START", snapshot.size());
  BOOST_REQUIRE_EQUAL(admission.tensors.size(), 2U);
  const auto& bytes = admission.tensors.front().payload;
  BOOST_CHECK_EQUAL_COLLECTIONS(bytes.data(), bytes.data() + bytes.size(),
                                snapshot.begin(), snapshot.end());
  BOOST_CHECK_EQUAL(rejectionOf([&] {
    admitTrainingObject(bundle, "START");
  }), "training object tensor count differs from its kind");
  BOOST_CHECK_EQUAL(rejectionOf([&] {
    admitTrainingObject(bundle, "START", snapshot.size() - 1);
  }), "training START snapshot exceeds its sealed extent or type");
  facts.parentVersion = 2;
  BOOST_CHECK_EQUAL(rejectionOf([&] {
    encodeTrainingObject(name, facts, {}, {}, snapshot);
  }), "only the initial training START can carry a snapshot");
}

BOOST_AUTO_TEST_CASE(ControlOnlyObjectCarriesNoValueTensor)
{
  const std::string bundleName = "training/DECISION/step/0";
  const auto facts = decisionFacts();
  const auto bundle = encodeTrainingObject(bundleName, facts, {});

  const auto admission = admitTrainingObject(bundle, "DECISION");
  BOOST_REQUIRE_EQUAL(admission.tensors.size(), 1U);
  BOOST_CHECK_EQUAL(admission.tensors.front().name, trainingObjectControlTensorName(bundleName));
  for (const auto& tensor : admission.tensors) {
    BOOST_CHECK(tensor.name != trainingObjectValueTensorName(bundleName));
  }
  BOOST_CHECK_EQUAL(admission.facts.kind, "DECISION");
  BOOST_CHECK_EQUAL(admission.facts.version, 5U);
  BOOST_CHECK_EQUAL(admission.facts.decision, "COMMIT");
  BOOST_CHECK_EQUAL(admission.facts.totalValidSamples, 16U);

  // The same holds for every control-only kind.
  const auto complete = encodeTrainingObject("training/COMPLETE/step/0", completeFacts(), {});
  BOOST_CHECK_EQUAL(admitTrainingObject(complete, "COMPLETE").tensors.size(), 1U);

  // A control payload beyond the bound cannot be encoded.
  auto oversized = decisionFacts();
  oversized.planDigest = std::string(TRAINING_OBJECT_CONTROL_MAX_BYTES, 'a');
  BOOST_CHECK_EQUAL(rejectionOf([&] {
    encodeTrainingObject(bundleName, oversized, {});
  }), "training object control exceeds its bound");
}

BOOST_AUTO_TEST_CASE(ObjectAdmissionRejectsMissingExtraAndWronglySizedTensors)
{
  const std::string bundleName = "training/GRADIENT/step/0";
  const auto facts = gradientFacts(0);
  const std::vector<float> values{0.5f, -1.25f, 2.0f, 3.75f};

  // A GRADIENT object without its value tensor.
  const auto controlOnly = wireBundle(bundleName, {controlTensor(bundleName, facts)});
  BOOST_CHECK_EQUAL(rejectionOf([&controlOnly] {
    admitTrainingObject(controlOnly, "GRADIENT");
  }), "training object tensor count differs from its kind");

  // A GRADIENT object with one tensor too many.
  {
    auto extra = valueTensor(bundleName, values);
    extra.name = trainingObjectValueTensorName(bundleName) + "-extra";
    const auto bundle = wireBundle(bundleName, {valueTensor(bundleName, values),
                                                controlTensor(bundleName, facts), extra});
    BOOST_CHECK_EQUAL(rejectionOf([&bundle] {
      admitTrainingObject(bundle, "GRADIENT");
    }), "training object tensor count differs from its kind");
  }

  // A tensor the object never declares.
  {
    auto foreign = valueTensor(bundleName, values);
    foreign.name = "training/GRADIENT/other";
    const auto bundle = wireBundle(bundleName, {foreign, controlTensor(bundleName, facts)});
    BOOST_CHECK_EQUAL(rejectionOf([&bundle] {
      admitTrainingObject(bundle, "GRADIENT");
    }), "training object carries an unexpected tensor");
  }

  // A value tensor whose element count differs from the sealed control.
  {
    auto wrong = valueTensor(bundleName, {0.5f, -1.25f, 2.0f});
    const auto bundle = wireBundle(bundleName, {wrong, controlTensor(bundleName, facts)});
    BOOST_CHECK_EQUAL(rejectionOf([&bundle] {
      admitTrainingObject(bundle, "GRADIENT");
    }), "training gradient values differ from its control");
  }

  // A value tensor that is not one flat float32 slice.
  {
    NamedTensor wrong;
    wrong.name = trainingObjectValueTensorName(bundleName);
    wrong.elementType = TensorElementType::Float32;
    wrong.shape = {2, 2};
    wrong.payload = float32BytesOf(values);
    const auto bundle = wireBundle(bundleName, {wrong, controlTensor(bundleName, facts)});
    BOOST_CHECK_EQUAL(rejectionOf([&bundle] {
      admitTrainingObject(bundle, "GRADIENT");
    }), "training gradient values differ from its control");
  }

  // A control tensor beyond the admitted bound.
  {
    const std::string oversizedName = "training/DECISION/step/0";
    NamedTensor control = controlTensor(oversizedName, decisionFacts());
    control.payload.assign(TRAINING_OBJECT_CONTROL_MAX_BYTES + 1U, 'a');
    control.shape = {static_cast<std::int64_t>(control.payload.size())};
    const auto bundle = wireBundle(oversizedName, {control});
    BOOST_CHECK_EQUAL(rejectionOf([&bundle] {
      admitTrainingObject(bundle, "DECISION");
    }), "training object control tensor is not admitted");
  }

  // A process-local value is not an admitted wire object.
  {
    const auto storage = std::make_shared<const std::vector<std::uint8_t>>(
      float32BytesOf(values));
    NamedTensorView view;
    view.name = trainingObjectValueTensorName(bundleName);
    view.elementType = TensorElementType::Float32;
    view.shape = {static_cast<std::int64_t>(values.size())};
    view.payload = ndn::span<const std::uint8_t>(storage->data(), storage->size());
    LocalTensorBundle local;
    local.tensors = {view};
    local.owner = storage;
    TensorBundle bundle;
    bundle.name = bundleName;
    bundle.localTensors = std::make_shared<const LocalTensorBundle>(std::move(local));
    BOOST_CHECK_EQUAL(rejectionOf([&bundle] {
      admitTrainingObject(bundle, "GRADIENT");
    }), "training object must be admitted as its wire form");
  }

  // The well-formed object of the same facts is still admitted.
  const auto bundle = wireBundle(bundleName, {valueTensor(bundleName, values),
                                              controlTensor(bundleName, facts)});
  const auto admission = admitTrainingObject(bundle, "GRADIENT");
  BOOST_CHECK_EQUAL(admission.tensors.size(), 2U);
  BOOST_CHECK_EQUAL(admission.facts.elementCount, 4U);
}

// ---------------------------------------------------------------------------
// 5. trainingValueContributions
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(ContributionsSelectTheSingleValueTensorInTheGivenOrder)
{
  const std::string bundleName = OBJECT_NAME;
  const std::vector<float> firstValues{0.5f, -1.25f, 2.0f, 3.75f};
  const std::vector<float> secondValues{1.5f, 0.25f, -2.0f, 0.75f};
  const std::vector<float> thirdValues{-0.5f, 1.25f, 0.0f, -3.75f};

  const auto firstBundle = encodeTrainingObject(bundleName, gradientFacts(0), firstValues);
  const auto secondBundle = encodeTrainingObject(bundleName, gradientFacts(1), secondValues);
  auto thirdFacts = gradientFacts(0, "trainer-2");
  thirdFacts.contributionDigest = digestOf("spec294-t004-contribution-trainer-2");
  const auto thirdBundle = encodeTrainingObject(bundleName, thirdFacts, thirdValues);

  const std::vector<TrainingObjectAdmission> admissions{
    admitTrainingObject(firstBundle, "GRADIENT"),
    admitTrainingObject(secondBundle, "GRADIENT"),
    admitTrainingObject(thirdBundle, "GRADIENT")};

  const auto contributions = trainingValueContributions(
    admissions, trainingObjectValueTensorName(bundleName));
  BOOST_REQUIRE_EQUAL(contributions.size(), 3U);

  const std::vector<std::vector<float>> expected{firstValues, secondValues, thirdValues};
  for (std::size_t index = 0; index < contributions.size(); ++index) {
    BOOST_REQUIRE_EQUAL(contributions[index].size(), 1U);
    const auto& view = contributions[index].front();
    BOOST_CHECK_EQUAL(view.name, trainingObjectValueTensorName(bundleName));
    BOOST_CHECK(view.elementType == TensorElementType::Float32);
    BOOST_CHECK(view.payload.size() == expected[index].size() * sizeof(float));
    // Every selected value is finite and is exactly the admitted slice.
    const auto values = floatsOf(view);
    for (std::size_t element = 0; element < values.size(); ++element) {
      BOOST_CHECK(std::isfinite(values[element]));
      BOOST_CHECK_EQUAL(values[element], expected[index][element]);
    }
  }

  // The selected view borrows the admitted bundle, which is still alive here.
  BOOST_CHECK(bytesOf(contributions[0].front()) ==
              bytesOf(valueViewOf(admissions[0], bundleName)));
}

BOOST_AUTO_TEST_CASE(ContributionsRejectMissingValuesAndNonFiniteNumbers)
{
  const std::string bundleName = OBJECT_NAME;
  const auto valueName = trainingObjectValueTensorName(bundleName);

  // An admitted object without the expected value tensor is refused.
  const auto controlOnlyBundle = encodeTrainingObject(bundleName, decisionFacts(), {});
  const std::vector<TrainingObjectAdmission> controlOnly{
    admitTrainingObject(controlOnlyBundle, "DECISION")};
  BOOST_CHECK_EQUAL(rejectionOf([&] {
    trainingValueContributions(controlOnly, valueName);
  }), "training contribution has no admitted float32 values");

  // A value tensor of another element type is refused.
  {
    auto facts = gradientFacts(0);
    NamedTensor wrong;
    wrong.name = valueName;
    wrong.elementType = TensorElementType::Int32;
    wrong.shape = {4};
    wrong.payload.assign(16U, 0U);
    const auto bundle = wireBundle(bundleName, {wrong, controlTensor(bundleName, facts)});
    TrainingObjectAdmission admission;
    admission.facts = facts;
    admission.tensors = decodeTensorBundleViews(bundle);
    const std::vector<TrainingObjectAdmission> admissions{admission};
    BOOST_CHECK_EQUAL(rejectionOf([&] {
      trainingValueContributions(admissions, valueName);
    }), "training contribution has no admitted float32 values");
  }

  // A float32 value tensor whose payload is not a whole number of elements is
  // refused.
  {
    auto facts = gradientFacts(0);
    // The codec admits only a payload that matches the shape, so the view is
    // built directly: this is the shape a tampered object would decode to.
    const std::vector<std::uint8_t> payload(10U, 0U);
    NamedTensorView view;
    view.name = valueName;
    view.elementType = TensorElementType::Float32;
    view.shape = {3};
    view.payload = ndn::span<const std::uint8_t>(payload.data(), payload.size());
    TrainingObjectAdmission admission;
    admission.facts = facts;
    admission.tensors = {view};
    const std::vector<TrainingObjectAdmission> admissions{admission};
    BOOST_CHECK_EQUAL(rejectionOf([&] {
      trainingValueContributions(admissions, valueName);
    }), "training contribution has no admitted float32 values");
  }

  // A non-finite value is refused before any sum can consume it.
  {
    const std::vector<float> poisoned{0.5f, std::numeric_limits<float>::quiet_NaN(), 2.0f, 3.75f};
    auto facts = gradientFacts(0);
    facts.bucketDigest = trainingValueDigest(poisoned);
    const auto bundle = encodeTrainingObject(bundleName, facts, poisoned);
    const std::vector<TrainingObjectAdmission> admissions{
      admitTrainingObject(bundle, "GRADIENT")};
    BOOST_CHECK_EQUAL(rejectionOf([&] {
      trainingValueContributions(admissions, valueName);
    }), "training contribution holds a non-finite value");
  }
  {
    const std::vector<float> poisoned{0.5f, -1.25f, std::numeric_limits<float>::infinity(), 3.75f};
    auto facts = gradientFacts(0);
    facts.bucketDigest = trainingValueDigest(poisoned);
    const auto bundle = encodeTrainingObject(bundleName, facts, poisoned);
    const std::vector<TrainingObjectAdmission> admissions{
      admitTrainingObject(bundle, "GRADIENT")};
    BOOST_CHECK_EQUAL(rejectionOf([&] {
      trainingValueContributions(admissions, valueName);
    }), "training contribution holds a non-finite value");
  }

  // The finite object of the same shape is admitted and selected.
  {
    const std::vector<float> values{0.5f, -1.25f, 2.0f, 3.75f};
    const auto bundle = encodeTrainingObject(bundleName, gradientFacts(0), values);
    const std::vector<TrainingObjectAdmission> admissions{
      admitTrainingObject(bundle, "GRADIENT")};
    const auto contributions = trainingValueContributions(admissions, valueName);
    BOOST_REQUIRE_EQUAL(contributions.size(), 1U);
    BOOST_CHECK(floatsOf(contributions.front().front()) == values);
  }
}

// ---------------------------------------------------------------------------
// 6. Contribution identity across the buckets of one writer
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(ContributionDigestIsSharedAcrossBucketsWhileBucketDigestsDiffer)
{
  const std::string bundleName = OBJECT_NAME;
  const std::vector<float> bucket0Values{0.5f, -1.25f, 2.0f, 3.75f};
  const std::vector<float> bucket1Values{1.5f, 0.25f, -2.0f, 0.75f};
  const std::vector<float> otherWriterValues{-0.5f, 1.25f, 0.0f, -3.75f};

  auto bucket0 = gradientFacts(0);
  bucket0.elementOffset = 0;
  bucket0.bucketDigest = trainingValueDigest(bucket0Values);
  auto bucket1 = gradientFacts(1);
  bucket1.elementOffset = 4;
  bucket1.bucketDigest = trainingValueDigest(bucket1Values);
  auto other = gradientFacts(0, "trainer-2");
  other.bucketDigest = trainingValueDigest(otherWriterValues);

  const auto bucket0Bundle = encodeTrainingObject(bundleName, bucket0, bucket0Values);
  const auto bucket1Bundle = encodeTrainingObject(bundleName, bucket1, bucket1Values);
  const auto otherBundle = encodeTrainingObject(bundleName, other, otherWriterValues);

  const auto admittedBucket0 = admitTrainingObject(bucket0Bundle, "GRADIENT");
  const auto admittedBucket1 = admitTrainingObject(bucket1Bundle, "GRADIENT");
  const auto admittedOther = admitTrainingObject(otherBundle, "GRADIENT");

  // One logical source publication per writer per bucket: the two buckets of
  // one writer carry the same contribution digest and different bucket digests.
  BOOST_CHECK_EQUAL(admittedBucket0.facts.contributionDigest,
                    admittedBucket1.facts.contributionDigest);
  BOOST_CHECK(admittedBucket0.facts.bucketDigest != admittedBucket1.facts.bucketDigest);
  BOOST_CHECK_EQUAL(admittedBucket0.facts.bucketDigest, trainingValueDigest(bucket0Values));
  BOOST_CHECK_EQUAL(admittedBucket1.facts.bucketDigest, trainingValueDigest(bucket1Values));
  BOOST_CHECK_EQUAL(admittedBucket0.facts.bucket, 0U);
  BOOST_CHECK_EQUAL(admittedBucket1.facts.bucket, 1U);
  BOOST_CHECK_EQUAL(admittedBucket0.facts.elementOffset, 0U);
  BOOST_CHECK_EQUAL(admittedBucket1.facts.elementOffset, 4U);
  BOOST_CHECK_EQUAL(admittedBucket0.facts.elementCount, 4U);
  BOOST_CHECK_EQUAL(admittedBucket1.facts.elementCount, 4U);

  // The bucket digest really covers this bucket's payload bytes.
  BOOST_CHECK_EQUAL(admittedBucket0.facts.bucketDigest,
                    sha256TensorBytesView(valueViewOf(admittedBucket0, bundleName).payload));
  BOOST_CHECK_EQUAL(admittedBucket1.facts.bucketDigest,
                    sha256TensorBytesView(valueViewOf(admittedBucket1, bundleName).payload));

  // Another writer is another contribution.
  BOOST_CHECK(admittedOther.facts.contributionDigest !=
              admittedBucket0.facts.contributionDigest);

  // A consumer adds a writer's counts exactly once across its buckets: the
  // contribution digest identifies the writer's single contribution, so its
  // valid samples are counted once and not once per bucket.
  const std::vector<TrainingObjectAdmission> admissions{admittedBucket0, admittedBucket1,
                                                        admittedOther};
  std::map<std::string, std::uint64_t> countsByContribution;
  std::set<std::string> bucketDigests;
  for (const auto& admission : admissions) {
    countsByContribution.emplace(admission.facts.contributionDigest,
                                 admission.facts.validSamples);
    bucketDigests.insert(admission.facts.bucketDigest);
  }
  BOOST_CHECK_EQUAL(countsByContribution.size(), 2U);
  BOOST_CHECK_EQUAL(bucketDigests.size(), 3U);
  std::uint64_t totalValidSamples = 0;
  for (const auto& entry : countsByContribution)
    totalValidSamples += entry.second;
  BOOST_CHECK_EQUAL(totalValidSamples, 16U);
  BOOST_CHECK_EQUAL(admittedBucket0.facts.validSamples, 8U);
  BOOST_CHECK_EQUAL(admittedBucket1.facts.validSamples, 8U);
  BOOST_CHECK_EQUAL(admittedOther.facts.validSamples, 8U);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
