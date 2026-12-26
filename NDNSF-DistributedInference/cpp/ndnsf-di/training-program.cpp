#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"

#include <onnx/onnx_pb.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

namespace ndnsf::di {
namespace {

bool
isCanonicalDigest(const std::string& value)
{
  return value.empty() ||
    (value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
     std::all_of(value.begin() + 7, value.end(), [] (unsigned char c) {
       return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
     }));
}

void
requireFixedShape(const std::vector<std::int64_t>& shape, const char* label)
{
  if (shape.empty())
    throw std::invalid_argument(std::string(label) + " shape must be non-empty");
  for (const auto dimension : shape) {
    if (dimension <= 0)
      throw std::invalid_argument(std::string(label) + " shape dimensions must be positive");
  }
}

std::uint64_t
shapeElements(const std::vector<std::int64_t>& shape, const char* label)
{
  std::uint64_t count = 1;
  for (const auto dimension : shape) {
    const auto value = static_cast<std::uint64_t>(dimension);
    if (count > std::numeric_limits<std::uint64_t>::max() / value)
      throw std::overflow_error(std::string(label) + " shape product overflows uint64");
    count *= value;
  }
  return count;
}

void
requireFiniteValues(const std::vector<float>& values, const char* label)
{
  for (const auto value : values) {
    if (!std::isfinite(value))
      throw std::invalid_argument(std::string(label) + " contains a non-finite value");
  }
}

std::vector<float>
flattenInitialValues(const std::vector<std::vector<float>>& values)
{
  std::vector<float> result;
  for (const auto& parameter : values) {
    requireFiniteValues(parameter, "training initial value");
    result.insert(result.end(), parameter.begin(), parameter.end());
  }
  return result;
}

std::vector<std::int64_t>
fixedContractShape(const NativeTensorContract& contract, const std::string& name, const char* label)
{
  std::vector<std::int64_t> result;
  for (const auto& dimension : contract.shape) {
    const auto* fixed = std::get_if<std::int64_t>(&dimension);
    if (fixed == nullptr || *fixed <= 0)
      throw std::invalid_argument(std::string(label) + " has no fixed positive shape: " + name);
    result.push_back(*fixed);
  }
  if (result.empty())
    throw std::invalid_argument(std::string(label) + " has no shape: " + name);
  return result;
}

const NativeTensorContract*
findPort(const std::vector<NativeTensorContract>& ports, const std::string& name)
{
  const auto found = std::find_if(ports.begin(), ports.end(),
    [&name] (const auto& port) { return port.name == name; });
  return found == ports.end() ? nullptr : &*found;
}

void
requireFloat32(const NativeTensorContract& contract, const std::string& name, const char* label)
{
  if (contract.dtype != "float32")
    throw std::invalid_argument(std::string(label) + " must be float32: " + name);
}

void
collectFrozenInitializers(const onnx::ModelProto& model,
                          std::map<std::string, std::string>& entries)
{
  for (const auto& initializer : model.graph().initializer()) {
    if (initializer.name().empty())
      throw std::invalid_argument("training source has an unnamed initializer");
    if (initializer.data_location() == onnx::TensorProto::EXTERNAL)
      throw std::invalid_argument("training source uses an external initializer: " +
                                  initializer.name());
    std::vector<std::uint8_t> serialized(static_cast<std::size_t>(initializer.ByteSizeLong()));
    if (!serialized.empty() &&
        !initializer.SerializeToArray(serialized.data(), static_cast<int>(serialized.size())))
      throw std::invalid_argument("training source initializer cannot be serialized: " +
                                  initializer.name());
    const auto normalized = normalizedOnnxInitializerPayload(serialized);
    if (normalized.dtype == "float32") {
      if (normalized.content.size() % sizeof(float) != 0)
        throw std::invalid_argument("training initializer is not dense float32: " +
                                    initializer.name());
      for (std::size_t offset = 0; offset < normalized.content.size(); offset += sizeof(float)) {
        float value = 0.0f;
        std::memcpy(&value, normalized.content.data() + offset, sizeof(float));
        if (!std::isfinite(value))
          throw std::invalid_argument("training initializer contains a non-finite value: " +
                                      initializer.name());
      }
    }
    if (!entries.emplace(initializer.name(),
          nativePlanningDigest(normalized.content.data(), normalized.content.size())).second)
      throw std::invalid_argument("training source repeats an initializer: " + initializer.name());
  }
}

std::string
frozenDigestFor(const std::vector<std::string>& names,
                const std::map<std::string, std::string>& initializers)
{
  std::vector<std::string> sorted = names;
  std::sort(sorted.begin(), sorted.end());
  for (std::size_t index = 1; index < sorted.size(); ++index)
    if (sorted[index] == sorted[index - 1])
      throw std::invalid_argument("training layout repeats a frozen initializer: " + sorted[index]);
  NativeJson array = NativeJson::array();
  for (const auto& name : sorted) {
    const auto found = initializers.find(name);
    if (found == initializers.end())
      throw std::invalid_argument("training graph is missing frozen initializer: " + name);
    array.push_back(NativeJson{{"contentDigest", found->second}, {"tensorName", name}});
  }
  // Full-parameter programs seal the empty initializer list. An empty string
  // only means the caller supplied no pin before inspecting the source.
  return nativePlanningDigest(nativeCanonicalJson(array));
}

std::vector<std::int64_t>
fixedProtoShape(const onnx::ValueInfoProto& value, const char* label)
{
  if (!value.type().has_tensor_type())
    throw std::invalid_argument(std::string(label) + " is not a tensor: " + value.name());
  const auto& shape = value.type().tensor_type().shape();
  std::vector<std::int64_t> result;
  for (const auto& dim : shape.dim()) {
    if (!dim.has_dim_value() || dim.dim_value() <= 0)
      throw std::invalid_argument(std::string(label) + " has no fixed positive shape: " +
                                  value.name());
    result.push_back(dim.dim_value());
  }
  if (result.empty())
    throw std::invalid_argument(std::string(label) + " has no shape: " + value.name());
  return result;
}

void
requireTrainingInputCache(const onnx::GraphProto& graph)
{
  std::set<std::string> initializers;
  for (const auto& initializer : graph.initializer())
    initializers.insert(initializer.name());
  for (const auto& input : graph.input())
    if (initializers.count(input.name()) != 0)
      throw std::invalid_argument("trainable graph input is also a frozen initializer: " +
                                  input.name());
}

} // namespace

void
TrainingInputPort::validate() const
{
  if (name.empty())
    throw std::invalid_argument("training input name is required");
  if (dtype != "float32")
    throw std::invalid_argument("training input dtype must be float32: " + name);
  requireFixedShape(shape, "training input");
  shapeElements(shape, "training input");
}

void
TrainingParameterPort::validate() const
{
  if (name.empty() || gradientOutput.empty())
    throw std::invalid_argument("training parameter and gradient output names are required");
  if (dtype != "float32")
    throw std::invalid_argument("training parameter dtype must be float32: " + name);
  requireFixedShape(shape, "training parameter");
  if (offset > std::numeric_limits<std::uint64_t>::max() - shapeElements(shape, "training parameter"))
    throw std::overflow_error("training parameter offset overflows uint64");
  if (loraLayer.empty()) {
    if (loraRank != 0 || loraAlpha != 0.0 || !loraFactor.empty())
      throw std::invalid_argument("training LoRA metadata requires a layer identity: " + name);
    if (!frozenLayer.empty())
      throw std::invalid_argument("training frozen layer requires LoRA metadata: " + name);
  }
  else {
    if (loraRank == 0 || !std::isfinite(loraAlpha) || loraAlpha <= 0.0)
      throw std::invalid_argument("training LoRA rank and alpha must be positive: " + name);
    if (frozenLayer.empty())
      throw std::invalid_argument("training LoRA factor requires a frozen layer: " + name);
    if (loraFactor != "A" && loraFactor != "B")
      throw std::invalid_argument("training LoRA factor direction must be A or B: " + name);
    if (shape.size() != 2)
      throw std::invalid_argument("training LoRA factor must be a matrix: " + name);
    // A is [rank, in] and B is [out, rank]; the rank must stay below the
    // frozen layer's other dimension so the adapter never degenerates to a
    // full-rank replacement of the frozen weight.
    if (loraFactor == "A") {
      if (static_cast<std::uint64_t>(shape[0]) != loraRank ||
          loraRank >= static_cast<std::uint64_t>(shape[1]))
        throw std::invalid_argument("training LoRA A factor shape does not match its rank: " + name);
    }
    else {
      if (static_cast<std::uint64_t>(shape[1]) != loraRank ||
          loraRank >= static_cast<std::uint64_t>(shape[0]))
        throw std::invalid_argument("training LoRA B factor shape does not match its rank: " + name);
    }
  }
}

const TrainingInputPort&
TrainingLayout::input(const std::string& name) const
{
  const auto found = std::find_if(inputs.begin(), inputs.end(),
    [&name] (const auto& port) { return port.name == name; });
  if (found == inputs.end())
    throw std::out_of_range("training layout has no input: " + name);
  return *found;
}

std::uint64_t
TrainingLayout::parameterCount() const
{
  std::uint64_t count = 0;
  for (const auto& parameter : parameters) {
    const auto elements = shapeElements(parameter.shape, "training parameter");
    if (count > std::numeric_limits<std::uint64_t>::max() - elements)
      throw std::overflow_error("training parameter count overflows uint64");
    count += elements;
  }
  return count;
}

void
TrainingLayout::validate() const
{
  if (inputs.empty())
    throw std::invalid_argument("training layout requires at least one non-parameter input");
  if (lossOutput.empty())
    throw std::invalid_argument("training layout requires a loss output");
  if (parameters.empty())
    throw std::invalid_argument("training layout requires at least one trainable parameter");
  if (sampleCapacity == 0)
    throw std::invalid_argument("training layout sample capacity must be positive");
  if (predictionInputs.empty())
    throw std::invalid_argument("training layout requires prediction inputs");
  if (predictionOutputNames.empty())
    throw std::invalid_argument("training layout requires prediction outputs");

  std::set<std::string> names;
  const auto addUnique = [&names] (const std::string& value, const char* label) {
    if (value.empty() || !names.insert(value).second)
      throw std::invalid_argument(std::string("training layout has a duplicate or empty ") + label);
  };
  for (const auto& input : inputs) {
    input.validate();
    addUnique(input.name, "input");
  }
  addUnique(lossOutput, "loss output");
  std::set<std::string> gradients{lossOutput};
  std::uint64_t expectedOffset = 0;
  for (const auto& parameter : parameters) {
    parameter.validate();
    addUnique(parameter.name, "parameter input");
    addUnique(parameter.gradientOutput, "gradient output");
    if (!gradients.insert(parameter.gradientOutput).second)
      throw std::invalid_argument("training layout repeats a gradient output: " +
                                  parameter.gradientOutput);
    if (parameter.offset != expectedOffset)
      throw std::invalid_argument("training parameter offsets must be contiguous from zero: " +
                                  parameter.name);
    expectedOffset += shapeElements(parameter.shape, "training parameter");
  }
  if (outputNames.empty())
    throw std::invalid_argument("training layout requires ordered outputs");
  std::set<std::string> ordered;
  for (const auto& output : outputNames)
    if (output.empty() || !ordered.insert(output).second)
      throw std::invalid_argument("training layout has a duplicate or empty output");
  if (ordered != gradients)
    throw std::invalid_argument("training layout outputs must exactly cover loss and parameter gradients");
  std::set<std::string> predictionInputNames;
  for (const auto& input : predictionInputs) {
    input.validate();
    if (!predictionInputNames.insert(input.name).second)
      throw std::invalid_argument("training layout has duplicate or empty prediction inputs");
  }
  std::set<std::string> predictionOutputs;
  for (const auto& name : predictionOutputNames)
    if (name.empty() || !predictionOutputs.insert(name).second)
      throw std::invalid_argument("training layout has duplicate or empty prediction outputs");
  std::set<std::string> frozen;
  for (const auto& name : frozenInitializers) {
    if (name.empty() || !frozen.insert(name).second)
      throw std::invalid_argument("training layout has duplicate or empty frozen initializers");
    if (names.count(name) != 0)
      throw std::invalid_argument("training layout frozen initializer collides with a port: " + name);
  }
  // Every LoRA layer must pair exactly one A and one B factor with the same
  // rank, scaling and frozen base, and that base must be declared frozen.
  struct LoraPair
  {
    std::string frozenLayer;
    std::uint64_t rank = 0;
    double alpha = 0.0;
    bool hasA = false;
    bool hasB = false;
  };
  std::map<std::string, LoraPair> pairs;
  for (const auto& parameter : parameters) {
    if (parameter.loraLayer.empty())
      continue;
    if (frozen.count(parameter.frozenLayer) == 0)
      throw std::invalid_argument("training LoRA frozen layer is not a declared frozen initializer: " +
                                  parameter.frozenLayer);
    auto [found, inserted] = pairs.emplace(parameter.loraLayer,
      LoraPair{parameter.frozenLayer, parameter.loraRank, parameter.loraAlpha});
    if (!inserted) {
      if (found->second.frozenLayer != parameter.frozenLayer ||
          found->second.rank != parameter.loraRank ||
          found->second.alpha != parameter.loraAlpha)
        throw std::invalid_argument("training LoRA pair metadata is inconsistent: " +
                                    parameter.loraLayer);
    }
    bool& flag = parameter.loraFactor == "A" ? found->second.hasA : found->second.hasB;
    if (flag)
      throw std::invalid_argument("training LoRA layer repeats a factor: " + parameter.loraLayer);
    flag = true;
  }
  for (const auto& [layer, pair] : pairs)
    if (!pair.hasA || !pair.hasB)
      throw std::invalid_argument("training LoRA layer requires both A and B factors: " + layer);
}

void
validateTrainingSourceCatalogJson(const std::string& catalogJson)
{
  const auto root = nativeParseJson(catalogJson);
  if (!root.is_object())
    throw std::invalid_argument("training catalog configuration is not an object");
  const auto splitter = root.find("splitter");
  if (splitter == root.end() || !splitter->is_object())
    throw std::invalid_argument("training catalog has no splitter configuration");
  if (splitter->value("kind", std::string{}) != "ONNX_SOURCE")
    throw std::invalid_argument("training requires an ONNX_SOURCE catalog, not " +
      splitter->value("kind", std::string{"<missing>"}));
  if (splitter->value("selection_mode", std::string{}) != "full")
    throw std::invalid_argument("training requires a FULL ONNX_SOURCE selection, not " +
      splitter->value("selection_mode", std::string{"<missing>"}));
}

TrainingProgram::TrainingProgram(std::string trainingModelKey, std::string predictionModelKey,
                                 TrainingLayout layout, std::vector<std::vector<float>> initialValues,
                                 std::string frozenBaseDigest)
  : m_trainingModelKey(std::move(trainingModelKey))
  , m_predictionModelKey(std::move(predictionModelKey))
  , m_layout(std::move(layout))
  , m_initialValues(std::move(initialValues))
  , m_frozenBaseDigest(std::move(frozenBaseDigest))
{
  m_layout.validate();
  if (m_initialValues.size() != m_layout.parameters.size())
    throw std::invalid_argument("training initial values must match the parameter count");
  for (std::size_t index = 0; index < m_initialValues.size(); ++index) {
    if (m_initialValues[index].size() !=
        shapeElements(m_layout.parameters[index].shape, "training parameter"))
      throw std::invalid_argument("training initial value size differs from parameter: " +
                                  m_layout.parameters[index].name);
  }
  requireFiniteValues(flattenInitialValues(m_initialValues), "training initial value");
  NativeJson initial = NativeJson::array();
  for (const auto& values : m_initialValues) {
    NativeJson row = NativeJson::array();
    for (const auto value : values) row.push_back(static_cast<double>(value));
    initial.push_back(std::move(row));
  }
  m_initializerDigest = nativePlanningDigest(nativeCanonicalJson(initial));
  if (!isCanonicalDigest(m_frozenBaseDigest))
    throw std::invalid_argument("training frozen base digest is malformed");
}

namespace {

NativeJson
predictionInputsJson(const std::vector<TrainingInputPort>& inputs)
{
  NativeJson result = NativeJson::array();
  for (const auto& input : inputs)
    result.push_back(NativeJson{{"name", input.name}, {"dtype", input.dtype},
                                {"shape", input.shape}});
  return result;
}

} // namespace

std::string
TrainingProgram::layoutDigest() const
{
  NativeJson inputs = NativeJson::array();
  for (const auto& input : m_layout.inputs)
    inputs.push_back(NativeJson{{"name", input.name}, {"dtype", input.dtype},
                                {"shape", input.shape}});
  NativeJson parameters = NativeJson::array();
  for (const auto& parameter : m_layout.parameters)
    parameters.push_back(NativeJson{{"name", parameter.name},
      {"gradient_output", parameter.gradientOutput}, {"dtype", parameter.dtype},
      {"shape", parameter.shape}, {"offset", parameter.offset},
      {"frozen_layer", parameter.frozenLayer}, {"lora_layer", parameter.loraLayer},
      {"lora_factor", parameter.loraFactor},
      {"lora_rank", parameter.loraRank}, {"lora_alpha", parameter.loraAlpha}});
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-training-layout-v1"},
    {"inputs", std::move(inputs)}, {"loss_output", m_layout.lossOutput},
    {"parameters", std::move(parameters)}, {"output_names", m_layout.outputNames},
    {"prediction_inputs", predictionInputsJson(m_layout.predictionInputs)},
    {"prediction_output_names", m_layout.predictionOutputNames},
    {"frozen_initializers", m_layout.frozenInitializers},
    {"sample_capacity", m_layout.sampleCapacity}}));
}

