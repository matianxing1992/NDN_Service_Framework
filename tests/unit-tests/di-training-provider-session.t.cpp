// Spec 294 T003: Provider-side training session owner.
//
// The cases drive the Provider-local admission boundaries added in T003: the
// encoded program material and its reconstruction against a sealed role
// binding, the directory-backed shard source that verifies the shard version,
// the declared widths and the full-shard digest before any reader exists, the
// local grant gate of makeNativeTrainingShardSource and the sealed-binding
// admission of makeNativeTrainingSessionRunner.  No case reads a sample before
// its boundary is admitted, and every rejection is asserted as a specific
// std::invalid_argument / std::out_of_range / std::logic_error.

#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program-material.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"
#include "tests/fixtures/spec294/training-plan-fixture.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

namespace ndnsf::di::test {
namespace {

using namespace ndnsf::di::training_fixture;

/** Fixed graph row capacity of every program this suite seals. */
constexpr std::uint64_t SAMPLE_CAPACITY = 64;
/** Rows one synchronous-DP global step reads from the sealed step table. */
constexpr std::uint64_t SAMPLES_PER_STEP = 64;
/** Current attempt every admitted role is bound to. */
constexpr std::uint64_t ATTEMPT_EPOCH = 1;
/** Byte bound of one admitted shard file. */
constexpr std::uint64_t MAX_SHARD_BYTES = 1ULL << 20;
/** Sample bound of one admitted shard file. */
constexpr std::uint64_t MAX_SHARD_SAMPLES = 128;

// ---------------------------------------------------------------------------
// Fixture-owned temporary directory
// ---------------------------------------------------------------------------

/** Scoped temporary directory; never writes into the checkout. */
class TempDirectory
{
public:
  TempDirectory()
  {
    auto pattern = (std::filesystem::temp_directory_path() /
                    "ndnsf-spec294-provider-session-XXXXXX").string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    if (::mkdtemp(buffer.data()) == nullptr)
      throw std::runtime_error("could not create the provider session fixture directory");
    m_root = std::filesystem::path(buffer.data());
  }

  ~TempDirectory()
  {
    std::error_code error;
    std::filesystem::remove_all(m_root, error);
  }

  TempDirectory(const TempDirectory&) = delete;
  TempDirectory& operator=(const TempDirectory&) = delete;

  const std::filesystem::path& root() const noexcept { return m_root; }

private:
  std::filesystem::path m_root;
};

// ---------------------------------------------------------------------------
// Small assertion helpers
// ---------------------------------------------------------------------------

/** Message of the rejection `call` produced, or an empty string when it passed. */
std::string
rejectionOf(const std::function<void()>& call)
{
  try {
    call();
  }
  catch (const std::exception& error) {
    return error.what();
  }
  return {};
}

bool
contains(const std::string& text, const std::string& part)
{
  return text.find(part) != std::string::npos;
}

void
writeFile(const std::filesystem::path& path, const std::string& bytes)
{
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!output)
    throw std::runtime_error("could not write the provider session fixture file");
}

// ---------------------------------------------------------------------------
// Layouts and programs owned by this suite
// ---------------------------------------------------------------------------

/** Full-parameter layout: one trainable scalar per parameter. */
TrainingLayout
scalarLayout(std::size_t parameterCount)
{
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {64, 1}}, {"Y", "float32", {64, 1}},
                   {"mask", "float32", {64, 1}}};
  layout.lossOutput = "lossSum";
  layout.outputNames.push_back("lossSum");
  for (std::size_t index = 0; index < parameterCount; ++index) {
    TrainingParameterPort port;
    port.name = "w" + std::to_string(index);
    port.gradientOutput = "grad_" + port.name;
    port.dtype = "float32";
    port.shape = {1};
    port.offset = index;
    layout.parameters.push_back(port);
    layout.outputNames.push_back(port.gradientOutput);
  }
  layout.predictionInputs = {{"X", "float32", {64, 1}}};
  layout.predictionOutputNames = {"pred"};
  layout.sampleCapacity = SAMPLE_CAPACITY;
  layout.validate();
  return layout;
}

/** LoRA layout: an A factor [rank, in] and a B factor [out, rank] of one
 *  frozen layer, so the material must carry the LoRA metadata and the frozen
 *  initializer names. */
TrainingLayout
loraLayout()
{
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {64, 4}}, {"Y", "float32", {64, 1}},
                   {"mask", "float32", {64, 1}}};
  layout.lossOutput = "lossSum";
  layout.outputNames.push_back("lossSum");

  TrainingParameterPort factorA;
  factorA.name = "loraA";
  factorA.gradientOutput = "grad_loraA";
  factorA.dtype = "float32";
  factorA.shape = {2, 4};
  factorA.offset = 0;
  factorA.frozenLayer = "attn.q.weight";
  factorA.loraLayer = "attn.q";
  factorA.loraFactor = "A";
  factorA.loraRank = 2;
  factorA.loraAlpha = 4.0;
  layout.parameters.push_back(factorA);
  layout.outputNames.push_back(factorA.gradientOutput);

  TrainingParameterPort factorB;
  factorB.name = "loraB";
  factorB.gradientOutput = "grad_loraB";
  factorB.dtype = "float32";
  factorB.shape = {4, 2};
  factorB.offset = 8;
  factorB.frozenLayer = "attn.q.weight";
  factorB.loraLayer = "attn.q";
  factorB.loraFactor = "B";
  factorB.loraRank = 2;
  factorB.loraAlpha = 4.0;
  layout.parameters.push_back(factorB);
  layout.outputNames.push_back(factorB.gradientOutput);

  layout.predictionInputs = {{"X", "float32", {64, 4}}};
  layout.predictionOutputNames = {"pred"};
  layout.frozenInitializers = {"attn.q.weight"};
  layout.sampleCapacity = SAMPLE_CAPACITY;
  layout.validate();
  return layout;
}

TrainingProgram
scalarProgram(std::size_t parameterCount, float initialValue, const std::string& stem)
{
  return TrainingProgram("train-" + stem, "predict-" + stem, scalarLayout(parameterCount),
                         std::vector<std::vector<float>>(parameterCount,
                                                         std::vector<float>{initialValue}),
                         nativePlanningDigest(stem + "-frozen-base"));
}

TrainingProgram
loraProgram()
{
  return TrainingProgram("train-lora", "predict-lora", loraLayout(),
                         std::vector<std::vector<float>>{
                           std::vector<float>(8, 0.25f), std::vector<float>(8, 0.5f)},
                         nativePlanningDigest("spec294-provider-lora-frozen-base"));
}

// ---------------------------------------------------------------------------
// Provider-local shard documents
// ---------------------------------------------------------------------------

/** One Provider-local shard exactly as the directory source stores it. */
struct ShardDocument
{
  std::string id = "shard-0";
  std::string version = "v1";
  std::uint64_t featureWidth = 1;
  std::uint64_t labelWidth = 1;
  std::vector<TrainingSample> samples;
};

/** Canonical wire of one shard document, built independently of the source. */
std::string
shardWire(const ShardDocument& shard)
{
  NativeJson rows = NativeJson::array();
  for (const auto& sample : shard.samples) {
    NativeJson features = NativeJson::array();
    for (const auto value : sample.features)
      features.push_back(static_cast<double>(value));
    NativeJson labels = NativeJson::array();
    for (const auto value : sample.labels)
      labels.push_back(static_cast<double>(value));
    rows.push_back(NativeJson{{"features", std::move(features)}, {"labels", std::move(labels)}});
  }
  return nativeCanonicalJson(NativeJson{
    {"schema", TRAINING_PROVIDER_SHARD_SCHEMA_V1},
    {"id", shard.id},
    {"version", shard.version},
    {"feature_width", shard.featureWidth},
    {"label_width", shard.labelWidth},
    {"samples", std::move(rows)}});
}

/** Content digest of one shard document as the admitted identity carries it. */
std::string
shardDigestOf(const std::string& wire)
{
  return nativePlanningDigest(nativeCanonicalJson(nativeParseJson(wire)));
}

std::vector<TrainingSample>
deterministicSamples(std::size_t count)
{
  std::vector<TrainingSample> samples;
  samples.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    const auto feature = 1.0f + 0.5f * static_cast<float>(index % 4);
    samples.push_back(TrainingSample{{feature}, {2.0f * feature}});
  }
  return samples;
}

/** Write `<root>/<id>/<version>.shard` and return its admitted identity. */
NativeTrainingShardIdentityV1
writeShard(const std::filesystem::path& root, const ShardDocument& shard)
{
  const auto wire = shardWire(shard);
  writeFile(root / shard.id / (shard.version + ".shard"), wire);
  return NativeTrainingShardIdentityV1{shard.id, shard.version, shardDigestOf(wire)};
}

