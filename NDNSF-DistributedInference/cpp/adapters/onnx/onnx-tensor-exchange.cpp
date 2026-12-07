#include "onnx-tensor-exchange.hpp"

#include <onnxruntime_cxx_api.h>

#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace ndnsf::di {
namespace {

struct ExchangeRun
{
  std::vector<std::string> steps;
  OnnxTensorExchange::Exchange exchange;
  std::size_t next = 0;
  bool inFlight = false;
  bool failed = false;
};

class ExchangeBinding
{
public:
  void
  run(const std::shared_ptr<ExchangeRun>& current, const std::function<void()>& execute)
  {
    {
      std::lock_guard lock(m_mutex);
      if (m_run != nullptr)
        throw std::logic_error("a tensor exchange run is already active");
      m_run = current;
    }

    try {
      execute();
    }
    catch (...) {
      std::lock_guard lock(m_mutex);
      m_run.reset();
      throw;
    }

    std::lock_guard lock(m_mutex);
    m_run.reset();
    if (current->failed || current->inFlight || current->next != current->steps.size())
      throw std::runtime_error("not every declared exchange step ran exactly once in order");
  }

  void
  invoke(const std::string& stepId, const NamedTensorView& input, ndn::span<std::uint8_t> output)
  {
    std::shared_ptr<ExchangeRun> current;
    {
      std::lock_guard lock(m_mutex);
      current = m_run;
      if (current == nullptr)
        throw std::runtime_error("no active tensor exchange run");
      if (current->failed || current->inFlight || current->next >= current->steps.size() ||
          current->steps[current->next] != stepId) {
        current->failed = true;
        throw std::runtime_error("unexpected or misordered tensor exchange step: " + stepId);
      }
      current->inFlight = true;
    }

    // ORT invokes the kernel synchronously. The caller's Run owns this binding
    // until all kernels have returned, including after an ORT exception.
    try {
      current->exchange(stepId, input, output);
    }
    catch (...) {
      std::lock_guard lock(m_mutex);
      current->failed = true;
      current->inFlight = false;
      throw;
    }

    std::lock_guard lock(m_mutex);
    ++current->next;
    current->inFlight = false;
  }

private:
  std::mutex m_mutex;
  std::shared_ptr<ExchangeRun> m_run;
};

class TensorExchangeKernel
{
public:
  TensorExchangeKernel(ExchangeBinding& binding, std::string stepId, std::string inputName,
                       TensorElementType elementType)
    : m_binding(binding)
    , m_stepId(std::move(stepId))
    , m_inputName(std::move(inputName))
    , m_elementType(elementType)
  {
  }

  OrtStatusPtr
  ComputeV2(OrtKernelContext* context) noexcept
  {
    try {
      Ort::KernelContext ctx(context);
      const auto input = ctx.GetInput(0);
      if (input == nullptr)
        throw std::runtime_error("TensorExchange requires a host input tensor");
      const auto memory = input.GetTensorMemoryInfo();
      // ORT's MemcpyToHost can return CUDA pinned memory to this CPU kernel.
      if (memory.GetDeviceType() != OrtMemoryInfoDeviceType_CPU &&
          (memory.GetMemoryType() != OrtMemTypeCPUOutput ||
           memory.GetAllocatorName() != "CudaPinned"))
        throw std::runtime_error("TensorExchange requires a host input tensor");
      auto shape = input.GetTensorTypeAndShapeInfo().GetShape();
      const auto size = tensorStorageByteSize(m_elementType, shape);
      if (size > std::numeric_limits<std::size_t>::max())
        throw std::invalid_argument("TensorExchange tensor is too large for this host");
      const auto bytes = static_cast<std::size_t>(size);
      const auto* source = bytes == 0 ? nullptr :
        static_cast<const std::uint8_t*>(input.GetTensorRawData());
      if (bytes != 0 && source == nullptr)
        throw std::runtime_error("TensorExchange input has no storage");

      auto output = ctx.GetOutput(0, shape);
      if (output == nullptr || output.GetTensorMemoryInfo().GetDeviceType() !=
                               OrtMemoryInfoDeviceType_CPU)
        throw std::runtime_error("TensorExchange requires a host output tensor");
      auto* destination = bytes == 0 ? nullptr :
        static_cast<std::uint8_t*>(output.GetTensorMutableRawData());
      if (bytes != 0 && destination == nullptr)
        throw std::runtime_error("TensorExchange output has no storage");

      NamedTensorView local{m_inputName, m_elementType, std::move(shape), {}};
      ndn::span<std::uint8_t> result;
      if (bytes != 0) {
        local.payload = {source, bytes};
        result = {destination, bytes};
      }
      validateNamedTensorView(local);
      m_binding.invoke(m_stepId, local, result);
      return nullptr;
    }
    catch (const std::exception& error) {
      return Ort::Status(error).release();
    }
    catch (...) {
      return Ort::Status("tensor exchange failed", ORT_FAIL).release();
    }
  }

private:
  ExchangeBinding& m_binding;
  const std::string m_stepId;
  const std::string m_inputName;
  const TensorElementType m_elementType;
};

template<bool HALF>
class TensorExchangeOp : public Ort::CustomOpBase<TensorExchangeOp<HALF>, TensorExchangeKernel, true>
{
public:
  explicit TensorExchangeOp(ExchangeBinding& binding) : m_binding(binding)
  {
  }

