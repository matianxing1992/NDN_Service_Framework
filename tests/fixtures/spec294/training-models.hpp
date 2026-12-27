#ifndef NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_MODELS_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_MODELS_HPP

// Inline ONNX training/prediction graphs for the Spec 294 training fixtures.
// They use ordinary ONNX operators only: explicit forward and backward graphs
// over fixed shapes, with trainable parameters carried as graph inputs and
// frozen base weights carried as initializers.

#include "tests/fixtures/spec294/training-constants.hpp"

#include <onnx/onnx_pb.h>

#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

namespace ndnsf::di::training_fixture {

using Shape = std::vector<std::int64_t>;

inline onnx::ModelProto
emptyModel(const std::string& name)
{
  onnx::ModelProto model;
  model.set_ir_version(7);
  model.add_opset_import()->set_version(13);
  model.mutable_graph()->set_name(name);
  return model;
}

inline void
addValueInfo(onnx::GraphProto* graph, const std::string& name,
             std::initializer_list<std::int64_t> dimensions, bool output = false)
{
  auto* value = output ? graph->add_output() : graph->add_input();
  value->set_name(name);
  auto* tensor = value->mutable_type()->mutable_tensor_type();
  tensor->set_elem_type(onnx::TensorProto::FLOAT);
  for (const auto dimension : dimensions)
    tensor->mutable_shape()->add_dim()->set_dim_value(dimension);
}

inline onnx::NodeProto*
addNode(onnx::GraphProto* graph, const std::string& op, const std::string& name,
        std::initializer_list<std::string> inputs, std::initializer_list<std::string> outputs)
{
  auto* node = graph->add_node();
  node->set_name(name);
  node->set_op_type(op);
  for (const auto& input : inputs)
    node->add_input(input);
  for (const auto& output : outputs)
    node->add_output(output);
  return node;
}

inline onnx::NodeProto*
addTranspose(onnx::GraphProto* graph, const std::string& name, const std::string& input,
             const std::string& output, std::initializer_list<std::int64_t> perm)
{
  auto* node = addNode(graph, "Transpose", name, {input}, {output});
  auto* attribute = node->add_attribute();
  attribute->set_name("perm");
  attribute->set_type(onnx::AttributeProto::INTS);
  for (const auto value : perm)
    attribute->add_ints(value);
  return node;
}

inline onnx::NodeProto*
addAxisAttribute(onnx::GraphProto* graph, const std::string& op, const std::string& name,
                 const std::string& input, const std::string& output, std::int64_t axis)
{
  auto* node = addNode(graph, op, name, {input}, {output});
  auto* attribute = node->add_attribute();
  attribute->set_name("axis");
  attribute->set_type(onnx::AttributeProto::INT);
  attribute->set_i(axis);
  return node;
}

inline void
addFloatInitializer(onnx::GraphProto* graph, const std::string& name,
                    std::initializer_list<std::int64_t> dimensions,
                    std::initializer_list<float> values)
{
  auto* initializer = graph->add_initializer();
  initializer->set_name(name);
  initializer->set_data_type(onnx::TensorProto::FLOAT);
  for (const auto dimension : dimensions)
    initializer->add_dims(dimension);
  for (const auto value : values)
    initializer->add_float_data(value);
}

inline void
addFloatInitializerFromVector(onnx::GraphProto* graph, const std::string& name,
                              std::initializer_list<std::int64_t> dimensions,
                              const std::vector<float>& values)
{
  auto* initializer = graph->add_initializer();
  initializer->set_name(name);
  initializer->set_data_type(onnx::TensorProto::FLOAT);
  for (const auto dimension : dimensions)
    initializer->add_dims(dimension);
  for (const auto value : values)
    initializer->add_float_data(value);
}

inline void
addInt64Initializer(onnx::GraphProto* graph, const std::string& name,
                    std::initializer_list<std::int64_t> dimensions,
                    std::initializer_list<std::int64_t> values)
{
  auto* initializer = graph->add_initializer();
  initializer->set_name(name);
  initializer->set_data_type(onnx::TensorProto::INT64);
  for (const auto dimension : dimensions)
    initializer->add_dims(dimension);
  for (const auto value : values)
    initializer->add_int64_data(value);
}

/** ReduceSum over the given axes (opset 13 axes input) then Reshape to [1]. */
inline void
addScalarReduction(onnx::GraphProto* graph, const std::string& stem, const std::string& input,
                   std::initializer_list<std::int64_t> axes,
                   const std::string& axesName, const std::string& shapeName,
                   const std::string& output)
{
  addInt64Initializer(graph, axesName,
    {static_cast<std::int64_t>(axes.size())}, axes);
  addInt64Initializer(graph, shapeName, {1}, {1});
  const auto reduced = stem + "/reduced";
  auto* reduce = addNode(graph, "ReduceSum", stem + "/reduce", {input, axesName}, {reduced});
  auto* keep = reduce->add_attribute();
  keep->set_name("keepdims");
  keep->set_type(onnx::AttributeProto::INT);
  keep->set_i(0);
  addNode(graph, "Reshape", stem + "/shape", {reduced, shapeName}, {output});
}

// ---------------------------------------------------------------------------
// Scalar model: y_hat = w * x, loss = 1/2 * sum mask * (y_hat - y)^2.
// Inputs:  X[4], Y[4], mask[4], w[1]
// Outputs: lossSum[1], grad_w[1]
// ---------------------------------------------------------------------------

inline onnx::ModelProto
scalarTrainingModel()
{
  auto model = emptyModel("spec294-scalar-training");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {4});
  addValueInfo(graph, "Y", {4});
  addValueInfo(graph, "mask", {4});
  addValueInfo(graph, "w", {1});
  addValueInfo(graph, "lossSum", {1}, true);
  addValueInfo(graph, "grad_w", {1}, true);
  addFloatInitializer(graph, "half", {1}, {0.5f});
  addNode(graph, "Mul", "pred", {"X", "w"}, {"pred"});
  addNode(graph, "Sub", "diff", {"pred", "Y"}, {"diff"});
  addNode(graph, "Mul", "sq", {"diff", "diff"}, {"sq"});
  addNode(graph, "Mul", "masked", {"sq", "mask"}, {"masked"});
  addNode(graph, "Mul", "halved", {"masked", "half"}, {"halved"});
  addScalarReduction(graph, "loss", "halved", {0}, "loss_axes", "scalar_shape", "lossSum");
  addNode(graph, "Mul", "grad/diff-mask", {"diff", "mask"}, {"grad_masked"});
  addNode(graph, "Mul", "grad/slope", {"grad_masked", "X"}, {"grad_vec"});
  addScalarReduction(graph, "grad", "grad_vec", {0}, "grad_axes", "grad_shape", "grad_w");
  return model;
}

