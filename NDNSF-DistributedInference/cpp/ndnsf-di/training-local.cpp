#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/training-float.hpp"

#include <algorithm>
#include <cfenv>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ndnsf::di {
namespace {

void
rejectLocalAdamW(TrainingOptimizerKind kind)
{
  if (kind == TrainingOptimizerKind::LocalAdamW)
    throw std::invalid_argument("local AdamW requires an explicit FedAvg range");
}

float
checkedFloat(double value, const char* label)
{
  if (!std::isfinite(value))
    throw std::runtime_error(std::string("training ") + label + " produced a non-finite value");
  return static_cast<float>(value);
}

std::vector<float>
flattenParameters(const std::vector<std::vector<float>>& values)
{
  std::vector<float> result;
  for (const auto& parameter : values)
    result.insert(result.end(), parameter.begin(), parameter.end());
  return result;
}

std::vector<std::vector<float>>
unflattenParameters(const TrainingLayout& layout, const std::vector<float>& flat)
{
  if (flat.size() != layout.parameterCount())
    throw std::invalid_argument("training parameter vector differs from the layout");
  std::vector<std::vector<float>> result;
  result.reserve(layout.parameters.size());
  std::size_t offset = 0;
  for (const auto& parameter : layout.parameters) {
    std::uint64_t count = 1;
    for (const auto dimension : parameter.shape)
      count *= static_cast<std::uint64_t>(dimension);
    result.emplace_back(flat.begin() + static_cast<std::ptrdiff_t>(offset),
                        flat.begin() + static_cast<std::ptrdiff_t>(offset + count));
    offset += static_cast<std::size_t>(count);
  }
  if (offset != flat.size())
    throw std::invalid_argument("training parameter offsets do not cover the parameter vector");
  return result;
}

TensorBundle
encodedInput(const TrainingInputPort& port, const std::vector<float>& values)
{
  std::uint64_t expected = 1;
  for (const auto dimension : port.shape)
    expected *= static_cast<std::uint64_t>(dimension);
  if (values.size() != expected)
    throw std::invalid_argument("training input value count differs from the declared shape: " +
                                port.name);
  // The encoder consumes the view synchronously and owns the resulting bytes.
  const auto* data = reinterpret_cast<const std::uint8_t*>(values.data());
  return makeEncodedTensorBundleViews(port.name, {
    {port.name, TensorElementType::Float32, port.shape, {data, values.size() * sizeof(float)}}});
}

const NamedTensor*
findOutput(const std::vector<NamedTensor>& outputs, const std::string& name)
{
  const auto found = std::find_if(outputs.begin(), outputs.end(),
    [&name] (const auto& tensor) { return tensor.name == name; });
  return found == outputs.end() ? nullptr : &*found;
}

std::vector<float>
tensorFloats(const NamedTensor& tensor)
{
  if (tensor.elementType != TensorElementType::Float32 ||
      tensor.payload.size() % sizeof(float) != 0)
    throw std::runtime_error("training output is not dense float32: " + tensor.name);
  std::vector<float> result(tensor.payload.size() / sizeof(float));
  if (!result.empty())
    std::memcpy(result.data(), tensor.payload.data(), tensor.payload.size());
  return result;
}

std::vector<float>
expectedShapeFloats(const NamedTensor& tensor, const std::vector<std::int64_t>& shape,
                    const std::string& label)
{
  if (tensor.shape != shape)
    throw std::runtime_error("training " + label + " shape differs from the layout");
  return tensorFloats(tensor);
}

} // namespace

void
TrainingOptimizerConfig::validate() const
{
  if (kind != TrainingOptimizerKind::Sgd && kind != TrainingOptimizerKind::AdamW &&
      kind != TrainingOptimizerKind::LocalAdamW)
    throw std::invalid_argument("training optimizer kind is unsupported");
  if (kind == TrainingOptimizerKind::LocalAdamW && weightDecay != 0.0)
    throw std::invalid_argument("local AdamW requires zero weight decay");
  if (kind == TrainingOptimizerKind::Sgd)
    validateTrainingUpdateInputs({1.0f}, {1.0f}, learningRate, 0.0, 0.0, 1.0, weightDecay);
  else
    validateTrainingUpdateInputs({1.0f}, {1.0f}, learningRate, beta1, beta2, epsilon, weightDecay);
}

