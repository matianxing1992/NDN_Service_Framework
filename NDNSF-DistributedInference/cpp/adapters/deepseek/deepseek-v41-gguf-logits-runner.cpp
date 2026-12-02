#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-logits-runner.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"

#include <cstring>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

const NamedTensorView*
findInput(const RoleExecutionContext& context, const std::string& name,
          std::vector<NamedTensor>& decoded, std::vector<NamedTensorView>& views)
{
  for (const auto& [scope, bundle] : context.inputsByScope) {
    if (bundle.localTensors) {
      views = decodeTensorBundleViews(bundle);
      for (const auto& view : views)
        if (view.name == name || scope == name) return &view;
    } else if (!bundle.payload.empty()) {
      decoded = decodeTensorBundle(bundle.payload);
      for (const auto& tensor : decoded)
        if (tensor.name == name || scope == name) {
          views.push_back({tensor.name, tensor.elementType, tensor.shape,
                            {tensor.payload.data(), tensor.payload.size()}});
          return &views.back();
        }
    }
  }
  return nullptr;
}

std::vector<std::int64_t>
tokenIds(const NamedTensorView& input)
{
  std::vector<std::int64_t> tokens;
  if (input.elementType == TensorElementType::Int64) {
    if (input.payload.size() % sizeof(std::int64_t) != 0)
      throw std::runtime_error("GGUF_RUNNER_TOKEN_TYPE");
    tokens.resize(input.payload.size() / sizeof(std::int64_t));
    std::memcpy(tokens.data(), input.payload.data(), input.payload.size());
  } else if (input.elementType == TensorElementType::Int32) {
    if (input.payload.size() % sizeof(std::int32_t) != 0)
      throw std::runtime_error("GGUF_RUNNER_TOKEN_TYPE");
    tokens.resize(input.payload.size() / sizeof(std::int32_t));
    for (std::size_t index = 0; index < tokens.size(); ++index) {
      std::int32_t value = 0;
      std::memcpy(&value, input.payload.data() + index * sizeof(value),
                  sizeof(value));
      tokens[index] = value;
    }
  } else {
    throw std::runtime_error("GGUF_RUNNER_TOKEN_TYPE");
  }
  return tokens;
}

} // namespace

GgufLogitsRunner::GgufLogitsRunner(std::shared_ptr<GgufLogitsBackend> backend,
                                   std::string tokenInputName,
                                   std::string logitsOutputName)
  : m_backend(std::move(backend))
  , m_tokenInputName(std::move(tokenInputName))
  , m_logitsOutputName(std::move(logitsOutputName))
{
  if (!m_backend)
    throw std::invalid_argument("GGUF_RUNNER_BACKEND_MISSING");
  if (m_tokenInputName.empty() || m_logitsOutputName.empty())
    throw std::invalid_argument("GGUF_RUNNER_TENSOR_NAME");
}

std::map<std::string, TensorBundle>
GgufLogitsRunner::run(const RoleExecutionContext& context)
{
  std::vector<NamedTensor> decoded;
  std::vector<NamedTensorView> views;
  const auto* input = findInput(context, m_tokenInputName, decoded, views);
  if (input == nullptr)
    throw std::runtime_error("GGUF_RUNNER_TOKEN_INPUT_MISSING");
  const auto tokens = tokenIds(*input);
  if (tokens.empty())
    throw std::runtime_error("GGUF_RUNNER_TOKEN_INPUT_EMPTY");
  const auto logits = m_backend->logits(tokens);
  if (logits.empty())
    throw std::runtime_error("GGUF_RUNNER_LOGITS_EMPTY");
  NamedTensor output;
  output.name = m_logitsOutputName;
  output.elementType = TensorElementType::Float32;
  output.shape = {static_cast<std::int64_t>(logits.size())};
  output.payload.resize(logits.size() * sizeof(float));
  std::memcpy(output.payload.data(), logits.data(), output.payload.size());
  TensorBundle bundle;
  bundle.name = m_logitsOutputName;
  bundle.payload = encodeTensorBundle({std::move(output)});
  bundle.expectedBytes = bundle.payload.size();
  return {{m_logitsOutputName, std::move(bundle)}};
}

} // namespace ndnsf::di::deepseek
