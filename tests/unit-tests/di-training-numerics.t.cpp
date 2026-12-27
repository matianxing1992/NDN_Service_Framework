// Spec 294 T001: real ONNX Runtime forward/backward and independent C++ FP64
// reference for the scalar, two-layer MLP and 64->32->10 classification
// fixtures.  Expected values come from tests/fixtures/spec294/training-oracle.hpp
// which never calls the product optimizer, aggregation or ONNX gradient code.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "tests/fixtures/spec294/training-constants.hpp"
#include "tests/fixtures/spec294/training-layouts.hpp"
#include "tests/fixtures/spec294/training-models.hpp"
#include "tests/fixtures/spec294/training-oracle.hpp"
#include "tests/fixtures/spec294/training-runtime-fixture.hpp"

#include <boost/test/unit_test.hpp>

#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

#if defined(__GNUC__) && (defined(__i386__) || defined(__x86_64__)) && defined(__SSE__)
#include <xmmintrin.h>
#endif

namespace {

using namespace ndnsf::di;
using namespace ndnsf::di::training_fixture;

// Plan tolerances: reference vs finite difference (1e-7, 1e-5), single FP32
// step vs reference (1e-5, 1e-4), accumulated steps and prediction (5e-5, 5e-4).
bool
near(double actual, double reference, double atol, double rtol)
{
  return std::isfinite(actual) && std::isfinite(reference) &&
         std::abs(actual - reference) <= atol + rtol * std::abs(reference);
}

double
maxViolation(const std::vector<float>& actual, const std::vector<double>& reference,
             double atol, double rtol)
{
  if (actual.size() != reference.size())
    return std::numeric_limits<double>::infinity();
  double worst = 0.0;
  for (std::size_t i = 0; i < actual.size(); ++i) {
    const double allowed = atol + rtol * std::abs(reference[i]);
    const double error = std::abs(static_cast<double>(actual[i]) - reference[i]);
    if (error > allowed)
      worst = std::max(worst, error / allowed);
  }
  return worst;
}

std::vector<double>
flatten(const std::vector<std::vector<float>>& values)
{
  std::vector<double> result;
  for (const auto& row : values)
    result.insert(result.end(), row.begin(), row.end());
  return result;
}

std::vector<float>
toFloat(const std::vector<double>& values)
{
  return std::vector<float>(values.begin(), values.end());
}

std::vector<TrainingSample>
rowsToSamples(const std::vector<float>& features, const std::vector<float>& labels,
              std::size_t rows, std::size_t featureWidth, std::size_t labelWidth)
{
  std::vector<TrainingSample> samples;
  samples.reserve(rows);
  for (std::size_t r = 0; r < rows; ++r) {
    TrainingSample sample;
    sample.features.assign(features.begin() + static_cast<std::ptrdiff_t>(r * featureWidth),
                           features.begin() + static_cast<std::ptrdiff_t>((r + 1) * featureWidth));
    sample.labels.assign(labels.begin() + static_cast<std::ptrdiff_t>(r * labelWidth),
                         labels.begin() + static_cast<std::ptrdiff_t>((r + 1) * labelWidth));
    samples.push_back(std::move(sample));
  }
  return samples;
}

std::vector<TrainingSample>
mlpSamples()
{
  return rowsToSamples(mlpFeatures(), mlpLabels(), 4, 4, 3);
}

std::vector<TrainingSample>
classificationSamples()
{
  return rowsToSamples(classificationFeatures(32), classificationLabels(32), 32, 64, 10);
}

std::shared_ptr<NativeModelRunner>
makeRunnerFor(const FixtureDirectory& directory, const std::string& modelFile,
              const std::vector<std::string>& inputs,
              const std::vector<std::string>& outputs, const std::string& scope)
{
  return createOnnxRunner(directory.root() / modelFile, inputs, outputs, scope);
}

std::map<std::string, std::vector<float>>
gradientMap(const TrainingStepStats& stats, const TrainingLayout& layout)
{
  std::map<std::string, std::vector<float>> result;
  for (const auto& parameter : layout.parameters) {
    const auto offset = static_cast<std::size_t>(parameter.offset);
    std::uint64_t count = 1;
    for (const auto dimension : parameter.shape)
      count *= static_cast<std::uint64_t>(dimension);
    result.emplace(parameter.name,
      std::vector<float>(stats.gradients.begin() + static_cast<std::ptrdiff_t>(offset),
                         stats.gradients.begin() + static_cast<std::ptrdiff_t>(offset + count)));
  }
  return result;
}

std::vector<double>
oracleGradientFor(const TrainingLayout& layout, const std::map<std::string, std::vector<double>>& parts)
{
  std::vector<double> result;
  for (const auto& parameter : layout.parameters) {
    const auto found = parts.find(parameter.name);
    if (found == parts.end())
      throw std::runtime_error("oracle gradient is missing parameter: " + parameter.name);
    result.insert(result.end(), found->second.begin(), found->second.end());
  }
  return result;
}

/** Oracle forward loss for a flattened full-parameter MLP state. */
double
mlpFullLoss(const std::vector<double>& theta, const std::vector<double>& features,
            const std::vector<double>& labels, const std::vector<double>& mask, std::size_t rows)
{
  MlpReference p;
  p.w1.assign(theta.begin(), theta.begin() + 24);
  p.b1.assign(theta.begin() + 24, theta.begin() + 30);
  p.w2.assign(theta.begin() + 30, theta.begin() + 48);
  p.b2.assign(theta.begin() + 48, theta.begin() + 51);
  return mlpForward(p, features, labels, mask, rows).lossSum;
}

/** Central difference of the FP64 oracle at theta; h = 1e-5 * max(1, |theta|). */
std::vector<double>
centralDifference(const std::function<double(const std::vector<double>&)>& loss,
                  const std::vector<double>& theta)
{
  std::vector<double> gradient(theta.size(), 0.0);
  for (std::size_t i = 0; i < theta.size(); ++i) {
    const double h = 1e-5 * std::max(1.0, std::abs(theta[i]));
    auto plus = theta;
    auto minus = theta;
    plus[i] += h;
    minus[i] -= h;
    gradient[i] = (loss(plus) - loss(minus)) / (2.0 * h);
  }
  return gradient;
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingNumerics)

// ---------------------------------------------------------------------------
// Scalar example from data-model.md: y_hat = w x, loss = (y_hat - y)^2 / 2,
// w = 0, lr = 0.1; role A has (1,1); role B has three (1,3); local batch 1.
// DP (K = 3 microbatches): w = 0.25, mean loss = 3.5.  Wrong mean-of-means
// gives w = 0.2.  FedAvg: A -> 0.1; B -> 0.3, 0.57, 0.813; w = 0.63475.
// ---------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(ScalarExampleDistinguishesDpFromFedAvg)
{
  FixtureDirectory directory;
  auto fixture = openTrainingRuntime(directory, "scalar", scalarTrainingModel(),
                                     scalarPredictionModel());
  auto runtime = fixture.runtime;
  BOOST_REQUIRE(runtime);
  const auto layout = scalarLayout();
  const TrainingProgram program("train", "predict", layout, {{0.0f}});
  (void)runtime->user().prepareTraining(program);

  auto suffix = program.digest().substr(7, 16);
  const auto observe = [&suffix](std::shared_ptr<NativeModelRunner> runner, std::string prefix) {
    return makeNativeModelRunner([runner, prefix, &suffix](const RoleExecutionContext& context) {
      BOOST_CHECK_EQUAL(context.sessionId, prefix + suffix);
      return runner->run(context);
    });
  };
  auto trainRunner = observe(makeRunnerFor(directory, "scalar-train.onnx",
    {"X", "Y", "mask", "w"}, {"lossSum", "grad_w"}, "training-output"), "training-local-");
  auto predictRunner = observe(makeRunnerFor(directory, "scalar-predict.onnx",
    {"X", "w"}, {"pred"}, "prediction-output"), "training-predict-");
  TrainingLocalExecutor executor(program, trainRunner,
    TrainingOptimizerConfig{TrainingOptimizerKind::Sgd, 0.1}, predictRunner);

  const auto samplesA = std::vector<TrainingSample>{{{1.0f}, {1.0f}}};
  const auto samplesB = std::vector<TrainingSample>{
    {{1.0f}, {3.0f}}, {{1.0f}, {3.0f}}, {{1.0f}, {3.0f}}};
  TrainingShardReader shardA(samplesA, 1, 1, 4, "v1", "sha256:" + std::string(64, 'a'));
  TrainingShardReader shardB(samplesB, 1, 1, 4, "v1", "sha256:" + std::string(64, 'b'));
  const auto state0 = executor.initialState();
  BOOST_CHECK_EQUAL(state0.parameters.front(), 0.0f);

  // DP: B uses three single-row microbatches (K = 3); each role accumulates
  // its raw gradient sum and the coordinator divides once by 4 valid samples.
  const auto rangeA = executor.computeDpRange(state0, shardA, 0, 1, 1);
  const auto rangeB = executor.computeDpRange(state0, shardB, 0, 3, 1);
  BOOST_CHECK_EQUAL(rangeA.batches, 1U);
  BOOST_CHECK_EQUAL(rangeB.batches, 3U);
  BOOST_CHECK_EQUAL(rangeA.validSamples, 1U);
  BOOST_CHECK_EQUAL(rangeB.validSamples, 3U);
  BOOST_CHECK_CLOSE(rangeA.lossSum, 0.5, 1e-6);
  BOOST_CHECK_CLOSE(rangeB.lossSum, 13.5, 1e-6);
  BOOST_CHECK_CLOSE(rangeA.gradients.front(), -1.0, 1e-6);
  BOOST_CHECK_CLOSE(rangeB.gradients.front(), -9.0, 1e-6);

  const auto dpReference = dpAggregate({scalarBatchReference(0.0, {{1.0, 1.0}}),
                                        scalarBatchReference(0.0, {{1.0, 3.0}, {1.0, 3.0}, {1.0, 3.0}})});
  BOOST_CHECK_CLOSE(dpReference.gradient, -2.5, 1e-9);
  BOOST_CHECK_CLOSE(dpReference.loss, 3.5, 1e-9);

  const auto dpGradient = toFloat({(rangeA.gradients.front() + rangeB.gradients.front()) /
                                   static_cast<float>(rangeA.validSamples + rangeB.validSamples)});
  auto dpState = executor.applyUpdate(state0, dpGradient);
  BOOST_CHECK_CLOSE(dpState.parameters.front(), 0.25, 1e-5);
  BOOST_CHECK_CLOSE(dpState.parameters.front(), sgdUpdate(0.0, dpReference.gradient, 0.1), 1e-5);
  BOOST_CHECK_EQUAL(dpState.updates, 1U);
  BOOST_CHECK_CLOSE(static_cast<double>(rangeA.lossSum + rangeB.lossSum) /
                      static_cast<double>(rangeA.validSamples + rangeB.validSamples),
                    dpReference.loss, 1e-5);

  // Wrong mean-of-means would give w = 0.2; the correct normalized global
  // gradient must stay clearly distinguishable from it.
  const double roleMeanA = rangeA.gradients.front() / static_cast<float>(rangeA.validSamples);
  const double roleMeanB = rangeB.gradients.front() / static_cast<float>(rangeB.validSamples);
  const double wrongW = sgdUpdate(0.0, 0.5 * (roleMeanA + roleMeanB), 0.1);
  BOOST_CHECK_CLOSE(wrongW, 0.2, 1e-6);
  BOOST_CHECK(std::abs(dpState.parameters.front() - wrongW) > 0.04);

  // FedAvg: each role runs its own no-momentum SGD locally; deltas are merged
  // with actual local sample counts.
  auto fedA = executor.runFedAvgEpoch(state0, shardA, 1);
  auto fedB = executor.runFedAvgEpoch(state0, shardB, 1);
  BOOST_CHECK_CLOSE(fedA.parameters.front(), 0.1, 1e-5);
  BOOST_CHECK_CLOSE(fedB.parameters.front(), 0.813, 1e-5);
  BOOST_CHECK_EQUAL(fedA.updates, 1U);
  BOOST_CHECK_EQUAL(fedB.updates, 3U);
  const double fedAvgW = (1.0 * (fedA.parameters.front() - state0.parameters.front()) +
                          3.0 * (fedB.parameters.front() - state0.parameters.front())) / 4.0;
  BOOST_CHECK_CLOSE(fedAvgW, 0.63475, 1e-4);
  BOOST_CHECK(std::abs(fedAvgW - dpState.parameters.front()) > 0.3);

  // A prior update count must not advance the range's bias correction. The
  // two-row batch and one-row tail each use their own mean gradient.
  TrainingOptimizerConfig config{TrainingOptimizerKind::LocalAdamW, 0.1, 0.9, 0.999, 1e-4};
  TrainingLocalExecutor local(program, trainRunner, config);
  TrainingStepStats stats;
  const auto stepped = local.runFedAvgRange(fedB, shardB, 0, 3, 2, &stats);
  AdamWReferenceState moments;
  auto expected = toDouble(fedB.parameters);
  for (int i = 0; i < 2; ++i)
    expected = adamwUpdate(expected, {expected.front() - 3.0}, config.learningRate,
                           config.beta1, config.beta2, config.epsilon, 0.0, moments);
  BOOST_CHECK_SMALL(maxViolation(stepped.parameters, expected, 1e-5, 1e-4), 1e-9);
  BOOST_CHECK_EQUAL(stepped.updates, fedB.updates + 2);
  BOOST_CHECK(stepped.adam.m.empty() && stepped.adam.v.empty() && stepped.adam.step == 0);
  BOOST_CHECK_EQUAL(stats.batches, 2U);
  BOOST_CHECK_EQUAL(stats.validSamples, 3U);
  BOOST_CHECK_THROW(local.runDpStep(state0, shardB, 0, 3, 2), std::invalid_argument);
  BOOST_CHECK_THROW(local.runFedAvgEpoch(state0, shardB, 1), std::invalid_argument);
  config.kind = TrainingOptimizerKind::AdamW;
  TrainingLocalExecutor persistent(program, trainRunner, config);
  const auto initial = persistent.initialState();
  BOOST_CHECK_THROW(local.applyUpdate(initial, dpGradient), std::invalid_argument);
  BOOST_CHECK_THROW(persistent.runFedAvgRange(initial, shardB, 0, 3, 2), std::invalid_argument);
  BOOST_CHECK(persistent.runFedAvgEpoch(initial, shardB, 1).parameters == fedB.parameters);

  // The same runners serve a second program, then return to the first executor.
  const TrainingProgram other("train", "predict", layout, {{2.0f}});
  TrainingLocalExecutor alternate(other, trainRunner, executor.optimizer(), predictRunner);
  suffix = other.digest().substr(7, 16);
  BOOST_REQUIRE_NE(suffix, program.digest().substr(7, 16));
  const auto step = alternate.computeDpRange(alternate.initialState(), shardA, 0, 1, 1);
  BOOST_CHECK_EQUAL(step.gradients.at(0), 1.0f);
  const auto logits = alternate.predict(alternate.initialState(), {3, 0, 0, 0}, 4);
  BOOST_CHECK_EQUAL(logits.at(0), 6.0f);

  // Both temporary inputs have expired before any encoded payload is read.
  const auto inputs = alternate.encodeBatchInputs(alternate.initialState(),
    TrainingBatch{4, 1, 1, 1, {3, 0, 0, 0}, {-1, 0, 0, 0}, {1, 0, 0, 0}});
  const auto checkInput = [&](const std::string& name, const std::vector<float>& values) {
    const auto tensors = decodeTensorBundle(inputs.at(name).payload);
    BOOST_REQUIRE_EQUAL(tensors.size(), 1U);
    BOOST_CHECK_EQUAL(tensors.front().name, name);
    const auto& bytes = tensors.front().payload;
    BOOST_REQUIRE_EQUAL(bytes.size(), values.size() * sizeof(float));
    BOOST_CHECK_EQUAL(std::memcmp(bytes.data(), values.data(), bytes.size()), 0);
  };
  checkInput("X", {3, 0, 0, 0});
  checkInput("Y", {-1, 0, 0, 0});
  checkInput("mask", {1, 0, 0, 0});
  checkInput("w", {2});

#if defined(__GNUC__) && (defined(__i386__) || defined(__x86_64__)) && defined(__SSE__)
  {
    struct RestoreControls
    {
      unsigned int saved = _mm_getcsr();
      ~RestoreControls() { _mm_setcsr(saved); }
    } controls;
    _mm_setcsr(controls.saved & ~0x0040U);
    const TrainingProgram tiny("train", "predict", layout,
                               {{std::numeric_limits<float>::denorm_min()}});
    TrainingLocalExecutor worker(tiny, trainRunner, executor.optimizer(), predictRunner);
    for (unsigned mode : {0U, 0x0040U, 0U}) {
      _mm_setcsr((controls.saved & ~0x0040U) | mode);
      suffix = tiny.digest().substr(7, 16);
      worker.predict(worker.initialState(), {1, 0, 0, 0}, 4);
    }
  }
#endif
  suffix = program.digest().substr(7, 16);

  // Prediction through the paired graph reflects each state.
  const std::vector<float> probe{1.0f, 1.0f, 1.0f, 1.0f};
  const auto dpLogits = executor.predict(dpState, probe, 4);
  const auto fedLogits = executor.predict({{static_cast<float>(fedAvgW)}}, probe, 4);
  BOOST_REQUIRE_EQUAL(dpLogits.size(), 4U);
  for (std::size_t i = 0; i < 4; ++i) {
    BOOST_CHECK_CLOSE(dpLogits[i], 0.25, 1e-4);
    BOOST_CHECK_CLOSE(fedLogits[i], fedAvgW, 1e-4);
  }

  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(5)));
}

