#ifndef NDNSF_TESTS_SPEC273_GGUF_FIXTURE_HPP
#define NDNSF_TESTS_SPEC273_GGUF_FIXTURE_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::test::deepseek {

struct Bytes
{
  std::vector<std::uint8_t> value;

  void
  raw(const std::string& text)
  {
    value.insert(value.end(), text.begin(), text.end());
  }

  void
  u32(std::uint32_t number)
  {
    for (unsigned index = 0; index < 4; ++index)
      value.push_back(static_cast<std::uint8_t>(number >> (8 * index)));
  }

  void
  u64(std::uint64_t number)
  {
    for (unsigned index = 0; index < 8; ++index)
      value.push_back(static_cast<std::uint8_t>(number >> (8 * index)));
  }

  void
  string(const std::string& text)
  {
    u64(text.size());
    raw(text);
  }

  void
  scalar(std::uint32_t type, std::uint64_t number)
  {
    u32(type);
    if (type == 0 || type == 1)
      value.push_back(static_cast<std::uint8_t>(number));
    else if (type == 2 || type == 3)
      for (unsigned index = 0; index < 2; ++index)
        value.push_back(static_cast<std::uint8_t>(number >> (8 * index)));
    else if (type == 4 || type == 5 || type == 6)
      u32(static_cast<std::uint32_t>(number));
    else
      u64(number);
  }
};

inline void
writeFile(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes)
{
  std::ofstream output(path, std::ios::binary);
  output.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
  if (!output)
    throw std::runtime_error("could not write GGUF fixture: " + path.string());
}

struct TensorSpec
{
  std::string name;
  std::vector<std::uint64_t> shape;
  std::uint32_t type;
  std::uint64_t offset;
};

inline std::vector<std::uint8_t>
makeShard(const std::vector<TensorSpec>& tensors, bool arrayMetadata = false,
          std::uint32_t version = 3, std::uint64_t dataSize = 512,
          bool duplicateMetadata = false, std::uint64_t blockCount = 0,
          std::uint64_t expertCount = 0, std::uint64_t topK = 0,
          std::uint64_t sharedExperts = 0, std::uint64_t hiddenSize = 0,
          std::uint64_t intermediateSize = 0)
{
  Bytes bytes;
  bytes.raw("GGUF");
  bytes.u32(version);
  bytes.u64(tensors.size());
  bytes.u64((arrayMetadata ? 3 : 2) + (duplicateMetadata ? 1 : 0) +
            (blockCount ? 1 : 0) + (expertCount ? 1 : 0) + (topK ? 1 : 0) +
            (sharedExperts ? 1 : 0) + (hiddenSize ? 1 : 0) + (intermediateSize ? 1 : 0));
  bytes.string("general.alignment");
  bytes.scalar(4, 32);
  bytes.string("split.no");
  bytes.scalar(4, 0);
  if (arrayMetadata) {
    bytes.string("tokenizer.ggml.tokens");
    bytes.u32(9);
    bytes.u32(8);
    bytes.u64(1);
    bytes.string("x");
  }
  if (duplicateMetadata) {
    bytes.string("split.no");
    bytes.scalar(4, 0);
  }
  if (blockCount) {
    bytes.string("deepseek41.block_count");
    bytes.scalar(4, static_cast<std::uint32_t>(blockCount));
  }
  if (expertCount) {
    bytes.string("deepseek41.expert_count");
    bytes.scalar(4, static_cast<std::uint32_t>(expertCount));
    bytes.string("deepseek41.expert_used_count");
    bytes.scalar(4, static_cast<std::uint32_t>(topK));
    bytes.string("deepseek41.expert_shared_count");
    bytes.scalar(4, static_cast<std::uint32_t>(sharedExperts));
    bytes.string("deepseek41.embedding_length");
    bytes.scalar(4, static_cast<std::uint32_t>(hiddenSize));
    bytes.string("deepseek41.expert_feed_forward_length");
    bytes.scalar(4, static_cast<std::uint32_t>(intermediateSize));
  }
  for (const auto& tensor : tensors) {
    bytes.string(tensor.name);
    bytes.u32(static_cast<std::uint32_t>(tensor.shape.size()));
    for (const auto dimension : tensor.shape)
      bytes.u64(dimension);
    bytes.u32(tensor.type);
    bytes.u64(tensor.offset);
  }
  while (bytes.value.size() % 32 != 0)
    bytes.value.push_back(0);
  bytes.value.resize(bytes.value.size() + dataSize, 0);
  return bytes.value;
}