NativeTrainingGeometryV1
shardGeometry()
{
  NativeTrainingGeometryV1 geometry;
  geometry.parameterCount = 1;
  geometry.sampleCapacity = SAMPLE_CAPACITY;
  geometry.featureWidth = 1;
  geometry.labelWidth = 1;
  geometry.validate();
  return geometry;
}

NativeTrainingDirectoryShardSource::Limits
shardLimits()
{
  NativeTrainingDirectoryShardSource::Limits limits;
  limits.maxSamples = MAX_SHARD_SAMPLES;
  limits.maxShardBytes = MAX_SHARD_BYTES;
  return limits;
}

std::shared_ptr<NativeTrainingDirectoryShardSource>
makeSource(const std::filesystem::path& root,
           const std::vector<NativeTrainingShardIdentityV1>& authorized)
{
  return std::make_shared<NativeTrainingDirectoryShardSource>(root, authorized,
                                                              shardGeometry(), shardLimits());
}

constexpr NativeTrainingGeometryV1 COMPACT_GEOMETRY{1, SAMPLE_CAPACITY, 2, 1};

/** Literal little-endian samples, independent of the shard encoder and host byte order. */
std::vector<NamedTensor>
compactShardTensors()
{
  return {
    {"ndnsf-di-training-shard-f32le-v2/s-1/batch_7/features", TensorElementType::Float32, {2, 2},
     {0, 0, 0x80, 0x3f, 0, 0, 0, 0x80, 0, 0, 0x20, 0xc0, 0, 0, 0, 0x3f}},
    {"ndnsf-di-training-shard-f32le-v2/s-1/batch_7/labels", TensorElementType::Float32, {2, 1},
     {0, 0, 0x40, 0x40, 0, 0, 0x80, 0xbf}}
  };
}

// ---------------------------------------------------------------------------
// Counting shard source: proves a rejection happened before any shard load
// ---------------------------------------------------------------------------

class CountingShardSource final : public NativeTrainingShardSource
{
public:
  explicit CountingShardSource(std::shared_ptr<NativeTrainingShardSource> inner)
    : m_inner(std::move(inner))
  {
  }

  NativeTrainingShardLoad
  load(const NativeTrainingShardIdentityV1& shard) const override
  {
    ++m_loads;
    return m_inner->load(shard);
  }

  unsigned
  loads() const noexcept
  {
    return m_loads.load();
  }

private:
  std::shared_ptr<NativeTrainingShardSource> m_inner;
  mutable std::atomic<unsigned> m_loads{0};
};

// ---------------------------------------------------------------------------
// Prepared training-graph runner stand-in
// ---------------------------------------------------------------------------

/** Prepared training-graph runner of the admitted role.  The admission
 *  boundaries of this suite never execute the graph, so the runner only has to
 *  exist; an ordinary run() must never be reached through it. */
class PreparedTrainingRunner final : public NativeModelRunner
{
public:
  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext&) override
  {
    throw std::logic_error("the prepared training runner must not run an ordinary role");
  }
};

// ---------------------------------------------------------------------------
// Sealed plan, binding, grant and role admission
// ---------------------------------------------------------------------------

/** One synchronous-DP spec whose single role owns exactly `steps` step ranges
 *  over the admitted shard digest. */
TrainingSpec
sealedSpec(std::uint64_t steps, const std::string& shardDigest)
{
  auto spec = makeSyncDpSpec(1, steps, 1);
  for (auto& role : spec.roles)
    role.shard.digest = shardDigest;
  for (auto& step : spec.steps)
    for (auto& range : step.ranges)
      range.range.digest = shardDigest;
  return spec;
}

struct SealedRole
{
  TrainingProgram program;
  std::shared_ptr<const NativeTrainingPlanV1> plan;
  NativeTrainingRoleBindingV1 binding;
  std::string material;
};

/** Build the program and the sealed plan that agrees with it. */
SealedRole
sealRole(const TrainingProgram& program, const TrainingSpec& spec, const std::string& stem)
{
  SealedRole result;
  result.program = program;
  const auto geometry = nativeTrainingGeometryFromLayout(program.layout());
  const auto plan = buildNativeTrainingPlanV1(spec, geometry, program.digest(),
    program.layoutDigest(), program.initializerDigest(), program.frozenBaseDigest(),
    nativePlanningDigest(stem + "-source"), nativePlanningDigest(stem + "-graph"),
    makeParameterByteSizes(geometry.parameterCount));
  result.plan = std::make_shared<const NativeTrainingPlanV1>(plan);
  result.binding = nativeTrainingRoleBindingFor(*result.plan, 0);
  result.material = encodeTrainingProgramMaterial(program);
  return result;
}

NativeTrainingOfferGrantV1
localGrant(const NativeTrainingRoleBindingV1& binding,
           const std::vector<NativeTrainingShardIdentityV1>& shards)
{
  NativeTrainingOfferGrantV1 grant;
  grant.requesterIdentity = "/spec294/requester";
  grant.programDigest = binding.programDigest;
  grant.trainingSourceDigest = binding.trainingSourceDigest;
  grant.trainingGraphDigest = binding.trainingGraphDigest;
  grant.shards = shards;
  grant.updateReceivers = {"/spec294/provider"};
  grant.validate();
  return grant;
}

NativeTrainingProviderConfig
providerConfig(const std::filesystem::path& root,
               const std::vector<NativeTrainingOfferGrantV1>& grants)
{
  NativeTrainingProviderConfig config;
  config.shardRoot = root;
  config.shardPermissions = grants;
  config.maxShardSamples = MAX_SHARD_SAMPLES;
  config.maxShardBytes = MAX_SHARD_BYTES;
  config.maxProgramMaterialBytes = 1ULL << 20;
  return config;
}

NativeTrainingRoleAdmission
roleAdmission(const SealedRole& sealed, const std::string& role,
              std::shared_ptr<NativeTrainingShardSource> shards)
{
  NativeTrainingRoleAdmission admission;
  admission.plan = sealed.plan;
  admission.binding = sealed.binding;
  admission.role = role;
  admission.requestId = "/spec294/provider-session/request";
  admission.attemptEpoch = ATTEMPT_EPOCH;
  admission.adapterId = "onnxruntime-cpu";
  admission.programMaterial = sealed.material;
  admission.trainingRunner = std::make_shared<PreparedTrainingRunner>();
  admission.shards = std::move(shards);
  return admission;
}

/** One fully prepared Provider-side role: shard on disk, sealed plan, binding,
 *  material, local grant and the shard source the grant permits. */
struct ProviderHarness
{
  std::filesystem::path root;
  NativeTrainingShardIdentityV1 shard;
  SealedRole sealed;
  std::shared_ptr<NativeTrainingDirectoryShardSource> source;
};

ProviderHarness
makeProviderHarness(const TempDirectory& fixture, const std::string& stem,
                    std::size_t sampleCount, std::uint64_t steps = 1)
{
  ProviderHarness harness;
  harness.root = fixture.root() / stem;
  std::filesystem::create_directories(harness.root);

  ShardDocument document;
  document.samples = deterministicSamples(sampleCount);
  harness.shard = writeShard(harness.root, document);

  harness.sealed = sealRole(scalarProgram(1, 0.5f, stem),
                            sealedSpec(steps, harness.shard.digest), stem);
  const auto config = providerConfig(harness.root,
                                     {localGrant(harness.sealed.binding, {harness.shard})});
  harness.source = makeNativeTrainingShardSource(config, harness.sealed.binding);
  return harness;
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingProviderSession)

