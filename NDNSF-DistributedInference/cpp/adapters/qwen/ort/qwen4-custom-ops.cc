// Qwen4 CPU custom ONNX ops (domain `ndnsf.qwen4`).
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-ple.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-hc.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-moe.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-delta-decode.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-attention.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-qsa.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-qsa-project.hpp"

#include <ndn-cxx/util/logger.hpp>

#include <cstdint>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace {

NDN_LOG_INIT(ndnsf.di.Qwen4Experts);

std::string
formatExpertRouting(const std::vector<std::int64_t>& selected,
                    const std::vector<std::int64_t>& executed)
{
  std::ostringstream global, completed;
  const char* separator = "";
  for (std::size_t slot = 0; slot < selected.size(); ++slot) {
    global << separator << selected[slot];
    completed << separator << executed[slot];
    separator = ",";
  }
  return " global=" + global.str() + " executed=" + completed.str();
}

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


struct PleLayerKernel
{
  PleLayerKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto hidden = ctx.GetInput(0);
    const auto ids = ctx.GetInput(1);
    const auto table = ctx.GetInput(2);
    const auto config = ctx.GetInput(10);
    const auto hiddenInfo = hidden.GetTensorTypeAndShapeInfo();
    const auto configInfo = config.GetTensorTypeAndShapeInfo();
    if (hiddenInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
        ids.GetTensorTypeAndShapeInfo().GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 ||
        table.GetTensorTypeAndShapeInfo().GetElementType() !=
          ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16 ||
        configInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 ||
        configInfo.GetElementCount() != 3)
      throw std::runtime_error("Qwen4PleLayer input types");
    const auto* configData = config.GetTensorData<std::int64_t>();
    const auto streams = configData[1];
    const auto hiddenSize = configData[2];
    const auto hiddenShape = hiddenInfo.GetShape();
    const auto tableShape = table.GetTensorTypeAndShapeInfo().GetShape();
    const auto limit = std::numeric_limits<std::int64_t>::max();
    if (streams <= 0 || hiddenSize <= 0 || streams > limit / hiddenSize ||
        tableShape.size() != 2 || tableShape[0] <= 0 || tableShape[1] <= 0 ||
        tableShape[1] > limit / 16)
      throw std::runtime_error("Qwen4PleLayer geometry");
    const auto columns = tableShape[1];
    const auto channels = streams * hiddenSize;
    const auto embed = 16 * columns;
    const auto tokens = configData[0] == 0 && !hiddenShape.empty() ? hiddenShape[0] : configData[0];
    if (tokens <= 0 || tokens > limit / channels || tokens > limit / embed ||
        channels > limit / embed || channels > limit / 9 ||
        (configData[0] == 0 &&
         hiddenShape != std::vector<std::int64_t>{tokens, streams, hiddenSize}) ||
        hiddenInfo.GetElementCount() != static_cast<std::size_t>(tokens * channels) ||
        ids.GetTensorTypeAndShapeInfo().GetElementCount() != static_cast<std::size_t>(tokens * 16))
      throw std::runtime_error("Qwen4PleLayer tensor shape");
    const auto* hiddenData = hidden.GetTensorData<float>();
    const auto* idData = ids.GetTensorData<std::int64_t>();
    const auto* tableData = table.GetTensorData<std::uint16_t>();
    ndnsf::di::qwen4::PleLayerWeights weights;
    auto copy = [](const Ort::ConstValue& value, std::size_t count) {
      if (value.GetTensorTypeAndShapeInfo().GetElementCount() != count)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* data = value.GetTensorData<float>();
      return std::vector<float>(data, data + count);
    };
    weights.key = copy(ctx.GetInput(3), embed * channels);
    weights.value = copy(ctx.GetInput(4), embed * hiddenSize);
    weights.normKey = copy(ctx.GetInput(5), channels);
    weights.normQuery = copy(ctx.GetInput(6), channels);
    weights.normConv = copy(ctx.GetInput(7), channels);
    const auto convWeight = copy(ctx.GetInput(8), channels * 4);
    const auto convState = copy(ctx.GetInput(9), channels * 9);
    std::vector<std::int64_t> tokenIds(idData, idData + tokens * 16);
    std::vector<float> nextState;
    const auto result = ndnsf::di::qwen4::qwen4PleLayer(
      std::vector<float>(hiddenData, hiddenData + tokens * channels), tokenIds,
      {tableData, tableShape[0], columns}, tokens,
      streams, hiddenSize, weights, 1e-6F, convState, convWeight, &nextState);
    std::vector<std::int64_t> outputShape{tokens, streams, hiddenSize};
    auto output = ctx.GetOutput(0, outputShape);
    std::copy(result.begin(), result.end(), output.GetTensorMutableData<float>());
    std::vector<std::int64_t> stateShape{channels * 9};
    auto state = ctx.GetOutput(1, stateShape);
    std::copy(nextState.begin(), nextState.end(), state.GetTensorMutableData<float>());
  }
};

struct PleLayerOp : Ort::CustomOpBase<PleLayerOp, PleLayerKernel>
{
  explicit PleLayerOp(const char* provider) : m_provider(provider) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new PleLayerKernel(api, info);
  }
  const char* GetName() const { return "PleLayer"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 11; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    if (index == 1 || index == 10) return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
    if (index == 2) return ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16;
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 2; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }

private:
  const char* m_provider;
};

std::int64_t
readHcTokenCount(const Ort::ConstValue& hidden, std::int64_t configuredTokens,
                 std::int64_t streams, std::int64_t hiddenSize)
{
  constexpr auto maxExtent = std::numeric_limits<std::int64_t>::max();
  if (configuredTokens < 0 || streams <= 0 || hiddenSize <= 0 || streams > maxExtent / hiddenSize)
    throw std::runtime_error("Qwen4 hyper-connection config geometry");
  const auto info = hidden.GetTensorTypeAndShapeInfo();
  const auto channels = streams * hiddenSize;
  const auto count = info.GetElementCount();
  if (count == 0 || count % channels != 0 || count > static_cast<std::size_t>(maxExtent))
    throw std::runtime_error("Qwen4 hyper-connection input size");
  const auto tokens = static_cast<std::int64_t>(count / channels);
  if (configuredTokens != 0 ? configuredTokens != tokens :
      info.GetShape() != std::vector<std::int64_t>{tokens, streams, hiddenSize})
    throw std::runtime_error("Qwen4 hyper-connection input shape");
  return tokens;
}