inline std::vector<std::uint8_t>
makePipelineMetadata(const std::vector<std::uint32_t>& ratios,
                     const std::vector<std::uint32_t>& kvSources,
                     const std::vector<std::uint32_t>& indexSources,
                     std::int32_t candidate = -1,
                     std::optional<std::size_t> blockCount = {},
                     bool expertClamp = false, bool withEngram = false,
                     bool withWindowAttention = false, bool withCompressor = false,
                     std::uint32_t contextLength = 32, std::uint32_t slidingWindow = 3,
                     std::uint32_t indexTopK = 2)
{
  Bytes bytes;
  bytes.raw("GGUF");
  bytes.u32(3);
  bytes.u64(0);
  bytes.u64((expertClamp ? 23 : 11) + (withEngram ? 9 : 0) +
            (withWindowAttention ? 10 : 0) + (withCompressor ? 9 : 0));
  bytes.string("deepseek41.block_count");
  bytes.scalar(4, blockCount.value_or(ratios.size()));
  bytes.string("deepseek41.context_length");
  bytes.scalar(4, contextLength);
  bytes.string("tokenizer.ggml.eos_token_id");
  bytes.scalar(4, 1);
  bytes.string("deepseek41.embedding_length");
  bytes.scalar(4, 32);
  bytes.string("deepseek41.hyper_connection.count");
  bytes.scalar(4, expertClamp ? 4 : 2);
  const auto appendArray = [&](const std::string& key, std::uint32_t type, const auto& values) {
    bytes.string(key);
    bytes.u32(9);
    bytes.u32(type);
    bytes.u64(values.size());
    for (const auto value : values) {
      if (type == 10)
        bytes.u64(value);
      else
        bytes.u32(value);
    }
  };
  appendArray("deepseek41.attention.compress_ratios", 5, ratios);
  appendArray("deepseek41.attention.kv_source_layers", 4, kvSources);
  appendArray("deepseek41.attention.indexer.source_layers", 4, indexSources);
  bytes.string("deepseek41.attention.indexer.candidate_source_layer");
  bytes.scalar(5, static_cast<std::uint32_t>(candidate));
  bytes.string("deepseek41.attention.indexer.candidate_block_size");
  bytes.scalar(4, 8);
  bytes.string("deepseek41.attention.indexer.candidate_top_k_blocks");
  bytes.scalar(4, 2);
  if (expertClamp) {
    const auto addFloat = [&](const std::string& key, float value) {
      bytes.string("deepseek41." + key);
      std::uint32_t bits;
      std::memcpy(&bits, &value, sizeof(bits));
      bytes.scalar(6, bits);
    };
    addFloat("swiglu_clamp_exp", 10.0f);
    addFloat("swiglu_clamp_shexp", 4.0f);
    addFloat("expert_weights_scale", 1.5f);
    addFloat("attention.layer_norm_rms_epsilon", 1e-20f);
    addFloat("hyper_connection.epsilon", 1e-6f);
    bytes.string("deepseek41.hyper_connection.sinkhorn_iterations");
    bytes.scalar(4, 20);
    for (const auto& [key, value] : std::map<std::string, std::uint32_t>{
           {"expert_count", 2}, {"expert_used_count", 2}, {"expert_feed_forward_length", 32},
           {"expert_gating_func", 4}, {"expert_shared_count", 1}}) {
      bytes.string("deepseek41." + key);
      bytes.scalar(4, value);
    }
    bytes.string("deepseek41.expert_weights_norm");
    bytes.u32(7);
    bytes.value.push_back(1);
  }
  if (withEngram) {
    appendArray("deepseek41.ple.layers", 4, std::array{0u});
    appendArray("deepseek41.ple.layer_multipliers", 10, std::array{3u, 5u});
    appendArray("deepseek41.ple.head_offsets", 10, std::array{0u});
    appendArray("deepseek41.ple.head_vocab_sizes", 10, std::array{7u});
    appendArray("deepseek41.engram.token_map", 5, std::array{0u, 1u, 2u});
    for (const auto& [key, value] : std::map<std::string, std::uint32_t>{
           {"ple.ngram_size", 2}, {"ple.heads_per_ngram", 1},
           {"embedding_length_per_layer_input", 32}, {"engram.pad_token_id", 0}}) {
      bytes.string("deepseek41." + key);
      bytes.scalar(4, value);
    }
  }
  if (withWindowAttention) {
    for (const auto& [key, value] : std::map<std::string, std::uint32_t>{
           {"attention.head_count", 2}, {"attention.head_count_kv", 1},
           {"attention.key_length", 32}, {"attention.value_length", 32},
           {"attention.q_lora_rank", 8}, {"attention.output_group_count", 2},
           {"attention.output_lora_rank", 8}, {"attention.sliding_window", slidingWindow},
           {"rope.dimension_count", 8}}) {
      bytes.string("deepseek41." + key);
      bytes.scalar(4, value);
    }
    const float base = 10000.0f;
    std::uint32_t bits;
    std::memcpy(&bits, &base, sizeof(bits));
    bytes.string("deepseek41.rope.freq_base");
    bytes.scalar(6, bits);
  }
  if (withCompressor) {
    bytes.string("deepseek41.attention.indexer.head_count");
    bytes.scalar(4, 2);
    bytes.string("deepseek41.attention.indexer.top_k");
    bytes.scalar(4, indexTopK);
    bytes.string("deepseek41.attention.indexer.key_length");
    bytes.scalar(4, 32);
    bytes.string("deepseek41.rope.scaling.original_context_length");
    bytes.scalar(4, 16);
    bytes.string("deepseek41.rope.scaling.type");
    bytes.u32(8);
    bytes.string("yarn");
    for (const auto& [key, value] : std::map<std::string, float>{
           {"attention.compress_rope_freq_base", 160000.0f}, {"rope.scaling.factor", 16.0f},
           {"rope.scaling.yarn_beta_fast", 32.0f}, {"rope.scaling.yarn_beta_slow", 1.0f}}) {
      std::uint32_t bits;
      std::memcpy(&bits, &value, sizeof(bits));
      bytes.string("deepseek41." + key);
      bytes.scalar(6, bits);
    }
  }
  while (bytes.value.size() % 32 != 0)
    bytes.value.push_back(0);
  return bytes.value;
}

inline constexpr std::size_t GGUF_STAGE_FIXTURE_WIDTH = 32;

/** Test-only packing for the embedding and vocabulary-head edge tensors. */
enum class GgufStageEdgePacking
{
  F32,
  Q8_0,
};

/** Which analytical signal the stage fixture exercises. */
enum class GgufStageSignal
{
  Residual,
  WindowMarker,
};

inline void
writeGgufStageEdgeRows(
  std::vector<std::uint8_t>& bytes, std::size_t base,
  const std::array<std::array<float, GGUF_STAGE_FIXTURE_WIDTH>, 3>& rows,
  GgufStageEdgePacking packing)
{
  for (std::size_t row = 0; row < rows.size(); ++row) {
    if (packing == GgufStageEdgePacking::F32) {
      std::memcpy(bytes.data() + base + row * GGUF_STAGE_FIXTURE_WIDTH * sizeof(float),
                  rows[row].data(), GGUF_STAGE_FIXTURE_WIDTH * sizeof(float));
      continue;
    }
    // Q8_0 stores one binary16 scale followed by 32 signed codes.  A unit scale
    // keeps the fixture's small integer weights exactly representable.
    const auto blockBytes = ndnsf::di::deepseek::nativeGgufTypeBlockBytes(
      ndnsf::di::deepseek::GgufTensorType::Q8_0);
    const auto at = base + row * blockBytes;
    const std::uint16_t scale = 0x3c00;
    std::memcpy(bytes.data() + at, &scale, sizeof(scale));
    for (std::size_t i = 0; i < GGUF_STAGE_FIXTURE_WIDTH; ++i) {
      const auto value = std::llround(rows[row][i]);
      if (std::abs(rows[row][i] - static_cast<float>(value)) > 1e-6f ||
          value < -127 || value > 127)
        throw std::invalid_argument("GGUF stage Q8_0 fixture row is not representable");
      bytes[at + sizeof(scale) + i] =
        static_cast<std::uint8_t>(static_cast<std::int8_t>(value));
    }
  }
}

/**
 * Write a three-layer model closed at layer 2 and return the output shard bytes.
 *
 * The window marker signal uses attention in the last layer. This option
 * is available only for F32 edge packing.
 */