// ---------------------------------------------------------------------------
// Program material
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(ProgramMaterialRoundTripsARealProgram)
{
  const auto program = loraProgram();
  const auto material = encodeTrainingProgramMaterial(program);
  const auto decoded = decodeTrainingProgramMaterial(material);

  BOOST_CHECK_EQUAL(decoded.digest(), program.digest());
  BOOST_CHECK_EQUAL(decoded.layoutDigest(), program.layoutDigest());
  BOOST_CHECK_EQUAL(decoded.initializerDigest(), program.initializerDigest());
  BOOST_CHECK_EQUAL(decoded.frozenBaseDigest(), program.frozenBaseDigest());
  BOOST_CHECK_EQUAL(decoded.trainingModelKey(), "train-lora");
  BOOST_CHECK_EQUAL(decoded.predictionModelKey(), "predict-lora");
  BOOST_CHECK_EQUAL(decoded.canonicalJson(), program.canonicalJson());

  // The LoRA metadata and the frozen initializers must survive the round trip.
  BOOST_REQUIRE_EQUAL(decoded.layout().parameters.size(), 2U);
  const auto& factorA = decoded.layout().parameters.front();
  BOOST_CHECK_EQUAL(factorA.name, "loraA");
  BOOST_CHECK_EQUAL(factorA.frozenLayer, "attn.q.weight");
  BOOST_CHECK_EQUAL(factorA.loraLayer, "attn.q");
  BOOST_CHECK_EQUAL(factorA.loraFactor, "A");
  BOOST_CHECK_EQUAL(factorA.loraRank, 2U);
  BOOST_CHECK_EQUAL(factorA.loraAlpha, 4.0);
  BOOST_CHECK_EQUAL(factorA.offset, 0U);
  const auto& factorB = decoded.layout().parameters.back();
  BOOST_CHECK_EQUAL(factorB.loraFactor, "B");
  BOOST_CHECK_EQUAL(factorB.offset, 8U);
  BOOST_REQUIRE_EQUAL(decoded.layout().frozenInitializers.size(), 1U);
  BOOST_CHECK_EQUAL(decoded.layout().frozenInitializers.front(), "attn.q.weight");
  BOOST_CHECK_EQUAL(decoded.layout().sampleCapacity, SAMPLE_CAPACITY);

  // The immutable initial values must survive the round trip exactly.
  BOOST_REQUIRE_EQUAL(decoded.initialValues().size(), 2U);
  BOOST_CHECK_EQUAL(decoded.initialValues().front().size(), 8U);
  BOOST_CHECK_EQUAL(decoded.initialValues().front().front(), 0.25f);
  BOOST_CHECK_EQUAL(decoded.initialValues().back().front(), 0.5f);

  // The material itself is canonical and self-describing.
  const auto root = nativeParseJson(material);
  BOOST_CHECK_EQUAL(root.at("schema").get<std::string>(), TRAINING_PROGRAM_MATERIAL_SCHEMA_V1);
  BOOST_CHECK_EQUAL(root.at("program_digest").get<std::string>(), program.digest());
  BOOST_CHECK_EQUAL(nativeCanonicalJson(root), material);
}

BOOST_AUTO_TEST_CASE(ProgramMaterialRejectsAWrongSchema)
{
  const auto material = encodeTrainingProgramMaterial(scalarProgram(1, 0.5f, "schema"));
  auto root = nativeParseJson(material);
  root["schema"] = "ndnsf-di-training-program-material-v2";
  const auto tampered = nativeCanonicalJson(root);
  BOOST_CHECK(tampered != material);
  const auto message = rejectionOf([&tampered] { decodeTrainingProgramMaterial(tampered); });
  BOOST_CHECK(contains(message, "schema"));
}

BOOST_AUTO_TEST_CASE(ProgramMaterialRejectsAMissingOrExtraKey)
{
  const auto material = encodeTrainingProgramMaterial(scalarProgram(1, 0.5f, "cover"));

  auto missing = nativeParseJson(material);
  missing.erase("initializer_digest");
  const auto missingWire = nativeCanonicalJson(missing);
  const auto missingMessage = rejectionOf([&missingWire] {
    decodeTrainingProgramMaterial(missingWire);
  });
  BOOST_CHECK(contains(missingMessage, "cover"));

  auto extra = nativeParseJson(material);
  extra["unexpected"] = 1;
  const auto extraWire = nativeCanonicalJson(extra);
  const auto extraMessage = rejectionOf([&extraWire] {
    decodeTrainingProgramMaterial(extraWire);
  });
  BOOST_CHECK(contains(extraMessage, "cover"));
}

BOOST_AUTO_TEST_CASE(ProgramMaterialRejectsNonCanonicalBytes)
{
  const auto material = encodeTrainingProgramMaterial(scalarProgram(1, 0.5f, "canonical"));
  // The same document with one trailing blank and with one leading newline is
  // still valid JSON but is not the canonical encoding.
  const auto trailing = material + " ";
  const auto leading = "\n" + material;
  BOOST_CHECK(contains(rejectionOf([&trailing] { decodeTrainingProgramMaterial(trailing); }),
                       "canonical"));
  BOOST_CHECK(contains(rejectionOf([&leading] { decodeTrainingProgramMaterial(leading); }),
                       "canonical"));
}

BOOST_AUTO_TEST_CASE(ProgramMaterialRejectsATamperedDigest)
{
  const auto material = encodeTrainingProgramMaterial(scalarProgram(1, 0.5f, "digest"));
  auto root = nativeParseJson(material);
  root["program_digest"] = nativePlanningDigest("spec294-provider-other-program");
  const auto tampered = nativeCanonicalJson(root);
  const auto message = rejectionOf([&tampered] { decodeTrainingProgramMaterial(tampered); });
  BOOST_CHECK(contains(message, "program digest"));

  auto layout = nativeParseJson(material);
  layout["layout_digest"] = nativePlanningDigest("spec294-provider-other-layout");
  const auto layoutWire = nativeCanonicalJson(layout);
  BOOST_CHECK(contains(rejectionOf([&layoutWire] { decodeTrainingProgramMaterial(layoutWire); }),
                       "layout digest"));

  auto initializer = nativeParseJson(material);
  initializer["initializer_digest"] = nativePlanningDigest("spec294-provider-other-initializer");
  const auto initializerWire = nativeCanonicalJson(initializer);
  BOOST_CHECK(contains(
    rejectionOf([&initializerWire] { decodeTrainingProgramMaterial(initializerWire); }),
    "initializer digest"));
}

BOOST_AUTO_TEST_CASE(ReconstructAcceptsMaterialThatMatchesTheSealedBinding)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "reconstruct-ok", 64);
  const auto program = reconstructTrainingProgram(harness.sealed.material,
                                                  harness.sealed.binding);
  BOOST_CHECK_EQUAL(program.digest(), harness.sealed.binding.programDigest);
  BOOST_CHECK_EQUAL(program.layoutDigest(), harness.sealed.binding.layoutDigest);
  BOOST_CHECK_EQUAL(program.initializerDigest(), harness.sealed.binding.initializerDigest);
  BOOST_CHECK_EQUAL(program.layout().sampleCapacity, harness.sealed.binding.geometry.sampleCapacity);
}

BOOST_AUTO_TEST_CASE(ReconstructRejectsMaterialThatDiffersFromTheSealedBinding)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "reconstruct-reject", 64);
  const auto& binding = harness.sealed.binding;

  auto otherProgram = binding;
  otherProgram.programDigest = nativePlanningDigest("spec294-provider-foreign-program");
  BOOST_CHECK(contains(
    rejectionOf([&] { reconstructTrainingProgram(harness.sealed.material, otherProgram); }),
    "program digest"));

  auto otherLayout = binding;
  otherLayout.layoutDigest = nativePlanningDigest("spec294-provider-foreign-layout");
  BOOST_CHECK(contains(
    rejectionOf([&] { reconstructTrainingProgram(harness.sealed.material, otherLayout); }),
    "layout digest"));

  auto otherInitializer = binding;
  otherInitializer.initializerDigest = nativePlanningDigest("spec294-provider-foreign-initializer");
  BOOST_CHECK(contains(
    rejectionOf([&] { reconstructTrainingProgram(harness.sealed.material, otherInitializer); }),
    "initializer digest"));

  auto otherGeometry = binding;
  otherGeometry.geometry.sampleCapacity = binding.geometry.sampleCapacity * 2;
  BOOST_CHECK(contains(
    rejectionOf([&] { reconstructTrainingProgram(harness.sealed.material, otherGeometry); }),
    "geometry"));

  // A material of a different program must not be admitted against this binding.
  const auto foreign = encodeTrainingProgramMaterial(scalarProgram(1, 0.75f, "foreign"));
  BOOST_CHECK(contains(rejectionOf([&] { reconstructTrainingProgram(foreign, binding); }),
                       "program digest"));
}