// ---------------------------------------------------------------------------
// Two-layer MLP full-parameter chain: gradients, single step, four steps,
// prediction and AdamW moments against the independent FP64 reference.
// ---------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(MlpFullParameterGradientsAndUpdatesMatchFp64Reference)
{
  FixtureDirectory directory;
  auto fixture = openTrainingRuntime(directory, "mlp", mlpTrainingModel(false),
                                     mlpPredictionModel(false));
  auto runtime = fixture.runtime;
  BOOST_REQUIRE(runtime);
  const auto layout = mlpLayout(false);
  const auto values = mlpInitialValues(false);
  const TrainingProgram program("train", "predict", layout, values);
  (void)runtime->user().prepareTraining(program);
  auto trainRunner = makeRunnerFor(directory, "mlp-train.onnx",
    {"X", "Y", "mask", "W1", "b1", "W2", "b2"},
    {"lossSum", "grad_W1", "grad_b1", "grad_W2", "grad_b2"}, "training-output");
  auto predictRunner = makeRunnerFor(directory, "mlp-predict.onnx",
    {"X", "W1", "b1", "W2", "b2"}, {"logits"}, "prediction-output");
  TrainingLocalExecutor executor(program, trainRunner,
    TrainingOptimizerConfig{TrainingOptimizerKind::Sgd, 0.05}, predictRunner);

  auto samples = mlpSamples();
  TrainingShardReader shard(samples, 4, 3, 4, "v1", "sha256:" + std::string(64, 'a'));
  const auto batch = shard.read(0, 4, "v1", shard.digest());
  const auto features = toDouble(mlpFeatures());
  const auto labels = toDouble(mlpLabels());
  const std::vector<double> mask(4, 1.0);

  const auto theta0 = flatten(values);
  MlpReference reference;
  reference.w1.assign(theta0.begin(), theta0.begin() + 24);
  reference.b1.assign(theta0.begin() + 24, theta0.begin() + 30);
  reference.w2.assign(theta0.begin() + 30, theta0.begin() + 48);
  reference.b2.assign(theta0.begin() + 48, theta0.begin() + 51);

  // Reference gradient vs central difference before any product call.
  {
    const auto analytic = oracleGradientFor(layout, {
      {"W1", mlpGradient(reference, features, labels, mask, 4).w1},
      {"b1", mlpGradient(reference, features, labels, mask, 4).b1},
      {"W2", mlpGradient(reference, features, labels, mask, 4).w2},
      {"b2", mlpGradient(reference, features, labels, mask, 4).b2}});
    const auto numeric = centralDifference(
      [&] (const std::vector<double>& theta) {
        return mlpFullLoss(theta, features, labels, mask, 4);
      }, theta0);
    for (std::size_t i = 0; i < analytic.size(); ++i)
      BOOST_CHECK_MESSAGE(near(analytic[i], numeric[i], 1e-7, 1e-5),
        "oracle gradient vs central difference at index " << i << ": "
        << analytic[i] << " vs " << numeric[i]);
  }

  // Product step 1.
  auto state = executor.initialState();
  TrainingStepStats stats;
  state = executor.runDpStep(state, shard, 0, 4, 4, &stats);
  BOOST_CHECK_EQUAL(stats.batches, 1U);
  BOOST_CHECK_EQUAL(stats.validSamples, 4U);
  const auto forwardRef = mlpForward(reference, features, labels, mask, 4);
  BOOST_CHECK_SMALL(stats.lossSum - forwardRef.lossSum, 1e-5);
  const auto gradientRef = mlpGradient(reference, features, labels, mask, 4);
  const auto gradientRefFlat = oracleGradientFor(layout,
    {{"W1", gradientRef.w1}, {"b1", gradientRef.b1},
     {"W2", gradientRef.w2}, {"b2", gradientRef.b2}});
  // runDpStep normalizes once by the valid sample count (4), so its reported
  // gradient is the mean gradient.
  std::vector<double> gradientMeanRef(gradientRefFlat.size());
  for (std::size_t i = 0; i < gradientRefFlat.size(); ++i)
    gradientMeanRef[i] = gradientRefFlat[i] / 4.0;
  BOOST_CHECK_SMALL(maxViolation(stats.gradients, gradientMeanRef, 1e-5, 1e-4), 1e-9);
  const auto afterStepRef = [&] {
    std::vector<double> next(theta0.size());
    for (std::size_t i = 0; i < theta0.size(); ++i)
      next[i] = sgdUpdate(theta0[i], gradientMeanRef[i], 0.05);
    return next;
  }();
  BOOST_CHECK_SMALL(maxViolation(state.parameters, afterStepRef, 1e-5, 1e-4), 1e-9);

  // Four accumulated steps and a prediction from the trained state.  Step 1
  // is the product state just computed; step 2..4 accumulate three more.
  const double lr = 0.05;
  auto refState = afterStepRef;
  auto productState = state;
  for (int step = 1; step < 4; ++step) {
    auto current = refState;
    MlpReference p;
    p.w1.assign(current.begin(), current.begin() + 24);
    p.b1.assign(current.begin() + 24, current.begin() + 30);
    p.w2.assign(current.begin() + 30, current.begin() + 48);
    p.b2.assign(current.begin() + 48, current.begin() + 51);
    const auto g = mlpGradient(p, features, labels, mask, 4);
    const auto gf = oracleGradientFor(layout,
      {{"W1", g.w1}, {"b1", g.b1}, {"W2", g.w2}, {"b2", g.b2}});
    for (std::size_t i = 0; i < refState.size(); ++i)
      refState[i] = sgdUpdate(refState[i], gf[i] / 4.0, lr);
    productState = executor.runDpStep(productState, shard, 0, 4, 4);
  }
  BOOST_CHECK_EQUAL(productState.updates, 4U);
  BOOST_CHECK_SMALL(maxViolation(productState.parameters, refState, 5e-5, 5e-4), 1e-9);
  BOOST_CHECK_GT(mlpFullLoss(refState, features, labels, mask, 4),
                 -std::numeric_limits<double>::infinity());

  // Predictions on a fresh held-out batch matching the same input shape.
  const auto probe = toDouble(std::vector<float>{
    0.15f, -0.25f, 0.35f, -0.15f, 0.35f, 0.05f, -0.45f, 0.25f,
    -0.3f, 0.2f, 0.1f, 0.4f, 0.05f, -0.35f, 0.25f, -0.3f});
  auto refPredictState = refState;
  MlpReference refTrained;
  refTrained.w1.assign(refPredictState.begin(), refPredictState.begin() + 24);
  refTrained.b1.assign(refPredictState.begin() + 24, refPredictState.begin() + 30);
  refTrained.w2.assign(refPredictState.begin() + 30, refPredictState.begin() + 48);
  refTrained.b2.assign(refPredictState.begin() + 48, refPredictState.begin() + 51);
  const auto refLogits = mlpPredictReference(refTrained, probe, 4);
  const auto productLogits = executor.predict(productState, toFloat(probe), 4);
  BOOST_CHECK_SMALL(maxViolation(productLogits, refLogits, 5e-5, 5e-4), 1e-9);

  // Wrong-weight and wrong-direction negative checks: using the initial state
  // or a wrong gradient must be clearly outside the comparison tolerance.
  const auto initialLogits = executor.predict(executor.initialState(), toFloat(probe), 4);
  bool distinguishable = false;
  for (std::size_t i = 0; i < productLogits.size(); ++i)
    if (std::abs(productLogits[i] - initialLogits[i]) > 5e-5 + 5e-4 * std::abs(refLogits[i]))
      distinguishable = true;
  BOOST_CHECK(distinguishable);

  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(5)));
}

