#ifndef NDNSF_TESTS_FIXTURES_SPEC294_DIGITS_TASK_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_DIGITS_TASK_HPP

// Spec 294 handwritten-digit task fixture: offline data parsing and split,
// frozen-base training, rank-2 LoRA initialisation, independent FP64 reference
// loops for synchronous DP-2 and FedAvg-2, and the two fixed-shape ONNX graphs.
//
// The reference routines never call the product optimizer, the product
// aggregator or any ONNX gradient result.  Every expected value is recomputed
// from the raw UCI rows, the fixed std::mt19937 streams and plain double loops.
// The graph builders consume only the frozen FP32 base; the trainable factors
// remain graph inputs.

#include <onnx/onnx_pb.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di::digits_fixture {

// ---------------------------------------------------------------------------
// Fixed geometry, identifiers and raw-file commitments.
// ---------------------------------------------------------------------------

inline constexpr std::int64_t kFeatureWidth = 64;
inline constexpr std::int64_t kHiddenWidth = 32;
inline constexpr std::int64_t kLabelWidth = 10;
inline constexpr std::int64_t kSampleCapacity = 32;
inline constexpr std::int64_t kBatchRows = 32;
inline constexpr std::int64_t kLoraRank = 2;
inline constexpr double kLoraAlpha = 4.0;
inline constexpr double kAlphaOverRank = kLoraAlpha / static_cast<double>(kLoraRank);
inline constexpr double kLearningRate = 0.1;

inline constexpr std::size_t kBasePerClass = 16;
inline constexpr std::size_t kLoraPerClass = 128;
inline constexpr std::size_t kValidationPerClass = 32;
inline constexpr std::size_t kTrainingRowsUsedPerClass =
  kBasePerClass + kLoraPerClass + kValidationPerClass;
inline constexpr std::size_t kBaseSamples = kBasePerClass * 10;
inline constexpr std::size_t kBaseBatchRows = 32;
inline constexpr std::size_t kBaseEpochs = 24;
inline constexpr std::size_t kTrainingFileRows = 3823;
inline constexpr std::size_t kTestFileRows = 1797;
inline constexpr std::size_t kValidationRows = kValidationPerClass * 10;
inline constexpr std::size_t kRoleRows0 = 720;
inline constexpr std::size_t kRoleRows1 = 560;
inline constexpr std::size_t kDpSteps = 30;
inline constexpr std::size_t kFedAvgRounds = 3;
inline constexpr std::size_t kTrainableParameters = 276;
inline constexpr std::size_t kBaseParameters = 2368;
inline constexpr std::size_t kTrainableBytes = kTrainableParameters * sizeof(float);
inline constexpr std::size_t kBaseBytes = kBaseParameters * sizeof(float);

inline constexpr char kTrainingFileName[] = "optdigits.tra";
inline constexpr char kTestFileName[] = "optdigits.tes";
inline constexpr char kTrainingFileSha256[] =
  "e1b683cc211604fe8fd8c4417e6a69f31380e0c61d4af22e93cc21e9257ffedd";
inline constexpr char kTestFileSha256[] =
  "6ebb3d2fee246a4e99363262ddf8a00a3c41bee6014c373ed9d9216ba7f651b8";
inline constexpr char kArchiveSha256[] =
  "0d7b054fea010270e9b3f06411c654c5e59547732ad626381980baffe0a23fb0";

inline constexpr std::uint32_t kBaseSeed = 294;
inline constexpr std::uint32_t kLoraSeed = 295;

/** Per-step sample counts of role 1 in the three-step DP groups. */
inline constexpr std::array<std::size_t, 3> kRole1GroupCounts{19, 19, 18};
inline constexpr std::size_t kRole0StepsPerGroup = 24;
inline constexpr std::size_t kRole1GroupSamples = 19 + 19 + 18;
inline constexpr std::size_t kRole0GroupSamples = 3 * 24;

// ---------------------------------------------------------------------------
// Small file and digest helpers.
// ---------------------------------------------------------------------------

inline std::string
sha256Hex(const std::string& data)
{
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest);
  static const char hex[] = "0123456789abcdef";
  std::string result;
  result.reserve(SHA256_DIGEST_LENGTH * 2);
  for (const auto byte : digest) {
    result.push_back(hex[byte >> 4]);
    result.push_back(hex[byte & 0x0f]);
  }
  return result;
}

