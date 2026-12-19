// The offline exporter supplies the small, deterministic two-layer fixture.
// Run explicitly with NDNSF_TEST_HYBRID_TOY pointing to its --toy output.
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeQwenPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalRolePreparer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"

#include <boost/test/unit_test.hpp>
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <numeric>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
namespace qwen = ndnsf::di::qwen;
using Values = std::map<std::string, Ort::Value>;

struct Toy
{
  Toy()
  {
    const auto* path = std::getenv("NDNSF_TEST_HYBRID_TOY");
    if (!path || !fs::path(path).is_absolute())
      throw std::invalid_argument("generate the fixture with prepare-qwen-hybrid-int4.py --toy");
    const auto source = fs::canonical(path);
    for (const auto* file : {"model.onnx", "model.onnx.data"}) {
      if (fs::canonical(source / file) != source / file ||
          !fs::is_regular_file(source / file) || fs::file_size(source / file) > (2U << 20))
        throw std::invalid_argument("invalid hybrid toy input");
    }
    auto temp = (fs::temp_directory_path() / "hybrid-toy-XXXXXX").string();
    if (!mkdtemp(temp.data())) throw std::runtime_error("cannot create hybrid test directory");
    root = temp;
    std::ifstream stream(source / "model.onnx", std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(stream), {});
    fs::copy_file(source / "model.onnx.data", root / "model.onnx.data");
    options.SetIntraOpNumThreads(1);
    options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_DISABLE_ALL);
  }

  ~Toy()
  {
    std::error_code ec;
    fs::remove_all(root, ec);
  }

  fs::path root;
  std::vector<std::uint8_t> bytes;
  Ort::Env env{ORT_LOGGING_LEVEL_ERROR, "hybrid-toy"};
  Ort::SessionOptions options;
};

Ort::Value
tokens(std::size_t n, std::int64_t first, bool mask = false)
{
  Ort::AllocatorWithDefaultOptions allocator;
  const std::int64_t dims[]{1, static_cast<std::int64_t>(n)};
  auto value = Ort::Value::CreateTensor<std::int64_t>(allocator, dims, 2);
  auto data = value.GetTensorMutableData<std::int64_t>();
  for (std::size_t i = 0; i < n; ++i)
    data[i] = mask ? 1 : first + i;
  return value;
}

void
execute(Ort::Session& session, Values& values)
{
  Ort::AllocatorWithDefaultOptions allocator;
  std::vector<std::string> inputs, outputs;
  std::vector<Ort::Value> args;
  std::vector<const char*> in, out;
  for (std::size_t i = 0; i < session.GetInputCount(); ++i) {
    const std::string name(session.GetInputNameAllocated(i, allocator).get());
    if (!values.count(name) && name.find("past_key_values.") == 0) {
      auto shape = session.GetInputTypeInfo(i).GetTensorTypeAndShapeInfo().GetShape();
      for (auto& dim : shape)
        if (dim < 0) dim = 0;
      auto zero = Ort::Value::CreateTensor<float>(allocator, shape.data(), shape.size());
      std::fill_n(zero.GetTensorMutableData<float>(),
                  zero.GetTensorTypeAndShapeInfo().GetElementCount(), 0.f);
      values.emplace(name, std::move(zero));
    }
    if (!values.count(name)) throw std::runtime_error("missing entry input " + name);
    inputs.push_back(name);
    args.push_back(std::move(values.at(name)));
  }
  for (std::size_t i = 0; i < session.GetOutputCount(); ++i)
    outputs.emplace_back(session.GetOutputNameAllocated(i, allocator).get());
  for (const auto& name : inputs) in.push_back(name.c_str());
  for (const auto& name : outputs) out.push_back(name.c_str());
  auto result = session.Run(Ort::RunOptions{nullptr}, in.data(), args.data(), in.size(),
                            out.data(), out.size());
  for (std::size_t i = 0; i < args.size(); ++i)
    values.at(inputs[i]) = std::move(args[i]);
  for (std::size_t i = 0; i < result.size(); ++i)
    values.insert_or_assign(outputs[i], std::move(result[i]));
}

