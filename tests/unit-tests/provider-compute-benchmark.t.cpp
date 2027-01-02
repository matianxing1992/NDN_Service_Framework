#include "examples/provider-compute-benchmark.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"

#include <boost/test/unit_test.hpp>
#include <onnx/onnx_pb.h>

#include <filesystem>
#include <fstream>
#include <numeric>
#include <unistd.h>

namespace {

using namespace ndnsf::di;

struct TinySuite
{
  TinySuite()
  {
    char path[] = "/tmp/di-compute-test-XXXXXX";
    auto* tmp = mkdtemp(path);
    if (!tmp) throw std::runtime_error("cannot create private fixture");
    dir = tmp;
    onnx::ModelProto model;
    model.set_ir_version(9);
    model.add_opset_import()->set_version(17);
    auto& graph = *model.mutable_graph();
    graph.set_name("squared");
    for (auto* tensor : {graph.add_input(), graph.add_output()}) {
      auto* type = tensor->mutable_type()->mutable_tensor_type();
      type->set_elem_type(onnx::TensorProto::FLOAT);
      type->mutable_shape()->add_dim()->set_dim_value(1);
      type->mutable_shape()->add_dim()->set_dim_value(1);
    }
    graph.mutable_input(0)->set_name("x");
    graph.mutable_output(0)->set_name("y");
    auto* node = graph.add_node();
    node->set_op_type("Mul");
    node->add_input("x");
    node->add_input("x");
    node->add_output("y");
    for (const std::string name : {"dense-row", "dense-batch", "prefill", "decode", "denoise"}) {
      signature["cases"].push_back({
        {"name", name}, {"input_shape", {1, 1}}, {"output_shape", {1, 1}}, {"repeats", 3},
        {"onnx", write(name + ".onnx", model.SerializeAsString())},
        {"input", write(name + ".input", tensor(3))},
        {"output", write(name + ".output", tensor(9))}});
    }
  }

  ~TinySuite()
  {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }

  static std::string
  tensor(float value)
  {
    return {reinterpret_cast<const char*>(&value), sizeof(value)};
  }

  std::string
  write(const std::string& name, const std::string& bytes)
  {
    std::ofstream(dir / name, std::ios::binary) << bytes;
    return nativePlanningDigest(bytes);
  }

  ProviderBenchmark
  request()
  {
    ProviderBenchmark test;
    test.suite = test.store = dir.string();
    test.digest = write("suite.json", signature.dump());
    return test;
  }

  void
  run(ProviderBenchmark& test, bool standalone = false, int cancelled = 0)
  {
    volatile std::sig_atomic_t stop = cancelled;
    test.run("onnxruntime-cpu", {}, 1, 1000, 1024, 0, standalone, stop);
  }

  std::filesystem::path dir;
  NativeJson signature = {{"version", 1}, {"precision", "FP32"}, {"warmup", 1},
                          {"atol", 0.0002}, {"rtol", 0.0005}};
};

BOOST_FIXTURE_TEST_SUITE(ProviderComputeBenchmark, TinySuite)

BOOST_AUTO_TEST_CASE(ResidentWorkAndSharedStartup)
{
  auto first = request();
  run(first);
  const auto& value = first.result;
  BOOST_TEST(!value.at("reused").get<bool>());
  BOOST_REQUIRE_EQUAL(value.at("cases").size(), 5U);
  double elapsed = 0;
  for (const auto& item : value.at("cases")) {
    BOOST_TEST(item.at("nodes").get<int>() > 0);
    BOOST_TEST(item.at("repeats").get<int>() == 3);
    BOOST_TEST(item.at("max_abs_error").get<double>() == 0);
    elapsed += item.at("elapsed_ms").get<double>();
  }
  BOOST_TEST(elapsed > 0);
  BOOST_CHECK_CLOSE(elapsed, value.at("score_ms").get<double>(), 0.00001);
  auto second = request();
  run(second);
  BOOST_TEST(second.result.at("reused").get<bool>());
  BOOST_CHECK(second.result.at("measurement_id") == value.at("measurement_id"));
  BOOST_CHECK(second.result.at("measured_at_ms") == value.at("measured_at_ms"));
  auto busy = request();
  BOOST_CHECK_THROW(run(busy, true), std::runtime_error);
  BOOST_CHECK(busy.result.is_null());
}

BOOST_AUTO_TEST_CASE(GgufUsesSameBenchmarkForSameDevice)
{
  volatile std::sig_atomic_t stop = 0;
  auto gguf = request();
  gguf.run(GGUF_FOLDER_CPU_BACKEND, {}, 1, 1000, 1024, 0, false, stop);
  BOOST_CHECK(gguf.result.at("environment").at("backend") == "onnxruntime-cpu");
  auto onnx = request();
  run(onnx);
  BOOST_CHECK(onnx.result.at("measurement_id") == gguf.result.at("measurement_id"));
  for (const auto* backend : {GGUF_FOLDER_CUDA_BACKEND, GGUF_STRATA_CUDA_BACKEND}) {
    auto gpu = request();
    BOOST_CHECK_EXCEPTION(gpu.run(backend, {}, 1, 1000, 1024, 0, false, stop),
      std::invalid_argument, [](const auto& e) {
        return std::string(e.what()) == "benchmark requires one CUDA device";
      });
    BOOST_CHECK(gpu.result.is_null());
  }
}

BOOST_AUTO_TEST_CASE(NoScoreFromIncompleteOrIncorrectExecution)
{
  auto test = request();
  BOOST_CHECK_THROW(run(test, true, 1), std::runtime_error);
  BOOST_CHECK(test.result.is_null());
  write("decode.output", tensor(8));
  BOOST_CHECK_THROW(run(test, true), std::runtime_error);
  BOOST_CHECK(test.result.is_null());
  signature["cases"][3]["output"] = nativePlanningDigest(tensor(8));
  test = request();
  BOOST_CHECK_EXCEPTION(run(test, true), std::runtime_error, [] (const auto& e) {
    return std::string(e.what()).find("benchmark mismatch: decode") != std::string::npos;
  });
  BOOST_CHECK(!std::filesystem::exists(dir / "measurement.json"));
  signature["cases"][3]["output"] = write("decode.output", tensor(9));
  test = request();
  run(test, true);
  BOOST_CHECK(test.result.at("score_ms") > 0);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace
