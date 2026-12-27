#ifndef NDNSF_DISTRIBUTED_INFERENCE_DETAIL_TRAINING_FLOAT_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_DETAIL_TRAINING_FLOAT_HPP

#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

namespace ndnsf::di::detail {

/** Test the original IEEE bits before a worker can treat a subnormal as zero.
 * The input handling mode is independent of the rounding direction. */
template<typename T>
bool
isTrainingSubnormal(T value)
{
  static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>);
  static_assert(std::numeric_limits<T>::is_iec559);
  using Bits = std::conditional_t<std::is_same_v<T, float>, std::uint32_t, std::uint64_t>;
  static_assert(sizeof(Bits) == sizeof(T));
  Bits bits;
  std::memcpy(&bits, &value, sizeof(bits));
  constexpr auto MIN_NORMAL = Bits{1} << (std::numeric_limits<T>::digits - 1);
  const auto magnitude = bits & (std::numeric_limits<Bits>::max() >> 1);
  return magnitude != 0 && magnitude < MIN_NORMAL;
}

} // namespace ndnsf::di::detail

#endif // NDNSF_DISTRIBUTED_INFERENCE_DETAIL_TRAINING_FLOAT_HPP