void
TrainingLocalState::validate(std::size_t expectedSize) const
{
  if (parameters.size() != expectedSize)
    throw std::invalid_argument("training state parameter count differs from the layout");
  for (const auto value : parameters)
    if (!std::isfinite(value))
      throw std::invalid_argument("training state contains a non-finite parameter");
  if (!adam.m.empty() || !adam.v.empty()) {
    if (adam.m.size() != expectedSize || adam.v.size() != expectedSize)
      throw std::invalid_argument("training AdamW moments differ from the parameter count");
    for (const auto value : adam.m)
      if (!std::isfinite(value))
        throw std::invalid_argument("training AdamW first moment is non-finite");
    for (const auto value : adam.v)
      if (!std::isfinite(value))
        throw std::invalid_argument("training AdamW second moment is non-finite");
  }
  if ((!adam.m.empty() || !adam.v.empty() || adam.step != 0) && adam.step != updates)
    throw std::invalid_argument("training AdamW step counter differs from completed updates");
}

TrainingLocalExecutor::TrainingLocalExecutor(
  TrainingProgram program, std::shared_ptr<NativeModelRunner> trainingRunner,
  TrainingOptimizerConfig optimizer, std::shared_ptr<NativeModelRunner> predictionRunner,
  std::shared_ptr<NativeWorkStatistics> statistics)
  : m_program(std::move(program))
  , m_trainingRunner(std::move(trainingRunner))
  , m_predictionRunner(std::move(predictionRunner))
  , m_optimizer(std::move(optimizer))
  , m_statistics(std::move(statistics))
{
  m_program.layout().validate();
  m_optimizer.validate();
  if (!m_trainingRunner)
    throw std::invalid_argument("training local executor requires a training runner");
  if (m_program.initialValues().size() != m_program.layout().parameters.size())
    throw std::invalid_argument("training program initial values differ from its parameters");
  // Only reuse the program identity when changing workers cannot change its
  // decimal encoding. Updates change the local state, never the program.
  if (std::fegetround() != FE_TONEAREST)
    return;
  for (const auto& parameter : m_program.layout().parameters) {
    if (detail::isTrainingSubnormal(parameter.loraAlpha))
      return;
  }
  for (const auto& row : m_program.initialValues()) {
    if (std::any_of(row.begin(), row.end(), detail::isTrainingSubnormal<float>))
      return;
  }
  m_sessionSuffix = m_program.digest().substr(7, 16);
}

std::string
TrainingLocalExecutor::sessionSuffix() const
{
  if (!m_sessionSuffix.empty() && std::fegetround() == FE_TONEAREST)
    return m_sessionSuffix;
  return m_program.digest().substr(7, 16);
}

TrainingLocalState
TrainingLocalExecutor::initialState() const
{
  TrainingLocalState state;
  state.parameters = flattenParameters(m_program.initialValues());
  if (m_optimizer.kind == TrainingOptimizerKind::AdamW) {
    state.adam.m.assign(state.parameters.size(), 0.0f);
    state.adam.v.assign(state.parameters.size(), 0.0f);
  }
  return state;
}

std::map<std::string, TensorBundle>
TrainingLocalExecutor::encodeBatchInputs(const TrainingLocalState& state,
                                         const TrainingBatch& batch) const
{
  const auto& layout = m_program.layout();
  if (batch.validSamples == 0 || batch.validSamples > batch.rows)
    throw std::invalid_argument("training batch has no valid samples");
  if (batch.rows != layout.sampleCapacity)
    throw std::invalid_argument("training batch row count differs from the fixed graph capacity");
  std::map<std::string, TensorBundle> inputs;
  const auto matchesRows = [&batch] (const TrainingInputPort& port, std::size_t width,
                                     bool allowScalar) {
    if (port.shape.empty()) return false;
    if (port.shape[0] != static_cast<std::int64_t>(batch.rows)) return false;
    if (port.shape.size() == 1) return allowScalar && width == 1;
    if (port.shape.size() == 2) return port.shape[1] == static_cast<std::int64_t>(width);
    return false;
  };
  for (const auto& port : layout.inputs) {
    if (port.name == TRAINING_FEATURES_INPUT) {
      if (!matchesRows(port, batch.featureWidth, true))
        throw std::invalid_argument("training feature input shape differs from the batch");
      inputs.emplace(port.name, encodedInput(port, batch.features));
    }
    else if (port.name == TRAINING_LABELS_INPUT) {
      if (!matchesRows(port, batch.labelWidth, true))
        throw std::invalid_argument("training label input shape differs from the batch");
      inputs.emplace(port.name, encodedInput(port, batch.labels));
    }
    else if (port.name == TRAINING_MASK_INPUT) {
      if (!matchesRows(port, 1, true))
        throw std::invalid_argument("training mask input shape differs from the batch");
      inputs.emplace(port.name, encodedInput(port, batch.mask));
    }
    else {
      throw std::invalid_argument("training layout has an unsupported input: " + port.name);
    }
  }
  const auto parameters = unflattenParameters(layout, state.parameters);
  for (std::size_t index = 0; index < layout.parameters.size(); ++index) {
    const auto& parameter = layout.parameters[index];
    inputs.emplace(parameter.name,
      encodedInput(TrainingInputPort{parameter.name, parameter.dtype, parameter.shape},
                   parameters[index]));
  }
  return inputs;
}

