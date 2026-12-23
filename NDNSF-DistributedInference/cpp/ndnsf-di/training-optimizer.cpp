#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-optimizer.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>

namespace ndnsf::di {
namespace {

void
requireFinite(const std::vector<float>& values, const char* label)
{
  for (const auto value : values) {
    if (!std::isfinite(value))
      throw std::invalid_argument(std::string("training ") + label + " contains a non-finite value");
  }
}

std::vector<float>
checkedResult(std::vector<float> result)
{
  requireFinite(result, "candidate");
  return result;
}

} // namespace

void
validateTrainingUpdateInputs(const std::vector<float>& parameters,
                             const std::vector<float>& gradients,
                             double learningRate, double beta1,
                             double beta2, double epsilon,
                             double weightDecay)
{
  if (parameters.empty() || parameters.size() != gradients.size())
    throw std::invalid_argument("training parameters and gradients must be non-empty and equal length");
  requireFinite(parameters, "parameters");
  requireFinite(gradients, "gradients");
  if (!std::isfinite(learningRate) || learningRate <= 0.0)
    throw std::invalid_argument("training learning rate must be positive and finite");
  if (!std::isfinite(beta1) || beta1 < 0.0 || beta1 >= 1.0 ||
      !std::isfinite(beta2) || beta2 < 0.0 || beta2 >= 1.0)
    throw std::invalid_argument("training AdamW beta values must lie in [0, 1)");
  if (!std::isfinite(epsilon) || epsilon <= 0.0)
    throw std::invalid_argument("training AdamW epsilon must be positive and finite");
  if (!std::isfinite(weightDecay) || weightDecay < 0.0)
    throw std::invalid_argument("training weight decay must be non-negative and finite");
}

std::vector<float>
applyTrainingSgd(const std::vector<float>& parameters,
                 const std::vector<float>& gradients,
                 double learningRate)
{
  validateTrainingUpdateInputs(parameters, gradients, learningRate,
                               0.0, 0.0, 1.0, 0.0);
  std::vector<float> result(parameters.size());
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    result[index] = static_cast<float>(
      static_cast<double>(parameters[index]) -
      learningRate * static_cast<double>(gradients[index]));
  }
  return checkedResult(std::move(result));
}

std::vector<float>
applyTrainingAdamW(const std::vector<float>& parameters,
                   const std::vector<float>& gradients,
                   double learningRate, double beta1,
                   double beta2, double epsilon,
                   double weightDecay, AdamWState& state)
{
  validateTrainingUpdateInputs(parameters, gradients, learningRate,
                               beta1, beta2, epsilon, weightDecay);
  if (state.m.size() != parameters.size() || state.v.size() != parameters.size())
    throw std::invalid_argument("training AdamW moments must match parameters");
  requireFinite(state.m, "first moment");
  requireFinite(state.v, "second moment");
  if (state.step == std::numeric_limits<std::uint64_t>::max())
    throw std::overflow_error("training AdamW step counter overflow");
  const double bias1 = 1.0 - std::pow(beta1, static_cast<double>(state.step + 1));
  const double bias2 = 1.0 - std::pow(beta2, static_cast<double>(state.step + 1));
  if (bias1 <= 0.0 || bias2 <= 0.0)
    throw std::invalid_argument("training AdamW bias correction is not positive");

  std::vector<float> nextM(state.m.size());
  std::vector<float> nextV(state.v.size());
  std::vector<float> result(parameters.size());
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    const double gradient = static_cast<double>(gradients[index]);
    const double m = beta1 * static_cast<double>(state.m[index]) +
                     (1.0 - beta1) * gradient;
    const double v = beta2 * static_cast<double>(state.v[index]) +
                     (1.0 - beta2) * gradient * gradient;
    const double correctionM = m / bias1;
    const double correctionV = v / bias2;
    const double update = correctionM / (std::sqrt(correctionV) + epsilon);
    const double theta = static_cast<double>(parameters[index]);
    result[index] = static_cast<float>((1.0 - learningRate * weightDecay) * theta -
                                       learningRate * update);
    nextM[index] = static_cast<float>(m);
    nextV[index] = static_cast<float>(v);
  }
  requireFinite(nextM, "first moment");
  requireFinite(nextV, "second moment");
  checkedResult(result);
  state.m = std::move(nextM);
  state.v = std::move(nextV);
  ++state.step;
  return result;
}

} // namespace ndnsf::di
