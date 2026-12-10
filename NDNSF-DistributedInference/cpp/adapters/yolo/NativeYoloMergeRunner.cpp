#include "NDNSF-DistributedInference/cpp/adapters/yolo/NativeYoloMergeRunner.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di {
namespace {

// The legacy identity has a fixed adapter-owned dependency set.
const std::vector<std::string>&
canonicalInputNames()
{
  static const std::vector<std::string> names{
    "/model/model.23/one2one_cv2.0/one2one_cv2.0.2/Conv_output_0",
    "/model/model.23/one2one_cv2.1/one2one_cv2.1.2/Conv_output_0",
    "/model/model.23/one2one_cv2.2/one2one_cv2.2.2/Conv_output_0",
    "/model/model.23/one2one_cv3.0/one2one_cv3.0.2/Conv_output_0",
    "/model/model.23/one2one_cv3.1/one2one_cv3.1.2/Conv_output_0",
    "/model/model.23/one2one_cv3.2/one2one_cv3.2.2/Conv_output_0",
  };
  return names;
}

std::vector<std::string>
parseSixUniqueNames(const NativeJson& names, const std::string& failure)
{
  if (!names.is_array() || names.size() != 6) {
    throw std::invalid_argument(failure);
  }
  std::vector<std::string> parsed;
  parsed.reserve(names.size());
  std::set<std::string> unique;
  for (const auto& item : names) {
    if (!item.is_string()) {
      throw std::invalid_argument(failure);
    }
    const auto& name = item.get_ref<const std::string&>();
    if (name.empty() || !unique.insert(name).second) {
      throw std::invalid_argument(failure);
    }
    parsed.push_back(name);
  }
  return parsed;
}

std::vector<std::string>
one2oneInputNames(const NativeJson& postprocessing)
{
  if (!postprocessing.is_object()) {
    throw std::invalid_argument("YOLO one2one postprocessing must be an object");
  }
  const auto found = postprocessing.find("inputNames");
  if (found == postprocessing.end()) {
    throw std::invalid_argument(
      "YOLO one2one postprocessing is missing inputNames");
  }
  return parseSixUniqueNames(*found,
    "YOLO one2one postprocessing requires exactly six unique input names");
}

struct ScaleInputs
{
  const NamedTensor* boxes = nullptr;
  const NamedTensor* scores = nullptr;
  std::size_t height = 0;
  std::size_t width = 0;
  float stride = 0.0f;
};

std::string
metadataValue(const NativeModelRunnerSpec& spec, const std::string& key)
{
  const auto found = spec.metadata.find(key);
  return found == spec.metadata.end() ? std::string() : found->second;
}

std::vector<std::int64_t>
parseShape(const std::string& value)
{
  if (value.empty() || value.back() == ',') {
    throw std::invalid_argument("YOLO Merge output shape is invalid");
  }
  std::vector<std::int64_t> shape;
  std::size_t start = 0;
  while (start < value.size()) {
    const auto end = value.find(',', start);
    const auto part = value.substr(start, end == std::string::npos
                                            ? std::string::npos : end - start);
    if (part.empty()) {
      throw std::invalid_argument("YOLO Merge output shape is invalid");
    }
    std::size_t consumed = 0;
    const auto dimension = std::stoll(part, &consumed);
    if (consumed != part.size() || dimension <= 0) {
      throw std::invalid_argument("YOLO Merge output shape is invalid");
    }
    shape.push_back(dimension);
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
  return shape;
}

float
readFloat(const NamedTensor& tensor, std::size_t index)
{
  float value = 0.0f;
  std::memcpy(&value, tensor.payload.data() + index * sizeof(float), sizeof(float));
  if (!std::isfinite(value)) {
    throw std::invalid_argument("YOLO Merge input contains a non-finite value");
  }
  return value;
}

float
sigmoid(float value)
{
  if (value >= 0.0f) {
    return 1.0f / (1.0f + std::exp(-value));
  }
  const auto exponential = std::exp(value);
  return exponential / (1.0f + exponential);
}

struct Detection
{
  float x1 = 0.0f;
  float y1 = 0.0f;
  float x2 = 0.0f;
  float y2 = 0.0f;
  float confidence = 0.0f;
  std::size_t classId = 0;
  std::size_t ordinal = 0;
};

bool
canonicalOrder(const Detection& left, const Detection& right)
{
  if (left.confidence != right.confidence) {
    return left.confidence > right.confidence;
  }
  if (left.classId != right.classId) {
    return left.classId < right.classId;
  }
  if (left.x1 != right.x1) return left.x1 < right.x1;
  if (left.y1 != right.y1) return left.y1 < right.y1;
  if (left.x2 != right.x2) return left.x2 < right.x2;
  if (left.y2 != right.y2) return left.y2 < right.y2;
  return left.ordinal < right.ordinal;
}

class NativeYoloMergeRunner final : public NativeModelRunner
{
public:
  explicit NativeYoloMergeRunner(NativeModelRunnerSpec spec)
    : m_spec(std::move(spec))
  {
    if (m_spec.kind != "native-yolo-postprocess" ||
        m_spec.backend != "native-yolo-postprocess" || !m_spec.path.empty()) {
      throw std::invalid_argument("YOLO Merge runner must be native and pathless");
    }
    const auto identity = metadataValue(m_spec, "postprocessIdentity");
    if (metadataValue(m_spec, "mergeKind") != "NATIVE_POSTPROCESS" ||
        (identity != NATIVE_YOLO_POSTPROCESS_LEGACY_IDENTITY &&
         identity != NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY) ||
        metadataValue(m_spec, "postprocessOutputName").empty() ||
        metadataValue(m_spec, "postprocessSort") !=
          "confidence-desc,class-asc,xyxy-asc") {
      throw std::invalid_argument("YOLO Merge postprocessing contract is incomplete");
    }
    if (identity == NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY) {
      // The splitter declares box/score pairs for strides 8, 16 and 32. Use
      // that order directly; never infer a role from a name suffix or shape.
      m_inputNames = parseSixUniqueNames(
        nativeParseJson(metadataValue(m_spec, "postprocessInputNames")),
        "YOLO Merge one2one input names are invalid");
      m_scaleNames = {{m_inputNames[0], m_inputNames[1]},
                      {m_inputNames[2], m_inputNames[3]},
                      {m_inputNames[4], m_inputNames[5]}};
    }
    else {
      m_inputNames = canonicalInputNames();
      m_scaleNames = {{canonicalInputNames()[0], canonicalInputNames()[3]},
                      {canonicalInputNames()[1], canonicalInputNames()[4]},
                      {canonicalInputNames()[2], canonicalInputNames()[5]}};
    }
    m_outputName = metadataValue(m_spec, "postprocessOutputName");
    m_outputShape = parseShape(metadataValue(m_spec, "expectedOutputShape"));
    if (m_outputShape.size() != 3 || m_outputShape[0] != 1 ||
        m_outputShape[2] != 6) {
      throw std::invalid_argument("YOLO Merge output contract must be [1,K,6]");
    }
    const auto threshold = metadataValue(m_spec, "postprocessConfidenceThreshold");
    std::size_t consumed = 0;
    m_confidenceThreshold = std::stod(threshold, &consumed);
    if (consumed != threshold.size() || !std::isfinite(m_confidenceThreshold) ||
        m_confidenceThreshold < 0.0 || m_confidenceThreshold > 1.0) {
      throw std::invalid_argument("YOLO Merge confidence threshold is invalid");
    }
    m_evidence = executionEvidenceFromRunnerSpec(
      m_spec, RunnerKind::NativeYoloPostprocess,
      "native-yolo-postprocess-v1", "cpu", "cpu");
  }

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& ctx) final
  {
    std::map<std::string, NamedTensor> tensors;
    if (ctx.inputEdgesByScope.empty() ||
        ctx.inputEdgesByScope.size() > m_inputNames.size()) {
      throw std::invalid_argument("YOLO Merge dependency scope count is invalid");
    }
    for (const auto& item : ctx.inputEdgesByScope) {
      const auto input = ctx.inputsByScope.find(item.first);
      if (input == ctx.inputsByScope.end() ||
          !isEncodedTensorBundle(input->second.payload)) {
        throw std::invalid_argument("YOLO Merge dependency is not an encoded tensor bundle");
      }
      const auto decoded = decodeTensorBundle(input->second.payload);
      const auto& edgeTensorNames = item.second.bundleTensorNames.empty() ?
        item.second.tensors : item.second.bundleTensorNames;
      std::set<std::string> selectedNames(edgeTensorNames.begin(),
                                          edgeTensorNames.end());
      const std::set<std::string> endpointNames(item.second.tensors.begin(),
                                                item.second.tensors.end());
      if (selectedNames.empty()) {
        throw std::invalid_argument(
          "YOLO Merge dependency has no selected tensor names: " + item.first);
      }
      if (selectedNames.size() != edgeTensorNames.size()) {
        throw std::invalid_argument(
          "YOLO Merge dependency repeats selected tensor names: " + item.first);
      }
      if (endpointNames.empty() || endpointNames.size() != item.second.tensors.size() ||
          !std::all_of(endpointNames.begin(), endpointNames.end(), [&] (const auto& name) {
            return selectedNames.find(name) != selectedNames.end();
          })) {
        throw std::invalid_argument(
          "YOLO Merge bundle omits or repeats an endpoint tensor: " + item.first);
      }
      if (decoded.size() != selectedNames.size()) {
        throw std::invalid_argument(
          "YOLO Merge dependency tensor count mismatch: " + item.first +
          " selected=" + std::to_string(selectedNames.size()) +
          " decoded=" + std::to_string(decoded.size()));
      }
      for (const auto& tensor : decoded) {
        if (selectedNames.erase(tensor.name) != 1) {
          throw std::invalid_argument(
            "YOLO Merge dependency tensor name mismatch: " + item.first +
            " decoded=" + tensor.name);
        }
        const auto existing = tensors.find(tensor.name);
        if (existing == tensors.end()) {
          tensors.emplace(tensor.name, tensor);
        }
        else if (existing->second.elementType != tensor.elementType ||
                 existing->second.shape != tensor.shape ||
                 existing->second.payload != tensor.payload) {
          throw std::invalid_argument(
            "YOLO Merge dependency has conflicting copies across scopes: " +
            tensor.name);
        }
      }
      if (!selectedNames.empty()) {
        throw std::invalid_argument(
          "YOLO Merge dependency selection contains tensors absent from bundle: " +
          item.first);
      }
    }
    if (tensors.size() != m_inputNames.size()) {
      throw std::invalid_argument("YOLO Merge dependency tensor set is incomplete or foreign");
    }
    for (const auto& name : m_inputNames) {
      if (tensors.find(name) == tensors.end()) {
        throw std::invalid_argument("YOLO Merge dependency tensor is not admitted: " + name);
      }
    }

    const std::array<std::int64_t, 3> strides{8, 16, 32};
    std::array<ScaleInputs, 3> scales;
    std::int64_t inputHeight = 0;
    std::int64_t inputWidth = 0;
    std::size_t classCount = 0;
    for (std::size_t scale = 0; scale < m_scaleNames.size(); ++scale) {
      const auto& boxes = tensors.at(m_scaleNames[scale].first);
      const auto& scores = tensors.at(m_scaleNames[scale].second);
      if (boxes.elementType != TensorElementType::Float32 ||
          scores.elementType != TensorElementType::Float32 ||
          boxes.shape.size() != 4 || scores.shape.size() != 4 ||
          boxes.shape[0] != 1 || boxes.shape[1] != 4 ||
          scores.shape[0] != 1 || scores.shape[1] <= 0 ||
          boxes.shape[2] <= 0 || boxes.shape[3] <= 0 ||
          scores.shape[2] != boxes.shape[2] || scores.shape[3] != boxes.shape[3] ||
          boxes.shape[2] > std::numeric_limits<std::int64_t>::max() / strides[scale] ||
          boxes.shape[3] > std::numeric_limits<std::int64_t>::max() / strides[scale]) {
        throw std::invalid_argument("YOLO Merge dependency shape/dtype contract mismatch");
      }
      const auto scaleClassCount = static_cast<std::size_t>(scores.shape[1]);
      const auto extentHeight = boxes.shape[2] * strides[scale];
      const auto extentWidth = boxes.shape[3] * strides[scale];
      if (scale != 0 && scaleClassCount != classCount) {
        throw std::invalid_argument("YOLO Merge scales do not agree on class count");
      }
      if (scale != 0 && (extentHeight != inputHeight || extentWidth != inputWidth)) {
        throw std::invalid_argument("YOLO Merge scales do not match one input resolution");
      }
      classCount = scaleClassCount;
      inputHeight = extentHeight;
      inputWidth = extentWidth;
      scales[scale] = {
        &boxes, &scores, static_cast<std::size_t>(boxes.shape[2]),
        static_cast<std::size_t>(boxes.shape[3]),
        static_cast<float>(strides[scale])};
    }
    std::vector<Detection> detections;
    std::vector<float> confidences(classCount);
    std::size_t ordinal = 0;
    for (const auto& [boxes, scores, height, width, stride] : scales) {
      const auto plane = height * width;
      for (std::size_t y = 0; y < height; ++y) {
        for (std::size_t x = 0; x < width; ++x) {
          const auto cell = y * width + x;
          float maxConfidence = 0.0f;
          for (std::size_t classId = 0; classId < classCount; ++classId) {
            const auto value = sigmoid(readFloat(*scores, classId * plane + cell));
            confidences[classId] = value;
            maxConfidence = std::max(maxConfidence, value);
          }
          if (maxConfidence < m_confidenceThreshold) {
            continue;
          }
          const auto left = readFloat(*boxes, cell);
          const auto top = readFloat(*boxes, plane + cell);
          const auto right = readFloat(*boxes, 2 * plane + cell);
          const auto bottom = readFloat(*boxes, 3 * plane + cell);
          const auto centerX = (static_cast<float>(x) + 0.5f) * stride;
          const auto centerY = (static_cast<float>(y) + 0.5f) * stride;
          const auto x1 = centerX - left * stride;
          const auto y1 = centerY - top * stride;
          const auto x2 = centerX + right * stride;
          const auto y2 = centerY + bottom * stride;
          if (!std::isfinite(x1) || !std::isfinite(y1) ||
              !std::isfinite(x2) || !std::isfinite(y2)) {
            throw std::invalid_argument("YOLO Merge decoded box is non-finite");
          }
          for (std::size_t classId = 0; classId < confidences.size(); ++classId) {
            if (confidences[classId] >= m_confidenceThreshold) {
              detections.push_back({x1, y1, x2, y2, confidences[classId],
                                    classId, ordinal++});
            }
          }
        }
      }
    }
    std::sort(detections.begin(), detections.end(), canonicalOrder);
    // The graph interface declares the maximum detection budget (K=300 for
    // YOLO26n), while the numerical contract publishes the confidence-filtered
    // rows.  The fixed fixture therefore legitimately produces [1,50,6], not
    // a padded [1,300,6].  Keep at most the declared budget but never invent
    // detections merely to satisfy the graph's maximum shape.
    const auto maxCount = static_cast<std::size_t>(m_outputShape[1]);
    if (detections.size() > maxCount) {
      detections.resize(maxCount);
    }
    const auto count = detections.size();
    std::vector<float> output;
    output.reserve(count * 6);
    for (const auto& detection : detections) {
      output.insert(output.end(), {detection.x1, detection.y1, detection.x2,
                                   detection.y2, detection.confidence,
                                   static_cast<float>(detection.classId)});
    }
    std::vector<std::uint8_t> outputPayload(output.size() * sizeof(float));
    if (!outputPayload.empty()) {
      std::memcpy(outputPayload.data(), output.data(), outputPayload.size());
    }
    auto tensor = makeFloat32Tensor(
      m_outputName, {1, static_cast<std::int64_t>(count), 6},
      outputPayload);
    const auto outputScope = metadataValue(m_spec, "outputScope").empty()
      ? std::string("final-response") : metadataValue(m_spec, "outputScope");
    return {{outputScope, makeEncodedTensorBundle(outputScope, {tensor})}};
  }

  const std::optional<ExecutionEvidence>&
  executionEvidence() const final
  {
    return m_evidence;
  }

private:
  NativeModelRunnerSpec m_spec;
  std::string m_outputName;
  std::vector<std::int64_t> m_outputShape;
  // Exactly six admitted dependency names. Legacy keeps the canonical set;
  // one2one uses the order declared by splitter.postprocessing.inputNames.
  std::vector<std::string> m_inputNames;
  std::vector<std::pair<std::string, std::string>> m_scaleNames;
  double m_confidenceThreshold = 0.0;
  std::optional<ExecutionEvidence> m_evidence;
};

} // namespace

