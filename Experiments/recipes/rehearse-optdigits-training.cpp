// Spec 294 T007 pre-install rehearsal for the real handwritten-digit task.
//
// This offline recipe harness drives the production local training chain
// (TrainingProgram, TrainingShardReader, TrainingLocalExecutor and real ONNX
// Runtime runners) over the digits training/prediction graphs and aligns every
// DP step and FedAvg round against the independent FP64 reference in
// tests/fixtures/spec294/digits-task.hpp.  It is not an installed-API check;
// the installed run lives in tests/installed-api/installed-training-probe.cpp.
//
// Build and run commands are in Experiments/recipes/spec294-optdigits.md.

#include "tests/fixtures/spec294/digits-task.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

using namespace ndnsf::di;
using namespace ndnsf::di::digits_fixture;

namespace {

// Plan tolerances: single FP32 step vs reference (1e-5, 1e-4); accumulated
// steps, rounds and prediction (5e-5, 5e-4).  The rehearsal uses the stricter
// accumulated bound the installed digit checks also apply.
constexpr double kSingleStepAtol = 1e-5;
constexpr double kSingleStepRtol = 1e-4;
constexpr double kAccumulatedAtol = 5e-5;
constexpr double kAccumulatedRtol = 5e-4;

std::shared_ptr<NativeModelRunner>
createOnnxRunner(const std::filesystem::path& modelPath,
                 const std::vector<std::string>& inputs,
                 const std::vector<std::string>& outputs,
                 const std::string& bundleScope)
{
  auto join = [] (const std::vector<std::string>& names) {
    std::string result;
    for (std::size_t index = 0; index < names.size(); ++index)
      result += (index == 0 ? "" : ",") + names[index];
    return result;
  };
  RegistryNativeModelRunnerFactory factory;
  registerOnnxRuntimeBackend(factory);
  return factory.create(NativeModelRunnerSpec{
    "/DigitsRehearsalRole", "onnx-model", "onnxruntime", modelPath.string(),
    {{"inputNames", join(inputs)}, {"outputNames", join(outputs)},
     {"forceOutputBundle", "true"}, {"outputBundleScope", bundleScope}}});
}

/** The same trainable layout the probe prepares for the digit task. */
TrainingLayout
digitsLayout()
{
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {kSampleCapacity, kFeatureWidth}},
                   {"Y", "float32", {kSampleCapacity, kLabelWidth}},
                   {"mask", "float32", {kSampleCapacity, 1}}};
  layout.parameters = {
    {"A1", "grad_A1", "float32", {2, kFeatureWidth}, 0, "W0_1", "layer1", "A", 2, kLoraAlpha},
    {"B1", "grad_B1", "float32", {kHiddenWidth, 2}, 128, "W0_1", "layer1", "B", 2, kLoraAlpha},
    {"A2", "grad_A2", "float32", {2, kHiddenWidth}, 192, "W0_2", "layer2", "A", 2, kLoraAlpha},
    {"B2", "grad_B2", "float32", {kLabelWidth, 2}, 256, "W0_2", "layer2", "B", 2, kLoraAlpha}};
  layout.outputNames = {"lossSum", "grad_A1", "grad_B1", "grad_A2", "grad_B2"};
  layout.predictionInputs = {{"X", "float32", {kSampleCapacity, kFeatureWidth}}};
  layout.predictionOutputNames = {"logits"};
  layout.frozenInitializers = {"W0_1", "W0_2", "alpha_r"};
  layout.sampleCapacity = kSampleCapacity;
  return layout;
}

/** Flat FP64 vector in the program parameter order A1, B1, A2, B2. */
std::vector<double>
flattenDouble(const DigitsState& state)
{
  std::vector<double> out;
  for (const auto value : state.a1) out.push_back(value);
  for (const auto value : state.b1) out.push_back(value);
  for (const auto value : state.a2) out.push_back(value);
  for (const auto value : state.b2) out.push_back(value);
  return out;
}

/** Factors recovered from a flat FP32 product state in layout order. */
DigitsState
stateFromFlat(const std::vector<float>& flat)
{
  const auto take = [&] (std::size_t offset, std::size_t count) {
    std::vector<double> values(count);
    for (std::size_t i = 0; i < count; ++i)
      values[i] = static_cast<double>(flat[offset + i]);
    return values;
  };
  DigitsState state;
  state.a1 = take(0, 128);
  state.b1 = take(128, 64);
  state.a2 = take(192, 64);
  state.b2 = take(256, 20);
  return state;
}

/** Comparison of one flat FP32 product vector with the FP64 reference under
 *  `atol + rtol * |reference|`.  `maxExcess` is max(diff - allowed); it is
 *  non-positive exactly when every element is inside the bound, and
 *  `outside` counts the elements that are not. */
struct ToleranceReport
{
  double maxAbsDiff = 0.0;
  double maxExcess = -1e300;
  std::size_t outside = 0;
  std::size_t first = 0;
  bool firstFound = false;
};

ToleranceReport
compareValues(const std::vector<float>& actual, const std::vector<double>& expected,
              double atol, double rtol)
{
  ToleranceReport result;
  const auto count = std::min(actual.size(), expected.size());
  for (std::size_t i = 0; i < count; ++i) {
    const double diff = std::fabs(static_cast<double>(actual[i]) - expected[i]);
    const double allowed = atol + rtol * std::fabs(expected[i]);
    result.maxAbsDiff = std::max(result.maxAbsDiff, diff);
    result.maxExcess = std::max(result.maxExcess, diff - allowed);
    if (diff > allowed) {
      ++result.outside;
      if (!result.firstFound) {
        result.firstFound = true;
        result.first = i;
      }
    }
  }
  if (actual.size() != expected.size())
    result.outside = std::max<std::size_t>(result.outside, 1);
  return result;
}