TrainingStepStats
TrainingLocalExecutor::computeBatch(const TrainingLocalState& state,
                                    const TrainingBatch& batch) const
{
  NativeWorkScope work(m_statistics, "training-compute", NativeWorkKind::BACKEND);
  const auto& layout = m_program.layout();
  state.validate(layout.parameterCount());
  RoleExecutionContext context;
  context.inputsByScope = encodeBatchInputs(state, batch);
  context.sessionId = "training-local-" + sessionSuffix();
  context.role = "training/full";
  context.requestId = "training-local";
  context.providerBootId = "training-local-boot";
  context.attemptEpoch = 1;
  context.inferenceEpoch = state.updates;
  const auto outputs = m_trainingRunner->run(context);
  if (outputs.empty())
    throw std::runtime_error("training runner returned no outputs");
  // The runner returns either a named bundle scope or one encoded bundle.  A
  // single bundle scope is decoded into its named tensors; per-name scopes are
  // used as-is.
  std::vector<NamedTensor> tensors;
  if (outputs.size() == 1 && isEncodedTensorBundle(outputs.begin()->second.payload)) {
    tensors = decodeTensorBundle(outputs.begin()->second.payload);
  }
  else {
    for (const auto& [name, bundle] : outputs) {
      if (isEncodedTensorBundle(bundle.payload)) {
        for (auto& tensor : decodeTensorBundle(bundle.payload))
          tensors.push_back(std::move(tensor));
      }
      else {
        NamedTensor tensor;
        tensor.name = name;
        tensor.elementType = TensorElementType::Float32;
        tensor.shape = {static_cast<std::int64_t>(bundle.payload.size() / sizeof(float))};
        tensor.payload = bundle.payload;
        tensors.push_back(std::move(tensor));
      }
    }
  }
  const auto* loss = findOutput(tensors, layout.lossOutput);
  if (loss == nullptr)
    throw std::runtime_error("training graph is missing loss output: " + layout.lossOutput);
  const auto lossValues = expectedShapeFloats(*loss, {1}, "loss output");
  if (lossValues.size() != 1 || !std::isfinite(lossValues.front()))
    throw std::runtime_error("training loss output is not a finite scalar");
  TrainingStepStats stats;
  stats.lossSum = static_cast<double>(lossValues.front());
  stats.validSamples = batch.validSamples;
  stats.batches = 1;
  stats.gradients.assign(static_cast<std::size_t>(layout.parameterCount()), 0.0f);
  for (const auto& parameter : layout.parameters) {
    const auto* gradient = findOutput(tensors, parameter.gradientOutput);
    if (gradient == nullptr)
      throw std::runtime_error("training graph is missing gradient output: " +
                               parameter.gradientOutput);
    if (gradient->shape != parameter.shape)
      throw std::runtime_error("training gradient shape differs from parameter: " +
                               parameter.gradientOutput);
    const auto values = tensorFloats(*gradient);
    for (std::size_t index = 0; index < values.size(); ++index) {
      if (!std::isfinite(values[index]))
        throw std::runtime_error("training gradient contains a non-finite value: " +
                                 parameter.gradientOutput);
      stats.gradients[static_cast<std::size_t>(parameter.offset) + index] = values[index];
    }
  }
  return stats;
}