inline onnx::ModelProto
scalarPredictionModel()
{
  auto model = emptyModel("spec294-scalar-prediction");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {4});
  addValueInfo(graph, "w", {1});
  addValueInfo(graph, "pred", {4}, true);
  addNode(graph, "Mul", "pred", {"X", "w"}, {"pred"});
  return model;
}

// ---------------------------------------------------------------------------
// Two-layer MLP: 4 -> 6 -> 3, tanh hidden, squared loss.
// Full-parameter program: trainable W1[4,6], b1[6], W2[6,3], b2[3].
// Inputs:  X[4,4], Y[4,3], mask[4,1], parameters...
// Outputs: lossSum[1], grad_<parameter>[matching shape]
// ---------------------------------------------------------------------------

inline onnx::ModelProto
mlpTrainingModel(bool lora)
{
  auto model = emptyModel(lora ? "spec294-mlp-lora-training" : "spec294-mlp-training");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {4, 4});
  addValueInfo(graph, "Y", {4, 3});
  addValueInfo(graph, "mask", {4, 1});
  if (lora) {
    addValueInfo(graph, "A1", {1, 4});
    addValueInfo(graph, "B1", {6, 1});
    addValueInfo(graph, "A2", {1, 6});
    addValueInfo(graph, "B2", {3, 1});
    addValueInfo(graph, "lossSum", {1}, true);
    addValueInfo(graph, "grad_A1", {1, 4}, true);
    addValueInfo(graph, "grad_B1", {6, 1}, true);
    addValueInfo(graph, "grad_A2", {1, 6}, true);
    addValueInfo(graph, "grad_B2", {3, 1}, true);
  }
  else {
    addValueInfo(graph, "W1", {4, 6});
    addValueInfo(graph, "b1", {6});
    addValueInfo(graph, "W2", {6, 3});
    addValueInfo(graph, "b2", {3});
    addValueInfo(graph, "lossSum", {1}, true);
    addValueInfo(graph, "grad_W1", {4, 6}, true);
    addValueInfo(graph, "grad_b1", {6}, true);
    addValueInfo(graph, "grad_W2", {6, 3}, true);
    addValueInfo(graph, "grad_b2", {3}, true);
  }
  addFloatInitializer(graph, "half", {1}, {0.5f});
  addFloatInitializer(graph, "one", {1}, {1.0f});
  addFloatInitializer(graph, "zero", {1}, {0.0f});
  addInt64Initializer(graph, "perm_10", {2}, {1, 0});
  addInt64Initializer(graph, "axis0", {1}, {0});
  addInt64Initializer(graph, "axes01", {2}, {0, 1});
  addInt64Initializer(graph, "scalar_shape", {1}, {1});
  if (lora) {
    // Frozen base weights plus rank-1 adapters; W = W0 + (alpha/r) * (B A)^T.
    addFloatInitializerFromVector(graph, "W0_1", {4, 6}, mlpFrozenW1());
    addFloatInitializerFromVector(graph, "W0_2", {6, 3}, mlpFrozenW2());
    addFloatInitializerFromVector(graph, "b1", {6}, mlpFrozenB1());
    addFloatInitializerFromVector(graph, "b2", {3}, mlpFrozenB2());
    addFloatInitializer(graph, "alpha_r", {1}, {2.0f});
    auto* d1 = addNode(graph, "MatMul", "lora/delta1", {"B1", "A1"}, {"delta1"});
    (void)d1;
    addTranspose(graph, "lora/delta1t", "delta1", "delta1t", {1, 0});
    addNode(graph, "Mul", "lora/scaled1", {"delta1t", "alpha_r"}, {"scaled1"});
    addNode(graph, "Add", "lora/w1", {"W0_1", "scaled1"}, {"W1_eff"});
    addNode(graph, "MatMul", "lora/delta2", {"B2", "A2"}, {"delta2"});
    addTranspose(graph, "lora/delta2t", "delta2", "delta2t", {1, 0});
    addNode(graph, "Mul", "lora/scaled2", {"delta2t", "alpha_r"}, {"scaled2"});
    addNode(graph, "Add", "lora/w2", {"W0_2", "scaled2"}, {"W2_eff"});
  }
  const std::string w1 = lora ? "W1_eff" : "W1";
  const std::string w2 = lora ? "W2_eff" : "W2";
  addNode(graph, "MatMul", "fc1", {"X", w1}, {"Z1"});
  addNode(graph, "Add", "fc1/bias", {"Z1", "b1"}, {"Z1b"});
  addNode(graph, "Tanh", "activation", {"Z1b"}, {"H"});
  addNode(graph, "MatMul", "fc2", {"H", w2}, {"Z2"});
  addNode(graph, "Add", "fc2/bias", {"Z2", "b2"}, {"logits"});
  addNode(graph, "Sub", "diff", {"logits", "Y"}, {"diff"});
  addNode(graph, "Mul", "E", {"diff", "mask"}, {"E"});
  addNode(graph, "Mul", "loss/sq", {"E", "diff"}, {"loss_sq"});
  addNode(graph, "Mul", "loss/half", {"loss_sq", "half"}, {"loss_half"});
  {
    auto* reduce = addNode(graph, "ReduceSum", "loss/reduce",
      {"loss_half", "axes01"}, {"loss_reduced"});
    auto* keep = reduce->add_attribute();
    keep->set_name("keepdims");
    keep->set_type(onnx::AttributeProto::INT);
    keep->set_i(0);
    addNode(graph, "Reshape", "loss/shape", {"loss_reduced", "scalar_shape"}, {"lossSum"});
  }
  addTranspose(graph, "back/Ht", "H", "Ht", {1, 0});
  addTranspose(graph, "back/W2t", w2, "W2t", {1, 0});
  addNode(graph, "MatMul", "back/dW2", {"Ht", "E"}, {"dW2"});
  {
    auto* reduce = addNode(graph, "ReduceSum", "back/db2/reduce", {"E", "axis0"}, {"db2"});
    auto* keep = reduce->add_attribute();
    keep->set_name("keepdims");
    keep->set_type(onnx::AttributeProto::INT);
    keep->set_i(0);
  }
  addNode(graph, "MatMul", "back/dH", {"E", "W2t"}, {"dH"});
  addNode(graph, "Mul", "back/H2", {"H", "H"}, {"H2"});
  addNode(graph, "Sub", "back/one-minus", {"one", "H2"}, {"one_minus_H2"});
  addNode(graph, "Mul", "back/dZ1", {"dH", "one_minus_H2"}, {"dZ1"});
  addTranspose(graph, "back/Xt", "X", "Xt", {1, 0});
  addNode(graph, "MatMul", "back/dW1", {"Xt", "dZ1"}, {"dW1"});
  {
    auto* reduce = addNode(graph, "ReduceSum", "back/db1/reduce", {"dZ1", "axis0"}, {"db1"});
    auto* keep = reduce->add_attribute();
    keep->set_name("keepdims");
    keep->set_type(onnx::AttributeProto::INT);
    keep->set_i(0);
  }
  if (!lora) {
    addNode(graph, "Identity", "out/dW1", {"dW1"}, {"grad_W1"});
    addNode(graph, "Identity", "out/db1", {"db1"}, {"grad_b1"});
    addNode(graph, "Identity", "out/dW2", {"dW2"}, {"grad_W2"});
    addNode(graph, "Identity", "out/db2", {"db2"}, {"grad_b2"});
  }
  else {
    // dW = dL/dW_eff; d(delta) = (alpha/r) * dW^T.  dB = d(delta) * A^T,
    // dA = B^T * d(delta).
    addNode(graph, "Mul", "back/scaled-dW1", {"dW1", "alpha_r"}, {"scaled_dW1"});
    addTranspose(graph, "back/ddelta1", "scaled_dW1", "ddelta1", {1, 0});
    addTranspose(graph, "back/A1t", "A1", "A1t", {1, 0});
    addNode(graph, "MatMul", "back/dB1", {"ddelta1", "A1t"}, {"dB1"});
    addTranspose(graph, "back/B1t", "B1", "B1t", {1, 0});
    addNode(graph, "MatMul", "back/dA1", {"B1t", "ddelta1"}, {"dA1"});
    addNode(graph, "Mul", "back/scaled-dW2", {"dW2", "alpha_r"}, {"scaled_dW2"});
    addTranspose(graph, "back/ddelta2", "scaled_dW2", "ddelta2", {1, 0});
    addTranspose(graph, "back/A2t", "A2", "A2t", {1, 0});
    addNode(graph, "MatMul", "back/dB2", {"ddelta2", "A2t"}, {"dB2"});
    addTranspose(graph, "back/B2t", "B2", "B2t", {1, 0});
    addNode(graph, "MatMul", "back/dA2", {"B2t", "ddelta2"}, {"dA2"});
    addNode(graph, "Identity", "out/dA1", {"dA1"}, {"grad_A1"});
    addNode(graph, "Identity", "out/dB1", {"dB1"}, {"grad_B1"});
    addNode(graph, "Identity", "out/dA2", {"dA2"}, {"grad_A2"});
    addNode(graph, "Identity", "out/dB2", {"dB2"}, {"grad_B2"});
  }
  return model;
}

