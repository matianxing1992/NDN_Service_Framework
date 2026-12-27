#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_OPTIMIZER_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_OPTIMIZER_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace ndnsf::di {

enum class TrainingOptimizerKind
{
  Sgd,
  AdamW,
  /** Per-Provider FedAvg moments and bias step reset at the start of every round. */
  LocalAdamW,
};

struct AdamWState
{
  /** First and second moment vectors, same length as parameters. */
  std::vector<float> m;
  std::vector<float> v;
  /** Number of applied updates, starting from zero. */
  std::uint64_t step = 0;
};

/** Validate and apply one SGD update: theta' = theta - lr * gradient. */
std::vector<float> applyTrainingSgd(const std::vector<float>& parameters,
                                    const std::vector<float>& gradients,
                                    double learningRate);

/** Validate and apply one AdamW update using the supplied persistent moments. */
std::vector<float> applyTrainingAdamW(const std::vector<float>& parameters,
                                      const std::vector<float>& gradients,
                                      double learningRate, double beta1,
                                      double beta2, double epsilon,
                                      double weightDecay, AdamWState& state);

/** Reject mismatched sizes, non-finite values and invalid hyperparameters. */
void validateTrainingUpdateInputs(const std::vector<float>& parameters,
                                  const std::vector<float>& gradients,
                                  double learningRate, double beta1,
                                  double beta2, double epsilon,
                                  double weightDecay);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_OPTIMIZER_HPP
