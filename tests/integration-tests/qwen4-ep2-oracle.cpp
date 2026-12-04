#include <onnx/onnx_pb.h>
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr std::size_t LAYERS = 40;
constexpr std::size_t HIDDEN = 64;
constexpr std::size_t INTERMEDIATE = 16;
constexpr std::size_t EXPERTS_PER_RANK = 128;
using ExpertIds = std::array<std::size_t, 8>;
constexpr ExpertIds MIXED_EXPERTS{0, 128, 4, 135, 8, 140, 12, 145};
constexpr ExpertIds RANK_ZERO_EXPERTS{0, 1, 4, 7, 8, 9, 12, 17};

using Hidden = std::array<double, HIDDEN>;
using RankPartials = std::array<Hidden, 2>;

const onnx::TensorProto&
initializer(const onnx::GraphProto& graph, const std::string& name)
{
  for (const auto& tensor : graph.initializer()) {
    if (tensor.name() == name) {
      return tensor;
    }
  }
  throw std::runtime_error("missing initializer " + name);
}

float
bf16At(const std::string& bytes, std::size_t index)
{
  const auto low = static_cast<std::uint8_t>(bytes.at(2 * index));
  const auto high = static_cast<std::uint8_t>(bytes.at(2 * index + 1));
  const std::uint32_t bits = (std::uint32_t{high} << 24) | (std::uint32_t{low} << 16);
  float value = 0;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

RankPartials
expectedPartials(const onnx::GraphProto& graph, const Hidden& input, const ExpertIds& experts)
{
  if (input[0] <= 0) {
    throw std::runtime_error("fixture no longer guarantees the selected experts");
  }
  RankPartials partials{};
  std::array<double, std::tuple_size<ExpertIds>::value> weights{};
  double weightSum = 0;
  for (std::size_t choice = 0; choice < weights.size(); ++choice) {
    // All other scores are zero. These eight scores are strictly positive.
    weights[choice] = std::exp((static_cast<double>(choice) - 7) * input[0]);
    weightSum += weights[choice];
  }
  for (std::size_t choice = 0; choice < experts.size(); ++choice) {
    const auto rank = experts[choice] / EXPERTS_PER_RANK;
    const auto local = experts[choice] % EXPERTS_PER_RANK;
    const auto suffix = std::to_string(rank);
    const auto& gateUp = initializer(graph, "gate" + suffix).raw_data();
    const auto& down = initializer(graph, "down" + suffix).raw_data();
    std::array<double, INTERMEDIATE> activated{};
    for (std::size_t channel = 0; channel < INTERMEDIATE; ++channel) {
      const auto gateRow = (local * 2 * INTERMEDIATE + channel) * HIDDEN;
      const auto upRow = gateRow + INTERMEDIATE * HIDDEN;
      double gate = 0;
      double up = 0;
      for (std::size_t col = 0; col < HIDDEN; ++col) {
        gate += input[col] * bf16At(gateUp, gateRow + col);
        up += input[col] * bf16At(gateUp, upRow + col);
      }
      activated[channel] = gate / (1 + std::exp(-gate)) * up;
    }
    for (std::size_t col = 0; col < HIDDEN; ++col) {
      double output = 0;
      const auto downRow = (local * HIDDEN + col) * INTERMEDIATE;
      for (std::size_t channel = 0; channel < INTERMEDIATE; ++channel) {
        output += activated[channel] * bf16At(down, downRow + channel);
      }
      partials[rank][col] += output * weights[choice] / weightSum;
    }
  }
  return partials;
}

void
checkTensor(const Ort::Value& output, const std::vector<std::int64_t>& shape,
            const double* expected, const std::string& name, double& maxError)
{
  const auto info = output.GetTensorTypeAndShapeInfo();
  if (info.GetShape() != shape || info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
    throw std::runtime_error(name + ": unexpected shape or element type");
  }
  const auto* actual = output.GetTensorData<float>();
  for (std::size_t index = 0; index < info.GetElementCount(); ++index) {
    const auto error = std::abs(actual[index] - expected[index]);
    if (!std::isfinite(error) || error > 2e-7 + 2e-5 * std::abs(expected[index])) {
      throw std::runtime_error(name + " at " + std::to_string(index) +
                               ": absolute error " + std::to_string(error));
    }
    maxError = std::max(maxError, error);
  }
}

void
verifyExpertPrefill(const onnx::ModelProto& original, Ort::Env& env,
                    const Ort::SessionOptions& options)
{
  onnx::ModelProto model;
  model.set_ir_version(original.ir_version());
  *model.mutable_opset_import() = original.opset_import();
  auto& graph = *model.mutable_graph();
  graph.set_name("rank-local-prefill");
  const auto& source = original.graph();
  for (const auto& input : source.input()) {
    if (input.name() == "hidden" || input.name() == "router") {
      auto& port = *graph.add_input();
      port = input;
      if (port.name() == "hidden") {
        port.mutable_type()->mutable_tensor_type()->mutable_shape()->mutable_dim(0)
          ->set_dim_param("seq");
      }
    }
  }
  const auto& type = source.output(0).type();
  for (const std::string name : {"p0_0", "p1_0"}) {
    const auto node = std::find_if(source.node().begin(), source.node().end(),
      [&] (const auto& item) { return item.output_size() == 1 && item.output(0) == name; });
    if (node == source.node().end() || node->op_type() != "MoeExpertPartialBf16Local" ||
        node->input_size() != 5 || node->input(1) != "router" ||
        node->input(0) != (name == "p0_0" ? "hidden" : "h_0")) {
      throw std::runtime_error("missing prefill expert node " + name);
    }
    auto& prefill = *graph.add_node();
    prefill = *node;
    prefill.set_input(0, "hidden");
    for (int index = 2; index < node->input_size(); ++index) {
      auto& weight = *graph.add_initializer();
      weight = initializer(source, node->input(index));
      if (index == 4) weight.set_int64_data(1, 0);
    }
    auto& port = *graph.add_output();
    port.set_name(name);
    *port.mutable_type() = type;
    port.mutable_type()->mutable_tensor_type()->mutable_shape()->mutable_dim(0)
      ->set_dim_param("seq");
  }

  std::array<float, 2 * HIDDEN> inputs{};
  std::array<float, 2 * EXPERTS_PER_RANK * HIDDEN> router{};
  std::array<std::array<double, 2 * HIDDEN>, 2> expected{};
  for (std::size_t choice = 0; choice < MIXED_EXPERTS.size(); ++choice) {
    router[MIXED_EXPERTS[choice] * HIDDEN] = static_cast<float>(choice + 1);
  }
  for (std::size_t token = 0; token < 2; ++token) {
    Hidden row{};
    for (std::size_t col = 0; col < HIDDEN; ++col) {
      inputs[token * HIDDEN + col] = 0.25F * (token + 1) + static_cast<float>(col) / 128;
      row[col] = inputs[token * HIDDEN + col];
    }
    const auto partials = expectedPartials(source, row, MIXED_EXPERTS);
    for (std::size_t rank = 0; rank < 2; ++rank) {
      std::copy(partials[rank].begin(), partials[rank].end(),
                expected[rank].begin() + token * HIDDEN);
    }
  }

  const auto bytes = model.SerializeAsString();
  Ort::Session session(env, bytes.data(), bytes.size(), options);
  const auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  constexpr std::array<std::int64_t, 2> inputShape{2, HIDDEN};
  constexpr std::array<std::int64_t, 2> routerShape{2 * EXPERTS_PER_RANK, HIDDEN};
  Ort::Value values[] = {
    Ort::Value::CreateTensor<float>(memory, inputs.data(), inputs.size(), inputShape.data(), 2),
    Ort::Value::CreateTensor<float>(memory, router.data(), router.size(), routerShape.data(), 2),
  };
  const char* inputNames[] = {"hidden", "router"};
  const char* outputNames[] = {"p0_0", "p1_0"};
  const auto outputs = session.Run(Ort::RunOptions{nullptr}, inputNames, values, 2, outputNames, 2);
  double maxError = 0;
  for (std::size_t rank = 0; rank < 2; ++rank) {
    checkTensor(outputs.at(rank), {2, HIDDEN}, expected[rank].data(), outputNames[rank], maxError);
  }
  std::cout << "2-token local expert prefill, max partial error " << maxError << '\n';
}

void
verifyStep(Ort::Session& session, const onnx::GraphProto& graph,
           const ExpertIds& experts, std::array<float, HIDDEN>& hidden,
           std::array<float, 2 * HIDDEN>& state, std::array<double, 2 * HIDDEN>& referenceState,
           const std::vector<std::string>& names, const std::vector<const char*>& outputs,
           double& maxPartialError, double& maxStateError)
{
  std::array<float, 2 * EXPERTS_PER_RANK * HIDDEN> router{};
  for (std::size_t choice = 0; choice < experts.size(); ++choice) {
    router[experts[choice] * HIDDEN] = static_cast<float>(choice + 1);
  }
  Hidden referenceInput{};
  std::copy(hidden.begin(), hidden.end(), referenceInput.begin());
  const auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  constexpr std::array<std::int64_t, 2> hiddenShape{1, HIDDEN};
  constexpr std::array<std::int64_t, 2> routerShape{2 * EXPERTS_PER_RANK, HIDDEN};
  constexpr std::array<std::int64_t, 2> stateShape{2, HIDDEN};
  Ort::Value inputs[] = {
    Ort::Value::CreateTensor<float>(memory, hidden.data(), hidden.size(), hiddenShape.data(), 2),
    Ort::Value::CreateTensor<float>(memory, router.data(), router.size(), routerShape.data(), 2),
    Ort::Value::CreateTensor<float>(memory, state.data(), state.size(), stateShape.data(), 2),
  };
  const char* inputNames[] = {"hidden", "router", "state_in"};
  const auto result = session.Run(Ort::RunOptions{nullptr}, inputNames, inputs, 3,
                                  outputs.data(), outputs.size());
  if (result.size() != LAYERS * 4 + 2) {
    throw std::runtime_error("missing per-layer observations");
  }
  for (std::size_t layer = 0; layer < LAYERS; ++layer) {
    const auto expected = expectedPartials(graph, referenceInput, experts);
    Hidden merged{};
    for (std::size_t col = 0; col < HIDDEN; ++col) {
      merged[col] = expected[0][col] + expected[1][col];
      referenceState[col] += merged[col];
      referenceState[HIDDEN + col] += merged[col];
      referenceInput[col] = referenceState[col] + referenceState[HIDDEN + col];
    }
    const auto offset = layer * 4;
    for (std::size_t rank = 0; rank < 2; ++rank) {
      const auto active = std::any_of(experts.begin(), experts.end(),
        [rank] (auto expert) { return expert / EXPERTS_PER_RANK == rank; });
      if (active && std::none_of(expected[rank].begin(), expected[rank].end(),
                                 [] (double x) { return std::abs(x) > 2e-7; })) {
        throw std::runtime_error(names[offset + rank] + ": degenerate active rank contribution");
      }
      checkTensor(result[offset + rank], {1, HIDDEN}, expected[rank].data(),
                  names[offset + rank], maxPartialError);
      const auto* actual = result[offset + rank].GetTensorData<float>();
      if (!active && std::any_of(actual, actual + HIDDEN, [] (float x) { return x != 0; })) {
        throw std::runtime_error(names[offset + rank] + ": inactive rank contributed");
      }
    }
    checkTensor(result[offset + 2], {1, HIDDEN}, merged.data(), names[offset + 2],
                maxPartialError);
    checkTensor(result[offset + 3], {2, HIDDEN}, referenceState.data(), names[offset + 3],
                maxStateError);
    if (layer + 1 == LAYERS) {
      checkTensor(result[LAYERS * 4], {1, HIDDEN}, merged.data(), "partial", maxPartialError);
      checkTensor(result.back(), {2, HIDDEN}, referenceState.data(), "state_out", maxStateError);
    }
  }
  std::copy_n(result.back().GetTensorData<float>(), state.size(), state.begin());
}

enum class ToyLayer
{
  GDN,
  QSA,
  PLE
};

void
verifyToyReplay(const char* modelPath, Ort::Env& env, const Ort::SessionOptions& options,
                ToyLayer kind)
{
  const bool usesQsa = kind == ToyLayer::QSA;
  const bool usesPle = kind == ToyLayer::PLE;
  const std::string layer = usesQsa ? "QSA" : usesPle ? "PLE" : "GDN";
  onnx::ModelProto model;
  std::ifstream file(modelPath, std::ios::binary);
  if (!model.ParseFromIstream(&file)) {
    throw std::runtime_error("cannot parse the " + layer + " generation fixture");
  }
  auto& graph = *model.mutable_graph();
  std::vector<onnx::ValueInfoProto> partials;
  for (const auto& value : graph.value_info()) {
    if (value.name() == "partial0" || value.name() == "partial1")
      partials.push_back(value);
  }
  if (partials.size() != 2) throw std::runtime_error("missing " + layer + " expert outputs");
  for (const auto& value : partials) *graph.add_output() = value;

  auto inputs = usesQsa
    ? std::vector<const char*>{"input_ids", "l3_ck.r0", "l3_cv.r0", "qsa.raw_past.r0",
                               "l3_ck.r1", "l3_cv.r1", "qsa.raw_past.r1"}
    : std::vector<const char*>{"input_ids", "l0_gcs.r0", "l0_grs.r0", "l0_gcs.r1", "l0_grs.r1"};
  auto outputs = usesQsa
    ? std::vector<const char*>{"l3_ck.r0.next", "l3_cv.r0.next", "qsa.raw_next.r0",
                               "l3_ck.r1.next", "l3_cv.r1.next", "qsa.raw_next.r1",
                               "logits", "partial0", "partial1"}
    : std::vector<const char*>{"l0_gcs.r0.next", "l0_grs.r0.next", "l0_gcs.r1.next",
                               "l0_grs.r1.next", "logits", "partial0", "partial1"};
  if (usesPle) {
    inputs = {"input_ids", "ple.recent.r0", "ple.conv.r0", "l0_gcs.r0", "l0_grs.r0",
                           "ple.recent.r1", "ple.conv.r1", "l0_gcs.r1", "l0_grs.r1"};
    outputs = {"ple.recent.r0.next", "ple.conv.r0.next", "l0_gcs.r0.next", "l0_grs.r0.next",
               "ple.recent.r1.next", "ple.conv.r1.next", "l0_gcs.r1.next", "l0_grs.r1.next",
               "logits", "partial0", "partial1"};
  }
  const auto stateCount = inputs.size() - 1;
  constexpr std::array<std::int64_t, 2> GDN_STATE_WIDTHS{192, 128};
  const auto bytes = model.SerializeAsString();
  Ort::Session session(env, bytes.data(), bytes.size(), options);
  const auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  using Values = std::vector<Ort::Value>;
  const auto run = [&] (std::vector<std::int64_t> tokens, const Values* previous = nullptr) {
    const std::array<std::int64_t, 2> inputShape{1, static_cast<std::int64_t>(tokens.size())};
    std::vector<std::vector<float>> state(stateCount);
    std::array<std::array<std::int64_t, 2>, 2> recentTokens{{{255, 255}, {255, 255}}};
    std::vector<std::vector<std::int64_t>> successors;
    Values feed;
    // ORT permits zero-length tensors and requires a non-null host buffer.
    float emptyState = 0;
    feed.push_back(Ort::Value::CreateTensor<std::int64_t>(
      memory, tokens.data(), tokens.size(), inputShape.data(), inputShape.size()));
    for (std::size_t index = 0; index < state.size(); ++index) {
      if (usesPle && index % 4 == 0) {
        constexpr std::int64_t RECENT = 2;
        auto& recent = recentTokens[index / 4];
        if (previous != nullptr) {
          const auto& source = previous->at(index);
          if (source.GetTensorTypeAndShapeInfo().GetShape() != std::vector<std::int64_t>{RECENT})
            throw std::runtime_error("PLE recent-token predecessor shape differs");
          std::copy_n(source.GetTensorData<std::int64_t>(), RECENT, recent.begin());
        }
        feed.push_back(Ort::Value::CreateTensor<std::int64_t>(
          memory, recent.data(), recent.size(), &RECENT, 1));
        successors.push_back({RECENT});
        continue;
      }
      const auto past = !usesQsa || previous == nullptr ? 0 :
        previous->at(index).GetTensorTypeAndShapeInfo().GetShape().at(0);
      constexpr std::int64_t PLE_CONV_WIDTH = 4 * HIDDEN * 9;
      const auto width = usesPle && index % 4 == 1 ? PLE_CONV_WIDTH :
                         GDN_STATE_WIDTHS[index % GDN_STATE_WIDTHS.size()];
      const auto shape = usesQsa ? std::vector<std::int64_t>{past, 8} :
        std::vector<std::int64_t>{width};
      auto& values = state[index];
      values.resize(usesQsa ? past * 8 : shape.front(), 0);
      if (previous != nullptr) {
        const auto& source = previous->at(index);
        if (source.GetTensorTypeAndShapeInfo().GetShape() != shape)
          throw std::runtime_error(layer + " predecessor state has the wrong shape");
        std::copy_n(source.GetTensorData<float>(), values.size(), values.begin());
      }
      feed.push_back(Ort::Value::CreateTensor<float>(
        memory, values.empty() ? &emptyState : values.data(), values.size(),
        shape.data(), shape.size()));
      successors.push_back(usesQsa ? std::vector<std::int64_t>{past + inputShape[1], 8} : shape);
    }
    auto results = session.Run(Ort::RunOptions{nullptr}, inputs.data(), feed.data(), feed.size(),
                               outputs.data(), outputs.size());
    for (std::size_t index = 0; index < state.size(); ++index) {
      if (results[index].GetTensorTypeAndShapeInfo().GetShape() != successors[index])
        throw std::runtime_error(layer + " successor state has the wrong shape");
    }
    if (results[stateCount].GetTensorTypeAndShapeInfo().GetShape() !=
        std::vector<std::int64_t>{inputShape[1], 256})
      throw std::runtime_error(layer + " logits have the wrong shape");
    for (std::size_t rank = 0; rank < 2; ++rank) {
      const auto& result = results[stateCount + 1 + rank];
      if (result.GetTensorTypeAndShapeInfo().GetShape() !=
          std::vector<std::int64_t>{inputShape[1], HIDDEN})
        throw std::runtime_error(layer + " partial has the wrong shape");
      const auto* values = result.GetTensorData<float>();
      for (std::size_t row = 0; row < tokens.size(); ++row) {
        const auto* begin = values + row * HIDDEN;
        if (std::none_of(begin, begin + HIDDEN, [] (float x) { return std::abs(x) > 1e-9F; }))
          throw std::runtime_error(layer + " graph has a degenerate expert contribution");
      }
    }
    return results;
  };
  const auto first = run({5, 7});
  const auto appended = run({8, 9}, &first);
  const auto reset = run({8, 9});
  const auto replay = run({5, 7, 8, 9});
  const auto* appendedLogits = appended[stateCount].GetTensorData<float>();
  const auto* resetLogits = reset[stateCount].GetTensorData<float>();
  if (std::equal(appendedLogits, appendedLogits + 2 * 256, resetLogits))
    throw std::runtime_error(layer + " fixture logits do not depend on predecessor state");
  double maxError = 0;
  const auto compare = [&] (const Ort::Value& actual, const Ort::Value& expected,
                             std::size_t offset = 0) {
    const auto extent = actual.GetTensorTypeAndShapeInfo().GetElementCount();
    if (extent + offset > expected.GetTensorTypeAndShapeInfo().GetElementCount())
      throw std::runtime_error(layer + " replay reference is incomplete");
    const auto* reference = expected.GetTensorData<float>() + offset;
    const std::vector<double> copied(reference, reference + extent);
    checkTensor(actual, actual.GetTensorTypeAndShapeInfo().GetShape(), copied.data(),
                layer + " replay", maxError);
  };
  for (std::size_t index = 0; index < stateCount; ++index) {
    if (usesPle && index % 4 == 0) {
      const auto* recent = appended[index].GetTensorData<std::int64_t>();
      const auto* replayRecent = replay[index].GetTensorData<std::int64_t>();
      const auto* firstRecent = first[index].GetTensorData<std::int64_t>();
      if (!std::equal(recent, recent + 2, replayRecent) ||
          firstRecent[0] != 5 || firstRecent[1] != 7 || recent[0] != 8 || recent[1] != 9)
        throw std::runtime_error("PLE token state differs from prompt history");
      continue;
    }
    compare(appended[index], replay[index]);
    if (index < stateCount / 2) compare(appended[index], appended[index + stateCount / 2]);
  }
  compare(first[stateCount], replay[stateCount]);
  compare(appended[stateCount], replay[stateCount], 2 * 256);
  for (std::size_t index = stateCount + 1; index < outputs.size(); ++index) {
    compare(first[index], replay[index]);
    compare(appended[index], replay[index], 2 * HIDDEN);
  }
  std::cout << layer << " logits, both partials and both rank states: 2-token prefill, "
               "2-token append, max replay error " << maxError << '\n';
  constexpr std::array<std::array<std::int64_t, 2>, 2> prompts{{{5, 7}, {8, 9}}};
  constexpr std::array<std::array<std::int64_t, 3>, 2> GDN_TOKENS{
    {{247, 234, 108}, {56, 169, 114}}};
  constexpr std::array<std::array<std::int64_t, 3>, 2> QSA_TOKENS{
    {{247, 234, 108}, {56, 239, 11}}};
  constexpr std::array<std::array<std::int64_t, 3>, 2> PLE_TOKENS{
    {{98, 250, 92}, {177, 44, 191}}};
  const auto& expectedTokens = usesQsa ? QSA_TOKENS : usesPle ? PLE_TOKENS : GDN_TOKENS;
  std::vector<std::int64_t> history;
  for (std::size_t turn = 0; turn < prompts.size(); ++turn) {
    history.insert(history.end(), prompts[turn].begin(), prompts[turn].end());
    std::vector<std::int64_t> emitted;
    for (const auto expected : expectedTokens[turn]) {
      const auto replay = run(history);
      const auto* lastLogits = replay[stateCount].GetTensorData<float>() + (history.size() - 1) * 256;
      const auto token = std::max_element(lastLogits, lastLogits + 256) - lastLogits;
      if (token != expected)
        throw std::runtime_error(layer + " full replay differs from the frozen greedy tokens");
      history.push_back(token);
      emitted.push_back(token);
    }
    std::cout << layer << " full-history token reference, turn " << turn + 1 << ':';
    for (const auto token : emitted) std::cout << ' ' << token;
    std::cout << '\n';
  }
}

void
verifyFinalMixer(Ort::Env& env, const Ort::SessionOptions& options)
{
  onnx::ModelProto model;
  model.set_ir_version(8);
  model.add_opset_import()->set_version(17);
  auto& custom = *model.add_opset_import();
  custom.set_domain("ndnsf.qwen4");
  custom.set_version(1);
  auto& graph = *model.mutable_graph();
  graph.set_name("qwen4-final-mixer-and-vocabulary");
  const auto addFloat = [&](const char* name, std::initializer_list<std::int64_t> dims,
                            std::initializer_list<float> values) {
    auto& tensor = *graph.add_initializer();
    tensor.set_name(name);
    tensor.set_data_type(onnx::TensorProto::FLOAT);
    for (auto dim : dims) tensor.add_dims(dim);
    for (auto value : values) tensor.add_float_data(value);
  };
  addFloat("norm", {8}, {0.25F, 0, 0, -0.25F, 0, 0, 0, 0});
  addFloat("down", {1, 8}, {1, 0, 0, 0, 0, 0, 0, 0});
  addFloat("up", {8, 1}, {1, -1, 2, -2, 1, -1, 2, -2});
  addFloat("unused-injection", {0}, {});
  addFloat("lm-head", {2, 3}, {1, 2, 0, 0, -1, 3});
  auto& config = *graph.add_initializer();
  config.set_name("config");
  config.set_data_type(onnx::TensorProto::INT64);
  config.add_dims(5);
  for (int setting : {5, 0, 4, 2, 1}) config.add_int64_data(setting);
  const auto setPort = [](onnx::ValueInfoProto& port, const char* name,
                          std::initializer_list<std::int64_t> dims) {
    port.set_name(name);
    auto& type = *port.mutable_type()->mutable_tensor_type();
    type.set_elem_type(onnx::TensorProto::FLOAT);
    type.mutable_shape()->add_dim()->set_dim_param("tokens");
    for (auto dim : dims) type.mutable_shape()->add_dim()->set_dim_value(dim);
  };
  setPort(*graph.add_input(), "hidden", {4, 2});
  setPort(*graph.add_output(), "logits", {3});
  auto& mix = *graph.add_node();
  mix.set_domain("ndnsf.qwen4");
  mix.set_op_type("HcMix");
  for (const auto* name : {"hidden", "norm", "down", "up", "unused-injection",
                           "unused-injection", "config"}) mix.add_input(name);
  mix.add_output("mixed");
  auto& project = *graph.add_node();
  project.set_op_type("MatMul");
  project.add_input("mixed");
  project.add_input("lm-head");
  project.add_output("logits");

  const auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  const char* inputNames[]{"hidden"};
  const char* outputNames[]{"logits"};
  std::array<float, 16> hidden{1, 2, -4, 1, 2, -1, 1, 4, 2, 1, 3, -2, 2, 5, -2, 1};
  constexpr std::array<double, 8> NORM{1.25, 1, 1, 0.75, 1, 1, 1, 1};
  constexpr std::array<double, 8> UP{1, -1, 2, -2, 1, -1, 2, -2};
  const auto sigmoid = [](double x) { return 1 / (1 + std::exp(-x)); };
  std::array<double, 6> expected{};
  for (std::size_t token = 0; token < 2; ++token) {
    std::array<double, 8> normed{};
    for (std::size_t i = 0; i < 8; i += 2) {
      const double x = hidden[token * 8 + i];
      const double y = hidden[token * 8 + i + 1];
      const auto rms = std::sqrt((x * x + y * y) / 2 + 1e-6);
      normed[i] = NORM[i] * x / rms;
      normed[i + 1] = NORM[i + 1] * y / rms;
    }
    std::array<double, 2> mixed{};
    const auto down = normed[0] / 4;
    for (std::size_t i = 0; i < 8; ++i) {
      mixed[i % 2] += normed[i] * sigmoid(down * sigmoid(down) * UP[i]) / 4;
    }
    expected[token * 3] = mixed[0];
    expected[token * 3 + 1] = 2 * mixed[0] - mixed[1];
    expected[token * 3 + 2] = 3 * mixed[1];
  }
  const auto run = [&](Ort::Session& session, std::int64_t tokens, std::size_t offset) {
    const std::int64_t shape[]{tokens, 4, 2};
    auto feed = Ort::Value::CreateTensor<float>(memory, hidden.data() + offset, tokens * 8,
                                                shape, std::size(shape));
    return session.Run(Ort::RunOptions{nullptr}, inputNames, &feed, 1, outputNames, 1);
  };
  const auto serial = model.SerializeAsString();
  Ort::Session session(env, serial.data(), serial.size(), options);
  double maxError = 0;
  checkTensor(run(session, 2, 0).front(), {2, 3}, expected.data(), "final logits", maxError);
  checkTensor(run(session, 1, 8).front(), {1, 3}, expected.data() + 3, "final logits", maxError);

  graph.mutable_node(0)->add_output("injection");
  setPort(*graph.add_output(), "injection", {4});
  const auto invalid = model.SerializeAsString();
  Ort::Session invalidSession(env, invalid.data(), invalid.size(), options);
  try {
    (void)run(invalidSession, 2, 0);
    throw std::runtime_error("final mixer admitted an unexpected injection output");
  }
  catch (const Ort::Exception& error) {
    if (std::string(error.what()).find("output count differs from the injection mode") ==
        std::string::npos) throw;
  }
  std::cout << "one-output final mixer, two token lengths, max logits error " << maxError << '\n';
}

void
verifyQsaAppend(Ort::Env& env, const Ort::SessionOptions& options)
{
  onnx::ModelProto model;
  model.set_ir_version(8);
  model.add_opset_import()->set_version(17);
  auto& custom = *model.add_opset_import();
  custom.set_domain("ndnsf.qwen4");
  custom.set_version(1);
  auto& graph = *model.mutable_graph();
  graph.set_name("qwen4-append-partial-rope");
  const auto tensor = [&] (const char* name, std::initializer_list<std::int64_t> shape,
                            const auto& values, int dtype) {
    auto& input = *graph.add_initializer();
    input.set_name(name);
    input.set_data_type(dtype);
    for (const auto dim : shape) input.add_dims(dim);
    input.set_raw_data(values.data(), values.size() * sizeof(values.front()));
  };
  const auto floats = [&] (const char* name, std::initializer_list<std::int64_t> shape,
                            const std::vector<float>& values) {
    tensor(name, shape, values, onnx::TensorProto::FLOAT);
  };
  const auto ints = [&] (const char* name, std::initializer_list<std::int64_t> shape,
                          const std::vector<std::int64_t>& values) {
    tensor(name, shape, values, onnx::TensorProto::INT64);
  };
  const std::vector<float> identity{1, 0, 0, 0, 0, 1, 0, 0,
                                    0, 0, 1, 0, 0, 0, 0, 1};
  auto indexer = identity;
  indexer.insert(indexer.end(), identity.begin(), identity.end());
  floats("hidden", {2, 4}, {1, 0, 2, 0, 0, -1, 3, 0});
  floats("indexer", {8, 4}, indexer);
  floats("identity", {4, 4}, identity);
  floats("norm", {4}, {0, 0, 0, 0});
  floats("qkCos", {2, 2}, {0, 0, 0, 0});
  floats("qkSin", {2, 2}, {1, 1, 1, 1});
  floats("fullCos", {6, 2}, {1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0});
  floats("fullSin", {6, 2}, {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1});
  floats("rawPast", {4, 4}, {0, 1, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0});
  floats("keys", {4, 4}, std::vector<float>(16, 0));
  floats("values", {4, 4}, {1, 0, 0, 0, 3, 0, 0, 0, 7, 0, 0, 0, 9, 0, 0, 0});
  floats("queryGate", {8, 4}, std::vector<float>(32, 0));
  ints("projectConfig", {5}, {5, 4, 1, 1, 4});
  ints("maskConfig", {5}, {1, 4, 0, 2, 1});
  const auto node = [&] (const char* operation, std::initializer_list<const char*> inputs,
                          std::initializer_list<const char*> outputs, bool custom = true) {
    auto& item = *graph.add_node();
    item.set_op_type(operation);
    if (custom) item.set_domain("ndnsf.qwen4");
    for (const auto* input : inputs) item.add_input(input);
    for (const auto* output : outputs) item.add_output(output);
    return &item;
  };
  node("QsaProject", {"hidden", "indexer", "norm", "norm", "qkCos", "qkSin", "projectConfig"},
       {"query", "rawNew"});
  auto& axis = *node("Concat", {"rawPast", "rawNew"}, {"rawNext"}, false)->add_attribute();
  axis.set_name("axis");
  axis.set_type(onnx::AttributeProto::INT);
  axis.set_i(0);
  node("QsaSelectRopeMask", {"query", "rawNext", "norm", "fullCos", "fullSin", "maskConfig"},
       {"mask"});
  node("Attention", {"hidden", "queryGate", "identity", "identity", "identity", "norm", "norm",
                     "qkCos", "qkSin", "keys", "values", "mask", "projectConfig"},
       {"out", "keysNext", "valuesNext"});
  const auto output = [&] (const char* name, std::initializer_list<std::int64_t> shape,
                            int dtype = onnx::TensorProto::FLOAT) {
    auto& value = *graph.add_output();
    value.set_name(name);
    auto& type = *value.mutable_type()->mutable_tensor_type();
    type.set_elem_type(dtype);
    for (const auto dim : shape) type.mutable_shape()->add_dim()->set_dim_value(dim);
  };
  output("query", {2, 1, 4});
  output("rawNext", {6, 4});
  output("mask", {2, 6}, onnx::TensorProto::INT64);
  output("out", {2, 4});
  output("keysNext", {6, 4});
  output("valuesNext", {6, 4});
  const auto serial = model.SerializeAsString();
  Ort::Session session(env, serial.data(), serial.size(), options);
  const char* names[]{"query", "rawNext", "mask", "out", "keysNext", "valuesNext"};
  const auto results = session.Run(Ort::RunOptions{nullptr}, nullptr, nullptr, 0,
                                   names, std::size(names));
  const auto firstScale = 1.0 / std::sqrt(5.0 / 4.0 + 1e-6);
  const auto secondScale = 1.0 / std::sqrt(10.0 / 4.0 + 1e-6);
  const std::array<double, 8> query{0, firstScale, 2 * firstScale, 0,
                                     secondScale, 0, 3 * secondScale, 0};
  const std::array<double, 24> raw{
    0, 1, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 2, 0, 0, -1, 3, 0};
  const std::array<std::int64_t, 12> mask{1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 1};
  const std::array<double, 8> out{5.0 / 6.0, 0, 1.0 / 3.0, 0, 0.25, -0.25, 1.25, 0};
  std::array<double, 24> keys{};
  std::copy(query.begin(), query.end(), keys.begin() + 16);
  const std::array<double, 24> values{
    1, 0, 0, 0, 3, 0, 0, 0, 7, 0, 0, 0, 9, 0, 0, 0, 1, 0, 2, 0, 0, -1, 3, 0};
  double maxError = 0;
  checkTensor(results[0], {2, 1, 4}, query.data(), "QSA query", maxError);
  checkTensor(results[1], {6, 4}, raw.data(), "QSA raw history", maxError);
  if (results[2].GetTensorTypeAndShapeInfo().GetShape() != std::vector<std::int64_t>{2, 6} ||
      !std::equal(mask.begin(), mask.end(), results[2].GetTensorData<std::int64_t>())) {
    throw std::runtime_error("unexpected QSA append mask");
  }
  checkTensor(results[3], {2, 4}, out.data(), "masked attention", maxError);
  checkTensor(results[4], {6, 4}, keys.data(), "rotated KV keys", maxError);
  checkTensor(results[5], {6, 4}, values.data(), "KV values", maxError);
  std::cout << "QSA projection, append mask and attention: 4 cached + 2 new tokens, "
               "max error " << maxError << '\n';
}

void
verify(const char* modelPath, const char* libraryPath, const char* gdnPath, const char* qsaPath,
       const char* plePath)
{
  onnx::ModelProto model;
  std::ifstream file(modelPath, std::ios::binary);
  if (!model.ParseFromIstream(&file) || model.graph().output_size() != 2) {
    throw std::runtime_error("cannot parse the forty-layer EP2 fixture");
  }
  auto& graph = *model.mutable_graph();
  if (graph.output(0).name() != "partial" || graph.output(1).name() != "state_out") {
    throw std::runtime_error("unexpected forty-layer EP2 fixture outputs");
  }
  const auto partialType = graph.output(0).type();
  const auto stateType = graph.output(1).type();
  std::size_t rankConfigs = 0;
  for (auto& tensor : *graph.mutable_initializer()) {
    if (tensor.name() == "cfg0" || tensor.name() == "cfg1") {
      const auto begin = tensor.name() == "cfg0" ? 0 : 128;
      const std::array<std::int64_t, 10> expected{10, 1, 64, 16, 128, 1,
                                                 begin, begin, begin + 128, 256};
      if (tensor.data_type() != onnx::TensorProto::INT64 || tensor.dims_size() != 1 ||
          tensor.dims(0) != 10 || !tensor.raw_data().empty() ||
          tensor.int64_data_size() != 10 ||
          !std::equal(expected.begin(), expected.end(), tensor.int64_data().begin())) {
        throw std::runtime_error("unexpected expert geometry in " + tensor.name());
      }
      tensor.set_int64_data(5, MIXED_EXPERTS.size());
      ++rankConfigs;
    }
  }
  if (rankConfigs != 2) {
    throw std::runtime_error("missing rank-local expert configurations");
  }

  std::vector<std::string> names;
  for (std::size_t layer = 0; layer < LAYERS; ++layer) {
    const auto index = std::to_string(layer);
    for (const auto& name : {"p0_" + index, "p1_" + index, "part_" + index,
                             "s_" + std::to_string(layer + 1)}) {
      auto& output = *graph.add_output();
      output.set_name(name);
      *output.mutable_type() = name.front() == 's' ? stateType : partialType;
      names.push_back(name);
    }
  }
  names.insert(names.end(), {"partial", "state_out"});
  std::vector<const char*> outputs;
  for (const auto& name : names) {
    outputs.push_back(name.c_str());
  }

  std::array<float, HIDDEN> hidden{};
  std::array<float, 2 * HIDDEN> state{};
  for (std::size_t col = 0; col < HIDDEN; ++col) {
    hidden[col] = 0.25F + static_cast<float>(col) / 128;
    state[col] = hidden[col];
    state[HIDDEN + col] = hidden[HIDDEN - col - 1] / 2;
  }
  std::array<double, 2 * HIDDEN> referenceState{};
  std::copy(state.begin(), state.end(), referenceState.begin());

  Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "qwen4-ep2-oracle");
  Ort::SessionOptions options;
  options.SetIntraOpNumThreads(1);
  options.RegisterCustomOpsLibrary(libraryPath);
  const auto bytes = model.SerializeAsString();
  Ort::Session session(env, bytes.data(), bytes.size(), options);
  double maxPartialError = 0;
  double maxStateError = 0;
  verifyStep(session, graph, MIXED_EXPERTS, hidden, state, referenceState, names, outputs,
             maxPartialError, maxStateError);
  std::reverse(hidden.begin(), hidden.end());
  verifyStep(session, graph, RANK_ZERO_EXPERTS, hidden, state, referenceState, names, outputs,
             maxPartialError, maxStateError);
  std::cout << "2 steps, 40 layers per step, 324 tensors, max partial error " << maxPartialError
            << ", max state error " << maxStateError << '\n';
  verifyExpertPrefill(model, env, options);
  verifyFinalMixer(env, options);
  verifyQsaAppend(env, options);
  if (gdnPath != nullptr) verifyToyReplay(gdnPath, env, options, ToyLayer::GDN);
  if (qsaPath != nullptr) verifyToyReplay(qsaPath, env, options, ToyLayer::QSA);
  if (plePath != nullptr) verifyToyReplay(plePath, env, options, ToyLayer::PLE);
}

} // namespace

int
main(int argc, char** argv)
{
  if (argc < 3 || argc > 6) {
    std::cerr << "Usage: qwen4-ep2-oracle MODEL.onnx CUSTOM_OPS.so "
                 "[GDN_FIXTURE.onnx [QSA_FIXTURE.onnx [PLE_FIXTURE.onnx]]]\n";
    return 2;
  }
  try {
    verify(argv[1], argv[2], argc >= 4 ? argv[3] : nullptr, argc >= 5 ? argv[4] : nullptr,
           argc == 6 ? argv[5] : nullptr);
  }
  catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