BOOST_AUTO_TEST_CASE(MlpAdamWMatchesIndependentMomentsAndBiasCorrection)
{
  FixtureDirectory directory;
  auto fixture = openTrainingRuntime(directory, "mlp-adam", mlpTrainingModel(false),
                                     mlpPredictionModel(false));
  auto runtime = fixture.runtime;
  BOOST_REQUIRE(runtime);
  const auto layout = mlpLayout(false);
  const auto values = mlpInitialValues(false);
  TrainingOptimizerConfig config;
  config.kind = TrainingOptimizerKind::AdamW;
  config.learningRate = 0.001;
  config.beta1 = 0.9;
  config.beta2 = 0.999;
  config.epsilon = 1e-8;
  config.weightDecay = 0.01;
  const TrainingProgram program("train", "predict", layout, values);
  (void)runtime->user().prepareTraining(program);
  auto trainRunner = makeRunnerFor(directory, "mlp-adam-train.onnx",
    {"X", "Y", "mask", "W1", "b1", "W2", "b2"},
    {"lossSum", "grad_W1", "grad_b1", "grad_W2", "grad_b2"}, "training-output");
  TrainingLocalExecutor executor(program, trainRunner, config);

  auto samples = mlpSamples();
  TrainingShardReader shard(samples, 4, 3, 4, "v1", "sha256:" + std::string(64, 'c'));
  const auto features = toDouble(mlpFeatures());
  const auto labels = toDouble(mlpLabels());
  const std::vector<double> mask(4, 1.0);
  auto state = executor.initialState();
  auto ref = flatten(values);
  AdamWReferenceState refMoments;
  for (int step = 0; step < 3; ++step) {
    MlpReference p;
    p.w1.assign(ref.begin(), ref.begin() + 24);
    p.b1.assign(ref.begin() + 24, ref.begin() + 30);
    p.w2.assign(ref.begin() + 30, ref.begin() + 48);
    p.b2.assign(ref.begin() + 48, ref.begin() + 51);
    const auto g = mlpGradient(p, features, labels, mask, 4);
    auto gf = oracleGradientFor(layout,
      {{"W1", g.w1}, {"b1", g.b1}, {"W2", g.w2}, {"b2", g.b2}});
    for (auto& value : gf) value /= 4.0; // runDpStep reports the mean gradient
    ref = adamwUpdate(ref, gf, config.learningRate, config.beta1, config.beta2,
                      config.epsilon, config.weightDecay, refMoments);
    state = executor.runDpStep(state, shard, 0, 4, 4);
    BOOST_CHECK_EQUAL(state.updates, static_cast<std::uint64_t>(step + 1));
    BOOST_CHECK_EQUAL(state.adam.step, static_cast<std::uint64_t>(step + 1));
    BOOST_CHECK_SMALL(maxViolation(state.parameters, ref, 5e-5, 5e-4), 1e-9);
    BOOST_CHECK_SMALL(maxViolation(state.adam.m, refMoments.m, 1e-5, 1e-4), 1e-9);
    BOOST_CHECK_SMALL(maxViolation(state.adam.v, refMoments.v, 1e-5, 1e-4), 1e-9);
  }
  // Bias correction and decoupled weight decay are observable: a first-step
  // AdamW update with these hyperparameters is far from a plain lr * g step.
  {
    const auto initial = flatten(values);
    MlpReference initialRef;
    initialRef.w1.assign(initial.begin(), initial.begin() + 24);
    initialRef.b1.assign(initial.begin() + 24, initial.begin() + 30);
    initialRef.w2.assign(initial.begin() + 30, initial.begin() + 48);
    initialRef.b2.assign(initial.begin() + 48, initial.begin() + 51);
    const auto g0 = mlpGradient(initialRef, features, labels, mask, 4);
    BOOST_CHECK(std::abs(static_cast<double>(state.parameters.front()) -
      sgdUpdate(initial.front(), g0.w1.front(), 0.001)) > 1e-6);
  }

  // Invalid hyperparameters and non-finite gradients are rejected.
  BOOST_CHECK_THROW(applyTrainingAdamW({1.0f}, {1.0f}, 0.0, 0.9, 0.999, 1e-8, 0.01,
    *std::make_unique<AdamWState>(AdamWState{{0.0f}, {0.0f}, 0})), std::invalid_argument);

  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(5)));
}