// ---------------------------------------------------------------------------
// Directory shard source
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(AuthorizedShardLoadsWithItsVerifiedVersionAndDigest)
{
  const TempDirectory fixture;
  ShardDocument document;
  document.samples = deterministicSamples(8);
  const auto identity = writeShard(fixture.root(), document);
  const auto source = makeSource(fixture.root(), {identity});

  const auto load = source->load(identity);
  BOOST_REQUIRE(load.reader.has_value());
  BOOST_CHECK(!load.pending.valid());
  BOOST_CHECK_EQUAL(load.reader->version(), identity.version);
  BOOST_CHECK_EQUAL(load.reader->digest(), identity.digest);
  BOOST_CHECK_EQUAL(load.reader->sampleCount(), 8U);
  BOOST_CHECK_EQUAL(load.reader->featureWidth(), 1U);
  BOOST_CHECK_EQUAL(load.reader->labelWidth(), 1U);
  BOOST_CHECK_EQUAL(load.reader->sampleCapacity(), SAMPLE_CAPACITY);

  // The reader serves exactly the samples the document carries.
  const auto batch = load.reader->read(0, 2, identity.version, identity.digest);
  BOOST_CHECK_EQUAL(batch.validSamples, 2U);
  BOOST_CHECK_EQUAL(batch.rows, SAMPLE_CAPACITY);
  BOOST_CHECK_EQUAL(batch.features.front(), 1.0f);
  BOOST_CHECK_EQUAL(batch.labels.front(), 2.0f);
  BOOST_CHECK_EQUAL(batch.features[1], 1.5f);
  BOOST_CHECK_EQUAL(batch.mask[0], 1.0f);
  BOOST_CHECK_EQUAL(batch.mask[2], 0.0f);

  // The reader itself still refuses a read bound to another admitted identity.
  BOOST_CHECK_THROW(load.reader->read(0, 2, "v2", identity.digest), std::invalid_argument);
  BOOST_CHECK_THROW(load.reader->read(0, 2, identity.version,
                                      nativePlanningDigest("other")), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(RepeatedLoadsRespectIdentityAdmissionAndReaderLifetime)
{
  const TempDirectory fixture;
  ShardDocument first;
  first.samples = deterministicSamples(4);
  auto second = first;
  second.id = "shard-1";
  second.samples[0].features[0] = 7.0f;
  const auto a = writeShard(fixture.root(), first);
  const auto b = writeShard(fixture.root(), second);
  auto alias = a;
  alias.id = "shard-alias";
  writeFile(fixture.root() / alias.id / "v1.shard", shardWire(first));
  auto source = makeSource(fixture.root(), {a, alias, b});
  const auto original = source->load(a);
  BOOST_REQUIRE(original.reader.has_value());
  const auto gate = source->openAdmission(a.id);
  BOOST_CHECK(!source->load(a).reader);
  gate->settle();
  const auto again = source->load(a);
  BOOST_REQUIRE(again.reader.has_value());
  BOOST_CHECK_EQUAL(again.reader->read(1, 1).features[0], 1.5f);
  BOOST_CHECK_THROW(source->load(alias), std::invalid_argument);
  const auto other = source->load(b);
  BOOST_REQUIRE(other.reader.has_value());
  BOOST_CHECK_EQUAL(other.reader->read(0, 1).features[0], 7.0f);
  source.reset();
  BOOST_CHECK_EQUAL(original.reader->read(0, 1).features[0], 1.0f);
}

BOOST_AUTO_TEST_CASE(NoncanonicalJsonStillRequiresTheCanonicalDigest)
{
  const TempDirectory fixture;
  ShardDocument document;
  document.samples = deterministicSamples(2);
  const auto identity = writeShard(fixture.root(), document);
  const auto wire = shardWire(document) + "\n";
  writeFile(fixture.root() / identity.id / "v1.shard", wire);
  auto raw = identity;
  raw.digest = nativePlanningDigest(wire);
  const auto source = makeSource(fixture.root(), {identity, raw});
  BOOST_CHECK_THROW(source->load(raw), std::invalid_argument);
  const auto load = source->load(identity);
  BOOST_REQUIRE(load.reader.has_value());
  BOOST_CHECK_EQUAL(load.reader->read(1, 1).features.front(), 1.5f);
}

BOOST_AUTO_TEST_CASE(CompactShardRechecksCurrentBytesBeforeReusingTheReader)
{
  const TempDirectory fixture;
  const std::vector<float> features{1.0f, -0.0f, -2.5f, 0.5f};
  const std::vector<float> labels{3.0f, -1.0f};
  const auto wire = encodeTrainingShardV2("s-1", "batch_7", COMPACT_GEOMETRY, features, labels);
  BOOST_REQUIRE(wire == encodeTensorBundle(compactShardTensors()));
  const NativeTrainingShardIdentityV1 identity{
    "s-1", "batch_7", nativePlanningDigest(wire.data(), wire.size())};
  const auto path = fixture.root() / identity.id / "batch_7.shard";
  const std::string original(wire.begin(), wire.end());
  writeFile(path, original);
  NativeTrainingDirectoryShardSource source(fixture.root(), {identity}, COMPACT_GEOMETRY,
                                             shardLimits());
  const auto statistics = std::make_shared<NativeWorkStatistics>();
  const auto checkPhases = [&] (std::uint64_t reads) {
    const auto work = statistics->snapshot();
    BOOST_CHECK(work.complete);
    BOOST_CHECK_EQUAL(work.activeSpans, 0U);
    BOOST_CHECK_EQUAL(work.phases.at("training-shard-read").calls, reads);
    for (const auto* phase : {"training-shard-parse", "training-shard-canonical",
                              "training-shard-rows"})
      BOOST_CHECK_EQUAL(work.phases.at(phase).calls, 1U);
  };
  const auto first = source.loadObserved(identity, statistics);
  BOOST_REQUIRE(first.reader.has_value());
  const auto batch = first.reader->read(0, 2, identity.version, identity.digest);
  BOOST_CHECK_EQUAL_COLLECTIONS(features.begin(), features.end(), batch.features.begin(),
                                batch.features.begin() + features.size());
  BOOST_CHECK(std::signbit(batch.features.at(1)));
  BOOST_CHECK_EQUAL_COLLECTIONS(labels.begin(), labels.end(), batch.labels.begin(),
                                batch.labels.begin() + labels.size());
  BOOST_CHECK_EQUAL(batch.mask.at(2), 0.0f);
  checkPhases(1);

  // Neither a cache hit nor a pending admission authorizes a different digest.
  const auto gate = source.openAdmission(identity.id);
  auto other = identity;
  other.digest = nativePlanningDigest("unauthorized");
  BOOST_CHECK_THROW(source.loadObserved(other, statistics), std::invalid_argument);
  const auto pending = source.loadObserved(identity, statistics);
  BOOST_CHECK(!pending.reader && pending.pending.valid());
  checkPhases(1);
  gate->settle();
  BOOST_REQUIRE(source.loadObserved(identity, statistics).reader.has_value());
  checkPhases(2);

  // Change only the final label. The original digest must fail before decoding.
  auto changed = original;
  changed.back() ^= 1;
  writeFile(path, changed);
  BOOST_CHECK_THROW(source.loadObserved(identity, statistics), std::invalid_argument);
  checkPhases(3);
  writeFile(path, original);
  const auto restored = source.load(identity);
  BOOST_REQUIRE(restored.reader.has_value());
  BOOST_CHECK_EQUAL(restored.reader->read(1, 1).labels.front(), -1.0f);
}

BOOST_AUTO_TEST_CASE(CompactShardCacheVerifiesFullBlocksAndThePartialTail)
{
  const TempDirectory fixture;
  constexpr std::size_t BLOCK_BYTES = 64 * 1024;
  constexpr NativeTrainingGeometryV1 geometry{1, 2, BLOCK_BYTES / sizeof(float), 1};
  const std::vector<float> features(2 * geometry.featureWidth, 1.0f);
  const std::vector<float> labels{3.0f, -1.0f};
  const auto wire = encodeTrainingShardV2("s-1", "v2", geometry, features, labels);
  BOOST_REQUIRE_GT(wire.size(), 2 * BLOCK_BYTES);
  const NativeTrainingShardIdentityV1 identity{
    "s-1", "v2", nativePlanningDigest(wire.data(), wire.size())};
  const auto path = fixture.root() / identity.id / "v2.shard";
  const std::string original(wire.begin(), wire.end());
  writeFile(path, original);
  NativeTrainingDirectoryShardSource source(fixture.root(), {identity}, geometry, shardLimits());
  const auto statistics = std::make_shared<NativeWorkStatistics>();
  BOOST_REQUIRE(source.loadObserved(identity, statistics).reader.has_value());

  const auto reject = [&] (const std::string& bytes) {
    writeFile(path, bytes);
    BOOST_CHECK_THROW(source.loadObserved(identity, statistics), std::invalid_argument);
  };
  for (const auto index : {BLOCK_BYTES - 1, BLOCK_BYTES, original.size() - 1}) {
    auto changed = original;
    changed[index] ^= 1;
    reject(changed);
  }
  reject(original.substr(0, 2 * BLOCK_BYTES));
  reject(original + '\0');

  writeFile(path, original);
  const auto restored = source.loadObserved(identity, statistics);
  BOOST_REQUIRE(restored.reader.has_value());
  BOOST_CHECK_EQUAL(restored.reader->read(1, 1).labels.front(), -1.0f);
  const auto work = statistics->snapshot();
  BOOST_CHECK_EQUAL(work.phases.at("training-shard-read").calls, 7U);
  BOOST_CHECK_EQUAL(work.phases.at("training-shard-parse").calls, 1U);
}

BOOST_AUTO_TEST_CASE(CompactShardRejectsInvalidContentEvenWithMatchingDigest)
{
  const TempDirectory fixture;
  const auto reject = [&] (const std::vector<std::uint8_t>& wire,
                           NativeTrainingDirectoryShardSource::Limits limits = shardLimits()) {
    const NativeTrainingShardIdentityV1 identity{
      "s-1", "batch_7", nativePlanningDigest(wire.data(), wire.size())};
    writeFile(fixture.root() / identity.id / "batch_7.shard",
              std::string(wire.begin(), wire.end()));
    NativeTrainingDirectoryShardSource source(fixture.root(), {identity}, COMPACT_GEOMETRY, limits);
    BOOST_CHECK_THROW(source.load(identity), std::invalid_argument);
  };
  const auto rejectChange = [&] (auto change) {
    auto tensors = compactShardTensors();
    change(tensors);
    reject(encodeTensorBundle(tensors));
  };
  rejectChange([] (auto& t) { std::swap(t[0], t[1]); });
  rejectChange([] (auto& t) { t.pop_back(); });
  rejectChange([] (auto& t) { t.push_back(t.front()); });
  rejectChange([] (auto& t) {
    t[0].name = "ndnsf-di-training-shard-f32le-v2/s-2/batch_7/features";
  });
  rejectChange([] (auto& t) {
    t[1].name = "ndnsf-di-training-shard-f32le-v2/s-1/batch_8/labels";
  });
  rejectChange([] (auto& t) { t[0].elementType = TensorElementType::Int32; });
  rejectChange([] (auto& t) { t[1].shape = {2}; });
  rejectChange([] (auto& t) { t[0].shape = {2, 1}; t[0].payload.resize(8); });
  rejectChange([] (auto& t) { t[1].shape = {1, 1}; t[1].payload.resize(4); });
  rejectChange([] (auto& t) {
    for (auto& field : t) {
      field.shape[0] = 0;
      field.payload.clear();
    }
  });
  for (std::size_t index : {0U, 1U}) {
    rejectChange([index] (auto& t) {
      auto& bytes = t[index].payload;
      bytes[bytes.size() - 2] = index == 0 ? 0x80 : 0xc0;
      bytes.back() = 0x7f; // +Inf in features, NaN in labels.
    });
  }
  auto wire = encodeTensorBundle(compactShardTensors());
  reject(wire, {1, MAX_SHARD_BYTES});
  reject(wire, {MAX_SHARD_SAMPLES, wire.size() - 1});
  auto wrongMagic = wire;
  wrongMagic[7] = '2';
  reject(wrongMagic);
  wire.push_back(0);
  reject(wire);
  wire.resize(wire.size() - 2);
  reject(wire);
}

BOOST_AUTO_TEST_CASE(CompactShardEncoderRejectsInvalidRowsAndUnsafeComponents)
{
  std::vector<float> features{1, 2, 3, 4};
  std::vector<float> labels{1, 0};
  const auto encode = [&] (const std::string& id, const std::string& version) {
    return encodeTrainingShardV2(id, version, COMPACT_GEOMETRY, features, labels);
  };
  BOOST_CHECK_THROW(encode("..", "v1"), std::invalid_argument);
  BOOST_CHECK_THROW(encode("id", "a/b"), std::invalid_argument);
  features.back() = std::numeric_limits<float>::infinity();
  BOOST_CHECK_THROW(encode("id", "v1"), std::invalid_argument);
  features.pop_back();
  BOOST_CHECK_THROW(encode("id", "v1"), std::invalid_argument);
  features.pop_back();
  BOOST_CHECK_THROW(encode("id", "v1"), std::invalid_argument);
  features.clear();
  labels.clear();
  BOOST_CHECK_THROW(encode("id", "v1"), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(UnauthorizedShardIdentityIsRefused)
{
  const TempDirectory fixture;
  ShardDocument document;
  document.samples = deterministicSamples(4);
  const auto identity = writeShard(fixture.root(), document);
  const auto source = makeSource(fixture.root(), {identity});

  NativeTrainingShardIdentityV1 other = identity;
  other.id = "shard-1";
  const auto message = rejectionOf([&] { source->load(other); });
  BOOST_CHECK(contains(message, "not authorized"));

  // A different admitted digest of the same id is not the authorized identity.
  NativeTrainingShardIdentityV1 otherDigest = identity;
  otherDigest.digest = nativePlanningDigest("spec294-provider-other-shard");
  BOOST_CHECK(contains(rejectionOf([&] { source->load(otherDigest); }), "not authorized"));
}

BOOST_AUTO_TEST_CASE(ShardWhoseVersionOrDigestDiffersIsRefused)
{
  const TempDirectory fixture;
  ShardDocument document;
  document.samples = deterministicSamples(4);
  const auto identity = writeShard(fixture.root(), document);

  // A stale shard stored under the admitted version: the file at
  // `<id>/v2.shard` still names v1, so the version is verified before any
  // reader exists.
  const auto staleWire = shardWire(document);
  writeFile(fixture.root() / identity.id / "v2.shard", staleWire);
  const NativeTrainingShardIdentityV1 otherVersion{identity.id, "v2",
                                                   shardDigestOf(staleWire)};
  const auto versionSource = makeSource(fixture.root(), {otherVersion});
  BOOST_CHECK(contains(rejectionOf([&] { versionSource->load(otherVersion); }),
                       "document is invalid"));

  // Same file, another admitted digest: the full-shard digest is verified
  // before any reader exists.
  NativeTrainingShardIdentityV1 otherDigest = identity;
  otherDigest.digest = nativePlanningDigest("spec294-provider-substituted-shard");
  const auto digestSource = makeSource(fixture.root(), {otherDigest});
  BOOST_CHECK(contains(rejectionOf([&] { digestSource->load(otherDigest); }),
                       "digest differs"));
}

BOOST_AUTO_TEST_CASE(TamperedShardFileIsRefused)
{
  const TempDirectory fixture;
  ShardDocument document;
  document.samples = deterministicSamples(4);
  const auto identity = writeShard(fixture.root(), document);
  const auto path = fixture.root() / identity.id / (identity.version + ".shard");
  const auto source = makeSource(fixture.root(), {identity});

  // Each non-overlapping scope consumes one clock tick, including on rejection.
  std::int64_t tick = 0;
  const auto statistics = std::make_shared<NativeWorkStatistics>([&] {
    ++tick;
    return NativeWorkClock{2 * tick, tick};
  });
  const auto checkPhases = [&](std::uint64_t reads, std::uint64_t parses) {
    const auto work = statistics->snapshot();
    BOOST_CHECK_EQUAL(work.activeSpans, 0U);
    BOOST_REQUIRE(work.complete);
    BOOST_REQUIRE_EQUAL(work.phases.size(), 4U);
    std::int64_t previousEnd = -1;
    const auto check = [&](const char* name, std::uint64_t calls) {
      BOOST_TEST_CONTEXT(name) {
        const auto& phase = work.phases.at(name);
        BOOST_CHECK_EQUAL(phase.calls, calls);
        BOOST_CHECK_EQUAL(phase.exclusiveWallNs, 2 * calls);
        BOOST_REQUIRE(phase.exclusiveThreadCpuNs.has_value());
        BOOST_CHECK_EQUAL(*phase.exclusiveThreadCpuNs, calls);
        // Only the first load has one interval per phase.
        if (reads == 1) {
          BOOST_REQUIRE(phase.firstStartedSteadyNs && phase.lastFinishedSteadyNs);
          BOOST_CHECK_GT(*phase.firstStartedSteadyNs, previousEnd);
          previousEnd = *phase.lastFinishedSteadyNs;
        }
      }
    };
    check("training-shard-read", reads);
    check("training-shard-parse", parses);
    check("training-shard-canonical", parses);
    check("training-shard-rows", 1);
  };
  BOOST_REQUIRE(source->loadObserved(identity, statistics).reader.has_value());
  checkPhases(1, 1);
  const auto cached = source->loadObserved(identity, statistics);
  BOOST_REQUIRE(cached.reader.has_value());
  BOOST_CHECK_EQUAL(cached.reader->read(0, 1).features.front(), 1.0f);
  checkPhases(2, 1);

  // A same-size change must invalidate the hit before constructing another reader.
  auto tampered = document;
  tampered.samples.front().features.front() = 9.0f;
  const auto replacement = shardWire(tampered);
  BOOST_REQUIRE_EQUAL(replacement.size(), std::filesystem::file_size(path));
  writeFile(path, replacement);
  const auto mismatch = rejectionOf([&] { source->loadObserved(identity, statistics); });
  BOOST_CHECK(contains(mismatch, "digest differs"));
  checkPhases(3, 2);

  // Bytes that are no longer a shard document at all.
  writeFile(path, "not a shard document");
  const auto broken = rejectionOf([&] { source->load(identity); });
  BOOST_CHECK(!broken.empty());

  // The file is gone.
  std::filesystem::remove(path);
  BOOST_CHECK(contains(rejectionOf([&] { source->load(identity); }), "missing"));
}

BOOST_AUTO_TEST_CASE(ShardPathComponentThatEscapesTheRootIsRefused)
{
  const TempDirectory fixture;
  ShardDocument document;
  document.samples = deterministicSamples(4);
  const auto identity = writeShard(fixture.root(), document);

  // A parent-directory component is not a safe shard identity.
  NativeTrainingShardIdentityV1 parent = identity;
  parent.id = "..";
  BOOST_CHECK(contains(rejectionOf([&] {
    makeSource(fixture.root(), {parent});
  }), "safe path component"));

  // An absolute component is not a safe shard version.
  NativeTrainingShardIdentityV1 absolute = identity;
  absolute.version = "/etc";
  BOOST_CHECK(contains(rejectionOf([&] {
    makeSource(fixture.root(), {absolute});
  }), "safe path component"));

  // An absolute shard id is not an opaque identifier at all.
  NativeTrainingShardIdentityV1 absoluteId = identity;
  absoluteId.id = "/etc/passwd";
  BOOST_CHECK(contains(rejectionOf([&] {
    makeSource(fixture.root(), {absoluteId});
  }), "opaque identifier"));

  // A symlink that leaves the configured root must not be followed.  The
  // target lives in a second fixture-owned directory, never in the checkout.
  const TempDirectory outsideFixture;
  writeFile(outsideFixture.root() / "escaped.shard", shardWire(document));
  const auto linkPath = fixture.root() / identity.id / (identity.version + ".shard");
  std::filesystem::remove(linkPath);
  std::filesystem::create_symlink(outsideFixture.root() / "escaped.shard", linkPath);
  const auto source = makeSource(fixture.root(), {identity});
  BOOST_CHECK(contains(rejectionOf([&] { source->load(identity); }),
                       "escapes the configured root"));
}

BOOST_AUTO_TEST_CASE(ShardWidthsThatDisagreeWithTheSealedGeometryAreRefused)
{
  const TempDirectory fixture;
  ShardDocument document;
  document.samples = deterministicSamples(4);
  document.featureWidth = 2;
  const auto identity = writeShard(fixture.root(), document);
  const auto source = makeSource(fixture.root(), {identity});
  BOOST_CHECK(contains(rejectionOf([&] { source->load(identity); }),
                       "widths differ from the sealed geometry"));

  ShardDocument labels;
  labels.samples = deterministicSamples(4);
  labels.labelWidth = 3;
  const auto labelIdentity = writeShard(fixture.root(), labels);
  const auto labelSource = makeSource(fixture.root(), {labelIdentity});
  BOOST_CHECK(contains(rejectionOf([&] { labelSource->load(labelIdentity); }),
                       "widths differ from the sealed geometry"));
}

BOOST_AUTO_TEST_CASE(ShardExceedingItsSampleBoundIsRefused)
{
  const TempDirectory fixture;
  ShardDocument document;
  document.samples = deterministicSamples(static_cast<std::size_t>(MAX_SHARD_SAMPLES) + 1);
  const auto identity = writeShard(fixture.root(), document);
  const auto source = makeSource(fixture.root(), {identity});
  BOOST_CHECK(contains(rejectionOf([&] { source->load(identity); }),
                       "sample count exceeds its bound"));
}

BOOST_AUTO_TEST_CASE(OpenAdmissionParksTheLoadUntilItSettles)
{
  const TempDirectory fixture;
  ShardDocument document;
  document.samples = deterministicSamples(4);
  const auto wire = shardWire(document);
  const NativeTrainingShardIdentityV1 identity{document.id, document.version, shardDigestOf(wire)};
  const auto source = makeSource(fixture.root(), {identity});

  const auto admission = source->openAdmission(identity.id);
  BOOST_REQUIRE(admission != nullptr);
  BOOST_CHECK_EQUAL(admission->shardId(), identity.id);
  BOOST_CHECK(!admission->settled());
  BOOST_CHECK(admission->ready().valid());

  // The file does not exist until admission settles. Even an early size check would fail.
  const auto statistics = std::make_shared<NativeWorkStatistics>();
  const auto pending = source->loadObserved(identity, statistics);
  BOOST_CHECK(!pending.reader.has_value());
  BOOST_REQUIRE(pending.pending.valid());
  BOOST_CHECK(pending.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready);
  const auto parked = statistics->snapshot();
  BOOST_CHECK(parked.complete);
  BOOST_CHECK_EQUAL(parked.activeSpans, 0U);
  BOOST_CHECK(parked.phases.empty());

  // A second open admission of the same shard is refused.
  BOOST_CHECK(contains(rejectionOf([&] { source->openAdmission(identity.id); }),
                       "already open"));
  // An admission of an unauthorized shard is refused.
  BOOST_CHECK(contains(rejectionOf([&] { source->openAdmission("shard-9"); }),
                       "unauthorized shard"));

  writeFile(fixture.root() / identity.id / (identity.version + ".shard"), wire);
  source->settleAdmission(identity.id);
  BOOST_CHECK(admission->settled());
  BOOST_CHECK(admission->ready().wait_for(std::chrono::seconds(0)) == std::future_status::ready);
  // Settling twice is ignored.
  admission->settle();
  BOOST_CHECK(admission->settled());

  const auto settled = source->load(identity);
  BOOST_REQUIRE(settled.reader.has_value());
  BOOST_CHECK_EQUAL(settled.reader->digest(), identity.digest);
  BOOST_CHECK_EQUAL(settled.reader->sampleCount(), 4U);

  // Settling an unknown shard is ignored.
  source->settleAdmission("shard-9");
}

BOOST_AUTO_TEST_CASE(DestroyingTheSourceSettlesEveryOpenAdmission)
{
  const TempDirectory fixture;
  ShardDocument first;
  first.id = "shard-0";
  first.samples = deterministicSamples(4);
  ShardDocument second;
  second.id = "shard-1";
  second.samples = deterministicSamples(4);
  const auto firstIdentity = writeShard(fixture.root(), first);
  const auto secondIdentity = writeShard(fixture.root(), second);

  auto source = makeSource(fixture.root(), {firstIdentity, secondIdentity});
  const auto firstAdmission = source->openAdmission(firstIdentity.id);
  const auto secondAdmission = source->openAdmission(secondIdentity.id);
  BOOST_REQUIRE(firstAdmission != nullptr);
  BOOST_REQUIRE(secondAdmission != nullptr);
  BOOST_CHECK(!firstAdmission->settled());
  BOOST_CHECK(!secondAdmission->settled());

  source.reset();

  BOOST_CHECK(firstAdmission->settled());
  BOOST_CHECK(secondAdmission->settled());
  BOOST_CHECK(firstAdmission->ready().wait_for(std::chrono::seconds(0)) ==
              std::future_status::ready);
  BOOST_CHECK(secondAdmission->ready().wait_for(std::chrono::seconds(0)) ==
              std::future_status::ready);
}

BOOST_AUTO_TEST_CASE(ShardShorterThanTheSealedRangeIsRefused)
{
  const TempDirectory fixture;
  // The sealed plan reads 64 rows of step 0, the admitted shard holds 8.
  const auto harness = makeProviderHarness(fixture, "short-shard", 8);
  const auto counting = std::make_shared<CountingShardSource>(harness.source);
  auto admission = roleAdmission(harness.sealed, "trainer-0", counting);

  const auto runner = makeNativeTrainingSessionRunner(admission);
  const auto session = nativeTrainingSessionOf(runner);
  BOOST_REQUIRE(session != nullptr);
  BOOST_CHECK_EQUAL(counting->loads(), 0U);

  BOOST_CHECK_THROW(session->advance(), std::out_of_range);
  BOOST_CHECK_EQUAL(counting->loads(), 1U);
  BOOST_CHECK(!session->terminal());
}

// ---------------------------------------------------------------------------
// makeNativeTrainingShardSource
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(HierarchicalRoleNeedsOneLocalGrantCoveringEverySealedReader)
{
  auto spec = makeSyncDpSpec(4, 1, 1);
  spec.hierarchical = true;
  const auto sealed = sealRole(scalarProgram(1, 0.5f, "pairs"), spec, "pairs");
  const std::map<std::string, std::string> providers{
    {"trainer-0", "/site/a"}, {"trainer-1", "/site/b"},
    {"trainer-2", "/site/c"}, {"trainer-3", "/site/d"}};
  // This includes the coordinator's controls and each pair's numerical edges.
  const std::vector<std::vector<std::string>> readers{
    {"/site/b", "/site/c", "/site/d"}, {"/site/a"},
    {"/site/a", "/site/d"}, {"/site/a", "/site/c"}};
  NativeTrainingProviderConfig config;
  for (std::size_t index = 0; index < readers.size(); ++index) {
    const auto binding = nativeTrainingRoleBindingFor(*sealed.plan, index);
    auto grant = localGrant(binding, binding.shards);
    grant.updateReceivers = readers[index];
    grant.validate();
    config.shardPermissions = {grant};
    BOOST_CHECK(config.authorizesRole(grant.requesterIdentity, binding, providers));
    config.shardPermissions.front().updateReceivers.pop_back();
    BOOST_CHECK(!config.authorizesRole(grant.requesterIdentity, binding, providers));
  }

  const auto binding = nativeTrainingRoleBindingFor(*sealed.plan, 2);
  auto grant = localGrant(binding, binding.shards);
  grant.updateReceivers = readers[2];
  config.shardPermissions = {grant};
  auto missing = providers;
  missing.erase("trainer-3");
  BOOST_CHECK(!config.authorizesRole(grant.requesterIdentity, binding, missing));
  BOOST_CHECK(!config.authorizesRole("/other/requester", binding, providers));

  const auto reject = [&] (auto change) {
    auto altered = grant;
    change(altered);
    altered.validate();
    config.shardPermissions = {altered};
    BOOST_CHECK(!config.authorizesRole(grant.requesterIdentity, binding, providers));
  };
  reject([] (auto& g) { g.updateReceivers.back() = "/site/b"; });
  reject([] (auto& g) { g.programDigest = nativePlanningDigest("other program"); });
  reject([] (auto& g) { g.trainingSourceDigest = nativePlanningDigest("other source"); });
  reject([] (auto& g) { g.trainingGraphDigest = nativePlanningDigest("other graph"); });
  reject([] (auto& g) { g.shards.front().digest = nativePlanningDigest("other shard"); });
  reject([] (auto& g) { g.shards.front().version = "v2"; });

  config.shardPermissions = {grant, grant};
  config.shardPermissions[0].updateReceivers = {"/site/a"};
  config.shardPermissions[1].updateReceivers = {"/site/d"};
  BOOST_CHECK(!config.authorizesRole(grant.requesterIdentity, binding, providers));
  config.shardPermissions.push_back(grant);
  BOOST_CHECK(config.authorizesRole(grant.requesterIdentity, binding, providers));
}

BOOST_AUTO_TEST_CASE(HierarchicalFedAvgRequiresExplicitPermissionForTheLocalLeader)
{
  const auto program = scalarProgram(1, 0.5f, "fed-pairs");
  auto spec = makeFedAvgSpec(4, 2);
  const auto flat = sealRole(program, spec, "fed-pairs");
  spec.hierarchical = true;
  const auto paired = sealRole(program, spec, "fed-pairs");
  const auto flatMember = nativeTrainingRoleBindingFor(*flat.plan, 3);
  const auto member = nativeTrainingRoleBindingFor(*paired.plan, 3);
  const auto leader = nativeTrainingRoleBindingFor(*paired.plan, 2);
  const std::map<std::string, std::string> providers{
    {"trainer-0", "/site/a"}, {"trainer-1", "/site/b"},
    {"trainer-2", "/site/c"}, {"trainer-3", "/site/d"}};
  NativeTrainingProviderConfig config;
  auto grant = localGrant(member, member.shards);
  grant.updateReceivers = {"/site/a"};
  config.shardPermissions = {grant};
  BOOST_CHECK(config.authorizesRole(grant.requesterIdentity, flatMember, providers));
  BOOST_CHECK(!config.authorizesRole(grant.requesterIdentity, member, providers));
  config.shardPermissions.front().updateReceivers = {"/site/c"};
  BOOST_CHECK(!config.authorizesRole(grant.requesterIdentity, member, providers));
  config.shardPermissions.front().updateReceivers = {"/site/a", "/site/c"};
  BOOST_CHECK(config.authorizesRole(grant.requesterIdentity, member, providers));
  grant = localGrant(leader, leader.shards);
  grant.updateReceivers = {"/site/a"};
  config.shardPermissions = {grant};
  BOOST_CHECK(config.authorizesRole(grant.requesterIdentity, leader, providers));
}

BOOST_AUTO_TEST_CASE(ShardSourceNeedsBothTheBindingAndALocalGrant)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "grant", 64);
  const auto& binding = harness.sealed.binding;

  // The sealed binding plus a matching local grant permits the shard.
  const auto source = harness.source;
  BOOST_REQUIRE(source != nullptr);
  const auto load = source->load(harness.shard);
  BOOST_REQUIRE(load.reader.has_value());
  BOOST_CHECK_EQUAL(load.reader->digest(), harness.shard.digest);

  // A grant for another program does not permit this role's shard.
  auto foreignGrant = localGrant(binding, {harness.shard});
  foreignGrant.programDigest = nativePlanningDigest("spec294-provider-foreign-program");
  const auto foreignConfig = providerConfig(harness.root, {foreignGrant});
  BOOST_CHECK(contains(rejectionOf([&] {
    makeNativeTrainingShardSource(foreignConfig, binding);
  }), "no local training grant permits"));

  // A grant of the right program that omits the shard does not permit it.
  NativeTrainingShardIdentityV1 otherShard = harness.shard;
  otherShard.id = "shard-7";
  const auto otherConfig = providerConfig(harness.root, {localGrant(binding, {otherShard})});
  BOOST_CHECK(contains(rejectionOf([&] {
    makeNativeTrainingShardSource(otherConfig, binding);
  }), "no local training grant permits"));

  // No configured permission at all is refused.
  const auto emptyConfig = providerConfig(harness.root, {});
  BOOST_CHECK(contains(rejectionOf([&] {
    makeNativeTrainingShardSource(emptyConfig, binding);
  }), "permissions are not configured"));

  // An unconfigured root is refused.
  auto noRoot = providerConfig(harness.root, {localGrant(binding, {harness.shard})});
  noRoot.shardRoot.clear();
  BOOST_CHECK(contains(rejectionOf([&] {
    makeNativeTrainingShardSource(noRoot, binding);
  }), "root is not configured"));
}

BOOST_AUTO_TEST_CASE(ShardSourceRefusesAShardTheBindingDoesNotAuthorize)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "binding-only", 64);
  const auto& binding = harness.sealed.binding;

  // A local grant permits two shards; the sealed binding authorizes one.
  NativeTrainingShardIdentityV1 granted = harness.shard;
  granted.id = "shard-1";
  const auto config = providerConfig(harness.root,
                                     {localGrant(binding, {harness.shard, granted})});
  const auto source = makeNativeTrainingShardSource(config, binding);
  BOOST_REQUIRE(source != nullptr);

  const auto load = source->load(harness.shard);
  BOOST_REQUIRE(load.reader.has_value());
  BOOST_CHECK(contains(rejectionOf([&] { source->load(granted); }), "not authorized"));

  // A binding that authorizes a shard no local grant permits is refused even
  // when the grant permits the binding's other shard.
  auto wider = binding;
  wider.shards.push_back(granted);
  const auto widerConfig = providerConfig(harness.root, {localGrant(binding, {harness.shard})});
  BOOST_CHECK(contains(rejectionOf([&] {
    makeNativeTrainingShardSource(widerConfig, wider);
  }), "no local training grant permits"));
}