struct HcMixKernel
{
  HcMixKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto hidden = ctx.GetInput(0);
    const auto config = ctx.GetInput(6);
    if (config.GetTensorTypeAndShapeInfo().GetElementCount() != 5)
      throw std::runtime_error("Qwen4HcMix config length");
    const auto* configData = config.GetTensorData<std::int64_t>();
    if (configData[0] != 5)
      throw std::runtime_error("Qwen4HcMix config must contain five integers");
    const auto streams = configData[2];
    const auto hiddenSize = configData[3];
    const auto lowrank = configData[4];
    const auto tokens = readHcTokenCount(hidden, configData[1], streams, hiddenSize);
    const auto channels = streams * hiddenSize;
    if (lowrank <= 0 || std::max(lowrank, streams) >
        std::numeric_limits<std::int64_t>::max() / channels)
      throw std::runtime_error("Qwen4HcMix config geometry");
    const bool withInjection = ctx.GetInput(5).GetTensorTypeAndShapeInfo().GetElementCount() != 0;
    if (ctx.GetOutputCount() != (withInjection ? 2U : 1U))
      throw std::runtime_error("Qwen4HcMix output count differs from the injection mode");
    auto copy = [](const Ort::ConstValue& value, std::size_t count) {
      if (value.GetTensorTypeAndShapeInfo().GetElementCount() != count)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* data = value.GetTensorData<float>();
      return std::vector<float>(data, data + count);
    };
    ndnsf::di::qwen4::HcWeights weights;
    weights.norm = copy(ctx.GetInput(1), channels);
    weights.down = copy(ctx.GetInput(2), lowrank * channels);
    weights.up = copy(ctx.GetInput(3), channels * lowrank);
    if (withInjection) weights.block = copy(ctx.GetInput(4), streams * channels);
    const auto* hiddenData = hidden.GetTensorData<float>();
    const auto result = ndnsf::di::qwen4::qwen4HcMix(
      std::vector<float>(hiddenData, hiddenData + tokens * channels), tokens, streams,
      hiddenSize, lowrank, weights, 1e-6F, withInjection);
    for (const auto& value : result.mixed)
      if (!std::isfinite(value)) throw std::runtime_error("Qwen4HcMix non-finite");
    std::vector<std::int64_t> mixedShape{tokens, hiddenSize};
    auto mixed = ctx.GetOutput(0, mixedShape);
    std::copy(result.mixed.begin(), result.mixed.end(), mixed.GetTensorMutableData<float>());
    if (!withInjection) return;
    std::vector<std::int64_t> injectionShape{tokens, streams};
    auto injection = ctx.GetOutput(1, injectionShape);
    if (injection == nullptr || result.injection.size() != static_cast<std::size_t>(tokens * streams))
      throw std::runtime_error("Qwen4HcMix injection");
    std::copy(result.injection.begin(), result.injection.end(),
              injection.GetTensorMutableData<float>());
  }
};

struct HcMixOp : Ort::CustomOpBase<HcMixOp, HcMixKernel>
{
  explicit HcMixOp(const char* provider) : m_provider(provider) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new HcMixKernel(api, info);
  }
  const char* GetName() const { return "HcMix"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 7; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    return index == 6 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 :
                        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 2; }
  OrtCustomOpInputOutputCharacteristic GetOutputCharacteristic(size_t index) const
  {
    return index == 1 ? INPUT_OUTPUT_OPTIONAL : INPUT_OUTPUT_REQUIRED;
  }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }

private:
  const char* m_provider;
};

struct MoeForwardKernel
{
  MoeForwardKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto hidden = ctx.GetInput(0);
    const auto config = ctx.GetInput(6);
    const auto* configData = config.GetTensorData<std::int64_t>();
    if (configData[0] != 8)
      throw std::runtime_error("Qwen4MoeForward config must contain eight integers");
    const auto tokens = configData[1];
    const auto hiddenSize = configData[2];
    const auto intermediate = configData[3];
    const auto experts = configData[4];
    const auto topK = configData[5];
    const auto lo = configData[6];
    const auto hi = configData[7];
    auto copy = [](const Ort::ConstValue& value, std::size_t count) {
      if (value.GetTensorTypeAndShapeInfo().GetElementCount() != count)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* data = value.GetTensorData<float>();
      return std::vector<float>(data, data + count);
    };
    ndnsf::di::qwen4::MoeWeights weights;
    weights.router = copy(ctx.GetInput(1), experts * hiddenSize);
    weights.gateUp = copy(ctx.GetInput(2), experts * 2 * intermediate * hiddenSize);
    weights.down = copy(ctx.GetInput(3), experts * hiddenSize * intermediate);
    weights.sharedGateProj = copy(ctx.GetInput(4), intermediate * hiddenSize);
    weights.sharedUpProj = copy(ctx.GetInput(5), intermediate * hiddenSize);
    weights.sharedDownProj = copy(ctx.GetInput(7), hiddenSize * intermediate);
    weights.sharedGate = copy(ctx.GetInput(8), hiddenSize);
    const auto* hiddenData = hidden.GetTensorData<float>();
    const auto result = ndnsf::di::qwen4::qwen4MoeForward(
      std::vector<float>(hiddenData, hiddenData + tokens * hiddenSize), tokens, hiddenSize,
      intermediate, experts, topK, weights, lo, hi);
    std::vector<std::int64_t> shape{tokens, hiddenSize};
    auto output = ctx.GetOutput(0, shape);
    std::copy(result.begin(), result.end(), output.GetTensorMutableData<float>());
  }
};

struct MoeForwardOp : Ort::CustomOpBase<MoeForwardOp, MoeForwardKernel>
{
  explicit MoeForwardOp(const char* provider) : m_provider(provider) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new MoeForwardKernel(api, info);
  }
  const char* GetName() const { return "MoeForward"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 9; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    return index == 6 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 :
                        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }

private:
  const char* m_provider;
};