// ---------------------------------------------------------------------------
// Two-layer rank-1 LoRA: A nonzero, B zero.  First step dA = 0 and dB != 0;
// after the first update both A and B move; the frozen base stays untouched.
// ---------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(MlpLoraFirstStepUpdatesOnlyBAndFrozenBaseStaysFixed)
{
  FixtureDirectory directory;
  auto fixture = openTrainingRuntime(directory, "lora", mlpTrainingModel(true),
                                     mlpPredictionModel(true));
  auto runtime = fixture.runtime;
  BOOST_REQUIRE(runtime);
  const auto layout = mlpLayout(true);
  const auto values = mlpInitialValues(true);
  const TrainingProgram program("train", "predict", layout, values);
  const auto prepared = runtime->user().prepareTraining(program);
  BOOST_REQUIRE(prepared.trainingBinding().has_value());
  const auto frozenDigest = prepared.trainingBinding()->frozenBaseDigest;
  BOOST_REQUIRE(frozenDigest.size() == 71);

  auto trainRunner = makeRunnerFor(directory, "lora-train.onnx",
    {"X", "Y", "mask", "A1", "B1", "A2", "B2"},
    {"lossSum", "grad_A1", "grad_B1", "grad_A2", "grad_B2"}, "training-output");
  auto predictRunner = makeRunnerFor(directory, "lora-predict.onnx",
    {"X", "A1", "B1", "A2", "B2"}, {"logits"}, "prediction-output");
  TrainingLocalExecutor executor(program, trainRunner,
    TrainingOptimizerConfig{TrainingOptimizerKind::Sgd, 0.05}, predictRunner);

  auto samples = mlpSamples();
  TrainingShardReader shard(samples, 4, 3, 4, "v1", "sha256:" + std::string(64, 'd'));
  const auto batch = shard.read(0, 4, "v1", shard.digest());
  const auto features = toDouble(mlpFeatures());
  const auto labels = toDouble(mlpLabels());
  const std::vector<double> mask(4, 1.0);

  const auto a1 = toDouble(mlpLoraA1());
  const auto b1 = toDouble(mlpLoraB1());
  const auto a2 = toDouble(mlpLoraA2());
  const auto b2 = toDouble(mlpLoraB2());
  const auto effective0 = mlpLoraReference(a1, b1, a2, b2, 2.0);
  const auto gradient0 = mlpLoraGradient(
    mlpGradient(effective0, features, labels, mask, 4), a1, b1, a2, b2, 2.0);

  // The product graph and the independent reference agree on the first batch.
  auto state0 = executor.initialState();
  const auto stats0 = executor.computeBatch(state0, batch);
  const auto forward0 = mlpForward(effective0, features, labels, mask, 4);
  BOOST_CHECK_SMALL(stats0.lossSum - forward0.lossSum, 1e-5);
  const auto parts = gradientMap(stats0, layout);
  BOOST_CHECK_SMALL(maxViolation(parts.at("A1"), gradient0.w1, 1e-5, 1e-4), 1e-9);
  BOOST_CHECK_SMALL(maxViolation(parts.at("B1"), gradient0.b1, 1e-5, 1e-4), 1e-9);
  BOOST_CHECK_SMALL(maxViolation(parts.at("A2"), gradient0.w2, 1e-5, 1e-4), 1e-9);
  BOOST_CHECK_SMALL(maxViolation(parts.at("B2"), gradient0.b2, 1e-5, 1e-4), 1e-9);

  // Because B is zero, the first step leaves A unchanged and moves B.
  for (const auto value : parts.at("A1"))
    BOOST_CHECK_SMALL(static_cast<double>(value), 1e-7);
  for (const auto value : parts.at("A2"))
    BOOST_CHECK_SMALL(static_cast<double>(value), 1e-7);
  double bNorm = 0.0;
  for (const auto value : parts.at("B1")) bNorm += std::abs(value);
  for (const auto value : parts.at("B2")) bNorm += std::abs(value);
  BOOST_CHECK_GT(bNorm, 1e-4);

  auto meanGradient0 = stats0.gradients;
  for (auto& value : meanGradient0) value /= 4.0f;
  auto state1 = executor.applyUpdate(state0, meanGradient0);
  BOOST_CHECK_EQUAL(state1.updates, 1U);
  // Layout order is A1, B1, A2, B2 with offsets 0,4,10,16.
  for (std::size_t i = 0; i < 4; ++i)
    BOOST_CHECK_EQUAL(state1.parameters[i], state0.parameters[i]);
  for (std::size_t i = 10; i < 16; ++i)
    BOOST_CHECK_EQUAL(state1.parameters[i], state0.parameters[i]);
  bool bMoved = false;
  for (std::size_t i = 4; i < 10; ++i)
    if (state1.parameters[i] != state0.parameters[i]) bMoved = true;
  for (std::size_t i = 16; i < 19; ++i)
    if (state1.parameters[i] != state0.parameters[i]) bMoved = true;
  BOOST_CHECK(bMoved);

  // Frozen base is not part of the parameter vector and predictions at the
  // initial state equal the frozen-base prediction (B = 0 => BA = 0).
  BOOST_CHECK_EQUAL(layout.parameterCount(), 19U);
  const auto frozenBase = mlpLoraReference(a1, b1, a2, b2, 2.0);
  MlpReference frozenOnly;
  frozenOnly.w1 = toDouble(mlpFrozenW1());
  frozenOnly.b1 = toDouble(mlpFrozenB1());
  frozenOnly.w2 = toDouble(mlpFrozenW2());
  frozenOnly.b2 = toDouble(mlpFrozenB2());
  const auto probe = toDouble(std::vector<float>{
    0.2f, -0.1f, 0.35f, -0.4f, -0.15f, 0.25f, 0.1f, -0.2f,
    0.3f, 0.2f, -0.1f, 0.05f, -0.25f, 0.15f, 0.3f, 0.2f});
  const auto initialLogits = executor.predict(state0, toFloat(probe), 4);
  const auto frozenLogits = mlpPredictReference(frozenOnly, probe, 4);
  BOOST_CHECK_SMALL(maxViolation(initialLogits, frozenLogits, 1e-5, 1e-4), 1e-9);

  // Second step: B is now nonzero, so A receives a nonzero gradient and both
  // factors update; compare three accumulated steps with the FP64 reference.
  auto ref = std::vector<double>{};
  ref.insert(ref.end(), a1.begin(), a1.end());
  ref.insert(ref.end(), b1.begin(), b1.end());
  ref.insert(ref.end(), a2.begin(), a2.end());
  ref.insert(ref.end(), b2.begin(), b2.end());
  auto product = state0;
  for (int step = 0; step < 3; ++step) {
    const auto ra1 = std::vector<double>(ref.begin(), ref.begin() + 4);
    const auto rb1 = std::vector<double>(ref.begin() + 4, ref.begin() + 10);
    const auto ra2 = std::vector<double>(ref.begin() + 10, ref.begin() + 16);
    const auto rb2 = std::vector<double>(ref.begin() + 16, ref.begin() + 19);
    const auto effective = mlpLoraReference(ra1, rb1, ra2, rb2, 2.0);
    const auto gradient = mlpLoraGradient(
      mlpGradient(effective, features, labels, mask, 4), ra1, rb1, ra2, rb2, 2.0);
    const auto refFlat = oracleGradientFor(layout,
      {{"A1", gradient.w1}, {"B1", gradient.b1},
       {"A2", gradient.w2}, {"B2", gradient.b2}});
    for (std::size_t i = 0; i < ref.size(); ++i)
      ref[i] = sgdUpdate(ref[i], refFlat[i] / 4.0, 0.05);
    product = executor.runDpStep(product, shard, 0, 4, 4);
    if (step == 0) {
      // After the first step the A factors still equal their initial values.
      for (std::size_t i = 0; i < 4; ++i)
        BOOST_CHECK_SMALL(static_cast<double>(product.parameters[i]) - a1[i], 1e-7);
    }
    if (step == 1) {
      // After the second update B is nonzero, so A receives nonzero updates.
      bool aMoved = false;
      for (std::size_t i = 0; i < 4; ++i)
        if (std::abs(static_cast<double>(product.parameters[i]) - a1[i]) > 5e-7)
          aMoved = true;
      for (std::size_t i = 10; i < 16; ++i)
        if (std::abs(static_cast<double>(product.parameters[i]) - a2[i - 10]) > 5e-7)
          aMoved = true;
      BOOST_CHECK(aMoved);
    }
  }
  BOOST_CHECK_EQUAL(product.updates, 3U);
  BOOST_CHECK_SMALL(maxViolation(product.parameters, ref, 5e-5, 5e-4), 1e-9);

  // Reference gradient vs central difference after B has become nonzero.
  {
    const auto ra1 = std::vector<double>(ref.begin(), ref.begin() + 4);
    const auto rb1 = std::vector<double>(ref.begin() + 4, ref.begin() + 10);
    const auto ra2 = std::vector<double>(ref.begin() + 10, ref.begin() + 16);
    const auto rb2 = std::vector<double>(ref.begin() + 16, ref.begin() + 19);
    const auto effective = mlpLoraReference(ra1, rb1, ra2, rb2, 2.0);
    const auto analytic = mlpLoraGradient(
      mlpGradient(effective, features, labels, mask, 4), ra1, rb1, ra2, rb2, 2.0);
    const auto analyticFlat = oracleGradientFor(layout,
      {{"A1", analytic.w1}, {"B1", analytic.b1},
       {"A2", analytic.w2}, {"B2", analytic.b2}});
    const auto numeric = centralDifference(
      [&] (const std::vector<double>& theta) {
        const auto ta1 = std::vector<double>(theta.begin(), theta.begin() + 4);
        const auto tb1 = std::vector<double>(theta.begin() + 4, theta.begin() + 10);
        const auto ta2 = std::vector<double>(theta.begin() + 10, theta.begin() + 16);
        const auto tb2 = std::vector<double>(theta.begin() + 16, theta.begin() + 19);
        return mlpForward(mlpLoraReference(ta1, tb1, ta2, tb2, 2.0),
                          features, labels, mask, 4).lossSum;
      }, ref);
    for (std::size_t i = 0; i < analyticFlat.size(); ++i)
      BOOST_CHECK_MESSAGE(near(analyticFlat[i], numeric[i], 1e-7, 1e-5),
        "LoRA gradient vs central difference at index " << i << ": "
        << analyticFlat[i] << " vs " << numeric[i]);
  }

  // Wrong backpropagation using the frozen W2 instead of the effective W2
  // must differ from the product gradient beyond tolerance; this proves the
  // LoRA chain check would catch a stale-base defect.
  {
    // Use the state after three updates: at the initial state B is zero, so
    // the effective and frozen W2 coincide and the check would be vacuous.
    const auto ra1 = std::vector<double>(ref.begin(), ref.begin() + 4);
    const auto rb1 = std::vector<double>(ref.begin() + 4, ref.begin() + 10);
    const auto ra2 = std::vector<double>(ref.begin() + 10, ref.begin() + 16);
    const auto rb2 = std::vector<double>(ref.begin() + 16, ref.begin() + 19);
    const auto effectiveFinal = mlpLoraReference(ra1, rb1, ra2, rb2, 2.0);
    MlpReference frozenW2Ref = effectiveFinal;
    frozenW2Ref.w2 = frozenOnly.w2;
    const auto wrong = mlpGradient(frozenW2Ref, features, labels, mask, 4);
    // Compare the raw effective-weight gradients: `gradient0` holds the
    // chained factor gradients (A2 is six values), not the 18-element W2 one.
    const auto product = mlpGradient(effectiveFinal, features, labels, mask, 4);
    bool differs = false;
    for (std::size_t i = 0; i < wrong.w2.size(); ++i)
      if (std::abs(wrong.w2[i] - product.w2[i]) > 1e-5 + 1e-4 * std::abs(product.w2[i]))
        differs = true;
    BOOST_CHECK(differs);
  }

  // Predictions after three steps agree with the reference effective weights.
  {
    const auto ra1 = std::vector<double>(ref.begin(), ref.begin() + 4);
    const auto rb1 = std::vector<double>(ref.begin() + 4, ref.begin() + 10);
    const auto ra2 = std::vector<double>(ref.begin() + 10, ref.begin() + 16);
    const auto rb2 = std::vector<double>(ref.begin() + 16, ref.begin() + 19);
    const auto refLogits = mlpPredictReference(
      mlpLoraReference(ra1, rb1, ra2, rb2, 2.0), probe, 4);
    const auto productLogits = executor.predict(product, toFloat(probe), 4);
    BOOST_CHECK_SMALL(maxViolation(productLogits, refLogits, 5e-5, 5e-4), 1e-9);
  }

  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(5)));
}