// ---------------------------------------------------------------------------
// makeNativeTrainingSessionRunner
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(SelectionRequiresDecisionCoverageBeforeReadingAnyShard)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "durable", 128, 2);
  const auto counting = std::make_shared<CountingShardSource>(harness.source);
  auto admission = roleAdmission(harness.sealed, "trainer-0", counting);
  admission.requestDeadlineMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()) + 60000;
  auto config = providerConfig(harness.root, {localGrant(admission.binding, {harness.shard})});
  const auto prepare = [&] { return makeNativeTrainingSessionRunner(admission, config); };
  BOOST_CHECK(contains(rejectionOf(prepare), "requires a durable decision log"));

  config.decisionLogDirectory = harness.root / "decisions";
  config.decisionMaxRecords = 2;
  config.decisionRequestValidityMs = 1;
  config.decisionReplayWindowMs = 60000;
  // The replay window starts after expiry. It cannot cover the active request.
  BOOST_CHECK(contains(rejectionOf(prepare), "does not cover the Selection lifetime"));
  config.decisionRequestValidityMs = 60000;
  config.decisionMaxRecords = 1;
  BOOST_CHECK(contains(rejectionOf(prepare), "capacity is smaller than the plan"));
  BOOST_CHECK(!std::filesystem::exists(config.decisionLogDirectory));

  config.decisionMaxRecords = 2;
  BOOST_CHECK_NO_THROW(prepare());
  BOOST_CHECK(std::filesystem::is_directory(config.decisionLogDirectory));
  BOOST_CHECK_EQUAL(counting->loads(), 0U);
}