struct GatedDeltaKernel
{
  GatedDeltaKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto hidden = ctx.GetInput(0);
    const auto config = ctx.GetInput(12);
    const auto* configData = config.GetTensorData<std::int64_t>();
    if (configData[0] != 5)
      throw std::runtime_error("Qwen4GatedDelta config must contain five integers");
    const auto hiddenSize = configData[1];
    const auto keyHeads = configData[2];
    const auto valueHeads = configData[3];
    const auto keyDim = configData[4];
    const auto valueDim = configData[5];
    auto copy = [](const Ort::ConstValue& value, std::size_t count) {
      if (value.GetTensorTypeAndShapeInfo().GetElementCount() != count)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* data = value.GetTensorData<float>();
      return std::vector<float>(data, data + count);
    };
    const auto convDim = 2 * keyHeads * keyDim + valueHeads * valueDim;
    const auto valueWidth = valueHeads * valueDim;
    ndnsf::di::qwen4::GatedDeltaWeights weights;
    weights.inQkv = copy(ctx.GetInput(1), convDim * hiddenSize);
    weights.inZ = copy(ctx.GetInput(2), valueWidth * hiddenSize);
    weights.inB = copy(ctx.GetInput(3), valueHeads * hiddenSize);
    weights.inA = copy(ctx.GetInput(4), valueHeads * hiddenSize);
    weights.conv = copy(ctx.GetInput(5), convDim * 4);
    weights.out = copy(ctx.GetInput(6), hiddenSize * valueWidth);
    weights.normGated = copy(ctx.GetInput(7), valueDim);
    weights.aLog = copy(ctx.GetInput(8), valueHeads);
    weights.dtBias = copy(ctx.GetInput(9), valueHeads);
    ndnsf::di::qwen4::GatedDeltaState state;
    state.conv = copy(ctx.GetInput(10), convDim * 3);
    state.recurrent = copy(ctx.GetInput(11), valueHeads * keyDim * valueDim);
    const auto* hiddenData = hidden.GetTensorData<float>();
    const auto elementCount = hidden.GetTensorTypeAndShapeInfo().GetElementCount();
    if (hiddenSize <= 0 || elementCount == 0 || elementCount % hiddenSize != 0)
      throw std::runtime_error("Qwen4GatedDelta hidden size");
    const auto tokens = static_cast<std::int64_t>(elementCount / hiddenSize);
    std::vector<float> allOutputs(static_cast<std::size_t>(tokens * hiddenSize));
    for (std::int64_t token = 0; token < tokens; ++token) {
      const auto* offset = hiddenData + token * hiddenSize;
      const auto result = ndnsf::di::qwen4::qwen4GatedDeltaDecode(
        std::vector<float>(offset, offset + hiddenSize), weights, state, hiddenSize,
        keyHeads, valueHeads, keyDim, valueDim, 1e-6F);
      std::copy(result.output.begin(), result.output.end(),
                allOutputs.begin() + token * hiddenSize);
      state = result.state;
    }
    std::vector<std::int64_t> outputShape{tokens, hiddenSize};
    auto output = ctx.GetOutput(0, outputShape);
    std::copy(allOutputs.begin(), allOutputs.end(), output.GetTensorMutableData<float>());
    std::vector<std::int64_t> convShape{convDim * 3};
    auto convState = ctx.GetOutput(1, convShape);
    std::copy(state.conv.begin(), state.conv.end(), convState.GetTensorMutableData<float>());
    std::vector<std::int64_t> recurrentShape{valueHeads * keyDim * valueDim};
    auto recurrent = ctx.GetOutput(2, recurrentShape);
    std::copy(state.recurrent.begin(), state.recurrent.end(),
              recurrent.GetTensorMutableData<float>());
  }
};

struct GatedDeltaOp : Ort::CustomOpBase<GatedDeltaOp, GatedDeltaKernel>
{
  explicit GatedDeltaOp(const char* provider) : m_provider(provider) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new GatedDeltaKernel(api, info);
  }
  const char* GetName() const { return "GatedDelta"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 13; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    return index == 12 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 :
                         ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 3; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }

private:
  const char* m_provider;
};

struct HcExpandKernel
{
  HcExpandKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto hidden = ctx.GetInput(0);
    const auto config = ctx.GetInput(3);
    if (config.GetTensorTypeAndShapeInfo().GetElementCount() != 4)
      throw std::runtime_error("Qwen4HcExpand config length");
    const auto* configData = config.GetTensorData<std::int64_t>();
    if (configData[0] != 4)
      throw std::runtime_error("Qwen4HcExpand config must contain four integers");
    const auto streams = configData[2];
    const auto hiddenSize = configData[3];
    const auto tokens = readHcTokenCount(hidden, configData[1], streams, hiddenSize);
    auto copy = [](const Ort::ConstValue& value, std::size_t count) {
      if (value.GetTensorTypeAndShapeInfo().GetElementCount() != count)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* data = value.GetTensorData<float>();
      return std::vector<float>(data, data + count);
    };
    const auto hyper = copy(hidden, tokens * streams * hiddenSize);
    const auto sublayer = copy(ctx.GetInput(1), tokens * hiddenSize);
    const auto injection = copy(ctx.GetInput(2), tokens * streams);
    const auto output = ndnsf::di::qwen4::qwen4HcExpand(hyper, sublayer, injection,
                                                        tokens, streams, hiddenSize);
    std::vector<std::int64_t> shape{tokens, streams, hiddenSize};
    auto result = ctx.GetOutput(0, shape);
    std::copy(output.begin(), output.end(), result.GetTensorMutableData<float>());
  }
};

struct HcExpandOp : Ort::CustomOpBase<HcExpandOp, HcExpandKernel>
{
  explicit HcExpandOp(const char* provider) : m_provider(provider) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new HcExpandKernel(api, info);
  }
  const char* GetName() const { return "HcExpand"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 4; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    return index == 3 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 :
                        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }

private:
  const char* m_provider;
};

