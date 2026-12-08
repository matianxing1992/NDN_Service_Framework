#include "onnx-runtime-graph-metadata.hpp"

#include <onnx/onnx_pb.h>
#include <onnx/shape_inference/implementation.h>

#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>

#include <algorithm>
#include <cstdio>
#include <limits>
#include <memory>
#include <set>
#include <stdexcept>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace ndnsf::di::detail {
namespace {

using google::protobuf::io::CodedInputStream;

constexpr int MAX_METADATA_BYTES = 64 * 1024 * 1024;
constexpr int MAX_MESSAGE_BYTES = 1024 * 1024;
constexpr int MAX_TENSOR_ELEMENTS = 64;

std::array<std::uint64_t, 7>
fileStamp(const struct stat& status)
{
  return {static_cast<std::uint64_t>(status.st_dev),
          static_cast<std::uint64_t>(status.st_ino),
          static_cast<std::uint64_t>(status.st_size),
          static_cast<std::uint64_t>(status.st_mtim.tv_sec),
          static_cast<std::uint64_t>(status.st_mtim.tv_nsec),
          static_cast<std::uint64_t>(status.st_ctim.tv_sec),
          static_cast<std::uint64_t>(status.st_ctim.tv_nsec)};
}

class UnsupportedProjection : public std::runtime_error
{
public:
  UnsupportedProjection() : std::runtime_error("unsupported ONNX metadata projection") {}
};

void
require(bool condition)
{
  if (!condition) throw UnsupportedProjection();
}

int
readLength(CodedInputStream& input)
{
  std::uint32_t length = 0;
  require(input.ReadVarint32(&length));
  require(length <= static_cast<std::uint32_t>(std::numeric_limits<int>::max()));
  const int remaining = input.BytesUntilLimit();
  require(remaining >= 0 && length <= static_cast<std::uint32_t>(remaining));
  return static_cast<int>(length);
}

void
skipField(CodedInputStream& input, std::uint32_t tag)
{
  std::uint64_t ignored = 0;
  switch (tag & 7) {
    case 0: require(input.ReadVarint64(&ignored)); break;
    case 1: require(input.Skip(8)); break;
    case 2: require(input.Skip(readLength(input))); break;
    case 5: require(input.Skip(4)); break;
    default: throw UnsupportedProjection();
  }
}

template<typename Message>
void
readMessage(CodedInputStream& input, Message& message, int& budget)
{
  const int length = readLength(input);
  require(length <= MAX_MESSAGE_BYTES && length <= budget);
  budget -= length;
  std::string bytes;
  require(input.ReadString(&bytes, length));
  require(message.ParseFromString(bytes));
}

// Retain official TensorProto headers and tiny integral constants. Large raw
// weight fields are skipped in the file stream, never copied into another graph.
void
readInitializer(CodedInputStream& input, onnx::TensorProto& tensor, int& budget)
{
  const auto limit = input.PushLimit(readLength(input));
  bool retainIntegerData = true;
  while (input.BytesUntilLimit() > 0) {
    const auto tag = input.ReadTag();
    require(tag != 0);
    const auto field = tag >> 3;
    const auto wire = tag & 7;
    if (field == onnx::TensorProto::kNameFieldNumber && wire == 2) {
      const int length = readLength(input);
      require(length <= MAX_MESSAGE_BYTES && length <= budget);
      budget -= length;
      require(input.ReadString(tensor.mutable_name(), length));
    }
    else if (field == onnx::TensorProto::kDataTypeFieldNumber && wire == 0) {
      std::uint32_t type = 0;
      require(input.ReadVarint32(&type));
      tensor.set_data_type(type);
    }
    else if (field == onnx::TensorProto::kDimsFieldNumber) {
      auto readDimension = [&] {
        std::uint64_t value = 0;
        require(tensor.dims_size() < MAX_TENSOR_ELEMENTS && input.ReadVarint64(&value));
        tensor.add_dims(static_cast<std::int64_t>(value));
      };
      if (wire == 0) readDimension();
      else if (wire == 2) {
        const auto packed = input.PushLimit(readLength(input));
        while (input.BytesUntilLimit() > 0) readDimension();
        input.PopLimit(packed);
      }
      else throw UnsupportedProjection();
    }
    else if (field == onnx::TensorProto::kRawDataFieldNumber && wire == 2) {
      const int length = readLength(input);
      if (length <= MAX_TENSOR_ELEMENTS * 8 && length <= budget) {
        budget -= length;
        require(input.ReadString(tensor.mutable_raw_data(), length));
      }
      else require(input.Skip(length));
    }
    else if ((field == onnx::TensorProto::kInt64DataFieldNumber ||
              field == onnx::TensorProto::kInt32DataFieldNumber) && (wire == 0 || wire == 2)) {
      auto readInteger = [&] {
        if (tensor.int64_data_size() + tensor.int32_data_size() >= MAX_TENSOR_ELEMENTS ||
            budget < 8) {
          retainIntegerData = false;
          return;
        }
        std::uint64_t value = 0;
        require(input.ReadVarint64(&value));
        budget -= 8;
        if (field == onnx::TensorProto::kInt64DataFieldNumber)
          tensor.add_int64_data(static_cast<std::int64_t>(value));
        else tensor.add_int32_data(static_cast<std::int32_t>(value));
      };
      if (wire == 0) {
        if (retainIntegerData) readInteger();
        if (!retainIntegerData) skipField(input, tag);
      }
      else {
        const auto packed = input.PushLimit(readLength(input));
        while (retainIntegerData && input.BytesUntilLimit() > 0) readInteger();
        require(input.Skip(input.BytesUntilLimit()));
        input.PopLimit(packed);
      }
    }
    else if (field == onnx::TensorProto::kDataLocationFieldNumber && wire == 0) {
      std::uint32_t location = 0;
      require(input.ReadVarint32(&location));
      tensor.set_data_location(static_cast<onnx::TensorProto::DataLocation>(location));
    }
    else if (field == onnx::TensorProto::kExternalDataFieldNumber && wire == 2) {
      readMessage(input, *tensor.add_external_data(), budget);
    }
    else skipField(input, tag);
  }
  if (!retainIntegerData) {
    // Keep the tensor header, but never classify a truncated payload as a literal.
    tensor.clear_int64_data();
    tensor.clear_int32_data();
    tensor.clear_raw_data();
  }
  input.PopLimit(limit);
}

onnx::ModelProto
readProjection(CodedInputStream& input)
{
  onnx::ModelProto model;
  int budget = MAX_METADATA_BYTES;
  bool foundGraph = false;
  while (input.BytesUntilLimit() > 0) {
    const auto tag = input.ReadTag();
    require(tag != 0);
    const auto field = tag >> 3;
    if (field == onnx::ModelProto::kIrVersionFieldNumber && (tag & 7) == 0) {
      std::uint64_t version = 0;
      require(input.ReadVarint64(&version));
      model.set_ir_version(version);
    }
    else if (field == onnx::ModelProto::kOpsetImportFieldNumber && (tag & 7) == 2) {
      readMessage(input, *model.add_opset_import(), budget);
    }
    else if (field == onnx::ModelProto::kFunctionsFieldNumber) {
      throw UnsupportedProjection();
    }
    else if (field == onnx::ModelProto::kGraphFieldNumber && (tag & 7) == 2) {
      require(!foundGraph);
      foundGraph = true;
      auto& graph = *model.mutable_graph();
      const auto limit = input.PushLimit(readLength(input));
      while (input.BytesUntilLimit() > 0) {
        const auto graphTag = input.ReadTag();
        require(graphTag != 0);
        const auto graphField = graphTag >> 3;
        if ((graphTag & 7) != 2) {
          skipField(input, graphTag);
          continue;
        }
        switch (graphField) {
          case onnx::GraphProto::kNodeFieldNumber:
            require(graph.node_size() < 100000);
            readMessage(input, *graph.add_node(), budget);
            break;
          case onnx::GraphProto::kInitializerFieldNumber:
            require(graph.initializer_size() < 100000);
            readInitializer(input, *graph.add_initializer(), budget);
            break;
          case onnx::GraphProto::kInputFieldNumber:
            readMessage(input, *graph.add_input(), budget);
            break;
          case onnx::GraphProto::kOutputFieldNumber:
            readMessage(input, *graph.add_output(), budget);
            break;
          case onnx::GraphProto::kValueInfoFieldNumber:
            readMessage(input, *graph.add_value_info(), budget);
            break;
          case onnx::GraphProto::kSparseInitializerFieldNumber:
            throw UnsupportedProjection();
          default: skipField(input, graphTag); break;
        }
      }
      input.PopLimit(limit);
    }
    else skipField(input, tag);
  }
  require(foundGraph && model.graph().node_size() != 0);
  return model;
}

bool
isIntegral(int type)
{
  return type == onnx::TensorProto::INT64 || type == onnx::TensorProto::INT32 ||
         type == onnx::TensorProto::BOOL;
}

bool
isSmallLiteral(const onnx::TensorProto& tensor)
{
  if (!isIntegral(tensor.data_type())) return false;
  std::uint64_t elements = 1;
  for (auto dimension : tensor.dims()) {
    if (dimension < 0 || dimension > MAX_TENSOR_ELEMENTS) return false;
    // A zero-sized dimension is an empty shape literal, not a payload: it
    // carries no element and is the shape a scalar Reshape consumes.
    if (dimension == 0) {
      elements = 0;
      continue;
    }
    if (elements > MAX_TENSOR_ELEMENTS / static_cast<std::uint64_t>(dimension)) return false;
    elements *= static_cast<std::uint64_t>(dimension);
  }
  const auto width = tensor.data_type() == onnx::TensorProto::INT64 ? 8 :
                     tensor.data_type() == onnx::TensorProto::INT32 ? 4 : 1;
  return tensor.raw_data().size() == elements * width ||
         tensor.int64_data_size() == static_cast<int>(elements) ||
         tensor.int32_data_size() == static_cast<int>(elements);
}

bool
isStandardOperator(const onnx::NodeProto& node)
{
  return node.domain().empty() || node.domain() == "ai.onnx";
}

/** Declared integer input that can hold exactly one control value.
 *
 * A scalar or single-element integer input (a window cursor, a cache length)
 * carries no tensor payload: one integer is a shape/index/control value, so it
 * seeds integer metadata exactly like a small integer literal. Multi-element
 * integer inputs remain externally supplied model data and never seed metadata;
 * a single value cannot hide model computation because the graph classifier
 * already rejects subgraph attributes and only integral tensors stay on this
 * path, whose profile position is bounded separately.
 */
bool
isSingleValueIntegerInput(const onnx::ValueInfoProto& input)
{
  if (!input.has_type() || !input.type().has_tensor_type()) return false;
  const auto& type = input.type().tensor_type();
  if (!isIntegral(type.elem_type()) || !type.has_shape()) return false;
  std::uint64_t elements = 1;
  for (const auto& dimension : type.shape().dim()) {
    if (!dimension.has_dim_value() || dimension.dim_value() < 1 ||
        dimension.dim_value() > MAX_TENSOR_ELEMENTS ||
        elements > MAX_TENSOR_ELEMENTS /
          static_cast<std::uint64_t>(dimension.dim_value())) return false;
    elements *= static_cast<std::uint64_t>(dimension.dim_value());
  }
  return elements == 1;
}

bool
isStructuralInput(const std::string& op, int index)
{
  if (op == "Reshape" || op == "Expand" || op == "Tile" || op == "Squeeze" ||
      op == "Unsqueeze") return index == 1;
  if (op == "Slice") return index >= 1 && index <= 4;
  if (op == "ConstantOfShape") return index == 0;
  if (op == "Range") return index >= 0 && index <= 2;
  if (op == "Pad") return index == 1;
  if (op == "Resize") return index == 3;
  return false;
}

std::set<std::string>
attentionWarmupLengthInputs(const onnx::ModelProto& model)
{
  std::size_t imports = 0;
  for (const auto& entry : model.opset_import()) {
    if (entry.domain() == "com.microsoft") {
      if (entry.version() != 1) return {};
      ++imports;
    }
  }
  if (imports != 1) return {};
  std::map<std::string, const onnx::ValueInfoProto*> graphInputs;
  for (const auto& input : model.graph().input()) graphInputs.emplace(input.name(), &input);
  std::set<std::string> result;
  for (const auto& node : model.graph().node()) {
    if (node.domain() != "com.microsoft" || node.op_type() != "GroupQueryAttention" ||
        node.input_size() <= 6)
      continue;
    // Slot six is the total sequence length, which GroupQueryAttention rejects unless it is
    // positive. It is an Int32 scalar, but "scalar" must be read as "not a vector": the
    // export leaves the shape field off entirely on this input, so requiring a present and
    // empty shape missed it and the warmup then fed the zero payload that fails the op.
    const auto found = graphInputs.find(node.input(6));
    if (found == graphInputs.end()) continue;
    if (!found->second->has_type() || !found->second->type().has_tensor_type()) continue;
    const auto& type = found->second->type().tensor_type();
    if (type.elem_type() != onnx::TensorProto::INT32) continue;
    if (type.has_shape() && type.shape().dim_size() != 0) continue;
    result.insert(node.input(6));
  }
  return result;
}

OnnxRuntimeGraphMetadata
classify(onnx::ModelProto& model, const std::vector<std::string>& exchangeSteps)
{
  auto& graph = *model.mutable_graph();
  const auto microsoftOpsetCount = std::count_if(
    model.opset_import().begin(), model.opset_import().end(),
    [] (const auto& entry) { return entry.domain() == "com.microsoft"; });
  const bool hasOrtContribOpset = microsoftOpsetCount == 1 && std::any_of(
    model.opset_import().begin(), model.opset_import().end(),
    [] (const auto& entry) { return entry.domain() == "com.microsoft" && entry.version() == 1; });
  std::set<std::string> nodeNames;
  std::set<std::string> definitions;
  OnnxRuntimeGraphMetadata result;
  std::size_t exchangeIndex = 0;
  std::map<std::string, int> types;
  std::set<std::string> knownGeometry;
  std::set<std::string> shapeDerivedValues;
  for (const auto& input : graph.input()) {
    require(definitions.insert(input.name()).second);
    if (isSingleValueIntegerInput(input)) knownGeometry.insert(input.name());
  }
  for (const auto& initializer : graph.initializer()) {
    // Old ONNX permits initializers to also be graph inputs. Such a value is
    // externally replaceable, so it must never seed a metadata exception.
    const bool immutable = definitions.insert(initializer.name()).second;
    types[initializer.name()] = initializer.data_type();
    if (immutable && isSmallLiteral(initializer)) knownGeometry.insert(initializer.name());
  }
  for (const auto& node : graph.node()) {
    require(!node.name().empty() && nodeNames.insert(node.name()).second);
    if (node.domain() == "ndnsf.di" && exchangeIndex < exchangeSteps.size()) {
      require((node.op_type() == "TensorExchangeFloat" ||
               node.op_type() == "TensorExchangeFloat16") &&
              node.input_size() == 1 && node.output_size() == 1);
      const auto step = std::find_if(node.attribute().begin(), node.attribute().end(),
        [] (const auto& attribute) { return attribute.name() == "step_id"; });
      require(step != node.attribute().end() &&
              step->s() == exchangeSteps[exchangeIndex]);
      result.hostExchangeNodes.emplace(node.name(), node.op_type());
      ++exchangeIndex;
    }
    else {
      require(isStandardOperator(node) || (hasOrtContribOpset && node.domain() == "com.microsoft"));
    }
    require(std::any_of(node.output().begin(), node.output().end(),
                        [] (const auto& name) { return !name.empty(); }));
    for (const auto& input : node.input()) {
      require(input.empty() || definitions.count(input) != 0);
    }
    for (const auto& attribute : node.attribute()) {
      require(attribute.type() != onnx::AttributeProto::GRAPH &&
              attribute.type() != onnx::AttributeProto::GRAPHS);
    }
    for (const auto& output : node.output()) {
      if (!output.empty()) require(definitions.insert(output).second);
    }
  }
  require(exchangeIndex == exchangeSteps.size());
  onnx::shape_inference::InferShapes(model);
  auto rememberType = [&types] (const auto& value) {
    if (value.has_type() && value.type().has_tensor_type())
      types[value.name()] = value.type().tensor_type().elem_type();
  };
  for (const auto& value : graph.input()) rememberType(value);
  for (const auto& value : graph.output()) rememberType(value);
  for (const auto& value : graph.value_info()) rememberType(value);

  // Operators that can carry shape or index provenance.
  // A candidate is either proven shape/constant/index geometry, or an
  // integral/boolean control node admitted by the approved C5 exception. The
  // exception is bounded at runtime: every CPU tensor is integral, at most 4096
  // elements, and at most 1024 such nodes, all recorded as audit evidence.
  // Floating-point model computation never qualifies and keeps failing closed.
  const std::set<std::string> geometryOps{
    "Add", "And", "BitwiseAnd", "BitwiseNot", "BitwiseOr", "BitwiseXor",
    "Cast", "Concat", "ConstantOfShape", "Div", "Equal", "Expand", "Gather",
    "Greater", "GreaterOrEqual", "Identity", "Less", "LessOrEqual", "Max", "Min",
    "Mod", "Mul", "Not", "Or", "Range", "Reshape", "Slice", "Squeeze", "Sub",
    "Unsqueeze", "Where"};
  std::set<std::string> candidates;
  std::set<std::string> integerMetadataNodes;
  std::set<std::string> shapeDerivedNodes;
  std::set<std::string> noOpNodes;
  std::map<std::string, std::vector<std::pair<std::string, int>>> consumers;
  std::map<std::string, const onnx::NodeProto*> nodes;
  std::set<std::string> graphOutputs;
  for (const auto& output : graph.output()) graphOutputs.insert(output.name());

  // ONNX graphs are topologically ordered. An unresolved/nonstandard value
  // simply prevents an exception. Only single-value integer inputs seed
  // metadata; multi-element integer inputs carry model data and never do.
  for (const auto& node : graph.node()) {
    nodes[node.name()] = &node;
    for (int i = 0; i < node.input_size(); ++i) {
      if (!node.input(i).empty()) consumers[node.input(i)].emplace_back(node.name(), i);
    }
    // ORT contrib operators remain opaque model kernels. Only standard ONNX
    // operators can establish shape provenance or have a removable identity.
    if (!isStandardOperator(node)) continue;
    bool geometry = false;
    bool shapeDerived = false;
    if (node.op_type() == "Constant") {
      for (const auto& attribute : node.attribute()) {
        if (attribute.name() == "value" && attribute.has_t())
          geometry = isSmallLiteral(attribute.t());
      }
    }
    else if (node.op_type() == "Shape" || node.op_type() == "Size") {
      geometry = node.input_size() == 1;
      shapeDerived = true;
    }
    else if (geometryOps.count(node.op_type()) && node.input_size() > 0) {
      geometry = std::all_of(node.input().begin(), node.input().end(), [&] (const auto& name) {
        return name.empty() || knownGeometry.count(name) != 0;
      });
      shapeDerived = std::any_of(node.input().begin(), node.input().end(), [&] (const auto& name) {
        return shapeDerivedValues.count(name) != 0;
      });
    }
    for (const auto& output : node.output()) {
      if (output.empty()) continue;
      const auto type = types.find(output);
      geometry = geometry && type != types.end() && isIntegral(type->second);
    }
    if (geometry) {
      candidates.insert(node.name());
      if (shapeDerived) {
        shapeDerivedNodes.insert(node.name());
      }
      for (const auto& output : node.output()) {
        if (output.empty()) continue;
        knownGeometry.insert(output);
        if (shapeDerived) shapeDerivedValues.insert(output);
      }
    }
    if (node.op_type() == "Identity" && node.input_size() == 1 && node.output_size() == 1)
      noOpNodes.insert(node.name());
    if (node.op_type() == "Cast" && node.input_size() == 1) {
      const auto inputType = types.find(node.input(0));
      for (const auto& attribute : node.attribute()) {
        if (attribute.name() == "to" && inputType != types.end() &&
            attribute.i() == inputType->second) noOpNodes.insert(node.name());
      }
    }
    // Approved integer/boolean host exception: a standard node whose every input
    // and output is integral or boolean carries control/index/cursor/state
    // values, never a floating-point activation. The runtime provider profile
    // enforces the per-tensor and per-provider bounds and records each admitted
    // node for the qualification receipt. A Cast that changes dtype has a float
    // output and therefore never qualifies; an integer value converted to float
    // must cross a CUDA Cast and its arithmetic stays model computation.
    bool integerMetadata = node.input_size() > 0;
    for (const auto& name : node.input()) {
      const auto type = name.empty() ? types.end() : types.find(name);
      if (!name.empty() && (type == types.end() || !isIntegral(type->second)))
        integerMetadata = false;
    }
    for (const auto& name : node.output()) {
      const auto type = name.empty() ? types.end() : types.find(name);
      if (!name.empty() && (type == types.end() || !isIntegral(type->second)))
        integerMetadata = false;
    }
    if (integerMetadata && node.op_type() != "Cast")
      integerMetadataNodes.insert(node.name());
  }

  // Shape-derived integer values remain metadata even when consumed by model
  // arithmetic (for example a dimension scaling position IDs). Literal-only
  // arithmetic needs a structural use, so integer weights are not an exception.
  // Reverse topological order propagates removals in one bounded pass.
  for (auto it = graph.node().rbegin(); it != graph.node().rend(); ++it) {
    const auto& node = *it;
    if (!candidates.count(node.name())) continue;
    bool structuralOnly = true;
    for (const auto& output : node.output()) {
      if (output.empty()) continue;
      if (graphOutputs.count(output)) structuralOnly = false;
      for (const auto& use : consumers[output]) {
        const auto& consumer = *nodes.at(use.first);
        if (!shapeDerivedNodes.count(node.name()) && !candidates.count(use.first) &&
            !(isStandardOperator(consumer) &&
              isStructuralInput(consumer.op_type(), use.second))) structuralOnly = false;
      }
    }
    if (!structuralOnly) candidates.erase(node.name());
  }

  for (const auto& node : graph.node()) {
    if (result.hostExchangeNodes.count(node.name()) != 0) continue;
    if (candidates.count(node.name()) || integerMetadataNodes.count(node.name()))
      result.hostMetadataNodes[node.name()] = node.op_type();
    else if (!isStandardOperator(node) || node.op_type() != "Constant") {
      auto& inventory = noOpNodes.count(node.name()) ? result.optionalModelNodes :
                                                     result.modelNodes;
      inventory[node.name()] = node.op_type();
    }
  }
  std::map<std::string, const onnx::NodeProto*> producers;
  auto castParameters = [] (const onnx::NodeProto& node) {
    std::vector<std::string> attributes;
    for (const auto& attribute : node.attribute()) attributes.push_back(attribute.SerializeAsString());
    std::sort(attributes.begin(), attributes.end());
    return attributes;
  };
  for (const auto& node : graph.node()) {
    if (node.op_type() == "Cast" && node.input_size() == 1 &&
        result.optionalModelNodes.count(node.name())) {
      const auto parent = producers.find(node.input(0));
      if (parent != producers.end() && isStandardOperator(*parent->second) &&
          parent->second->op_type() == "Cast" &&
          castParameters(*parent->second) == castParameters(node)) {
        const auto& parentName = parent->second->name();
        if (result.modelNodes.count(parentName)) result.modelNodeAliases[node.name()] = parentName;
        else {
          const auto alias = result.modelNodeAliases.find(parentName);
          if (alias != result.modelNodeAliases.end()) result.modelNodeAliases[node.name()] = alias->second;
        }
      }
    }
    for (const auto& output : node.output()) {
      if (!output.empty()) producers[output] = &node;
    }
  }
  return result;
}

bool
hasFp32SpatialVideoConvolution(const onnx::GraphProto& graph)
{
  std::set<std::string> spatialKernels;
  for (const auto& kernel : graph.initializer()) {
    if (kernel.data_type() == onnx::TensorProto::FLOAT && kernel.dims_size() == 5 &&
        kernel.dims(2) == 1 && kernel.dims(3) == 3 && kernel.dims(4) == 3) {
      spatialKernels.insert(kernel.name());
    }
  }
  return std::any_of(graph.node().begin(), graph.node().end(), [&] (const auto& node) {
    return isStandardOperator(node) && node.op_type() == "Conv" && node.input_size() >= 2 &&
           spatialKernels.count(node.input(1)) != 0;
  });
}

std::vector<ExternalInitializerMetadata>
collectExternalInitializers(const onnx::GraphProto& graph,
                            const std::map<std::string, std::string>& hostMetadataNodes)
{
  std::set<std::string> hostConsumed;
  for (const auto& node : graph.node()) {
    if (hostMetadataNodes.count(node.name()) == 0) continue;
    for (const auto& input : node.input()) {
      if (!input.empty()) hostConsumed.insert(input);
    }
  }
  std::vector<ExternalInitializerMetadata> result;
  for (const auto& tensor : graph.initializer()) {
    if (tensor.data_location() != onnx::TensorProto::EXTERNAL || tensor.name().empty() ||
        hostConsumed.count(tensor.name()) != 0) {
      continue;
    }
    ExternalInitializerMetadata entry;
    entry.name = tensor.name();
    entry.dataType = tensor.data_type();
    entry.dims.assign(tensor.dims().begin(), tensor.dims().end());
    bool hasOffset = false;
    bool hasLength = false;
    try {
      for (const auto& kv : tensor.external_data()) {
        if (kv.key() == "location") entry.location = kv.value();
        else if (kv.key() == "offset") {
          entry.offset = std::stoull(kv.value());
          hasOffset = true;
        }
        else if (kv.key() == "length") {
          entry.length = std::stoull(kv.value());
          hasLength = true;
        }
      }
    }
    catch (const std::exception&) {
      continue;
    }
    if (!entry.location.empty() && hasOffset && hasLength && entry.length > 0) {
      result.push_back(std::move(entry));
    }
  }
  return result;
}

} // namespace

