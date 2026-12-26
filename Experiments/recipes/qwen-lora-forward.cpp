// Spec 294 offline prefill and PEFT reload on the pinned, unsplit Qwen3-0.6B Q4 export.
#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeTokenizer.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/wan/wan-checkpoint.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-private-checkpoint-file.hpp"

#include <onnx/onnx_pb.h>
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace ndnsf::di;

constexpr char MODEL_DIGEST[] =
  "sha256:d43d836fc5e240df9013733ccd214972c5d21bd9ec47e574e4f1e359cf90aed0";
constexpr char TOKENIZER_DIGEST[] =
  "sha256:e7a95fce95bf5b0946d0ddb3f9d7caa030b7e850bbe92b0edb26bcf563e9f3d5";
constexpr char DOWN_TARGET[] = "model.layers.27.mlp.down_proj";
constexpr char UP_TARGET[] = "model.layers.27.mlp.up_proj";
constexpr char PREV_TARGET[] = "model.layers.26.mlp.down_proj";
constexpr char PREV_RESIDUAL[] = "/model/layers.26/post_attention_layernorm/output_3";
constexpr char PREV_GATED[] = "/model/layers.26/mlp/Mul/output_0";
constexpr char PREV_DOWN[] = "/model/layers.26/mlp/down_proj/MatMul/output_0";
constexpr char UP_INPUT[] = "/model/layers.27/post_attention_layernorm/output_0";
constexpr char UP[] = "/model/layers.27/mlp/up_proj/MatMul/output_0";
constexpr char GATE[] = "/model/layers.27/mlp/act_fn/Mul/output_0";
constexpr char GATED[] = "/model/layers.27/mlp/Mul/output_0";
constexpr char RESIDUAL[] = "/model/layers.27/post_attention_layernorm/output_3";
constexpr char DOWN[] = "/model/layers.27/mlp/down_proj/MatMul/output_0";
constexpr std::int64_t VOCAB = 151936;
constexpr std::array<std::int64_t, 4> LABEL_IDS{32, 33, 34, 35};

struct Feature
{
  const char* name;
  std::int64_t width;
  // Zero selects the last token. Otherwise keep all positions and append the true length.
  std::int64_t paddedLength = 0;
};

std::string
readFile(const fs::path& path, std::size_t limit)
{
  const auto size = fs::file_size(path);
  if (size == 0 || size > limit)
    throw std::invalid_argument("unexpected file size: " + path.string());
  std::string bytes(size, '\0');
  std::ifstream input(path, std::ios::binary);
  if (!input.read(bytes.data(), bytes.size()) || input.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("cannot read exact file: " + path.string());
  return bytes;
}

void
attachAdapter(onnx::GraphProto& graph, const fs::path& directory)
{
  const auto config = nativeParseJson(readFile(directory / "adapter_config.json", 65536), 8);
  const auto& targets = config.at("target_modules");
  const bool upDown = targets == NativeJson::array({DOWN_TARGET, UP_TARGET});
  const bool twoBlocks = targets == NativeJson::array({"down_proj"});
  if (twoBlocks) {
    const auto& layers = config.at("layers_to_transform");
    if (layers != NativeJson::array({26, 27}) || !layers.at(0).is_number_integer() ||
        !layers.at(1).is_number_integer())
      throw std::invalid_argument("expected Qwen down_proj adapters on layers 26 and 27");
  }
  else if (config.contains("layers_to_transform") && !config.at("layers_to_transform").is_null()) {
    throw std::invalid_argument("unexpected layer filter on explicit Qwen LoRA targets");
  }
  if (config.at("base_model_name_or_path") != "Qwen/Qwen3-0.6B" ||
      config.at("peft_type") != "LORA" || config.at("r") != 2 ||
      config.at("lora_alpha") != 4 || config.at("bias") != "none" ||
      (!twoBlocks && !upDown && targets != NativeJson::array({DOWN_TARGET})) ||
      config.value("use_rslora", false) || config.value("use_dora", false) ||
      config.value("fan_in_fan_out", false) || config.value("lora_bias", false) ||
      (config.contains("rank_pattern") && !config.at("rank_pattern").empty()) ||
      (config.contains("alpha_pattern") && !config.at("alpha_pattern").empty()))
    throw std::invalid_argument("incompatible Qwen MLP LoRA configuration");

  constexpr char FILE_NAME[] = "adapter_model.safetensors";
  const auto path = directory / FILE_NAME;
  const auto wire = readFile(path, 128U << 10);
  const NativeAssemblyControl control{
    std::chrono::steady_clock::now() + std::chrono::seconds(30), [] {}, wire.size(), wire.size()};
  const auto source = openNativeCanonicalInitializerFile(path.string(), wire.size(),
                                                         nativePlanningDigest(wire), control);
  // The shared SafeTensors reader verifies non-overlapping exhaustive extents.
  // Require raw F32 storage too, since the reader also supports widening F16/BF16.
  const wan::WanCheckpoint archive({{FILE_NAME, source}});
  std::uint64_t headerBytes = 0;
  std::memcpy(&headerBytes, wire.data(), sizeof(headerBytes));
  const std::size_t projections = upDown || twoBlocks ? 2 : 1;
  if (archive.parameters().size() != 2 * projections || !archive.scales().empty() ||
      wire.size() - sizeof(headerBytes) - headerBytes !=
        projections * 2 * (3072 + 1024) * sizeof(float))
    throw std::invalid_argument("expected one FP32 adapter pair per Qwen target");

  const auto addTransposed = [&] (const std::string& factor, int rows, int columns) {
    const auto name = "base_model.model." + factor + ".weight";
    const auto found = archive.parameters().find(name);
    if (found == archive.parameters().end())
      throw std::invalid_argument("missing adapter matrix: " + name);
    const auto& parameter = found->second;
    if (parameter.data_type() != onnx::TensorProto::FLOAT || parameter.dims_size() != 2 ||
        parameter.dims(0) != rows || parameter.dims(1) != columns)
      throw std::invalid_argument("incorrect adapter shape: " + name);
    const auto tensor = archive.tensorSource(name);
    const auto bytes = tensor->read(0, tensor->size());
    std::vector<float> transposed(rows * columns);
    for (int i = 0; i < rows; ++i) {
      for (int j = 0; j < columns; ++j) {
        float value;
        std::memcpy(&value, bytes.data() + (i * columns + j) * sizeof(float), sizeof(float));
        if (!std::isfinite(value))
          throw std::invalid_argument("non-finite adapter value: " + name);
        transposed[j * rows + i] = value;
      }
    }
    auto* weight = graph.add_initializer();
    weight->set_name(factor + "_T");
    weight->set_data_type(onnx::TensorProto::FLOAT);
    weight->add_dims(columns);
    weight->add_dims(rows);
    weight->set_raw_data(transposed.data(), bytes.size());
  };
  auto* scale = graph.add_initializer();
  scale->set_name("lora_scale");
  scale->set_data_type(onnx::TensorProto::FLOAT);
  scale->add_float_data(4.0f / 2.0f);

  // Apply each adapter to every position. Insert downstream first so that the
  // earlier insertion point keeps its original index in the pinned Q4 graph.
  const auto adapt = [&] (int insert, const std::string& target, const char* input,
                          const char* output, int inputWidth, int outputWidth) {
    addTransposed(target + ".lora_A", 2, inputWidth);
    addTransposed(target + ".lora_B", outputWidth, 2);
    graph.mutable_node(insert)->set_input(1, target + ".adapted");
    const auto append = [&] (const char* op, const std::string& a, const std::string& b,
                             const std::string& result) {
      auto* node = graph.add_node();
      node->set_name(result);
      node->set_op_type(op);
      node->add_input(a);
      node->add_input(b);
      node->add_output(result);
      for (int i = graph.node_size() - 1; i > insert; --i)
        graph.mutable_node()->SwapElements(i, i - 1);
      ++insert;
    };
    append("MatMul", input, target + ".lora_A_T", target + ".hidden");
    append("MatMul", target + ".hidden", target + ".lora_B_T", target + ".delta");
    append("Mul", target + ".delta", "lora_scale", target + ".scaled");
    append("Add", output, target + ".scaled", target + ".adapted");
  };
  const int normIndex = graph.node_size() - 2;
  const auto& norm = graph.node(normIndex);
  if (norm.op_type() != "SkipSimplifiedLayerNormalization" || norm.input_size() != 3 ||
      norm.input(0) != RESIDUAL || norm.input(1) != DOWN)
    throw std::invalid_argument("unexpected Qwen final normalization inputs");
  adapt(normIndex, DOWN_TARGET, GATED, DOWN, 3072, 1024);
  if (upDown) {
    const int productIndex = normIndex - 2;
    const auto& product = graph.node(productIndex);
    if (product.op_type() != "Mul" || product.input_size() != 2 ||
        product.input(0) != GATE || product.input(1) != UP ||
        product.output_size() != 1 || product.output(0) != GATED)
      throw std::invalid_argument("unexpected Qwen up_proj gate product");
    adapt(productIndex, UP_TARGET, UP_INPUT, UP, 1024, 3072);
  }
  else if (twoBlocks) {
    const auto& nodes = graph.node();
    const auto next = std::find_if(nodes.begin(), nodes.end(), [] (const auto& node) {
      return node.name() == "/model/layers.27/input_layernorm/SkipLayerNorm";
    });
    if (next == nodes.end() || next->op_type() != "SkipSimplifiedLayerNormalization" ||
        next->input_size() != 3 || next->input(0) != PREV_RESIDUAL ||
        next->input(1) != PREV_DOWN || next->input(2) != "model.layers.27.input_layernorm.weight")
      throw std::invalid_argument("unexpected Qwen block 27 normalization inputs");
    adapt(static_cast<int>(next - nodes.begin()), PREV_TARGET, PREV_GATED, PREV_DOWN, 3072, 1024);
  }
}

Ort::Session
makeSession(Ort::Env& environment, const fs::path& root, const fs::path& adapter,
            const std::vector<Feature>& features)
{
  auto wire = readFile(root / "source/onnx/model_q4.onnx", 919096585);
  if (nativePlanningDigest(wire) != MODEL_DIGEST)
    throw std::invalid_argument("Qwen source model digest mismatch");
  if (!features.empty() || !adapter.empty()) {
    onnx::ModelProto model;
    if (!model.ParseFromString(wire))
      throw std::invalid_argument("cannot parse Qwen source graph");
    auto& graph = *model.mutable_graph();
    if (!adapter.empty())
      attachAdapter(graph, adapter);
    for (const auto& feature : features) {
      const auto& values = graph.value_info();
      const auto found = std::find_if(values.begin(), values.end(), [&] (const auto& info) {
        return info.name() == feature.name;
      });
      if (found == values.end())
        throw std::invalid_argument("missing Qwen layer activation: " + std::string(feature.name));
      *graph.add_output() = *found;
    }
    if (!model.SerializeToString(&wire))
      throw std::runtime_error("cannot serialize the in-memory Qwen graph");
  }
  Ort::SessionOptions options;
  options.SetIntraOpNumThreads(4);
  options.SetInterOpNumThreads(1);
  return Ort::Session(environment, wire.data(), wire.size(), options);
}

NativeJson
prefill(Ort::Session& session, const qwen::NativeTokenizer& tokenizer,
        const std::string& prompt, const std::vector<Feature>& features)
{
  auto ids = tokenizer.encode(prompt, false);
  if (ids.empty() || ids.size() > 1024)
    throw std::invalid_argument("expected 1 to 1024 prompt tokens");
  const auto length = static_cast<std::int64_t>(ids.size());
  for (const auto& feature : features) {
    if (feature.paddedLength != 0 && length > feature.paddedLength)
      throw std::invalid_argument("prompt exceeds Qwen two-block token capacity");
  }
  const std::array<std::int64_t, 2> shape{1, length};
  std::vector<std::int64_t> mask(length, 1);
  std::vector<std::int64_t> positions(length);
  std::iota(positions.begin(), positions.end(), 0);
  auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  std::vector<Ort::Value> inputs;
  std::vector<std::string> names{"input_ids", "attention_mask", "position_ids"};
  for (auto* data : {ids.data(), mask.data(), positions.data()})
    inputs.push_back(Ort::Value::CreateTensor(memory, data, ids.size(),
                                             shape.data(), shape.size()));

  const std::array<std::int64_t, 4> cacheShape{1, 8, 0, 128};
  float empty = 0;
  for (int layer = 0; layer < 28; ++layer) {
    for (auto suffix : {".key", ".value"}) {
      names.push_back("past_key_values." + std::to_string(layer) + suffix);
      inputs.push_back(Ort::Value::CreateTensor(memory, &empty, 0, cacheShape.data(),
                                               cacheShape.size()));
    }
  }
  std::vector<const char*> inputNames;
  for (const auto& name : names)
    inputNames.push_back(name.c_str());
  std::vector<const char*> outputs{"logits"};
  for (const auto& feature : features)
    outputs.push_back(feature.name);
  const auto values = session.Run(Ort::RunOptions{nullptr}, inputNames.data(), inputs.data(),
                                  inputs.size(), outputs.data(), outputs.size());
  const auto lastRows = [&] (std::size_t index, std::int64_t width, std::int64_t count = 1) {
    const auto info = values.at(index).GetTensorTypeAndShapeInfo();
    if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
        info.GetShape() != std::vector<std::int64_t>{1, length, width})
      throw std::runtime_error("unexpected prefill shape or type: " + std::string(outputs[index]));
    const auto* row = values[index].GetTensorData<float>() + (length - count) * width;
    if (!std::all_of(row, row + count * width, [] (float x) { return std::isfinite(x); }))
      throw std::runtime_error("non-finite prefill output: " + std::string(outputs[index]));
    return row;
  };
  const auto* logits = lastRows(0, VOCAB);
  const auto* best = std::max_element(logits, logits + VOCAB);
  const std::int64_t top = best - logits;
  double sum = 0;
  for (std::int64_t i = 0; i < VOCAB; ++i)
    sum += std::exp(static_cast<double>(logits[i]) - *best);
  NativeJson row = {{"top_id", top}, {"top_text", tokenizer.decode({top}, false)},
                    {"logsumexp", *best + std::log(sum)}, {"logits", NativeJson::array()}};
  for (const auto id : LABEL_IDS)
    row["logits"].push_back(logits[id]);
  if (!features.empty()) {
    // The final activation is a separate check of the frozen Q4 projection.
    std::vector<float> x;
    for (std::size_t i = 0; i + 1 < features.size(); ++i) {
      const auto& feature = features[i];
      const auto count = feature.paddedLength == 0 ? 1 : length;
      const auto* part = lastRows(i + 1, feature.width, count);
      x.insert(x.end(), part, part + count * feature.width);
      if (feature.paddedLength != 0) {
        x.insert(x.end(), (feature.paddedLength - length) * feature.width, 0.0f);
        x.push_back(static_cast<float>(length));
      }
    }
    row["x"] = std::move(x);
    const auto* down = lastRows(features.size(), features.back().width);
    row["down"] = std::vector<float>(down, down + features.back().width);
  }
  return row;
}

} // namespace