inline std::vector<std::uint8_t>
writeGgufStageFixture(const std::filesystem::path& metadata,
                      const std::filesystem::path& weights,
                      const std::filesystem::path& output,
                      GgufStageEdgePacking packing = GgufStageEdgePacking::F32,
                      GgufStageSignal signal = GgufStageSignal::Residual)
{
  constexpr auto WIDTH = GGUF_STAGE_FIXTURE_WIDTH;
  if (signal == GgufStageSignal::WindowMarker &&
      packing != GgufStageEdgePacking::F32)
    throw std::invalid_argument("GGUF window marker fixture requires F32 edge packing");
  writeFile(metadata, makePipelineMetadata({2, 2, 0}, {0}, {0}, -1, {}, true, true, true, true));
  const auto edgeType = packing == GgufStageEdgePacking::Q8_0
    ? ndnsf::di::deepseek::GgufTensorType::Q8_0
    : ndnsf::di::deepseek::GgufTensorType::F32;
  std::vector<TensorSpec> tensors;
  std::size_t dataBytes = 0;
  const auto add = [&](std::string name, std::vector<std::uint64_t> shape,
                       ndnsf::di::deepseek::GgufTensorType type =
                         ndnsf::di::deepseek::GgufTensorType::F32) {
    const auto elements = std::accumulate(shape.begin(), shape.end(), std::uint64_t{1},
                                          std::multiplies<>{});
    tensors.push_back({std::move(name), std::move(shape), static_cast<std::uint32_t>(type),
                       dataBytes});
    const auto bytes = type == ndnsf::di::deepseek::GgufTensorType::Q8_0
      ? (elements / ndnsf::di::deepseek::nativeGgufTypeBlockElements(type)) *
          ndnsf::di::deepseek::nativeGgufTypeBlockBytes(type)
      : elements * sizeof(float);
    dataBytes += (bytes + 31) / 32 * 32;
  };
  for (const auto layer : {0, 1, 2}) {
    const auto base = "blk." + std::to_string(layer) + ".";
    for (const auto proj : {"gate", "up", "down"}) {
      add(base + "ffn_" + proj + "_exps.weight", {WIDTH, WIDTH, 2});
      add(base + "ffn_" + proj + "_shexp.weight", {WIDTH, WIDTH});
    }
    add(base + "ffn_gate_inp.weight", {WIDTH, 2});
    add(base + "exp_probs_b.bias", {2});
    for (const auto side : {"attn", "ffn"}) {
      add(base + "hc_" + side + "_fn.weight", {4 * WIDTH, 24});
      add(base + "hc_" + side + "_scale.weight", {3});
      add(base + "hc_" + side + "_base.weight", {24});
      add(base + side + "_norm.weight", {WIDTH});
    }
    add(base + "attn_q_a.weight", {WIDTH, 8});
    add(base + "attn_q_a_norm.weight", {8});
    add(base + "attn_q_b.weight", {8, 2 * WIDTH});
    add(base + "attn_kv.weight", {WIDTH, WIDTH});
    add(base + "attn_kv_a_norm.weight", {WIDTH});
    add(base + "attn_sinks.weight", {2});
    add(base + "attn_output_a.weight", {WIDTH, 16});
    add(base + "attn_output_b.weight", {16, WIDTH});
  }
  add("blk.0.attn_compressor_kv.weight", {WIDTH, WIDTH});
  add("blk.0.attn_compressor_gate.weight", {WIDTH, WIDTH});
  add("blk.0.attn_compressor_norm.weight", {WIDTH});
  add("blk.0.indexer.attn_k.weight", {WIDTH, WIDTH});
  add("blk.0.indexer.k_norm.weight", {WIDTH});
  add("blk.0.indexer.attn_q_b.weight", {8, 2 * WIDTH});
  add("blk.0.indexer.proj.weight", {WIDTH, 2});
  add("blk.0.engram_kv.weight", {WIDTH, 5 * WIDTH});
  add("blk.0.engram_gate.weight", {WIDTH, 4});
  // Zero-scale rows contribute zero to the analytical fixture output.
  constexpr auto IQ4_NL = ndnsf::di::deepseek::GgufTensorType::IQ4_NL;
  tensors.push_back({ndnsf::di::deepseek::GGUF_ENGRAM_TABLE, {WIDTH, 7},
                     static_cast<std::uint32_t>(IQ4_NL), dataBytes});
  const auto tableBytes = 7 * ndnsf::di::deepseek::nativeGgufTypeBlockBytes(IQ4_NL);
  dataBytes += (tableBytes + 31) / 32 * 32;
  add("token_embd.weight", {WIDTH, 3}, edgeType);
  auto weightBytes = makeShard(tensors, false, 3, dataBytes);
  const auto store = [](auto& bytes, std::size_t offset, float value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
  };
  const auto embedding = weightBytes.size() - dataBytes + tensors.back().offset;
  std::array<std::array<float, WIDTH>, 3> embeddingRows{};
  embeddingRows[0][0] = 1.0f;
  embeddingRows[1][1] = 2.0f;
  embeddingRows[2][0] = 1.0f;
  embeddingRows[2][1] = -1.0f;
  writeGgufStageEdgeRows(weightBytes, embedding, embeddingRows, packing);
  if (signal == GgufStageSignal::WindowMarker) {
    const auto markerOffset = [&](const std::string& name, std::uint64_t element) {
      for (const auto& tensor : tensors) {
        if (tensor.name != name)
          continue;
        if (tensor.type != static_cast<std::uint32_t>(
                              ndnsf::di::deepseek::GgufTensorType::F32))
          throw std::invalid_argument("GGUF window marker tensor is not F32: " + name);
        const auto elements = std::accumulate(tensor.shape.begin(), tensor.shape.end(),
                                              std::uint64_t{1}, std::multiplies<>{});
        if (element >= elements)
          throw std::invalid_argument("GGUF window marker element is out of range: " + name);
        const auto relative = tensor.offset + element * sizeof(float);
        if (relative + sizeof(float) > dataBytes)
          throw std::invalid_argument("GGUF window marker offset is out of range: " + name);
        return static_cast<std::size_t>(weightBytes.size() - dataBytes + relative);
      }
      throw std::invalid_argument("GGUF window marker tensor is missing: " + name);
    };
    store(weightBytes, markerOffset("blk.2.attn_norm.weight", 1), 1.0f);
    for (std::size_t row = 0; row < WIDTH; ++row)
      store(weightBytes, markerOffset("blk.2.attn_kv.weight", WIDTH * row + 1), 1.0f);
    store(weightBytes, markerOffset("blk.2.attn_kv_a_norm.weight", 0), 1.0f);
    store(weightBytes, markerOffset("blk.2.attn_output_a.weight", 0), 1.0f);
    store(weightBytes, markerOffset("blk.2.attn_output_b.weight", 16), 1.0f);
  }
  writeFile(weights, weightBytes);
  const auto headRowBytes = packing == GgufStageEdgePacking::Q8_0
    ? ndnsf::di::deepseek::nativeGgufTypeBlockBytes(edgeType)
    : WIDTH * sizeof(float);
  const auto headNormOffset = (3 * headRowBytes + 31) / 32 * 32;
  const std::size_t HEAD_BYTES = headNormOffset + WIDTH * sizeof(float);
  auto headBytes = makeShard({{"output.weight", {WIDTH, 3},
                               static_cast<std::uint32_t>(edgeType), 0},
                              {"output_norm.weight", {WIDTH},
                               static_cast<std::uint32_t>(
                                 ndnsf::di::deepseek::GgufTensorType::F32),
                               headNormOffset}},
                             false, 3, HEAD_BYTES);
  const auto headBase = headBytes.size() - HEAD_BYTES;
  std::array<std::array<float, WIDTH>, 3> headRows{};
  headRows[0][0] = 1.0f;
  headRows[1][1] = 1.0f;
  headRows[2][0] = signal == GgufStageSignal::WindowMarker
    ? 1.0f + 1.0f / 256.0f
    : -1.0f;
  headRows[2][1] = 1.0f;
  writeGgufStageEdgeRows(headBytes, headBase, headRows, packing);
  for (std::size_t i = 0; i < WIDTH; ++i)
    store(headBytes, headBase + headNormOffset + i * sizeof(float), 1.0f);
  writeFile(output, headBytes);
  return headBytes;
}