std::vector<NativeAssemblyTensorContractV3>
nativeYoloOrderedPostprocessInputs(
  const std::string& identity, const NativeJson& postprocessing,
  const std::vector<NativeAssemblyTensorContractV3>& boundary)
{
  if (identity != NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY) {
    return boundary;
  }
  const auto names = one2oneInputNames(postprocessing);
  if (boundary.size() != names.size()) {
    throw std::invalid_argument(
      "YOLO one2one input names do not exactly cover the signed boundary");
  }
  std::map<std::string, NativeAssemblyTensorContractV3> byName;
  for (const auto& contract : boundary) {
    if (contract.name.empty() ||
        !byName.emplace(contract.name, contract).second) {
      throw std::invalid_argument(
        "YOLO one2one signed boundary names must be six unique tensors");
    }
  }
  std::vector<NativeAssemblyTensorContractV3> ordered;
  ordered.reserve(names.size());
  for (const auto& name : names) {
    const auto found = byName.find(name);
    if (found == byName.end()) {
      throw std::invalid_argument(
        "YOLO one2one input name is not a signed boundary tensor: " + name);
    }
    ordered.push_back(found->second);
  }
  return ordered;
}

std::vector<std::string>
nativeYoloPostprocessInputNames(
  const std::string& identity,
  const std::vector<NativeAssemblyTensorContractV3>& expectedInputs)
{
  if (identity == NATIVE_YOLO_POSTPROCESS_LEGACY_IDENTITY) {
    return canonicalInputNames();
  }
  if (identity != NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY) {
    throw std::invalid_argument("unknown YOLO postprocess identity");
  }
  if (expectedInputs.size() != 6) {
    throw std::invalid_argument(
      "YOLO one2one postprocessing requires exactly six signed inputs");
  }
  std::vector<std::string> names;
  names.reserve(expectedInputs.size());
  std::set<std::string> unique;
  for (const auto& contract : expectedInputs) {
    if (contract.name.empty() || !unique.insert(contract.name).second) {
      throw std::invalid_argument(
        "YOLO one2one postprocessing requires six unique signed input names");
    }
    names.push_back(contract.name);
  }
  return names;
}