/** Number of elements outside the accumulated tolerance of a wrong variant. */
std::size_t
outsideCount(const std::vector<float>& actual, const DigitsState& alternative)
{
  std::size_t count = 0;
  const auto check = [&] (const std::vector<double>& values, std::size_t offset) {
    for (std::size_t i = 0; i < values.size(); ++i) {
      const double diff = std::fabs(static_cast<double>(actual[offset + i]) - values[i]);
      if (diff > kAccumulatedAtol + kAccumulatedRtol * std::fabs(values[i]))
        ++count;
    }
  };
  check(alternative.a1, 0);
  check(alternative.b1, 128);
  check(alternative.a2, 192);
  check(alternative.b2, 256);
  return count;
}

/** Rows of one role's shard padded to the fixed 32-row graph capacity. */
std::vector<float>
paddedFeatures(const std::vector<DigitsSample>& samples, std::size_t begin, std::size_t rows)
{
  std::vector<float> padded(static_cast<std::size_t>(kSampleCapacity) * kFeatureWidth, 0.0F);
  for (std::size_t row = 0; row < rows; ++row)
    for (std::size_t column = 0; column < kFeatureWidth; ++column)
      padded[row * kFeatureWidth + column] = samples[begin + row].features[column];
  return padded;
}

/** Compare one prediction batch against the independent FP64 effective weights.
 *  Returns the max violation; `first` identifies the first out-of-tolerance
 *  row and label when one exists. */
struct LogitCheck
{
  ToleranceReport tolerance;
  bool failed = false;
  std::size_t row = 0;
  std::size_t label = 0;
};

LogitCheck
checkLogits(const std::vector<float>& actual, const std::vector<double>& expected,
            std::size_t rows)
{
  LogitCheck result;
  for (std::size_t row = 0; row < rows; ++row)
    for (std::size_t label = 0; label < kLabelWidth; ++label) {
      const auto index = row * static_cast<std::size_t>(kLabelWidth) + label;
      const double diff = std::fabs(static_cast<double>(actual[index]) - expected[index]);
      const double allowed =
        kAccumulatedAtol + kAccumulatedRtol * std::fabs(expected[index]);
      result.tolerance.maxAbsDiff =
        std::max(result.tolerance.maxAbsDiff, diff);
      result.tolerance.maxExcess =
        std::max(result.tolerance.maxExcess, diff - allowed);
      if (diff > allowed) {
        ++result.tolerance.outside;
        if (!result.failed) {
          result.failed = true;
          result.row = row;
          result.label = label;
        }
      }
    }
  return result;
}

/** Predict one fixed-shape batch through the prediction graph and compare with
 *  the FP64 reference over the same valid rows. */
LogitCheck
predictAndCheck(const TrainingLocalExecutor& executor, const TrainingLocalState& state,
                const DigitsBase& base, const DigitsState& reference,
                const std::vector<DigitsSample>& samples, std::size_t begin,
                std::size_t rows)
{
  const auto padded = paddedFeatures(samples, begin, rows);
  const auto actual = executor.predict(state, padded, kSampleCapacity);
  std::vector<double> w1;
  std::vector<double> w2;
  effectiveWeights(base, reference, w1, w2);
  const auto rowsReference = rowsOf(samples, begin, rows);
  const auto expected = forwardLogits(w1, w2, rowsReference.features, rows);
  return checkLogits(actual, expected, rows);
}

/** Sum of FP64 per-row cross entropies over a DP step's rows at `state`. */
double
referenceDpLoss(const DigitsBase& base, const DigitsState& state,
                const std::vector<DigitsSample>& role0,
                const std::vector<DigitsSample>& role1, std::size_t step)
{
  const auto group = step / 3;
  const auto position = step % 3;
  const auto begin = group * 56 + (position == 0 ? 0 : position == 1 ? 19 : 38);
  const auto role0Rows = rowsOf(role0, 24 * step, 24);
  const auto role1Rows = rowsOf(role1, begin, position == 2 ? 18 : 19);
  std::vector<double> w1;
  std::vector<double> w2;
  effectiveWeights(base, state, w1, w2);
  double sum = 0.0;
  for (const auto* rows : {&role0Rows, &role1Rows}) {
    const auto logits = forwardLogits(w1, w2, rows->features, rows->rows);
    for (const auto value : rowCrossEntropy(logits, rows->labels, rows->rows))
      sum += value;
  }
  return sum;
}

/** FP64 replay of one FedAvg local epoch (per-batch mean gradient applied by
 *  plain SGD, the tail batch kept).  Returns the local state and the sum of
 *  the per-batch losses measured before each update. */
struct LocalEpochReference
{
  DigitsState state;
  double lossSum = 0.0;
};

