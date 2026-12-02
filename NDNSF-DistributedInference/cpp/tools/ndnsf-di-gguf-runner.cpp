/** Minimal native GGUF runner prototype for T51.
 *
 * It uses llama.cpp's C API to load the frozen DeepSeek-V4.1 GGUF and run a
 * greedy generation. It is a reference/runner prototype, not yet a Provider
 * adapter: NDNSF role, epoch, authorization and result-publication ownership
 * remain with the caller. Build it against llama.cpp b11870 or newer:
 *
 *   g++ -std=c++17 -I<llama.cpp>/include runner.cpp \
 *       -L<llama.cpp>/build/bin -Wl,-rpath,<llama.cpp>/build/bin \
 *       -lllama -lggml -lggml-base -lggml-cpu -o ndnsf-di-gguf-runner
 */
#include "llama.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct Options
{
  std::string model;
  std::string prompt = "Hello";
  std::string tokenList;
  std::string logitsOutput;
  bool serve = false;
  int32_t maxTokens = 16;
  int32_t gpuLayers = 0;
  int32_t threads = 8;
  int32_t context = 128;
};

Options
parse(int argc, char** argv)
{
  Options options;
  for (int index = 1; index < argc; ++index) {
    const std::string flag = argv[index];
    const auto value = [&] () -> const char* {
      if (index + 1 >= argc)
        throw std::runtime_error("missing value for " + flag);
      return argv[++index];
    };
    if (flag == "-m" || flag == "--model") options.model = value();
    else if (flag == "-p" || flag == "--prompt") options.prompt = value();
    else if (flag == "--tokens") options.tokenList = value();
    else if (flag == "--logits-out") options.logitsOutput = value();
    else if (flag == "--serve") options.serve = true;
    else if (flag == "-n" || flag == "--max-tokens") options.maxTokens = std::atoi(value());
    else if (flag == "-ngl" || flag == "--gpu-layers") options.gpuLayers = std::atoi(value());
    else if (flag == "-t" || flag == "--threads") options.threads = std::atoi(value());
    else if (flag == "-c" || flag == "--context") options.context = std::atoi(value());
    else throw std::runtime_error("unknown option: " + flag);
  }
  if (options.model.empty())
    throw std::runtime_error("usage: ndnsf-di-gguf-runner -m MODEL [-p PROMPT] [-n N]");
  if (options.maxTokens < 0 || options.gpuLayers < 0 || options.threads <= 0 ||
      options.context <= 0)
    throw std::runtime_error("invalid numeric option");
  return options;
}

std::string
piece(const llama_vocab* vocab, llama_token token)
{
  char buffer[256];
  const auto length = llama_token_to_piece(vocab, token, buffer, sizeof(buffer), 0, false);
  if (length < 0)
    throw std::runtime_error("llama_token_to_piece failed");
  return std::string(buffer, static_cast<std::size_t>(length));
}

void
appendJsonString(std::string& output, const std::string& text)
{
  output += '"';
  for (const auto character : text) {
    const auto value = static_cast<unsigned char>(character);
    switch (character) {
    case '"': output += "\\\""; break;
    case '\\': output += "\\\\"; break;
    case '\b': output += "\\b"; break;
    case '\f': output += "\\f"; break;
    case '\n': output += "\\n"; break;
    case '\r': output += "\\r"; break;
    case '\t': output += "\\t"; break;
    default:
      if (value < 0x20) {
        char escaped[7];
        std::snprintf(escaped, sizeof(escaped), "\\u%04x", value);
        output += escaped;
      } else {
        output += character;
      }
    }
  }
  output += '"';
}

} // namespace

int
main(int argc, char** argv)
{
  try {
    const auto options = parse(argc, argv);
    llama_backend_init();
    auto modelParams = llama_model_default_params();
    modelParams.n_gpu_layers = options.gpuLayers;
    auto* model = llama_model_load_from_file(options.model.c_str(), modelParams);
    if (model == nullptr) {
      std::fprintf(stderr, "model load failed\n");
      return 2;
    }
    const auto* vocab = llama_model_get_vocab(model);
    const auto modelTrainingContext = llama_model_n_ctx_train(model);
    if (modelTrainingContext > 0 &&
        static_cast<std::uint64_t>(options.context) >
          static_cast<std::uint64_t>(modelTrainingContext))
      throw std::runtime_error("context exceeds model training context");
    auto contextParams = llama_context_default_params();
    contextParams.n_ctx = static_cast<uint32_t>(options.context);
    contextParams.n_batch = static_cast<uint32_t>(options.context);
    contextParams.n_threads = options.threads;
    contextParams.n_threads_batch = options.threads;
    auto* context = llama_init_from_model(model, contextParams);
    if (context == nullptr) {
      llama_model_free(model);
      std::fprintf(stderr, "context init failed\n");
      return 2;
    }
    if (options.serve) {
      const auto* vocabForServe = llama_model_get_vocab(model);
      const auto nVocabForServe = llama_vocab_n_tokens(vocabForServe);
      std::string line;
      while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        std::vector<llama_token> requestTokens;
        std::size_t begin = 0;
        while (begin <= line.size()) {
          const auto end = line.find(',', begin);
          const auto part = line.substr(begin,
            end == std::string::npos ? std::string::npos : end - begin);
          if (part.empty())
            throw std::runtime_error("invalid serve token list");
          requestTokens.push_back(static_cast<llama_token>(std::stol(part)));
          if (end == std::string::npos) break;
          begin = end + 1;
        }
        if (requestTokens.empty())
          throw std::runtime_error("empty serve token list");
        llama_memory_clear(llama_get_memory(context), true);
        auto batch = llama_batch_init(static_cast<int32_t>(requestTokens.size()), 0, 1);
        for (std::size_t index = 0; index < requestTokens.size(); ++index) {
          batch.token[index] = requestTokens[index];
          batch.pos[index] = static_cast<llama_pos>(index);
          batch.n_seq_id[index] = 1;
          batch.seq_id[index][0] = 0;
          batch.logits[index] = index + 1 == requestTokens.size();
        }
        batch.n_tokens = static_cast<int32_t>(requestTokens.size());
        const auto status = llama_decode(context, batch);
        llama_batch_free(batch);
        if (status != 0)
          throw std::runtime_error("serve decode failed");
        const auto* logits = llama_get_logits_ith(context, -1);
        if (logits == nullptr)
          throw std::runtime_error("serve logits missing");
        const auto count = static_cast<std::uint32_t>(nVocabForServe);
        std::fwrite(&count, sizeof(count), 1, stdout);
        std::fwrite(logits, sizeof(float), nVocabForServe, stdout);
        std::fflush(stdout);
      }
      llama_free(context);
      llama_model_free(model);
      llama_backend_free();
      return 0;
    }
    std::vector<llama_token> tokens;
    int32_t count = 0;
    if (!options.tokenList.empty()) {
      std::size_t begin = 0;
      while (begin <= options.tokenList.size()) {
        const auto end = options.tokenList.find(',', begin);
        const auto part = options.tokenList.substr(begin,
          end == std::string::npos ? std::string::npos : end - begin);
        if (part.empty())
          throw std::runtime_error("invalid --tokens list");
        tokens.push_back(static_cast<llama_token>(std::stol(part)));
        if (end == std::string::npos) break;
        begin = end + 1;
      }
      count = static_cast<int32_t>(tokens.size());
    } else {
      tokens.resize(static_cast<std::size_t>(options.context));
      count = llama_tokenize(vocab, options.prompt.c_str(),
        static_cast<int32_t>(options.prompt.size()), tokens.data(),
        static_cast<int32_t>(tokens.size()), true, true);
      if (count < 0) {
        tokens.resize(static_cast<std::size_t>(-count));
        count = llama_tokenize(vocab, options.prompt.c_str(),
          static_cast<int32_t>(options.prompt.size()), tokens.data(),
          static_cast<int32_t>(tokens.size()), true, true);
      }
    }
    if (count <= 0 || count > options.context) {
      std::fprintf(stderr, "tokenization failed\n");
      return 2;
    }
    tokens.resize(static_cast<std::size_t>(count));
    const auto nVocab = llama_vocab_n_tokens(vocab);
    std::vector<llama_token> generated;
    int32_t position = 0;
    for (int32_t round = 0; round <= options.maxTokens; ++round) {
      const auto batchSize = round == 0 ? static_cast<int32_t>(tokens.size()) : 1;
      const auto* roundTokens = round == 0 ? tokens.data() : &generated.back();
      auto batch = llama_batch_init(batchSize, 0, 1);
      for (int32_t index = 0; index < batchSize; ++index) {
        batch.token[index] = roundTokens[index];
        batch.pos[index] = position++;
        batch.n_seq_id[index] = 1;
        batch.seq_id[index][0] = 0;
        batch.logits[index] = index == batchSize - 1;
      }
      batch.n_tokens = batchSize;
      if (llama_decode(context, batch) != 0) {
        llama_batch_free(batch);
        std::fprintf(stderr, "decode failed\n");
        return 2;
      }
      llama_batch_free(batch);
      const auto* logits = llama_get_logits_ith(context, -1);
      if (logits == nullptr) {
        std::fprintf(stderr, "logits missing\n");
        return 2;
      }
      if (round == 0 && !options.logitsOutput.empty()) {
        std::FILE* output = std::fopen(options.logitsOutput.c_str(), "wb");
        if (output == nullptr)
          throw std::runtime_error("cannot open --logits-out");
        std::fwrite(logits, sizeof(float), static_cast<std::size_t>(nVocab), output);
        std::fclose(output);
      }
      if (round == options.maxTokens)
        break;
      llama_token best = 0;
      for (llama_token token = 1; token < nVocab; ++token)
        if (logits[token] > logits[best]) best = token;
      generated.push_back(best);
      if (llama_vocab_is_eog(vocab, best))
        break;
    }
    std::string text;
    for (const auto token : generated) text += piece(vocab, token);
    std::string json = "{\"text\":";
    appendJsonString(json, text);
    json += ",\"tokens\":[";
    for (std::size_t index = 0; index < generated.size(); ++index) {
      if (index) json += ',';
      json += std::to_string(generated[index]);
    }
    json += "],\"promptTokens\":" + std::to_string(count) + "}\n";
    std::fwrite(json.data(), 1, json.size(), stdout);
    llama_free(context);
    llama_model_free(model);
    llama_backend_free();
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 2;
  }
}
