#include "NDNSF-DistributedInference/cpp/vendor/nlohmann/json.hpp"

#include <onnx/onnx_pb.h>
#include <onnxruntime_cxx_api.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Json = nlohmann::json;
struct CapturedTensor {
  std::string role;
  Json tensor;
};
using Capture = std::map<std::size_t, std::map<std::string, CapturedTensor>>;

class ReplayGraphFile
{
public:
  ReplayGraphFile(const std::filesystem::path& source, const onnx::ModelProto& graph)
  {
    const auto parent = std::filesystem::absolute(source).parent_path();
    auto pattern = (parent / ".qwen4-replay.XXXXXX").string();
    const auto directory = ::mkdtemp(pattern.data());
    if (directory == nullptr)
      throw std::runtime_error("cannot create a private replay graph directory");
    m_directory = directory;
    m_path = m_directory / source.filename();
    try {
      std::filesystem::create_hard_link(parent / "model.onnx.data", m_directory / "model.onnx.data");
      std::ofstream stream(m_path, std::ios::binary);
      if (!graph.SerializeToOstream(&stream))
        throw std::runtime_error("cannot write the replay graph with capture outputs");
      stream.close();
      if (!stream)
        throw std::runtime_error("cannot finish writing the replay graph");
    }
    catch (...) {
      remove();
      throw;
    }
  }

  ~ReplayGraphFile()
  {
    remove();
  }

  ReplayGraphFile(const ReplayGraphFile&) = delete;
  ReplayGraphFile& operator=(const ReplayGraphFile&) = delete;

  const std::filesystem::path& path() const { return m_path; }

private:
  void remove() const noexcept
  {
    std::error_code ignored;
    std::filesystem::remove_all(m_directory, ignored);
  }

  std::filesystem::path m_directory;
  std::filesystem::path m_path;
};

std::vector<float>
readCompiledHead(const onnx::GraphProto& graph, const std::vector<char>& sidecar)
{
  const auto head = std::find_if(graph.initializer().begin(), graph.initializer().end(),
    [] (const auto& tensor) { return tensor.name() == "lm_head.weight"; });
  if (head == graph.initializer().end() || head->data_type() != onnx::TensorProto::BFLOAT16 ||
      head->dims_size() != 2 || head->dims(0) != 256 || head->dims(1) != 64)
    throw std::runtime_error("compiled toy head must be BF16 [256,64]");
  std::map<std::string, std::string> external;
  for (const auto& entry : head->external_data()) external.emplace(entry.key(), entry.value());
  const auto offset = std::stoull(external.at("offset"));
  const auto length = std::stoull(external.at("length"));
  if (external.at("location") != "model.onnx.data" || length != 256 * 64 * 2 ||
      offset > sidecar.size() || length > sidecar.size() - offset)
    throw std::runtime_error("compiled toy head range is invalid");
  std::vector<float> weights(length / 2);
  for (std::size_t index = 0; index < weights.size(); ++index) {
    const auto lo = static_cast<std::uint8_t>(sidecar[offset + 2 * index]);
    const auto hi = static_cast<std::uint8_t>(sidecar[offset + 2 * index + 1]);
    const std::uint32_t bits = (std::uint32_t{hi} << 24) | (std::uint32_t{lo} << 16);
    std::memcpy(&weights[index], &bits, sizeof(bits));
  }
  return weights;
}

void
checkCompiledHead(const std::vector<float>& weights, const Ort::Value& mixed,
                  const Ort::Value& logits, std::int64_t tokens, double& maxAbs)
{
  if (mixed.GetTensorTypeAndShapeInfo().GetShape() != std::vector<std::int64_t>{tokens, 64})
    throw std::runtime_error("compiled toy head input shape differs");
  const auto* h = mixed.GetTensorData<float>();
  const auto* scores = logits.GetTensorData<float>();
  for (std::int64_t token = 0; token < tokens; ++token) {
    for (std::int64_t row = 0; row < 256; ++row) {
      double expected = 0;
      for (std::size_t col = 0; col < 64; ++col)
        expected += static_cast<double>(h[token * 64 + col]) * weights[row * 64 + col];
      const auto error = std::abs(scores[token * 256 + row] - expected);
      if (!std::isfinite(error) || error > 2e-7 + 2e-5 * std::abs(expected))
        throw std::runtime_error("compiled toy head differs at vocabulary row " + std::to_string(row));
      maxAbs = std::max(maxAbs, error);
    }
  }
}

