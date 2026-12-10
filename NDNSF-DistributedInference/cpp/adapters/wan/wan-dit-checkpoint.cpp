#include "wan-video-block.hpp"

#include "wan-checkpoint.hpp"
#include "wan-feed-forward.hpp"
#include "wan-patch-embedding.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

namespace ndnsf::di::wan {
namespace {

std::uint64_t
offsetOf(const onnx::TensorProto& tensor)
{
  for (const auto& attribute : tensor.external_data()) {
    if (attribute.key() == "offset") return std::stoull(attribute.value());
  }
  throw std::logic_error("Wan checkpoint slice has no sidecar offset");
}

void
declarePort(onnx::ValueInfoProto& port, const char* name, std::int64_t tokens, std::int64_t width,
            bool dynamicTokens)
{
  port.set_name(name);
  auto& tensor = *port.mutable_type()->mutable_tensor_type();
  tensor.set_elem_type(onnx::TensorProto::FLOAT);
  auto& shape = *tensor.mutable_shape();
  shape.add_dim()->set_dim_value(1);
  if (dynamicTokens) shape.add_dim()->set_dim_param("valid_tokens");
  else shape.add_dim()->set_dim_value(tokens);
  shape.add_dim()->set_dim_value(width);
}

onnx::NodeProto&
emit(onnx::GraphProto& graph, const char* op, const char* output,
     std::initializer_list<const char*> inputs)
{
  auto& node = *graph.add_node();
  node.set_name(output);
  node.set_op_type(op);
  for (const auto* input : inputs) node.add_input(input);
  node.add_output(output);
  return node;
}

void
emitCast(onnx::GraphProto& graph, const std::string& output, const std::string& input,
         onnx::TensorProto::DataType type)
{
  auto& to = *emit(graph, "Cast", output.c_str(), {input.c_str()}).add_attribute();
  to.set_name("to");
  to.set_type(onnx::AttributeProto::INT);
  to.set_i(type);
}

using Matrix = std::pair<onnx::TensorProto, onnx::TensorProto>;

onnx::ModelProto
linearGraph(const Matrix& first, std::int64_t tokens, const Matrix* second = nullptr,
            const onnx::TensorProto* gain = nullptr, bool dynamicTokens = false)
{
  onnx::ModelProto model;
  model.set_ir_version(9);
  model.add_opset_import()->set_version(20);
  auto& graph = *model.mutable_graph();
  graph.set_name("wan-checkpoint-projection");
  declarePort(*graph.add_input(), "input", tokens, first.first.dims(0), dynamicTokens);
  declarePort(*graph.add_output(), "output", tokens,
              second ? second->first.dims(1) : first.first.dims(1), dynamicTokens);
  const auto add = [&](const onnx::TensorProto& parameter, const char* label) {
    auto& tensor = *graph.add_initializer();
    tensor = parameter;
    tensor.set_name(label);
  };
  add(first.first, "weight");
  add(first.second, "bias");
  emit(graph, "MatMul", "linear", {"input", "weight"});
  emit(graph, "Add", second || gain ? "biased" : "output", {"linear", "bias"});
  if (second) {
    add(second->first, "down-weight");
    add(second->second, "down-bias");
    auto& approximate = *emit(graph, "Gelu", "activated", {"biased"}).add_attribute();
    approximate.set_name("approximate");
    approximate.set_type(onnx::AttributeProto::STRING);
    approximate.set_s("tanh");
    emit(graph, "MatMul", "contracted", {"activated", "down-weight"});
    emit(graph, "Add", "output", {"contracted", "down-bias"});
  }
  if (gain) {
    auto& axes = *graph.add_initializer();
    axes.set_name("axes");
    axes.set_data_type(onnx::TensorProto::INT64);
    axes.add_dims(1);
    axes.add_int64_data(-1);
    auto& epsilon = *graph.add_initializer();
    epsilon.set_name("epsilon");
    epsilon.set_data_type(onnx::TensorProto::FLOAT);
    epsilon.add_float_data(1e-6F);
    add(*gain, "gain");
    emit(graph, "Mul", "squares", {"biased", "biased"});
    emit(graph, "ReduceMean", "mean", {"squares", "axes"});
    emit(graph, "Add", "stabilized", {"mean", "epsilon"});
    emit(graph, "Sqrt", "rms", {"stabilized"});
    emit(graph, "Div", "normalized", {"biased", "rms"});
    emit(graph, "Mul", "output", {"normalized", "gain"});
  }
  return model;
}

void
lowerCheckpointMatrixOperands(VideoDenoiserLayout& layout,
                              const std::set<std::uint64_t>& physicalMatrices,
                              const std::set<std::uint64_t>& fp64KeyWeights,
                              const std::set<std::uint64_t>& fp64KeyBiases,
                              const WanCheckpoint& checkpoint,
                              const std::map<std::uint64_t, onnx::TensorProto>& scaleByOffset)
{
  auto& graph = *layout.model.mutable_graph();
  std::set<std::string> remaining;
  std::set<std::string> quantized;
  std::map<std::string, std::int64_t> keyWeights;
  std::map<std::string, std::int64_t> keyBiases;
  for (auto& tensor : *graph.mutable_initializer()) {
    if (tensor.data_location() != onnx::TensorProto::EXTERNAL) continue;
    const auto offset = offsetOf(tensor);
    if (physicalMatrices.count(offset) != 0) {
      if (tensor.dims_size() != 2 || !remaining.insert(tensor.name()).second)
        throw std::logic_error("invalid Wan DiT checkpoint matrix operand");
      if (tensor.data_type() == onnx::TensorProto::INT8) {
        if (fp64KeyWeights.count(offset) != 0 || scaleByOffset.find(offset) == scaleByOffset.end())
          throw std::logic_error("Wan DiT INT8 checkpoint matrix has no usable scale");
        quantized.insert(tensor.name());
      }
      else if (tensor.data_type() != onnx::TensorProto::FLOAT) {
        throw std::logic_error("Wan DiT checkpoint matrix has an unsupported dtype");
      }
      tensor.mutable_dims()->SwapElements(0, 1);
      if (fp64KeyWeights.count(offset) != 0 && tensor.data_type() == onnx::TensorProto::FLOAT)
        keyWeights.emplace(tensor.name(), tensor.dims(0));
    }
    if (fp64KeyBiases.count(offset) != 0 && tensor.data_type() == onnx::TensorProto::FLOAT &&
        tensor.dims_size() == 1)
      keyBiases.emplace(tensor.name(), tensor.dims(0));
  }
  if (remaining.size() != physicalMatrices.size())
    throw std::logic_error("Wan DiT checkpoint matrix is not present in the lowered graph");
  if (keyWeights.size() != fp64KeyWeights.size() || keyBiases.size() != fp64KeyBiases.size())
    throw std::logic_error("Wan FP64 self-attention key operands must remain FP32 slices");
  const auto matrixNames = remaining;

  google::protobuf::RepeatedPtrField<onnx::NodeProto> nodes;
  nodes.Swap(graph.mutable_node());
  std::vector<std::uint64_t> starts;
  for (int i = 0; i < nodes.size(); ++i) {
    auto& node = *nodes.Mutable(i);
    starts.push_back(graph.node_size());
    std::int64_t keyWidth = 0;
    for (int port = 0; port < node.input_size(); ++port) {
      const auto& name = node.input(port);
      if (matrixNames.count(name) == 0) continue;
      if (node.op_type() != "MatMul" || port != 1 || remaining.erase(name) != 1)
        throw std::logic_error("Wan DiT checkpoint matrix requires one MatMul consumer");
      const auto transpose = name + "/checkpoint-transpose";
      std::string source = name;
      if (quantized.count(name) != 0) {
        // Keep the checkpoint orientation: dequantize after the dim swap, before the
        // transpose the cuts consume, so per-output-channel scales stay on axis 1.
        const auto matrix = std::find_if(graph.initializer().begin(), graph.initializer().end(),
                                         [&] (const auto& value) { return value.name() == name; });
        if (matrix == graph.initializer().end())
          throw std::logic_error("Wan DiT INT8 matrix initializer disappeared");
        const auto found = scaleByOffset.find(offsetOf(*matrix));
        if (found == scaleByOffset.end())
          throw std::logic_error("Wan DiT INT8 matrix scale slice is missing");
        const auto scaleName = "ndnsf-wan-scale/" + std::to_string(offsetOf(found->second));
        *graph.add_initializer() = found->second;
        graph.mutable_initializer()->Mutable(graph.initializer_size() - 1)->set_name(scaleName);
        const std::int64_t axisIndex = found->second.dims(0) == matrix->dims(1) ? 1 : 0;
        source = name + ".dequantized";
        auto& dequantized =
          emit(graph, "DequantizeLinear", source.c_str(), {name.c_str(), scaleName.c_str()});
        auto& axis = *dequantized.add_attribute();
        axis.set_name("axis");
        axis.set_type(onnx::AttributeProto::INT);
        axis.set_i(axisIndex);
      }
      auto& permutation =
        *emit(graph, "Transpose", transpose.c_str(), {source.c_str()}).add_attribute();
      permutation.set_name("perm");
      permutation.set_type(onnx::AttributeProto::INTS);
      permutation.add_ints(1);
      permutation.add_ints(0);
      if (const auto key = keyWeights.find(name); key != keyWeights.end())
        keyWidth = key->second;
      node.set_input(port, transpose);
    }
    if (keyWidth == 0) {
      *graph.add_node() = std::move(node);
      continue;
    }

    if (node.input_size() != 2 || node.output_size() != 1 || !node.domain().empty() ||
        node.attribute_size() != 0 || i + 1 == nodes.size())
      throw std::logic_error("invalid Wan FP64 self-attention key MatMul");
    const auto& add = nodes.Get(++i);
    if (add.op_type() != "Add" || add.input_size() != 2 || add.output_size() != 1 ||
        !add.domain().empty() || add.attribute_size() != 0 || add.input(0) != node.output(0))
      throw std::logic_error("Wan FP64 self-attention key MatMul must be followed by its bias");
    const auto bias = keyBiases.find(add.input(1));
    if (bias == keyBiases.end() || bias->second != keyWidth)
      throw std::logic_error("Wan FP64 self-attention key requires one bias slice per rank");
    keyBiases.erase(bias);

    const auto prefix = node.output(0) + "/fp64/";
    const auto input = prefix + "input";
    const auto weight = prefix + "weight";
    const auto biasValue = prefix + "bias";
    const auto linear = prefix + "linear";
    const auto projected = prefix + "projected";
    // Match the verified accumulation order and round once before the original RMS graph.
    emitCast(graph, input, node.input(0), onnx::TensorProto::DOUBLE);
    emitCast(graph, weight, node.input(1), onnx::TensorProto::DOUBLE);
    emitCast(graph, biasValue, add.input(1), onnx::TensorProto::DOUBLE);
    emit(graph, "MatMul", linear.c_str(), {input.c_str(), weight.c_str()});
    starts.push_back(graph.node_size());
    emit(graph, "Add", projected.c_str(), {linear.c_str(), biasValue.c_str()});
    emitCast(graph, add.output(0), projected, onnx::TensorProto::FLOAT);
  }
  starts.push_back(graph.node_size());
  if (!remaining.empty())
    throw std::logic_error("Wan DiT checkpoint matrix has no consumer");
  if (!keyBiases.empty())
    throw std::logic_error("Wan FP64 self-attention key bias has no consumer");

  for (auto& entry : layout.tensorParallel.entries) {
    std::vector<std::uint64_t> translated;
    for (const auto old : entry.second.nodeIndices) {
      for (auto i = starts.at(old); i < starts.at(old + 1); ++i) translated.push_back(i);
    }
    entry.second.nodeIndices = std::move(translated);
  }
  for (auto& end : layout.blockEnds) end = starts.at(end);
}

} // namespace

CheckpointDenoiser
lowerWan21Denoiser(const WanCheckpoint& checkpoint, const WanDenoiserGeometry& shape,
                   const NativeStageLayout& stage,
                   const std::optional<WanDenoiserTensorSplit>& tensorSplit)
{
  const auto& parameters = checkpoint.parameters();
  constexpr std::size_t FIXED_PARAMETERS = 15;
  constexpr std::size_t PARAMETERS_PER_BLOCK = 27;
  constexpr auto LIMIT = std::numeric_limits<std::int64_t>::max();
  if (parameters.size() < FIXED_PARAMETERS + PARAMETERS_PER_BLOCK ||
      (parameters.size() - FIXED_PARAMETERS) % PARAMETERS_PER_BLOCK != 0 ||
      shape.heads < 2 || shape.textTokens <= 0 || shape.grid.height > LIMIT / 2 ||
      shape.grid.width > LIMIT / 2 || shape.grid.height <= 0 || shape.grid.width <= 0)
    throw std::invalid_argument("invalid Wan DiT checkpoint or geometry");
  const auto count = (parameters.size() - FIXED_PARAMETERS) / PARAMETERS_PER_BLOCK;
  std::size_t tensorBegin = 0;
  std::size_t tensorEnd = count;
  std::optional<std::uint64_t> tensorHeadPrefix;
  if (tensorSplit) {
    tensorHeadPrefix = resolveWanTwoWayPrefix(shape.heads, tensorSplit->weights);
    if (tensorSplit->stageIndex) {
      const auto prefix = tensorSplit->pipelineWeights ?
        resolveWanTwoWayPrefix(count, *tensorSplit->pipelineWeights) : tensorSplit->prefixBlocks;
      if (prefix == 0 || prefix >= count || *tensorSplit->stageIndex > 1)
        throw std::invalid_argument("Wan tensor split has an invalid hybrid stage");
      if (*tensorSplit->stageIndex == 0)
        tensorEnd = prefix;
      else
        tensorBegin = prefix;
    }
  }
  std::string fp64Key;
  if (shape.fp64SelfKeyProjectionBlock) {
    if (*shape.fp64SelfKeyProjectionBlock >= count)
      throw std::invalid_argument("Wan FP64 self-attention key block index exceeds the checkpoint");
    fp64Key = "blocks." + std::to_string(*shape.fp64SelfKeyProjectionBlock) + ".self_attn.k.";
  }
  const auto fp64WeightName = fp64Key + "weight";
  const auto fp64BiasName = fp64Key + "bias";

  auto sidecar = std::make_shared<WanCheckpointSidecar>(nullptr);
  std::set<std::string> bound;
  std::set<std::string> linearNames;
  std::set<std::uint64_t> physicalMatrices;
  std::set<std::uint64_t> fp64KeyWeights;
  std::set<std::uint64_t> fp64KeyBiases;
  const auto get = [&](const std::string& name) -> const onnx::TensorProto& {
    const auto found = parameters.find(name);
    if (found == parameters.end() || !bound.insert(name).second)
      throw std::invalid_argument("missing or repeated Wan DiT checkpoint key: " + name);
    return found->second;
  };
  // Shards may reuse physical offsets. A logical TensorProto's location also
  // participates in the lookup, independently of its fragment-local name.
  std::map<std::vector<std::string>, std::string> sourceNames;
  const auto coordinate = [](const onnx::TensorProto& tensor) {
    std::vector<std::string> values;
    for (const auto& field : tensor.external_data()) values.push_back(field.value());
    return values;
  };
  const auto bind = [&](const std::string& name) -> const onnx::TensorProto& {
    const auto& tensor = get(name);
    sourceNames.emplace(coordinate(tensor), name);
    return tensor;
  };
  const auto matrix = [&](const std::string& prefix) {
    auto weight = bind(prefix + ".weight");
    if (weight.dims_size() != 2)
      throw std::invalid_argument("Wan DiT linear weight must be a matrix");
    weight.mutable_dims()->SwapElements(0, 1);
    linearNames.insert(weight.name());
    return Matrix{std::move(weight), bind(prefix + ".bias")};
  };
  std::map<std::uint64_t, onnx::TensorProto> scaleByOffset;
  const WanInitializerAccess material{checkpoint.reader(),
    [&](const auto& tensor, auto axis, auto begin, auto end) {
      const auto& name = sourceNames.at(coordinate(tensor));
      const bool linear = linearNames.count(name) != 0;
      auto result = sidecar->addSlice(checkpoint, name, linear ? 1 - axis : axis, begin, end);
      if (linear) {
        const auto offset = offsetOf(result);
        physicalMatrices.insert(offset);
        if (name == fp64WeightName) fp64KeyWeights.insert(offset);
        const auto weight = checkpoint.parameters().find(name);
        if (weight != checkpoint.parameters().end() &&
            weight->second.data_type() == onnx::TensorProto::INT8) {
          auto scale = axis == 1
            ? sidecar->addSlice(checkpoint, name + ".scale", 0, begin, end)
            : sidecar->addSlice(checkpoint, name + ".scale", 0, 0,
                                static_cast<std::uint64_t>(weight->second.dims(0)));
          scale.set_name("ndnsf-wan-scale/" + std::to_string(offset));
          scaleByOffset.emplace(offset, std::move(scale));
        }
        // The fragments still use logical MatMul dimensions until all cuts are connected.
        result.mutable_dims()->SwapElements(0, 1);
      }
      else if (name == fp64BiasName) {
        fp64KeyBiases.insert(offsetOf(result));
      }
      return result;
    }};

  const auto& patchWeight = bind("patch_embedding.weight");
  (void)bind("patch_embedding.bias");
  if (patchWeight.dims_size() != 5 || patchWeight.dims(0) % shape.heads != 0)
    throw std::invalid_argument("Wan DiT patch width does not match its attention heads");
  auto patch = lowerWan21PatchEmbedding(
    checkpoint, {patchWeight.dims(1), shape.grid.frames, shape.grid.height * 2, shape.grid.width * 2},
    material.slicer);
  const auto textUp = matrix("text_embedding.0");
  const auto textDown = matrix("text_embedding.2");
  auto text = lowerTextEmbedding(linearGraph(textUp, shape.textTokens, &textDown, nullptr, true),
                                  shape.textTokens, material);
  const auto timeUp = matrix("time_embedding.0");
  const auto timeDown = matrix("time_embedding.2");
  const auto timeModulation = matrix("time_projection.1");
  auto time = lowerTimeEmbedding(
    {{{timeUp.first, timeUp.second}, {timeDown.first, timeDown.second},
      {timeModulation.first, timeModulation.second}}}, material);
  const auto prediction = matrix("head.head");
  auto head = lowerVideoHead(shape.grid, bind("head.modulation"), prediction.first,
                             prediction.second, 1e-6F, material);

  const auto width = patchWeight.dims(0) / shape.heads;
  const VideoRotaryTile rotary{shape.grid.frames, shape.grid.height, shape.grid.width,
                               shape.heads, width, 0, shape.grid.paddedTokens,
                               shape.normalizedVideoQueryTile};
  const auto attention = [&](const std::string& prefix, bool video,
                             std::optional<std::uint64_t> firstRankHeads) {
    const auto q = matrix(prefix + "q");
    const auto k = matrix(prefix + "k");
    const auto v = matrix(prefix + "v");
    const auto o = matrix(prefix + "o");
    const auto& gainQ = bind(prefix + "norm_q.weight");
    const auto& gainK = bind(prefix + "norm_k.weight");
    const auto tokens = video ? shape.grid.paddedTokens : shape.textTokens;
    const auto query = linearGraph(q, shape.grid.paddedTokens, nullptr, &gainQ);
    const auto out = linearGraph(o, shape.grid.paddedTokens);
    const auto key = linearGraph(k, tokens, nullptr, &gainK);
    const auto value = linearGraph(v, tokens);
    if (video) {
      return VideoBlockAttention{
        lowerVideoAttentionContext(key, value, rotary, shape.rotaryBytes, material, firstRankHeads),
        lowerVideoAttentionQuery(query, out, rotary, tokens, shape.videoKeyTile,
                                 shape.scoreBytes, shape.rotaryBytes, material, firstRankHeads)};
    }
    return VideoBlockAttention{
      lowerTextAttentionContext(key, value, shape.heads, width, material, firstRankHeads),
      lowerTextAttentionQuery(query, out, shape.heads, width, tokens, shape.textKeyTile,
                              shape.scoreBytes, material, firstRankHeads)};
  };
  std::vector<ConnectedVideoBlock> blocks;
  std::vector<WanDenoiserRankRanges> rankRanges;
  blocks.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    const auto prefix = "blocks." + std::to_string(index) + ".";
    const auto expansion = matrix(prefix + "ffn.0");
    const auto contraction = matrix(prefix + "ffn.2");
    std::optional<std::uint64_t> firstRankHeads;
    std::optional<std::uint64_t> firstRankChannels;
    if (tensorHeadPrefix && index >= tensorBegin && index < tensorEnd) {
      const auto channels = expansion.first.dims(1);
      if (channels < 2)
        throw std::invalid_argument("Wan FFN needs two nonempty channel ranges");
      firstRankHeads = tensorHeadPrefix;
      firstRankChannels = resolveWanTwoWayPrefix(channels, tensorSplit->weights);
      rankRanges.push_back({index, static_cast<std::uint64_t>(shape.heads), *firstRankHeads,
                            static_cast<std::uint64_t>(channels), *firstRankChannels});
    }
    auto ffn = lowerFeedForward(linearGraph(expansion, shape.grid.paddedTokens, &contraction),
                                material, firstRankChannels);
    auto block = lowerVideoBlock(shape.grid.paddedTokens, bind(prefix + "modulation"),
                                 bind(prefix + "norm3.weight"), bind(prefix + "norm3.bias"),
                                 1e-6F, material);
    auto self = attention(prefix + "self_attn.", true, firstRankHeads);
    auto cross = attention(prefix + "cross_attn.", false, firstRankHeads);
    blocks.push_back(connectVideoBlock(std::move(block), std::move(self), std::move(cross),
                                       std::move(ffn), stage));
  }
  if (bound.size() != parameters.size())
    throw std::invalid_argument("Wan DiT checkpoint has unused parameters");
  if (shape.fp64SelfKeyProjectionBlock && (fp64KeyWeights.size() != 2 || fp64KeyBiases.size() != 2))
    throw std::logic_error("Wan FP64 self-attention key requires exactly two rank slices");
  auto layout = connectVideoDenoiser(std::move(patch), std::move(text), std::move(time),
                                    std::move(blocks), std::move(head), shape.grid, stage);
  lowerCheckpointMatrixOperands(layout, physicalMatrices, fp64KeyWeights, fp64KeyBiases,
                                checkpoint, scaleByOffset);
  return {std::move(layout), std::move(sidecar), std::move(rankRanges)};
}

} // namespace ndnsf::di::wan