  OrtStatusPtr
  CreateKernelV2(const OrtApi&, const OrtKernelInfo* info, void** kernel) const noexcept
  {
    try {
      const Ort::ConstKernelInfo node(info);
      auto id = node.GetAttribute<std::string>("step_id");
      auto name = node.GetAttribute<std::string>("tensor_name");
      if (id.empty() || name.empty())
        throw std::invalid_argument("TensorExchange requires a sealed step and tensor name");
      *kernel = new TensorExchangeKernel(m_binding, std::move(id), std::move(name),
        HALF ? TensorElementType::Float16 : TensorElementType::Float32);
      return nullptr;
    }
    catch (const std::exception& error) {
      return Ort::Status(error).release();
    }
    catch (...) {
      return Ort::Status("could not create tensor exchange kernel", ORT_FAIL).release();
    }
  }

  const char* GetName() const { return HALF ? "TensorExchangeFloat16" : "TensorExchangeFloat"; }
  const char* GetExecutionProviderType() const { return "CPUExecutionProvider"; }
  OrtMemType GetInputMemoryType(std::size_t) const { return OrtMemTypeCPUInput; }
  std::size_t GetInputTypeCount() const { return 1; }
  std::size_t GetOutputTypeCount() const { return 1; }

  ONNXTensorElementDataType
  GetInputType(std::size_t) const
  {
    return HALF ? ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }

  ONNXTensorElementDataType
  GetOutputType(std::size_t index) const
  {
    return GetInputType(index);
  }

private:
  ExchangeBinding& m_binding;
};

} // namespace

class OnnxTensorExchange::Impl
{
public:
  Impl()
  {
    domain.Add(&floatOp);
    domain.Add(&halfOp);
  }

  ExchangeBinding binding;
  TensorExchangeOp<false> floatOp{binding};
  TensorExchangeOp<true> halfOp{binding};
  Ort::CustomOpDomain domain{"ndnsf.di"};
};

OnnxTensorExchange::OnnxTensorExchange()
  : m_impl(std::make_unique<Impl>())
{
}

OnnxTensorExchange::~OnnxTensorExchange() = default;

void
OnnxTensorExchange::addTo(Ort::SessionOptions& options)
{
  options.Add(m_impl->domain);
}

void
OnnxTensorExchange::runWithExchange(const std::vector<std::string>& orderedStepIds,
                                    Exchange exchange, const std::function<void()>& run)
{
  if (!exchange || !run)
    throw std::invalid_argument("tensor exchange requires an exchange callback and a run");
  if (orderedStepIds.empty())
    throw std::invalid_argument("tensor exchange requires at least one ordered step id");
  std::set<std::string_view> unique;
  for (const auto& stepId : orderedStepIds) {
    if (stepId.empty() || !unique.insert(stepId).second)
      throw std::invalid_argument("tensor exchange step id is empty or duplicated: " + stepId);
  }

  auto binding = std::make_shared<ExchangeRun>(
    ExchangeRun{orderedStepIds, std::move(exchange)});
  m_impl->binding.run(binding, run);
}

} // namespace ndnsf::di