inline onnx::ModelProto
mlpPredictionModel(bool lora)
{
  auto model = emptyModel(lora ? "spec294-mlp-lora-prediction" : "spec294-mlp-prediction");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {4, 4});
  if (lora) {
    addValueInfo(graph, "A1", {1, 4});
    addValueInfo(graph, "B1", {6, 1});
    addValueInfo(graph, "A2", {1, 6});
    addValueInfo(graph, "B2", {3, 1});
    addValueInfo(graph, "logits", {4, 3}, true);
    addFloatInitializerFromVector(graph, "W0_1", {4, 6}, mlpFrozenW1());
    addFloatInitializerFromVector(graph, "W0_2", {6, 3}, mlpFrozenW2());
    addFloatInitializerFromVector(graph, "b1", {6}, mlpFrozenB1());
    addFloatInitializerFromVector(graph, "b2", {3}, mlpFrozenB2());
    addFloatInitializer(graph, "alpha_r", {1}, {2.0f});
    addNode(graph, "MatMul", "lora/delta1", {"B1", "A1"}, {"delta1"});
    addTranspose(graph, "lora/delta1t", "delta1", "delta1t", {1, 0});
    addNode(graph, "Mul", "lora/scaled1", {"delta1t", "alpha_r"}, {"scaled1"});
    addNode(graph, "Add", "lora/w1", {"W0_1", "scaled1"}, {"W1_eff"});
    addNode(graph, "MatMul", "lora/delta2", {"B2", "A2"}, {"delta2"});
    addTranspose(graph, "lora/delta2t", "delta2", "delta2t", {1, 0});
    addNode(graph, "Mul", "lora/scaled2", {"delta2t", "alpha_r"}, {"scaled2"});
    addNode(graph, "Add", "lora/w2", {"W0_2", "scaled2"}, {"W2_eff"});
  }
  else {
    addValueInfo(graph, "W1", {4, 6});
    addValueInfo(graph, "b1", {6});
    addValueInfo(graph, "W2", {6, 3});
    addValueInfo(graph, "b2", {3});
    addValueInfo(graph, "logits", {4, 3}, true);
  }
  const std::string w1 = lora ? "W1_eff" : "W1";
  const std::string w2 = lora ? "W2_eff" : "W2";
  addNode(graph, "MatMul", "fc1", {"X", w1}, {"Z1"});
  addNode(graph, "Add", "fc1/bias", {"Z1", "b1"}, {"Z1b"});
  addNode(graph, "Tanh", "activation", {"Z1b"}, {"H"});
  addNode(graph, "MatMul", "fc2", {"H", w2}, {"Z2"});
  addNode(graph, "Add", "fc2/bias", {"Z2", "b2"}, {"logits"});
  return model;
}

