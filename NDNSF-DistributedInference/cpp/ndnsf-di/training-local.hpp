#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_LOCAL_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_LOCAL_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-optimizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ndnsf::di {


class NativeModelRunner;
class NativeWorkStatistics;

/** Optimizer hyperparameters bound to one local training executor. */
struct TrainingOptimizerConfig
{
  TrainingOptimizerKind kind = TrainingOptimizerKind::Sgd;
  double learningRate = 0.05;
  double beta1 = 0.9;
  double beta2 = 0.999;
  double epsilon = 1e-8;
  double weightDecay = 0.0;

  void validate() const;
};

/** Mutable local training state: flat parameters, moments and update count. */
struct TrainingLocalState
{
  /** Parameter values in TrainingLayout parameter order. */
  std::vector<float> parameters;
  AdamWState adam;
  /** Completed optimizer updates. */
  std::uint64_t updates = 0;

  void validate(std::size_t expectedSize) const;
};

/** Statistics of one local batch or step. */
struct TrainingStepStats
{
  double lossSum = 0.0;
  std::size_t validSamples = 0;
  std::size_t batches = 0;
  /** Sum or mean of gradients applied, in parameter order. */
  std::vector<float> gradients;
  /** Parameters after the update; empty when the call only computed gradients. */
  std::vector<float> candidate;
};

/**
 * Local C++ training chain: reads masked fixed-shape batches from a shard,
 * drives the real ONNX training graph through the registered runner, validates
 * the scalar loss and every gradient output, and applies SGD or AdamW.
 * It owns no network, persistence or version commitment.
 */
class TrainingLocalExecutor
{
public:
  TrainingLocalExecutor(TrainingProgram program, std::shared_ptr<NativeModelRunner> trainingRunner,
                        TrainingOptimizerConfig optimizer = {},
                        std::shared_ptr<NativeModelRunner> predictionRunner = {},
                        std::shared_ptr<NativeWorkStatistics> statistics = {});

  const TrainingProgram& program() const noexcept { return m_program; }
  const TrainingOptimizerConfig& optimizer() const noexcept { return m_optimizer; }

  /** Initial state built from the program's immutable initial values. */
  TrainingLocalState initialState() const;

  /** Run one fixed-shape batch through the training graph and return the
   * masked loss sum and summed gradients without updating parameters. */
  TrainingStepStats computeBatch(const TrainingLocalState& state,
                                 const TrainingBatch& batch) const;

  /** Apply one normalized-gradient update and return the next state. */
  TrainingLocalState applyUpdate(const TrainingLocalState& state,
                                 const std::vector<float>& gradient,
                                 TrainingStepStats* stats = nullptr) const;

  /** Accumulate one role's raw loss sum, gradient sum and valid count over
   * `[begin, begin + count)` in microbatches of at most `batchRows`.  No
   * division and no update happen here: DP aggregates roles first and divides
   * exactly once by the total valid sample count. */
  TrainingStepStats computeDpRange(const TrainingLocalState& state,
                                   const TrainingShardReader& shard,
                                   std::size_t begin, std::size_t count,
                                   std::size_t batchRows) const;

  /** Run a synchronous-DP local step over `[begin, begin + count)` split into
   * batches of at most `batchRows` rows, then apply one update.  This is the
   * DP-1 local path; multi-role DP calls computeDpRange per role and applies
   * the single normalized global gradient through applyUpdate. */
  TrainingLocalState runDpStep(const TrainingLocalState& state,
                               const TrainingShardReader& shard,
                               std::size_t begin, std::size_t count,
                               std::size_t batchRows, TrainingStepStats* stats = nullptr) const;

  /** Run one full FedAvg local epoch with per-batch mean SGD, including for
   *  executors configured for DP AdamW. LocalAdamW requires an explicit range. */
  TrainingLocalState runFedAvgEpoch(const TrainingLocalState& state,
                                    const TrainingShardReader& shard,
                                    std::size_t batchRows,
                                    TrainingStepStats* stats = nullptr) const;

  /** Apply per-batch mean SGD or LocalAdamW on the sealed rows of one round.
   *  LocalAdamW starts with zero moments and step, discards them on return and
   *  adds the completed batch count to the caller's update count. Check the
   *  session guard after every batch before returning or computing another. */
  TrainingLocalState runFedAvgRange(const TrainingLocalState& state,
                                    const TrainingShardReader& shard,
                                    std::size_t begin, std::size_t count,
                                    std::size_t batchRows, TrainingStepStats* stats = nullptr,
                                    const std::function<void()>& guard = {}) const;

  /** Run the paired prediction graph over the fixed-shape feature input and
   * return the first prediction output in row-major order.  `features` must
   * carry exactly `rows * featureWidth` values, where `rows` is the declared
   * prediction feature shape; callers pad a short tail themselves. */
  std::vector<float> predict(const TrainingLocalState& state,
                             const std::vector<float>& features,
                             std::size_t rows) const;

  /** Build one batch as an encoded tensor bundle for each graph input. */
  std::map<std::string, TensorBundle> encodeBatchInputs(const TrainingLocalState& state,
                                                        const TrainingBatch& batch) const;

private:
  std::string
  sessionSuffix() const;

  TrainingProgram m_program;
  std::string m_sessionSuffix;
  std::shared_ptr<NativeModelRunner> m_trainingRunner;
  std::shared_ptr<NativeModelRunner> m_predictionRunner;
  TrainingOptimizerConfig m_optimizer;
  std::shared_ptr<NativeWorkStatistics> m_statistics;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_LOCAL_HPP
