#include "NDNSF-DistributedInference/cpp/adapters/onnx/onnx-tensor-exchange.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/onnx-rank-region.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"

#include "tests/boost-test.hpp"
#include "tests/fixtures/test-resource-paths.hpp"

#include <boost/scope_exit.hpp>
#include <onnx/onnx_pb.h>
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace ndnsf::di::tests {
namespace {

using namespace std::chrono_literals;

std::string
exchangeGraph(bool half = false, const std::string& secondStep = {})
{
  onnx::ModelProto model;
  model.set_ir_version(8);
  model.add_opset_import()->set_version(17);
  auto* domain = model.add_opset_import();
  domain->set_domain("ndnsf.di");
  domain->set_version(1);

  auto* graph = model.mutable_graph();
  graph->set_name("tensor-exchange");
  const auto type = half ? onnx::TensorProto::FLOAT16 : onnx::TensorProto::FLOAT;
  const auto port = [&] (onnx::ValueInfoProto& value, const char* name) {
    value.set_name(name);
    auto* tensor = value.mutable_type()->mutable_tensor_type();
    tensor->set_elem_type(type);
    tensor->mutable_shape()->add_dim()->set_dim_value(1);
  };
  port(*graph->add_input(), "x");
  port(*graph->add_output(), "y");

  const auto node = [&] (const char* op, const char* input, const char* output) {
    auto* result = graph->add_node();
    result->set_op_type(op);
    result->add_input(input);
    result->add_output(output);
    return result;
  };
  const auto exchange = [&] (const char* input, const char* output, const std::string& step) {
    auto* exchangeNode = node(half ? "TensorExchangeFloat16" : "TensorExchangeFloat", input, output);
    exchangeNode->set_domain("ndnsf.di");
    auto* id = exchangeNode->add_attribute();
    id->set_name("step_id");
    id->set_type(onnx::AttributeProto::STRING);
    id->set_s(step);
    auto* name = exchangeNode->add_attribute();
    name->set_name("tensor_name");
    name->set_type(onnx::AttributeProto::STRING);
    name->set_s(input);
  };
  if (half) {
    exchange("x", "y", "sum");
  }
  else {
    auto* three = graph->add_initializer();
    three->set_name("three");
    three->set_data_type(type);
    three->add_float_data(3);
    node("Add", "x", "partial")->add_input("three");
    exchange("partial", "reduced", "sum");
    if (!secondStep.empty())
      exchange("reduced", "second", secondStep);
    auto* four = graph->add_initializer();
    four->set_name("four");
    four->set_data_type(type);
    four->add_float_data(4);
    node("Mul", secondStep.empty() ? "reduced" : "second", "y")->add_input("four");
  }
  return model.SerializeAsString();
}

class ExchangeSession
{
public:
  ExchangeSession(OnnxTensorExchange& exchange, const std::string& graph)
    : m_env(ORT_LOGGING_LEVEL_WARNING, "tensor-exchange")
  {
    Ort::SessionOptions options;
    options.SetIntraOpNumThreads(1);
    exchange.addTo(options);
    m_session = Ort::Session(m_env, graph.data(), graph.size(), options);
  }

  template<typename Element>
  Element
  run(Element input)
  {
    const std::array<int64_t, 1> shape{1};
    auto cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    auto tensor = Ort::Value::CreateTensor<Element>(cpu, &input, 1, shape.data(), shape.size());
    const char* inputName = "x";
    const char* outputName = "y";
    return m_session.Run(Ort::RunOptions{nullptr}, &inputName, &tensor, 1, &outputName, 1)
      .front().template GetTensorData<Element>()[0];
  }

private:
  Ort::Env m_env;
  Ort::Session m_session{nullptr};
};

void
addPeer(const std::string&, const NamedTensorView& local, ndn::span<std::uint8_t> output)
{
  if (local.elementType != TensorElementType::Float32 ||
      local.payload.size() != sizeof(float) || output.size() != sizeof(float))
    throw std::runtime_error("expected one float");
  float value;
  std::memcpy(&value, local.payload.data(), sizeof(value));
  value += 7;
  std::memcpy(output.data(), &value, sizeof(value));
}

std::vector<std::uint8_t>
makeFloat32Bytes(std::initializer_list<float> values)
{
  std::vector<std::uint8_t> payload(values.size() * sizeof(float));
  std::size_t offset = 0;
  for (float value : values) {
    std::memcpy(payload.data() + offset, &value, sizeof(value));
    offset += sizeof(value);
  }
  return payload;
}

std::vector<std::uint8_t>
makeFloat16Bytes(std::initializer_list<std::uint16_t> values)
{
  std::vector<std::uint8_t> payload(values.size() * sizeof(std::uint16_t));
  std::size_t offset = 0;
  for (std::uint16_t value : values) {
    std::memcpy(payload.data() + offset, &value, sizeof(value));
    offset += sizeof(value);
  }
  return payload;
}

template<std::size_t Size>
bool
allBytesAre(const std::array<std::uint8_t, Size>& bytes, std::uint8_t expected)
{
  return std::all_of(bytes.begin(), bytes.end(),
                     [expected] (std::uint8_t value) { return value == expected; });
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiOnnxTensorExchange)

BOOST_AUTO_TEST_CASE(WaitsResumesCancelsAndReusesSession)
{
  OnnxTensorExchange exchange;
  ExchangeSession session(exchange, exchangeGraph());
  for (bool cancel : {false, true, false}) {
    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    auto run = std::async(std::launch::async, [&] {
      float result = 0;
      exchange.runWithExchange({"sum"},
        [&] (const std::string& step, const NamedTensorView& value, ndn::span<std::uint8_t> output) {
          entered.set_value();
          if (releaseFuture.wait_for(3s) != std::future_status::ready)
            throw std::runtime_error("test exchange timed out");
          if (cancel)
            throw std::runtime_error("peer wait cancelled");
          if (value.name != "partial" || value.shape != std::vector<int64_t>{1})
            throw std::runtime_error("unexpected exchange input");
          addPeer(step, value, output);
        }, [&] { result = session.run(2.0f); });
      return result;
    });

    const auto reachedExchange = enteredFuture.wait_for(3s) == std::future_status::ready;
    BOOST_CHECK(reachedExchange);
    if (reachedExchange) {
      BOOST_CHECK(run.wait_for(0ms) == std::future_status::timeout);
      BOOST_CHECK_THROW(exchange.runWithExchange({"sum"}, addPeer, [] {}), std::logic_error);
    }
    release.set_value();
    if (cancel) {
      BOOST_CHECK_EXCEPTION(run.get(), Ort::Exception, [] (const Ort::Exception& error) {
        return std::string(error.what()).find("peer wait cancelled") != std::string::npos;
      });
    }
    else {
      BOOST_CHECK_EQUAL(run.get(), 48.0f);
    }
  }
}

BOOST_AUTO_TEST_CASE(RejectsUnboundWrongRepeatedAndMissingSteps)
{
  OnnxTensorExchange exchange;
  ExchangeSession session(exchange, exchangeGraph(false, "sum"));
  BOOST_CHECK_EXCEPTION(session.run(2.0f), Ort::Exception, [] (const Ort::Exception& error) {
    return std::string(error.what()).find("no active tensor exchange run") != std::string::npos;
  });

  std::size_t exchanges = 0;
  const auto count = [&] (const std::string& step, const auto& input, auto output) {
    ++exchanges;
    addPeer(step, input, output);
  };
  const auto invalidStep = [] (const Ort::Exception& error) {
    return std::string(error.what()).find("unexpected or misordered") != std::string::npos;
  };
  const auto run = [&] { session.run(2.0f); };
  BOOST_CHECK_EXCEPTION(exchange.runWithExchange({"wrong"}, count, run),
                        Ort::Exception, invalidStep);
  BOOST_CHECK_EQUAL(exchanges, 0u);
  BOOST_CHECK_EXCEPTION(exchange.runWithExchange({"sum"}, count, run),
                        Ort::Exception, invalidStep);
  BOOST_CHECK_EQUAL(exchanges, 1u);
  BOOST_CHECK_EXCEPTION(exchange.runWithExchange({"sum", "different"}, count, [] {}),
                        std::runtime_error, [] (const std::runtime_error& error) {
    return std::string(error.what()).find("not every declared exchange step") != std::string::npos;
  });
}

BOOST_AUTO_TEST_CASE(PreservesFloat16)
{
  OnnxTensorExchange exchange;
  ExchangeSession session(exchange, exchangeGraph(true));
  Ort::Float16_t result;
  exchange.runWithExchange({"sum"},
    [] (const std::string&, const NamedTensorView& input, ndn::span<std::uint8_t> output) {
      if (input.elementType != TensorElementType::Float16 || input.payload.size() != 2 ||
          output.size() != 2)
        throw std::runtime_error("expected one float16");
      std::memcpy(output.data(), input.payload.data(), 2);
    }, [&] { result = session.run(Ort::Float16_t(2.5f)); });
  BOOST_CHECK_EQUAL(result.ToFloat(), 2.5f);
}

BOOST_AUTO_TEST_CASE(Float16PairSumHandlesUnalignedBlocksAndTail)
{
  const auto left = makeFloat16Bytes({
    0x3c00, 0x3c00, 0x0001, 0x0400, 0x7bff, 0xbc00, 0x8000, 0x0000,
    0x7c00, 0xfc00, 0x3c00, 0x0001, 0x3c00, 0x3c01, 0x7c01, 0x7c00,
    0x03ff});
  const auto right = makeFloat16Bytes({
    0x3c00, 0x1000, 0x0001, 0x83ff, 0x7bff, 0xbc00, 0x8000, 0x8000,
    0x3c00, 0x3c00, 0xbc00, 0x8001, 0x1400, 0x1000, 0x3c00, 0xfc00,
    0x0001});
  const std::array<std::uint16_t, 17> expected{
    0x4000, 0x3c00, 0x0002, 0x0001, 0x7c00, 0xc000, 0x8000, 0x0000,
    0x7c00, 0xfc00, 0x0000, 0x0000, 0x3c01, 0x3c02, 0x7e00, 0x7e00,
    0x0400};
  std::array<std::uint8_t, 35> leftStorage{}, rightStorage{};
  std::copy(left.begin(), left.end(), leftStorage.begin() + 1);
  std::copy(right.begin(), right.end(), rightStorage.begin() + 1);
  const std::vector<std::vector<NamedTensorView>> contributions{
    {{"value", TensorElementType::Float16, {17}, {leftStorage.data() + 1, left.size()}}},
    {{"value", TensorElementType::Float16, {17}, {rightStorage.data() + 1, right.size()}}}};
  std::array<std::uint8_t, 36> output;
  output.fill(0xa5);
  sumSingleTensorBundleViewsInto(contributions, {output.data() + 1, left.size()});
  BOOST_CHECK_EQUAL(output.front(), 0xa5);
  BOOST_CHECK_EQUAL(output.back(), 0xa5);
  for (std::size_t i = 0; i < expected.size(); ++i) {
    std::uint16_t bits;
    std::memcpy(&bits, output.data() + 1 + i * sizeof(bits), sizeof(bits));
    // NaN sign is chosen by the target's float addition.
    BOOST_CHECK_EQUAL((i == 14 || i == 15) ? bits & 0x7fff : bits, expected[i]);
  }
  sumSingleTensorBundleViewsInto(contributions, {leftStorage.data() + 1, left.size()});
  BOOST_CHECK_EQUAL_COLLECTIONS(leftStorage.begin() + 1, leftStorage.end(),
                                output.begin() + 1, output.end() - 1);
}

BOOST_AUTO_TEST_CASE(SingleTensorSumWritesBorrowedOutput)
{
  // A singleton float16 contribution is copied byte-for-byte; widening and narrowing could
  // canonicalize this signaling NaN payload.
  const auto signalingNan = makeFloat16Bytes({0x7c01});
  const std::vector<std::vector<NamedTensorView>> singleton{{
    {"value", TensorElementType::Float16, {1}, ndn::span<const std::uint8_t>(signalingNan)}}};
  std::array<std::uint8_t, sizeof(std::uint16_t)> singletonOutput{};
  sumSingleTensorBundleViewsInto(
    singleton, ndn::span<std::uint8_t>(singletonOutput.data(), singletonOutput.size()));
  BOOST_CHECK(std::equal(signalingNan.begin(), signalingNan.end(), singletonOutput.begin()));

  // Float16 addends widen to float, accumulate in sealed order and round once. The exact sum below
  // is 1.0009765625 (0x3c01); rounding after each halfway addition would produce 1.0 (0x3c00).
  const auto one = makeFloat16Bytes({0x3c00});
  const auto halfUlp = makeFloat16Bytes({0x1000});
  const std::vector<std::vector<NamedTensorView>> rounded{{
    {"value", TensorElementType::Float16, {1}, ndn::span<const std::uint8_t>(one)}},
    {{"value", TensorElementType::Float16, {1}, ndn::span<const std::uint8_t>(halfUlp)}},
    {{"value", TensorElementType::Float16, {1}, ndn::span<const std::uint8_t>(halfUlp)}}};
  std::array<std::uint8_t, sizeof(std::uint16_t)> roundedOutput{};
  sumSingleTensorBundleViewsInto(
    rounded, ndn::span<std::uint8_t>(roundedOutput.data(), roundedOutput.size()));
  std::uint16_t roundedValue = 0;
  std::memcpy(&roundedValue, roundedOutput.data(), sizeof(roundedValue));
  BOOST_CHECK_EQUAL(roundedValue, 0x3c01);
  const auto roundedBundle = sumTensorBundleViews("value", rounded);
  const auto roundedReference = decodeTensorBundleViews(roundedBundle);
  BOOST_REQUIRE_EQUAL(roundedReference.size(), 1U);
  BOOST_CHECK(std::equal(roundedReference.front().payload.begin(),
                         roundedReference.front().payload.end(), roundedOutput.begin()));

  // Float32 keeps the sealed add order: (1 + 1e-8) rounds to 1, then -1, while (2 + 3) + 4 = 9.
  const auto first = makeFloat32Bytes({1.0f, 2.0f});
  const auto second = makeFloat32Bytes({1e-8f, 3.0f});
  const auto third = makeFloat32Bytes({-1.0f, 4.0f});
  const std::vector<std::vector<NamedTensorView>> contributions{
    {{"value", TensorElementType::Float32, {2}, ndn::span<const std::uint8_t>(first)}},
    {{"value", TensorElementType::Float32, {2}, ndn::span<const std::uint8_t>(second)}},
    {{"value", TensorElementType::Float32, {2}, ndn::span<const std::uint8_t>(third)}}};
  std::array<std::uint8_t, 2 * sizeof(float)> output{};
  const auto statistics = std::make_shared<NativeWorkStatistics>();
  sumSingleTensorBundleViewsInto(
    contributions, ndn::span<std::uint8_t>(output.data(), output.size()), statistics);
  std::array<float, 2> actual{};
  std::memcpy(actual.data(), output.data(), output.size());
  BOOST_CHECK_EQUAL(actual[0], 0.0f);
  BOOST_CHECK_EQUAL(actual[1], 9.0f);
  const auto referenceBundle = sumTensorBundleViews("value", contributions);
  const auto reference = decodeTensorBundleViews(referenceBundle);
  BOOST_REQUIRE_EQUAL(reference.size(), 1U);
  BOOST_CHECK(std::equal(reference.front().payload.begin(),
                         reference.front().payload.end(), output.begin()));
  const auto counts = statistics->snapshot().counts;
  BOOST_CHECK_EQUAL(counts.at("sum.accumulators"), 1U);
  BOOST_CHECK_EQUAL(counts.at("sum.tensors"), 1U);
  BOOST_CHECK_EQUAL(counts.at("sum.bytes"), output.size());
  BOOST_CHECK_EQUAL(counts.at("sum.directOutput"), 1U);

  // Every validation happens before the first write, so a rejected sum leaves the output sentinel.
  std::array<std::uint8_t, 2 * sizeof(float)> rejected{};
  const auto reset = [&rejected] { rejected.fill(0xab); };
  const auto preserved = [&rejected] { return allBytesAre(rejected, 0xab); };

  reset();
  const std::vector<std::vector<NamedTensorView>> shapeMismatch{
    {{"value", TensorElementType::Float32, {2}, ndn::span<const std::uint8_t>(first)}},
    {{"value", TensorElementType::Float32, {1, 2}, ndn::span<const std::uint8_t>(first)}}};
  BOOST_CHECK_THROW(sumSingleTensorBundleViewsInto(
                      shapeMismatch,
                      ndn::span<std::uint8_t>(rejected.data(), rejected.size())),
                    std::invalid_argument);
  BOOST_CHECK(preserved());

  reset();
  const auto halfValues = makeFloat16Bytes({0x3c00, 0x4000});
  const std::vector<std::vector<NamedTensorView>> typeMismatch{
    {{"value", TensorElementType::Float32, {2}, ndn::span<const std::uint8_t>(first)}},
    {{"value", TensorElementType::Float16, {2}, ndn::span<const std::uint8_t>(halfValues)}}};
  BOOST_CHECK_THROW(sumSingleTensorBundleViewsInto(
                      typeMismatch,
                      ndn::span<std::uint8_t>(rejected.data(), rejected.size())),
                    std::invalid_argument);
  BOOST_CHECK(preserved());

  reset();
  std::array<std::uint8_t, 2 * sizeof(float) - 1> shortOutput{};
  shortOutput.fill(0xcd);
  BOOST_CHECK_THROW(sumSingleTensorBundleViewsInto(
                      contributions,
                      ndn::span<std::uint8_t>(shortOutput.data(), shortOutput.size())),
                    std::invalid_argument);
  BOOST_CHECK(allBytesAre(shortOutput, 0xcd));

  reset();
  const std::vector<std::vector<NamedTensorView>> multipleTensors{{
    {"value", TensorElementType::Float32, {2}, ndn::span<const std::uint8_t>(first)},
    {"other", TensorElementType::Float32, {2}, ndn::span<const std::uint8_t>(second)}}};
  BOOST_CHECK_THROW(sumSingleTensorBundleViewsInto(
                      multipleTensors,
                      ndn::span<std::uint8_t>(rejected.data(), rejected.size())),
                    std::invalid_argument);
  BOOST_CHECK(preserved());
}

BOOST_AUTO_TEST_CASE(NativeRunnerRequiresTheSealedInvocationBinding)
{
  auto directory = ndnsf::test::makeTestScratchTemplate("ndnsf-tensor-exchange");
  BOOST_REQUIRE(::mkdtemp(directory.data()) != nullptr);
  BOOST_SCOPE_EXIT_ALL(&directory) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
  };
  const auto path = std::filesystem::path(directory) / "region.onnx";
  onnx::ModelProto source;
  BOOST_REQUIRE(source.ParseFromString(exchangeGraph()));
  const auto fragment = [&] (int node, int initializer, const char* input, const char* output) {
    onnx::ModelProto model;
    model.set_ir_version(source.ir_version());
    *model.add_opset_import() = source.opset_import(0);
    auto& graph = *model.mutable_graph();
    graph.set_name("source-fragment");
    *graph.add_node() = source.graph().node(node);
    *graph.add_initializer() = source.graph().initializer(initializer);
    *graph.add_input() = source.graph().input(0);
    *graph.add_output() = source.graph().output(0);
    graph.mutable_input(0)->set_name(input);
    graph.mutable_output(0)->set_name(output);
    return model;
  };

  const auto slot = [] (std::string name, std::string source, std::string producer = {},
                         std::string output = {}) {
    return NativeStepSlotSpec{std::move(name), "float32", {int64_t{1}}, "fixture-layout",
                              std::move(source), std::move(producer), std::move(output)};
  };
  std::vector<NativeExecutionStepSpec> steps{
    {"add", "rank", "CALL_SUBGRAPH", "add-entry", {slot("input", "EPOCH_INPUT")},
     {slot("tile", "LOCAL_STEP")}, {}, {}, {}},
    {"sum", "rank", "SUM", "", {slot("local", "LOCAL_STEP", "add", "tile"),
      slot("peer", "REMOTE_STEP", "peer-step", "tile")}, {slot("reduced", "LOCAL_STEP")},
     {}, {}, {}},
    {"mul", "rank", "CALL_SUBGRAPH", "mul-entry", {slot("input", "LOCAL_STEP", "sum", "reduced")},
     {slot("result", "LOCAL_STEP")}, {}, {}, {}},
  };
  std::map<std::string, NativeSubgraphEntryContract> entries;
  auto& add = entries["add-entry"];
  add.entryId = "add-entry";
  add.unitId = "rank";
  add.inputNames = {"x"};
  add.outputNames = {"partial"};
  add.inputSlotByGraphName = {{"x", "input"}};
  add.outputSlotByGraphName = {{"partial", "tile"}};
  auto& mul = entries["mul-entry"];
  mul.entryId = "mul-entry";
  mul.unitId = "rank";
  mul.inputNames = {"reduced"};
  mul.outputNames = {"y"};
  mul.inputSlotByGraphName = {{"reduced", "input"}};
  mul.outputSlotByGraphName = {{"y", "result"}};
  const auto region = compileOnnxRankRegion(steps, entries, {{{"add", "input"}, "x"}},
    {{{"mul", "result"}, "z"}, {{"sum", "reduced"}, "y"}}, [&](const auto& entry) {
      return entry.entryId == "add-entry" ? fragment(0, 0, "x", "partial") :
                                           fragment(2, 1, "reduced", "y");
    });

  // "y" is exported from the SUM output while the final Mul still consumes it.
  // The exported value must come from its producer, with the consumer redirected
  // to the public name and no stale value_info left behind.
  const auto producer = [&](const std::string& name) -> const onnx::NodeProto* {
    for (const auto& node : region.model.graph().node())
      for (const auto& output : node.output())
        if (output == name) return &node;
    return nullptr;
  };
  const auto* yProducer = producer("y");
  BOOST_REQUIRE(yProducer != nullptr);
  BOOST_CHECK_EQUAL(yProducer->op_type(), "TensorExchangeFloat");
  BOOST_CHECK_EQUAL(yProducer->domain(), "ndnsf.di");
  const auto* zProducer = producer("z");
  BOOST_REQUIRE(zProducer != nullptr);
  BOOST_CHECK_EQUAL(zProducer->op_type(), "Mul");
  BOOST_REQUIRE_EQUAL(zProducer->input_size(), 2);
  BOOST_CHECK_EQUAL(zProducer->input(0), "y");
  for (const auto& info : region.model.graph().value_info())
    BOOST_CHECK(info.name() != "y" && info.name() != "z");
  BOOST_CHECK_EQUAL(region.model.graph().value_info_size(), 0);

  std::ofstream graph(path, std::ios::binary);
  BOOST_REQUIRE(region.model.SerializeToOstream(&graph));
  graph.close();
  BOOST_REQUIRE(graph.good());

  NativeModelRunnerSpec spec;
  spec.kind = "onnx";
  spec.role = "region";
  spec.backend = "onnxruntime-cpu";
  spec.path = path.string();
  spec.deferDependencyInputWarmup = true;
  spec.onnxExchangeSteps = region.exchangeSteps;
  OnnxRuntimeModelRunner runner(spec);

  RoleExecutionContext ctx;
  ctx.role = spec.role;
  ctx.sessionId = "first";
  ctx.preferLocalTensorOutputs = true;
  NamedTensor value{"x", TensorElementType::Float32, {1}, std::vector<std::uint8_t>(4)};
  const float input = 2;
  std::memcpy(value.payload.data(), &input, sizeof(input));
  ctx.inputsByScope.emplace("x", makeEncodedTensorBundle("x", {value}));
  BOOST_CHECK_EXCEPTION(runner.run(ctx), std::invalid_argument, [] (const auto& error) {
    return std::string(error.what()).find("sealed exchange binding") != std::string::npos;
  });
  ctx.exchangeTensor = addPeer;
  const auto result = runner.run(ctx);
  BOOST_REQUIRE_EQUAL(result.size(), 1);
  const auto tensors = decodeTensorBundleViews(result.at("onnx-output-bundle"));
  BOOST_REQUIRE_EQUAL(tensors.size(), 2);
  const auto checkOne = [&](const std::string& name, float expected) {
    const auto tensor = std::find_if(tensors.begin(), tensors.end(),
      [&](const auto& output) { return output.name == name; });
    BOOST_REQUIRE(tensor != tensors.end());
    BOOST_REQUIRE_EQUAL(tensor->payload.size(), sizeof(float));
    float actual;
    std::memcpy(&actual, tensor->payload.data(), sizeof(actual));
    BOOST_CHECK_EQUAL(actual, expected);
  };
  checkOne("y", 12.0f);
  checkOne("z", 48.0f);
  // Reuse the allocator and release the original input before reading old views again.
  BOOST_REQUIRE(result.at("onnx-output-bundle").localTensors);
  ctx.sessionId = "second";
  const float different = 5;
  std::memcpy(value.payload.data(), &different, sizeof(different));
  ctx.inputsByScope.at("x") = makeEncodedTensorBundle("x", {value});
  const auto later = runner.run(ctx);
  ctx.inputsByScope.clear();
  BOOST_REQUIRE(later.at("onnx-output-bundle").localTensors);
  checkOne("y", 12.0f);
  checkOne("z", 48.0f);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::tests