struct AttentionKernel
{
  AttentionKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto config = ctx.GetInput(12);
    if (config.GetTensorTypeAndShapeInfo().GetElementCount() != 5)
      throw std::runtime_error("Qwen4Attention config must contain five integers");
    const auto* configData = config.GetTensorData<std::int64_t>();
    const auto hiddenSize = configData[1];
    const auto heads = configData[2];
    const auto kvHeads = configData[3];
    const auto headDim = configData[4];
    if (configData[0] != 5 || hiddenSize <= 0 || heads <= 0 || kvHeads <= 0 ||
        headDim <= 0 || heads % kvHeads != 0)
      throw std::runtime_error("Qwen4Attention config geometry");
    const auto* hiddenData = ctx.GetInput(0).GetTensorData<float>();
    const auto elementCount = ctx.GetInput(0).GetTensorTypeAndShapeInfo().GetElementCount();
    if (elementCount == 0 || elementCount % hiddenSize != 0)
      throw std::runtime_error("Qwen4Attention hidden size");
    const auto tokens = static_cast<std::int64_t>(elementCount / hiddenSize);
    auto copy = [](const Ort::ConstValue& value, std::size_t count) {
      if (value.GetTensorTypeAndShapeInfo().GetElementCount() != count)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      if (count == 0) return std::vector<float>{};
      const auto* data = value.GetTensorData<float>();
      return std::vector<float>(data, data + count);
    };
    const auto queryWidth = heads * headDim;
    const auto kvWidth = kvHeads * headDim;
    ndnsf::di::qwen4::AttentionWeights weights;
    weights.qProj = copy(ctx.GetInput(1), 2 * queryWidth * hiddenSize);
    weights.kProj = copy(ctx.GetInput(2), kvWidth * hiddenSize);
    weights.vProj = copy(ctx.GetInput(3), kvWidth * hiddenSize);
    weights.oProj = copy(ctx.GetInput(4), hiddenSize * queryWidth);
    weights.qNorm = copy(ctx.GetInput(5), headDim);
    weights.kNorm = copy(ctx.GetInput(6), headDim);
    const auto cosInfo = ctx.GetInput(7).GetTensorTypeAndShapeInfo();
    const auto sinInfo = ctx.GetInput(8).GetTensorTypeAndShapeInfo();
    const auto cosCount = cosInfo.GetElementCount();
    const auto cosShape = cosInfo.GetShape();
    const bool perToken = cosShape.size() == 2 || cosCount > static_cast<std::size_t>(headDim);
    const auto rotaryDim = perToken ? cosCount / tokens : cosCount;
    if (cosShape != sinInfo.GetShape() || rotaryDim == 0 || rotaryDim % 2 != 0 ||
        rotaryDim > static_cast<std::size_t>(headDim) ||
        (perToken && cosCount != tokens * rotaryDim) ||
        (cosShape.size() == 2 && cosShape[0] != tokens))
      throw std::runtime_error("Qwen4Attention rope shape");
    const auto cos = copy(ctx.GetInput(7), cosCount);
    const auto sin = copy(ctx.GetInput(8), cosCount);
    ndnsf::di::qwen4::AttentionState state;
    state.keys = copy(ctx.GetInput(9), ctx.GetInput(9).GetTensorTypeAndShapeInfo().GetElementCount());
    state.values = copy(ctx.GetInput(10), ctx.GetInput(10).GetTensorTypeAndShapeInfo().GetElementCount());
    if (state.keys.size() != state.values.size() || state.keys.size() % kvWidth != 0)
      throw std::runtime_error("Qwen4Attention cached key/value size");
    const auto cachedTokens = static_cast<std::int64_t>(state.keys.size() / kvWidth);
    const auto keyTokens = cachedTokens + tokens;
    const auto selectedInput = ctx.GetInput(11);
    const auto selectedInfo = selectedInput.GetTensorTypeAndShapeInfo();
    const auto selectedShape = selectedInfo.GetShape();
    const bool maskMode = selectedShape.size() == 2;
    if ((maskMode && selectedShape != std::vector<std::int64_t>{tokens, keyTokens}) ||
        (!maskMode && selectedShape.size() != 1))
      throw std::runtime_error("Qwen4Attention selection shape");
    const auto selectedCount = selectedInfo.GetElementCount();
    std::vector<std::int64_t> selected;
    if (selectedCount != 0) {
      const auto* data = selectedInput.GetTensorData<std::int64_t>();
      selected.assign(data, data + selectedCount);
    }
    std::vector<float> allOutputs(static_cast<std::size_t>(tokens * hiddenSize));
    for (std::int64_t token = 0; token < tokens; ++token) {
      const auto* offset = hiddenData + token * hiddenSize;
      const auto ropeOffset = perToken ? token * rotaryDim : std::size_t{0};
      const std::vector<float> tokenCos(cos.begin() + ropeOffset,
                                        cos.begin() + ropeOffset + rotaryDim);
      const std::vector<float> tokenSin(sin.begin() + ropeOffset,
                                        sin.begin() + ropeOffset + rotaryDim);
      std::vector<std::int64_t> tokenSelected;
      if (maskMode) {
        const auto visible = cachedTokens + token + 1;
        for (std::int64_t index = 0; index < keyTokens; ++index) {
          const auto bit = selected[static_cast<std::size_t>(token * keyTokens + index)];
          if (bit != 0 && (bit != 1 || index >= visible))
            throw std::runtime_error("Qwen4Attention non-causal or non-binary mask");
          if (bit == 1)
            tokenSelected.push_back(index);
        }
        if (tokenSelected.empty())
          throw std::runtime_error("Qwen4Attention empty causal mask row");
      }
      else {
        tokenSelected = selected;
      }
      const auto result = ndnsf::di::qwen4::qwen4AttentionStep(
        std::vector<float>(offset, offset + hiddenSize), weights, state, hiddenSize,
        heads, kvHeads, headDim, tokenCos, tokenSin, tokenSelected);
      std::copy(result.output.begin(), result.output.end(),
                allOutputs.begin() + token * hiddenSize);
      state = result.state;
    }
    std::vector<std::int64_t> outputShape{tokens, hiddenSize};
    auto output = ctx.GetOutput(0, outputShape);
    std::copy(allOutputs.begin(), allOutputs.end(), output.GetTensorMutableData<float>());
    std::vector<std::int64_t> keyShape{keyTokens, kvWidth};
    auto keys = ctx.GetOutput(1, keyShape);
    std::copy(state.keys.begin(), state.keys.end(), keys.GetTensorMutableData<float>());
    auto values = ctx.GetOutput(2, keyShape);
    std::copy(state.values.begin(), state.values.end(), values.GetTensorMutableData<float>());
  }
};

struct AttentionOp : Ort::CustomOpBase<AttentionOp, AttentionKernel>
{
  explicit AttentionOp(const char* provider) : m_provider(provider) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new AttentionKernel(api, info);
  }
  const char* GetName() const { return "Attention"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 13; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    if (index == 11 || index == 12) return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 3; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }

private:
  const char* m_provider;
};

struct QsaSelectKernel
{
  QsaSelectKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto config = ctx.GetInput(2);
    const auto* configData = config.GetTensorData<std::int64_t>();
    if (configData[0] != 6)
      throw std::runtime_error("Qwen4QsaSelect config must contain six integers");
    const auto queryHeads = configData[1];
    const auto headDim = configData[2];
    const auto tokens = configData[3];
    const auto blockSize = configData[4];
    const auto blockTopK = configData[5];
    const auto* queryData = ctx.GetInput(0).GetTensorData<float>();
    const auto* keyData = ctx.GetInput(1).GetTensorData<float>();
    const std::vector<float> query(queryData, queryData + queryHeads * headDim);
    const std::vector<float> keys(keyData, keyData + tokens * headDim);
    const auto selected = ndnsf::di::qwen4::qwen4QsaSelect(
      query, queryHeads, headDim, keys, tokens, blockSize, blockTopK);
    std::vector<std::int64_t> shape{static_cast<std::int64_t>(selected.size())};
    auto output = ctx.GetOutput(0, shape);
    std::copy(selected.begin(), selected.end(), output.GetTensorMutableData<std::int64_t>());
  }
};

struct QsaSelectOp : Ort::CustomOpBase<QsaSelectOp, QsaSelectKernel>
{
  explicit QsaSelectOp(const char* provider) : m_provider(provider) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new QsaSelectKernel(api, info);
  }
  const char* GetName() const { return "QsaSelect"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 3; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    return index == 2 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 :
                        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
  }

private:
  const char* m_provider;
};