/** Analytical output of the embedding, residual-only layers and vocabulary head. */
inline std::array<float, 9>
ggufStageFixtureLogits()
{
  const auto root = std::sqrt(32.0f);
  return {root, 0, -root, 0, root, root, 4, -4, -8};
}

/**
 * Analytical window-marker logits for a zero-based row within the token stream.
 *
 * The window is the last min(row + 1, 128) tokens ending at row.  The extra
 * denominator entry is a zero-valued attention sink.
 */
inline std::array<float, 3>
ggufWindowMarkerLogits(const std::vector<std::uint32_t>& tokens, std::size_t row)
{
  if (row >= tokens.size())
    throw std::invalid_argument("GGUF window marker row is out of range");
  const auto window = std::min<std::size_t>(row + 1, 128);
  std::size_t matches = 0;
  for (std::size_t index = row + 1 - window; index <= row; ++index)
    if (tokens[index] == 2)
      ++matches;
  const double y = -(tokens[row] == 2 ? 1.0 : 0.0) -
                   static_cast<double>(matches) / static_cast<double>(window + 1);
  const double scale = std::sqrt(32.0 / (1.0 + y * y));
  return {static_cast<float>(scale), static_cast<float>(scale * y),
          static_cast<float>(scale * (1.0 + 1.0 / 256.0 + y))};
}

} // namespace ndnsf::test::deepseek

#endif // NDNSF_TESTS_SPEC273_GGUF_FIXTURE_HPP
