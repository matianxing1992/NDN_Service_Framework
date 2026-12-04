#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-delta-conv.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>

namespace ndnsf::di::qwen4 {

GatedDeltaConvResult
qwen4GatedDeltaConv(const std::vector<float>& input, std::int64_t tokens,
                    std::int64_t channels, const std::vector<float>& weight,
                    const std::vector<float>& state)
{
  constexpr std::int64_t KERNEL = 4;
  constexpr std::int64_t STATE = 3;
  if (tokens <= 0 || channels <= 0 || input.size() != static_cast<std::size_t>(tokens * channels) ||
      weight.size() != static_cast<std::size_t>(channels * KERNEL) ||
      state.size() != static_cast<std::size_t>(channels * STATE))
    throw std::invalid_argument("QWEN4_DELTA_CONV");
  GatedDeltaConvResult result;
  result.output.resize(input.size());
  for (std::int64_t channel = 0; channel < channels; ++channel)
    for (std::int64_t token = 0; token < tokens; ++token) {
      float value = 0;
      for (std::int64_t tap = 0; tap < KERNEL; ++tap) {
        const auto position = token + tap;
        const auto sample = position < STATE ?
          state[static_cast<std::size_t>(channel * STATE + position)] :
          input[static_cast<std::size_t>((position - STATE) * channels + channel)];
        value += sample * weight[static_cast<std::size_t>(channel * KERNEL + tap)];
      }
      result.output[static_cast<std::size_t>(token * channels + channel)] =
        value / (1.0F + std::exp(-value));
    }
  result.state.assign(static_cast<std::size_t>(channels * STATE), 0.0F);
  for (std::int64_t channel = 0; channel < channels; ++channel) {
    const auto* source = input.data() + channel;
    auto* target = result.state.data() + channel * STATE;
    for (std::int64_t index = 0; index < STATE; ++index) {
      const auto token = tokens - STATE + index;
      target[index] = token >= 0 ? input[static_cast<std::size_t>(token * channels + channel)] :
        state[static_cast<std::size_t>(channel * STATE + tokens + index)];
    }
  }
  return result;
}

} // namespace ndnsf::di::qwen4