struct QsaProjectKernel
{
  QsaProjectKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto config = ctx.GetInput(6);
    if (config.GetTensorTypeAndShapeInfo().GetElementCount() != 5)
      throw std::runtime_error("Qwen4QsaProject config must contain five integers");
    const auto* configData = config.GetTensorData<std::int64_t>();
    if (configData[0] != 5)
      throw std::runtime_error("Qwen4QsaProject config must contain five integers");
    const auto hiddenSize = configData[1];
    const auto queryHeads = configData[2];
    const auto kvHeads = configData[3];
    const auto headDim = configData[4];
    const auto hiddenShape = ctx.GetInput(0).GetTensorTypeAndShapeInfo().GetShape();
    const auto cosShape = ctx.GetInput(4).GetTensorTypeAndShapeInfo().GetShape();
    const auto sinShape = ctx.GetInput(5).GetTensorTypeAndShapeInfo().GetShape();
    const bool batched = hiddenShape.size() == 2 && cosShape.size() == 2;
    const auto tokens = batched ? hiddenShape[0] : 1;
    if (batched && (hiddenShape[1] != hiddenSize || cosShape[0] != tokens ||
                    sinShape != cosShape))
      throw std::runtime_error("Qwen4QsaProject input shape");
    auto copy = [](const Ort::ConstValue& value) {
      const auto count = value.GetTensorTypeAndShapeInfo().GetElementCount();
      const auto* data = value.GetTensorData<float>();
      return count == 0 ? std::vector<float>{} : std::vector<float>(data, data + count);
    };
    const auto result = ndnsf::di::qwen4::qwen4QsaProject(
      copy(ctx.GetInput(0)), hiddenSize, copy(ctx.GetInput(1)), copy(ctx.GetInput(2)),
      copy(ctx.GetInput(3)), queryHeads, kvHeads, headDim, copy(ctx.GetInput(4)),
      copy(ctx.GetInput(5)), tokens);
    std::vector<std::int64_t> qShape{queryHeads, headDim};
    std::vector<std::int64_t> kShape{kvHeads, headDim};
    if (batched) {
      qShape.insert(qShape.begin(), tokens);
      kShape = {tokens, kvHeads * headDim};
    }
    auto query = ctx.GetOutput(0, qShape);
    std::copy(result.query.begin(), result.query.end(), query.GetTensorMutableData<float>());
    auto key = ctx.GetOutput(1, kShape);
    std::copy(result.key.begin(), result.key.end(), key.GetTensorMutableData<float>());
  }
};

struct QsaProjectOp : Ort::CustomOpBase<QsaProjectOp, QsaProjectKernel>
{
  explicit QsaProjectOp(const char* provider) : m_provider(provider) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new QsaProjectKernel(api, info);
  }
  const char* GetName() const { return "QsaProject"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 7; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    return index == 6 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 :
                        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 2; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }

private:
  const char* m_provider;
};

struct MoePartialKernel
{
  MoePartialKernel(const OrtApi&, const OrtKernelInfo*) {}
  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto config = ctx.GetInput(4);
    const auto* c = config.GetTensorData<std::int64_t>();
    if (c[0] != 8) throw std::runtime_error("Qwen4MoePartial config must contain eight integers");
    const auto tokens=c[1], hiddenSize=c[2], intermediate=c[3], experts=c[4],
               topK=c[5], lo=c[6], hi=c[7];
    auto copy=[](const Ort::ConstValue& v,std::size_t n){const auto*p=v.GetTensorData<float>();return std::vector<float>(p,p+n);};
    const auto hidden=copy(ctx.GetInput(0),tokens*hiddenSize);
    const auto router=copy(ctx.GetInput(1),experts*hiddenSize);
    const auto gateUp=copy(ctx.GetInput(2),experts*2*intermediate*hiddenSize);
    const auto down=copy(ctx.GetInput(3),experts*hiddenSize*intermediate);
    const auto routing=ndnsf::di::qwen4::qwen4MoeRoute(hidden,tokens,hiddenSize,experts,topK,router);
    const auto result=ndnsf::di::qwen4::qwen4MoePartial(hidden,routing,tokens,hiddenSize,
      intermediate,topK,gateUp,down,lo,hi);
    std::vector<std::int64_t> shape{tokens,hiddenSize};
    auto out=ctx.GetOutput(0,shape);std::copy(result.begin(),result.end(),out.GetTensorMutableData<float>());
  }
};
struct MoePartialOp : Ort::CustomOpBase<MoePartialOp,MoePartialKernel>{
  explicit MoePartialOp(const char* p):m_provider(p){}
  void* CreateKernel(const OrtApi& api,const OrtKernelInfo* info)const{return new MoePartialKernel(api,info);}
  const char* GetName()const{return "MoePartial";}
  const char* GetExecutionProviderType()const{return m_provider;}
  size_t GetInputTypeCount()const{return 5;}
  ONNXTensorElementDataType GetInputType(size_t i)const{return i==4?ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64:ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;}
  size_t GetOutputTypeCount()const{return 1;}
  ONNXTensorElementDataType GetOutputType(size_t)const{return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;}
private: const char* m_provider;
};
struct MoeSharedKernel
{
  MoeSharedKernel(const OrtApi&, const OrtKernelInfo*) {}
  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto config = ctx.GetInput(5);
    // Earlier toy graphs encode four elements and keep the original leading tag, 5.
    const auto length = config.GetTensorTypeAndShapeInfo().GetElementCount();
    if (length != 4 && length != 5)
      throw std::runtime_error("Qwen4MoeShared config length");
    const auto* c = config.GetTensorData<std::int64_t>();
    const auto hiddenSize = c[2], intermediate = c[3];
    const auto hiddenValue = ctx.GetInput(0);
    const auto info = hiddenValue.GetTensorTypeAndShapeInfo();
    const auto count = info.GetElementCount();
    if (c[0] != 5 || c[1] < 0 || hiddenSize <= 0 || intermediate <= 0 ||
        intermediate > std::numeric_limits<std::int64_t>::max() / hiddenSize ||
        count == 0 || count % hiddenSize != 0 ||
        count > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
      throw std::runtime_error("Qwen4MoeShared config geometry");
    const auto tokens = static_cast<std::int64_t>(count / hiddenSize);
    if (c[1] != 0 ? c[1] != tokens : info.GetShape() != std::vector<std::int64_t>{tokens, hiddenSize})
      throw std::runtime_error("Qwen4MoeShared input shape");
    const auto copy = [] (const Ort::ConstValue& value, std::size_t size) {
      if (value.GetTensorTypeAndShapeInfo().GetElementCount() != size)
        throw std::runtime_error("Qwen4MoeShared tensor size mismatch");
      const auto* data = value.GetTensorData<float>();
      return std::vector<float>(data, data + size);
    };
    const auto hidden = copy(hiddenValue, count);
    const auto width = intermediate * hiddenSize;
    const auto output = ndnsf::di::qwen4::qwen4MoeShared(hidden, tokens, hiddenSize, intermediate,
      copy(ctx.GetInput(1), width), copy(ctx.GetInput(2), width),
      copy(ctx.GetInput(3), width), copy(ctx.GetInput(4), hiddenSize));
    std::vector<std::int64_t> shape{tokens, hiddenSize};
    auto out = ctx.GetOutput(0, shape);
    std::copy(output.begin(), output.end(), out.GetTensorMutableData<float>());
  }
};
struct MoeSharedOp : Ort::CustomOpBase<MoeSharedOp,MoeSharedKernel>{
  explicit MoeSharedOp(const char* p):m_provider(p){}
  void* CreateKernel(const OrtApi& api,const OrtKernelInfo* info)const{return new MoeSharedKernel(api,info);}
  const char* GetName()const{return "MoeShared";}
  const char* GetExecutionProviderType()const{return m_provider;}
  size_t GetInputTypeCount()const{return 6;}
  ONNXTensorElementDataType GetInputType(size_t i)const{return i==5?ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64:ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;}
  size_t GetOutputTypeCount()const{return 1;}
  ONNXTensorElementDataType GetOutputType(size_t)const{return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;}
private: const char* m_provider;
};