TrainingLocalState
TrainingLocalExecutor::applyUpdate(const TrainingLocalState& state,
                                   const std::vector<float>& gradient,
                                   TrainingStepStats* stats) const
{
  rejectLocalAdamW(m_optimizer.kind);
  NativeWorkScope work(m_statistics, "training-update", NativeWorkKind::LOCAL);
  const auto& layout = m_program.layout();
  state.validate(layout.parameterCount());
  TrainingLocalState next = state;
  if (m_optimizer.kind == TrainingOptimizerKind::Sgd) {
    next.parameters = applyTrainingSgd(state.parameters, gradient, m_optimizer.learningRate);
  }
  else {
    AdamWState adam = state.adam;
    next.parameters = applyTrainingAdamW(state.parameters, gradient,
                                         m_optimizer.learningRate, m_optimizer.beta1,
                                         m_optimizer.beta2, m_optimizer.epsilon,
                                         m_optimizer.weightDecay, adam);
    next.adam = std::move(adam);
  }
  next.updates = state.updates + 1;
  if (m_optimizer.kind == TrainingOptimizerKind::Sgd)
    next.adam = {};
  if (stats) {
    stats->candidate = next.parameters;
    stats->gradients = gradient;
  }
  return next;
}

TrainingStepStats
TrainingLocalExecutor::computeDpRange(const TrainingLocalState& state,
                                      const TrainingShardReader& shard,
                                      std::size_t begin, std::size_t count,
                                      std::size_t batchRows) const
{
  rejectLocalAdamW(m_optimizer.kind);
  const auto& layout = m_program.layout();
  if (batchRows == 0 || batchRows > layout.sampleCapacity)
    throw std::invalid_argument("training microbatch rows exceed the fixed graph capacity");
  if (count == 0)
    throw std::invalid_argument("training DP range requires at least one sample");
  if (begin >= shard.sampleCount() || count > shard.sampleCount() - begin)
    throw std::out_of_range("training DP range exceeds the shard");
  const auto featureWidth = layout.input(TRAINING_FEATURES_INPUT).shape.size() == 2
    ? static_cast<std::size_t>(layout.input(TRAINING_FEATURES_INPUT).shape[1])
    : std::size_t{1};
  const auto labelWidth = layout.input(TRAINING_LABELS_INPUT).shape.size() == 2
    ? static_cast<std::size_t>(layout.input(TRAINING_LABELS_INPUT).shape[1])
    : std::size_t{1};
  if (shard.featureWidth() != featureWidth || shard.labelWidth() != labelWidth)
    throw std::invalid_argument("training shard dimensions differ from the graph layout");
  TrainingStepStats total;
  total.gradients.assign(static_cast<std::size_t>(layout.parameterCount()), 0.0f);
  std::size_t offset = begin;
  const auto end = begin + count;
  while (offset < end) {
    const auto rows = std::min(batchRows, end - offset);
    const auto batch = shard.read(offset, rows, shard.version(), shard.digest());
    const auto part = computeBatch(state, batch);
    for (std::size_t index = 0; index < total.gradients.size(); ++index)
      total.gradients[index] += part.gradients[index];
    total.lossSum += part.lossSum;
    total.validSamples += part.validSamples;
    ++total.batches;
    offset += rows;
  }
  if (total.validSamples != count)
    throw std::runtime_error("training DP range valid sample count differs from the range");
  for (const auto value : total.gradients)
    if (!std::isfinite(value))
      throw std::runtime_error("training accumulated gradient is non-finite");
  return total;
}

TrainingLocalState
TrainingLocalExecutor::runDpStep(const TrainingLocalState& state,
                                 const TrainingShardReader& shard,
                                 std::size_t begin, std::size_t count,
                                 std::size_t batchRows, TrainingStepStats* stats) const
{
  const auto total = computeDpRange(state, shard, begin, count, batchRows);
  std::vector<float> gradient = total.gradients;
  for (auto& value : gradient)
    value = checkedFloat(static_cast<double>(value) /
                         static_cast<double>(total.validSamples), "normalized gradient");
  TrainingStepStats updateStats;
  auto next = applyUpdate(state, gradient, &updateStats);
  if (stats) {
    *stats = total;
    stats->gradients = gradient;
    stats->candidate = updateStats.candidate;
  }
  return next;
}