inline std::string
readRawFile(const std::filesystem::path& path)
{
  std::ifstream stream(path, std::ios::binary);
  if (!stream)
    throw std::runtime_error("cannot read " + path.string());
  std::string wire((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
  if (wire.empty())
    throw std::runtime_error("file is empty: " + path.string());
  return wire;
}

// ---------------------------------------------------------------------------
// Raw dataset rows, sample identity and the deterministic split.
// ---------------------------------------------------------------------------

struct DigitsSample
{
  /** Sample ID: raw file SHA-256 plus the 1-based original line number. */
  std::string id;
  std::size_t line = 0;
  std::vector<float> features; // [64], pixel / 16
  std::vector<float> labels;   // [10], one-hot
  int label = -1;
};

struct DigitsDataset
{
  std::string trainingSha256;
  std::string testSha256;
  /** Base rows: class-index outer, label 0..9 inner, interleaved. */
  std::vector<DigitsSample> base;
  /** LoRA role 0 (甲): 720 rows, ascending original line order. */
  std::vector<DigitsSample> role0;
  /** LoRA role 1 (乙): 560 rows, ascending original line order. */
  std::vector<DigitsSample> role1;
  /** Held-out validation rows: 320 rows, ascending original line order. */
  std::vector<DigitsSample> validation;
  /** Test rows: all 1797 rows in original file order. */
  std::vector<DigitsSample> test;
};

struct LineParts
{
  std::vector<int> values;
};

inline LineParts
parseDigitLine(const std::string& line, std::size_t lineNumber)
{
  LineParts parts;
  std::size_t begin = 0;
  while (true) {
    const auto comma = line.find(',', begin);
    const auto token = line.substr(begin, comma == std::string::npos
                                            ? std::string::npos : comma - begin);
    if (token.empty() || token.size() > 2)
      throw std::runtime_error("optdigits line " + std::to_string(lineNumber) +
                               " has an invalid field");
    int value = 0;
    for (const auto character : token) {
      if (character < '0' || character > '9')
        throw std::runtime_error("optdigits line " + std::to_string(lineNumber) +
                                 " has a non-digit field");
      value = value * 10 + (character - '0');
    }
    parts.values.push_back(value);
    if (comma == std::string::npos)
      break;
    begin = comma + 1;
  }
  if (parts.values.size() != 65)
    throw std::runtime_error("optdigits line " + std::to_string(lineNumber) +
                             " has " + std::to_string(parts.values.size()) +
                             " fields instead of 65");
  return parts;
}

/** Parse one raw file into ordered samples; the raw bytes must match the
 * committed digest and the exact row count. */
inline std::vector<DigitsSample>
readDigitsFile(const std::filesystem::path& path, const std::string& expectedSha256,
               std::size_t expectedRows)
{
  const auto wire = readRawFile(path);
  const auto digest = sha256Hex(wire);
  if (digest != expectedSha256)
    throw std::runtime_error("raw file " + path.string() + " has SHA-256 " + digest +
                             ", expected sha256:" + expectedSha256);
  std::vector<DigitsSample> rows;
  rows.reserve(expectedRows);
  std::size_t lineNumber = 0;
  std::size_t begin = 0;
  while (begin < wire.size()) {
    auto end = wire.find('\n', begin);
    if (end == std::string::npos)
      end = wire.size();
    const auto line = wire.substr(begin, end - begin);
    ++lineNumber;
    if (line.empty())
      throw std::runtime_error("optdigits file " + path.string() + " has an empty line at " +
                               std::to_string(lineNumber));
    const auto parts = parseDigitLine(line, lineNumber);
    DigitsSample sample;
    sample.id = "sha256:" + digest + ":line:" + std::to_string(lineNumber);
    sample.line = lineNumber;
    sample.label = parts.values.back();
    if (sample.label < 0 || sample.label >= 10)
      throw std::runtime_error("optdigits line " + std::to_string(lineNumber) +
                               " has a label outside 0..9");
    sample.features.resize(static_cast<std::size_t>(kFeatureWidth));
    for (std::size_t index = 0; index < sample.features.size(); ++index) {
      const auto pixel = parts.values[index];
      if (pixel < 0 || pixel > 16)
        throw std::runtime_error("optdigits line " + std::to_string(lineNumber) +
                                 " has a pixel outside 0..16");
      sample.features[index] = static_cast<float>(pixel) / 16.0f;
    }
    sample.labels.assign(static_cast<std::size_t>(kLabelWidth), 0.0f);
    sample.labels[static_cast<std::size_t>(sample.label)] = 1.0f;
    rows.push_back(std::move(sample));
    if (end == wire.size())
      break;
    begin = end + 1;
  }
  if (rows.size() != expectedRows)
    throw std::runtime_error("optdigits file " + path.string() + " has " +
                             std::to_string(rows.size()) + " rows, expected " +
                             std::to_string(expectedRows));
  return rows;
}

inline std::string
joinIds(const std::vector<DigitsSample>& rows)
{
  std::string joined;
  for (const auto& row : rows) {
    if (!joined.empty())
      joined += ",";
    joined += row.id;
  }
  return joined;
}

inline std::string
idsDigest(const std::vector<DigitsSample>& rows)
{
  return "sha256:" + sha256Hex(joinIds(rows));
}

/** Build the fixed split from the raw files under `dataDirectory`.
 *
 *  Per-class numbering follows the original training-file order:
 *  [0,16) is the frozen-base set, [16,144) is the LoRA set, [144,176) is the
 *  held-out validation set and later rows are unused.  LoRA rows are numbered
 *  again from 0 inside their class: classes 0-4 give role 0 the first 112 rows
 *  and role 1 the remaining 16; classes 5-9 give role 0 the first 32 rows and
 *  role 1 the remaining 96.  Each role iterates its own rows in ascending
 *  original line order.  The 1797 test rows are kept in file order.
 */
inline DigitsDataset
buildDigitsDataset(const std::filesystem::path& dataDirectory)
{
  const auto training = readDigitsFile(dataDirectory / kTrainingFileName,
                                       kTrainingFileSha256, kTrainingFileRows);
  const auto test = readDigitsFile(dataDirectory / kTestFileName, kTestFileSha256,
                                   kTestFileRows);
  std::array<std::vector<std::size_t>, 10> byClass;
  for (std::size_t index = 0; index < training.size(); ++index)
    byClass[static_cast<std::size_t>(training[index].label)].push_back(index);
  for (std::size_t label = 0; label < byClass.size(); ++label)
    if (byClass[label].size() < kTrainingRowsUsedPerClass)
      throw std::runtime_error("training class " + std::to_string(label) + " has " +
                               std::to_string(byClass[label].size()) +
                               " rows, fewer than the 176 the recipe needs");

  DigitsDataset dataset;
  dataset.trainingSha256 = kTrainingFileSha256;
  dataset.testSha256 = kTestFileSha256;
  // Base: class-index outer, label 0..9 inner.
  for (std::size_t classIndex = 0; classIndex < kBasePerClass; ++classIndex)
    for (std::size_t label = 0; label < 10; ++label)
      dataset.base.push_back(training[byClass[label][classIndex]]);
  // LoRA: per-class renumbering [0,128); role 0 and role 1 split by label.
  std::vector<DigitsSample> role0;
  std::vector<DigitsSample> role1;
  for (std::size_t label = 0; label < 10; ++label) {
    const auto offset = kBasePerClass;
    const std::size_t role0Count = label <= 4 ? 112 : 32;
    const std::size_t role1Count = kLoraPerClass - role0Count;
    for (std::size_t index = 0; index < role0Count; ++index)
      role0.push_back(training[byClass[label][offset + index]]);
    for (std::size_t index = 0; index < role1Count; ++index)
      role1.push_back(training[byClass[label][offset + role0Count + index]]);
    for (std::size_t index = 0; index < kValidationPerClass; ++index)
      dataset.validation.push_back(
        training[byClass[label][offset + kLoraPerClass + index]]);
  }
  const auto byLine = [] (const DigitsSample& left, const DigitsSample& right) {
    return left.line < right.line;
  };
  std::sort(role0.begin(), role0.end(), byLine);
  std::sort(role1.begin(), role1.end(), byLine);
  std::sort(dataset.validation.begin(), dataset.validation.end(), byLine);
  dataset.role0 = std::move(role0);
  dataset.role1 = std::move(role1);
  dataset.test = test;

  // The three training groups and the test file are pairwise disjoint, and
  // every role contains all ten classes.
  std::set<std::string> seen;
  const auto addAll = [&seen] (const std::vector<DigitsSample>& rows, const char* name) {
    for (const auto& row : rows)
      if (!seen.insert(row.id).second)
        throw std::runtime_error(std::string("sample ") + row.id + " appears in both groups (" +
                                 name + ")");
  };
  addAll(dataset.base, "base");
  addAll(dataset.role0, "role0");
  addAll(dataset.role1, "role1");
  addAll(dataset.validation, "validation");
  addAll(dataset.test, "test");
  if (dataset.base.size() != kBaseSamples || dataset.role0.size() != kRoleRows0 ||
      dataset.role1.size() != kRoleRows1 || dataset.validation.size() != kValidationRows ||
      dataset.test.size() != kTestFileRows)
    throw std::runtime_error("digit split counts differ from the recipe");
  for (const auto& role : {&dataset.role0, &dataset.role1}) {
    std::array<std::size_t, 10> counts{};
    for (const auto& row : *role)
      ++counts[static_cast<std::size_t>(row.label)];
    for (const auto count : counts)
      if (count == 0)
        throw std::runtime_error("a LoRA role is missing at least one class");
  }
  return dataset;
}

// ---------------------------------------------------------------------------
// Frozen base training (FP64) and rank-2 LoRA initialisation.
// ---------------------------------------------------------------------------

/** Frozen base in ONNX initializer layout: W1[64,32] and W2[32,10], FP32. */
struct DigitsBase
{
  std::vector<float> w1;
  std::vector<float> w2;
};

/** Trainable rank-2 factors in graph layout. */
struct DigitsAdapter
{
  std::vector<float> a1; // [2,64]
  std::vector<float> b1; // [32,2]
  std::vector<float> a2; // [2,32]
  std::vector<float> b2; // [10,2]
};

struct DigitsBaseTraining
{
  DigitsBase base;
  double initialTrainCe = 0.0;
  double finalTrainCeFp64 = 0.0;
  double finalTrainCeFp32 = 0.0;
};

inline std::vector<double>
toDoubleDigits(const std::vector<float>& values)
{
  return std::vector<double>(values.begin(), values.end());
}

inline std::vector<float>
toFloatDigits(const std::vector<double>& values)
{
  std::vector<float> result(values.size());
  for (std::size_t index = 0; index < values.size(); ++index)
    result[index] = static_cast<float>(values[index]);
  return result;
}

/** Row-major [rows, 10] logits of the two-layer MLP with effective weights in
 * ONNX layout ([in,out]); stable log-softmax is applied only for the loss. */
inline std::vector<double>
forwardLogits(const std::vector<double>& w1, const std::vector<double>& w2,
              const std::vector<double>& features, std::size_t rows)
{
  const auto featureWidth = static_cast<std::size_t>(kFeatureWidth);
  const auto hiddenWidth = static_cast<std::size_t>(kHiddenWidth);
  const auto labelWidth = static_cast<std::size_t>(kLabelWidth);
  std::vector<double> hidden(rows * hiddenWidth, 0.0);
  std::vector<double> logits(rows * labelWidth, 0.0);
  for (std::size_t row = 0; row < rows; ++row) {
    for (std::size_t unit = 0; unit < hiddenWidth; ++unit) {
      double value = 0.0;
      for (std::size_t column = 0; column < featureWidth; ++column)
        value += features[row * featureWidth + column] * w1[column * hiddenWidth + unit];
      hidden[row * hiddenWidth + unit] = std::tanh(value);
    }
    for (std::size_t label = 0; label < labelWidth; ++label) {
      double value = 0.0;
      for (std::size_t unit = 0; unit < hiddenWidth; ++unit)
        value += hidden[row * hiddenWidth + unit] * w2[unit * labelWidth + label];
      logits[row * labelWidth + label] = value;
    }
  }
  return logits;
}

/** Per-row cross-entropy from logits and one-hot labels, computed with a
 * stable max-shifted log-sum-exp. */
inline std::vector<double>
rowCrossEntropy(const std::vector<double>& logits, const std::vector<double>& labels,
                std::size_t rows)
{
  const auto labelWidth = static_cast<std::size_t>(kLabelWidth);
  std::vector<double> losses(rows, 0.0);
  for (std::size_t row = 0; row < rows; ++row) {
    double maximum = -1e300;
    for (std::size_t label = 0; label < labelWidth; ++label)
      maximum = std::max(maximum, logits[row * labelWidth + label]);
    double sum = 0.0;
    for (std::size_t label = 0; label < labelWidth; ++label)
      sum += std::exp(logits[row * labelWidth + label] - maximum);
    const double logSumExp = maximum + std::log(sum);
    double loss = 0.0;
    for (std::size_t label = 0; label < labelWidth; ++label)
      loss += labels[row * labelWidth + label] * (logSumExp - logits[row * labelWidth + label]);
    losses[row] = loss;
  }
  return losses;
}

/** Softmax probabilities of one row, computed from the row's logits. */
inline void
softmaxRow(const double* logits, double* probability)
{
  const auto labelWidth = static_cast<std::size_t>(kLabelWidth);
  double maximum = -1e300;
  for (std::size_t label = 0; label < labelWidth; ++label)
    maximum = std::max(maximum, logits[label]);
  double sum = 0.0;
  for (std::size_t label = 0; label < labelWidth; ++label) {
    probability[label] = std::exp(logits[label] - maximum);
    sum += probability[label];
  }
  for (std::size_t label = 0; label < labelWidth; ++label)
    probability[label] /= sum;
}

struct DigitsGradient
{
  std::vector<double> a1;
  std::vector<double> b1;
  std::vector<double> a2;
  std::vector<double> b2;
};

struct DigitsState
{
  std::vector<double> a1;
  std::vector<double> b1;
  std::vector<double> a2;
  std::vector<double> b2;
};

inline DigitsAdapter
adapterFromState(const DigitsState& state)
{
  return {toFloatDigits(state.a1), toFloatDigits(state.b1), toFloatDigits(state.a2),
          toFloatDigits(state.b2)};
}

inline DigitsState
stateFromAdapter(const DigitsAdapter& adapter)
{
  return {toDoubleDigits(adapter.a1), toDoubleDigits(adapter.b1),
          toDoubleDigits(adapter.a2), toDoubleDigits(adapter.b2)};
}

inline DigitsState
initialState(const DigitsAdapter& adapter)
{
  return stateFromAdapter(adapter);
}

/** All-zero adapter factors: the prediction graph with these inputs reproduces
 * the frozen base exactly (W_eff = W0). */
inline DigitsState
zeroState()
{
  DigitsState state;
  state.a1.assign(2 * static_cast<std::size_t>(kFeatureWidth), 0.0);
  state.b1.assign(static_cast<std::size_t>(kHiddenWidth) * 2, 0.0);
  state.a2.assign(2 * static_cast<std::size_t>(kHiddenWidth), 0.0);
  state.b2.assign(static_cast<std::size_t>(kLabelWidth) * 2, 0.0);
  return state;
}

/** Effective weights W = W0 + (alpha/r) * B * A in ONNX layout. */
inline void
effectiveWeights(const DigitsBase& base, const DigitsState& state,
                 std::vector<double>& w1, std::vector<double>& w2)
{
  const auto featureWidth = static_cast<std::size_t>(kFeatureWidth);
  const auto hiddenWidth = static_cast<std::size_t>(kHiddenWidth);
  const auto labelWidth = static_cast<std::size_t>(kLabelWidth);
  w1 = toDoubleDigits(base.w1);
  w2 = toDoubleDigits(base.w2);
  for (std::size_t unit = 0; unit < hiddenWidth; ++unit)
    for (std::size_t column = 0; column < featureWidth; ++column) {
      double value = 0.0;
      for (std::size_t rank = 0; rank < 2; ++rank)
        value += state.b1[unit * 2 + rank] * state.a1[rank * featureWidth + column];
      w1[column * hiddenWidth + unit] += kAlphaOverRank * value;
    }
  for (std::size_t label = 0; label < labelWidth; ++label)
    for (std::size_t unit = 0; unit < hiddenWidth; ++unit) {
      double value = 0.0;
      for (std::size_t rank = 0; rank < 2; ++rank)
        value += state.b2[label * 2 + rank] * state.a2[rank * hiddenWidth + unit];
      w2[unit * labelWidth + label] += kAlphaOverRank * value;
    }
}

/** Summed factor gradient over `rows` samples for one fixed state.  The
 * gradient is not divided by the row count: DP divides once at the step and
 * FedAvg divides once per local batch.
 *
 * `alphaScale` is the LoRA chain-rule scale (alpha/r for the correct graph);
 * `frozenBackpropW2` selects the wrong variant that backpropagates through
 * the frozen W0_2 instead of the effective adapter weight. */
inline DigitsGradient
loraGradientSum(const DigitsBase& base, const DigitsState& state,
                const std::vector<double>& features, const std::vector<double>& labels,
                std::size_t rows, double alphaScale = kAlphaOverRank,
                bool frozenBackpropW2 = false)
{
  const auto featureWidth = static_cast<std::size_t>(kFeatureWidth);
  const auto hiddenWidth = static_cast<std::size_t>(kHiddenWidth);
  const auto labelWidth = static_cast<std::size_t>(kLabelWidth);
  std::vector<double> w1;
  std::vector<double> w2;
  effectiveWeights(base, state, w1, w2);
  // Forward pass, keeping H for the backward pass.
  std::vector<double> hidden(rows * hiddenWidth, 0.0);
  std::vector<double> probabilities(rows * labelWidth, 0.0);
  for (std::size_t row = 0; row < rows; ++row) {
    for (std::size_t unit = 0; unit < hiddenWidth; ++unit) {
      double value = 0.0;
      for (std::size_t column = 0; column < featureWidth; ++column)
        value += features[row * featureWidth + column] * w1[column * hiddenWidth + unit];
      hidden[row * hiddenWidth + unit] = std::tanh(value);
    }
    std::array<double, 10> logits{};
    for (std::size_t label = 0; label < labelWidth; ++label) {
      double value = 0.0;
      for (std::size_t unit = 0; unit < hiddenWidth; ++unit)
        value += hidden[row * hiddenWidth + unit] * w2[unit * labelWidth + label];
      logits[label] = value;
    }
    std::array<double, 10> rowProbability{};
    softmaxRow(logits.data(), rowProbability.data());
    for (std::size_t label = 0; label < labelWidth; ++label)
      probabilities[row * labelWidth + label] = rowProbability[label];
  }
  // dW2 = H^T E, dW1 = X^T (E W2^T * (1 - H^2)).
  std::vector<double> dw2(hiddenWidth * labelWidth, 0.0);
  std::vector<double> error(rows * labelWidth, 0.0);
  for (std::size_t row = 0; row < rows; ++row)
    for (std::size_t label = 0; label < labelWidth; ++label)
      error[row * labelWidth + label] =
        probabilities[row * labelWidth + label] - labels[row * labelWidth + label];
  for (std::size_t unit = 0; unit < hiddenWidth; ++unit)
    for (std::size_t label = 0; label < labelWidth; ++label) {
      double value = 0.0;
      for (std::size_t row = 0; row < rows; ++row)
        value += hidden[row * hiddenWidth + unit] * error[row * labelWidth + label];
      dw2[unit * labelWidth + label] = value;
    }
  const std::vector<double>& backW2 = frozenBackpropW2
    ? toDoubleDigits(base.w2) : w2;
  std::vector<double> dw1(featureWidth * hiddenWidth, 0.0);
  for (std::size_t row = 0; row < rows; ++row) {
    for (std::size_t unit = 0; unit < hiddenWidth; ++unit) {
      double dh = 0.0;
      for (std::size_t label = 0; label < labelWidth; ++label)
        dh += error[row * labelWidth + label] * backW2[unit * labelWidth + label];
      const double h = hidden[row * hiddenWidth + unit];
      const double dz = dh * (1.0 - h * h);
      for (std::size_t column = 0; column < featureWidth; ++column)
        dw1[column * hiddenWidth + unit] += features[row * featureWidth + column] * dz;
    }
  }
  // Chain the effective-weight gradient to the four factors:
  // ddelta1 = alpha * dW1^T, dB1 = ddelta1 A1^T, dA1 = B1^T ddelta1; layer 2
  // likewise with dW2 [32,10].
  DigitsGradient gradient;
  gradient.a1.assign(2 * featureWidth, 0.0);
  gradient.b1.assign(hiddenWidth * 2, 0.0);
  gradient.a2.assign(2 * hiddenWidth, 0.0);
  gradient.b2.assign(labelWidth * 2, 0.0);
  for (std::size_t unit = 0; unit < hiddenWidth; ++unit)
    for (std::size_t column = 0; column < featureWidth; ++column) {
      const double ddelta = alphaScale * dw1[column * hiddenWidth + unit];
      for (std::size_t rank = 0; rank < 2; ++rank) {
        gradient.b1[unit * 2 + rank] += ddelta * state.a1[rank * featureWidth + column];
        gradient.a1[rank * featureWidth + column] += state.b1[unit * 2 + rank] * ddelta;
      }
    }
  for (std::size_t label = 0; label < labelWidth; ++label)
    for (std::size_t unit = 0; unit < hiddenWidth; ++unit) {
      const double ddelta = alphaScale * dw2[unit * labelWidth + label];
      for (std::size_t rank = 0; rank < 2; ++rank) {
        gradient.b2[label * 2 + rank] += ddelta * state.a2[rank * hiddenWidth + unit];
        gradient.a2[rank * hiddenWidth + unit] += state.b2[label * 2 + rank] * ddelta;
      }
    }
  return gradient;
}

inline void
applyGradient(DigitsState& state, const DigitsGradient& gradient, double learningRate,
              double scale = 1.0)
{
  const auto update = [&] (std::vector<double>& into, const std::vector<double>& from) {
    for (std::size_t index = 0; index < into.size(); ++index)
      into[index] -= learningRate * scale * from[index];
  };
  update(state.a1, gradient.a1);
  update(state.b1, gradient.b1);
  update(state.a2, gradient.a2);
  update(state.b2, gradient.b2);
}

/** FP64 base training: 160 interleaved labelled rows, batch 32, mean
 * cross-entropy, plain SGD with learning rate 0.1, 24 fixed passes.  W1 and W2
 * are converted to FP32 once at the end. */
inline DigitsBaseTraining
trainFrozenBase(const std::vector<DigitsSample>& baseSamples)
{
  if (baseSamples.size() != kBaseSamples)
    throw std::runtime_error("frozen-base training requires exactly 160 rows");
  const auto featureWidth = static_cast<std::size_t>(kFeatureWidth);
  const auto hiddenWidth = static_cast<std::size_t>(kHiddenWidth);
  const auto labelWidth = static_cast<std::size_t>(kLabelWidth);

  // Fill order: output dimension outer, input dimension inner, W1 then W2.
  std::mt19937 engine(kBaseSeed);
  std::vector<double> w1(featureWidth * hiddenWidth, 0.0);
  std::vector<double> w2(hiddenWidth * labelWidth, 0.0);
  const double limit1 = std::sqrt(6.0 / static_cast<double>(kFeatureWidth + kHiddenWidth));
  const double limit2 = std::sqrt(6.0 / static_cast<double>(kHiddenWidth + kLabelWidth));
  for (std::size_t unit = 0; unit < hiddenWidth; ++unit)
    for (std::size_t column = 0; column < featureWidth; ++column) {
      const double raw = static_cast<double>(engine());
      w1[column * hiddenWidth + unit] =
        (2.0 * raw / 4294967296.0 - 1.0) * limit1;
    }
  for (std::size_t label = 0; label < labelWidth; ++label)
    for (std::size_t unit = 0; unit < hiddenWidth; ++unit) {
      const double raw = static_cast<double>(engine());
      w2[unit * labelWidth + label] =
        (2.0 * raw / 4294967296.0 - 1.0) * limit2;
    }

  std::vector<double> features;
  std::vector<double> labels;
  for (const auto& sample : baseSamples) {
    features.insert(features.end(), sample.features.begin(), sample.features.end());
    labels.insert(labels.end(), sample.labels.begin(), sample.labels.end());
  }
  const auto meanCe = [&] (const std::vector<double>& currentW1,
                           const std::vector<double>& currentW2) {
    const auto logits = forwardLogits(currentW1, currentW2, features, baseSamples.size());
    const auto losses = rowCrossEntropy(logits, labels, baseSamples.size());
    double sum = 0.0;
    for (const auto value : losses) sum += value;
    return sum / static_cast<double>(baseSamples.size());
  };
  DigitsBaseTraining result;
  result.initialTrainCe = meanCe(w1, w2);

  for (std::size_t epoch = 0; epoch < kBaseEpochs; ++epoch) {
    for (std::size_t begin = 0; begin < kBaseSamples; begin += kBaseBatchRows) {
      const auto count = std::min(kBaseBatchRows, kBaseSamples - begin);
      // Forward on the batch.
      std::vector<double> hidden(count * hiddenWidth, 0.0);
      std::vector<double> error(count * labelWidth, 0.0);
      for (std::size_t row = 0; row < count; ++row) {
        const auto index = begin + row;
        for (std::size_t unit = 0; unit < hiddenWidth; ++unit) {
          double value = 0.0;
          for (std::size_t column = 0; column < featureWidth; ++column)
            value += features[index * featureWidth + column] *
                     w1[column * hiddenWidth + unit];
          hidden[row * hiddenWidth + unit] = std::tanh(value);
        }
        std::array<double, 10> logits{};
        for (std::size_t label = 0; label < labelWidth; ++label) {
          double value = 0.0;
          for (std::size_t unit = 0; unit < hiddenWidth; ++unit)
            value += hidden[row * hiddenWidth + unit] * w2[unit * labelWidth + label];
          logits[label] = value;
        }
        std::array<double, 10> probability{};
        softmaxRow(logits.data(), probability.data());
        for (std::size_t label = 0; label < labelWidth; ++label)
          error[row * labelWidth + label] =
            (probability[label] - labels[index * labelWidth + label]) /
            static_cast<double>(count);
      }
      // dW2 = H^T E, dW1 = X^T (E W2^T * (1 - H^2)).
      std::vector<double> dw2(hiddenWidth * labelWidth, 0.0);
      std::vector<double> dw1(featureWidth * hiddenWidth, 0.0);
      for (std::size_t unit = 0; unit < hiddenWidth; ++unit)
        for (std::size_t label = 0; label < labelWidth; ++label) {
          double value = 0.0;
          for (std::size_t row = 0; row < count; ++row)
            value += hidden[row * hiddenWidth + unit] * error[row * labelWidth + label];
          dw2[unit * labelWidth + label] = value;
        }
      for (std::size_t row = 0; row < count; ++row) {
        const auto index = begin + row;
        for (std::size_t unit = 0; unit < hiddenWidth; ++unit) {
          double dh = 0.0;
          for (std::size_t label = 0; label < labelWidth; ++label)
            dh += error[row * labelWidth + label] * w2[unit * labelWidth + label];
          const double h = hidden[row * hiddenWidth + unit];
          const double dz = dh * (1.0 - h * h);
          for (std::size_t column = 0; column < featureWidth; ++column)
            dw1[column * hiddenWidth + unit] +=
              features[index * featureWidth + column] * dz;
        }
      }
      for (std::size_t index = 0; index < w1.size(); ++index)
        w1[index] -= kLearningRate * dw1[index];
      for (std::size_t index = 0; index < w2.size(); ++index)
        w2[index] -= kLearningRate * dw2[index];
    }
  }
  result.finalTrainCeFp64 = meanCe(w1, w2);
  result.base.w1 = toFloatDigits(w1);
  result.base.w2 = toFloatDigits(w2);
  result.finalTrainCeFp32 = meanCe(toDoubleDigits(result.base.w1),
                                   toDoubleDigits(result.base.w2));
  return result;
}

/** Independent std::mt19937(295) LoRA initialisation: A1 then A2, B zeros. */
inline DigitsAdapter
initialAdapter()
{
  std::mt19937 engine(kLoraSeed);
  DigitsAdapter adapter;
  adapter.a1.resize(2 * static_cast<std::size_t>(kFeatureWidth));
  adapter.a2.resize(2 * static_cast<std::size_t>(kHiddenWidth));
  adapter.b1.assign(static_cast<std::size_t>(kHiddenWidth) * 2, 0.0f);
  adapter.b2.assign(static_cast<std::size_t>(kLabelWidth) * 2, 0.0f);
  const double scale1 = 1.0 / std::sqrt(static_cast<double>(kFeatureWidth));
  const double scale2 = 1.0 / std::sqrt(static_cast<double>(kHiddenWidth));
  for (std::size_t rank = 0; rank < 2; ++rank)
    for (std::size_t column = 0; column < static_cast<std::size_t>(kFeatureWidth); ++column) {
      const double raw = static_cast<double>(engine());
      adapter.a1[rank * static_cast<std::size_t>(kFeatureWidth) + column] =
        static_cast<float>((2.0 * raw / 4294967296.0 - 1.0) * scale1);
    }
  for (std::size_t rank = 0; rank < 2; ++rank)
    for (std::size_t unit = 0; unit < static_cast<std::size_t>(kHiddenWidth); ++unit) {
      const double raw = static_cast<double>(engine());
      adapter.a2[rank * static_cast<std::size_t>(kHiddenWidth) + unit] =
        static_cast<float>((2.0 * raw / 4294967296.0 - 1.0) * scale2);
    }
  return adapter;
}

// ---------------------------------------------------------------------------
// Row access and independent reference strategies.
// ---------------------------------------------------------------------------

struct SampleRows
{
  std::vector<double> features;
  std::vector<double> labels;
  std::size_t rows = 0;
};

inline SampleRows
rowsOf(const std::vector<DigitsSample>& samples, std::size_t begin, std::size_t count)
{
  if (begin > samples.size() || count > samples.size() - begin)
    throw std::out_of_range("digit sample range exceeds the split order");
  SampleRows result;
  result.rows = count;
  result.features.reserve(count * static_cast<std::size_t>(kFeatureWidth));
  result.labels.reserve(count * static_cast<std::size_t>(kLabelWidth));
  for (std::size_t index = begin; index < begin + count; ++index) {
    const auto& sample = samples[index];
    result.features.insert(result.features.end(), sample.features.begin(),
                           sample.features.end());
    result.labels.insert(result.labels.end(), sample.labels.begin(), sample.labels.end());
  }
  return result;
}

/** Wrong DP aggregation: the mean of the two per-role means instead of one
 * division by the total valid sample count. */
enum class DpVariant
{
  Exact,
  PerRoleMean,
  MissingAlpha,
  FrozenW2Backprop,
};

/** Wrong FedAvg aggregation or gradient variants. */
enum class FedAvgVariant
{
  Exact,
  EqualWeightDeltas,
  DroppedTail,
  MissingAlpha,
  FrozenW2Backprop,
  MeanComposedDelta,
};

/** Synchronous DP-2 reference over the fixed 30-step table.  Each role reads a
 * contiguous slice of its own shard per step (role 0 24 rows, role 1 19, 19 or
 * 18 rows); the two summed gradients are added in sealed role order and
 * divided once by the step's actual total sample count, then plain SGD. */
inline void
applyDpStep(DigitsState& state, const DigitsBase& base,
            const std::vector<DigitsSample>& role0Samples,
            const std::vector<DigitsSample>& role1Samples,
            std::size_t step, DpVariant variant)
{
  const auto group = step / 3;
  const auto position = step % 3;
  const auto role0Focus = rowsOf(role0Samples, step * kRole0StepsPerGroup,
                                 kRole0StepsPerGroup);
  const auto role1Begin = group * kRole1GroupSamples +
    (position == 0 ? 0 : position == 1 ? 19 : 38);
  const auto role1Focus = rowsOf(role1Samples, role1Begin, kRole1GroupCounts[position]);
  const double alphaScale = variant == DpVariant::MissingAlpha ? 1.0 : kAlphaOverRank;
  const bool frozenW2 = variant == DpVariant::FrozenW2Backprop;
  const auto left = loraGradientSum(base, state, role0Focus.features, role0Focus.labels,
                                    role0Focus.rows, alphaScale, frozenW2);
  const auto right = loraGradientSum(base, state, role1Focus.features, role1Focus.labels,
                                     role1Focus.rows, alphaScale, frozenW2);
  const auto total = static_cast<double>(role0Focus.rows + role1Focus.rows);
  DigitsGradient combined{left.a1, left.b1, left.a2, left.b2};
  const auto accumulate = [&] (std::vector<double>& into, const std::vector<double>& from,
                               double scale) {
    for (std::size_t index = 0; index < into.size(); ++index)
      into[index] += scale * from[index];
  };
  if (variant == DpVariant::PerRoleMean) {
    accumulate(combined.a1, right.a1, static_cast<double>(role0Focus.rows) /
                                      static_cast<double>(role1Focus.rows));
    accumulate(combined.b1, right.b1, static_cast<double>(role0Focus.rows) /
                                      static_cast<double>(role1Focus.rows));
    accumulate(combined.a2, right.a2, static_cast<double>(role0Focus.rows) /
                                      static_cast<double>(role1Focus.rows));
    accumulate(combined.b2, right.b2, static_cast<double>(role0Focus.rows) /
                                      static_cast<double>(role1Focus.rows));
    applyGradient(state, combined, kLearningRate, 1.0 / static_cast<double>(role0Focus.rows) /
                                                  2.0);
    return;
  }
  accumulate(combined.a1, right.a1, 1.0);
  accumulate(combined.b1, right.b1, 1.0);
  accumulate(combined.a2, right.a2, 1.0);
  accumulate(combined.b2, right.b2, 1.0);
  applyGradient(state, combined, kLearningRate, 1.0 / total);
}

inline DigitsState
dpReference(const DigitsBase& base, const DigitsAdapter& adapter,
            const std::vector<DigitsSample>& role0Samples,
            const std::vector<DigitsSample>& role1Samples,
            DpVariant variant = DpVariant::Exact)
{
  DigitsState state = initialState(adapter);
  for (std::size_t step = 0; step < kDpSteps; ++step)
    applyDpStep(state, base, role0Samples, role1Samples, step, variant);
  return state;
}

/** One local FedAvg epoch: per-batch mean gradient applied immediately by plain
 * SGD.  The tail batch is kept unless `keepTail` is false. */
inline DigitsState
fedAvgLocalEpoch(const DigitsBase& base, const DigitsState& start,
                 const std::vector<DigitsSample>& samples, std::size_t batchRows,
                 bool keepTail, double alphaScale, bool frozenW2, std::size_t* usedRows)
{
  DigitsState local = start;
  std::size_t offset = 0;
  std::size_t used = 0;
  while (offset < samples.size()) {
    const auto count = std::min(batchRows, samples.size() - offset);
    if (!keepTail && count < batchRows)
      break;
    const auto batch = rowsOf(samples, offset, count);
    const auto gradient = loraGradientSum(base, local, batch.features, batch.labels,
                                          batch.rows, alphaScale, frozenW2);
    applyGradient(local, gradient, kLearningRate, 1.0 / static_cast<double>(count));
    used += count;
    offset += count;
  }
  if (usedRows != nullptr)
    *usedRows = used;
  return local;
}

/** FedAvg-2 reference: every round starts from the same committed theta_t,
 * each role traverses its own shard once, and the coordinator merges the
 * per-factor deltas by sample count (720:560). */
inline DigitsState
fedAvgReference(const DigitsBase& base, const DigitsAdapter& adapter,
                const std::vector<DigitsSample>& role0Samples,
                const std::vector<DigitsSample>& role1Samples,
                FedAvgVariant variant = FedAvgVariant::Exact)
{
  const bool keepTail = variant != FedAvgVariant::DroppedTail;
  const double alphaScale = variant == FedAvgVariant::MissingAlpha ? 1.0 : kAlphaOverRank;
  const bool frozenW2 = variant == FedAvgVariant::FrozenW2Backprop;
  DigitsState state = initialState(adapter);
  for (std::size_t round = 0; round < kFedAvgRounds; ++round) {
    const DigitsState theta = state;
    std::size_t used0 = 0;
    std::size_t used1 = 0;
    const auto local0 = fedAvgLocalEpoch(base, theta, role0Samples, kBatchRows, keepTail,
                                         alphaScale, frozenW2, &used0);
    const auto local1 = fedAvgLocalEpoch(base, theta, role1Samples, kBatchRows, keepTail,
                                         alphaScale, frozenW2, &used1);
    if (used0 == 0 || used1 == 0)
      throw std::runtime_error("a FedAvg role used no sample");
    const double weight0 = static_cast<double>(used0);
    const double weight1 = static_cast<double>(used1);
    const double total = weight0 + weight1;
    if (variant == FedAvgVariant::MeanComposedDelta) {
      // Wrong: average the composed W deltas and project them onto B only.
      std::vector<double> theta1;
      std::vector<double> theta2;
      std::vector<double> local10;
      std::vector<double> local20;
      std::vector<double> local11;
      std::vector<double> local21;
      effectiveWeights(base, theta, theta1, theta2);
      effectiveWeights(base, local0, local10, local20);
      effectiveWeights(base, local1, local11, local21);
      std::vector<double> dw1(theta1.size(), 0.0);
      std::vector<double> dw2(theta2.size(), 0.0);
      for (std::size_t index = 0; index < dw1.size(); ++index)
        dw1[index] = weight0 * (local10[index] - theta1[index]) +
                     weight1 * (local11[index] - theta1[index]);
      for (std::size_t index = 0; index < dw2.size(); ++index)
        dw2[index] = weight0 * (local20[index] - theta2[index]) +
                     weight1 * (local21[index] - theta2[index]);
      // Wrong: average the composed \(\alpha B A\) weight deltas by sample
      // count and project each onto B with the committed A held fixed:
      // \(\Delta b_{h,r} = \langle\Delta W_{:,h}, a_{r,:}\rangle /
      // (\alpha \|a_{r,:}\|^2)\).  This is the "mean BA" control; the exact
      // reference averages the four raw factor deltas instead.
      DigitsState next = theta;
      for (std::size_t rank = 0; rank < 2; ++rank) {
        double normA1 = 0.0;
        double normA2 = 0.0;
        for (std::size_t column = 0; column < static_cast<std::size_t>(kFeatureWidth); ++column)
          normA1 += theta.a1[rank * static_cast<std::size_t>(kFeatureWidth) + column] *
                    theta.a1[rank * static_cast<std::size_t>(kFeatureWidth) + column];
        for (std::size_t unit = 0; unit < static_cast<std::size_t>(kHiddenWidth); ++unit)
          normA2 += theta.a2[rank * static_cast<std::size_t>(kHiddenWidth) + unit] *
                    theta.a2[rank * static_cast<std::size_t>(kHiddenWidth) + unit];
        for (std::size_t unit = 0; unit < static_cast<std::size_t>(kHiddenWidth); ++unit) {
          double projection = 0.0;
          for (std::size_t column = 0; column < static_cast<std::size_t>(kFeatureWidth); ++column)
            projection +=
              (dw1[column * static_cast<std::size_t>(kHiddenWidth) + unit] / total) *
              theta.a1[rank * static_cast<std::size_t>(kFeatureWidth) + column];
          if (normA1 > 0.0)
            next.b1[unit * 2 + rank] += projection / (kAlphaOverRank * normA1);
        }
        for (std::size_t label = 0; label < static_cast<std::size_t>(kLabelWidth); ++label) {
          double projection = 0.0;
          for (std::size_t unit = 0; unit < static_cast<std::size_t>(kHiddenWidth); ++unit)
            projection +=
              (dw2[unit * static_cast<std::size_t>(kLabelWidth) + label] / total) *
              theta.a2[rank * static_cast<std::size_t>(kHiddenWidth) + unit];
          if (normA2 > 0.0)
            next.b2[label * 2 + rank] += projection / (kAlphaOverRank * normA2);
        }
      }
      state = next;
      continue;
    }
    DigitsState next = theta;
    const double share0 = variant == FedAvgVariant::EqualWeightDeltas
      ? 0.5 : weight0 / total;
    const double share1 = variant == FedAvgVariant::EqualWeightDeltas
      ? 0.5 : weight1 / total;
    const auto merge = [&] (std::vector<double>& into, const std::vector<double>& baseValue,
                            const std::vector<double>& first, const std::vector<double>& second) {
      for (std::size_t index = 0; index < into.size(); ++index)
        into[index] = baseValue[index] + share0 * (first[index] - baseValue[index]) +
                      share1 * (second[index] - baseValue[index]);
    };
    merge(next.a1, theta.a1, local0.a1, local1.a1);
    merge(next.b1, theta.b1, local0.b1, local1.b1);
    merge(next.a2, theta.a2, local0.a2, local1.a2);
    merge(next.b2, theta.b2, local0.b2, local1.b2);
    state = next;
  }
  return state;
}

// ---------------------------------------------------------------------------
// Evaluation metrics and independent reference expectations.
// ---------------------------------------------------------------------------

struct DigitsMetrics
{
  double crossEntropy = 0.0;
  double accuracy = 0.0;
  std::array<std::size_t, 10> correct{};
  std::array<std::size_t, 10> wrong{};
  std::size_t rows = 0;
};

/** Top-1 class: the smallest label index on a tie. */
inline std::size_t
topOneClass(const double* logits)
{
  std::size_t best = 0;
  for (std::size_t label = 1; label < static_cast<std::size_t>(kLabelWidth); ++label)
    if (logits[label] > logits[best])
      best = label;
  return best;
}

inline DigitsMetrics
computeMetrics(const std::vector<double>& logits, const std::vector<double>& labels)
{
  const auto labelWidth = static_cast<std::size_t>(kLabelWidth);
  if (labels.empty() || labels.size() % labelWidth != 0 || logits.size() != labels.size())
    throw std::invalid_argument("digit metric inputs have inconsistent sizes");
  const auto rows = labels.size() / labelWidth;
  DigitsMetrics metrics;
  metrics.rows = rows;
  double lossSum = 0.0;
  std::size_t correct = 0;
  for (std::size_t row = 0; row < rows; ++row) {
    std::size_t truth = 0;
    for (std::size_t label = 1; label < labelWidth; ++label)
      if (labels[row * labelWidth + label] > labels[row * labelWidth + truth])
        truth = label;
    const auto prediction = topOneClass(&logits[row * labelWidth]);
    if (prediction == truth) {
      ++correct;
      ++metrics.correct[truth];
    }
    else {
      ++metrics.wrong[truth];
    }
    const auto single = rowCrossEntropy(
      std::vector<double>(logits.begin() + static_cast<std::ptrdiff_t>(row * labelWidth),
                          logits.begin() + static_cast<std::ptrdiff_t>((row + 1) * labelWidth)),
      std::vector<double>(labels.begin() + static_cast<std::ptrdiff_t>(row * labelWidth),
                          labels.begin() + static_cast<std::ptrdiff_t>((row + 1) * labelWidth)),
      1);
    lossSum += single.front();
  }
  metrics.crossEntropy = lossSum / static_cast<double>(rows);
  metrics.accuracy = static_cast<double>(correct) / static_cast<double>(rows);
  return metrics;
}

inline std::vector<double>
holdoutLabels(const std::vector<DigitsSample>& samples)
{
  std::vector<double> labels;
  labels.reserve(samples.size() * static_cast<std::size_t>(kLabelWidth));
  for (const auto& sample : samples)
    labels.insert(labels.end(), sample.labels.begin(), sample.labels.end());
  return labels;
}

inline std::vector<double>
holdoutFeatures(const std::vector<DigitsSample>& samples)
{
  std::vector<double> features;
  features.reserve(samples.size() * static_cast<std::size_t>(kFeatureWidth));
  for (const auto& sample : samples)
    features.insert(features.end(), sample.features.begin(), sample.features.end());
  return features;
}

inline std::vector<double>
stateLogits(const DigitsBase& base, const DigitsState& state,
            const std::vector<DigitsSample>& samples)
{
  std::vector<double> w1;
  std::vector<double> w2;
  effectiveWeights(base, state, w1, w2);
  return forwardLogits(w1, w2, holdoutFeatures(samples), samples.size());
}

// ---------------------------------------------------------------------------
// Inline ONNX graph construction (ordinary operators only).
// ---------------------------------------------------------------------------

inline onnx::ModelProto
emptyModel(const std::string& name)
{
  onnx::ModelProto model;
  model.set_ir_version(7);
  model.add_opset_import()->set_version(13);
  model.mutable_graph()->set_name(name);
  return model;
}

inline void
addValueInfo(onnx::GraphProto* graph, const std::string& name,
             std::initializer_list<std::int64_t> dimensions, bool output = false)
{
  auto* value = output ? graph->add_output() : graph->add_input();
  value->set_name(name);
  auto* tensor = value->mutable_type()->mutable_tensor_type();
  tensor->set_elem_type(onnx::TensorProto::FLOAT);
  for (const auto dimension : dimensions)
    tensor->mutable_shape()->add_dim()->set_dim_value(dimension);
}

inline onnx::NodeProto*
addNode(onnx::GraphProto* graph, const std::string& op, const std::string& name,
        std::initializer_list<std::string> inputs, std::initializer_list<std::string> outputs)
{
  auto* node = graph->add_node();
  node->set_name(name);
  node->set_op_type(op);
  for (const auto& input : inputs)
    node->add_input(input);
  for (const auto& output : outputs)
    node->add_output(output);
  return node;
}

inline void
addTranspose(onnx::GraphProto* graph, const std::string& name, const std::string& input,
             const std::string& output, std::initializer_list<std::int64_t> perm)
{
  auto* node = addNode(graph, "Transpose", name, {input}, {output});
  auto* attribute = node->add_attribute();
  attribute->set_name("perm");
  attribute->set_type(onnx::AttributeProto::INTS);
  for (const auto value : perm)
    attribute->add_ints(value);
}

inline void
addAxisAttribute(onnx::GraphProto* graph, const std::string& op, const std::string& name,
                 const std::string& input, const std::string& output, std::int64_t axis)
{
  auto* node = addNode(graph, op, name, {input}, {output});
  auto* attribute = node->add_attribute();
  attribute->set_name("axis");
  attribute->set_type(onnx::AttributeProto::INT);
  attribute->set_i(axis);
}

inline void
addFloatInitializer(onnx::GraphProto* graph, const std::string& name,
                    std::initializer_list<std::int64_t> dimensions,
                    const std::vector<float>& values)
{
  auto* initializer = graph->add_initializer();
  initializer->set_name(name);
  initializer->set_data_type(onnx::TensorProto::FLOAT);
  for (const auto dimension : dimensions)
    initializer->add_dims(dimension);
  for (const auto value : values)
    initializer->add_float_data(value);
}

inline void
addInt64Initializer(onnx::GraphProto* graph, const std::string& name,
                    std::initializer_list<std::int64_t> dimensions,
                    std::initializer_list<std::int64_t> values)
{
  auto* initializer = graph->add_initializer();
  initializer->set_name(name);
  initializer->set_data_type(onnx::TensorProto::INT64);
  for (const auto dimension : dimensions)
    initializer->add_dims(dimension);
  for (const auto value : values)
    initializer->add_int64_data(value);
}

inline void
addReduceSum(onnx::GraphProto* graph, const std::string& name, const std::string& input,
             const std::string& axes, const std::string& output, std::int64_t keepdims)
{
  auto* node = addNode(graph, "ReduceSum", name, {input, axes}, {output});
  auto* attribute = node->add_attribute();
  attribute->set_name("keepdims");
  attribute->set_type(onnx::AttributeProto::INT);
  attribute->set_i(keepdims);
}

/** Shared frozen base, LoRA factors and forward pass of both graphs:
 * W_eff = W0 + (alpha/r) B A with W0 in [in, out] layout. */
inline void
addDigitsForward(onnx::GraphProto* graph, const DigitsBase& base)
{
  addFloatInitializer(graph, "W0_1",
                      {kFeatureWidth, kHiddenWidth}, base.w1);
  addFloatInitializer(graph, "W0_2",
                      {kHiddenWidth, kLabelWidth}, base.w2);
  addFloatInitializer(graph, "alpha_r", {1}, {static_cast<float>(kAlphaOverRank)});
  addNode(graph, "MatMul", "lora/delta1", {"B1", "A1"}, {"delta1"});
  addTranspose(graph, "lora/delta1t", "delta1", "delta1t", {1, 0});
  addNode(graph, "Mul", "lora/scaled1", {"delta1t", "alpha_r"}, {"scaled1"});
  addNode(graph, "Add", "lora/w1", {"W0_1", "scaled1"}, {"W1_eff"});
  addNode(graph, "MatMul", "lora/delta2", {"B2", "A2"}, {"delta2"});
  addTranspose(graph, "lora/delta2t", "delta2", "delta2t", {1, 0});
  addNode(graph, "Mul", "lora/scaled2", {"delta2t", "alpha_r"}, {"scaled2"});
  addNode(graph, "Add", "lora/w2", {"W0_2", "scaled2"}, {"W2_eff"});
  addNode(graph, "MatMul", "fc1", {"X", "W1_eff"}, {"Z1"});
  addNode(graph, "Tanh", "activation", {"Z1"}, {"H"});
  addNode(graph, "MatMul", "fc2", {"H", "W2_eff"}, {"logits"});
}

inline onnx::ModelProto
digitsTrainingModel(const DigitsBase& base)
{
  auto model = emptyModel("spec294-optdigits-training");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {kSampleCapacity, kFeatureWidth});
  addValueInfo(graph, "Y", {kSampleCapacity, kLabelWidth});
  addValueInfo(graph, "mask", {kSampleCapacity, 1});
  addValueInfo(graph, "A1", {kLoraRank, kFeatureWidth});
  addValueInfo(graph, "B1", {kHiddenWidth, kLoraRank});
  addValueInfo(graph, "A2", {kLoraRank, kHiddenWidth});
  addValueInfo(graph, "B2", {kLabelWidth, kLoraRank});
  addValueInfo(graph, "lossSum", {1}, true);
  addValueInfo(graph, "grad_A1", {kLoraRank, kFeatureWidth}, true);
  addValueInfo(graph, "grad_B1", {kHiddenWidth, kLoraRank}, true);
  addValueInfo(graph, "grad_A2", {kLoraRank, kHiddenWidth}, true);
  addValueInfo(graph, "grad_B2", {kLabelWidth, kLoraRank}, true);
  addFloatInitializer(graph, "one", {1}, {1.0f});
  addInt64Initializer(graph, "axis0", {1}, {0});
  addInt64Initializer(graph, "axis1", {1}, {1});
  addInt64Initializer(graph, "shape1", {1}, {1});
  addDigitsForward(graph, base);

  // Stable log-softmax cross-entropy, summed over valid mask rows.
  addAxisAttribute(graph, "LogSoftmax", "loss/log-softmax", "logits", "log_probs", 1);
  addAxisAttribute(graph, "Softmax", "loss/softmax", "logits", "prob", 1);
  addNode(graph, "Mul", "loss/y-logp", {"Y", "log_probs"}, {"y_logp"});
  addNode(graph, "Neg", "loss/neg", {"y_logp"}, {"neg_y_logp"});
  addReduceSum(graph, "loss/class-sum", "neg_y_logp", "axis1", "ce_rows", 1);
  addNode(graph, "Mul", "loss/masked", {"ce_rows", "mask"}, {"ce_masked"});
  addReduceSum(graph, "loss/sum", "ce_masked", "axis0", "loss_flat", 0);
  addNode(graph, "Reshape", "loss/shape", {"loss_flat", "shape1"}, {"lossSum"});

  // E = mask * (softmax(logits) - Y); dW2 = H^T E;
  // dH = E W2^T; dZ1 = dH * (1 - H^2); dW1 = X^T dZ1.
  addNode(graph, "Sub", "back/E-raw", {"prob", "Y"}, {"e_raw"});
  addNode(graph, "Mul", "back/E", {"e_raw", "mask"}, {"E"});
  addTranspose(graph, "back/Ht", "H", "Ht", {1, 0});
  addNode(graph, "MatMul", "back/dW2", {"Ht", "E"}, {"dW2"});
  addTranspose(graph, "back/W2t", "W2_eff", "W2t", {1, 0});
  addNode(graph, "MatMul", "back/dH", {"E", "W2t"}, {"dH"});
  addNode(graph, "Mul", "back/H2", {"H", "H"}, {"H2"});
  addNode(graph, "Sub", "back/one-minus", {"one", "H2"}, {"one_minus_H2"});
  addNode(graph, "Mul", "back/dZ1", {"dH", "one_minus_H2"}, {"dZ1"});
  addTranspose(graph, "back/Xt", "X", "Xt", {1, 0});
  addNode(graph, "MatMul", "back/dW1", {"Xt", "dZ1"}, {"dW1"});

  // LoRA chain rule: ddelta = (alpha/r) dW^T, dB = ddelta A^T, dA = B^T ddelta.
  addNode(graph, "Mul", "back/scaled-dW1", {"dW1", "alpha_r"}, {"scaled_dW1"});
  addTranspose(graph, "back/ddelta1", "scaled_dW1", "ddelta1", {1, 0});
  addTranspose(graph, "back/A1t", "A1", "A1t", {1, 0});
  addNode(graph, "MatMul", "back/dB1", {"ddelta1", "A1t"}, {"dB1"});
  addTranspose(graph, "back/B1t", "B1", "B1t", {1, 0});
  addNode(graph, "MatMul", "back/dA1", {"B1t", "ddelta1"}, {"dA1"});
  addNode(graph, "Mul", "back/scaled-dW2", {"dW2", "alpha_r"}, {"scaled_dW2"});
  addTranspose(graph, "back/ddelta2", "scaled_dW2", "ddelta2", {1, 0});
  addTranspose(graph, "back/A2t", "A2", "A2t", {1, 0});
  addNode(graph, "MatMul", "back/dB2", {"ddelta2", "A2t"}, {"dB2"});
  addTranspose(graph, "back/B2t", "B2", "B2t", {1, 0});
  addNode(graph, "MatMul", "back/dA2", {"B2t", "ddelta2"}, {"dA2"});
  addNode(graph, "Identity", "out/dA1", {"dA1"}, {"grad_A1"});
  addNode(graph, "Identity", "out/dB1", {"dB1"}, {"grad_B1"});
  addNode(graph, "Identity", "out/dA2", {"dA2"}, {"grad_A2"});
  addNode(graph, "Identity", "out/dB2", {"dB2"}, {"grad_B2"});
  return model;
}

inline onnx::ModelProto
digitsPredictionModel(const DigitsBase& base)
{
  auto model = emptyModel("spec294-optdigits-prediction");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {kSampleCapacity, kFeatureWidth});
  addValueInfo(graph, "A1", {kLoraRank, kFeatureWidth});
  addValueInfo(graph, "B1", {kHiddenWidth, kLoraRank});
  addValueInfo(graph, "A2", {kLoraRank, kHiddenWidth});
  addValueInfo(graph, "B2", {kLabelWidth, kLoraRank});
  addValueInfo(graph, "logits", {kSampleCapacity, kLabelWidth}, true);
  addDigitsForward(graph, base);
  return model;
}

} // namespace ndnsf::di::digits_fixture

#endif // NDNSF_TESTS_FIXTURES_SPEC294_DIGITS_TASK_HPP