// ---------------------------------------------------------------------------
// Classification graph: 64 -> 32 -> 10, tanh hidden, average cross-entropy
// over logical softmax, rank-2 LoRA adapters (alpha=4, alpha/r=2).  No bias.
// Inputs:  X[32,64], Y[32,10], mask[32,1], A1[2,64], B1[32,2], A2[2,32], B2[10,2]
// Outputs: lossSum[1], grad_A1[2,64], grad_B1[32,2], grad_A2[2,32], grad_B2[10,2]
// ---------------------------------------------------------------------------

inline onnx::ModelProto
classificationTrainingModel()
{
  auto model = emptyModel("spec294-classification-training");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {32, 64});
  addValueInfo(graph, "Y", {32, 10});
  addValueInfo(graph, "mask", {32, 1});
  addValueInfo(graph, "A1", {2, 64});
  addValueInfo(graph, "B1", {32, 2});
  addValueInfo(graph, "A2", {2, 32});
  addValueInfo(graph, "B2", {10, 2});
  addValueInfo(graph, "lossSum", {1}, true);
  addValueInfo(graph, "grad_A1", {2, 64}, true);
  addValueInfo(graph, "grad_B1", {32, 2}, true);
  addValueInfo(graph, "grad_A2", {2, 32}, true);
  addValueInfo(graph, "grad_B2", {10, 2}, true);
  addFloatInitializer(graph, "alpha_r", {1}, {2.0f});
  addFloatInitializer(graph, "one", {1}, {1.0f});
  addInt64Initializer(graph, "perm_10", {2}, {1, 0});
  addInt64Initializer(graph, "axis0", {1}, {0});
  addInt64Initializer(graph, "axis1", {1}, {1});
  addInt64Initializer(graph, "shape1", {1}, {1});
  // Fixed base weights are frozen initializers; the layout names them.
  // W1[64,32], W2[32,10].
  {
    const auto w1 = classificationBaseW1();
    const auto w2 = classificationBaseW2();
    auto* base1 = graph->add_initializer();
    base1->set_name("W0_1");
    base1->set_data_type(onnx::TensorProto::FLOAT);
    base1->add_dims(64);
    base1->add_dims(32);
    for (const auto value : w1) base1->add_float_data(value);
    auto* base2 = graph->add_initializer();
    base2->set_name("W0_2");
    base2->set_data_type(onnx::TensorProto::FLOAT);
    base2->add_dims(32);
    base2->add_dims(10);
    for (const auto value : w2) base2->add_float_data(value);
  }
  addNode(graph, "MatMul", "lora/delta1", {"B1", "A1"}, {"delta1"});
  addTranspose(graph, "lora/delta1t", "delta1", "delta1t", {1, 0});
  addNode(graph, "Mul", "lora/scaled1", {"delta1t", "alpha_r"}, {"scaled1"});
  addNode(graph, "Add", "lora/w1", {"W0_1", "scaled1"}, {"W1_eff"});
  addNode(graph, "MatMul", "lora/delta2", {"B2", "A2"}, {"delta2"});
  addTranspose(graph, "lora/delta2t", "delta2", "delta2t", {1, 0});
  addNode(graph, "Mul", "lora/scaled2", {"delta2t", "alpha_r"}, {"scaled2"});
  addNode(graph, "Add", "lora/w2", {"W0_2", "scaled2"}, {"W2_eff"});
  addNode(graph, "MatMul", "fc1", {"X", "W1_eff"}, {"Z1"});
  addNode(graph, "Tanh", "activation", {"Z1"}, {"H"});
  addNode(graph, "MatMul", "fc2", {"H", "W2_eff"}, {"logits"});
  addAxisAttribute(graph, "LogSoftmax", "log-softmax", "logits", "log_probs", 1);
  addAxisAttribute(graph, "Softmax", "softmax", "logits", "prob", 1);
  // lossSum = sum_i mask_i * (-sum_c Y_ic * log_prob_ic)
  addNode(graph, "Mul", "loss/y-logp", {"Y", "log_probs"}, {"y_logp"});
  addNode(graph, "Neg", "loss/neg", {"y_logp"}, {"neg_y_logp"});
  {
    auto* reduce = addNode(graph, "ReduceSum", "loss/class-sum",
      {"neg_y_logp", "axis1"}, {"ce_rows"});
    auto* keep = reduce->add_attribute();
    keep->set_name("keepdims");
    keep->set_type(onnx::AttributeProto::INT);
    keep->set_i(1);
  }
  addNode(graph, "Mul", "loss/masked", {"ce_rows", "mask"}, {"ce_masked"});
  {
    auto* reduce = addNode(graph, "ReduceSum", "loss/sum", {"ce_masked", "axis0"}, {"loss_scalar"});
    auto* keep = reduce->add_attribute();
    keep->set_name("keepdims");
    keep->set_type(onnx::AttributeProto::INT);
    keep->set_i(0);
  }
  addNode(graph, "Reshape", "loss/shape", {"loss_scalar", "shape1"}, {"lossSum"});
  // E = mask * (softmax(logits) - Y) = d lossSum / d logits.
  addNode(graph, "Sub", "back/E-raw", {"prob", "Y"}, {"e_raw"});
  addNode(graph, "Mul", "back/E", {"e_raw", "mask"}, {"E"});
  addTranspose(graph, "back/Ht", "H", "Ht", {1, 0});
  addNode(graph, "MatMul", "back/dW2", {"Ht", "E"}, {"dW2"});
  addTranspose(graph, "back/W2t", "W2_eff", "W2t", {1, 0});
  addNode(graph, "MatMul", "back/dH", {"E", "W2t"}, {"dH"});
  addNode(graph, "Mul", "back/H2", {"H", "H"}, {"H2"});
  addNode(graph, "Sub", "back/one-minus", {"one", "H2"}, {"one_minus_H2"});
  addNode(graph, "Mul", "back/dZ1", {"dH", "one_minus_H2"}, {"dZ1"});
  addTranspose(graph, "back/Xt", "X", "Xt", {1, 0});
  addNode(graph, "MatMul", "back/dW1", {"Xt", "dZ1"}, {"dW1"});
  addNode(graph, "Mul", "back/scaled-dW1", {"dW1", "alpha_r"}, {"scaled_dW1"});
  addTranspose(graph, "back/ddelta1", "scaled_dW1", "ddelta1", {1, 0});
  addTranspose(graph, "back/A1t", "A1", "A1t", {1, 0});
  addNode(graph, "MatMul", "back/dB1", {"ddelta1", "A1t"}, {"dB1"});
  addTranspose(graph, "back/B1t", "B1", "B1t", {1, 0});
  addNode(graph, "MatMul", "back/dA1", {"B1t", "ddelta1"}, {"dA1"});
  addNode(graph, "Mul", "back/scaled-dW2", {"dW2", "alpha_r"}, {"scaled_dW2"});
  addTranspose(graph, "back/ddelta2", "scaled_dW2", "ddelta2", {1, 0});
  addTranspose(graph, "back/A2t", "A2", "A2t", {1, 0});
  addNode(graph, "MatMul", "back/dB2", {"ddelta2", "A2t"}, {"dB2"});
  addTranspose(graph, "back/B2t", "B2", "B2t", {1, 0});
  addNode(graph, "MatMul", "back/dA2", {"B2t", "ddelta2"}, {"dA2"});
  addNode(graph, "Identity", "out/dA1", {"dA1"}, {"grad_A1"});
  addNode(graph, "Identity", "out/dB1", {"dB1"}, {"grad_B1"});
  addNode(graph, "Identity", "out/dA2", {"dA2"}, {"grad_A2"});
  addNode(graph, "Identity", "out/dB2", {"dB2"}, {"grad_B2"});
  return model;
}