void
checkRange(const Ort::Value& reference, const Ort::Value& actual, std::size_t first = 0,
           std::size_t offset = 0, std::size_t count = 0)
{
  const auto n = actual.GetTensorTypeAndShapeInfo().GetElementCount();
  if (!count) count = n;
  BOOST_REQUIRE_GT(count, 0U);
  BOOST_REQUIRE_LE(offset + count, n);
  BOOST_REQUIRE_LE(first + count, reference.GetTensorTypeAndShapeInfo().GetElementCount());
  const auto* a = actual.GetTensorData<float>() + offset;
  const auto* b = reference.GetTensorData<float>() + first;
  double largest = 0;
  for (std::size_t j = 0; j < count; ++j) {
    if (!std::isfinite(a[j]) || !std::isfinite(b[j]))
      throw std::runtime_error("nonfinite hybrid result");
    largest = std::max(largest, std::abs(double(a[j]) - b[j]) / (1 + std::abs(double(b[j]))));
  }
  BOOST_CHECK_SMALL(largest, 3e-5);
}

void
beginStep(Values& values, std::size_t position, std::size_t length)
{
  Values next;
  for (auto& [name, value] : values)
    if (name.find("present.") == 0)
      next.emplace("past_key_values." + name.substr(8), std::move(value));
  next.emplace("input_ids", tokens(length, 5 + position));
  next.emplace("attention_mask", tokens(position + length, 1, true));
  next.emplace("position_ids", tokens(length, position));
  values = std::move(next);
}


// Expose each reduction operand to the fixture, leaving the sealed files unchanged.
void
exposeProjections(onnx::GraphProto& graph)
{
  for (const auto& node : graph.node()) {
    if (node.op_type() != "MatMulNBits" ||
        (node.name().find("o_proj/") == std::string::npos &&
         node.name().find("down_proj/") == std::string::npos &&
         node.name().find("lm_head/") == std::string::npos))
      continue;
    auto* port = graph.add_output();
    port->set_name(node.input(0));
    auto* tensor = port->mutable_type()->mutable_tensor_type();
    tensor->set_elem_type(onnx::TensorProto::FLOAT);
    auto* dims = tensor->mutable_shape();
    dims->add_dim()->set_dim_value(1);
    dims->add_dim()->set_dim_param("sequence");
    for (const auto& item : node.attribute())
      if (item.name() == "K") dims->add_dim()->set_dim_value(item.i());
  }
}

// Use original row strides and the actual local operand. Neither rank slicing nor
// the ORT quantized matmul participates in this double-precision reference.
struct Projection
{
  std::string operand;
  std::size_t width = 0;
  std::size_t rows = 0;
  std::vector<std::uint8_t> packed;
  std::vector<float> scales;

  std::vector<double>
  compute(const Values& values, std::size_t first) const
  {
    const auto& x = values.at(operand);
    const auto info = x.GetTensorTypeAndShapeInfo();
    const std::size_t k = info.GetShape().back();
    BOOST_REQUIRE_GT(k, 0U);
    BOOST_REQUIRE_LE(first + k, width);
    const auto length = info.GetElementCount() / k;
    const auto* input = x.GetTensorData<float>();
    std::vector<double> result(length * rows);
    for (std::size_t t = 0; t < length; ++t) {
      for (std::size_t r = 0; r < rows; ++r) {
        double dot = 0;
        for (std::size_t j = 0; j < k; ++j) {
          const auto i = r * width + first + j;
          const auto q = (packed[i / 2] >> (4 * (i % 2))) & 15;
          dot += double(input[t * k + j]) * (q - 8) * scales[i / 128];
        }
        result[t * rows + r] = dot;
      }
    }
    return result;
  }
};