BOOST_AUTO_TEST_CASE(MatchingAdmissionProducesTheBoundSessionRunner)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "runner-ok", 64);
  const auto counting = std::make_shared<CountingShardSource>(harness.source);
  auto admission = roleAdmission(harness.sealed, "trainer-0", counting);
  admission.answers = true;  // trainer-0 is the sealed terminal owner.

  const auto runner = makeNativeTrainingSessionRunner(admission);
  BOOST_REQUIRE(runner != nullptr);
  const auto session = nativeTrainingSessionOf(runner);
  BOOST_REQUIRE(session != nullptr);

  BOOST_CHECK_EQUAL(session->role(), "trainer-0");
  BOOST_CHECK_EQUAL(session->planDigest(), harness.sealed.binding.planDigest);
  BOOST_CHECK_EQUAL(session->requestId(), "/spec294/provider-session/request");
  BOOST_CHECK_EQUAL(session->attemptEpoch(), ATTEMPT_EPOCH);
  BOOST_CHECK_EQUAL(session->adapterId(), "onnxruntime-cpu");
  BOOST_CHECK_EQUAL(session->binding().roleIndex, 0U);
  BOOST_CHECK_EQUAL(session->binding().programDigest, harness.sealed.binding.programDigest);
  BOOST_CHECK(session->binding().shards == harness.sealed.binding.shards);
  BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
  BOOST_CHECK(!session->terminal());
  BOOST_CHECK(!session->started());
  // No shard was read to admit the role.
  BOOST_CHECK_EQUAL(counting->loads(), 0U);

  // The produced runner is never an ordinary role runner.
  BOOST_CHECK_THROW(runner->run(RoleExecutionContext{}), std::logic_error);
  BOOST_CHECK_EQUAL(counting->loads(), 0U);

  // An ordinary runner carries no training session.
  const std::shared_ptr<NativeModelRunner> ordinary = std::make_shared<PreparedTrainingRunner>();
  BOOST_CHECK(nativeTrainingSessionOf(ordinary) == nullptr);
}