TrainingLocalState
TrainingLocalExecutor::runFedAvgEpoch(const TrainingLocalState& state,
                                      const TrainingShardReader& shard,
                                      std::size_t batchRows,
                                      TrainingStepStats* stats) const
{
  rejectLocalAdamW(m_optimizer.kind);
  if (m_optimizer.kind == TrainingOptimizerKind::Sgd && m_optimizer.weightDecay == 0.0)
    return runFedAvgRange(state, shard, 0, shard.sampleCount(), batchRows, stats);
  // The full-epoch API also accepts executors configured for another optimizer.
  TrainingOptimizerConfig optimizer;
  optimizer.learningRate = m_optimizer.learningRate;
  TrainingLocalExecutor sgd(m_program, m_trainingRunner, optimizer, m_predictionRunner,
                            m_statistics);
  return sgd.runFedAvgRange(state, shard, 0, shard.sampleCount(), batchRows, stats);
}

TrainingLocalState
TrainingLocalExecutor::runFedAvgRange(const TrainingLocalState& state,
                                      const TrainingShardReader& shard,
                                      std::size_t begin, std::size_t count,
                                      std::size_t batchRows, TrainingStepStats* stats,
                                      const std::function<void()>& guard) const
{
  const bool localAdam = m_optimizer.kind == TrainingOptimizerKind::LocalAdamW;
  if ((!localAdam && m_optimizer.kind != TrainingOptimizerKind::Sgd) ||
      m_optimizer.weightDecay != 0.0)
    throw std::invalid_argument("federated training requires SGD or local AdamW without decay");
  const auto& layout = m_program.layout();
  if (batchRows == 0 || batchRows > layout.sampleCapacity)
    throw std::invalid_argument("training microbatch rows exceed the fixed graph capacity");
  if (count == 0)
    throw std::invalid_argument("training FedAvg range requires at least one sample");
  if (begin >= shard.sampleCount() || count > shard.sampleCount() - begin)
    throw std::out_of_range("training FedAvg range exceeds the shard");
  const auto featureWidth = layout.input(TRAINING_FEATURES_INPUT).shape.size() == 2
    ? static_cast<std::size_t>(layout.input(TRAINING_FEATURES_INPUT).shape[1])
    : std::size_t{1};
  const auto labelWidth = layout.input(TRAINING_LABELS_INPUT).shape.size() == 2
    ? static_cast<std::size_t>(layout.input(TRAINING_LABELS_INPUT).shape[1])
    : std::size_t{1};
  if (shard.featureWidth() != featureWidth || shard.labelWidth() != labelWidth)
    throw std::invalid_argument("training shard dimensions differ from the graph layout");
  TrainingLocalState current{state.parameters, {}, state.updates};
  if (localAdam) {
    // The bias correction step counts only batches in this sealed range.
    current.updates = 0;
    current.adam.m.assign(current.parameters.size(), 0.0f);
    current.adam.v.assign(current.parameters.size(), 0.0f);
  }
  TrainingStepStats total;
  total.gradients.assign(static_cast<std::size_t>(layout.parameterCount()), 0.0f);
  std::size_t offset = begin;
  const auto end = begin + count;
  while (offset < end) {
    const auto rows = std::min(batchRows, end - offset);
    const auto batch = shard.read(offset, rows, shard.version(), shard.digest());
    auto part = computeBatch(current, batch);
    for (auto& value : part.gradients)
      value = checkedFloat(static_cast<double>(value) /
                           static_cast<double>(part.validSamples), "batch mean gradient");
    if (localAdam) {
      NativeWorkScope work(m_statistics, "training-update", NativeWorkKind::LOCAL);
      current.parameters = applyTrainingAdamW(current.parameters, part.gradients,
        m_optimizer.learningRate, m_optimizer.beta1, m_optimizer.beta2, m_optimizer.epsilon,
        m_optimizer.weightDecay, current.adam);
      current.updates = current.adam.step;
    }
    else {
      current = applyUpdate(current, part.gradients);
    }
    if (guard) guard();
    total.lossSum += part.lossSum;
    total.validSamples += part.validSamples;
    ++total.batches;
    offset += rows;
  }
  if (total.validSamples != count)
    throw std::runtime_error("training FedAvg valid sample count differs from the range");
  if (localAdam) {
    current.adam = {};
    if (current.updates > std::numeric_limits<std::uint64_t>::max() - state.updates)
      throw std::overflow_error("training local update counter overflow");
    current.updates += state.updates;
  }
  if (stats) {
    *stats = std::move(total);
    stats->candidate = current.parameters;
  }
  return current;
}