std::map<std::string, Projection>
readProjections(const onnx::GraphProto& graph, const fs::path& dataPath)
{
  std::ifstream source(dataPath, std::ios::binary);
  std::map<std::string, Projection> result;
  for (const auto& node : graph.node()) {
    if (node.op_type() != "MatMulNBits") continue;
    auto& p = result[node.output(0)];
    p.operand = node.input(0);
    for (const auto& tensor : graph.initializer()) {
      if (tensor.name() != node.input(1) && tensor.name() != node.input(2)) continue;
      std::uint64_t offset = 0, size = 0;
      for (const auto& kv : tensor.external_data()) {
        if (kv.key() == "offset") offset = std::stoull(kv.value());
        if (kv.key() == "length") size = std::stoull(kv.value());
      }
      BOOST_REQUIRE_LE(size, 2U << 20);
      source.seekg(offset);
      if (tensor.name() == node.input(1)) {
        p.rows = tensor.dims(0);
        p.width = tensor.dims(1) * 128;
        p.packed.resize(size);
        BOOST_REQUIRE(source.read(reinterpret_cast<char*>(p.packed.data()), size));
      }
      else {
        BOOST_REQUIRE_EQUAL(size % sizeof(float), 0U);
        p.scales.resize(size / sizeof(float));
        BOOST_REQUIRE(source.read(reinterpret_cast<char*>(p.scales.data()), size));
      }
    }
    BOOST_REQUIRE_EQUAL(p.packed.size() * 2, p.width * p.rows);
    BOOST_REQUIRE_EQUAL(p.scales.size() * 128, p.width * p.rows);
  }
  return result;
}

bool
matches(const std::vector<double>& reference, const Ort::Value& output)
{
  if (output.GetTensorTypeAndShapeInfo().GetElementCount() != reference.size()) return false;
  const auto* actual = output.GetTensorData<float>();
  for (std::size_t i = 0; i < reference.size(); ++i) {
    if (!(std::abs(reference[i] - actual[i]) <= 3e-5 * (1 + std::abs(reference[i]))))
      return false;
  }
  return true;
}


// Check state updates independently of the uncut and rank ORT kernels. Both
// references start each step from the actual pre-step inputs.
struct StateOracle
{
  std::string conv;
  std::array<std::string, 2> kv;
  std::string key, value, decay, beta;

  explicit StateOracle(onnx::GraphProto& graph)
  {
    const auto expose = [&](const std::string& name) {
      auto* output = graph.add_output();
      output->set_name(name);
      output->mutable_type()->mutable_tensor_type()->set_elem_type(onnx::TensorProto::FLOAT);
      return name;
    };
    for (const auto& node : graph.node()) {
      if (node.op_type() == "CausalConvWithState") conv = expose(node.input(0));
      if (node.op_type() == "GroupQueryAttention")
        kv = {expose(node.input(1)), expose(node.input(2))};
      if (node.op_type() == "LinearAttention") {
        key = expose(node.input(1));
        value = expose(node.input(2));
        decay = expose(node.input(4));
        beta = expose(node.input(5));
      }
    }
  }