BOOST_AUTO_TEST_CASE(TamperedRoleBindingIsRejectedBeforeAnyShardLoad)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "runner-binding", 64);
  const auto counting = std::make_shared<CountingShardSource>(harness.source);
  auto admission = roleAdmission(harness.sealed, "trainer-0", counting);
  admission.binding.trainingSourceDigest = nativePlanningDigest("spec294-provider-foreign-source");

  const auto message = rejectionOf([&] { makeNativeTrainingSessionRunner(admission); });
  BOOST_CHECK(contains(message, "sealed plan contract"));
  BOOST_CHECK_EQUAL(counting->loads(), 0U);
}

BOOST_AUTO_TEST_CASE(ProgramWhoseDigestsDifferFromTheSealedPlanIsRejected)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "runner-program", 64);
  const auto counting = std::make_shared<CountingShardSource>(harness.source);
  auto admission = roleAdmission(harness.sealed, "trainer-0", counting);
  // Material of another program with the same layout but other initial values.
  admission.programMaterial = encodeTrainingProgramMaterial(scalarProgram(1, 0.75f, "foreign"));

  const auto message = rejectionOf([&] { makeNativeTrainingSessionRunner(admission); });
  BOOST_CHECK(contains(message, "program digest"));
  BOOST_CHECK_EQUAL(counting->loads(), 0U);
}