std::string
TrainingProgram::canonicalJson() const
{
  NativeJson inputs = NativeJson::array();
  for (const auto& input : m_layout.inputs)
    inputs.push_back(NativeJson{{"name", input.name}, {"dtype", input.dtype},
                                {"shape", input.shape}});
  NativeJson parameters = NativeJson::array();
  for (const auto& parameter : m_layout.parameters)
    parameters.push_back(NativeJson{{"name", parameter.name},
      {"gradient_output", parameter.gradientOutput}, {"dtype", parameter.dtype},
      {"shape", parameter.shape}, {"offset", parameter.offset},
      {"frozen_layer", parameter.frozenLayer}, {"lora_layer", parameter.loraLayer},
      {"lora_factor", parameter.loraFactor},
      {"lora_rank", parameter.loraRank}, {"lora_alpha", parameter.loraAlpha}});
  NativeJson initial = NativeJson::array();
  for (const auto& values : m_initialValues) {
    NativeJson row = NativeJson::array();
    for (const auto value : values) row.push_back(static_cast<double>(value));
    initial.push_back(std::move(row));
  }
  return nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-training-program-v1"},
    {"training_model_key", m_trainingModelKey},
    {"prediction_model_key", m_predictionModelKey},
    {"layout_digest", layoutDigest()},
    {"initializer_digest", m_initializerDigest},
    {"frozen_base_digest", m_frozenBaseDigest},
    {"layout", NativeJson{{"inputs", std::move(inputs)},
      {"loss_output", m_layout.lossOutput},
      {"parameters", std::move(parameters)},
      {"output_names", m_layout.outputNames},
      {"prediction_inputs", predictionInputsJson(m_layout.predictionInputs)},
      {"prediction_output_names", m_layout.predictionOutputNames},
      {"frozen_initializers", m_layout.frozenInitializers},
      {"sample_capacity", m_layout.sampleCapacity}}},
    {"initial_values", std::move(initial)}});
}