  void
  check(const Values& full, std::size_t start, std::size_t length) const
  {
    const auto data = [&](const std::string& name) { return full.at(name).GetTensorData<float>(); };
    const auto* past = data("past_key_values.0.conv_state");
    const auto* x = data(conv);
    std::vector<double> history(5 * 5 * 128 * 3);
    for (std::size_t i = 0; i < history.size(); ++i) {
      const auto t = i % 3 + length;
      history[i] = t < 3 ? past[i / 3 * 3 + t] : x[i / 3 * length + t - 3];
    }
    BOOST_REQUIRE(matches(history, full.at("present.0.conv_state")));

    const auto* initial = data("past_key_values.0.recurrent_state");
    std::vector<double> recurrent(initial, initial + 15 * 128 * 128);
    const auto* keys = data(key);
    const auto* values = data(value);
    for (std::size_t t = 0; t < length; ++t) {
      for (std::size_t h = 0; h < 15; ++h) {
        auto* state = recurrent.data() + h * 128 * 128;
        const auto* k = keys + (t * 5 + h / 3) * 128;
        const auto* v = values + (t * 15 + h) * 128;
        const auto factor = std::exp(double(data(decay)[t * 15 + h]));
        std::array<double, 128> read{};
        for (std::size_t i = 0; i < 128 * 128; ++i) {
          state[i] *= factor;
          read[i % 128] += state[i] * k[i / 128];
        }
        const auto update = data(beta)[t * 15 + h];
        for (std::size_t i = 0; i < 128 * 128; ++i)
          state[i] += k[i / 128] * double(update) * (v[i % 128] - read[i % 128]);
      }
    }
    BOOST_REQUIRE(matches(recurrent, full.at("present.0.recurrent_state")));

    for (std::size_t i = 0; i < 2; ++i) {
      const std::string suffix = i ? "1.value" : "1.key";
      const auto* current = data(kv[i]);
      const auto* previous = data("past_key_values." + suffix);
      std::vector<double> expected;
      for (std::size_t h = 0; h < 4; ++h) {
        if (start) expected.insert(expected.end(), previous + h * start * 64,
                                    previous + (h + 1) * start * 64);
        for (std::size_t t = 0; t < length; ++t) {
          const auto* head = current + (t * 4 + h) * 64;
          expected.insert(expected.end(), head, head + 64);
        }
      }
      BOOST_REQUIRE(matches(expected, full.at("present." + suffix)));
      if (!start) {
        std::swap_ranges(expected.begin(), expected.begin() + length * 64,
                         expected.begin() + length * 64);
        BOOST_CHECK(!matches(expected, full.at("present." + suffix)));
      }
    }
  }
};