BOOST_AUTO_TEST_CASE(RoleThePlanDoesNotContainIsRejected)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "runner-role", 64);
  const auto counting = std::make_shared<CountingShardSource>(harness.source);
  auto admission = roleAdmission(harness.sealed, "trainer-3", counting);

  const auto message = rejectionOf([&] { makeNativeTrainingSessionRunner(admission); });
  BOOST_CHECK(contains(message, "sealed role position"));
  BOOST_CHECK_EQUAL(counting->loads(), 0U);
}

BOOST_AUTO_TEST_CASE(ShardTheBindingDoesNotAuthorizeIsRejected)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "runner-shard", 64);
  const auto counting = std::make_shared<CountingShardSource>(harness.source);
  auto admission = roleAdmission(harness.sealed, "trainer-0", counting);
  // The binding no longer carries the shard identity the sealed plan assigns.
  admission.binding.shards.front().digest = nativePlanningDigest("spec294-provider-foreign-shard");

  const auto message = rejectionOf([&] { makeNativeTrainingSessionRunner(admission); });
  BOOST_CHECK(!message.empty());
  BOOST_CHECK(contains(message, "sealed plan contract") ||
              contains(message, "does not authorize an assigned shard"));
  BOOST_CHECK_EQUAL(counting->loads(), 0U);
}

BOOST_AUTO_TEST_CASE(NonCoordinatorRoleThatClaimsToAnswerIsRejected)
{
  const TempDirectory fixture;
  const auto root = fixture.root() / "runner-answers";
  std::filesystem::create_directories(root);

  ShardDocument document;
  document.id = "shard-1";
  document.samples = deterministicSamples(64);
  const auto identity = writeShard(root, document);

  // Two replicas: trainer-0 owns shard-0 and trainer-1 owns shard-1, whose
  // sealed digest is the digest of the shard actually stored for this role.
  auto spec = makeSyncDpSpec(2, 1, 1);
  for (auto& role : spec.roles) {
    role.shard.digest = role.roleIndex == 1
      ? identity.digest
      : nativePlanningDigest("spec294-provider-replica-shard-0");
  }
  for (auto& step : spec.steps)
    for (auto& range : step.ranges) {
      range.range.digest = range.roleIndex == 1
        ? identity.digest
        : nativePlanningDigest("spec294-provider-replica-shard-0");
    }

  const auto program = scalarProgram(1, 0.5f, "answers");
  SealedRole sealed;
  sealed.program = program;
  const auto geometry = nativeTrainingGeometryFromLayout(program.layout());
  const auto plan = buildNativeTrainingPlanV1(spec, geometry, program.digest(),
    program.layoutDigest(), program.initializerDigest(), program.frozenBaseDigest(),
    nativePlanningDigest("answers-source"), nativePlanningDigest("answers-graph"),
    makeParameterByteSizes(geometry.parameterCount));
  sealed.plan = std::make_shared<const NativeTrainingPlanV1>(plan);
  sealed.binding = nativeTrainingRoleBindingFor(*sealed.plan, 1);
  sealed.material = encodeTrainingProgramMaterial(program);
  BOOST_CHECK_EQUAL(sealed.plan->coordinatorRole(), "trainer-0");

  const auto config = providerConfig(root, {localGrant(sealed.binding, {identity})});
  const auto source = makeNativeTrainingShardSource(config, sealed.binding);
  const auto counting = std::make_shared<CountingShardSource>(source);
  auto admission = roleAdmission(sealed, "trainer-1", counting);
  admission.answers = true;

  const auto message = rejectionOf([&] { makeNativeTrainingSessionRunner(admission); });
  BOOST_CHECK(contains(message, "sealed terminal owner"));
  BOOST_CHECK_EQUAL(counting->loads(), 0U);

  // The same role without the claim is admitted: a multi-replica synchronous
  // DP plan is admitted by the session, so the terminal-owner check is the
  // boundary that rejects the claim, not a side effect of it. Still no load.
  admission.answers = false;
  BOOST_CHECK_NO_THROW(makeNativeTrainingSessionRunner(admission));
  BOOST_CHECK_EQUAL(counting->loads(), 0U);
}

BOOST_AUTO_TEST_CASE(IncompleteRoleAdmissionIsRejected)
{
  const TempDirectory fixture;
  const auto harness = makeProviderHarness(fixture, "runner-incomplete", 64);

  auto noPlan = roleAdmission(harness.sealed, "trainer-0", harness.source);
  noPlan.plan.reset();
  BOOST_CHECK(contains(rejectionOf([&] { makeNativeTrainingSessionRunner(noPlan); }),
                       "sealed plan"));

  auto noRole = roleAdmission(harness.sealed, "", harness.source);
  BOOST_CHECK(contains(rejectionOf([&] { makeNativeTrainingSessionRunner(noRole); }),
                       "role identity"));

  auto noAttempt = roleAdmission(harness.sealed, "trainer-0", harness.source);
  noAttempt.attemptEpoch = 0;
  BOOST_CHECK(contains(rejectionOf([&] { makeNativeTrainingSessionRunner(noAttempt); }),
                       "role identity"));

  auto noAdapter = roleAdmission(harness.sealed, "trainer-0", harness.source);
  noAdapter.adapterId.clear();
  BOOST_CHECK(contains(rejectionOf([&] { makeNativeTrainingSessionRunner(noAdapter); }),
                       "role identity"));

  auto noRunner = roleAdmission(harness.sealed, "trainer-0", harness.source);
  noRunner.trainingRunner.reset();
  BOOST_CHECK(contains(rejectionOf([&] { makeNativeTrainingSessionRunner(noRunner); }),
                       "prepared training runner"));

  auto noShards = roleAdmission(harness.sealed, "trainer-0", nullptr);
  BOOST_CHECK(contains(rejectionOf([&] { makeNativeTrainingSessionRunner(noShards); }),
                       "local shard source"));

  auto noMaterial = roleAdmission(harness.sealed, "trainer-0", harness.source);
  noMaterial.programMaterial.clear();
  BOOST_CHECK(contains(rejectionOf([&] { makeNativeTrainingSessionRunner(noMaterial); }),
                       "program material"));
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