std::vector<float>
TrainingLocalExecutor::predict(const TrainingLocalState& state,
                               const std::vector<float>& features,
                               std::size_t rows) const
{
  if (!m_predictionRunner)
    throw std::invalid_argument("training local executor has no prediction runner");
  const auto& layout = m_program.layout();
  state.validate(layout.parameterCount());
  std::vector<TrainingInputPort> predictionInputs = layout.predictionInputs;
  const auto featuresPort = [&] () -> const TrainingInputPort& {
    for (const auto& input : predictionInputs)
      if (input.name == TRAINING_FEATURES_INPUT) return input;
    throw std::invalid_argument("prediction layout requires the feature input X");
  }();
  if (featuresPort.shape.empty() || rows == 0 ||
      rows != static_cast<std::size_t>(featuresPort.shape[0]))
    throw std::invalid_argument("prediction features differ from the fixed graph shape");
  const auto width = featuresPort.shape.size() == 1 ? std::size_t{1}
    : static_cast<std::size_t>(featuresPort.shape[1]);
  if (features.size() != rows * width)
    throw std::invalid_argument("prediction features differ from the fixed graph shape");
  std::map<std::string, TensorBundle> inputs;
  for (const auto& input : predictionInputs) {
    if (input.name == TRAINING_FEATURES_INPUT)
      inputs.emplace(input.name, encodedInput(input, features));
    else if (input.name == TRAINING_LABELS_INPUT || input.name == TRAINING_MASK_INPUT) {
      std::uint64_t expected = 1;
      for (const auto dimension : input.shape)
        expected *= static_cast<std::uint64_t>(dimension);
      inputs.emplace(input.name, encodedInput(input, std::vector<float>(expected, 0.0f)));
    }
    else {
      throw std::invalid_argument("prediction layout has an unsupported input: " + input.name);
    }
  }
  const auto parameters = unflattenParameters(layout, state.parameters);
  for (std::size_t index = 0; index < layout.parameters.size(); ++index) {
    const auto& parameter = layout.parameters[index];
    inputs.emplace(parameter.name,
      encodedInput(TrainingInputPort{parameter.name, parameter.dtype, parameter.shape},
                   parameters[index]));
  }
  RoleExecutionContext context;
  context.sessionId = "training-predict-" + sessionSuffix();
  context.role = "training/predict";
  context.requestId = "training-local-predict";
  context.providerBootId = "training-local-boot";
  context.attemptEpoch = 1;
  context.inferenceEpoch = state.updates;
  context.inputsByScope = std::move(inputs);
  const auto outputs = m_predictionRunner->run(context);
  std::vector<NamedTensor> tensors;
  if (outputs.size() == 1 && isEncodedTensorBundle(outputs.begin()->second.payload)) {
    tensors = decodeTensorBundle(outputs.begin()->second.payload);
  }
  else {
    for (const auto& [name, bundle] : outputs) {
      if (isEncodedTensorBundle(bundle.payload)) {
        for (auto& tensor : decodeTensorBundle(bundle.payload))
          tensors.push_back(std::move(tensor));
      }
      else {
        NamedTensor tensor;
        tensor.name = name;
        tensor.elementType = TensorElementType::Float32;
        tensor.shape = {static_cast<std::int64_t>(bundle.payload.size() / sizeof(float))};
        tensor.payload = bundle.payload;
        tensors.push_back(std::move(tensor));
      }
    }
  }
  for (const auto& outputName : layout.predictionOutputNames) {
    const auto* tensor = findOutput(tensors, outputName);
    if (tensor == nullptr)
      throw std::runtime_error("prediction graph is missing output: " + outputName);
    const auto values = tensorFloats(*tensor);
    for (const auto value : values)
      if (!std::isfinite(value))
        throw std::runtime_error("prediction output contains a non-finite value: " + outputName);
    if (outputName == layout.predictionOutputNames.front())
      return values;
  }
  throw std::runtime_error("prediction graph has no requested output");
}

} // namespace ndnsf::di