Capture
readCaptures(int first, int end, char** argv)
{
  Capture captures;
  for (int arg = first; arg < end; ++arg) {
    for (const auto& file : std::filesystem::directory_iterator(argv[arg])) {
      if (file.path().extension() != ".json") continue;
      std::ifstream stream(file.path());
      const auto document = Json::parse(stream);
      if (document.at("schema") != "ndnsf-di-kv-complete-v1")
        throw std::runtime_error("unexpected Provider capture schema");
      const auto& record = document.at("record");
      auto& epoch = captures[record.at("logicalPrefixTokenCount").get<std::size_t>()];
      const auto& tensors = record.at(record.contains("tensors") ? "tensors" : "logits");
      for (const auto& value : tensors) {
        if (!epoch.emplace(value.at("inputName").get<std::string>(), CapturedTensor{
              record.at("role").get<std::string>(), value}).second)
          throw std::runtime_error("duplicate toy capture at one prefix");
      }
    }
  }
  return captures;
}

double
compareCapture(const std::string& name, const Json& actual, const Ort::Value& expected,
               std::size_t suffixTokens, bool state)
{
  const auto info = expected.GetTensorTypeAndShapeInfo();
  auto shape = info.GetShape();
  const bool positions = name == "position_ids";
  const auto axis = positions ? 1U : 0U;
  const bool floating = info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  const bool integer = info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
  if ((!floating && !integer) || shape.size() <= axis ||
      actual.at("elementType") != (floating ? "float32" : "int64"))
    throw std::runtime_error("invalid capture type for " + name);
  const auto fullTokens = static_cast<std::size_t>(shape[axis]);
  if (state) suffixTokens = fullTokens;
  if (suffixTokens == 0 || suffixTokens > fullTokens)
    throw std::runtime_error("invalid capture suffix for " + name);
  shape[axis] = static_cast<std::int64_t>(suffixTokens);
  const auto stride = info.GetElementCount() / fullTokens / (positions ? 4 : 1);
  const auto extent = suffixTokens * stride;
  const auto groups = positions ? 4U : 1U;
  const auto& values = actual.at("values");
  if (actual.at("shape") != shape || values.size() != groups * extent)
    throw std::runtime_error("capture shape differs for " + name);
  double maxAbs = 0;
  for (std::size_t group = 0; group < groups; ++group) {
    for (std::size_t i = 0; i < extent; ++i) {
      const auto index = (fullTokens * group + fullTokens - suffixTokens) * stride + i;
      const auto& actualValue = values.at(extent * group + i);
      if (integer) {
        if (actualValue.get<double>() != expected.GetTensorData<std::int64_t>()[index])
          throw std::runtime_error("integer capture differs for " + name);
        continue;
      }
      const double reference = expected.GetTensorData<float>()[index];
      const auto error = std::abs(reference - actualValue.get<double>());
      if (!std::isfinite(error) || error > 2e-7 + 2e-5 * std::abs(reference))
        throw std::runtime_error("floating capture differs for " + name);
      maxAbs = std::max(maxAbs, error);
    }
  }
  return maxAbs;
}

} // namespace