std::string
TrainingProgram::digest() const
{
  return nativePlanningDigest(canonicalJson());
}

TrainingProgram
TrainingProgram::fromCanonicalJson(const std::string& json)
{
  const auto root = nativeParseJson(json);
  if (root.value("schema", std::string{}) != "ndnsf-di-training-program-v1")
    throw std::invalid_argument("training program schema is unsupported");
  const auto& layoutJson = root.at("layout");
  TrainingLayout layout;
  for (const auto& entry : layoutJson.at("inputs")) {
    TrainingInputPort input;
    input.name = entry.at("name").get<std::string>();
    input.dtype = entry.value("dtype", std::string("float32"));
    input.shape = entry.at("shape").get<std::vector<std::int64_t>>();
    layout.inputs.push_back(std::move(input));
  }
  layout.lossOutput = layoutJson.at("loss_output").get<std::string>();
  for (const auto& entry : layoutJson.at("parameters")) {
    TrainingParameterPort parameter;
    parameter.name = entry.at("name").get<std::string>();
    parameter.gradientOutput = entry.at("gradient_output").get<std::string>();
    parameter.dtype = entry.value("dtype", std::string("float32"));
    parameter.shape = entry.at("shape").get<std::vector<std::int64_t>>();
    parameter.offset = entry.at("offset").get<std::uint64_t>();
    parameter.frozenLayer = entry.value("frozen_layer", std::string{});
    parameter.loraLayer = entry.value("lora_layer", std::string{});
    parameter.loraFactor = entry.value("lora_factor", std::string{});
    parameter.loraRank = entry.value("lora_rank", std::uint64_t{0});
    parameter.loraAlpha = entry.value("lora_alpha", 0.0);
    layout.parameters.push_back(std::move(parameter));
  }
  layout.outputNames = layoutJson.at("output_names").get<std::vector<std::string>>();
  for (const auto& entry : layoutJson.at("prediction_inputs")) {
    TrainingInputPort input;
    input.name = entry.at("name").get<std::string>();
    input.dtype = entry.value("dtype", std::string("float32"));
    input.shape = entry.at("shape").get<std::vector<std::int64_t>>();
    layout.predictionInputs.push_back(std::move(input));
  }
  layout.predictionOutputNames =
    layoutJson.value("prediction_output_names", std::vector<std::string>{"logits"});
  layout.frozenInitializers =
    layoutJson.value("frozen_initializers", std::vector<std::string>{});
  layout.sampleCapacity = layoutJson.at("sample_capacity").get<std::uint64_t>();
  std::vector<std::vector<float>> initial;
  for (const auto& row : root.at("initial_values")) {
    const auto values = row.get<std::vector<double>>();
    std::vector<float> converted(values.begin(), values.end());
    initial.push_back(std::move(converted));
  }
  const auto frozen = root.value("frozen_base_digest", std::string{});
  // The constructor validates one initial value per parameter; use shape-filling
  // zeros only to compute the layout digest before the decoded values exist.
  std::vector<std::vector<float>> shapeProbe;
  for (const auto& parameter : layout.parameters)
    shapeProbe.emplace_back(static_cast<std::size_t>(
      shapeElements(parameter.shape, "training parameter")), 0.0f);
  if (root.value("layout_digest", std::string{}) !=
      TrainingProgram(root.at("training_model_key").get<std::string>(),
                      root.at("prediction_model_key").get<std::string>(), layout, shapeProbe)
        .layoutDigest())
    throw std::invalid_argument("training program layout digest differs from the encoded layout");
  TrainingProgram result(root.at("training_model_key").get<std::string>(),
                         root.at("prediction_model_key").get<std::string>(),
                         std::move(layout), std::move(initial), frozen);
  // A decoded program must reproduce its own canonical encoding; this rejects
  // non-canonical or lossy floats before the program is used.
  if (result.canonicalJson() != nativeCanonicalJson(root))
    throw std::invalid_argument("training program is not canonical JSON");
  if (root.value("initializer_digest", std::string{}) != result.initializerDigest())
    throw std::invalid_argument("training program initializer digest differs from its values");
  return result;
}

