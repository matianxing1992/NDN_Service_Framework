#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-mrope.hpp"

#include <cmath>
#include <stdexcept>

namespace ndnsf::di::qwen4 {

MropeFrequencies
qwen4MropeFrequencies(std::int64_t text, std::int64_t height, std::int64_t width,
                      std::int64_t headDim, std::int64_t rotaryDim,
                      double theta, std::int64_t sectionT, std::int64_t sectionH,
                      std::int64_t sectionW)
{
  if (headDim <= 0 || rotaryDim <= 0 || rotaryDim > headDim || rotaryDim % 2 != 0 ||
      theta <= 0 || sectionT <= 0 || sectionH <= 0 || sectionW <= 0)
    throw std::invalid_argument("QWEN4_MROPE");
  const auto half = static_cast<std::size_t>(rotaryDim / 2);
  std::vector<double> inverse(half);
  for (std::size_t index = 0; index < half; ++index)
    inverse[index] = 1.0 / std::pow(theta, static_cast<double>(index * 2) /
                                           static_cast<double>(rotaryDim));
  const std::int64_t positions[3] = {text, height, width};
  std::vector<double> base(half);
  for (std::size_t index = 0; index < half; ++index)
    base[index] = static_cast<double>(positions[0]) * inverse[index];
  const std::int64_t sections[3] = {sectionT, sectionH, sectionW};
  for (std::int64_t axis = 1; axis < 3; ++axis) {
    const auto length = sections[axis] * 3;
    for (std::int64_t index = axis; index < length; index += 3) {
      if (index < 0 || static_cast<std::size_t>(index) >= half) continue;
      base[static_cast<std::size_t>(index)] =
        static_cast<double>(positions[axis]) * inverse[static_cast<std::size_t>(index)];
    }
  }
  MropeFrequencies result;
  result.cos.resize(static_cast<std::size_t>(rotaryDim));
  result.sin.resize(static_cast<std::size_t>(rotaryDim));
  for (std::size_t index = 0; index < half; ++index) {
    result.cos[index] = static_cast<float>(std::cos(base[index]));
    result.sin[index] = static_cast<float>(std::sin(base[index]));
    result.cos[half + index] = result.cos[index];
    result.sin[half + index] = result.sin[index];
  }
  return result;
}

std::vector<float>
qwen4ApplyMrope(const std::vector<float>& input, std::int64_t heads,
                std::int64_t headDim, const MropeFrequencies& frequencies)
{
  const auto rotary = static_cast<std::int64_t>(frequencies.cos.size());
  if (heads <= 0 || headDim <= 0 || rotary <= 0 || rotary > headDim || rotary % 2 != 0 ||
      input.size() != static_cast<std::size_t>(heads * headDim))
    throw std::invalid_argument("QWEN4_MROPE_INPUT");
  std::vector<float> output(input);
  for (std::int64_t head = 0; head < heads; ++head) {
    const auto base = static_cast<std::size_t>(head * headDim);
    const auto half = static_cast<std::size_t>(rotary / 2);
    for (std::size_t index = 0; index < half; ++index) {
      const auto first = input[base + index];
      const auto second = input[base + half + index];
      output[base + index] =
        first * frequencies.cos[index] - second * frequencies.sin[index];
      output[base + half + index] =
        second * frequencies.cos[half + index] + first * frequencies.sin[half + index];
    }
  }
  return output;
}

} // namespace ndnsf::di::qwen4