NativeModelRunnerSpec
nativeYoloMergeRunnerSpecFromProjection(
  const NativeSelectionProjectionV3& projection)
{
  const auto& assembly = projection.assemblyContract();
  if (assembly.mergeKind != "NATIVE_POSTPROCESS" ||
      assembly.selectedRole.empty() || assembly.expectedOutputs.size() != 1) {
    throw std::invalid_argument("projection does not declare a native YOLO Merge");
  }
  if (assembly.postprocessIdentity != NATIVE_YOLO_POSTPROCESS_LEGACY_IDENTITY &&
      assembly.postprocessIdentity != NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY) {
    throw std::invalid_argument(
      "projection does not declare a supported YOLO Merge postprocess identity");
  }
  const auto output = std::find_if(
    assembly.expectedOutputs.begin(), assembly.expectedOutputs.end(),
    [&assembly] (const auto& item) {
      return item.name == assembly.postprocessOutputName;
    });
  if (output == assembly.expectedOutputs.end() || output->dtype != "float32") {
    throw std::invalid_argument("YOLO Merge contract requires one float32 detection output");
  }
  NativeModelRunnerSpec spec;
  spec.role = assembly.selectedRole;
  spec.kind = "native-yolo-postprocess";
  spec.backend = "native-yolo-postprocess";
  spec.metadata = {
    {"fragmentDigest", assembly.artifactDigest},
    {"recipeDigest", assembly.recipeDigest},
    {"mergeKind", assembly.mergeKind},
    {"postprocessIdentity", assembly.postprocessIdentity},
    {"postprocessOutputName", assembly.postprocessOutputName},
    {"postprocessConfidenceThreshold",
     std::to_string(assembly.postprocessConfidenceThreshold)},
    {"postprocessSort", assembly.postprocessSort},
    {"expectedOutputShape", [&output] {
      std::string value;
      for (std::size_t i = 0; i < output->shape.size(); ++i) {
        if (i != 0) value += ',';
        const auto& dimension = output->shape[i];
        value += std::holds_alternative<std::int64_t>(dimension)
          ? std::to_string(std::get<std::int64_t>(dimension)) : std::get<std::string>(dimension);
      }
      return value;
    }()},
    {"outputScope", "final-response"},
    {"evidence.artifactDigest", assembly.artifactDigest},
  };
  if (assembly.postprocessIdentity == NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY) {
    spec.metadata["postprocessInputNames"] = nativeCanonicalJson(NativeJson(
      nativeYoloPostprocessInputNames(
        assembly.postprocessIdentity, assembly.expectedInputs)));
  }
  return spec;
}

std::shared_ptr<NativeModelRunner>
makeNativeYoloMergeRunner(const NativeModelRunnerSpec& spec)
{
  return std::make_shared<NativeYoloMergeRunner>(spec);
}

} // namespace ndnsf::di
