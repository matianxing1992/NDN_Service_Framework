// Qwen4 CPU custom ONNX ops (domain `ndnsf.qwen4`).
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-ple.hpp"

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {

struct PleNgramKernel
{
  PleNgramKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto ids = ctx.GetInput(0);
    const auto config = ctx.GetInput(1);
    if (ids.GetTensorTypeAndShapeInfo().GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 ||
        config.GetTensorTypeAndShapeInfo().GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64)
      throw std::runtime_error("Qwen4PleNgram expects int64 inputs");
    const auto tokenCount = ids.GetTensorTypeAndShapeInfo().GetElementCount();
    const auto configCount = config.GetTensorTypeAndShapeInfo().GetElementCount();
    if (tokenCount == 0 || configCount != 8)
      throw std::runtime_error("Qwen4PleNgram config must contain eight integers");
    const auto* tokenData = ids.GetTensorData<std::int64_t>();
    const auto* configData = config.GetTensorData<std::int64_t>();
    ndnsf::di::qwen4::PleConfig options;
    options.vocabSize = configData[0];
    options.eosTokenId = configData[1];
    options.ngramVocabSizeBase = configData[2];
    options.ngramSize = configData[3];
    options.headsPerNgram = configData[4];
    options.pleLayerIndex = configData[5];
    options.seed = configData[6];
    const std::vector<std::int64_t> tokens(tokenData, tokenData + tokenCount);
    const auto values = ndnsf::di::qwen4::qwen4PleNgramIds(tokens, options);
    std::vector<std::int64_t> shape{static_cast<std::int64_t>(tokenCount),
                                    options.headsPerNgram * (options.ngramSize - 1)};
    auto output = ctx.GetOutput(0, shape);
    auto* data = output.GetTensorMutableData<std::int64_t>();
    std::copy(values.begin(), values.end(), data);
  }
};

struct PleNgramOp : Ort::CustomOpBase<PleNgramOp, PleNgramKernel>
{
  explicit PleNgramOp(const char* provider) : m_provider(provider) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new PleNgramKernel(api, info);
  }
  const char* GetName() const { return "PleNgram"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 2; }
  ONNXTensorElementDataType GetInputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
  }

private:
  const char* m_provider;
};

struct PleGatherKernel
{
  PleGatherKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto ids = ctx.GetInput(0);
    const auto table = ctx.GetInput(1);
    if (ids.GetTensorTypeAndShapeInfo().GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 ||
        table.GetTensorTypeAndShapeInfo().GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16)
      throw std::runtime_error("Qwen4PleGather expects int64 ids and BF16 table");
    const auto count = ids.GetTensorTypeAndShapeInfo().GetElementCount();
    const auto tableShape = table.GetTensorTypeAndShapeInfo().GetShape();
    if (count == 0 || tableShape.size() != 2 || tableShape[0] <= 0 || tableShape[1] <= 0)
      throw std::runtime_error("Qwen4PleGather shape");
    const auto* idData = ids.GetTensorData<std::int64_t>();
    const auto* tableData = table.GetTensorData<std::uint16_t>();
    ndnsf::di::qwen4::PleTable source{tableData, tableShape[0], tableShape[1]};
    const std::vector<std::int64_t> values(idData, idData + count);
    const auto gathered = ndnsf::di::qwen4::qwen4PleGatherBf16(source, values);
    std::vector<std::int64_t> shape{static_cast<std::int64_t>(count), tableShape[1]};
    auto output = ctx.GetOutput(0, shape);
    std::copy(gathered.begin(), gathered.end(), output.GetTensorMutableData<std::uint16_t>());
  }
};

struct PleGatherOp : Ort::CustomOpBase<PleGatherOp, PleGatherKernel>
{
  explicit PleGatherOp(const char* provider) : m_provider(provider) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new PleGatherKernel(api, info);
  }
  const char* GetName() const { return "PleGather"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 2; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    return index == 0 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 :
                        ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16;
  }

private:
  const char* m_provider;
};

} // namespace

extern "C" OrtStatus* ORT_API_CALL
RegisterCustomOps(OrtSessionOptions* options, const OrtApiBase* api)
{
  const auto* ortApi = api->GetApi(ORT_API_VERSION);
  try {
    static const auto domain = [ortApi] {
      Ort::InitApi(ortApi);
      static PleNgramOp ngram("CPUExecutionProvider");
      static PleGatherOp gather("CPUExecutionProvider");
      Ort::CustomOpDomain result("ndnsf.qwen4");
      result.Add(&ngram);
      result.Add(&gather);
      return result;
    }();
    return ortApi->AddCustomOpDomain(options, domain);
  }
  catch (const std::exception& error) {
    return ortApi->CreateStatus(ORT_FAIL, error.what());
  }
}
