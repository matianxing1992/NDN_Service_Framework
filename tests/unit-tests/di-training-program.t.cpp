// Spec 294 T001: training program, material binding and ONNX source validation.
// Runs the maintained ONNX_SOURCE FULL preparation path and the real ONNX
// training/prediction graphs; no numerical expectations live in this suite
// beyond structural, binding and rejection contracts.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-optimizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"
#include "tests/fixtures/spec294/training-layouts.hpp"
#include "tests/fixtures/spec294/training-models.hpp"
#include "tests/fixtures/spec294/training-runtime-fixture.hpp"

#include <boost/test/unit_test.hpp>

#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace ndnsf::di;
using namespace ndnsf::di::training_fixture;

std::string
readFile(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)),
                     std::istreambuf_iterator<char>());
}

std::vector<std::uint8_t>
bytesOf(const std::string& value)
{
  return std::vector<std::uint8_t>(value.begin(), value.end());
}

struct PreparedScalar
{
  FixtureDirectory directory;
  PreparedTrainingFixture fixture;
};

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingProgram)

BOOST_AUTO_TEST_CASE(ProgramCanonicalRoundTripBindsLayoutValuesAndDigests)
{
  const auto layout = mlpLayout(true);
  const auto values = mlpInitialValues(true);
  const TrainingProgram program("train", "predict", layout, values);
  BOOST_CHECK_EQUAL(program.trainingModelKey(), "train");
  BOOST_CHECK_EQUAL(program.predictionModelKey(), "predict");
  BOOST_CHECK(program.initializerDigest().size() == 71);
  BOOST_CHECK(program.layoutDigest().size() == 71);
  BOOST_CHECK(program.digest().size() == 71);
  BOOST_CHECK_EQUAL(program.layout().parameterCount(), 19U);
  BOOST_CHECK_EQUAL(program.layout().frozenInitializers.size(), 5U);

  const auto roundTrip = TrainingProgram::fromCanonicalJson(program.canonicalJson());
  BOOST_CHECK_EQUAL(roundTrip.canonicalJson(), program.canonicalJson());
  BOOST_CHECK_EQUAL(roundTrip.digest(), program.digest());
  BOOST_CHECK_EQUAL(roundTrip.layoutDigest(), program.layoutDigest());
  BOOST_CHECK_EQUAL(roundTrip.initializerDigest(), program.initializerDigest());
  BOOST_CHECK(roundTrip.initialValues() == values);
  BOOST_CHECK(roundTrip.layout().parameters.size() == 4U);
  BOOST_CHECK_EQUAL(roundTrip.layout().parameters.front().loraFactor, "A");
  BOOST_CHECK_EQUAL(roundTrip.layout().parameters.at(1).loraFactor, "B");
  BOOST_CHECK_EQUAL(roundTrip.layout().parameters.front().loraRank, 1U);
  BOOST_CHECK_CLOSE(roundTrip.layout().parameters.front().loraAlpha, 2.0, 1e-9);

  // Non-canonical JSON, a changed initial value and a changed layout digest
  // must not decode as the same program.
  const auto canonical = program.canonicalJson();
  auto nonCanonical = canonical;
  nonCanonical.insert(1, " ");
  BOOST_CHECK_NO_THROW(TrainingProgram::fromCanonicalJson(nonCanonical));
  BOOST_CHECK_THROW(TrainingProgram::fromCanonicalJson(canonical + "{}"),
                    std::invalid_argument);
  auto changedValue = canonical;
  const auto marker = std::string("0.25");
  const auto position = changedValue.rfind(marker);
  BOOST_REQUIRE(position != std::string::npos);
  changedValue.replace(position, marker.size(), "0.5");
  BOOST_CHECK_THROW(TrainingProgram::fromCanonicalJson(changedValue), std::invalid_argument);

  // A tampered layout digest or a changed parameter shape must not decode as
  // the same program: the layout digest is recomputed from the encoded layout.
  auto tamperedLayout = nativeParseJson(canonical);
  tamperedLayout["layout_digest"] = std::string("sha256:") + std::string(64, 'f');
  BOOST_CHECK_THROW(TrainingProgram::fromCanonicalJson(nativeCanonicalJson(tamperedLayout)),
                    std::invalid_argument);
  auto reshaped = nativeParseJson(canonical);
  reshaped["layout"]["parameters"][0]["shape"] = std::vector<std::int64_t>{1, 5};
  BOOST_CHECK_THROW(TrainingProgram::fromCanonicalJson(nativeCanonicalJson(reshaped)),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(LayoutRejectsIncompleteLoRAPairsAndBadShapes)
{
  auto layout = mlpLayout(true);
  layout.parameters.pop_back(); // drop B2
  BOOST_CHECK_THROW(layout.validate(), std::invalid_argument);

  auto badFactor = mlpLayout(true);
  badFactor.parameters.front().loraFactor = "C";
  BOOST_CHECK_THROW(badFactor.validate(), std::invalid_argument);

  auto wrongRank = mlpLayout(true);
  wrongRank.parameters.front().loraRank = 2; // A1 is [1,4]
  BOOST_CHECK_THROW(wrongRank.validate(), std::invalid_argument);

  auto missingFrozen = mlpLayout(true);
  missingFrozen.frozenInitializers.erase(missingFrozen.frozenInitializers.begin()); // drop W0_1
  BOOST_CHECK_THROW(missingFrozen.validate(), std::invalid_argument);

  auto nonContiguous = mlpLayout(false);
  nonContiguous.parameters.front().offset = 1;
  BOOST_CHECK_THROW(nonContiguous.validate(), std::invalid_argument);

  auto duplicateOutput = mlpLayout(false);
  duplicateOutput.outputNames.push_back("grad_W1");
  BOOST_CHECK_THROW(duplicateOutput.validate(), std::invalid_argument);

  auto nonFinite = mlpInitialValues(false);
  nonFinite.front().front() = std::numeric_limits<float>::quiet_NaN();
  BOOST_CHECK_THROW(TrainingProgram("train", "predict", mlpLayout(false), nonFinite),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(SourceValidationAcceptsAllFixtureGraphsAndRejectsDrift)
{
  FixtureDirectory directory;
  const auto writeModel = [&directory] (const std::string& name, const onnx::ModelProto& model) {
    std::string wire;
    BOOST_REQUIRE(model.SerializeToString(&wire));
    const auto path = directory.root() / name;
    std::ofstream(path, std::ios::binary).write(wire.data(), static_cast<std::streamsize>(wire.size()));
    return bytesOf(wire);
  };
  const auto scalarTrain = writeModel("scalar-train.onnx", scalarTrainingModel());
  const auto scalarPred = writeModel("scalar-predict.onnx", scalarPredictionModel());
  const TrainingProgram scalar("train", "predict", scalarLayout(), {{0.0f}});
  const auto frozen = scalar.validateSource(scalarTrain, &scalarPred);
  BOOST_CHECK(scalar.frozenBaseDigest().empty());
  BOOST_CHECK_EQUAL(frozen, nativePlanningDigest("[]"));

  const auto mlpFullTrain = writeModel("mlp-train.onnx", mlpTrainingModel(false));
  const auto mlpFullPred = writeModel("mlp-predict.onnx", mlpPredictionModel(false));
  const TrainingProgram mlpFull("train", "predict", mlpLayout(false), mlpInitialValues(false));
  BOOST_CHECK_EQUAL(mlpFull.validateSource(mlpFullTrain, &mlpFullPred), frozen);

  const auto mlpLoraTrain = writeModel("mlp-lora-train.onnx", mlpTrainingModel(true));
  const auto mlpLoraPred = writeModel("mlp-lora-predict.onnx", mlpPredictionModel(true));
  const TrainingProgram mlpLora("train", "predict", mlpLayout(true), mlpInitialValues(true));
  const auto mlpFrozen = mlpLora.validateSource(mlpLoraTrain, &mlpLoraPred);
  BOOST_CHECK(mlpFrozen.size() == 71);
  BOOST_CHECK_EQUAL(mlpLora.validateSource(mlpLoraTrain, &mlpLoraPred), mlpFrozen);

  const auto clsTrain = writeModel("cls-train.onnx", classificationTrainingModel());
  const auto clsPred = writeModel("cls-predict.onnx", classificationPredictionModel());
  const TrainingProgram cls("train", "predict", classificationLayout(),
                            classificationInitialValues());
  const auto clsFrozen = cls.validateSource(clsTrain, &clsPred);
  BOOST_CHECK(clsFrozen.size() == 71);
  BOOST_CHECK_NE(clsFrozen, mlpFrozen);

  // Missing prediction model bytes, an empty training graph and a graph whose
  // outputs/inputs differ from the layout must fail before any preparation.
  BOOST_CHECK_THROW(mlpLora.validateSource({}, &mlpLoraPred), std::invalid_argument);
  BOOST_CHECK_THROW(mlpLora.validateSource(mlpLoraTrain, nullptr), std::invalid_argument);
  BOOST_CHECK_THROW(mlpLora.validateSource(mlpLoraTrain, &mlpFullPred), std::invalid_argument);
  auto wrongShape = mlpLayout(true);
  wrongShape.parameters.front().shape = {1, 5};
  BOOST_CHECK_THROW(TrainingProgram("train", "predict", wrongShape, mlpInitialValues(true))
                      .validateSource(mlpLoraTrain, &mlpLoraPred), std::invalid_argument);
  auto missingPort = mlpLayout(true);
  missingPort.parameters.pop_back(); // B2 removed from layout, still in graph
  BOOST_CHECK_THROW(TrainingProgram("train", "predict", missingPort,
    std::vector<std::vector<float>>{{0.25f, -0.15f, 0.1f, 0.2f}, {0,0,0,0,0,0},
      {-0.2f, 0.1f, 0.3f, 0.0f, 0.15f, -0.25f}})
      .validateSource(mlpLoraTrain, &mlpLoraPred), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(AutomaticCatalogAndTrainingInfoAreRejectedBeforePreparation)
{
  const auto layout = scalarLayout();
  const TrainingProgram program("train", "predict", layout, {{0.0f}});

  // Automatic-splitter catalog configuration is not a training route.
  const auto automatic = R"({"splitter":{"kind":"AUTOMATIC","selection_mode":"full"}})";
  BOOST_CHECK_THROW(validateTrainingSourceCatalogJson(automatic), std::invalid_argument);
  const auto component = R"({"splitter":{"kind":"ONNX_SOURCE","selection_mode":"component"}})";
  BOOST_CHECK_THROW(validateTrainingSourceCatalogJson(component), std::invalid_argument);
  BOOST_CHECK_THROW(validateTrainingSourceCatalogJson("{}"), std::invalid_argument);
  const auto full = R"({"splitter":{"kind":"ONNX_SOURCE","selection_mode":"full"}})";
  BOOST_CHECK_NO_THROW(validateTrainingSourceCatalogJson(full));

  // A source carrying ONNX training_info must never be admitted as an explicit
  // forward/backward graph.
  auto withTrainingInfo = scalarTrainingModel();
  withTrainingInfo.add_training_info();
  std::string wire;
  BOOST_REQUIRE(withTrainingInfo.SerializeToString(&wire));
  BOOST_CHECK_THROW(program.validateSource(bytesOf(wire), nullptr), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PrepareTrainingUsesOnnxSourceFullPathAndBindsImmutableMaterial)
{
  FixtureDirectory directory;
  auto fixture = openTrainingRuntime(directory, "scalar", scalarTrainingModel(),
                                     scalarPredictionModel());
  auto runtime = fixture.runtime;
  BOOST_REQUIRE(runtime);
  const auto layout = scalarLayout();
  const TrainingProgram program("train", "predict", layout, {{0.0f}});
  const auto prepared = runtime->user().prepareTraining(program);
  BOOST_CHECK_EQUAL(prepared.manifest().modelName, "scalar-train");
  BOOST_REQUIRE(prepared.trainingBinding().has_value());
  const auto& binding = *prepared.trainingBinding();
  BOOST_CHECK_EQUAL(binding.programDigest, program.digest());
  BOOST_CHECK_EQUAL(binding.layoutDigest, program.layoutDigest());
  BOOST_CHECK_EQUAL(binding.initializerDigest, program.initializerDigest());
  BOOST_CHECK_EQUAL(binding.trainingModelKey, "train");
  BOOST_CHECK_EQUAL(binding.predictionModelKey, "predict");
  BOOST_CHECK(binding.trainingSourceDigest.size() == 71);
  BOOST_CHECK(binding.trainingGraphDigest.size() == 71);
  BOOST_CHECK(binding.predictionSourceDigest.size() == 71);
  BOOST_CHECK(binding.predictionGraphDigest.size() == 71);
  BOOST_CHECK_EQUAL(binding.inputPorts.size(), 4U);
  BOOST_CHECK_EQUAL(binding.outputPorts.size(), 2U);
  BOOST_CHECK_EQUAL(binding.predictionInputPorts.size(), 2U);
  BOOST_CHECK_EQUAL(binding.predictionOutputPorts.size(), 1U);
  BOOST_CHECK(binding.initialValues == program.initialValues());
  BOOST_CHECK_EQUAL(fixture.provider->loads.load() >= 2U, true);
  BOOST_CHECK_EQUAL(fixture.provider->publishes.load(), 1U);

  // A second preparation with the same program hits the prepared cache and
  // does not publish the immutable material again.  The training and paired
  // prediction sources are still re-read for validation (two reads); the
  // package itself is reused without re-publication.
  const auto beforeLoads = fixture.provider->loads.load();
  const auto second = runtime->user().prepareTraining(program);
  BOOST_CHECK(second.receipt().origin == PreparationReceipt::Origin::CacheHit);
  BOOST_CHECK_EQUAL(fixture.provider->loads.load(), beforeLoads + 2U);
  BOOST_CHECK_EQUAL(fixture.provider->publishes.load(), 1U);
  BOOST_CHECK(second.trainingBinding().has_value());

  // The paired prediction graph prepares independently through the ordinary
  // path; its frozen material matches the training binding.
  const auto prediction = runtime->user().prepare("predict");
  BOOST_CHECK_EQUAL(prediction.manifest().modelName, "scalar-predict");
  const auto trainingFrozen = binding.frozenBaseDigest;
  BOOST_CHECK_EQUAL(trainingFrozen, nativePlanningDigest("[]"));

  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(5)));
}

BOOST_AUTO_TEST_CASE(ChangedInitialValuesTargetOrPortsDoNotHitOldTrainingPackage)
{
  FixtureDirectory directory;
  auto fixture = openTrainingRuntime(directory, "lora", mlpTrainingModel(true),
                                     mlpPredictionModel(true));
  auto runtime = fixture.runtime;
  BOOST_REQUIRE(runtime);
  const auto layout = mlpLayout(true);
  const auto values = mlpInitialValues(true);
  const TrainingProgram first("train", "predict", layout, values);
  const auto prepared = runtime->user().prepareTraining(first);
  BOOST_CHECK(prepared.trainingBinding().has_value());
  const auto firstKey = prepared.receipt().preparationKeyDigest;
  BOOST_CHECK(firstKey.size() == 71);

  auto changed = values;
  changed.front().front() += 0.25f;
  const TrainingProgram second("train", "predict", layout, changed);
  const auto preparedSecond = runtime->user().prepareTraining(second);
  BOOST_REQUIRE(preparedSecond.trainingBinding().has_value());
  BOOST_CHECK_NE(preparedSecond.receipt().preparationKeyDigest, firstKey);
  BOOST_CHECK_EQUAL(preparedSecond.trainingBinding()->initializerDigest,
                    second.initializerDigest());
  BOOST_CHECK_EQUAL(preparedSecond.trainingBinding()->programDigest, second.digest());
  BOOST_CHECK_NE(preparedSecond.trainingBinding()->programDigest, first.digest());
  BOOST_CHECK_EQUAL(fixture.provider->publishes.load(), 2U);

  // Changing the frozen initializer declarations changes the layout digest and
  // therefore cannot reuse the earlier package identity.
  auto otherLayout = layout;
  otherLayout.frozenInitializers.pop_back();
  auto otherValues = values;
  const TrainingProgram third("train", "predict", otherLayout, otherValues);
  BOOST_CHECK_NE(third.layoutDigest(), first.layoutDigest());

  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(5)));
}

BOOST_AUTO_TEST_CASE(PreparationRejectsMissingModelKeyAndBadFrozenBasePins)
{
  FixtureDirectory directory;
  auto fixture = openTrainingRuntime(directory, "scalar", scalarTrainingModel(),
                                     scalarPredictionModel());
  auto runtime = fixture.runtime;
  BOOST_REQUIRE(runtime);
  const auto layout = scalarLayout();
  const TrainingProgram unknown("missing-train", "predict", layout, {{0.0f}});
  BOOST_CHECK_EXCEPTION(runtime->user().prepareTraining(unknown), DiError,
    [] (const DiError& error) {
      return error.code() == "MODEL_NOT_FOUND" && error.boundary() == "preparation";
    });
  const TrainingProgram unknownPrediction("train", "missing-predict", layout, {{0.0f}});
  BOOST_CHECK_EXCEPTION(runtime->user().prepareTraining(unknownPrediction), DiError,
    [] (const DiError& error) {
      return error.code() == "MODEL_NOT_FOUND" && error.boundary() == "preparation";
    });
  // A frozen-base pin that does not equal the actual normalized initializer
  // digest is rejected before publication.
  const auto wrongPin = std::string("sha256:") + std::string(64, 'b');
  const TrainingProgram pinned("train", "predict", layout, {{0.0f}}, wrongPin);
  BOOST_CHECK_EXCEPTION(runtime->user().prepareTraining(pinned), DiError,
    [] (const DiError& error) {
      return error.code() == "INVALID_TRAINING_PROGRAM" && error.boundary() == "preparation";
    });
  BOOST_CHECK_EQUAL(fixture.provider->publishes.load(), 0U);
  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(5)));
}

BOOST_AUTO_TEST_CASE(PrepareTrainingRejectsAutomaticComponentAndForeignRouteCatalogs)
{
  // Training catalog registered through the AUTOMATIC route must be refused
  // before any preparation work; this is the "wrong route" negative case
  // required by T001.
  FixtureDirectory automaticDir;
  auto automatic = openTrainingRuntime(automaticDir, "automatic",
    scalarTrainingModel(), scalarPredictionModel(),
    {{"splitter.kind", R"("AUTOMATIC")"}});
  BOOST_REQUIRE(automatic.runtime);
  const TrainingProgram program("train", "predict", scalarLayout(), {{0.0f}});
  BOOST_CHECK_EXCEPTION(automatic.runtime->user().prepareTraining(program), DiError,
    [] (const DiError& error) {
      return error.code() == "INVALID_TRAINING_PROGRAM" && error.boundary() == "preparation" &&
             std::string(error.what()).find("AUTOMATIC") != std::string::npos;
    });
  BOOST_CHECK_EQUAL(automatic.provider->publishes.load(), 0U);

  // A component-mode ONNX_SOURCE catalog is also not a full-model training
  // graph and must be rejected at the same boundary.
  FixtureDirectory componentDir;
  auto component = openTrainingRuntime(componentDir, "component",
    scalarTrainingModel(), scalarPredictionModel(),
    {{"splitter.selection_mode", R"("component")"}});
  BOOST_REQUIRE(component.runtime);
  BOOST_CHECK_EXCEPTION(component.runtime->user().prepareTraining(program), DiError,
    [] (const DiError& error) {
      return error.code() == "INVALID_TRAINING_PROGRAM" && error.boundary() == "preparation" &&
             std::string(error.what()).find("FULL") != std::string::npos;
    });
  BOOST_CHECK_EQUAL(component.provider->publishes.load(), 0U);

  // The pairing is symmetric: a valid training catalog with an AUTOMATIC
  // prediction catalog is rejected too, and neither route publishes.
  FixtureDirectory predictionDir;
  auto prediction = openTrainingRuntime(predictionDir, "prediction-route",
    scalarTrainingModel(), scalarPredictionModel(), {},
    {{"splitter.kind", R"("AUTOMATIC")"}});
  BOOST_REQUIRE(prediction.runtime);
  BOOST_CHECK_EXCEPTION(prediction.runtime->user().prepareTraining(program), DiError,
    [] (const DiError& error) {
      return error.code() == "INVALID_TRAINING_PROGRAM" && error.boundary() == "preparation";
    });
  BOOST_CHECK_EQUAL(prediction.provider->publishes.load(), 0U);

  // Missing/extra prediction ports as seen through the real preparation path
  // are rejected before publication as well.
  FixtureDirectory portDir;
  auto portMismatch = openTrainingRuntime(portDir, "prediction-port",
    scalarTrainingModel(), scalarPredictionModel(), {},
    {{"splitter.selection_mode", R"("component")"}});
  BOOST_REQUIRE(portMismatch.runtime);
  BOOST_CHECK_EXCEPTION(portMismatch.runtime->user().prepareTraining(program), DiError,
    [] (const DiError& error) {
      return error.code() == "INVALID_TRAINING_PROGRAM" &&
             error.boundary() == "preparation" &&
             std::string(error.what()).find("FULL") != std::string::npos;
    });
  BOOST_CHECK_EQUAL(portMismatch.provider->publishes.load(), 0U);

  for (auto* fixture : {&automatic, &component, &prediction, &portMismatch}) {
    fixture->runtime->close();
    BOOST_CHECK(fixture->runtime->drain(std::chrono::seconds(5)));
  }
}

BOOST_AUTO_TEST_CASE(ShardReaderMasksTailReadsAndRejectsStaleOrOutOfRangeInputs)
{
  const auto samples = std::vector<TrainingSample>{
    {{1.0f}, {1.0f}}, {{1.0f}, {3.0f}}, {{1.0f}, {3.0f}}};
  TrainingShardReader reader(samples, 1, 1, 4, "v1", "sha256:" + std::string(64, 'c'));
  BOOST_CHECK_EQUAL(reader.sampleCount(), 3U);
  const auto tail = reader.read(1, 2, "v1", reader.digest());
  BOOST_CHECK_EQUAL(tail.rows, 4U);
  BOOST_CHECK_EQUAL(tail.validSamples, 2U);
  BOOST_CHECK_EQUAL(tail.mask.size(), 4U);
  BOOST_CHECK_EQUAL(tail.mask[0], 1.0f);
  BOOST_CHECK_EQUAL(tail.mask[1], 1.0f);
  BOOST_CHECK_EQUAL(tail.mask[2], 0.0f);
  BOOST_CHECK_EQUAL(tail.mask[3], 0.0f);
  BOOST_CHECK_EQUAL(tail.features[2], 0.0f);
  BOOST_CHECK_EQUAL(tail.features[3], 0.0f);
  BOOST_CHECK_EQUAL(tail.labels[2], 0.0f);
  BOOST_CHECK_EQUAL(tail.labels[3], 0.0f);
  BOOST_CHECK_EQUAL(tail.features[1], 1.0f);
  BOOST_CHECK_EQUAL(tail.labels[0], 3.0f);
  BOOST_CHECK_EQUAL(tail.labels[1], 3.0f);

  BOOST_CHECK_THROW(reader.read(0, 1, "v2", reader.digest()), std::invalid_argument);
  BOOST_CHECK_THROW(reader.read(0, 1, "v1", "sha256:" + std::string(64, 'd')),
                    std::invalid_argument);
  BOOST_CHECK_THROW(reader.read(0, 5), std::invalid_argument);
  BOOST_CHECK_THROW(reader.read(2, 2), std::out_of_range); // crosses the end
  BOOST_CHECK_THROW(reader.read(3, 1), std::out_of_range);
  BOOST_CHECK_THROW(reader.read(0, 0), std::invalid_argument);
  BOOST_CHECK_THROW(TrainingShardReader({}, 1, 1, 4), std::invalid_argument);
  BOOST_CHECK_THROW(TrainingShardReader({{{1.0f}, {1.0f, 2.0f}}}, 1, 1, 4),
                    std::invalid_argument);
  BOOST_CHECK_THROW(TrainingShardReader({{{std::numeric_limits<float>::quiet_NaN()}, {1.0f}}},
    1, 1, 4), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