int
main(int argc, char** argv)
{
  if (argc < 3 || argc > 8) return 2;
  try {
    const bool frozenInputs = argc >= 4 && std::string_view(argv[3]) == "--fixture";
    if (frozenInputs && argc < 5)
      throw std::invalid_argument("--fixture requires a token fixture file");
    if (!frozenInputs && argc > 6) return 2;
    const bool ppCapture = argc == (frozenInputs ? 7 : 5);
    const bool epCapture = argc == (frozenInputs ? 8 : 6);
    const auto firstCapture = frozenInputs ? 5 : 3;
    const auto captureEnd = epCapture ? argc - 1 : argc;
    const bool haveCaptures = captureEnd > firstCapture;
    onnx::ModelProto model;
    std::ifstream graphFile(argv[1], std::ios::binary);
    if (!model.ParseFromIstream(&graphFile))
      throw std::invalid_argument("cannot parse the Qwen4 toy stack");
    auto& graph = *model.mutable_graph();
    const auto stateCount = graph.input_size() - 1;
    const bool ep = graph.name() == "Qwen4 EP2 toy stack";
    const bool compiled = graph.name() == "Qwen4 text FULL";
    if (frozenInputs && (!compiled || stateCount != 92))
      throw std::invalid_argument("--fixture requires the compiled 40-layer FULL source");
    const auto logitsPort = std::find_if(graph.output().begin(), graph.output().end(),
      [] (const auto& value) { return value.name() == "logits"; });
    if (logitsPort == graph.output().end() ||
        logitsPort->type().tensor_type().shape().dim_size() != 2)
      throw std::invalid_argument("source logits have no vocabulary extent");
    const auto vocabulary = logitsPort->type().tensor_type().shape().dim(1).dim_value();
    if (vocabulary <= 0 || (!frozenInputs && vocabulary != 256))
      throw std::invalid_argument("unexpected source vocabulary extent");
    using Prompts = std::array<std::vector<std::int64_t>, 2>;
    Prompts prompts{{{5, 7}, {8, 9}}};
    std::size_t maxNewTokens = 3;
    std::set<std::int64_t> eos;
    if (frozenInputs) {
      std::ifstream stream(argv[4]);
      const auto fixture = Json::parse(stream);
      const auto& turns = fixture.at("turns");
      if (!turns.is_array() || turns.size() != prompts.size())
        throw std::invalid_argument("invalid frozen Qwen4 reference turns");
      prompts = turns.get<Prompts>();
      maxNewTokens = fixture.at("maxNewTokens").get<std::size_t>();
      eos = fixture.at("eosTokenIds").get<std::set<std::int64_t>>();
      const auto validToken = [vocabulary] (auto token) { return 0 <= token && token < vocabulary; };
      if (maxNewTokens == 0 || maxNewTokens > 128 ||
          eos.empty() || !std::all_of(eos.begin(), eos.end(), validToken) ||
          prompts[0].size() + prompts[1].size() + 2 * maxNewTokens > 256 ||
          std::any_of(prompts.begin(), prompts.end(), [&] (const auto& turn) {
            return turn.empty() || !std::all_of(turn.begin(), turn.end(), validToken);
          }))
        throw std::invalid_argument("invalid frozen Qwen4 reference fixture");
    }
    const auto fourLayerStates = ep ? 22 : 11;
    const auto fortyLayerStates = ep ? 184 : 92;
    if (graph.output_size() != stateCount + 1 ||
        (stateCount != fourLayerStates && stateCount != fortyLayerStates))
      throw std::invalid_argument("expected the four-layer or forty-layer Qwen4 toy graph");
    const auto layerCount = stateCount == fourLayerStates ? 4 : 40;
    const auto comparisonCount = frozenInputs ? 0 : layerCount * (ep ? 4 : 3);
    const auto originalOutputCount = graph.output_size();
    for (const auto& value : graph.value_info()) {
      const auto separator = value.name().find('.');
      if (separator == std::string::npos) continue;
      const auto tensor = value.name().substr(separator + 1);
      if (!frozenInputs && (tensor == "partial0" || tensor == "partial1" ||
                            tensor == "routed0" || tensor == "routed1"))
        *graph.add_output() = value;
    }
    if (graph.output_size() != originalOutputCount + comparisonCount)
      throw std::invalid_argument("toy stack lacks some rank partial or SUM output ports");
    std::map<std::string, std::string> observedNames;
    if (ppCapture) {
      if (ep || layerCount != 40) throw std::invalid_argument("capture requires the cut20 graph");
      for (const std::string name : {"layer19.hidden0", "ple_input_ids", "position_ids"})
        observedNames.emplace(name, name);
      for (const auto& value : graph.value_info()) {
        if (observedNames.count(value.name()) != 0) *graph.add_output() = value;
      }
      if (frozenInputs) {
        const auto head = std::find_if(graph.initializer().begin(), graph.initializer().end(),
          [] (const auto& value) { return value.name() == "lm_head.weight"; });
        if (head == graph.initializer().end() || head->dims_size() != 2 || head->dims(1) <= 0)
          throw std::runtime_error("compiled source does not declare the PP2 hidden width");
        const auto add = [&] (const std::string& name, int elementType,
                              std::initializer_list<std::int64_t> shape) {
          if (std::any_of(graph.output().begin(), graph.output().end(),
              [&] (const auto& value) { return value.name() == name; }))
            return;
          auto& value = *graph.add_output();
          value.set_name(name);
          auto& tensor = *value.mutable_type()->mutable_tensor_type();
          tensor.set_elem_type(elementType);
          for (const auto extent : shape) {
            auto* dimension = tensor.mutable_shape()->add_dim();
            if (extent == -1) dimension->set_dim_param("seq");
            else dimension->set_dim_value(extent);
          }
        };
        add("layer19.hidden0", onnx::TensorProto::FLOAT, {-1, 4, head->dims(1)});
        add("ple_input_ids", onnx::TensorProto::INT64, {-1});
        add("position_ids", onnx::TensorProto::INT64, {4, -1});
      }
    }
    if (epCapture) {
      const std::string_view kind(argv[argc - 1]);
      if (ep || (kind != "partials" && kind != "sums"))
        throw std::invalid_argument("EP2 capture requires a FULL reference and partials or sums");
      const auto name = kind == "partials" ? ".partial" : ".routed";
      for (int layer = 0; layer < layerCount; ++layer) {
        const auto port = "layer" + std::to_string(layer) + name;
        observedNames.emplace(port + '0', port + '0');
        observedNames.emplace(port + '1', port + (kind == "partials" ? '1' : '0'));
      }
      if (frozenInputs) {
        std::set<std::string> exports;
        for (const auto& [_, source] : observedNames) exports.insert(source);
        for (const auto& value : graph.value_info()) {
          if (exports.erase(value.name()) != 0) *graph.add_output() = value;
        }
        if (!exports.empty()) throw std::invalid_argument("missing expert reference output ports");
      }
    }
    const auto replayOutputCount = originalOutputCount + comparisonCount;
    if (compiled && !frozenInputs) {
      auto& mixed = *graph.add_output();
      mixed.set_name("final.mixed");
      auto& tensor = *mixed.mutable_type()->mutable_tensor_type();
      tensor.set_elem_type(onnx::TensorProto::FLOAT);
      tensor.mutable_shape()->add_dim()->set_dim_param("seq");
      tensor.mutable_shape()->add_dim()->set_dim_value(64);
    }
    const auto initializerPath = std::filesystem::absolute(argv[1]).parent_path() / "model.onnx.data";
    std::vector<char> initializer;
    if (!frozenInputs && std::filesystem::exists(initializerPath)) {
      std::ifstream file(initializerPath, std::ios::binary);
      initializer.assign(std::istreambuf_iterator<char>(file), {});
      if (initializer.empty()) throw std::invalid_argument("toy initializer file is empty");
    }
    const auto head = compiled && !frozenInputs ? readCompiledHead(graph, initializer)
                                                : std::vector<float>{};
    double maxHeadError = 0;
    Ort::Env environment(ORT_LOGGING_LEVEL_ERROR, "qwen4-stack-reference");
    Ort::SessionOptions options;
    options.SetIntraOpNumThreads(1).RegisterCustomOpsLibrary(argv[2]);
    if (!initializer.empty()) {
      options.AddExternalInitializersFromFilesInMemory(
        {ORT_TSTR("model.onnx.data")}, {initializer.data()}, {initializer.size()});
    }
    std::unique_ptr<ReplayGraphFile> replayGraph;
    Ort::Session session{nullptr};
    if (frozenInputs) {
      // The full checkpoint is file-backed. ORT locates external ranges relative to the source.
      options.SetGraphOptimizationLevel(ORT_ENABLE_BASIC).DisableMemPattern().DisableCpuMemArena();
      options.AddConfigEntry("session.disable_prepacking", "1");
      auto source = std::filesystem::path(argv[1]);
      if (ppCapture || epCapture) {
        replayGraph = std::make_unique<ReplayGraphFile>(source, model);
        source = replayGraph->path();
      }
      session = Ort::Session(environment, source.c_str(), options);
    }
    else {
      const auto modelBytes = model.SerializeAsString();
      session = Ort::Session(environment, modelBytes.data(), modelBytes.size(), options);
    }
    Ort::AllocatorWithDefaultOptions allocator;
    auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    using Values = std::vector<Ort::Value>;
    std::vector<Ort::AllocatedStringPtr> names;
    std::vector<const char*> inputNames, outputNames;
    std::vector<std::vector<std::int64_t>> inputShapes;
    std::vector<ONNXTensorElementDataType> inputTypes;
    for (std::size_t i = 0; i < session.GetInputCount(); ++i) {
      names.push_back(session.GetInputNameAllocated(i, allocator));
      inputNames.push_back(names.back().get());
      auto type = session.GetInputTypeInfo(i);
      const auto tensor = type.GetTensorTypeAndShapeInfo();
      auto shape = tensor.GetShape();
      std::replace(shape.begin(), shape.end(), std::int64_t{-1}, std::int64_t{0});
      inputShapes.push_back(std::move(shape));
      inputTypes.push_back(tensor.GetElementType());
    }
    std::map<std::string, std::size_t> outputIndex;
    for (std::size_t i = 0; i < session.GetOutputCount(); ++i) {
      names.push_back(session.GetOutputNameAllocated(i, allocator));
      outputNames.push_back(names.back().get());
      outputIndex.emplace(names.back().get(), i);
    }
    if (inputNames.size() != static_cast<std::size_t>(stateCount + 1) ||
        outputNames.size() != static_cast<std::size_t>(graph.output_size()) ||
        std::string(inputNames[0]) != "input_ids")
      throw std::runtime_error("toy state cardinality mismatch");
    const auto logitsIndex = outputIndex.at("logits");
    std::int64_t initialPleToken = 255;
    if (frozenInputs) {
      const auto config = std::find_if(graph.initializer().begin(), graph.initializer().end(),
        [] (const auto& value) { return value.name() == "layer1.ple.ngram"; });
      if (config == graph.initializer().end() || config->int64_data_size() != 8)
        throw std::runtime_error("compiled graph lacks the PLE configuration");
      initialPleToken = config->int64_data(1);
    }
    std::vector<std::size_t> successor{0};
    std::set<std::size_t> stateOutputIndices;
    for (std::size_t i = 1; i < inputNames.size(); ++i) {
      std::string name(inputNames[i]);
      const auto pos = name.find("raw_past");
      if (pos != name.npos) name.replace(pos, 8, "raw_next");
      else name += ".next";
      const auto index = outputIndex.at(name);
      if (index == logitsIndex || !stateOutputIndices.insert(index).second)
        throw std::runtime_error("invalid toy state successor " + name);
      successor.push_back(index);
    }
    const auto run = [&] (std::vector<std::int64_t> tokens, const Values* previous = nullptr) {
      std::vector<std::vector<float>> floatStorage(inputNames.size());
      std::vector<std::vector<std::int64_t>> intStorage(inputNames.size());
      Values inputs;
      const std::vector<std::int64_t> tokenShape{1, static_cast<std::int64_t>(tokens.size())};
      inputs.push_back(Ort::Value::CreateTensor<std::int64_t>(memory, tokens.data(), tokens.size(),
                                                       tokenShape.data(), tokenShape.size()));
      float empty = 0;
      for (std::size_t i = 1; i < inputNames.size(); ++i) {
        const Ort::Value* old = previous ? &previous->at(successor[i]) : nullptr;
        auto shape = old ? old->GetTensorTypeAndShapeInfo().GetShape() : inputShapes[i];
        const auto count = std::accumulate(shape.begin(), shape.end(), std::size_t{1},
          [] (auto current, auto extent) { return current * extent; });
        if (inputTypes[i] == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) {
          if (std::string(inputNames[i]).find(".ple.recent.") == std::string::npos || count != 2)
            throw std::runtime_error("unrecognized toy integer state");
          auto& data = intStorage[i];
          data.resize(count, initialPleToken);
          if (old) std::copy_n(old->GetTensorData<std::int64_t>(), count, data.begin());
          inputs.push_back(Ort::Value::CreateTensor<std::int64_t>(memory, data.data(), count,
                                                           shape.data(), shape.size()));
        }
        else {
          if (inputTypes[i] != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT)
            throw std::runtime_error("unrecognized toy floating state");
          auto& data = floatStorage[i];
          data.resize(count, 0);
          if (old && count > 0) std::copy_n(old->GetTensorData<float>(), count, data.begin());
          inputs.push_back(Ort::Value::CreateTensor<float>(
            memory, count ? data.data() : &empty, count, shape.data(), shape.size()));
        }
      }
      auto out = session.Run(Ort::RunOptions{nullptr}, inputNames.data(), inputs.data(),
                             inputs.size(), outputNames.data(), outputNames.size());
      if (out[logitsIndex].GetTensorTypeAndShapeInfo().GetShape() !=
          std::vector<std::int64_t>{tokenShape[1], vocabulary}) {
        throw std::runtime_error("wrong reference logits shape");
      }
      if (!head.empty()) {
        checkCompiledHead(head, out[outputIndex.at("final.mixed")], out[logitsIndex],
                          tokenShape[1], maxHeadError);
      }
      return out;
    };
    const auto check = [&] (const Values& actual, const Values& expected, bool afterAppend) {
      double maxAbs = 0;
      for (int i = 0; i < replayOutputCount; ++i) {
        const bool state = stateOutputIndices.count(i) != 0;
        if (state && !afterAppend) continue;
        const auto a = actual[i].GetTensorTypeAndShapeInfo();
        const auto b = expected[i].GetTensorTypeAndShapeInfo();
        auto shape = a.GetShape();
        const auto shift = !state && afterAppend ? a.GetElementCount() : 0;
        if (!state) {
          if (shape.empty() || shape.front() != 2)
            throw std::runtime_error("wrong toy token extent " + std::string(outputNames[i]));
          shape.front() = 4;
        }
        if (a.GetElementType() != b.GetElementType() || shape != b.GetShape())
          throw std::runtime_error("wrong comparison shape " + std::string(outputNames[i]));
        if (a.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) {
          const auto* values = actual[i].GetTensorData<std::int64_t>();
          if (!std::equal(values, values + a.GetElementCount(),
                          expected[i].GetTensorData<std::int64_t>()))
            throw std::runtime_error("integer state differs");
        }
        else {
          const auto* x = actual[i].GetTensorData<float>();
          const auto* y = expected[i].GetTensorData<float>() + shift;
          for (std::size_t k = 0; k < a.GetElementCount(); ++k) {
            const double abs = std::abs(static_cast<double>(x[k]) - y[k]);
            if (!std::isfinite(abs) || abs > 2e-7 + 2e-5 * std::abs(y[k]))
              throw std::runtime_error(std::string(outputNames[i]) + " differs at " +
                                       std::to_string(k) + ": " + std::to_string(abs));
            maxAbs = std::max(maxAbs, abs);
          }
        }
      }
      return maxAbs;
    };
    if (!frozenInputs) {
      const auto initial = run({5, 7});
      const auto actual = run({8, 9}, &initial);
      const auto replay = run({5, 7, 8, 9});
      const auto reset = run({8, 9});
      const auto* actualLogits = actual[logitsIndex].GetTensorData<float>();
      if (std::equal(actualLogits, actualLogits + 2 * vocabulary,
                     reset[logitsIndex].GetTensorData<float>()))
        throw std::runtime_error("toy logits do not depend on prior state");
      std::cout << "states checked " << stateCount << ", rank partials and sums checked "
                << comparisonCount << ", replay maxabs "
                << std::max(check(initial, replay, false), check(actual, replay, true)) << '\n';
    }
    std::vector<std::int64_t> history;
    constexpr std::array<std::array<std::int64_t, 3>, 2> TOKENS_FOUR{
      {{98, 135, 206}, {187, 81, 163}}};
    constexpr std::array<std::array<std::int64_t, 3>, 2> TOKENS_FORTY{
      {{207, 114, 39}, {96, 113, 33}}};
    constexpr std::array<std::array<std::int64_t, 3>, 2> TOKENS_COMPILED{
      {{238, 236, 60}, {156, 241, 236}}};
    const auto& expected = compiled ? TOKENS_COMPILED : layerCount == 4 ? TOKENS_FOUR : TOKENS_FORTY;
    auto capture = readCaptures(firstCapture, captureEnd, argv);
    std::size_t captureTensors = 0;
    double captureError = 0;
    const auto checkEpoch = [&] (const Values& full, std::size_t suffixTokens) {
      if (!haveCaptures) return;
      const auto& epoch = capture.at(history.size());
      const auto compare = [&] (const std::string& name, std::size_t index, bool state) {
        const auto& observed = epoch.at(name);
        const bool rank1 = name.back() == '1';
        const bool stage1 = name == "logits" ||
          (state && std::stoi(name.substr(5, name.find('.') - 5)) >= 20);
        const std::string role = epCapture ? (rank1 ? "/Layer/Tensor/Rank/1" : "/Layer/Tensor/Rank/0")
          : (ppCapture && stage1 ? "/Layer/Stage/1" : "/Layer/Stage/0");
        if (observed.role != role) throw std::runtime_error("capture owner differs for " + name);
        captureError = std::max(captureError,
          compareCapture(name, observed.tensor, full.at(index), suffixTokens, state));
        ++captureTensors;
      };
      for (std::size_t i = 1; i < inputNames.size(); ++i) {
        std::string name(inputNames[i]);
        if (epCapture && compiled && (name.size() < 3 || name.compare(name.size() - 3, 3, ".r0") != 0))
          name += ".r0";
        compare(name, successor[i], true);
        if (epCapture) {
          if (name.size() < 3 || name.compare(name.size() - 3, 3, ".r0") != 0)
            throw std::runtime_error("unexpected FULL state port " + name);
          name.back() = '1';
          compare(name, successor[i], true);
        }
      }
      compare("logits", logitsIndex, false);
      for (const auto& [name, reference] : observedNames)
        compare(name, outputIndex.at(reference), false);
      const auto count = inputNames.size() + observedNames.size() + (epCapture ? stateCount : 0);
      if (epoch.size() != count)
        throw std::runtime_error("unexpected Provider capture ports");
      capture.erase(history.size());
    };
    for (std::size_t turn = 0; turn < prompts.size(); ++turn) {
      const auto& prompt = prompts[turn];
      history.insert(history.end(), prompt.begin(), prompt.end());
      std::cout << "greedy tokens:";
      std::size_t suffix = prompt.size();
      for (std::size_t step = 0; step < maxNewTokens; ++step) {
        const auto full = run(history);
        checkEpoch(full, suffix);
        const auto* last = full[logitsIndex].GetTensorData<float>() + (history.size() - 1) * vocabulary;
        const auto token = std::max_element(last, last + vocabulary) - last;
        if (!frozenInputs && token != expected[turn][step])
          throw std::runtime_error("frozen full-history toy token differs");
        std::cout << ' ' << token;
        history.push_back(token);
        suffix = 1;
        if (eos.count(token) != 0) break;
      }
      if (haveCaptures) checkEpoch(run(history), 1);
      std::cout << '\n';
    }
    if (!capture.empty()) throw std::runtime_error("unexpected capture epochs");
    if (!head.empty())
      std::cout << "compiled vocabulary head FP64 reference maxabs " << maxHeadError << '\n';
    if (haveCaptures)
      std::cout << "Provider capture tensors checked " << captureTensors
                << ", maxabs " << captureError << '\n';
  }
  catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