OnnxRuntimeGraphMetadata
inspectOnnxRuntimeGraphMetadata(const std::string& modelPath, bool collectHostMetadata,
                                const std::vector<std::string>& exchangeSteps)
{
  std::unique_ptr<std::FILE, decltype(&std::fclose)> file(
    std::fopen(modelPath.c_str(), "rb"), &std::fclose);
  if (!file) throw std::runtime_error("cannot open ONNX graph metadata: " + modelPath);
  struct stat before{};
  if (fstat(fileno(file.get()), &before) != 0 || !S_ISREG(before.st_mode) ||
      before.st_size <= 0 || before.st_size > std::numeric_limits<int>::max()) return {};
  OnnxRuntimeGraphMetadata result;
  try {
    google::protobuf::io::FileInputStream stream(fileno(file.get()));
    CodedInputStream input(&stream);
    input.SetTotalBytesLimit(std::numeric_limits<int>::max());
    const auto limit = input.PushLimit(static_cast<int>(before.st_size));
    auto model = readProjection(input);
    require(input.BytesUntilLimit() == 0);
    input.PopLimit(limit);
    const auto warmupInputs = attentionWarmupLengthInputs(model);
    if (collectHostMetadata || !exchangeSteps.empty()) {
      try {
        result = classify(model, exchangeSteps);
      }
      catch (const std::exception&) {
        // A warmup fact cannot relax CUDA placement for a nonstandard graph.
        result = {};
      }
    }
    result.attentionWarmupLengthInputs = warmupInputs;
    result.externalInitializers = collectExternalInitializers(
      model.graph(), result.hostMetadataNodes);
    result.hasFp32SpatialVideoConvolution = hasFp32SpatialVideoConvolution(model.graph());
  }
  catch (const std::exception&) {
    // Unsupported graphs retain the original strict CPU-fallback rejection.
    result = {};
  }
  struct stat after{};
  if (fstat(fileno(file.get()), &after) != 0 || fileStamp(before) != fileStamp(after))
    throw std::runtime_error("ONNX graph changed during metadata inspection");
  result.sourceFileStamp = fileStamp(after);
  return result;
}

void
verifyOnnxRuntimeGraphMetadataSource(const std::string& modelPath,
                                    const OnnxRuntimeGraphMetadata& metadata)
{
  if (metadata.hostMetadataNodes.empty() && metadata.hostExchangeNodes.empty() &&
      metadata.attentionWarmupLengthInputs.empty() &&
      metadata.externalInitializers.empty() && !metadata.hasFp32SpatialVideoConvolution) return;
  struct stat status{};
  if (stat(modelPath.c_str(), &status) != 0 || !S_ISREG(status.st_mode) ||
      fileStamp(status) != metadata.sourceFileStamp)
    throw std::runtime_error("ONNX graph changed before session admission");
}

} // namespace ndnsf::di::detail
