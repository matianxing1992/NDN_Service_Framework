#ifndef NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_ORACLE_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_ORACLE_HPP

// Independent C++ FP64 reference for the Spec 294 training fixtures.  It never
// calls the product optimizer, aggregation helpers or ONNX gradient results;
// every expected value is recomputed from the frozen constants and inputs.

#include "tests/fixtures/spec294/training-constants.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <vector>

namespace ndnsf::di::training_fixture {

using Matrix = std::vector<double>;

inline std::vector<double>
toDouble(const std::vector<float>& values)
{
  return std::vector<double>(values.begin(), values.end());
}

inline double
scalarLoss(double w, double x, double y)
{
  const double diff = w * x - y;
  return 0.5 * diff * diff;
}

inline double
scalarGradient(double w, double x, double y)
{
  return (w * x - y) * x;
}

/** Mean loss and summed gradient for a scalar batch in shard order. */
struct ScalarBatchReference
{
  double lossSum = 0.0;
  double gradientSum = 0.0;
  std::size_t validSamples = 0;
};

inline ScalarBatchReference
scalarBatchReference(double w, const std::vector<std::pair<double, double>>& samples)
{
  ScalarBatchReference result;
  for (const auto& [x, y] : samples) {
    result.lossSum += scalarLoss(w, x, y);
    result.gradientSum += scalarGradient(w, x, y);
    ++result.validSamples;
  }
  return result;
}

/** DP aggregation over role batches: one division by total valid samples. */
struct DpReference
{
  double gradient = 0.0;
  double loss = 0.0;
  std::size_t validSamples = 0;
};

inline DpReference
dpAggregate(const std::vector<ScalarBatchReference>& roles)
{
  DpReference result;
  double gradientSum = 0.0;
  double lossSum = 0.0;
  for (const auto& role : roles) {
    gradientSum += role.gradientSum;
    lossSum += role.lossSum;
    result.validSamples += role.validSamples;
  }
  if (result.validSamples == 0)
    throw std::invalid_argument("DP reference has no valid samples");
  result.gradient = gradientSum / static_cast<double>(result.validSamples);
  result.loss = lossSum / static_cast<double>(result.validSamples);
  return result;
}

inline double
sgdUpdate(double theta, double gradient, double learningRate)
{
  return theta - learningRate * gradient;
}

struct AdamWReferenceState
{
  std::vector<double> m;
  std::vector<double> v;
  std::uint64_t step = 0;
};

inline std::vector<double>
adamwUpdate(const std::vector<double>& theta, const std::vector<double>& gradient,
            double learningRate, double beta1, double beta2, double epsilon,
            double weightDecay, AdamWReferenceState& state)
{
  if (theta.size() != gradient.size())
    throw std::invalid_argument("AdamW reference size mismatch");
  if (state.m.empty())
    state.m.assign(theta.size(), 0.0);
  if (state.v.empty())
    state.v.assign(theta.size(), 0.0);
  const double bias1 = 1.0 - std::pow(beta1, static_cast<double>(state.step + 1));
  const double bias2 = 1.0 - std::pow(beta2, static_cast<double>(state.step + 1));
  std::vector<double> next(theta.size());
  for (std::size_t i = 0; i < theta.size(); ++i) {
    const double m = beta1 * state.m[i] + (1.0 - beta1) * gradient[i];
    const double v = beta2 * state.v[i] + (1.0 - beta2) * gradient[i] * gradient[i];
    const double update = (m / bias1) / (std::sqrt(v / bias2) + epsilon);
    next[i] = (1.0 - learningRate * weightDecay) * theta[i] - learningRate * update;
    state.m[i] = m;
    state.v[i] = v;
  }
  ++state.step;
  return next;
}

// ---------------------------------------------------------------------------
// Two-layer MLP reference: 4 -> 6 -> 3, tanh hidden, squared loss.
// ---------------------------------------------------------------------------

struct MlpReference
{
  // Effective weights in layout order.
  std::vector<double> w1; // [4, 6]
  std::vector<double> b1; // [6]
  std::vector<double> w2; // [6, 3]
  std::vector<double> b2; // [3]
};

struct MlpGradient
{
  std::vector<double> w1;
  std::vector<double> b1;
  std::vector<double> w2;
  std::vector<double> b2;
};

struct MlpForward
{
  std::vector<double> hidden; // [rows, 6]
  std::vector<double> logits; // [rows, 3]
  double lossSum = 0.0;
};

inline MlpForward
mlpForward(const MlpReference& p, const std::vector<double>& features,
           const std::vector<double>& labels, const std::vector<double>& mask,
           std::size_t rows)
{
  if (features.size() != rows * 4 || labels.size() != rows * 3 || mask.size() != rows)
    throw std::invalid_argument("MLP reference batch dimensions are invalid");
  MlpForward result;
  result.hidden.assign(rows * 6, 0.0);
  result.logits.assign(rows * 3, 0.0);
  for (std::size_t r = 0; r < rows; ++r) {
    for (std::size_t j = 0; j < 6; ++j) {
      double z = p.b1[j];
      for (std::size_t k = 0; k < 4; ++k)
        z += features[r * 4 + k] * p.w1[k * 6 + j];
      result.hidden[r * 6 + j] = std::tanh(z);
    }
    for (std::size_t j = 0; j < 3; ++j) {
      double z = p.b2[j];
      for (std::size_t a = 0; a < 6; ++a)
        z += result.hidden[r * 6 + a] * p.w2[a * 3 + j];
      result.logits[r * 3 + j] = z;
      const double diff = z - labels[r * 3 + j];
      result.lossSum += 0.5 * mask[r] * diff * diff;
    }
  }
  return result;
}

inline MlpGradient
mlpGradient(const MlpReference& p, const std::vector<double>& features,
            const std::vector<double>& labels, const std::vector<double>& mask,
            std::size_t rows)
{
  const auto forward = mlpForward(p, features, labels, mask, rows);
  MlpGradient gradient;
  gradient.w1.assign(24, 0.0);
  gradient.b1.assign(6, 0.0);
  gradient.w2.assign(18, 0.0);
  gradient.b2.assign(3, 0.0);
  std::vector<double> error(rows * 3, 0.0);
  for (std::size_t r = 0; r < rows; ++r) {
    for (std::size_t j = 0; j < 3; ++j) {
      const double diff = forward.logits[r * 3 + j] - labels[r * 3 + j];
      const double e = mask[r] * diff;
      error[r * 3 + j] = e;
      for (std::size_t a = 0; a < 6; ++a)
        gradient.w2[a * 3 + j] += forward.hidden[r * 6 + a] * e;
      gradient.b2[j] += e;
    }
  }
  for (std::size_t r = 0; r < rows; ++r) {
    for (std::size_t a = 0; a < 6; ++a) {
      double dz = 0.0;
      for (std::size_t j = 0; j < 3; ++j)
        dz += error[r * 3 + j] * p.w2[a * 3 + j];
      const double h = forward.hidden[r * 6 + a];
      dz *= (1.0 - h * h);
      for (std::size_t k = 0; k < 4; ++k)
        gradient.w1[k * 6 + a] += features[r * 4 + k] * dz;
      gradient.b1[a] += dz;
    }
  }
  return gradient;
}

/** Compute the effective MLP weights for a rank-1 LoRA program. */
inline MlpReference
mlpLoraReference(const std::vector<double>& a1, const std::vector<double>& b1,
                 const std::vector<double>& a2, const std::vector<double>& b2,
                 double alphaOverRank = 2.0)
{
  MlpReference result;
  result.w1 = toDouble(mlpFrozenW1());
  result.b1 = toDouble(mlpFrozenB1());
  result.w2 = toDouble(mlpFrozenW2());
  result.b2 = toDouble(mlpFrozenB2());
  // W1_eff[k,j] = W0_1[k,j] + scale * sum_r B1[j,r] A1[r,k]
  for (std::size_t j = 0; j < 6; ++j)
    for (std::size_t k = 0; k < 4; ++k)
      result.w1[k * 6 + j] += alphaOverRank * b1[j] * a1[k];
  // W2_eff[a,j] = W0_2[a,j] + scale * sum_r B2[j,r] A2[r,a]
  for (std::size_t j = 0; j < 3; ++j)
    for (std::size_t a = 0; a < 6; ++a)
      result.w2[a * 3 + j] += alphaOverRank * b2[j] * a2[a];
  return result;
}

/** Chain the effective-weight gradients back to the four LoRA factors. */
inline MlpGradient
mlpLoraGradient(const MlpGradient& effective, const std::vector<double>& a1,
                const std::vector<double>& b1, const std::vector<double>& a2,
                const std::vector<double>& b2, double alphaOverRank = 2.0)
{
  MlpGradient gradient;
  gradient.w1.assign(4, 0.0); // A1 [1,4] flattened
  gradient.b1.assign(6, 0.0); // B1 [6,1]
  gradient.w2.assign(6, 0.0); // A2 [1,6]
  gradient.b2.assign(3, 0.0); // B2 [3,1]
  // ddelta1[j,k] = alphaOverRank * dW1_eff[k,j]; dB1[j] = sum_k ddelta1[j,k] A1[k]
  for (std::size_t j = 0; j < 6; ++j) {
    double db = 0.0;
    for (std::size_t k = 0; k < 4; ++k) {
      const double ddelta = alphaOverRank * effective.w1[k * 6 + j];
      db += ddelta * a1[k];
      gradient.w1[k] += b1[j] * ddelta;
    }
    gradient.b1[j] += db;
  }
  // ddelta2[j,a] = alphaOverRank * dW2_eff[a,j]; dB2[j] = sum_a ddelta2[j,a] A2[a]
  for (std::size_t j = 0; j < 3; ++j) {
    double db = 0.0;
    for (std::size_t a = 0; a < 6; ++a) {
      const double ddelta = alphaOverRank * effective.w2[a * 3 + j];
      db += ddelta * a2[a];
      gradient.w2[a] += b2[j] * ddelta;
    }
    gradient.b2[j] += db;
  }
  return gradient;
}

inline std::vector<double>
mlpPredictReference(const MlpReference& p, const std::vector<double>& features,
                    std::size_t rows)
{
  std::vector<double> logits(rows * 3, 0.0);
  for (std::size_t r = 0; r < rows; ++r) {
    double hidden[6];
    for (std::size_t j = 0; j < 6; ++j) {
      double z = p.b1[j];
      for (std::size_t k = 0; k < 4; ++k)
        z += features[r * 4 + k] * p.w1[k * 6 + j];
      hidden[j] = std::tanh(z);
    }
    for (std::size_t j = 0; j < 3; ++j) {
      double z = p.b2[j];
      for (std::size_t a = 0; a < 6; ++a)
        z += hidden[a] * p.w2[a * 3 + j];
      logits[r * 3 + j] = z;
    }
  }
  return logits;
}

// ---------------------------------------------------------------------------
// Classification reference: 64 -> 32 -> 10, tanh, average cross-entropy over
// logical softmax, rank-2 LoRA adapters (alpha = 4, alpha/r = 2).
// ---------------------------------------------------------------------------

struct ClassificationReference
{
  std::vector<double> w1; // effective [64, 32]
  std::vector<double> w2; // effective [32, 10]
};

struct ClassificationGradient
{
  std::vector<double> a1; // [2, 64]
  std::vector<double> b1; // [32, 2]
  std::vector<double> a2; // [2, 32]
  std::vector<double> b2; // [10, 2]
};

inline ClassificationReference
classificationLoraReference(const std::vector<double>& a1, const std::vector<double>& b1,
                            const std::vector<double>& a2, const std::vector<double>& b2,
                            double alphaOverRank = 2.0)
{
  ClassificationReference result;
  result.w1 = toDouble(classificationBaseW1()); // [64,32]
  result.w2 = toDouble(classificationBaseW2()); // [32,10]
  // W1_eff[k,j] = W0_1[k,j] + scale * sum_r B1[j,r] A1[r,k]
  for (std::size_t j = 0; j < 32; ++j)
    for (std::size_t k = 0; k < 64; ++k)
      for (std::size_t r = 0; r < 2; ++r)
        result.w1[k * 32 + j] += alphaOverRank * b1[j * 2 + r] * a1[r * 64 + k];
  // W2_eff[a,j] = W0_2[a,j] + scale * sum_r B2[j,r] A2[r,a]
  for (std::size_t j = 0; j < 10; ++j)
    for (std::size_t a = 0; a < 32; ++a)
      for (std::size_t r = 0; r < 2; ++r)
        result.w2[a * 10 + j] += alphaOverRank * b2[j * 2 + r] * a2[r * 32 + a];
  return result;
}

struct ClassificationForward
{
  std::vector<double> hidden; // [rows, 32]
  std::vector<double> logits; // [rows, 10]
  double lossSum = 0.0;
};

inline ClassificationForward
classificationForward(const ClassificationReference& p,
                      const std::vector<double>& features,
                      const std::vector<double>& labels,
                      const std::vector<double>& mask, std::size_t rows)
{
  if (features.size() != rows * 64 || labels.size() != rows * 10 || mask.size() != rows)
    throw std::invalid_argument("classification reference batch dimensions are invalid");
  ClassificationForward result;
  result.hidden.assign(rows * 32, 0.0);
  result.logits.assign(rows * 10, 0.0);
  for (std::size_t r = 0; r < rows; ++r) {
    for (std::size_t j = 0; j < 32; ++j) {
      double z = 0.0;
      for (std::size_t k = 0; k < 64; ++k)
        z += features[r * 64 + k] * p.w1[k * 32 + j];
      result.hidden[r * 32 + j] = std::tanh(z);
    }
    double maxLogit = -1e300;
    for (std::size_t j = 0; j < 10; ++j) {
      double z = 0.0;
      for (std::size_t a = 0; a < 32; ++a)
        z += result.hidden[r * 32 + a] * p.w2[a * 10 + j];
      result.logits[r * 10 + j] = z;
      maxLogit = std::max(maxLogit, z);
    }
    double sumExp = 0.0;
    for (std::size_t j = 0; j < 10; ++j)
      sumExp += std::exp(result.logits[r * 10 + j] - maxLogit);
    const double logSumExp = maxLogit + std::log(sumExp);
    for (std::size_t j = 0; j < 10; ++j)
      result.lossSum += mask[r] * labels[r * 10 + j] * (logSumExp - result.logits[r * 10 + j]);
  }
  return result;
}

inline std::vector<double>
classificationPredictReference(const ClassificationReference& p,
                               const std::vector<double>& features, std::size_t rows)
{
  const auto forward = classificationForward(p, features,
    std::vector<double>(rows * 10, 0.0), std::vector<double>(rows, 1.0), rows);
  return forward.logits;
}

/** Full four-factor gradient using the original A/B factors for the chain rule. */
inline ClassificationGradient
classificationLoraGradient(const std::vector<double>& a1, const std::vector<double>& b1,
                           const std::vector<double>& a2, const std::vector<double>& b2,
                           const std::vector<double>& features,
                           const std::vector<double>& labels,
                           const std::vector<double>& mask, std::size_t rows,
                           double alphaOverRank = 2.0)
{
  const auto effective = classificationLoraReference(a1, b1, a2, b2, alphaOverRank);
  const auto forward = classificationForward(effective, features, labels, mask, rows);
  std::vector<double> error(rows * 10, 0.0);
  for (std::size_t r = 0; r < rows; ++r) {
    double maxLogit = -1e300;
    for (std::size_t j = 0; j < 10; ++j)
      maxLogit = std::max(maxLogit, forward.logits[r * 10 + j]);
    double sumExp = 0.0;
    std::vector<double> probability(10, 0.0);
    for (std::size_t j = 0; j < 10; ++j) {
      probability[j] = std::exp(forward.logits[r * 10 + j] - maxLogit);
      sumExp += probability[j];
    }
    for (std::size_t j = 0; j < 10; ++j) {
      probability[j] /= sumExp;
      error[r * 10 + j] = mask[r] * (probability[j] - labels[r * 10 + j]);
    }
  }
  std::vector<double> dw2(32 * 10, 0.0);
  std::vector<double> dh(rows * 32, 0.0);
  for (std::size_t a = 0; a < 32; ++a)
    for (std::size_t j = 0; j < 10; ++j) {
      double sum = 0.0;
      for (std::size_t r = 0; r < rows; ++r)
        sum += forward.hidden[r * 32 + a] * error[r * 10 + j];
      dw2[a * 10 + j] = sum;
    }
  for (std::size_t r = 0; r < rows; ++r)
    for (std::size_t a = 0; a < 32; ++a) {
      double sum = 0.0;
      for (std::size_t j = 0; j < 10; ++j)
        sum += error[r * 10 + j] * effective.w2[a * 10 + j];
      dh[r * 32 + a] = sum;
    }
  std::vector<double> dw1(64 * 32, 0.0);
  for (std::size_t r = 0; r < rows; ++r)
    for (std::size_t a = 0; a < 32; ++a) {
      const double h = forward.hidden[r * 32 + a];
      const double dz = dh[r * 32 + a] * (1.0 - h * h);
      for (std::size_t k = 0; k < 64; ++k)
        dw1[k * 32 + a] += features[r * 64 + k] * dz;
    }
  ClassificationGradient gradient;
  gradient.a1.assign(2 * 64, 0.0);
  gradient.b1.assign(32 * 2, 0.0);
  gradient.a2.assign(2 * 32, 0.0);
  gradient.b2.assign(10 * 2, 0.0);
  for (std::size_t j = 0; j < 32; ++j)
    for (std::size_t k = 0; k < 64; ++k) {
      const double ddelta = alphaOverRank * dw1[k * 32 + j];
      for (std::size_t r = 0; r < 2; ++r) {
        gradient.b1[j * 2 + r] += ddelta * a1[r * 64 + k];
        gradient.a1[r * 64 + k] += b1[j * 2 + r] * ddelta;
      }
    }
  for (std::size_t j = 0; j < 10; ++j)
    for (std::size_t a = 0; a < 32; ++a) {
      const double ddelta = alphaOverRank * dw2[a * 10 + j];
      for (std::size_t r = 0; r < 2; ++r) {
        gradient.b2[j * 2 + r] += ddelta * a2[r * 32 + a];
        gradient.a2[r * 32 + a] += b2[j * 2 + r] * ddelta;
      }
    }
  return gradient;
}

} // namespace ndnsf::di::training_fixture

#endif // NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_ORACLE_HPP
