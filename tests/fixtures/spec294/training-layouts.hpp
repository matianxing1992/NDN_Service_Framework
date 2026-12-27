#ifndef NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_LAYOUTS_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_LAYOUTS_HPP

// TrainingLayout and initial-value builders matching the inline ONNX graphs.
// The layouts are shared by the program-validation and numeric suites so a
// parameter order or port change cannot silently diverge between them.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "tests/fixtures/spec294/training-constants.hpp"

#include <cmath>
#include <vector>

namespace ndnsf::di::training_fixture {

inline TrainingLayout
scalarLayout()
{
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {4}}, {"Y", "float32", {4}},
                   {"mask", "float32", {4}}};
  layout.lossOutput = "lossSum";
  layout.parameters = {{"w", "grad_w", "float32", {1}, 0, "", "", "", 0, 0.0}};
  layout.outputNames = {"lossSum", "grad_w"};
  layout.predictionInputs = {{"X", "float32", {4}}};
  layout.predictionOutputNames = {"pred"};
  layout.sampleCapacity = 4;
  return layout;
}

inline TrainingLayout
mlpLayout(bool lora)
{
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {4, 4}}, {"Y", "float32", {4, 3}},
                   {"mask", "float32", {4, 1}}};
  layout.lossOutput = "lossSum";
  if (!lora) {
    layout.parameters = {
      {"W1", "grad_W1", "float32", {4, 6}, 0, "", "", "", 0, 0.0},
      {"b1", "grad_b1", "float32", {6}, 24, "", "", "", 0, 0.0},
      {"W2", "grad_W2", "float32", {6, 3}, 30, "", "", "", 0, 0.0},
      {"b2", "grad_b2", "float32", {3}, 48, "", "", "", 0, 0.0}};
    layout.outputNames = {"lossSum", "grad_W1", "grad_b1", "grad_W2", "grad_b2"};
    layout.frozenInitializers = {};
  }
  else {
    layout.parameters = {
      {"A1", "grad_A1", "float32", {1, 4}, 0, "W0_1", "layer1", "A", 1, 2.0},
      {"B1", "grad_B1", "float32", {6, 1}, 4, "W0_1", "layer1", "B", 1, 2.0},
      {"A2", "grad_A2", "float32", {1, 6}, 10, "W0_2", "layer2", "A", 1, 2.0},
      {"B2", "grad_B2", "float32", {3, 1}, 16, "W0_2", "layer2", "B", 1, 2.0}};
    layout.outputNames = {"lossSum", "grad_A1", "grad_B1", "grad_A2", "grad_B2"};
    layout.frozenInitializers = {"W0_1", "W0_2", "b1", "b2", "alpha_r"};
  }
  layout.predictionInputs = {{"X", "float32", {4, 4}}};
  layout.predictionOutputNames = {"logits"};
  layout.sampleCapacity = 4;
  return layout;
}

inline std::vector<std::vector<float>>
mlpInitialValues(bool lora)
{
  if (!lora)
    return {mlpFullW1(), mlpFrozenB1(), mlpFrozenW2(), mlpFrozenB2()};
  return {mlpLoraA1(), mlpLoraB1(), mlpLoraA2(), mlpLoraB2()};
}

inline TrainingLayout
classificationLayout()
{
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {32, 64}}, {"Y", "float32", {32, 10}},
                   {"mask", "float32", {32, 1}}};
  layout.lossOutput = "lossSum";
  layout.parameters = {
    {"A1", "grad_A1", "float32", {2, 64}, 0, "W0_1", "layer1", "A", 2, 4.0},
    {"B1", "grad_B1", "float32", {32, 2}, 128, "W0_1", "layer1", "B", 2, 4.0},
    {"A2", "grad_A2", "float32", {2, 32}, 192, "W0_2", "layer2", "A", 2, 4.0},
    {"B2", "grad_B2", "float32", {10, 2}, 256, "W0_2", "layer2", "B", 2, 4.0}};
  layout.outputNames = {"lossSum", "grad_A1", "grad_B1", "grad_A2", "grad_B2"};
  layout.predictionInputs = {{"X", "float32", {32, 64}}};
  layout.predictionOutputNames = {"logits"};
  layout.frozenInitializers = {"W0_1", "W0_2", "alpha_r"};
  layout.sampleCapacity = 32;
  return layout;
}

inline std::vector<std::vector<float>>
classificationInitialValues()
{
  return {classificationLoraA1(), classificationLoraB1(),
          classificationLoraA2(), classificationLoraB2()};
}

} // namespace ndnsf::di::training_fixture

#endif // NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_LAYOUTS_HPP