void
TrainingProgram::validate(const NativeInspectedModel& trainingModel,
                          const NativeInspectedModel* predictionModel) const
{
  m_layout.validate();
  if (m_trainingModelKey.empty() || m_predictionModelKey.empty())
    throw std::invalid_argument("training program model keys are required");
  if (m_initialValues.size() != m_layout.parameters.size())
    throw std::invalid_argument("training initial values must match the parameter count");

  std::set<std::string> parameterInputs;
  std::set<std::string> gradientOutputs;
  for (const auto& parameter : m_layout.parameters) {
    parameterInputs.insert(parameter.name);
    gradientOutputs.insert(parameter.gradientOutput);
    const auto* input = findPort(trainingModel.graph.modelInputs, parameter.name);
    if (input == nullptr)
      throw std::invalid_argument("training graph is missing parameter input: " + parameter.name);
    requireFloat32(*input, parameter.name, "training parameter input");
    if (fixedContractShape(*input, parameter.name, "training parameter input") != parameter.shape)
      throw std::invalid_argument("training parameter shape differs from graph: " + parameter.name);
    const auto* gradient = findPort(trainingModel.graph.modelOutputs, parameter.gradientOutput);
    if (gradient == nullptr)
      throw std::invalid_argument("training graph is missing gradient output: " +
                                  parameter.gradientOutput);
    requireFloat32(*gradient, parameter.gradientOutput, "training gradient output");
    if (fixedContractShape(*gradient, parameter.gradientOutput, "training gradient output") !=
        parameter.shape)
      throw std::invalid_argument("training gradient shape differs from parameter: " +
                                  parameter.gradientOutput);
  }
  std::set<std::string> expectedInputs = parameterInputs;
  for (const auto& input : m_layout.inputs) {
    if (!expectedInputs.insert(input.name).second)
      throw std::invalid_argument("training layout repeats or collides an input: " + input.name);
    const auto* graphInput = findPort(trainingModel.graph.modelInputs, input.name);
    if (graphInput == nullptr)
      throw std::invalid_argument("training graph is missing input: " + input.name);
    requireFloat32(*graphInput, input.name, "training input");
    if (fixedContractShape(*graphInput, input.name, "training input") != input.shape)
      throw std::invalid_argument("training input shape differs from graph: " + input.name);
  }
  std::set<std::string> graphInputs;
  for (const auto& input : trainingModel.graph.modelInputs) {
    if (!graphInputs.insert(input.name).second)
      throw std::invalid_argument("training graph repeats an input: " + input.name);
  }
  if (graphInputs != expectedInputs)
    throw std::invalid_argument("training graph inputs do not match the training layout");

  const auto* loss = findPort(trainingModel.graph.modelOutputs, m_layout.lossOutput);
  if (loss == nullptr)
    throw std::invalid_argument("training graph is missing loss output: " + m_layout.lossOutput);
  requireFloat32(*loss, m_layout.lossOutput, "training loss output");
  if (fixedContractShape(*loss, m_layout.lossOutput, "training loss output") !=
      std::vector<std::int64_t>{1})
    throw std::invalid_argument("training loss output must have shape [1]");
  std::set<std::string> graphOutputs;
  for (const auto& output : trainingModel.graph.modelOutputs) {
    if (!graphOutputs.insert(output.name).second)
      throw std::invalid_argument("training graph repeats an output: " + output.name);
  }
  std::set<std::string> expectedOutputs = gradientOutputs;
  expectedOutputs.insert(m_layout.lossOutput);
  if (graphOutputs != expectedOutputs)
    throw std::invalid_argument("training graph outputs do not match loss and gradients");

  // The inspected graph snapshot carries no initializer contents; the frozen
  // base comparison is done by validateSource on the actual ONNX protos, and
  // the port mapping is rechecked here against the prepared catalog graph.
  if (predictionModel == nullptr)
    return;

  std::set<std::string> predictionOutputs;
  for (const auto& output : predictionModel->graph.modelOutputs) {
    if (!predictionOutputs.insert(output.name).second)
      throw std::invalid_argument("prediction graph repeats an output: " + output.name);
    if (output.name == m_layout.lossOutput || gradientOutputs.count(output.name) != 0)
      throw std::invalid_argument("prediction graph exposes a training-only output: " + output.name);
  }
  for (const auto& output : m_layout.predictionOutputNames)
    if (predictionOutputs.count(output) == 0)
      throw std::invalid_argument("prediction graph is missing output: " + output);
  std::set<std::string> predictionInputs;
  for (const auto& input : predictionModel->graph.modelInputs) {
    if (!predictionInputs.insert(input.name).second)
      throw std::invalid_argument("prediction graph repeats an input: " + input.name);
  }
  std::set<std::string> expectedPredictionInputs;
  for (const auto& parameter : m_layout.parameters) {
    if (!expectedPredictionInputs.insert(parameter.name).second)
      throw std::invalid_argument("prediction input collides with a parameter: " + parameter.name);
    const auto* input = findPort(predictionModel->graph.modelInputs, parameter.name);
    if (input == nullptr)
      throw std::invalid_argument("prediction graph is missing parameter input: " + parameter.name);
    requireFloat32(*input, parameter.name, "prediction parameter input");
    if (fixedContractShape(*input, parameter.name, "prediction parameter input") != parameter.shape)
      throw std::invalid_argument("prediction parameter shape differs from training: " + parameter.name);
  }
  for (const auto& predictionInput : m_layout.predictionInputs) {
    if (!expectedPredictionInputs.insert(predictionInput.name).second)
      throw std::invalid_argument("prediction layout repeats an input: " + predictionInput.name);
    const auto* input = findPort(predictionModel->graph.modelInputs, predictionInput.name);
    if (input == nullptr)
      throw std::invalid_argument("prediction graph is missing input: " + predictionInput.name);
    requireFloat32(*input, predictionInput.name, "prediction input");
    if (fixedContractShape(*input, predictionInput.name, "prediction input") !=
        predictionInput.shape)
      throw std::invalid_argument("prediction input shape differs from graph: " +
                                  predictionInput.name);
    if (predictionInput.name == TRAINING_FEATURES_INPUT) {
      const auto& trainingInput = m_layout.input(TRAINING_FEATURES_INPUT);
      if (predictionInput.shape.back() != trainingInput.shape.back())
        throw std::invalid_argument("prediction features width differs from training");
    }
  }
  if (predictionInputs != expectedPredictionInputs)
    throw std::invalid_argument("prediction graph inputs do not match the training layout");
}