struct QsaSelectRopeKernel
{
  QsaSelectRopeKernel(const OrtApi&, const OrtKernelInfo*) {}
  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto config = ctx.GetInput(5);
    const auto* c = config.GetTensorData<std::int64_t>();
    const auto queryHeads = c[0], headDim = c[1], tokens = c[2],
               blockSize = c[3], blockTopK = c[4];
    auto copy = [](const Ort::ConstValue& v, std::size_t n) {
      if (v.GetTensorTypeAndShapeInfo().GetElementCount() != n)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* p = v.GetTensorData<float>();
      return std::vector<float>(p, p + n);
    };
    const auto selected = ndnsf::di::qwen4::qwen4QsaSelectRope(
      copy(ctx.GetInput(0), queryHeads * headDim),
      queryHeads, headDim,
      copy(ctx.GetInput(1), tokens * headDim), tokens,
      copy(ctx.GetInput(2), headDim),
      copy(ctx.GetInput(3), tokens * headDim),
      copy(ctx.GetInput(4), tokens * headDim), blockSize, blockTopK);
    std::vector<std::int64_t> shape{static_cast<std::int64_t>(selected.size())};
    auto output = ctx.GetOutput(0, shape);
    std::copy(selected.begin(), selected.end(), output.GetTensorMutableData<std::int64_t>());
  }
};
struct QsaSelectRopeOp : Ort::CustomOpBase<QsaSelectRopeOp, QsaSelectRopeKernel>
{
  explicit QsaSelectRopeOp(const char* p) : m_provider(p) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  { return new QsaSelectRopeKernel(api, info); }
  const char* GetName() const { return "QsaSelectRope"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 6; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  { return index == 5 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 :
                        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT; }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  { return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64; }
private:
  const char* m_provider;
};

struct PleNgramContextKernel
{
  PleNgramContextKernel(const OrtApi&, const OrtKernelInfo*) {}
  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto ids = ctx.GetInput(0);
    const auto previous = ctx.GetInput(1);
    const auto config = ctx.GetInput(2);
    if (config.GetTensorTypeAndShapeInfo().GetElementCount() != 8)
      throw std::runtime_error("Qwen4PleNgramContext config must contain eight integers");
    const auto* c = config.GetTensorData<std::int64_t>();
    ndnsf::di::qwen4::PleConfig options;
    options.vocabSize = c[0]; options.eosTokenId = c[1];
    options.ngramVocabSizeBase = c[2]; options.ngramSize = c[3];
    options.headsPerNgram = c[4]; options.pleLayerIndex = c[5]; options.seed = c[6];
    const auto* idData = ids.GetTensorData<std::int64_t>();
    const auto* contextData = previous.GetTensorData<std::int64_t>();
    std::vector<std::int64_t> tokens(idData, idData + ids.GetTensorTypeAndShapeInfo().GetElementCount());
    std::vector<std::int64_t> previousTokens(contextData,
      contextData + previous.GetTensorTypeAndShapeInfo().GetElementCount());
    const auto values = ndnsf::di::qwen4::qwen4PleNgramIdsWithContext(tokens, previousTokens,
                                                                      options);
    std::vector<std::int64_t> shape{static_cast<std::int64_t>(tokens.size()),
      options.headsPerNgram * (options.ngramSize - 1)};
    auto output = ctx.GetOutput(0, shape);
    std::copy(values.begin(), values.end(), output.GetTensorMutableData<std::int64_t>());
  }
};
struct PleNgramContextOp : Ort::CustomOpBase<PleNgramContextOp, PleNgramContextKernel>
{
  explicit PleNgramContextOp(const char* p) : m_provider(p) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  { return new PleNgramContextKernel(api, info); }
  const char* GetName() const { return "PleNgramContext"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 3; }
  ONNXTensorElementDataType GetInputType(size_t) const
  { return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64; }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  { return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64; }
private:
  const char* m_provider;
};