BOOST_AUTO_TEST_CASE(HybridAttentionRunsTheExportedToy, *boost::unit_test::disabled())
{
  Toy toy;
  using namespace ndnsf::di;
  const auto shape = qwen::deriveQwenTpShape(toy.bytes, 2);
  NativeCanonicalSource input;
  input.modelBytes = toy.bytes;
  std::ofstream(toy.root / "model.onnx", std::ios::binary).write(
    reinterpret_cast<const char*>(toy.bytes.data()), toy.bytes.size());
  std::ifstream sidecar(toy.root / "model.onnx.data", std::ios::binary);
  input.initializerBytes.emplace(std::vector<std::uint8_t>(
    std::istreambuf_iterator<char>(sidecar), std::istreambuf_iterator<char>()));
  const NativeAssemblyControl control{
    std::chrono::steady_clock::now() + std::chrono::seconds(30), [] {}, 8 << 20, 8 << 20};
  auto descriptor = fixture::completeModel({"hybrid-toy", nativePlanningDigest("content"),
    nativePlanningDigest("semantics"),
    // Frozen semantic graph for [0,2), independent of TP degree.
    "sha256:c32928a945e5f947d3cf69fe9c8bc7e015de9e19f3b96e70289751fb06c2fc1d", "onnx", "float32",
    "qwen", "1", {}, {}, {}});
  const auto source = inspectNativeOnnxSourceGraph(input, descriptor, control);
  const auto metadata = qwen::deriveQwenTpShapeFromGraphMetadata(
    source.graphMetadataJson, 2, source.initializerConsumers);
  BOOST_REQUIRE(metadata.linear.layers == shape.linear.layers);
  BOOST_REQUIRE_EQUAL(metadata.linear.headDim, shape.linear.headDim);
  BOOST_REQUIRE_EQUAL(metadata.linear.valueHeads, shape.linear.valueHeads);
  BOOST_REQUIRE_EQUAL(metadata.linear.keyHeads, shape.linear.keyHeads);
  BOOST_REQUIRE(metadata.blockSizeByWeightInitializer == shape.blockSizeByWeightInitializer);
  BOOST_REQUIRE(qwen::supportsQwenSharedInitEmbedding(source, 2));
  BOOST_REQUIRE_EQUAL(shape.hidden, 128U);
  BOOST_REQUIRE_EQUAL(shape.linear.keyHeads, 5U);
  BOOST_REQUIRE_EQUAL(shape.linear.valueHeads, 15U);
  BOOST_REQUIRE_EQUAL(shape.linear.layers.count(0), 1U);
  onnx::ModelProto model;
  BOOST_REQUIRE(model.ParseFromArray(toy.bytes.data(), toy.bytes.size()));
  auto& graph = *model.mutable_graph();
  for (const auto& v : graph.value_info()) {
    if (v.name().find("o_proj/MatMul") != std::string::npos ||
        v.name().find("down_proj/MatMul") != std::string::npos)
      graph.add_output()->CopyFrom(v);
  }
  BOOST_REQUIRE_EQUAL(graph.output_size(), 9);
  const auto original = readProjections(graph, toy.root / "model.onnx.data");
  const StateOracle stateOracle(graph);
  const auto path = toy.root / "reference.onnx";
  {
    std::ofstream file(path, std::ios::binary);
    BOOST_REQUIRE(model.SerializeToOstream(&file));
  }
  Ort::Session reference(toy.env, path.c_str(), toy.options);
  const auto sourcePorts = [&](const auto&, const auto& outputs) {
    std::set<std::uint64_t> owned;
    for (std::size_t i = 0; i < source.graph.nodes.size(); ++i) owned.insert(i);
    auto region = inspectNativeSourceBoundary(source.graph, nativeParseJson(source.graphMetadataJson),
                                              owned, outputs, control.requireActive);
    // This fixture always owns the entire source, including all state outputs.
    region.identityDigest = source.canonicalIdentity.graphDigest;
    return region;
  };
  for (unsigned degree : {2U, 3U, 4U}) {
    BOOST_TEST_CONTEXT("degree " << degree) {
      const std::string role = "/S0";
      NativeStateTensorMapping states;
      std::vector<std::string> artifacts;
      for (unsigned i = 0; i < degree; ++i) {
        const auto id = role + "/Tensor/Rank/" + std::to_string(i);
        artifacts.push_back(nativePlanningDigest(id));
      }
      for (const auto* label : {"0.conv_state", "0.recurrent_state", "1.key", "1.value"}) {
        states.inputs[role]["state"].push_back(std::string("past_key_values.") + label);
        states.outputs[role]["state"].push_back(std::string("present.") + label);
      }
      qwen::NativeQwenLayerSplit split({{0, 2}}, {{role, nativePlanningDigest(role)}},
        {{role, 1U << 20}}, {role}, {degree}, {}, {},
        "qwen", {{role, artifacts}});
      split.bindSourceHidden(128);
      auto semantic = split.inspectGraph(descriptor, "toy", 16);
      NativeRoleResourceRequirement budget;
      budget.backends = {"onnxruntime"};
      budget.weightBytes = budget.workspaceBytes = budget.kvBytes = 2U << 20;
      budget.activationBytes = budget.transientBytes = 1U << 20;
      const ExtensionControl active{control.deadline, [] { return false; }};
      BOOST_CHECK_THROW(split.lowerSourceHybrid(descriptor, semantic, metadata,
        {{role, budget}}, source, sourcePorts, states, active, {}, qwen::QwenTpProjection::FULL_K),
        std::invalid_argument);
      if (degree == 2) {
        // A stage containing only one attention type lacks the other axis.
        for (const bool first : {true, false}) {
          const std::string other = "/S1";
          const auto sharded = first ? role : other;
          qwen::NativeQwenLayerSplit mixed({{0, 1}, {1, 2}},
            {{role, nativePlanningDigest(role)}, {other, nativePlanningDigest(other)}},
            {{role, 1U << 20}, {other, 1U << 20}}, {role, other},
            {first ? 2U : 1U, first ? 1U : 2U}, {}, {}, "qwen", {{sharded, artifacts}});
          BOOST_CHECK_EXCEPTION(mixed.lowerSourceHybrid(descriptor, semantic, metadata,
            {{role, budget}, {other, budget}}, source, sourcePorts, states, active),
            std::invalid_argument, [] (const auto& e) {
              return std::string(e.what()).find("both attention axes") != std::string::npos;
            });
        }
      }
      const auto lowered = split.lowerSourceHybrid(descriptor, semantic, metadata,
        {{role, budget}}, source, sourcePorts, states, active);
      BOOST_REQUIRE_EQUAL(lowered.first.tensorIdentityByRole.size(), degree);
      auto ranges = qwen::resolveQwenTpRankRanges(
        shape, std::vector<std::uint64_t>(degree, 1), true);
      std::vector<std::vector<Ort::Session>> ranks(degree);
      std::vector<std::string> reductions;
      for (unsigned rank = 0; rank < degree; ++rank) {
        NativeModelRunnerSpec spec;
        spec.role = role + "/Tensor/Rank/" + std::to_string(rank);
        spec.kind = "onnx";
        spec.backend = "onnxruntime";
        spec.path = (toy.root / "model.onnx").string();
        const auto& candidate = lowered.first;
        const auto& axes = candidate.tensorIdentityByRole.at(spec.role).tensorShardV1;
        std::vector<NativeExecutionStepSpec> steps;
        for (const auto& step : candidate.executionPlan.steps)
          if (step.unitId == spec.role) steps.push_back(step);
        qwen::configureQwenTpRankSpec(spec, 2, steps, 4U << 20, degree, rank,
                                      candidate.resultEgressRole, nullptr, 0, axes);
        BOOST_REQUIRE_EQUAL(spec.backend, "native-qwen-tensor");
        const auto entries = qwen::parseQwenTpEntryTable(spec.metadata.at("tensorParallelEntries"));
        BOOST_REQUIRE_EQUAL(entries.size(), rank == degree - 1 ? 6U : 5U);
        if (!rank && degree == 2) {
          onnx::ModelProto bad;
          BOOST_REQUIRE(bad.ParseFromArray(toy.bytes.data(), toy.bytes.size()));
          for (auto& node : *bad.mutable_graph()->mutable_node()) {
            if (node.op_type() == "LinearAttention")
              node.set_input(3, "past_key_values.0.conv_state");
          }
          auto wrong = spec;
          wrong.path = (toy.root / "bad-state.onnx").string();
          {
            std::ofstream out(wrong.path, std::ios::binary);
            BOOST_REQUIRE(bad.SerializeToOstream(&out));
          }
          BOOST_CHECK_EXCEPTION(qwen::configureQwenTpRankSpec(wrong, 2, steps, 4U << 20, degree,
            rank, candidate.resultEgressRole, nullptr, 0, axes), std::invalid_argument,
            [] (const auto& e) {
              return std::string(e.what()).find("state binding mismatch") != std::string::npos;
            });
        }
        for (const auto& entry : entries) {
          if (rank == 0)
            for (const auto& [name, slot] : entry.outputSlotByGraphName)
              if (slot == "partial") reductions.push_back(name);
          onnx::ModelProto inspected;
          std::ifstream file(toy.root / entry.relativeGraphPath, std::ios::binary);
          BOOST_REQUIRE(inspected.ParseFromIstream(&file));
          exposeProjections(*inspected.mutable_graph());
          const auto probe = toy.root / ("probe-" + entry.relativeGraphPath);
          {
            std::ofstream out(probe, std::ios::binary);
            BOOST_REQUIRE(inspected.SerializeToOstream(&out));
          }
          ranks[rank].emplace_back(toy.env, probe.c_str(), toy.options);
        }
      }
      BOOST_REQUIRE_EQUAL(reductions.size(), 4U);
      Values full;
      std::vector<Values> local(degree);
      std::size_t position = 0;
      for (unsigned length : {3U, 1U, 1U, 1U}) {
        BOOST_TEST_CONTEXT("position " << position) {
          beginStep(full, position, length);
          execute(reference, full);
          stateOracle.check(full, position, length);
          for (unsigned r = degree; r-- > 0;) {
            beginStep(local[r], position, length);
            execute(ranks[r][0], local[r]);
            const std::string embedding = "/model/embed_tokens/Gather/output_0";
            if (r != degree - 1) {
              BOOST_REQUIRE(!local[r].count(embedding));
              auto& x = local.back().at(embedding);
              const auto info = x.GetTensorTypeAndShapeInfo();
              const auto dims = info.GetShape();
              Ort::AllocatorWithDefaultOptions allocator;
              auto copy = Ort::Value::CreateTensor<float>(allocator, dims.data(), dims.size());
              std::copy_n(x.GetTensorData<float>(), info.GetElementCount(),
                          copy.GetTensorMutableData<float>());
              local[r].emplace(embedding, std::move(copy));
            }
          }
          for (std::size_t layer = 0; layer < reductions.size(); ++layer) {
            const auto& name = reductions[layer];
            const auto size = length * shape.hidden;
            std::vector<double> sum(size), expected(size);
            for (unsigned r = 0; r < degree; ++r) {
              execute(ranks[r][1 + layer], local[r]);
              const auto& partial = local[r].at(name);
              BOOST_REQUIRE_EQUAL(partial.GetTensorTypeAndShapeInfo().GetElementCount(), size);
              const auto first = layer % 2 ? ranges[r].ffnBegin :
                (layer == 0 ? ranges[r].linearBegin * 384 : ranges[r].kvBegin * 128);
              const auto ref = original.at(name).compute(local[r], first);
              BOOST_TEST_CONTEXT(name << " rank " << r) { BOOST_REQUIRE(matches(ref, partial)); }
              for (std::size_t i = 0; i < size; ++i) {
                sum[i] += partial.GetTensorData<float>()[i];
                expected[i] += ref[i];
              }
              if (!position && layer == 1 && !r) {
                auto damaged = original.at(name);
                for (auto& scale : damaged.scales) scale *= -1.f;
                BOOST_CHECK(!matches(damaged.compute(local[r], first), partial));
                BOOST_CHECK(!matches(ref, full.at(name)));
              }
            }
            for (auto& values : local)
              std::copy(sum.begin(), sum.end(), values.at(name).GetTensorMutableData<float>());
            BOOST_CHECK(matches(expected, local[0].at(name)));
            if (!layer && !position) {
              const auto* residual =
                local[0].at("/model/embed_tokens/Gather/output_0").GetTensorData<float>();
              for (std::size_t i = 0; i < size; ++i) expected[i] += residual[i];
              BOOST_CHECK(!matches(expected, full.at(name)));
            }
            BOOST_TEST_CONTEXT(name) { checkRange(full.at(name), local[0].at(name)); }
          }
          execute(ranks.back().back(), local.back());
          const auto& head = original.at("/lm_head/MatMul/output_0");
          BOOST_CHECK(matches(head.compute(local.back(), 0), local.back().at("logits")));
          checkRange(full.at("logits"), local.back().at("logits"));
          position += length;
          for (unsigned r = 0; r < degree; ++r) {
            const auto& range = ranges[r];
            for (const auto& name : {"present.1.key", "present.1.value"})
              checkRange(full.at(name), local[r].at(name), range.kvBegin * position * 64);
            const auto first = range.linearBegin, groups = range.linearEnd - first;
            checkRange(full.at("present.0.recurrent_state"), local[r].at("present.0.recurrent_state"),
                       first * 3 * 128 * 128);
            for (std::size_t part = 0; part < 3; ++part) {
              const auto width = part == 2 ? 3U : 1U;
              checkRange(full.at("present.0.conv_state"), local[r].at("present.0.conv_state"),
                         (part * 5 + first * width) * 128 * 3, part * groups * 128 * 3,
                         groups * width * 128 * 3);
            }
          }
        }
      }
    }
  }
}

} // namespace
