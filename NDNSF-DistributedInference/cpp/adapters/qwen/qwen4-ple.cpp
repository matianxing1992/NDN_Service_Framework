#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-ple.hpp"
#include <cstring>
#include <cmath>

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

namespace ndnsf::di::qwen4 {
namespace {

constexpr std::uint64_t SPLITMIX_GAMMA = 0x9E3779B97F4A7C15ULL;
constexpr std::uint64_t SPLITMIX_M1 = 0xBF58476D1CE4E5B9ULL;
constexpr std::uint64_t SPLITMIX_M2 = 0x94D049BB133111EBULL;
constexpr std::uint64_t PRIME_1 = 10007;

std::uint64_t
splitmix64(std::uint64_t value)
{
  value += SPLITMIX_GAMMA;
  value = (value ^ (value >> 30)) * SPLITMIX_M1;
  value = (value ^ (value >> 27)) * SPLITMIX_M2;
  return value ^ (value >> 31);
}

bool
isPrime(std::int64_t value)
{
  if (value < 2) return false;
  if (value % 2 == 0) return value == 2;
  for (std::int64_t divisor = 3; divisor <= value / divisor; divisor += 2)
    if (value % divisor == 0) return false;
  return true;
}

std::int64_t
nthPrimeAfter(std::int64_t start, std::int64_t count)
{
  auto prime = start;
  for (std::int64_t found = 0; found < count; ++found) {
    prime += 1;
    while (!isPrime(prime)) prime += 1;
  }
  return prime;
}

std::array<std::int64_t, 3>
layerMultipliers(const PleConfig& config)
{
  const auto divisor = std::max<std::int64_t>(config.vocabSize, 1);
  const auto maximum = std::numeric_limits<std::int64_t>::max() / divisor;
  const auto halfBound = std::max<std::int64_t>(1, maximum / 2);
  const auto baseSeed = static_cast<std::uint64_t>(config.seed) +
                        PRIME_1 * static_cast<std::uint64_t>(config.pleLayerIndex);
  std::array<std::int64_t, 3> result{};
  for (std::int64_t index = 0; index < config.ngramSize; ++index) {
    const auto value = baseSeed + SPLITMIX_GAMMA * static_cast<std::uint64_t>(index + 1);
    const auto mixed = splitmix64(value) % static_cast<std::uint64_t>(halfBound);
    result[static_cast<std::size_t>(index)] = static_cast<std::int64_t>(2 * mixed + 1);
  }
  return result;
}

} // namespace

std::vector<std::int64_t>
qwen4PleNgramIds(const std::vector<std::int64_t>& inputIds, const PleConfig& config)
{
  if (config.ngramSize < 2 || config.ngramSize > 3 || config.headsPerNgram <= 0 ||
      config.ngramVocabSizeBase <= 0 || inputIds.empty())
    throw std::invalid_argument("QWEN4_PLE_CONFIG");
  const auto contextLength = config.ngramSize - 1;
  const auto heads = config.headsPerNgram;
  const auto widths = static_cast<std::size_t>(config.ngramSize - 1) *
                      static_cast<std::size_t>(heads);
  const auto multipliers = layerMultipliers(config);
  std::vector<std::int64_t> vocabSizes;
  std::vector<std::int64_t> offsets;
  vocabSizes.reserve(widths);
  offsets.reserve(widths);
  std::int64_t offset = 0;
  for (std::size_t head = 0; head < widths; ++head) {
    const auto size = nthPrimeAfter(config.ngramVocabSizeBase - 1,
                                    static_cast<std::int64_t>(head) + 1);
    vocabSizes.push_back(size);
    offsets.push_back(offset);
    offset += size;
  }

  std::vector<std::int64_t> history;
  history.assign(static_cast<std::size_t>(contextLength), config.eosTokenId);
  history.insert(history.end(), inputIds.begin(), inputIds.end());
  const auto outputSize = inputIds.size() * widths;
  std::vector<std::int64_t> output(outputSize);
  for (std::size_t token = 0; token < inputIds.size(); ++token) {
    const auto position = static_cast<std::int64_t>(token + contextLength);
    std::int64_t segmentStart = 0;
    // An EOS closes its own segment. Only the following token starts a new segment.
    for (auto index = position - 1; index >= 0; --index)
      if (history[static_cast<std::size_t>(index)] == config.eosTokenId) {
        segmentStart = index + 1;
        break;
      }
    std::array<std::int64_t, 3> shifted{};
    for (std::int64_t shift = 0; shift < config.ngramSize; ++shift) {
      const auto source = position - shift;
      if (source >= segmentStart && source >= 0)
        shifted[static_cast<std::size_t>(shift)] = history[static_cast<std::size_t>(source)];
      else
        shifted[static_cast<std::size_t>(shift)] = config.eosTokenId;
    }
    std::size_t out = token * widths;
    for (std::int64_t order = 2; order <= config.ngramSize; ++order) {
      auto mixed = static_cast<std::uint64_t>(shifted[0]) *
                   static_cast<std::uint64_t>(multipliers[0]);
      for (std::int64_t step = 1; step < order; ++step)
        mixed ^= static_cast<std::uint64_t>(shifted[static_cast<std::size_t>(step)]) *
                 static_cast<std::uint64_t>(multipliers[static_cast<std::size_t>(step)]);
      const auto firstHead = static_cast<std::size_t>((order - 2) * heads);
      for (std::size_t head = 0; head < static_cast<std::size_t>(heads); ++head) {
        const auto index = firstHead + head;
        std::int64_t signedMixed = 0;
        std::memcpy(&signedMixed, &mixed, sizeof(signedMixed));
        auto remainder = signedMixed % vocabSizes[index];
        if (remainder < 0) remainder += vocabSizes[index];
        output[out++] = remainder + offsets[index];
      }
    }
  }
  return output;
}

std::vector<std::uint16_t>
qwen4PleGatherBf16(const PleTable& table, const std::vector<std::int64_t>& ids)
{
  if (table.data == nullptr || table.rows <= 0 || table.columns <= 0 ||
      ids.empty() || table.rows > std::numeric_limits<std::size_t>::max() / table.columns ||
      ids.size() > std::numeric_limits<std::size_t>::max() / table.columns)
    throw std::invalid_argument("QWEN4_PLE_TABLE");
  std::vector<std::uint16_t> output(ids.size() * static_cast<std::size_t>(table.columns));
  for (std::size_t index = 0; index < ids.size(); ++index) {
    if (ids[index] < 0 || ids[index] >= table.rows)
      throw std::invalid_argument("QWEN4_PLE_ROW");
    const auto* source = table.data + static_cast<std::size_t>(ids[index]) * table.columns;
    std::copy_n(source, table.columns, output.data() + index * table.columns);
  }
  return output;
}

PleRowLocation
qwen4PleLocateRow(std::int64_t id, const PleShardLayout& layout)
{
  if (layout.rowsPerShard <= 0 || layout.shardCount <= 0 || layout.columns <= 0 || id < 0 ||
      layout.rowsPerShard > std::numeric_limits<std::int64_t>::max() / layout.shardCount)
    throw std::invalid_argument("QWEN4_PLE_SHARD_LAYOUT");
  const auto totalRows = layout.rowsPerShard * layout.shardCount;
  if (id >= totalRows) throw std::invalid_argument("QWEN4_PLE_SHARD_ROW");
  return {id / layout.rowsPerShard, id % layout.rowsPerShard};
}

PleShortConvResult
qwen4PleShortConv(const std::vector<float>& input, std::int64_t tokens,
                  std::int64_t channels, const std::vector<float>& weight,
                  const std::vector<float>& state)
{
  constexpr std::int64_t KERNEL = 4;
  constexpr std::int64_t DILATION = 3;
  constexpr std::int64_t STATE = 9;
  if (tokens <= 0 || channels <= 0 || input.size() != static_cast<std::size_t>(tokens * channels) ||
      weight.size() != static_cast<std::size_t>(channels * KERNEL) ||
      state.size() != static_cast<std::size_t>(channels * STATE))
    throw std::invalid_argument("QWEN4_PLE_CONV");
  PleShortConvResult result;
  result.output.resize(static_cast<std::size_t>(tokens * channels));
  for (std::int64_t channel = 0; channel < channels; ++channel) {
    for (std::int64_t token = 0; token < tokens; ++token) {
      float value = 0;
      for (std::int64_t tap = 0; tap < KERNEL; ++tap) {
        const auto position = token + DILATION * tap;
        const auto sample = position < STATE ?
          state[static_cast<std::size_t>(channel * STATE + position)] :
          input[static_cast<std::size_t>((position - STATE) * channels + channel)];
        value += sample * weight[static_cast<std::size_t>(channel * KERNEL + tap)];
      }
      const auto sigmoid = 1.0F / (1.0F + std::exp(-value));
      result.output[static_cast<std::size_t>(token * channels + channel)] = value * sigmoid;
    }
  }
  result.state.assign(static_cast<std::size_t>(channels * STATE), 0.0F);
  for (std::int64_t channel = 0; channel < channels; ++channel) {
    auto* target = result.state.data() + channel * STATE;
    const auto shift = std::max<std::int64_t>(0, STATE - tokens);
    std::copy_n(state.data() + channel * STATE + (STATE - shift), shift, target);
    if (tokens < STATE)
      std::copy_n(input.data() + channel, tokens, target + shift);
    else
      for (std::int64_t index = 0; index < STATE; ++index)
        target[index] = input[static_cast<std::size_t>((tokens - STATE + index) * channels + channel)];
    if (tokens < STATE)
      for (std::int64_t index = 0; index < tokens; ++index)
        target[shift + index] = input[static_cast<std::size_t>(index * channels + channel)];
  }
  return result;
}

std::vector<float>
qwen4PleLinear(const std::vector<float>& input, std::int64_t tokens,
               std::int64_t inputSize, std::int64_t outputSize,
               const std::vector<float>& weight)
{
  if (tokens <= 0 || inputSize <= 0 || outputSize <= 0 ||
      input.size() != static_cast<std::size_t>(tokens * inputSize) ||
      weight.size() != static_cast<std::size_t>(inputSize * outputSize))
    throw std::invalid_argument("QWEN4_PLE_LINEAR");
  std::vector<float> output(static_cast<std::size_t>(tokens * outputSize));
  for (std::int64_t token = 0; token < tokens; ++token)
    for (std::int64_t out = 0; out < outputSize; ++out) {
      double value = 0;
      for (std::int64_t in = 0; in < inputSize; ++in)
        value += static_cast<double>(input[static_cast<std::size_t>(token * inputSize + in)]) *
                 weight[static_cast<std::size_t>(out * inputSize + in)];
      output[static_cast<std::size_t>(token * outputSize + out)] = static_cast<float>(value);
    }
  return output;
}

std::vector<float>
qwen4PleLayer(const std::vector<float>& hidden, const std::vector<std::int64_t>& ngramIds,
              const PleTable& table, std::int64_t tokens, std::int64_t streams,
              std::int64_t hiddenSize, const PleLayerWeights& weights,
              float epsilon, const std::vector<float>& convState,
              const std::vector<float>& convWeight, std::vector<float>* nextConvState)
{
  constexpr std::int64_t HEADS = 16;
  const auto channels = streams * hiddenSize;
  const auto embed = HEADS * table.columns;
  if (tokens <= 0 || streams <= 0 || hiddenSize <= 0 || table.columns <= 0 ||
      ngramIds.size() != static_cast<std::size_t>(tokens * HEADS) ||
      hidden.size() != static_cast<std::size_t>(channels * tokens) ||
      weights.key.size() != static_cast<std::size_t>(embed * channels) ||
      weights.value.size() != static_cast<std::size_t>(embed * hiddenSize) ||
      weights.normKey.size() != static_cast<std::size_t>(channels) ||
      weights.normQuery.size() != static_cast<std::size_t>(channels) ||
      weights.normConv.size() != static_cast<std::size_t>(channels) ||
      convWeight.size() != static_cast<std::size_t>(channels * 4) ||
      convState.size() != static_cast<std::size_t>(channels * 9))
    throw std::invalid_argument("QWEN4_PLE_LAYER");
  const auto rows = qwen4PleGatherBf16(table, ngramIds);
  std::vector<float> embeddings(static_cast<std::size_t>(tokens * embed));
  for (std::size_t index = 0; index < embeddings.size(); ++index) {
    const auto bits = rows[index];
    const auto wide = static_cast<std::uint32_t>(bits) << 16;
    float value = 0;
    std::memcpy(&value, &wide, sizeof(value));
    embeddings[index] = value;
  }
  const auto key = qwen4PleLinear(embeddings, tokens, embed, channels, weights.key);
  const auto value = qwen4PleLinear(embeddings, tokens, embed, hiddenSize, weights.value);
  const auto keyNormed = qwen4PleRmsNorm(key, tokens, streams, hiddenSize, epsilon,
                                          weights.normKey);
  const auto queryNormed = qwen4PleRmsNorm(hidden, tokens, streams, hiddenSize, epsilon,
                                            weights.normQuery);
  const auto gated = qwen4PleGateValue(keyNormed, queryNormed, value, tokens, streams,
                                       hiddenSize);
  const auto convNormed = qwen4PleRmsNorm(gated, tokens, streams, hiddenSize, epsilon,
                                           weights.normConv);
  const auto conv = qwen4PleShortConv(convNormed, tokens, channels, convWeight, convState);
  std::vector<float> output(gated.size());
  for (std::size_t index = 0; index < output.size(); ++index)
    output[index] = gated[index] + conv.output[index];
  if (nextConvState != nullptr) *nextConvState = conv.state;
  return output;
}

std::vector<float>
qwen4PleRmsNorm(const std::vector<float>& input, std::int64_t tokens,
                std::int64_t groups, std::int64_t groupSize, float epsilon,
                const std::vector<float>& weight)
{
  if (tokens <= 0 || groups <= 0 || groupSize <= 0 || epsilon < 0 ||
      groups > std::numeric_limits<std::int64_t>::max() / groupSize ||
      input.size() != static_cast<std::size_t>(tokens * groups * groupSize) ||
      weight.size() != static_cast<std::size_t>(groups * groupSize))
    throw std::invalid_argument("QWEN4_PLE_RMS");
  std::vector<float> output(input.size());
  for (std::int64_t token = 0; token < tokens; ++token) {
    for (std::int64_t group = 0; group < groups; ++group) {
      const auto base = static_cast<std::size_t>((token * groups + group) * groupSize);
      double sum = 0;
      for (std::int64_t index = 0; index < groupSize; ++index)
        sum += static_cast<double>(input[base + index]) * input[base + index];
      const auto scale = static_cast<float>(1.0 / std::sqrt(sum / groupSize + epsilon));
      for (std::int64_t index = 0; index < groupSize; ++index)
        output[base + index] = input[base + index] * scale *
                               (1.0F + weight[static_cast<std::size_t>(group * groupSize + index)]);
    }
  }
  return output;
}

std::vector<float>
qwen4PleGateValue(const std::vector<float>& key, const std::vector<float>& query,
                  const std::vector<float>& value, std::int64_t tokens,
                  std::int64_t streams, std::int64_t hidden)
{
  if (tokens <= 0 || streams <= 0 || hidden <= 0 ||
      streams > std::numeric_limits<std::int64_t>::max() / hidden ||
      key.size() != static_cast<std::size_t>(tokens * streams * hidden) ||
      query.size() != key.size() ||
      value.size() != static_cast<std::size_t>(tokens * hidden))
    throw std::invalid_argument("QWEN4_PLE_GATE");
  std::vector<float> output(key.size());
  for (std::int64_t token = 0; token < tokens; ++token) {
    for (std::int64_t stream = 0; stream < streams; ++stream) {
      const auto base = static_cast<std::size_t>((token * streams + stream) * hidden);
      double dot = 0;
      for (std::int64_t index = 0; index < hidden; ++index)
        dot += static_cast<double>(key[base + index]) * query[base + index];
      const auto scaled = static_cast<float>(dot / std::sqrt(static_cast<double>(hidden)));
      const auto magnitude = std::sqrt(std::abs(scaled));
      const auto gate = std::copysign(magnitude, scaled);
      const auto sigmoid = 1.0F / (1.0F + std::exp(-gate));
      for (std::int64_t index = 0; index < hidden; ++index)
        output[base + index] =
          sigmoid * value[static_cast<std::size_t>(token * hidden + index)];
    }
  }
  return output;
}


std::vector<std::int64_t>
qwen4PleNgramIdsWithContext(const std::vector<std::int64_t>& inputIds,
                            const std::vector<std::int64_t>& context,
                            const PleConfig& config)
{
  if (context.size() != static_cast<std::size_t>(config.ngramSize - 1))
    throw std::invalid_argument("QWEN4_PLE_CONTEXT");
  auto extended = context;
  extended.insert(extended.end(), inputIds.begin(), inputIds.end());
  const auto all = qwen4PleNgramIds(extended, config);
  const auto widths = static_cast<std::size_t>(config.ngramSize - 1) *
                      static_cast<std::size_t>(config.headsPerNgram);
  const auto offset = context.size() * widths;
  return std::vector<std::int64_t>(all.begin() + offset, all.end());
}

} // namespace ndnsf::di::qwen4