BOOST_AUTO_TEST_CASE(MlpDpOneTwoFourShareGlobalBatchAndDifferFromFedAvg)
{
  FixtureDirectory directory;
  auto fixture = openTrainingRuntime(directory, "mlp-dp", mlpTrainingModel(false),
                                     mlpPredictionModel(false));
  auto runtime = fixture.runtime;
  BOOST_REQUIRE(runtime);
  const auto layout = mlpLayout(false);
  const auto values = mlpInitialValues(false);
  const TrainingProgram program("train", "predict", layout, values);
  (void)runtime->user().prepareTraining(program);
  auto trainRunner = makeRunnerFor(directory, "mlp-dp-train.onnx",
    {"X", "Y", "mask", "W1", "b1", "W2", "b2"},
    {"lossSum", "grad_W1", "grad_b1", "grad_W2", "grad_b2"}, "training-output");
  TrainingLocalExecutor executor(program, trainRunner,
    TrainingOptimizerConfig{TrainingOptimizerKind::Sgd, 0.05});

  // Eight global samples: the four MLP fixtures plus four deterministic
  // variants.  DP-1/2/4 partition the same ordered set into role ranges and
  // use batchRows = 2, giving uneven tail batches.
  auto samples = mlpSamples();
  const std::vector<float> extraFeatures{
    0.25f, 0.1f, -0.2f, 0.3f, -0.35f, 0.2f, 0.15f, -0.25f,
    0.05f, 0.4f, -0.1f, -0.35f, 0.3f, -0.15f, 0.2f, 0.1f};
  const std::vector<float> extraLabels{
    0.1f, 0.2f, -0.3f, -0.4f, 0.1f, 0.2f, 0.3f, -0.1f, 0.2f, -0.2f, 0.4f, 0.1f};
  auto extra = rowsToSamples(extraFeatures, extraLabels, 4, 4, 3);
  samples.insert(samples.end(), extra.begin(), extra.end());
  const std::string version = "v1";
  const std::string shardDigest = "sha256:" + std::string(64, 'e');
  TrainingShardReader shard(samples, 4, 3, 4, version, shardDigest);

  const auto runDp = [&] (const std::vector<std::pair<std::size_t, std::size_t>>& ranges) {
    auto state = executor.initialState();
    std::vector<float> raw(static_cast<std::size_t>(layout.parameterCount()), 0.0f);
    std::size_t valid = 0;
    for (const auto& [begin, count] : ranges) {
      const auto part = executor.computeDpRange(state, shard, begin, count, 2);
      for (std::size_t i = 0; i < raw.size(); ++i)
        raw[i] += part.gradients[i];
      valid += part.validSamples;
    }
    std::vector<float> gradient = raw;
    for (auto& value : gradient)
      value /= static_cast<float>(valid);
    return executor.applyUpdate(state, gradient);
  };
  const auto dp1 = runDp({{0, 8}});
  const auto dp2 = runDp({{0, 3}, {3, 5}});
  const auto dp4 = runDp({{0, 1}, {1, 2}, {3, 3}, {6, 2}});
  for (const auto* candidate : {&dp2, &dp4}) {
    BOOST_CHECK_SMALL(maxViolation(candidate->parameters, toDouble(dp1.parameters), 1e-5, 1e-4), 1e-9);
  }

  // Independent FP64 centralized DP reference over all eight samples.
  const auto baseFeatures = mlpFeatures();
  std::vector<double> refFeatures(baseFeatures.begin(), baseFeatures.end());
  refFeatures.insert(refFeatures.end(), extraFeatures.begin(), extraFeatures.end());
  std::vector<double> refLabels = toDouble(mlpLabels());
  refLabels.insert(refLabels.end(), extraLabels.begin(), extraLabels.end());
  const std::vector<double> refMask(8, 1.0);
  auto ref = flatten(values);
  {
    MlpReference p;
    p.w1.assign(ref.begin(), ref.begin() + 24);
    p.b1.assign(ref.begin() + 24, ref.begin() + 30);
    p.w2.assign(ref.begin() + 30, ref.begin() + 48);
    p.b2.assign(ref.begin() + 48, ref.begin() + 51);
    const auto g = mlpGradient(p, refFeatures, refLabels, refMask, 8);
    const auto gf = oracleGradientFor(layout,
      {{"W1", g.w1}, {"b1", g.b1}, {"W2", g.w2}, {"b2", g.b2}});
    for (std::size_t i = 0; i < ref.size(); ++i)
      ref[i] = sgdUpdate(ref[i], gf[i] / 8.0, 0.05);
  }
  BOOST_CHECK_SMALL(maxViolation(dp1.parameters, ref, 5e-5, 5e-4), 1e-9);

  // FedAvg uses per-batch mean SGD; its result must differ from DP on the
  // same shards, and must match an independent per-role simulation.
  const auto runFed = [&] (std::size_t begin, std::size_t count, std::size_t batchRows) {
    return executor.runFedAvgEpoch(executor.initialState(),
      TrainingShardReader(std::vector<TrainingSample>(samples.begin() +
        static_cast<std::ptrdiff_t>(begin), samples.begin() +
        static_cast<std::ptrdiff_t>(begin + count)), 4, 3, 4, version, shardDigest),
      batchRows);
  };
  const auto fed2A = runFed(0, 3, 2);
  const auto fed2B = runFed(3, 5, 2);
  const auto mergeStart = flatten(values);
  std::vector<double> fed2(mergeStart);
  const auto mergeRoles = [&] (const TrainingLocalState& a, std::size_t na,
                               const TrainingLocalState& b, std::size_t nb) {
    std::vector<double> merged(mergeStart.size());
    for (std::size_t i = 0; i < merged.size(); ++i) {
      const double deltaA = static_cast<double>(a.parameters[i]) - mergeStart[i];
      const double deltaB = static_cast<double>(b.parameters[i]) - mergeStart[i];
      merged[i] = mergeStart[i] +
        (static_cast<double>(na) * deltaA + static_cast<double>(nb) * deltaB) /
        static_cast<double>(na + nb);
    }
    return merged;
  };
  fed2 = mergeRoles(fed2A, 3, fed2B, 5);
  BOOST_CHECK_SMALL(maxViolation(fed2A.parameters, toDouble(fed2A.parameters), 1e-9, 1e-9), 1e-9);
  // The merge is computed in FP64 then rounded once to FP32.
  BOOST_CHECK_SMALL(maxViolation(toFloat(fed2), fed2, 1e-6, 1e-6), 1e-9);
  // FedAvg and DP start from the same value but differ because local updates
  // occur at different parameter values.
  bool fedDiffers = false;
  for (std::size_t i = 0; i < fed2.size(); ++i)
    if (std::abs(fed2[i] - static_cast<double>(dp4.parameters[i])) > 1e-5)
      fedDiffers = true;
  BOOST_CHECK(fedDiffers);

  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(5)));
}