LocalEpochReference
referenceFedAvgEpoch(const DigitsBase& base, const DigitsState& start,
                     const std::vector<DigitsSample>& samples)
{
  LocalEpochReference result;
  result.state = start;
  for (std::size_t offset = 0; offset < samples.size(); offset += kBatchRows) {
    const auto count = std::min<std::size_t>(kBatchRows, samples.size() - offset);
    const auto rows = rowsOf(samples, offset, count);
    std::vector<double> w1;
    std::vector<double> w2;
    effectiveWeights(base, result.state, w1, w2);
    const auto logits = forwardLogits(w1, w2, rows.features, rows.rows);
    for (const auto value : rowCrossEntropy(logits, rows.labels, rows.rows))
      result.lossSum += value;
    const auto gradient = loraGradientSum(base, result.state, rows.features, rows.labels,
                                         rows.rows);
    applyGradient(result.state, gradient, kLearningRate, 1.0 / static_cast<double>(count));
  }
  return result;
}

/** True once any element in [begin, end) differs from the initial state. */
bool
factorMoved(const std::vector<float>& current, const std::vector<double>& initial,
            std::size_t begin, std::size_t end)
{
  for (std::size_t i = begin; i < end; ++i)
    if (static_cast<double>(current[i]) != initial[i])
      return true;
  return false;
}

} // namespace