int
main(int argc, char** argv)
{
  try {
    std::map<std::string, fs::path> paths;
    bool extractFeatures = false;
    bool upDown = false;
    bool twoBlocks = false;
    for (int i = 1; i < argc; ++i) {
      const std::string option(argv[i]);
      if (option == "--features" && !extractFeatures) {
        extractFeatures = true;
        continue;
      }
      if (option == "--up-down" && !upDown) {
        upDown = true;
        continue;
      }
      if (option == "--two-blocks" && !twoBlocks) {
        twoBlocks = true;
        continue;
      }
      if ((option != "--asset-root" && option != "--input" && option != "--output" &&
           option != "--adapter") || ++i >= argc || !*argv[i] ||
          !paths.emplace(option, argv[i]).second)
        throw std::invalid_argument("invalid or duplicate argument: " + option);
    }
    if (upDown && (!extractFeatures || paths.count("--adapter")))
      throw std::invalid_argument("--up-down requires --features on the frozen model");
    if (twoBlocks && (!extractFeatures || paths.count("--adapter") || upDown))
      throw std::invalid_argument("--two-blocks requires --features alone on the frozen model");
    std::vector<Feature> features;
    if (twoBlocks)
      features = {{PREV_RESIDUAL, 1024, 64}, {DOWN, 1024}};
    else if (upDown)
      features = {{UP_INPUT, 1024}, {GATE, 3072}, {RESIDUAL, 1024}, {DOWN, 1024}};
    else if (extractFeatures)
      features = {{GATED, 3072}, {RESIDUAL, 1024}, {DOWN, 1024}};
    const auto& root = paths.at("--asset-root");
    const auto& output = paths.at("--output");
    if (fs::exists(fs::symlink_status(output)))
      throw std::invalid_argument("output must be a new file");
    const auto input = nativeParseJson(readFile(paths.at("--input"), 8U << 20), 4);
    if (!input.is_array() || input.empty() || input.size() > 512)
      throw std::invalid_argument("expected 1 to 512 input rows");
    const qwen::NativeTokenizer tokenizer((root / "source/tokenizer.json").string(),
                                           TOKENIZER_DIGEST);
    for (std::size_t i = 0; i < LABEL_IDS.size(); ++i) {
      if (tokenizer.encode(std::string(1, "ABCD"[i]), false) !=
          std::vector<std::int64_t>{LABEL_IDS[i]})
        throw std::invalid_argument("unexpected Qwen label token");
    }
    Ort::Env environment(ORT_LOGGING_LEVEL_WARNING, "qwen-lora-forward");
    auto session = makeSession(environment, root, paths["--adapter"], features);
    std::set<std::string> ids;
    NativeJson result{{"token_ids", LABEL_IDS}, {"rows", NativeJson::array()}};
    for (const auto& item : input) {
      const auto id = item.at("id").get<std::string>();
      const auto prompt = item.at("prompt").get<std::string>();
      if (id.empty() || !ids.insert(id).second || prompt.size() > 65536)
        throw std::invalid_argument("empty or duplicate id, or oversized prompt");
      auto row = prefill(session, tokenizer, prompt, features);
      row["id"] = id;
      result.at("rows").push_back(std::move(row));
    }
    auto wire = result.dump();
    wire.push_back('\n');
    if (fs::exists(fs::symlink_status(output)))
      throw std::runtime_error("output appeared during inference");
    ndnsf::di::detail::writePrivateCheckpointBytes(output, wire);
  }
  catch (const std::exception& error) {
    std::cerr << "qwen-lora-forward: " << error.what() << '\n';
    return 1;
  }
  return 0;
}