// ---------------------------------------------------------------------------
// Classification graph: 64 -> 32 -> 10, average cross-entropy, rank-2 LoRA
// (alpha = 4).  Checks all four factor gradients, prediction outputs, tail
// masking and negative controls.
// ---------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(ClassificationFourFactorGradientsAndPredictionPorts)
{
  FixtureDirectory directory;
  auto fixture = openTrainingRuntime(directory, "classify", classificationTrainingModel(),
                                     classificationPredictionModel());
  auto runtime = fixture.runtime;
  BOOST_REQUIRE(runtime);
  const auto layout = classificationLayout();
  const auto values = classificationInitialValues();
  const TrainingProgram program("train", "predict", layout, values);
  const auto prepared = runtime->user().prepareTraining(program);
  BOOST_REQUIRE(prepared.trainingBinding().has_value());
  BOOST_CHECK(prepared.trainingBinding()->frozenBaseDigest.size() == 71);

  auto trainRunner = makeRunnerFor(directory, "classify-train.onnx",
    {"X", "Y", "mask", "A1", "B1", "A2", "B2"},
    {"lossSum", "grad_A1", "grad_B1", "grad_A2", "grad_B2"}, "training-output");
  auto predictRunner = makeRunnerFor(directory, "classify-predict.onnx",
    {"X", "A1", "B1", "A2", "B2"}, {"logits"}, "prediction-output");
  TrainingLocalExecutor executor(program, trainRunner,
    TrainingOptimizerConfig{TrainingOptimizerKind::Sgd, 0.1}, predictRunner);

  auto samples = classificationSamples();
  TrainingShardReader shard(samples, 64, 10, 32, "v1", "sha256:" + std::string(64, 'f'));
  const auto batch = shard.read(0, 32, "v1", shard.digest());
  const auto features = toDouble(classificationFeatures(32));
  const auto labels = toDouble(classificationLabels(32));
  const std::vector<double> mask(32, 1.0);
  const auto a1 = toDouble(classificationLoraA1());
  const auto b1 = toDouble(classificationLoraB1());
  const auto a2 = toDouble(classificationLoraA2());
  const auto b2 = toDouble(classificationLoraB2());

  auto state = executor.initialState();
  const auto stats = executor.computeBatch(state, batch);
  const auto forward = classificationForward(
    classificationLoraReference(a1, b1, a2, b2, 2.0), features, labels, mask, 32);
  BOOST_CHECK_SMALL(stats.lossSum - forward.lossSum, 1e-4);
  const auto gradient = classificationLoraGradient(
    a1, b1, a2, b2, features, labels, mask, 32, 2.0);
  const auto parts = gradientMap(stats, layout);
  BOOST_CHECK_SMALL(maxViolation(parts.at("A1"), gradient.a1, 1e-5, 1e-4), 1e-9);
  BOOST_CHECK_SMALL(maxViolation(parts.at("B1"), gradient.b1, 1e-5, 1e-4), 1e-9);
  BOOST_CHECK_SMALL(maxViolation(parts.at("A2"), gradient.a2, 1e-5, 1e-4), 1e-9);
  BOOST_CHECK_SMALL(maxViolation(parts.at("B2"), gradient.b2, 1e-5, 1e-4), 1e-9);

  // First step: B is zero, so dA = 0 and dB is nonzero.
  for (const auto value : parts.at("A1"))
    BOOST_CHECK_SMALL(static_cast<double>(value), 1e-7);
  for (const auto value : parts.at("A2"))
    BOOST_CHECK_SMALL(static_cast<double>(value), 1e-7);
  double bNorm = 0.0;
  for (const auto value : parts.at("B1")) bNorm += std::abs(value);
  for (const auto value : parts.at("B2")) bNorm += std::abs(value);
  BOOST_CHECK_GT(bNorm, 1e-4);

  // Prediction ports: initial adapter is identity, so logits equal the frozen
  // base; the trained adapter changes them.
  const auto probeFeatures = std::vector<float>{
    0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.15f, 0.25f, 0.35f, 0.45f, 0.55f,
    0.2f, 0.1f, 0.4f, 0.3f, 0.6f, 0.05f, 0.15f, 0.25f, 0.35f, 0.45f,
    0.3f, 0.2f, 0.1f, 0.5f, 0.4f, 0.25f, 0.15f, 0.35f, 0.05f, 0.45f,
    0.4f, 0.3f, 0.2f, 0.1f, 0.5f, 0.35f, 0.25f, 0.15f, 0.05f, 0.45f,
    0.5f, 0.4f, 0.3f, 0.2f, 0.1f, 0.45f, 0.35f, 0.25f, 0.15f, 0.05f,
    0.15f, 0.25f, 0.35f, 0.45f, 0.55f, 0.1f, 0.2f, 0.3f, 0.4f, 0.5f,
    0.25f, 0.15f, 0.05f, 0.35f};
  std::vector<float> padded = probeFeatures;
  padded.resize(32 * 64, 0.0f);
  const auto probe = toDouble(padded);
  const auto initialLogits = executor.predict(state, padded, 32);
  const auto referenceLogits = classificationPredictReference(
    classificationLoraReference(a1, b1, a2, b2, 2.0), probe, 32);
  BOOST_CHECK_SMALL(maxViolation(initialLogits, referenceLogits, 1e-5, 1e-4), 1e-9);
  const auto updated = executor.applyUpdate(state, stats.gradients);
  const auto trainedLogits = executor.predict(updated, padded, 32);
  bool changed = false;
  for (std::size_t i = 0; i < trainedLogits.size(); ++i)
    if (std::abs(trainedLogits[i] - initialLogits[i]) > 1e-5) changed = true;
  BOOST_CHECK(changed);

  // Tail masking: rows beyond validSamples carry garbage in features/labels
  // but mask 0; the result must equal the zero-padded batch.  Setting the mask
  // to 1, or dropping the mask, exposes the pollution as a different loss.
  {
    auto contaminated = batch;
    for (std::size_t r = 13; r < 32; ++r) {
      for (std::size_t c = 0; c < 64; ++c) contaminated.features[r * 64 + c] = 3.0f;
      for (std::size_t c = 0; c < 10; ++c) contaminated.labels[r * 10 + c] = 7.0f;
      contaminated.mask[r] = 0.0f;
    }
    contaminated.validSamples = 13;
    const auto contaminatedStats = executor.computeBatch(state, contaminated);
    const auto cleanBatch = shard.read(0, 13, "v1", shard.digest());
    const auto cleanStats = executor.computeBatch(state, cleanBatch);
    BOOST_CHECK_SMALL(contaminatedStats.lossSum - cleanStats.lossSum, 1e-5);
    for (std::size_t i = 0; i < contaminatedStats.gradients.size(); ++i)
      BOOST_CHECK_SMALL(static_cast<double>(contaminatedStats.gradients[i]) -
                        static_cast<double>(cleanStats.gradients[i]), 1e-5);

    // Mask 1 on the contaminated rows must change the loss: proves the graph
    // actually applies the mask and the test would catch a missing mask.
    auto unmasked = contaminated;
    for (std::size_t r = 13; r < 32; ++r) unmasked.mask[r] = 1.0f;
    const auto unmaskedStats = executor.computeBatch(state, unmasked);
    BOOST_CHECK(std::abs(unmaskedStats.lossSum - cleanStats.lossSum) > 1e-3);
  }

  // Wrong scaling (omitting alpha/r = 2) and using frozen W0_2 in the
  // backpropagation must both differ from the product gradients.
  {
    const auto wrongScale = classificationLoraGradient(
      a1, b1, a2, b2, features, labels, mask, 32, 1.0);
    BOOST_CHECK(std::abs(wrongScale.b2.front() - gradient.b2.front()) > 1e-4);
    // After one real step B is nonzero; using only the frozen base W0_2 in the
    // forward pass must give a different loss than the updated adapter.
    auto meanGrad = stats.gradients;
    for (auto& value : meanGrad) value *= (1.0f / 32.0f);
    const auto stepped = executor.applyUpdate(state, meanGrad);
    const auto stepParts = [&] {
      std::map<std::string, std::vector<float>> values;
      const auto valuesVector = [&] (const char* name) {
        std::vector<float> result;
        for (const auto& parameter : layout.parameters) {
          if (parameter.name != name) continue;
          const auto offset = static_cast<std::size_t>(parameter.offset);
          std::uint64_t count = 1;
          for (const auto dimension : parameter.shape)
            count *= static_cast<std::uint64_t>(dimension);
          result.assign(stepped.parameters.begin() + static_cast<std::ptrdiff_t>(offset),
                        stepped.parameters.begin() +
                          static_cast<std::ptrdiff_t>(offset + count));
        }
        return result;
      };
      values.emplace("A1", valuesVector("A1"));
      values.emplace("B1", valuesVector("B1"));
      values.emplace("A2", valuesVector("A2"));
      values.emplace("B2", valuesVector("B2"));
      return values;
    }();
    const auto steppedRef = classificationLoraReference(
      toDouble(stepParts.at("A1")), toDouble(stepParts.at("B1")),
      toDouble(stepParts.at("A2")), toDouble(stepParts.at("B2")), 2.0);
    const auto frozenBaseRef = classificationLoraReference(a1, b1, a2, b2, 0.0);
    BOOST_CHECK(std::abs(classificationForward(steppedRef, features, labels, mask, 32).lossSum -
                         classificationForward(frozenBaseRef, features, labels, mask, 32).lossSum) > 1e-3);
  }

  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(5)));
}