inline onnx::ModelProto
classificationPredictionModel()
{
  auto model = emptyModel("spec294-classification-prediction");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {32, 64});
  addValueInfo(graph, "A1", {2, 64});
  addValueInfo(graph, "B1", {32, 2});
  addValueInfo(graph, "A2", {2, 32});
  addValueInfo(graph, "B2", {10, 2});
  addValueInfo(graph, "logits", {32, 10}, true);
  addFloatInitializer(graph, "alpha_r", {1}, {2.0f});
  {
    const auto w1 = classificationBaseW1();
    const auto w2 = classificationBaseW2();
    auto* base1 = graph->add_initializer();
    base1->set_name("W0_1");
    base1->set_data_type(onnx::TensorProto::FLOAT);
    base1->add_dims(64);
    base1->add_dims(32);
    for (const auto value : w1) base1->add_float_data(value);
    auto* base2 = graph->add_initializer();
    base2->set_name("W0_2");
    base2->set_data_type(onnx::TensorProto::FLOAT);
    base2->add_dims(32);
    base2->add_dims(10);
    for (const auto value : w2) base2->add_float_data(value);
  }
  addNode(graph, "MatMul", "lora/delta1", {"B1", "A1"}, {"delta1"});
  addTranspose(graph, "lora/delta1t", "delta1", "delta1t", {1, 0});
  addNode(graph, "Mul", "lora/scaled1", {"delta1t", "alpha_r"}, {"scaled1"});
  addNode(graph, "Add", "lora/w1", {"W0_1", "scaled1"}, {"W1_eff"});
  addNode(graph, "MatMul", "lora/delta2", {"B2", "A2"}, {"delta2"});
  addTranspose(graph, "lora/delta2t", "delta2", "delta2t", {1, 0});
  addNode(graph, "Mul", "lora/scaled2", {"delta2t", "alpha_r"}, {"scaled2"});
  addNode(graph, "Add", "lora/w2", {"W0_2", "scaled2"}, {"W2_eff"});
  addNode(graph, "MatMul", "fc1", {"X", "W1_eff"}, {"Z1"});
  addNode(graph, "Tanh", "activation", {"Z1"}, {"H"});
  addNode(graph, "MatMul", "fc2", {"H", "W2_eff"}, {"logits"});
  return model;
}

} // namespace ndnsf::di::training_fixture

#endif // NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_MODELS_HPP