struct MoeExpertPartialKernel
{
  MoeExpertPartialKernel(const OrtApi&, const OrtKernelInfo*) {}
  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto config = ctx.GetInput(4);
    const auto* c = config.GetTensorData<std::int64_t>();
    if (c[0] != 8) throw std::runtime_error("Qwen4MoeExpertPartial config must contain eight integers");
    const auto tokens = c[1], hiddenSize = c[2], intermediate = c[3], experts = c[4],
               topK = c[5], expertBegin = c[6], expertEnd = c[7];
    auto copy = [](const Ort::ConstValue& v, std::size_t n) {
      if (v.GetTensorTypeAndShapeInfo().GetElementCount() != n)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* p = v.GetTensorData<float>();
      return std::vector<float>(p, p + n);
    };
    const auto hidden = copy(ctx.GetInput(0), tokens * hiddenSize);
    const auto router = copy(ctx.GetInput(1), experts * hiddenSize);
    const auto gateUp = copy(ctx.GetInput(2), experts * 2 * intermediate * hiddenSize);
    const auto down = copy(ctx.GetInput(3), experts * hiddenSize * intermediate);
    const auto routing = ndnsf::di::qwen4::qwen4MoeRoute(hidden, tokens, hiddenSize, experts,
                                                         topK, router);
    const auto result = ndnsf::di::qwen4::qwen4MoeExpertPartial(
      hidden, routing, tokens, hiddenSize, intermediate, topK, gateUp, down,
      expertBegin, expertEnd);
    std::vector<std::int64_t> shape{tokens, hiddenSize};
    auto output = ctx.GetOutput(0, shape);
    std::copy(result.begin(), result.end(), output.GetTensorMutableData<float>());
  }
};
struct MoeExpertPartialOp : Ort::CustomOpBase<MoeExpertPartialOp, MoeExpertPartialKernel>
{
  explicit MoeExpertPartialOp(const char* p) : m_provider(p) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  { return new MoeExpertPartialKernel(api, info); }
  const char* GetName() const { return "MoeExpertPartial"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 5; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  { return index == 4 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT; }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const { return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT; }
private:
  const char* m_provider;
};

struct MoeExpertPartialBf16Kernel
{
  MoeExpertPartialBf16Kernel(const OrtApi&, const OrtKernelInfo*) {}
  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto config = ctx.GetInput(4);
    const auto* c = config.GetTensorData<std::int64_t>();
    if (c[0] != 8) throw std::runtime_error("Qwen4MoeExpertPartialBf16 config");
    const auto tokens = c[1], hiddenSize = c[2], intermediate = c[3], experts = c[4],
               topK = c[5], begin = c[6], end = c[7];
    auto copyF = [](const Ort::ConstValue& v, std::size_t n) {
      if (v.GetTensorTypeAndShapeInfo().GetElementCount() != n)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* p = v.GetTensorData<float>();
      return std::vector<float>(p, p + n);
    };
    auto copyBf = [](const Ort::ConstValue& v, std::size_t n) {
      if (v.GetTensorTypeAndShapeInfo().GetElementCount() != n)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* p = v.GetTensorData<std::uint16_t>();
      return std::vector<std::uint16_t>(p, p + n);
    };
    const auto hidden = copyF(ctx.GetInput(0), tokens * hiddenSize);
    const auto router = copyF(ctx.GetInput(1), experts * hiddenSize);
    const auto gateUp = copyBf(ctx.GetInput(2), experts * 2 * intermediate * hiddenSize);
    const auto down = copyBf(ctx.GetInput(3), experts * hiddenSize * intermediate);
    const auto routing = ndnsf::di::qwen4::qwen4MoeRoute(hidden, tokens, hiddenSize, experts,
                                                         topK, router);
    const auto result = ndnsf::di::qwen4::qwen4MoeExpertPartialBf16(
      hidden, routing, tokens, hiddenSize, intermediate, topK, gateUp, down, begin, end);
    std::vector<std::int64_t> shape{tokens, hiddenSize};
    auto output = ctx.GetOutput(0, shape);
    std::copy(result.begin(), result.end(), output.GetTensorMutableData<float>());
  }
};
struct MoeExpertPartialBf16Op : Ort::CustomOpBase<MoeExpertPartialBf16Op, MoeExpertPartialBf16Kernel>
{
  explicit MoeExpertPartialBf16Op(const char* p) : m_provider(p) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  { return new MoeExpertPartialBf16Kernel(api, info); }
  const char* GetName() const { return "MoeExpertPartialBf16"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 5; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    if (index == 2 || index == 3) return ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16;
    if (index == 4) return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const { return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT; }
private:
  const char* m_provider;
};

struct MoeExpertPartialBf16LocalKernel
{
  MoeExpertPartialBf16LocalKernel(const OrtApi&, const OrtKernelInfo* info)
    : outputName(Ort::ConstKernelInfo{info}.GetOutputName(0))
  {
  }

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto config = ctx.GetInput(4);
    if (config.GetTensorTypeAndShapeInfo().GetElementCount() != 10)
      throw std::runtime_error("Qwen4MoeExpertPartialBf16Local config length");
    const auto* c = config.GetTensorData<std::int64_t>();
    const auto hiddenSize = c[2], intermediate = c[3], localExperts = c[4];
    const auto topK = c[5], offset = c[6], begin = c[7], end = c[8], experts = c[9];
    const auto hiddenValue = ctx.GetInput(0);
    const auto hiddenShape = hiddenValue.GetTensorTypeAndShapeInfo().GetShape();
    if (c[0] != 10 || hiddenShape.size() != 2 || hiddenShape[0] <= 0 ||
        hiddenSize <= 0 || hiddenShape[1] != hiddenSize ||
        (c[1] != 0 && c[1] != hiddenShape[0]) || topK <= 0 || topK > experts ||
        offset < 0 || offset >= experts || localExperts <= 0 || localExperts > experts - offset ||
        begin < offset || end <= begin || end - offset > localExperts ||
        experts > std::numeric_limits<std::int64_t>::max() / hiddenSize)
      throw std::runtime_error("Qwen4MoeExpertPartialBf16Local config geometry");
    const auto tokens = hiddenShape[0];
    auto copyF = [](const Ort::ConstValue& v, std::size_t n) {
      if (v.GetTensorTypeAndShapeInfo().GetElementCount() != n)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* p = v.GetTensorData<float>();
      return std::vector<float>(p, p + n);
    };
    const auto bf16Bytes = [] (const Ort::ConstValue& value) {
      const auto elements = value.GetTensorTypeAndShapeInfo().GetElementCount();
      if (elements > std::numeric_limits<std::size_t>::max() / sizeof(std::uint16_t))
        throw std::runtime_error("Qwen4MoeExpertPartialBf16Local weight size");
      return ndn::span<const std::uint8_t>(
        static_cast<const std::uint8_t*>(value.GetTensorRawData()),
        elements * sizeof(std::uint16_t));
    };
    const auto hiddenCount = hiddenValue.GetTensorTypeAndShapeInfo().GetElementCount();
    const auto hidden = copyF(hiddenValue, hiddenCount);
    const auto router = copyF(ctx.GetInput(1), experts * hiddenSize);
    const auto gateUp = bf16Bytes(ctx.GetInput(2));
    const auto down = bf16Bytes(ctx.GetInput(3));
    const auto routing = ndnsf::di::qwen4::qwen4MoeRoute(hidden, tokens, hiddenSize, experts,
                                                         topK, router);
    const bool trace = ndn_cxx_getLogger().isLevelEnabled(ndn::util::LogLevel::DEBUG);
    std::vector<std::int64_t> executed(trace ? routing.indices.size() : 0);
    const auto result = ndnsf::di::qwen4::qwen4MoeExpertPartialBf16Local(
      hidden, routing, tokens, hiddenSize, intermediate, topK, gateUp, down,
      localExperts, offset, begin, end, executed);
    std::vector<std::int64_t> shape{tokens, hiddenSize};
    auto output = ctx.GetOutput(0, shape);
    std::copy(result.begin(), result.end(), output.GetTensorMutableData<float>());
    if (trace) {
      NDN_LOG_DEBUG("QWEN4_EXPERT_ROUTE output=" << outputName << " tokens=" << tokens
                    << " top_k=" << topK << " begin=" << begin << " end=" << end
                    << formatExpertRouting(routing.indices, executed));
    }
  }