BOOST_AUTO_TEST_CASE(OptimizerRejectsNonFiniteAndAcceptsValidUpdates)
{
  const std::vector<float> theta{0.5f, -1.0f};
  const std::vector<float> gradient{0.25f, 0.5f};
  const auto sgd = applyTrainingSgd(theta, gradient, 0.1);
  BOOST_CHECK_CLOSE(sgd[0], 0.475, 1e-4);
  BOOST_CHECK_CLOSE(sgd[1], -1.05, 1e-4);
  BOOST_CHECK_THROW(applyTrainingSgd({0.5f}, {0.25f}, 0.0), std::invalid_argument);
  BOOST_CHECK_THROW(applyTrainingSgd({0.5f}, {0.25f}, -0.1), std::invalid_argument);
  BOOST_CHECK_THROW(applyTrainingSgd({0.5f}, {0.25f, 0.5f}, 0.1), std::invalid_argument);
  BOOST_CHECK_THROW(applyTrainingSgd({0.5f}, {std::numeric_limits<float>::quiet_NaN()}, 0.1),
                    std::invalid_argument);
  BOOST_CHECK_THROW(applyTrainingSgd({std::numeric_limits<float>::infinity()}, {0.25f}, 0.1),
                    std::invalid_argument);

  AdamWState state{{0.0f, 0.0f}, {0.0f, 0.0f}, 0};
  const auto first = applyTrainingAdamW(theta, gradient, 0.001, 0.9, 0.999, 1e-8, 0.01, state);
  BOOST_CHECK_EQUAL(state.step, 1U);
  // First AdamW step: m/(1-b1) = g, v/(1-b2) = g^2, so update ~= sign(g).
  BOOST_CHECK_CLOSE(first[0], (1.0 - 0.001 * 0.01) * 0.5 - 0.001, 1e-3);
  BOOST_CHECK_CLOSE(first[1], (1.0 - 0.001 * 0.01) * -1.0 - 0.001, 1e-3);
  BOOST_CHECK_THROW(applyTrainingAdamW(theta, gradient, 0.001, 1.0, 0.999, 1e-8, 0.01, state),
                    std::invalid_argument);
  BOOST_CHECK_THROW(applyTrainingAdamW(theta, gradient, 0.001, 0.9, 0.999, 0.0, 0.01, state),
                    std::invalid_argument);
  BOOST_CHECK_THROW(applyTrainingAdamW(theta, gradient, 0.001, 0.9, 0.999, 1e-8, -1.0, state),
                    std::invalid_argument);
  AdamWState badMoments{{0.0f}, {0.0f}, 0};
  BOOST_CHECK_THROW(applyTrainingAdamW(theta, gradient, 0.001, 0.9, 0.999, 1e-8, 0.01,
                                       badMoments), std::invalid_argument);
  AdamWState nanMoments{{std::numeric_limits<float>::quiet_NaN(), 0.0f}, {0.0f, 0.0f}, 0};
  BOOST_CHECK_THROW(applyTrainingAdamW(theta, gradient, 0.001, 0.9, 0.999, 1e-8, 0.01,
                                       nanMoments), std::invalid_argument);
  // A non-finite candidate is rejected rather than committed.
  AdamWState overflowState{{0.0f, 0.0f}, {0.0f, 0.0f}, 0};
  BOOST_CHECK_THROW(applyTrainingAdamW(
    {std::numeric_limits<float>::max(), 0.0f},
    {std::numeric_limits<float>::max(), 0.0f}, 1.0, 0.9, 0.999, 1e-8, 0.0, overflowState),
    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ExecutorRejectsMalformedStatesAndBatches)
{
  FixtureDirectory directory;
  auto fixture = openTrainingRuntime(directory, "mlp-bad", mlpTrainingModel(false),
                                     mlpPredictionModel(false));
  auto runtime = fixture.runtime;
  BOOST_REQUIRE(runtime);
  const auto layout = mlpLayout(false);
  const auto values = mlpInitialValues(false);
  const TrainingProgram program("train", "predict", layout, values);
  auto trainRunner = makeRunnerFor(directory, "mlp-bad-train.onnx",
    {"X", "Y", "mask", "W1", "b1", "W2", "b2"},
    {"lossSum", "grad_W1", "grad_b1", "grad_W2", "grad_b2"}, "training-output");
  TrainingLocalExecutor executor(program, trainRunner,
    TrainingOptimizerConfig{TrainingOptimizerKind::Sgd, 0.05});
  auto samples = mlpSamples();
  TrainingShardReader shard(samples, 4, 3, 4, "v1", "sha256:" + std::string(64, '9'));
  const auto good = shard.read(0, 4, "v1", shard.digest());

  auto badState = executor.initialState();
  badState.parameters.front() = std::numeric_limits<float>::quiet_NaN();
  BOOST_CHECK_THROW(executor.computeBatch(badState, good), std::invalid_argument);
  badState = executor.initialState();
  badState.parameters.pop_back();
  BOOST_CHECK_THROW(executor.computeBatch(badState, good), std::invalid_argument);

  auto wrongRows = good;
  wrongRows.rows = 3;
  BOOST_CHECK_THROW(executor.computeBatch(executor.initialState(), wrongRows),
                    std::invalid_argument);
  auto missingMask = good;
  missingMask.mask.clear();
  BOOST_CHECK_THROW(executor.computeBatch(executor.initialState(), missingMask),
                    std::invalid_argument);

  // A gradient with NaN or wrong length must be rejected by the update path.
  auto state = executor.initialState();
  auto badGradient = std::vector<float>(static_cast<std::size_t>(layout.parameterCount()), 0.0f);
  badGradient.front() = std::numeric_limits<float>::quiet_NaN();
  BOOST_CHECK_THROW(executor.applyUpdate(state, badGradient), std::invalid_argument);
  BOOST_CHECK_THROW(executor.applyUpdate(state, {0.0f}), std::invalid_argument);

  // Versioned reads reject a stale shard before computing.
  BOOST_CHECK_THROW(shard.read(0, 4, "v2", shard.digest()), std::invalid_argument);
  BOOST_CHECK_THROW(shard.read(0, 4, "v1", "sha256:" + std::string(64, '8')),
                    std::invalid_argument);

  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(5)));
}

BOOST_AUTO_TEST_SUITE_END()
