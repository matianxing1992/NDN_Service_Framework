#ifndef NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_CONSTANTS_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_CONSTANTS_HPP

// Fixed numeric constants shared by the Spec 294 ONNX training graphs and the
// independent C++ FP64 reference.  The ONNX fixtures embed the same values;
// the unit tests compare the serialized initializers against these constants
// so a drift in either copy is detected before any numeric comparison.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ndnsf::di::training_fixture {

inline std::vector<float>
mlpFrozenW1()
{
  return {
    0.1f, -0.2f, 0.3f, 0.0f, 0.15f, -0.25f,
    -0.1f, 0.2f, -0.3f, 0.1f, -0.15f, 0.25f,
    0.05f, 0.1f, -0.05f, -0.2f, 0.2f, 0.1f,
    -0.05f, -0.1f, 0.05f, 0.2f, -0.2f, -0.1f};
}

inline std::vector<float>
mlpFrozenW2()
{
  return {
    0.1f, -0.2f, 0.15f,
    0.2f, 0.1f, -0.1f,
    -0.1f, 0.15f, 0.2f,
    0.05f, -0.05f, 0.1f,
    -0.2f, 0.05f, -0.15f,
    0.15f, 0.2f, -0.05f};
}

inline std::vector<float>
mlpFrozenB1()
{
  return {0.1f, -0.1f, 0.05f, 0.0f, -0.05f, 0.15f};
}

inline std::vector<float>
mlpFrozenB2()
{
  return {0.05f, -0.05f, 0.1f};
}

/** Rank-1 mlp adapters: A is nonzero, B is zero. */
inline std::vector<float>
mlpLoraA1()
{
  return {0.25f, -0.15f, 0.1f, 0.2f};
}

inline std::vector<float>
mlpLoraB1()
{
  return {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
}

inline std::vector<float>
mlpLoraA2()
{
  return {-0.2f, 0.1f, 0.3f, 0.0f, 0.15f, -0.25f};
}

inline std::vector<float>
mlpLoraB2()
{
  return {0.0f, 0.0f, 0.0f};
}

/** Full-parameter 4 -> 6 -> 3 initial values in layout order W1,b1,W2,b2. */
inline std::vector<float>
mlpFullW1()
{
  return {
    0.1f, -0.2f, 0.3f, 0.0f, 0.15f, -0.25f,
    -0.1f, 0.2f, -0.3f, 0.1f, -0.15f, 0.25f,
    0.05f, 0.1f, -0.05f, -0.2f, 0.2f, 0.1f,
    -0.05f, -0.1f, 0.05f, 0.2f, -0.2f, -0.1f};
}

inline std::vector<float>
classificationBaseW1()
{
  std::vector<float> result(64 * 32);
  for (std::size_t i = 0; i < result.size(); ++i)
    result[i] = static_cast<float>(
      (static_cast<double>((i * 37) % 211) / 105.5 - 1.0) * 0.2);
  return result;
}

inline std::vector<float>
classificationBaseW2()
{
  std::vector<float> result(32 * 10);
  for (std::size_t i = 0; i < result.size(); ++i)
    result[i] = static_cast<float>(
      (static_cast<double>((i * 53) % 197) / 98.5 - 1.0) * 0.2);
  return result;
}

/** Rank-2 classification adapters: A nonzero, B zero. */
inline std::vector<float>
classificationLoraA1()
{
  std::vector<float> result(2 * 64);
  for (std::size_t i = 0; i < result.size(); ++i)
    result[i] = static_cast<float>(
      (static_cast<double>((i * 29 + 7) % 97) / 48.0 - 1.0) * 0.2);
  return result;
}

inline std::vector<float>
classificationLoraA2()
{
  std::vector<float> result(2 * 32);
  for (std::size_t i = 0; i < result.size(); ++i)
    result[i] = static_cast<float>(
      (static_cast<double>((i * 31 + 3) % 89) / 44.0 - 1.0) * 0.2);
  return result;
}

inline std::vector<float>
classificationLoraB1()
{
  return std::vector<float>(32 * 2, 0.0f);
}

inline std::vector<float>
classificationLoraB2()
{
  return std::vector<float>(10 * 2, 0.0f);
}

/** Deterministic classification samples: 32 rows of 64 features, one-hot labels. */
inline std::vector<float>
classificationFeatures(std::size_t rows)
{
  std::vector<float> result(rows * 64);
  for (std::size_t row = 0; row < rows; ++row)
    for (std::size_t column = 0; column < 64; ++column)
      result[row * 64 + column] =
        static_cast<float>((static_cast<double>((row * 7 + column * 3) % 13) / 12.0) * 0.5);
  return result;
}

inline std::vector<float>
classificationLabels(std::size_t rows)
{
  std::vector<float> result(rows * 10, 0.0f);
  for (std::size_t row = 0; row < rows; ++row)
    result[row * 10 + (row % 10)] = 1.0f;
  return result;
}

/** Fixed deterministic 4-row 4-feature / 3-label MLP training batch. */
inline std::vector<float>
mlpFeatures()
{
  return {
    0.1f, -0.2f, 0.3f, -0.1f,
    0.2f, -0.4f, 0.6f, -0.2f,
    0.3f, -0.6f, 0.9f, -0.3f,
    0.4f, -0.8f, 1.2f, -0.4f};
}

inline std::vector<float>
mlpLabels()
{
  return {
    0.2f, -0.3f, 0.4f,
    -0.1f, 0.5f, -0.2f,
    0.3f, 0.1f, -0.4f,
    -0.2f, -0.3f, 0.6f};
}

} // namespace ndnsf::di::training_fixture

#endif // NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_CONSTANTS_HPP