  std::string outputName;
};
struct MoeExpertPartialBf16LocalOp
  : Ort::CustomOpBase<MoeExpertPartialBf16LocalOp, MoeExpertPartialBf16LocalKernel>
{
  explicit MoeExpertPartialBf16LocalOp(const char* p) : m_provider(p) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  { return new MoeExpertPartialBf16LocalKernel(api, info); }
  const char* GetName() const { return "MoeExpertPartialBf16Local"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 5; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    if (index == 2 || index == 3) return ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16;
    if (index == 4) return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const { return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT; }
private:
  const char* m_provider;
};

struct QsaSelectRopeMaskKernel
{
  QsaSelectRopeMaskKernel(const OrtApi&, const OrtKernelInfo*) {}
  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto config = ctx.GetInput(5);
    if (config.GetTensorTypeAndShapeInfo().GetElementCount() != 5)
      throw std::runtime_error("Qwen4QsaSelectRopeMask config length");
    const auto* c = config.GetTensorData<std::int64_t>();
    const auto qh = c[0], hd = c[1], block = c[3], topk = c[4];
    const auto queryShape = ctx.GetInput(0).GetTensorTypeAndShapeInfo().GetShape();
    const auto keyShape = ctx.GetInput(1).GetTensorTypeAndShapeInfo().GetShape();
    if (qh <= 0 || hd <= 0 || qh > std::numeric_limits<std::int64_t>::max() / hd ||
        queryShape.empty() || keyShape.size() != 2 || keyShape[1] != hd ||
        queryShape[0] <= 0 || keyShape[0] < queryShape[0] ||
        (c[2] != 0 && c[2] != queryShape[0]))
      throw std::runtime_error("Qwen4QsaSelectRopeMask input shape");
    const auto queryTokens = queryShape[0];
    const auto keyTokens = keyShape[0];
    if (queryShape != std::vector<std::int64_t>{queryTokens, qh, hd} &&
        queryShape != std::vector<std::int64_t>{queryTokens, qh * hd})
      throw std::runtime_error("Qwen4QsaSelectRopeMask query shape");
    auto copy = [](const Ort::ConstValue& v, std::size_t n) {
      if (v.GetTensorTypeAndShapeInfo().GetElementCount() != n)
        throw std::runtime_error("Qwen4 tensor size mismatch");
      const auto* p = v.GetTensorData<float>();
      return std::vector<float>(p, p + n);
    };
    const auto cosInfo = ctx.GetInput(3).GetTensorTypeAndShapeInfo();
    const auto sinInfo = ctx.GetInput(4).GetTensorTypeAndShapeInfo();
    const auto cosShape = cosInfo.GetShape();
    if (cosShape != sinInfo.GetShape() ||
        (cosShape.size() == 2 && cosShape[0] != keyTokens))
      throw std::runtime_error("Qwen4QsaSelectRopeMask rope shape");
    const auto ropeCount = cosInfo.GetElementCount();
    const auto mask = ndnsf::di::qwen4::qwen4QsaSelectRopeMask(
      copy(ctx.GetInput(0), queryTokens * qh * hd), qh, hd,
      copy(ctx.GetInput(1), keyTokens * hd), queryTokens, keyTokens,
      copy(ctx.GetInput(2), hd), copy(ctx.GetInput(3), ropeCount),
      copy(ctx.GetInput(4), ropeCount), block, topk);
    std::vector<std::int64_t> shape{queryTokens, keyTokens};
    auto output = ctx.GetOutput(0, shape);
    std::copy(mask.begin(), mask.end(), output.GetTensorMutableData<std::int64_t>());
  }
};
struct QsaSelectRopeMaskOp
  : Ort::CustomOpBase<QsaSelectRopeMaskOp, QsaSelectRopeMaskKernel>
{
  explicit QsaSelectRopeMaskOp(const char* p) : m_provider(p) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  { return new QsaSelectRopeMaskKernel(api, info); }
  const char* GetName() const { return "QsaSelectRopeMask"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 6; }
  ONNXTensorElementDataType GetInputType(size_t i) const
  { return i == 5 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT; }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const { return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64; }
private:
  const char* m_provider;
};

struct MoeSumKernel
{
  MoeSumKernel(const OrtApi&, const OrtKernelInfo*) {}
  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    auto copy = [](const Ort::ConstValue& v) {
      const auto* p = v.GetTensorData<float>();
      return std::vector<float>(p, p + v.GetTensorTypeAndShapeInfo().GetElementCount());
    };
    const auto a = copy(ctx.GetInput(0));
    const auto b = copy(ctx.GetInput(1));
    if (a.size() != b.size())
      throw std::runtime_error("Qwen4MoeSum size");
    const auto* r0 = ctx.GetInput(2).GetTensorData<std::int64_t>();
    const auto* r1 = ctx.GetInput(3).GetTensorData<std::int64_t>();
    const auto* c = ctx.GetInput(4).GetTensorData<std::int64_t>();
    if (c[0] != 6) throw std::runtime_error("Qwen4MoeSum config");
    const auto result = ndnsf::di::qwen4::qwen4MoeSumChecked(
      {a, b}, a.size(), {r0[0], r1[0]}, c[1], c[2], c[3], c[4], c[5], c[6]);
    std::vector<std::int64_t> outShape{1, static_cast<std::int64_t>(a.size())};
    auto output = ctx.GetOutput(0, outShape);
    std::copy(result.begin(), result.end(), output.GetTensorMutableData<float>());
  }
  static std::int64_t tokensFrom(Ort::KernelContext&) { return 0; }
};
struct MoeSumOp : Ort::CustomOpBase<MoeSumOp, MoeSumKernel>
{
  explicit MoeSumOp(const char* p) : m_provider(p) {}
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  { return new MoeSumKernel(api, info); }
  const char* GetName() const { return "MoeSum"; }
  const char* GetExecutionProviderType() const { return m_provider; }
  size_t GetInputTypeCount() const { return 5; }
  ONNXTensorElementDataType GetInputType(size_t i) const
  {
    if (i == 2 || i == 3 || i == 4) return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const { return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT; }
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
      static PleNgramContextOp ngramContext("CPUExecutionProvider");
      static PleLayerOp layer("CPUExecutionProvider");
      static HcMixOp hc("CPUExecutionProvider");
      static MoeForwardOp moe("CPUExecutionProvider");
      static GatedDeltaOp delta("CPUExecutionProvider");
      static HcExpandOp expand("CPUExecutionProvider");
      static AttentionOp attention("CPUExecutionProvider");
      static QsaSelectOp qsa("CPUExecutionProvider");
      static QsaSelectRopeOp qsaRope("CPUExecutionProvider");
      static QsaSelectRopeMaskOp qsaRopeMask("CPUExecutionProvider");
      static QsaProjectOp qsaProject("CPUExecutionProvider");
      static MoePartialOp moePartial("CPUExecutionProvider");
      static MoeExpertPartialOp moeExpertPartial("CPUExecutionProvider");
      static MoeExpertPartialBf16Op moeExpertPartialBf16("CPUExecutionProvider");
      static MoeExpertPartialBf16LocalOp moeExpertPartialBf16Local("CPUExecutionProvider");
      static MoeSumOp moeSum("CPUExecutionProvider");
      static MoeSharedOp moeShared("CPUExecutionProvider");
      Ort::CustomOpDomain result("ndnsf.qwen4");
      result.Add(&ngram);
      result.Add(&gather);
      result.Add(&ngramContext);
      result.Add(&layer);
      result.Add(&hc);
      result.Add(&moe);
      result.Add(&delta);
      result.Add(&expand);
      result.Add(&attention);
      result.Add(&qsa);
      result.Add(&qsaRope);
      result.Add(&qsaRopeMask);
      result.Add(&qsaProject);
      result.Add(&moePartial);
      result.Add(&moeExpertPartial);
      result.Add(&moeExpertPartialBf16);
      result.Add(&moeExpertPartialBf16Local);
      result.Add(&moeSum);
      result.Add(&moeShared);
      return result;
    }();
    return ortApi->AddCustomOpDomain(options, domain);
  }
  catch (const std::exception& error) {
    return ortApi->CreateStatus(ORT_FAIL, error.what());
  }
}