int
main(int argc, char** argv)
{
  std::filesystem::path dataDirectory = "/home/tma1/NDN/ndnsf-cache/spec294-digits";
  std::filesystem::path workRoot;
  for (int index = 1; index < argc; ++index) {
    const std::string option = argv[index];
    if (option == "--data-dir" && index + 1 < argc) dataDirectory = argv[++index];
    else if (option == "--work-root" && index + 1 < argc) workRoot = argv[++index];
    else {
      std::cerr << "usage: rehearse-optdigits-training [--data-dir DIR] [--work-root DIR]\n";
      return 2;
    }
  }
  if (workRoot.empty())
    workRoot = std::filesystem::path("/tmp/digits-rehearsal-" + std::to_string(::getpid()));
  std::filesystem::create_directories(workRoot);
  struct WorkRootGuard
  {
    std::filesystem::path path;
    bool remove = false;
    ~WorkRootGuard()
    {
      if (remove) {
        std::error_code error;
        std::filesystem::remove_all(path, error);
      }
    }
  } guard{workRoot, workRoot.string().rfind("/tmp/digits-rehearsal-", 0) == 0};

  bool failed = false;
  const auto require = [&failed] (bool condition, const std::string& message) {
    if (!condition) {
      std::cerr << "FAILED: " << message << "\n";
      failed = true;
    }
  };

  const auto dataset = buildDigitsDataset(dataDirectory);
  const auto baseTraining = trainFrozenBase(dataset.base);
  const auto base = baseTraining.base;
  const auto adapter = initialAdapter();
  const auto layout = digitsLayout();

  // --- Data identity and split -------------------------------------------------
  require(dataset.base.size() == kBaseSamples && dataset.role0.size() == kRoleRows0 &&
          dataset.role1.size() == kRoleRows1 && dataset.validation.size() == kValidationRows &&
          dataset.test.size() == kTestFileRows,
          "digit split row counts differ from the recipe");
  std::printf("DATA training_sha256=%s test_sha256=%s\n",
              dataset.trainingSha256.c_str(), dataset.testSha256.c_str());
  std::printf("SPLIT base=%zu role0=%zu role1=%zu validation=%zu test=%zu\n",
              dataset.base.size(), dataset.role0.size(), dataset.role1.size(),
              dataset.validation.size(), dataset.test.size());
  std::printf("IDS base=%s role0=%s role1=%s validation=%s test=%s\n",
              idsDigest(dataset.base).c_str(), idsDigest(dataset.role0).c_str(),
              idsDigest(dataset.role1).c_str(), idsDigest(dataset.validation).c_str(),
              idsDigest(dataset.test).c_str());
  std::printf("BASE_TRAIN_CE fp64=%.17g fp32=%.17g\n",
              baseTraining.finalTrainCeFp64, baseTraining.finalTrainCeFp32);

  // --- Graphs, program and real ORT runners -----------------------------------
  const auto trainPath = workRoot / "digits-train.onnx";
  const auto predictPath = workRoot / "digits-predict.onnx";
  {
    std::string wire;
    require(digitsTrainingModel(base).SerializeToString(&wire), "serialize training model");
    std::ofstream(trainPath, std::ios::binary).write(
      wire.data(), static_cast<std::streamsize>(wire.size()));
    require(digitsPredictionModel(base).SerializeToString(&wire), "serialize prediction model");
    std::ofstream(predictPath, std::ios::binary).write(
      wire.data(), static_cast<std::streamsize>(wire.size()));
  }
  std::string trainWire;
  std::string predictWire;
  {
    const auto read = [&] (const std::filesystem::path& path, std::string& into) {
      std::ifstream input(path, std::ios::binary);
      into.assign(std::istreambuf_iterator<char>(input),
                  std::istreambuf_iterator<char>());
    };
    read(trainPath, trainWire);
    read(predictPath, predictWire);
  }
  const auto trainRunner = createOnnxRunner(
    trainPath, {"X", "Y", "mask", "A1", "B1", "A2", "B2"},
    {"lossSum", "grad_A1", "grad_B1", "grad_A2", "grad_B2"}, "digits-training-output");
  const auto predictRunner = createOnnxRunner(
    predictPath, {"X", "A1", "B1", "A2", "B2"}, {"logits"}, "digits-prediction-output");

  TrainingProgram program("train", "predict", layout,
                          {adapter.a1, adapter.b1, adapter.a2, adapter.b2});
  const std::vector<std::uint8_t> trainBytes(trainWire.begin(), trainWire.end());
  const std::vector<std::uint8_t> predictBytes(predictWire.begin(), predictWire.end());
  const auto frozenBaseDigest = program.validateSource(trainBytes, &predictBytes);
  std::printf("PROGRAM train_bytes=%zu predict_bytes=%zu frozen_base_digest=%s\n",
              trainBytes.size(), predictBytes.size(), frozenBaseDigest.c_str());
  require(frozenBaseDigest ==
            "sha256:492dbbadd923540c2ed6242118a567dcd49774cae9d0ea39323c734e3c809771",
          "frozen base digest differs from the installed prepare result");
  require(program.layout().parameterCount() == kTrainableParameters,
          "trainable parameter count is not 276");
  require(base.w1.size() == 2048 && base.w2.size() == 320,
          "frozen base FP32 sizes differ from the recipe");

  TrainingLocalExecutor executor(program, trainRunner,
    TrainingOptimizerConfig{TrainingOptimizerKind::Sgd, kLearningRate}, predictRunner);

  std::vector<TrainingSample> role0Samples;
  std::vector<TrainingSample> role1Samples;
  for (const auto& sample : dataset.role0)
    role0Samples.push_back({sample.features, sample.labels});
  for (const auto& sample : dataset.role1)
    role1Samples.push_back({sample.features, sample.labels});
  TrainingShardReader shard0(role0Samples, kFeatureWidth, kLabelWidth, kSampleCapacity,
                             "v1", "sha256:" + std::string(64, 'a'));
  TrainingShardReader shard1(role1Samples, kFeatureWidth, kLabelWidth, kSampleCapacity,
                             "v1", "sha256:" + std::string(64, 'b'));

  const auto initialProduct = executor.initialState();
  const auto referenceInitial = initialState(adapter);
  require(initialProduct.parameters.size() == kTrainableParameters,
          "initial product state does not carry 276 parameters");
  const auto initialFlat = flattenDouble(referenceInitial);
  const auto initialReport = compareValues(initialProduct.parameters, initialFlat,
                                           kSingleStepAtol, kSingleStepRtol);
  std::printf("INITIAL max_abs_diff=%.6g max_excess=%.6g outside(1e-5,1e-4)=%zu\n",
              initialReport.maxAbsDiff, initialReport.maxExcess, initialReport.outside);
  require(initialReport.outside == 0,
          "initial parameters differ from the FP64 initial adapter");

  // Per-step alignment batch: validation rows [0, 32).
  const auto probeBegin = std::size_t{0};
  const auto probeRows = static_cast<std::size_t>(kSampleCapacity);

  // --- DP-2: 30 fixed steps ----------------------------------------------------
  std::printf("DP2 steps=30 roles=2\n");
  auto product = initialProduct;
  auto reference = referenceInitial;
  double dpWorstParamAbs = 0.0;
  double dpWorstParamExcess = -1e300;
  std::size_t dpWorstParamOutside = 0;
  double dpWorstLogitAbs = 0.0;
  double dpWorstLogitExcess = -1e300;
  std::size_t dpWorstLogitOutside = 0;
  double dpWorstLoss = 0.0;
  std::size_t dpFirstParamStep = 0;
  std::size_t dpFirstLogitStep = 0;
  std::size_t dpFirstBStep = 0;
  std::size_t dpFirstAStep = 0;
  for (std::size_t step = 0; step < kDpSteps; ++step) {
    const auto group = step / 3;
    const auto position = step % 3;
    const auto role1Begin = group * 56 + (position == 0 ? 0 : position == 1 ? 19 : 38);
    const auto role1Count = position == 2 ? std::size_t{18} : std::size_t{19};
    // One fixed-shape batch per role and step; batchRows is the row count.
    const auto range0 = executor.computeDpRange(product, shard0, 24 * step, 24,
                                                kBatchRows);
    const auto range1 = executor.computeDpRange(product, shard1, role1Begin, role1Count,
                                                kBatchRows);
    require(range0.validSamples == 24 && range1.validSamples == role1Count,
            "DP-2 range valid sample count differs from its range");
    const auto totalRows = static_cast<double>(range0.validSamples + range1.validSamples);
    std::vector<float> gradient(product.parameters.size());
    for (std::size_t i = 0; i < gradient.size(); ++i) {
      // The coordinator sums the per-role gradient buckets in float, then
      // divides once by the step's total valid sample count and casts to float.
      const auto sum = range0.gradients[i] + range1.gradients[i];
      gradient[i] = static_cast<float>(static_cast<double>(sum) / totalRows);
    }
    product = executor.applyUpdate(product, gradient);

    // Independent FP64 reference for this step, from the same state.
    const auto stepStart = reference;
    applyDpStep(reference, base, dataset.role0, dataset.role1, step, DpVariant::Exact);
    const auto lossReference = referenceDpLoss(base, stepStart, dataset.role0,
                                               dataset.role1, step);
    const auto lossProduct = range0.lossSum + range1.lossSum;
    dpWorstLoss = std::max(dpWorstLoss, std::fabs(lossProduct - lossReference));

    const auto paramReport = compareValues(product.parameters, flattenDouble(reference),
                                           kAccumulatedAtol, kAccumulatedRtol);
    const auto logitCheck = predictAndCheck(executor, product, base, reference,
                                            dataset.validation, probeBegin, probeRows);
    dpWorstParamAbs = std::max(dpWorstParamAbs, paramReport.maxAbsDiff);
    dpWorstParamExcess = std::max(dpWorstParamExcess, paramReport.maxExcess);
    dpWorstParamOutside = std::max(dpWorstParamOutside, paramReport.outside);
    dpWorstLogitAbs = std::max(dpWorstLogitAbs, logitCheck.tolerance.maxAbsDiff);
    dpWorstLogitExcess = std::max(dpWorstLogitExcess, logitCheck.tolerance.maxExcess);
    dpWorstLogitOutside = std::max(dpWorstLogitOutside, logitCheck.tolerance.outside);
    if (dpFirstParamStep == 0 && paramReport.outside != 0) dpFirstParamStep = step + 1;
    if (dpFirstLogitStep == 0 && logitCheck.failed) dpFirstLogitStep = step + 1;

    // First step at which each factor family moves from its initial values.
    if (dpFirstBStep == 0 &&
        (factorMoved(product.parameters, initialFlat, 128, 192) ||
         factorMoved(product.parameters, initialFlat, 256, 276)))
      dpFirstBStep = step + 1;
    if (dpFirstAStep == 0 &&
        (factorMoved(product.parameters, initialFlat, 0, 128) ||
         factorMoved(product.parameters, initialFlat, 192, 256)))
      dpFirstAStep = step + 1;

    if (step < 3 || step == kDpSteps - 1) {
      std::printf("DP2 step=%zu role0[%zu,+24) role1[%zu,+%zu) loss_sum=%.7f ref=%.7f "
                  "param_max_abs_diff=%.6g param_outside=%zu logit_max_abs_diff=%.6g "
                  "logit_outside=%zu A1[1]=%.9f A2[0]=%.9f B1[0]=%.9f B2[0]=%.9f\n",
                  step + 1, 24 * step, role1Begin, role1Count, lossProduct,
                  lossReference, paramReport.maxAbsDiff, paramReport.outside,
                  logitCheck.tolerance.maxAbsDiff, logitCheck.tolerance.outside,
                  product.parameters[1], product.parameters[192],
                  product.parameters[128], product.parameters[256]);
    }
  }
  const auto dpFinal = dpReference(base, adapter, dataset.role0, dataset.role1);
  const auto dpFinalReport = compareValues(product.parameters, flattenDouble(dpFinal),
                                           kAccumulatedAtol, kAccumulatedRtol);
  std::printf("DP2 SUMMARY worst_param_abs_diff=%.6g worst_param_excess=%.6g "
              "worst_param_outside=%zu worst_logit_abs_diff=%.6g "
              "worst_logit_excess=%.6g worst_logit_outside=%zu worst_loss_abs_diff=%.6g "
              "first_param_violation_step=%zu first_logit_violation_step=%zu "
              "first_B_step=%zu first_A_step=%zu final_param_outside=%zu "
              "final_param_max_abs_diff=%.6g\n",
              dpWorstParamAbs, dpWorstParamExcess, dpWorstParamOutside,
              dpWorstLogitAbs, dpWorstLogitExcess, dpWorstLogitOutside, dpWorstLoss,
              dpFirstParamStep, dpFirstLogitStep, dpFirstBStep, dpFirstAStep,
              dpFinalReport.outside, dpFinalReport.maxAbsDiff);
  require(dpFirstBStep == 1, "DP-2 B did not move on the first step");
  require(dpFirstAStep >= 2, "DP-2 A moved on the first step instead of a later step");
  require(dpWorstParamOutside == 0 && dpWorstLogitOutside == 0,
          "DP-2 product state left the accumulated tolerance of the FP64 reference");
  require(dpFirstParamStep == 0 && dpFirstLogitStep == 0,
          "DP-2 has a parameter or logit divergence");
  require(dpFinalReport.outside == 0,
          "DP-2 final parameters differ from the independent FP64 reference");
  {
    // Step 1 factor detail: B updates, A stays exactly at its initial values.
    auto stepOne = initialProduct;
    const auto range0 = executor.computeDpRange(stepOne, shard0, 0, 24, kBatchRows);
    const auto range1 = executor.computeDpRange(stepOne, shard1, 0, 19, kBatchRows);
    std::vector<float> gradient(stepOne.parameters.size());
    for (std::size_t i = 0; i < gradient.size(); ++i) {
      const auto sum = range0.gradients[i] + range1.gradients[i];
      gradient[i] = static_cast<float>(static_cast<double>(sum) / 43.0);
    }
    stepOne = executor.applyUpdate(stepOne, gradient);
    double maxA = 0.0;
    double maxB = 0.0;
    for (std::size_t i = 0; i < 128; ++i)
      maxA = std::max(maxA, static_cast<double>(std::fabs(stepOne.parameters[i] - initialProduct.parameters[i])));
    for (std::size_t i = 192; i < 256; ++i)
      maxA = std::max(maxA, static_cast<double>(std::fabs(stepOne.parameters[i] - initialProduct.parameters[i])));
    for (std::size_t i = 128; i < 192; ++i)
      maxB = std::max(maxB, static_cast<double>(std::fabs(stepOne.parameters[i] - initialProduct.parameters[i])));
    for (std::size_t i = 256; i < 276; ++i)
      maxB = std::max(maxB, static_cast<double>(std::fabs(stepOne.parameters[i] - initialProduct.parameters[i])));
    std::printf("DP2 STEP1 factor_delta max_A=%.6g max_B=%.6g\n", maxA, maxB);
    require(maxA == 0.0 && maxB > 0.0, "DP-2 step 1 did not update only B");
  }
  {
    const auto outside = [&] (const DigitsState& alternative) {
      return outsideCount(product.parameters, alternative);
    };
    const auto perRole = outside(dpReference(base, adapter, dataset.role0, dataset.role1,
                                             DpVariant::PerRoleMean));
    const auto foreign = outside(dpReference(base, adapter, dataset.role0, dataset.role0,
                                             DpVariant::Exact));
    const auto missingAlpha = outside(dpReference(base, adapter, dataset.role0, dataset.role1,
                                                  DpVariant::MissingAlpha));
    const auto frozenW2 = outside(dpReference(base, adapter, dataset.role0, dataset.role1,
                                              DpVariant::FrozenW2Backprop));
    std::printf("DP2 ALTERNATIVES outside(5e-5,5e-4): per_role_mean=%zu foreign_shard=%zu "
                "missing_alpha=%zu frozen_w2=%zu\n",
                perRole, foreign, missingAlpha, frozenW2);
    require(perRole > 0 && foreign > 0 && missingAlpha > 0 && frozenW2 > 0,
            "DP-2 result is indistinguishable from a wrong variant");
  }

  // --- FedAvg-2: 3 rounds ------------------------------------------------------
  std::printf("FEDAVG2 rounds=3 roles=2\n");
  auto fedProduct = initialProduct;
  auto fedReference = referenceInitial;
  double fedWorstParamAbs = 0.0;
  double fedWorstParamExcess = -1e300;
  std::size_t fedWorstParamOutside = 0;
  double fedWorstLogitAbs = 0.0;
  double fedWorstLogitExcess = -1e300;
  std::size_t fedWorstLogitOutside = 0;
  double fedWorstLoss = 0.0;
  std::size_t fedFirstParamRound = 0;
  std::size_t fedFirstLogitRound = 0;
  std::size_t fedFirstBStep = 0;
  std::size_t fedFirstAStep = 0;
  const double weight0 = static_cast<double>(dataset.role0.size());
  const double weight1 = static_cast<double>(dataset.role1.size());
  const double totalWeight = weight0 + weight1;
  for (std::size_t round = 0; round < kFedAvgRounds; ++round) {
    const auto committed = fedProduct;
    TrainingStepStats stats0;
    TrainingStepStats stats1;
    const auto local0 = executor.runFedAvgEpoch(committed, shard0, kBatchRows, &stats0);
    const auto local1 = executor.runFedAvgEpoch(committed, shard1, kBatchRows, &stats1);
    // Product aggregateDeltas: each local delta is a float difference from the
    // committed parameter; the weighted sum and the division happen in double,
    // then the candidate is cast to float.
    std::vector<float> merged(committed.parameters.size());
    for (std::size_t i = 0; i < merged.size(); ++i) {
      const auto baseValue = static_cast<double>(committed.parameters[i]);
      const auto delta0 = static_cast<float>(
        static_cast<double>(local0.parameters[i]) - baseValue);
      const auto delta1 = static_cast<float>(
        static_cast<double>(local1.parameters[i]) - baseValue);
      const double total = static_cast<double>(weight0) * static_cast<double>(delta0) +
                           static_cast<double>(weight1) * static_cast<double>(delta1);
      merged[i] = static_cast<float>(baseValue + total / totalWeight);
    }
    fedProduct.parameters = merged;
    fedProduct.updates = committed.updates + 1;

    // Independent FP64 reference for this round.
    const auto before = fedReference;
    const auto epoch0 = referenceFedAvgEpoch(base, before, dataset.role0);
    const auto epoch1 = referenceFedAvgEpoch(base, before, dataset.role1);
    auto next = before;
    const auto mergeInto = [&] (std::vector<double>& into,
                                const std::vector<double>& committedValues,
                                const std::vector<double>& first,
                                const std::vector<double>& second) {
      for (std::size_t i = 0; i < into.size(); ++i)
        into[i] = committedValues[i] +
                  (weight0 / totalWeight) * (first[i] - committedValues[i]) +
                  (weight1 / totalWeight) * (second[i] - committedValues[i]);
    };
    mergeInto(next.a1, before.a1, epoch0.state.a1, epoch1.state.a1);
    mergeInto(next.b1, before.b1, epoch0.state.b1, epoch1.state.b1);
    mergeInto(next.a2, before.a2, epoch0.state.a2, epoch1.state.a2);
    mergeInto(next.b2, before.b2, epoch0.state.b2, epoch1.state.b2);
    fedReference = next;

    const auto lossReference = epoch0.lossSum + epoch1.lossSum;
    const auto lossProduct = stats0.lossSum + stats1.lossSum;
    fedWorstLoss = std::max(fedWorstLoss, std::fabs(lossProduct - lossReference));
    const auto paramReport = compareValues(fedProduct.parameters, flattenDouble(fedReference),
                                           kAccumulatedAtol, kAccumulatedRtol);
    const auto logitCheck = predictAndCheck(executor, fedProduct, base, fedReference,
                                            dataset.validation, probeBegin, probeRows);
    fedWorstParamAbs = std::max(fedWorstParamAbs, paramReport.maxAbsDiff);
    fedWorstParamExcess = std::max(fedWorstParamExcess, paramReport.maxExcess);
    fedWorstParamOutside = std::max(fedWorstParamOutside, paramReport.outside);
    fedWorstLogitAbs = std::max(fedWorstLogitAbs, logitCheck.tolerance.maxAbsDiff);
    fedWorstLogitExcess = std::max(fedWorstLogitExcess, logitCheck.tolerance.maxExcess);
    fedWorstLogitOutside = std::max(fedWorstLogitOutside, logitCheck.tolerance.outside);
    if (fedFirstParamRound == 0 && paramReport.outside != 0) fedFirstParamRound = round + 1;
    if (fedFirstLogitRound == 0 && logitCheck.failed) fedFirstLogitRound = round + 1;

    if (fedFirstBStep == 0 &&
        (factorMoved(fedProduct.parameters, initialFlat, 128, 192) ||
         factorMoved(fedProduct.parameters, initialFlat, 256, 276)))
      fedFirstBStep = round + 1;
    if (fedFirstAStep == 0 &&
        (factorMoved(fedProduct.parameters, initialFlat, 0, 128) ||
         factorMoved(fedProduct.parameters, initialFlat, 192, 256)))
      fedFirstAStep = round + 1;

    std::printf("FEDAVG2 round=%zu loss_sum_both_roles=%.7f ref=%.7f "
                "param_max_abs_diff=%.6g param_outside=%zu logit_max_abs_diff=%.6g "
                "logit_outside=%zu A1[1]=%.9f A2[0]=%.9f B1[0]=%.9f B2[0]=%.9f\n",
                round + 1, lossProduct, lossReference, paramReport.maxAbsDiff,
                paramReport.outside, logitCheck.tolerance.maxAbsDiff,
                logitCheck.tolerance.outside, fedProduct.parameters[1],
                fedProduct.parameters[192], fedProduct.parameters[128],
                fedProduct.parameters[256]);
  }
  const auto fedFinal = fedAvgReference(base, adapter, dataset.role0, dataset.role1);
  const auto fedFinalReport = compareValues(fedProduct.parameters, flattenDouble(fedFinal),
                                            kAccumulatedAtol, kAccumulatedRtol);
  std::printf("FEDAVG2 SUMMARY worst_param_abs_diff=%.6g worst_param_excess=%.6g "
              "worst_param_outside=%zu worst_logit_abs_diff=%.6g "
              "worst_logit_excess=%.6g worst_logit_outside=%zu worst_loss_abs_diff=%.6g "
              "first_param_violation_round=%zu first_logit_violation_round=%zu "
              "first_B_round=%zu first_A_round=%zu final_param_outside=%zu "
              "final_param_max_abs_diff=%.6g\n",
              fedWorstParamAbs, fedWorstParamExcess, fedWorstParamOutside,
              fedWorstLogitAbs, fedWorstLogitExcess, fedWorstLogitOutside,
              fedWorstLoss, fedFirstParamRound, fedFirstLogitRound, fedFirstBStep,
              fedFirstAStep, fedFinalReport.outside, fedFinalReport.maxAbsDiff);
  require(fedFirstBStep == 1, "FedAvg-2 B did not move in the first round");
  require(fedFirstAStep >= 1, "FedAvg-2 A never moved");
  require(fedWorstParamOutside == 0 && fedWorstLogitOutside == 0,
          "FedAvg-2 product state left the accumulated tolerance of the FP64 reference");
  require(fedFirstParamRound == 0 && fedFirstLogitRound == 0,
          "FedAvg-2 has a parameter or logit divergence");
  require(fedFinalReport.outside == 0,
          "FedAvg-2 final parameters differ from the independent FP64 reference");
  {
    const auto outside = [&] (const DigitsState& alternative) {
      return outsideCount(fedProduct.parameters, alternative);
    };
    const auto equal = outside(fedAvgReference(base, adapter, dataset.role0, dataset.role1,
                                               FedAvgVariant::EqualWeightDeltas));
    const auto dropped = outside(fedAvgReference(base, adapter, dataset.role0, dataset.role1,
                                                 FedAvgVariant::DroppedTail));
    const auto missingAlpha = outside(fedAvgReference(base, adapter, dataset.role0,
                                                      dataset.role1,
                                                      FedAvgVariant::MissingAlpha));
    const auto frozenW2 = outside(fedAvgReference(base, adapter, dataset.role0, dataset.role1,
                                                  FedAvgVariant::FrozenW2Backprop));
    const auto meanComposed = outside(fedAvgReference(base, adapter, dataset.role0,
                                                      dataset.role1,
                                                      FedAvgVariant::MeanComposedDelta));
    std::printf("FEDAVG2 ALTERNATIVES outside(5e-5,5e-4): equal_weight=%zu dropped_tail=%zu "
                "missing_alpha=%zu frozen_w2=%zu mean_composed_delta=%zu\n",
                equal, dropped, missingAlpha, frozenW2, meanComposed);
    require(equal > 0 && dropped > 0 && missingAlpha > 0 && frozenW2 > 0 && meanComposed > 0,
            "FedAvg-2 result is indistinguishable from a wrong variant");
  }

  // --- Final holdout evaluation through the prediction graph -------------------
  const auto fullMetrics = [&] (const TrainingLocalState& state, const DigitsState& reference,
                                const std::vector<DigitsSample>& samples) {
    std::vector<double> collected;
    collected.reserve(samples.size() * static_cast<std::size_t>(kLabelWidth));
    for (std::size_t begin = 0; begin < samples.size(); begin += kSampleCapacity) {
      const auto rows = std::min<std::size_t>(kSampleCapacity, samples.size() - begin);
      const auto padded = paddedFeatures(samples, begin, rows);
      const auto logits = executor.predict(state, padded, kSampleCapacity);
      for (std::size_t row = 0; row < rows; ++row)
        for (std::size_t label = 0; label < kLabelWidth; ++label)
          collected.push_back(
            static_cast<double>(logits[row * static_cast<std::size_t>(kLabelWidth) + label]));
    }
    const auto actual = computeMetrics(collected, holdoutLabels(samples));
    const auto expected = computeMetrics(stateLogits(base, reference, samples),
                                         holdoutLabels(samples));
    return std::pair<DigitsMetrics, DigitsMetrics>{actual, expected};
  };
  const auto reportMetrics = [&] (const char* label, const DigitsMetrics& actual,
                                  const DigitsMetrics& expected,
                                  const std::vector<DigitsSample>& samples) {
    const auto ceOk = std::fabs(actual.crossEntropy - expected.crossEntropy) <=
                      kAccumulatedAtol + kAccumulatedRtol * std::fabs(expected.crossEntropy);
    const auto accuracyOk = std::fabs(actual.accuracy - expected.accuracy) <=
                            1.0 / static_cast<double>(samples.size()) + 1e-12;
    std::printf("%s rows=%zu ce=%.17g ref_ce=%.17g accuracy=%.17g ref_accuracy=%.17g "
                "ce_ok=%d accuracy_ok=%d correct=[%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu] "
                "wrong=[%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu]\n",
                label, actual.rows, actual.crossEntropy, expected.crossEntropy,
                actual.accuracy, expected.accuracy, ceOk, accuracyOk,
                actual.correct[0], actual.correct[1], actual.correct[2], actual.correct[3],
                actual.correct[4], actual.correct[5], actual.correct[6], actual.correct[7],
                actual.correct[8], actual.correct[9],
                actual.wrong[0], actual.wrong[1], actual.wrong[2], actual.wrong[3],
                actual.wrong[4], actual.wrong[5], actual.wrong[6], actual.wrong[7],
                actual.wrong[8], actual.wrong[9]);
    require(actual.rows == samples.size(), std::string(label) + ": row count differs");
    require(ceOk && accuracyOk, std::string(label) + ": metrics differ from FP64 reference");
    return std::pair<double, double>{actual.crossEntropy, expected.crossEntropy};
  };

  // Zero adapter: W_eff = W0, so the prediction graph must reproduce the base.
  auto zeroProduct = initialProduct;
  {
    const auto zero = zeroState();
    zeroProduct.parameters = [&] {
      std::vector<float> flat;
      for (const auto value : zero.a1) flat.push_back(static_cast<float>(value));
      for (const auto value : zero.b1) flat.push_back(static_cast<float>(value));
      for (const auto value : zero.a2) flat.push_back(static_cast<float>(value));
      for (const auto value : zero.b2) flat.push_back(static_cast<float>(value));
      return flat;
    }();
  }
  const auto zeroStateReference = zeroState();
  const auto baseVal = fullMetrics(zeroProduct, zeroStateReference, dataset.validation);
  const auto baseTest = fullMetrics(zeroProduct, zeroStateReference, dataset.test);
  const auto baseValCe = reportMetrics("BASE_VAL", baseVal.first, baseVal.second,
                                       dataset.validation);
  const auto baseTestCe = reportMetrics("BASE_TEST", baseTest.first, baseTest.second,
                                        dataset.test);

  const auto dpVal = fullMetrics(product, dpFinal, dataset.validation);
  const auto dpTest = fullMetrics(product, dpFinal, dataset.test);
  const auto dpValCe = reportMetrics("DP2_VAL", dpVal.first, dpVal.second, dataset.validation);
  const auto dpTestCe = reportMetrics("DP2_TEST", dpTest.first, dpTest.second, dataset.test);

  const auto fedVal = fullMetrics(fedProduct, fedFinal, dataset.validation);
  const auto fedTest = fullMetrics(fedProduct, fedFinal, dataset.test);
  const auto fedValCe = reportMetrics("FEDAVG2_VAL", fedVal.first, fedVal.second,
                                      dataset.validation);
  const auto fedTestCe = reportMetrics("FEDAVG2_TEST", fedTest.first, fedTest.second,
                                       dataset.test);

  const auto dpDeltaVal = baseValCe.first - dpValCe.first;
  const auto dpDeltaTest = baseTestCe.first - dpTestCe.first;
  const auto fedDeltaVal = baseValCe.first - fedValCe.first;
  const auto fedDeltaTest = baseTestCe.first - fedTestCe.first;
  std::printf("DELTA_CE dp_val=%.17g dp_test=%.17g fed_val=%.17g fed_test=%.17g\n",
              dpDeltaVal, dpDeltaTest, fedDeltaVal, fedDeltaTest);
  require(dpDeltaVal > 0.0 && dpDeltaTest > 0.0 && fedDeltaVal > 0.0 &&
          fedDeltaTest > 0.0, "one of the four delta CE values is not positive");

  std::printf("RESULT %s\n", failed ? "FAILED" : "PASS");
  return failed ? 1 : 0;
}