std::string
TrainingProgram::validateSource(const std::vector<std::uint8_t>& trainingModelBytes,
                                const std::vector<std::uint8_t>* predictionModelBytes) const
{
  m_layout.validate();
  if (m_trainingModelKey.empty() || m_predictionModelKey.empty())
    throw std::invalid_argument("training program model keys are required");
  if (m_initialValues.size() != m_layout.parameters.size())
    throw std::invalid_argument("training initial values must match the parameter count");
  for (std::size_t index = 0; index < m_initialValues.size(); ++index)
    if (m_initialValues[index].size() !=
        shapeElements(m_layout.parameters[index].shape, "training parameter"))
      throw std::invalid_argument("training initial value size differs from parameter: " +
                                  m_layout.parameters[index].name);
  requireFiniteValues(flattenInitialValues(m_initialValues), "training initial value");

  onnx::ModelProto training;
  if (trainingModelBytes.empty() ||
      !training.ParseFromArray(trainingModelBytes.data(), static_cast<int>(trainingModelBytes.size())))
    throw std::invalid_argument("training source bytes are not an ONNX model");
  if (training.training_info_size() != 0)
    throw std::invalid_argument("training source uses ONNX training_info");
  requireTrainingInputCache(training.graph());
  std::map<std::string, std::string> trainingFrozen;
  collectFrozenInitializers(training, trainingFrozen);
  const auto trainingFrozenDigest = frozenDigestFor(m_layout.frozenInitializers, trainingFrozen);
  if (!m_frozenBaseDigest.empty() && m_frozenBaseDigest != trainingFrozenDigest)
    throw std::invalid_argument("training program frozen base digest differs from the training graph");

  std::vector<std::int64_t> featureShape;
  std::map<std::string, std::vector<std::int64_t>> inputShapes;
  for (const auto& input : training.graph().input()) {
    if (!input.type().has_tensor_type() ||
        input.type().tensor_type().elem_type() != onnx::TensorProto::FLOAT)
      throw std::invalid_argument("training graph input is not float32: " + input.name());
    auto shape = fixedProtoShape(input, "training input");
    inputShapes.emplace(input.name(), shape);
    if (input.name() == TRAINING_FEATURES_INPUT)
      featureShape = std::move(shape);
  }
  std::set<std::string> expectedInputs;
  for (const auto& input : m_layout.inputs) {
    if (!expectedInputs.insert(input.name).second)
      throw std::invalid_argument("training layout repeats an input: " + input.name);
    const auto found = inputShapes.find(input.name);
    if (found == inputShapes.end())
      throw std::invalid_argument("training graph is missing layout input: " + input.name);
    if (found->second != input.shape)
      throw std::invalid_argument("training input shape differs from graph: " + input.name);
  }
  for (const auto& parameter : m_layout.parameters) {
    if (!expectedInputs.insert(parameter.name).second)
      throw std::invalid_argument("training layout repeats or collides a parameter: " + parameter.name);
    const auto found = inputShapes.find(parameter.name);
    if (found == inputShapes.end())
      throw std::invalid_argument("training graph is missing parameter input: " + parameter.name);
    if (found->second != parameter.shape)
      throw std::invalid_argument("training parameter shape differs from graph: " + parameter.name);
  }
  if (inputShapes.size() != expectedInputs.size())
    throw std::invalid_argument("training graph has extra inputs outside the layout");
  std::set<std::string> outputNames;
  for (const auto& output : training.graph().output()) {
    if (!output.type().has_tensor_type() ||
        output.type().tensor_type().elem_type() != onnx::TensorProto::FLOAT)
      throw std::invalid_argument("training graph output is not float32: " + output.name());
    outputNames.insert(output.name());
  }
  std::set<std::string> expectedOutputs;
  for (const auto& parameter : m_layout.parameters)
    expectedOutputs.insert(parameter.gradientOutput);
  expectedOutputs.insert(m_layout.lossOutput);
  if (outputNames != expectedOutputs)
    throw std::invalid_argument("training graph outputs do not match loss and gradients");
  bool hasFeatures = false;
  for (const auto& input : m_layout.predictionInputs)
    if (input.name == TRAINING_FEATURES_INPUT) hasFeatures = true;
  if (!hasFeatures)
    throw std::invalid_argument("prediction layout requires the feature input X");

  if (predictionModelBytes == nullptr)
    throw std::invalid_argument("training program requires the paired prediction graph");
  onnx::ModelProto prediction;
  if (predictionModelBytes->empty() ||
      !prediction.ParseFromArray(predictionModelBytes->data(),
                                 static_cast<int>(predictionModelBytes->size())))
    throw std::invalid_argument("prediction source bytes are not an ONNX model");
  if (prediction.training_info_size() != 0)
    throw std::invalid_argument("prediction source uses ONNX training_info");
  requireTrainingInputCache(prediction.graph());
  std::map<std::string, std::string> predictionFrozen;
  collectFrozenInitializers(prediction, predictionFrozen);
  const auto predictionFrozenDigest = frozenDigestFor(m_layout.frozenInitializers, predictionFrozen);
  if (predictionFrozenDigest != trainingFrozenDigest)
    throw std::invalid_argument("prediction graph frozen base differs from the training graph");
  if (prediction.graph().output_size() != static_cast<int>(m_layout.predictionOutputNames.size()))
    throw std::invalid_argument("prediction graph outputs differ from the training layout");
  std::set<std::string> predictionOutputs;
  for (const auto& output : prediction.graph().output()) {
    if (!output.type().has_tensor_type() ||
        output.type().tensor_type().elem_type() != onnx::TensorProto::FLOAT)
      throw std::invalid_argument("prediction graph output is not float32: " + output.name());
    predictionOutputs.insert(output.name());
  }
  for (const auto& name : m_layout.predictionOutputNames)
    if (predictionOutputs.count(name) == 0)
      throw std::invalid_argument("prediction graph is missing output: " + name);
  std::set<std::string> predictionInputNames;
  for (const auto& input : prediction.graph().input()) {
    if (!input.type().has_tensor_type() ||
        input.type().tensor_type().elem_type() != onnx::TensorProto::FLOAT)
      throw std::invalid_argument("prediction graph input is not float32: " + input.name());
    predictionInputNames.insert(input.name());
  }
  std::set<std::string> expectedPredictionInputs;
  for (const auto& parameter : m_layout.parameters) {
    if (!expectedPredictionInputs.insert(parameter.name).second)
      throw std::invalid_argument("prediction input collides with a parameter: " + parameter.name);
    bool found = false;
    for (const auto& input : prediction.graph().input()) {
      if (input.name() != parameter.name) continue;
      if (fixedProtoShape(input, "prediction parameter input") != parameter.shape)
        throw std::invalid_argument("prediction parameter shape differs from training: " + parameter.name);
      found = true;
      break;
    }
    if (!found)
      throw std::invalid_argument("prediction graph is missing parameter input: " + parameter.name);
  }
  for (const auto& predictionInput : m_layout.predictionInputs) {
    if (!expectedPredictionInputs.insert(predictionInput.name).second)
      throw std::invalid_argument("prediction layout repeats an input: " + predictionInput.name);
    bool found = false;
    for (const auto& input : prediction.graph().input()) {
      if (input.name() != predictionInput.name) continue;
      const auto shape = fixedProtoShape(input, "prediction input");
      if (shape != predictionInput.shape)
        throw std::invalid_argument("prediction input shape differs from graph: " +
                                    predictionInput.name);
      if (predictionInput.name == TRAINING_FEATURES_INPUT && !featureShape.empty() &&
          (shape.empty() || shape.back() != featureShape.back()))
        throw std::invalid_argument("prediction features width differs from training");
      found = true;
      break;
    }
    if (!found)
      throw std::invalid_argument("prediction graph is missing input: " + predictionInput.name);
  }
  if (predictionInputNames != expectedPredictionInputs)
    throw std::invalid_argument("prediction graph inputs do not match the training layout");
  return trainingFrozenDigest;
}

} // namespace ndnsf::di
