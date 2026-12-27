#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModel.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/wan/wan-generation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGenerationLimits.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModelPackage.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program-material.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Runtime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/api.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "ndn-service-framework/OperationState.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <ndn-cxx/name.hpp>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>

namespace ndnsf::di {
namespace {

bool
matchesFloat32Payload(const std::vector<std::uint8_t>& payload, const std::string& tensorName,
                      const std::vector<float>& expected,
                      const std::vector<std::int64_t>* expectedShape,
                      double absoluteTolerance, double relativeTolerance)
{
  if (tensorName.empty() || expected.empty() ||
      !std::isfinite(absoluteTolerance) || absoluteTolerance < 0.0 ||
      !std::isfinite(relativeTolerance) || relativeTolerance < 0.0)
    return false;
  try {
    const auto tensors = decodeTensorBundleViews(payload);
    const auto match = std::find_if(tensors.begin(), tensors.end(), [&] (const auto& tensor) {
      return tensor.name == tensorName;
    });
    if (match == tensors.end()) return false;
    const auto& tensor = *match;
    if (tensor.elementType != TensorElementType::Float32 ||
        tensor.payload.size() / sizeof(float) != expected.size() ||
        (expectedShape != nullptr && tensor.shape != *expectedShape))
      return false;
    for (std::size_t i = 0; i < expected.size(); ++i) {
      const double reference = expected[i];
      if (!std::isfinite(reference)) return false;
      float actual = 0.0F;
      std::memcpy(&actual, tensor.payload.data() + i * sizeof(float), sizeof(float));
      const double limit = absoluteTolerance + relativeTolerance * std::fabs(reference);
      if (!std::isfinite(actual) || !std::isfinite(limit) ||
          std::fabs(static_cast<double>(actual) - reference) > limit)
        return false;
    }
    return true;
  }
  catch (const std::exception&) {
    return false;
  }
}

} // namespace

bool
Result::matchesFloat32Tensor(const std::string& tensorName, const std::vector<float>& expected,
                             double tolerance) const
{
  return matchesFloat32Payload(payload, tensorName, expected, nullptr, tolerance, 0.0);
}

bool
Result::matchesFloat32Tensor(const std::string& tensorName, const std::vector<float>& expected,
                             const std::vector<std::int64_t>& expectedShape,
                             double absoluteTolerance, double relativeTolerance) const
{
  return matchesFloat32Payload(payload, tensorName, expected, &expectedShape,
                               absoluteTolerance, relativeTolerance);
}

bool Result::matchesFloat32Detections(const std::string& tensorName,
                                            const std::vector<float>& expected,
                                            std::size_t rowWidth,
                                            double coordinateTolerance,
                                            double scoreTolerance,
                                            double iouFloor) const
{
  if (tensorName.empty() || rowWidth != 6 || expected.empty() ||
      expected.size() % rowWidth != 0 || !std::isfinite(coordinateTolerance) ||
      coordinateTolerance < 0.0 || !std::isfinite(scoreTolerance) ||
      scoreTolerance < 0.0 || !std::isfinite(iouFloor) || iouFloor < 0.0 ||
      iouFloor > 1.0)
    return false;
  try {
    const auto tensors = decodeTensorBundle(payload);
    const auto& tensor = findTensor(tensors, tensorName);
    const auto rows = expected.size() / rowWidth;
    if (tensor.elementType != TensorElementType::Float32 ||
        tensor.payload.size() != expected.size() * sizeof(float))
      return false;
    const auto& shape = tensor.shape;
    if (shape.size() != 3 || shape[0] != 1 ||
        shape[1] != static_cast<std::int64_t>(rows) ||
        shape[2] != static_cast<std::int64_t>(rowWidth))
      return false;
    std::vector<float> actual(expected.size());
    std::memcpy(actual.data(), tensor.payload.data(), tensor.payload.size());
    // A zero-score row is not a detection. NMS fills the tail with zeros, but
    // it may also leave arbitrary coordinates beside a zero score; those rows
    // are padding for comparison purposes and must not be matched elementwise.
    const auto isPadding = [] (const float* row, std::size_t width) {
      for (std::size_t i = 0; i < width; ++i)
        if (row[i] != 0.0F) return false;
      return true;
    };
    const auto isEffective = [&isPadding] (const float* row, std::size_t width) {
      if (isPadding(row, width)) return false;
      return row[4] > 0.0F;
    };
    const auto boxIou = [] (const float* a, const float* b) {
      const double ax1 = a[0], ay1 = a[1], ax2 = a[2], ay2 = a[3];
      const double bx1 = b[0], by1 = b[1], bx2 = b[2], by2 = b[3];
      const double ix = std::max(0.0, std::min(ax2, bx2) - std::max(ax1, bx1));
      const double iy = std::max(0.0, std::min(ay2, by2) - std::max(ay1, by1));
      const double intersection = ix * iy;
      const double areaA = std::max(0.0, ax2 - ax1) * std::max(0.0, ay2 - ay1);
      const double areaB = std::max(0.0, bx2 - bx1) * std::max(0.0, by2 - by1);
      const double uni = areaA + areaB - intersection;
      return uni <= 0.0 ? (intersection <= 0.0 ? 1.0 : 0.0) : intersection / uni;
    };
    std::vector<bool> used(rows, false);
    std::size_t expectedPadding = 0;
    std::size_t actualPadding = 0;
    std::vector<std::size_t> effective;
    float expectedMin = 0.0F;
    float actualMin = 0.0F;
    bool haveExpectedMin = false;
    bool haveActualMin = false;
    for (std::size_t row = 0; row < rows; ++row) {
      const auto* want = expected.data() + row * rowWidth;
      const auto* got = actual.data() + row * rowWidth;
      if (isEffective(want, rowWidth)) {
        effective.push_back(row);
        if (!haveExpectedMin || want[4] < expectedMin) { expectedMin = want[4]; haveExpectedMin = true; }
      }
      else ++expectedPadding;
      if (isEffective(got, rowWidth)) {
        if (!haveActualMin || got[4] < actualMin) { actualMin = got[4]; haveActualMin = true; }
      }
      else ++actualPadding;
    }
    if (expectedPadding != actualPadding) return false;
    // NMS truncates at `max_det`. When several candidates share the lowest
    // surviving score, only the slot count is interchangeable: which equal-score
    // candidate occupies it depends on the operator's internal ordering. Require
    // the boundary score itself to agree, then compare those rows by their score
    // multiset; every row above the boundary keeps the full comparison.
    if (haveExpectedMin != haveActualMin) return false;
    if (haveExpectedMin && std::fabs(static_cast<double>(expectedMin) -
                                     static_cast<double>(actualMin)) > scoreTolerance)
      return false;
    std::size_t expectedBoundary = 0;
    std::size_t actualBoundary = 0;
    for (std::size_t row = 0; row < rows; ++row) {
      const auto* want = expected.data() + row * rowWidth;
      const auto* got = actual.data() + row * rowWidth;
      const auto atBoundary = [&] (const float* row, float boundary) {
        return isEffective(row, rowWidth) &&
          std::fabs(static_cast<double>(row[4]) -
                    static_cast<double>(boundary)) <= scoreTolerance;
      };
      if (atBoundary(want, expectedMin)) ++expectedBoundary;
      if (atBoundary(got, actualMin)) {
        ++actualBoundary;
        used[row] = true;
      }
    }
    if (expectedBoundary != actualBoundary) return false;
    for (const auto row : effective) {
      const auto* want = expected.data() + row * rowWidth;
      if (std::fabs(static_cast<double>(want[4]) -
                    static_cast<double>(expectedMin)) <= scoreTolerance)
        continue;
      bool matched = false;
      for (std::size_t candidate = 0; candidate < rows && !matched; ++candidate) {
        if (used[candidate]) continue;
        const auto* got = actual.data() + candidate * rowWidth;
        if (!isEffective(got, rowWidth)) continue;
        if (want[5] != got[5]) continue;
        if (std::fabs(static_cast<double>(want[4]) -
                      static_cast<double>(got[4])) > scoreTolerance) continue;
        bool coordsMatch = true;
        for (std::size_t column = 0; column < 4; ++column)
          if (std::fabs(static_cast<double>(want[column]) -
                        static_cast<double>(got[column])) > coordinateTolerance)
            coordsMatch = false;
        if (!coordsMatch) continue;
        if (boxIou(want, got) + 1e-12 < iouFloor) continue;
        used[candidate] = true;
        matched = true;
      }
      if (!matched) return false;
    }
    return true;
  }
  catch (const std::exception&) {
    return false;
  }
}

bool Result::matchesFloat32TensorRows(const std::string& tensorName,
                                      const std::vector<float>& expected,
                                      double tolerance, std::size_t rowWidth) const
{
  if (tensorName.empty() || expected.empty() || !std::isfinite(tolerance) ||
      tolerance < 0.0 || rowWidth == 0 || expected.size() % rowWidth != 0)
    return false;
  try {
    const auto tensors = decodeTensorBundle(payload);
    const auto& tensor = findTensor(tensors, tensorName);
    if (tensor.elementType != TensorElementType::Float32 ||
        tensor.payload.size() != expected.size() * sizeof(float))
      return false;
    std::vector<float> actual(expected.size());
    std::memcpy(actual.data(), tensor.payload.data(), tensor.payload.size());
    for (const auto value : actual)
      if (!std::isfinite(value)) return false;
    for (const auto value : expected)
      if (!std::isfinite(value)) return false;
    const auto rows = expected.size() / rowWidth;
    std::vector<bool> used(rows, false);
    for (std::size_t row = 0; row < rows; ++row) {
      bool matched = false;
      for (std::size_t candidate = 0; candidate < rows && !matched; ++candidate) {
        if (used[candidate]) continue;
        bool equal = true;
        for (std::size_t column = 0; column < rowWidth; ++column) {
          const auto index = row * rowWidth + column;
          const auto other = candidate * rowWidth + column;
          const double reference = static_cast<double>(expected[index]);
          if (std::fabs(static_cast<double>(actual[other]) - reference) >
              tolerance + tolerance * std::fabs(reference)) {
            equal = false;
            break;
          }
        }
        if (equal) { used[candidate] = true; matched = true; }
      }
      if (!matched) return false;
    }
    return true;
  }
  catch (const std::exception&) {
    return false;
  }
}


namespace {

bool isDigest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [] (unsigned char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool isNdnName(const std::string& value)
{
  if (value.size() < 2 || value.front() != '/') return false;
  for (std::size_t i = 0; i < value.size(); ++i) {
    const auto c = static_cast<unsigned char>(value[i]);
    if (c < 0x21 || c == 0x7f || (c == '/' && (i + 1 == value.size() || value[i + 1] == '/')))
      return false;
  }
  return true;
}

bool validUtf8(const std::string& text)
{
  std::size_t i = 0;
  while (i < text.size()) {
    const auto c = static_cast<unsigned char>(text[i]);
    std::size_t width = 0;
    std::uint32_t code = 0;
    if (c <= 0x7f) { width = 1; code = c; }
    else if (c >= 0xc2 && c <= 0xdf) { width = 2; code = c & 0x1f; }
    else if (c >= 0xe0 && c <= 0xef) { width = 3; code = c & 0x0f; }
    else if (c >= 0xf0 && c <= 0xf4) { width = 4; code = c & 0x07; }
    else return false;
    if (i + width > text.size()) return false;
    for (std::size_t j = 1; j < width; ++j) {
      const auto continuation = static_cast<unsigned char>(text[i + j]);
      if ((continuation & 0xc0) != 0x80) return false;
      code = (code << 6) | (continuation & 0x3f);
    }
    if ((width == 2 && code < 0x80) || (width == 3 && code < 0x800) ||
        (width == 4 && code < 0x10000) || code > 0x10ffff ||
        (code >= 0xd800 && code <= 0xdfff)) return false;
    i += width;
  }
  return true;
}

DiError mapPublicRequestError(const std::exception& error)
{
  if (const auto* native = dynamic_cast<const NativeDiError*>(&error))
    return DiError(native->code(), native->domain(), native->boundary(), native->what(),
                   native->requestId(), native->attempt());
  return DiError("REQUEST_FAILED", "runtime", "request", error.what());
}

DiError mapEventError(const ndn_service_framework::OperationError& error)
{
  switch (error.code()) {
  case ndn_service_framework::OperationErrorCode::Timeout:
    return DiError("WAIT_TIMEOUT", "local", "wait", error.what());
  case ndn_service_framework::OperationErrorCode::EventGap:
    return DiError("STREAM_GAP", "local", "events", error.what());
  case ndn_service_framework::OperationErrorCode::Capacity:
    return DiError("READ_IN_PROGRESS", "local", "events", error.what());
  case ndn_service_framework::OperationErrorCode::Closed:
    return DiError("READER_CLOSED", "local", "events", error.what());
  case ndn_service_framework::OperationErrorCode::WouldDeadlock:
    return DiError("CORE_WORKER_WAIT_FORBIDDEN", "local", "events", error.what());
  case ndn_service_framework::OperationErrorCode::Cancelled:
    return DiError("CANCELLED", "local", "events", error.what());
  }
  return DiError("REQUEST_FAILED", "runtime", "events", error.what());
}

DiError mapWaitError(const ndn_service_framework::OperationError& error)
{
  switch (error.code()) {
  case ndn_service_framework::OperationErrorCode::Timeout:
    return DiError("WAIT_TIMEOUT", "local", "wait", error.what());
  case ndn_service_framework::OperationErrorCode::WouldDeadlock:
    return DiError("WOULD_DEADLOCK", "local", "wait", error.what());
  case ndn_service_framework::OperationErrorCode::Cancelled:
    return DiError("CANCELLED", "local", "wait", error.what());
  case ndn_service_framework::OperationErrorCode::Closed:
    return DiError("RUNTIME_CLOSED", "local", "wait", error.what());
  case ndn_service_framework::OperationErrorCode::Capacity:
    return DiError("SUBSCRIPTION_LIMIT", "local", "wait", error.what());
  case ndn_service_framework::OperationErrorCode::EventGap:
    return DiError("STREAM_GAP", "local", "wait", error.what());
  }
  return DiError("REQUEST_FAILED", "runtime", "wait", error.what());
}

std::exception_ptr mapPublicCallbackError(std::exception_ptr source)
{
  if (!source)
    return {};
  try {
    std::rethrow_exception(source);
  }
  catch (const DiError&) {
    return source;
  }
  catch (const ndn_service_framework::OperationError& error) {
    return std::make_exception_ptr(mapEventError(error));
  }
  catch (const std::exception& error) {
    return std::make_exception_ptr(mapPublicRequestError(error));
  }
  catch (...) {
    return std::make_exception_ptr(
      DiError("REQUEST_FAILED", "runtime", "request", "unknown native request failure"));
  }
}

std::exception_ptr mapPublicWaitCallbackError(std::exception_ptr source)
{
  if (!source)
    return {};
  try {
    std::rethrow_exception(source);
  }
  catch (const DiError&) {
    return source;
  }
  catch (const ndn_service_framework::OperationError& error) {
    return std::make_exception_ptr(mapWaitError(error));
  }
  catch (const std::exception& error) {
    return std::make_exception_ptr(mapPublicRequestError(error));
  }
  catch (...) {
    return std::make_exception_ptr(
      DiError("REQUEST_FAILED", "runtime", "wait", "unknown native wait failure"));
  }
}

Result publicResult(const NativeInferenceResult& value, const std::string& requestId,
                    std::shared_ptr<const TrainingResultExpectation> expectation = {})
{
  return Result{value.payload, requestId, value.modelDigest, value.planDigest,
                std::move(expectation)};
}

Event publicEvent(const NativeInferenceEvent& value)
{
  return Event{value.requestId, value.payload, value.terminal, value.sequence};
}

std::string verifiedGenerationDefaults(const PreparedModelPackage& package)
{
  try {
    const auto registration = nativeParseJson(package.registration->configurationJson);
    const auto& request = registration.at("request");
    const auto mode = request.value("generation_mode", std::string("TOKEN_DIAGNOSTIC"));
    if (mode != "TOKEN_STREAMING" && mode != "TOKEN_FINAL")
      return {};
    if (!request.contains("generation_defaults") ||
        !request.at("generation_defaults").is_object())
      throw std::invalid_argument("verified task has no generation defaults");
    auto defaults = request.at("generation_defaults");
    defaults["useCache"] = true;
    defaults["outputMode"] = mode == "TOKEN_FINAL" ? "FULL" : "TOKEN_STREAMING";
    if (mode == "TOKEN_FINAL") {
      defaults.erase("generationId");
      defaults.erase("generation_id");
    }
    if (!defaults.contains("tokenizerDigest"))
      defaults["tokenizerDigest"] = request.value("tokenizer_digest", std::string{});
    if (!defaults.contains("maxNewTokens"))
      defaults["maxNewTokens"] = 32;
    return nativeCanonicalJson(defaults);
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_GENERATION_OPTIONS", "local", "request",
                  std::string("verified generation defaults are unavailable: ") + error.what());
  }
}

// ---------------------------------------------------------------------------
// Training request and result boundaries.
// ---------------------------------------------------------------------------

/** Encoded result bound of a request description; also bounds TrainingResult::load. */
constexpr std::uint64_t MAX_TRAINING_RESULT_BYTES = 64ULL << 20;

std::uint64_t
checkedShapeElements(const std::vector<std::int64_t>& shape, const std::string& label)
{
  if (shape.empty())
    throw DiError("INVALID_TRAINING_GEOMETRY", "local", "training-request",
                  label + " has an empty shape");
  std::uint64_t elements = 1;
  for (const auto dimension : shape) {
    if (dimension <= 0)
      throw DiError("INVALID_TRAINING_GEOMETRY", "local", "training-request",
                    label + " has a non-positive fixed dimension");
    const auto value = static_cast<std::uint64_t>(dimension);
    if (elements > std::numeric_limits<std::uint64_t>::max() / value)
      throw DiError("INVALID_TRAINING_GEOMETRY", "local", "training-request",
                    label + " element count overflows");
    elements *= value;
  }
  return elements;
}

/** Read one prepared FULL-role port contract. Every dimension must be a fixed
 * numeric dimension; a symbolic dimension cannot describe training geometry. */
std::vector<std::int64_t>
trainingPortShape(const std::vector<NativeAssemblyTensorContractV3>& ports,
                  const std::string& name)
{
  const auto found = std::find_if(ports.begin(), ports.end(),
                                  [&name] (const auto& port) { return port.name == name; });
  if (found == ports.end())
    throw DiError("INVALID_TRAINING_MODEL", "local", "training-request",
                  "prepared training package has no source port " + name);
  std::vector<std::int64_t> shape;
  shape.reserve(found->shape.size());
  for (const auto& dimension : found->shape) {
    const auto* numeric = std::get_if<std::int64_t>(&dimension);
    if (numeric == nullptr)
      throw DiError("INVALID_TRAINING_GEOMETRY", "local", "training-request",
                    "training port " + name + " has a symbolic dimension");
    shape.push_back(*numeric);
  }
  return shape;
}

/** Trailing sample width of one fixed-shape training graph input. A rank-one
 * input is a single scalar per row. */
std::uint64_t
trainingPortWidth(const std::vector<std::int64_t>& shape, const std::string& label)
{
  if (shape.empty())
    throw DiError("INVALID_TRAINING_GEOMETRY", "local", "training-request",
                  label + " shape is empty");
  if (shape.size() == 1)
    return 1;
  std::vector<std::int64_t> trailing(shape.begin() + 1, shape.end());
  return checkedShapeElements(trailing, label + " width");
}

/** Parse and structurally validate one encoded training result. This checks
 * only what the wire itself can state; every identity and geometry comparison
 * against the sealed plan happens in validateTrainingResult. */
TrainingResult
parseTrainingResultWire(const std::vector<std::uint8_t>& payload)
{
  if (payload.empty())
    throw DiError("INVALID_TRAINING_RESULT", "local", "result", "training result payload is empty");
  NativeJson root;
  try {
    root = nativeParseJson(std::string(payload.begin(), payload.end()));
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                  std::string("training result is not canonical JSON: ") + error.what());
  }
  if (!root.is_object() || root.value("schema", std::string{}) != TrainingResult::SCHEMA)
    throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                  "training result schema is not supported");
  const auto requireString = [&root] (const char* field) {
    if (!root.contains(field) || !root.at(field).is_string())
      throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                    std::string("training result field ") + field + " is missing");
    return root.at(field).get<std::string>();
  };
  const auto requireUnsigned = [&root] (const char* field) {
    if (!root.contains(field) || !root.at(field).is_number_unsigned())
      throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                    std::string("training result field ") + field + " is missing");
    return root.at(field).get<std::uint64_t>();
  };
  TrainingResult result;
  result.requestId = requireString("request_id");
  result.planDigest = requireString("plan_digest");
  result.programDigest = requireString("program_digest");
  result.layoutDigest = requireString("layout_digest");
  result.initializerDigest = requireString("initializer_digest");
  result.frozenBaseDigest = requireString("frozen_base_digest");
  result.parameterDigest = requireString("parameter_digest");
  result.finalVersion = requireUnsigned("final_version");
  result.memberCount = requireUnsigned("member_count");
  if (root.contains("optimizer_digest")) {
    result.optimizerDigest = requireString("optimizer_digest");
    if (!isDigest(result.optimizerDigest))
      throw DiError("INVALID_TRAINING_RESULT", "local", "result", "invalid AdamW state digest");
  }
  if (root.contains("restored_version")) {
    result.restoredVersion = requireUnsigned("restored_version");
    if (!result.restoredVersion || result.restoredVersion > result.finalVersion)
      throw DiError("INVALID_TRAINING_RESULT", "local", "result", "invalid restored version");
  }
  if (root.contains("checkpoint")) {
    try {
      result.checkpoint = TrainingRestoreReferenceV1::fromCanonicalJson(
        nativeCanonicalJson(root.at("checkpoint")));
      nativeValidateTrainingRestoreReference(*result.checkpoint);
      if (result.checkpoint->originalRequestId != result.requestId)
        throw std::invalid_argument("checkpoint names another training request");
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_TRAINING_RESULT", "local", "result", error.what());
    }
  }
  if (!isDigest(result.parameterDigest))
    throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                  "training result parameter digest is not canonical");
  if (result.finalVersion == 0 || result.memberCount == 0)
    throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                  "training result reports no committed version or member");
  if (!root.contains("parameters") || !root.at("parameters").is_array())
    throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                  "training result parameter table is missing");
  std::set<std::string> names;
  for (const auto& entry : root.at("parameters")) {
    if (!entry.is_object() || !entry.contains("name") || !entry.at("name").is_string() ||
        !entry.contains("dtype") || !entry.at("dtype").is_string() ||
        !entry.contains("shape") || !entry.at("shape").is_array() ||
        !entry.contains("values") || !entry.at("values").is_array())
      throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                    "training result parameter entry is incomplete");
    TrainingResultParameter parameter;
    parameter.name = entry.at("name").get<std::string>();
    parameter.dtype = entry.at("dtype").get<std::string>();
    if (parameter.name.empty() || !names.insert(parameter.name).second)
      throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                    "training result repeats or empties a parameter name");
    if (parameter.dtype != "float32")
      throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                    "training result parameter " + parameter.name + " is not float32");
    for (const auto& dimension : entry.at("shape")) {
      if (!dimension.is_number_integer())
        throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                      "training result parameter " + parameter.name +
                      " has a non-numeric dimension");
      parameter.shape.push_back(dimension.get<std::int64_t>());
    }
    const auto elements = checkedShapeElements(parameter.shape,
                                               "training result parameter " + parameter.name);
    if (entry.at("values").size() != elements)
      throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                    "training result parameter " + parameter.name +
                    " value count differs from its shape");
    parameter.values.reserve(elements);
    for (const auto& value : entry.at("values")) {
      if (!value.is_number())
        throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                      "training result parameter " + parameter.name +
                      " carries a non-numeric value");
      const auto element = value.get<double>();
      if (!std::isfinite(element) || std::abs(element) > std::numeric_limits<float>::max())
        throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                      "training result parameter " + parameter.name +
                      " carries a non-finite value");
      parameter.values.push_back(static_cast<float>(element));
    }
    result.parameters.push_back(std::move(parameter));
  }
  if (result.parameters.empty())
    throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                  "training result parameter table is empty");
  if (nativePlanningDigest(nativeCanonicalJson(root.at("parameters"))) != result.parameterDigest)
    throw DiError("TRAINING_RESULT_PARAMETER_MISMATCH", "local", "result",
                  "training parameter table differs from its digest");
  return result;
}

/** Validate one parsed result against the requester's sealed expectation.
 * An empty expected request id or sealed training plan digest is not pinned;
 * every other value must agree exactly. */
void
validateTrainingResult(const TrainingResult& result, const std::string& expectedRequestId,
                       const TrainingResultExpectation& expectation)
{
  const auto mismatch = [] (const char* code, const std::string& message) {
    throw DiError(code, "local", "result", message);
  };
  if (!expectedRequestId.empty() && result.requestId != expectedRequestId)
    mismatch("TRAINING_RESULT_REQUEST_MISMATCH", "training result request id differs");
  // The Provider seals the training template and reports that digest. The DI
  // execution-plan digest is a different identity and must not be compared here.
  if (!expectation.trainingPlanDigest.empty() &&
      result.planDigest != expectation.trainingPlanDigest)
    mismatch("TRAINING_RESULT_PLAN_MISMATCH", "training result plan digest differs");
  if (result.programDigest != expectation.programDigest)
    mismatch("TRAINING_RESULT_PROGRAM_MISMATCH", "training result program digest differs");
  if (result.layoutDigest != expectation.layoutDigest)
    mismatch("TRAINING_RESULT_LAYOUT_MISMATCH", "training result layout digest differs");
  if (result.initializerDigest != expectation.initializerDigest)
    mismatch("TRAINING_RESULT_INITIALIZER_MISMATCH",
             "training result initializer digest differs");
  if (!expectation.frozenBaseFromProgram &&
      result.frozenBaseDigest != expectation.frozenBaseDigest)
    mismatch("TRAINING_RESULT_FROZEN_BASE_MISMATCH",
             "training result frozen-base digest differs");
  if (expectation.totalSteps != 0 && result.finalVersion != expectation.totalSteps)
    mismatch("TRAINING_RESULT_VERSION_MISMATCH",
             "training result final version differs from the plan's total steps");
  if (expectation.memberCount != 0 && result.memberCount != expectation.memberCount)
    mismatch("TRAINING_RESULT_MEMBER_MISMATCH",
             "training result member count differs from the plan's replicas");
  // Only commits after restore can publish a checkpoint for this request.
  // checkpointOnce keeps the first such reference instead of the last.
  const auto interval = expectation.checkpointEvery;
  const bool checkpointDue = interval != 0 &&
                             result.finalVersion / interval > result.restoredVersion / interval;
  if (expectation.totalSteps != 0 &&
      (expectation.expectsRestore != (result.restoredVersion != 0) ||
       expectation.expectsAdamW != !result.optimizerDigest.empty() ||
       checkpointDue != result.checkpoint.has_value()))
    mismatch("TRAINING_RESULT_STATE_MISMATCH",
             "training result state differs from the requested optimizer or checkpoint policy");
  if (result.parameters.size() != expectation.parameters.size())
    mismatch("TRAINING_RESULT_PARAMETER_MISMATCH",
             "training result parameter table differs from the layout");
  std::uint64_t expectedBytes = 0;
  std::uint64_t actualBytes = 0;
  for (std::size_t index = 0; index < expectation.parameters.size(); ++index) {
    const auto& expected = expectation.parameters[index];
    const auto& actual = result.parameters[index];
    if (actual.name != expected.name)
      mismatch("TRAINING_RESULT_PARAMETER_MISMATCH",
               "training result parameter order or name differs from the layout");
    if (actual.shape != expected.shape)
      mismatch("TRAINING_RESULT_PARAMETER_MISMATCH",
               "training result parameter " + expected.name + " shape differs from the layout");
    expectedBytes += checkedShapeElements(expected.shape, expected.name) * sizeof(float);
    actualBytes += checkedShapeElements(actual.shape, actual.name) * sizeof(float);
  }
  if (actualBytes != expectedBytes)
    mismatch("TRAINING_RESULT_PARAMETER_MISMATCH",
             "training result parameter bytes differ from the layout");
}

/** Build the expectation a loaded result can be validated against. The program
 * pins every identity and the parameter table; the sealed plan's step and
 * replica counts are not part of a program and stay unpinned here. */
TrainingResultExpectation
trainingExpectationForProgram(const TrainingProgram& program)
{
  TrainingResultExpectation expectation;
  expectation.programDigest = program.digest();
  expectation.layoutDigest = program.layoutDigest();
  expectation.initializerDigest = program.initializerDigest();
  // A program may pin its own frozen-base digest, while a result carries the
  // value sealed from the actual source. The sealed binding is the authority,
  // so a loaded result cannot be checked against the program's own pin.
  expectation.frozenBaseDigest = program.frozenBaseDigest();
  expectation.frozenBaseFromProgram = true;
  expectation.maxResultBytes = MAX_TRAINING_RESULT_BYTES;
  for (const auto& parameter : program.layout().parameters) {
    expectation.parameters.push_back({parameter.name, parameter.shape});
  }
  return expectation;
}

} // namespace

TrainingResult
Result::training() const
{
  if (!trainingExpectation)
    throw DiError("INVALID_TRAINING_RESULT", "local", "result",
                  "result does not belong to a training request");
  if (payload.size() > trainingExpectation->maxResultBytes)
    throw DiError("TRAINING_RESULT_TOO_LARGE", "local", "result",
                  "encoded training result exceeds the request's result bound");
  auto result = parseTrainingResultWire(payload);
  validateTrainingResult(result, requestId, *trainingExpectation);
  return result;
}

Input
TrainingResult::predictionInput(const PreparedModel& predictionModel, const Input& features) const
{
  if (features.m_kind != Input::Kind::InlineBytes || features.m_payload.empty())
    throw DiError("INVALID_TRAINING_PREDICTION_INPUT", "local", "prediction",
                  "feature samples must be inline named tensors");
  std::vector<NamedTensor> merged;
  try {
    merged = decodeTensorBundle(features.m_payload);
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_PREDICTION_INPUT", "local", "prediction",
                  std::string("feature samples are not a tensor bundle: ") + error.what());
  }
  if (merged.empty())
    throw DiError("INVALID_TRAINING_PREDICTION_INPUT", "local", "prediction",
                  "feature samples carry no named tensor");
  std::set<std::string> names;
  for (const auto& parameter : parameters) {
    if (parameter.name.empty() || !names.insert(parameter.name).second)
      throw DiError("INVALID_TRAINING_RESULT", "local", "prediction",
                    "training result repeats or empties a parameter name");
  }
  // Name collisions are rejected before anything is merged, so a feature
  // tensor can never silently replace a trained parameter.
  for (const auto& tensor : merged) {
    if (names.count(tensor.name) != 0)
      throw DiError("TRAINING_PREDICTION_NAME_COLLISION", "local", "prediction",
                    "feature tensor " + tensor.name + " collides with a trained parameter");
  }
  for (const auto& parameter : parameters) {
    if (parameter.values.size() != checkedShapeElements(parameter.shape, parameter.name))
      throw DiError("INVALID_TRAINING_RESULT", "local", "prediction",
                    "training result parameter " + parameter.name +
                    " value count differs from its shape");
    NamedTensor tensor;
    tensor.name = parameter.name;
    tensor.elementType = TensorElementType::Float32;
    tensor.shape = parameter.shape;
    tensor.payload.resize(parameter.values.size() * sizeof(float));
    if (!tensor.payload.empty())
      std::memcpy(tensor.payload.data(), parameter.values.data(), tensor.payload.size());
    merged.push_back(std::move(tensor));
  }
  std::vector<std::uint8_t> encoded;
  try {
    encoded = encodeTensorBundle(merged);
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_PREDICTION_INPUT", "local", "prediction",
                  std::string("merged prediction input cannot be encoded: ") + error.what());
  }
  if (encoded.size() > predictionModel.maxPayloadBytes())
    throw DiError("INVALID_TRAINING_PREDICTION_INPUT", "local", "prediction",
                  "merged prediction input exceeds the verified adapter bound");
  return Input::inlineBytes(std::move(encoded), features.m_applicationOptions);
}

TrainingResult
TrainingResult::load(const std::filesystem::path& path, const TrainingProgram& program,
                     const std::string& expectedDigest)
{
  if (!isDigest(expectedDigest))
    throw DiError("INVALID_TRAINING_RESULT_DIGEST", "local", "load",
                  "expected training result digest is not canonical");
  std::vector<std::uint8_t> bytes;
  try {
    if (!std::filesystem::is_regular_file(path))
      throw DiError("INVALID_TRAINING_RESULT", "local", "load",
                    "training result path is not a regular file");
    const auto size = std::filesystem::file_size(path);
    if (size == 0 || size > MAX_TRAINING_RESULT_BYTES)
      throw DiError("TRAINING_RESULT_TOO_LARGE", "local", "load",
                    "training result file is empty or exceeds its bound");
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
      throw DiError("INVALID_TRAINING_RESULT", "local", "load",
                    "training result file cannot be opened");
    bytes.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_RESULT", "local", "load",
                  std::string("training result file cannot be read: ") + error.what());
  }
  // The caller's independently kept digest decides. A digest reported inside
  // the file is never used as the expectation.
  if (nativePlanningDigest(bytes.data(), bytes.size()) != expectedDigest)
    throw DiError("TRAINING_RESULT_DIGEST_MISMATCH", "local", "load",
                  "training result bytes differ from the expected digest");
  auto result = parseTrainingResultWire(bytes);
  validateTrainingResult(result, {}, trainingExpectationForProgram(program));
  return result;
}


DataRef DataRef::fromPublishedMetadata(const std::string& wire)
{
  if (wire.empty() || wire.size() > 1024 * 1024)
    throw DiError("INVALID_DATA_REFERENCE", "local", "input",
                  "published data reference is empty or exceeds its bound");
  try {
    const auto value = nativeParseJson(wire);
    if (!value.is_object() || !isNdnName(value.value("dataName", std::string{})) ||
        value.value("encrypted", false) != true ||
        !value.contains("plaintextSize") || !value.at("plaintextSize").is_number_unsigned() ||
        value.at("plaintextSize").get<std::uint64_t>() == 0 ||
        value.value("authorizationScope", std::string{}).empty() ||
        value.value("protectionEpoch", std::string{}).empty() ||
        value.value("protectionEpoch", std::string{}) == "plaintext-v1" ||
        !isDigest(value.value("manifestDigest", std::string{})) ||
        !isDigest(value.value("ciphertextDigest", std::string{})) ||
        (value.contains("plaintextDigest") &&
          (!isDigest(value.at("plaintextDigest").get<std::string>()) ||
           value.at("ciphertextDigest") != value.at("manifestDigest"))) ||
        nativeCanonicalJson(value) != wire)
      throw std::invalid_argument("published data reference metadata is incomplete");
    return DataRef(wire);
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_DATA_REFERENCE", "local", "input", error.what());
  }
}

Input Input::inlineBytes(std::vector<std::uint8_t> payload,
                         std::vector<std::uint8_t> applicationOptions)
{
  Input value;
  value.m_kind = Kind::InlineBytes;
  value.m_payload = std::move(payload);
  value.m_applicationOptions = std::move(applicationOptions);
  return value;
}

Input Input::text(std::string utf8)
{
  if (!validUtf8(utf8) || utf8.empty())
    throw DiError("INVALID_INPUT", "local", "input", "Input::text requires nonempty UTF-8");
  Input value;
  value.m_kind = Kind::Text;
  value.m_text = std::move(utf8);
  return value;
}

Input Input::repository(DataRef reference, std::vector<std::uint8_t> applicationOptions)
{
  if (reference.m_canonical.empty())
    throw DiError("INVALID_DATA_REFERENCE", "local", "input", "repository reference is empty");
  Input value;
  value.m_kind = Kind::Repository;
  value.m_reference = std::move(reference);
  value.m_applicationOptions = std::move(applicationOptions);
  return value;
}

struct EventReader::State
{
  std::shared_ptr<NativeEventReader> native;
  std::chrono::steady_clock::time_point deadline{};
};

EventReader::~EventReader() noexcept
{
  close();
}

std::chrono::milliseconds EventReader::remainingTimeout() const
{
  if (!m_state)
    throw DiError("READER_CLOSED", "local", "events", "event reader is closed");
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
    m_state->deadline - std::chrono::steady_clock::now());
  return remaining.count() > 0 ? remaining : std::chrono::milliseconds(0);
}

std::optional<Event> EventReader::next(std::chrono::milliseconds timeout)
{
  if (!m_state || !m_state->native)
    throw DiError("READER_CLOSED", "local", "events", "event reader is closed");
  if (timeout.count() < 0)
    throw DiError("INVALID_ARGUMENT", "local", "events", "event reader timeout is negative");
  try {
    const auto event = m_state->native->next(timeout);
    if (!event)
      return std::nullopt;
    return publicEvent(*event);
  }
  catch (const ndn_service_framework::OperationError& error) {
    throw mapEventError(error);
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPublicRequestError(error);
  }
}

Subscription EventReader::nextAsync(
  std::chrono::milliseconds timeout,
  std::function<void(std::exception_ptr, std::optional<Event>)> callback)
{
  if (!m_state || !m_state->native)
    throw DiError("READER_CLOSED", "local", "events", "event reader is closed");
  if (!callback)
    throw DiError("INVALID_ARGUMENT", "local", "events", "event reader callback is empty");
  if (timeout.count() < 0)
    throw DiError("INVALID_ARGUMENT", "local", "events", "event reader timeout is negative");
  try {
    return m_state->native->nextAsync(timeout,
      [callback = std::move(callback)](std::optional<NativeInferenceEvent> event,
                                        std::exception_ptr error) mutable {
        std::optional<Event> publicValue;
        std::exception_ptr publicError = mapPublicCallbackError(std::move(error));
        try {
          if (event)
            publicValue = publicEvent(*event);
        }
        catch (...) {
          publicValue.reset();
          publicError = mapPublicCallbackError(std::current_exception());
        }
        callback(std::move(publicError), std::move(publicValue));
      });
  }
  catch (const ndn_service_framework::OperationError& error) {
    throw mapEventError(error);
  }
}

void EventReader::close() noexcept
{
  if (m_state && m_state->native)
    m_state->native->close();
}

struct RequestHandle::State
{
  std::function<std::string()> id;
  std::function<RequestStatus()> status;
  std::function<RequestProgress()> progress;
  std::function<Result(std::chrono::milliseconds)> result;
  std::function<void()> cancel;
  std::function<bool(std::chrono::milliseconds)> waitForCleanup;
  std::function<EventReader()> events;
  std::function<RequestDiagnostics()> diagnostics;
  std::function<Subscription(std::function<void(std::exception_ptr,
                                                 std::optional<Result>)>)> onCompletion;
  std::function<Subscription(std::chrono::milliseconds,
                             std::function<void(std::exception_ptr,
                                                std::optional<Result>)>)> resultAsync;
  std::function<Subscription(std::function<void(const Event&)>)> observe;
  std::chrono::milliseconds defaultTimeout{30'000};
  std::chrono::steady_clock::time_point deadline{};
  // Keep the client owner alive for the complete request.  A factory-created
  // client owns the operation runtime; dropping it after request submission
  // would invoke close() and cancel the still-pending native operation.
  std::shared_ptr<NativeInferenceClient> client;
  // Keep the cache lease alive for the complete native operation, even when
  // the PreparedModel wrapper itself is released by the caller.
  std::shared_ptr<void> packageLease;
};

RequestHandle
RequestHandle::startVideo(User user, wan::VideoRequest request,
                          std::shared_ptr<ndn_service_framework::OperationRuntime> runtime,
                          std::function<bool()> isRuntimeOpen, std::shared_ptr<void> admission)
{
  struct Control
  {
    std::mutex mutex;
    RequestProgress progress;
    bool cancelled = false;
    bool committed = false;
    bool settled = false;
  };
  using CoreState = ndn_service_framework::OperationState<Result, Event>;
  const auto control = std::make_shared<Control>();
  control->progress = {RequestPhase::PREPARING_INPUT, 0, request.options.steps, {}, {}};
  std::shared_ptr<CoreState> core;
  try {
    core = std::make_shared<CoreState>(std::move(runtime));
  }
  catch (const ndn_service_framework::OperationError& error) {
    throw mapWaitError(error);
  }
  const auto id = request.options.generationId;
  const auto deadline = request.options.deadline;
  auto state = std::make_shared<State>();
  state->deadline = deadline;
  state->id = [id] { return id; };
  state->progress = [control] {
    std::lock_guard lock(control->mutex);
    return control->progress;
  };
  state->status = [core, control] {
    if (!core->isTerminal())
      return RequestStatus::Pending;
    std::lock_guard lock(control->mutex);
    if (control->progress.phase == RequestPhase::CANCELLED)
      return RequestStatus::Cancelled;
    return core->succeeded() ? RequestStatus::Succeeded : RequestStatus::Failed;
  };
  state->result = [core](std::chrono::milliseconds timeout) {
    try {
      return core->result(timeout);
    }
    catch (const ndn_service_framework::OperationError& error) {
      throw mapWaitError(error);
    }
  };
  state->cancel = [control] {
    std::lock_guard lock(control->mutex);
    if (!control->committed && !control->settled)
      control->cancelled = true;
  };
  state->events = [] () -> EventReader {
    throw DiError("STREAM_UNAVAILABLE", "local", "events", "video returns a complete clip");
  };
  state->diagnostics = [] { return RequestDiagnostics{}; };
  state->observe = [core](std::function<void(const Event&)> callback) {
    return core->observe(std::move(callback));
  };
  state->onCompletion = [core](
      std::function<void(std::exception_ptr, std::optional<Result>)> callback) {
    return core->onCompletion([core, callback = std::move(callback)] {
      std::optional<Result> result;
      std::exception_ptr failure;
      try {
        result.emplace(core->result(std::chrono::milliseconds::zero()));
      }
      catch (...) {
        failure = mapPublicWaitCallbackError(std::current_exception());
      }
      callback(std::move(failure), std::move(result));
    });
  };
  state->resultAsync = [core](std::chrono::milliseconds timeout,
      std::function<void(std::exception_ptr, std::optional<Result>)> callback) {
    return core->resultAsync(timeout,
      [callback = std::move(callback)](std::optional<Result> result, std::exception_ptr failure) {
        callback(mapPublicWaitCallbackError(std::move(failure)), std::move(result));
      });
  };

  // Waiting for child requests requires a blocking continuation outside the Core worker.
  // The Core ticket and Runtime admission stay owned until that continuation settles.
  std::thread([control, core, user = std::move(user), request = std::move(request),
               isRuntimeOpen = std::move(isRuntimeOpen), admission = std::move(admission),
               id, deadline]() mutable {
    const auto cancelled = [&] {
      return DiError("WAN_GENERATION_CANCELLED", "local", "wan-generation",
                     "generation cancelled", id);
    };
    const auto requireActive = [&] {
      if (control->cancelled || !isRuntimeOpen())
        throw cancelled();
      if (std::chrono::steady_clock::now() >= deadline)
        throw DiError("WAN_GENERATION_TIMEOUT", "local", "wan-generation",
                      "generation deadline expired", id);
    };
    const auto current = [&] {
      std::lock_guard lock(control->mutex);
      requireActive();
    };
    const auto commit = [&](const std::function<void()>& publish) {
      std::lock_guard lock(control->mutex);
      requireActive();
      publish();
      control->committed = true;
    };
    const auto report = [&](RequestPhase phase, std::uint64_t completed) {
      std::lock_guard lock(control->mutex);
      control->progress.phase = phase;
      control->progress.completed = completed;
    };
    const auto cleanupChild = [&](const RequestHandle& child) {
      if (child.status() == RequestStatus::Pending)
        child.cancel();
      if (!child.m_state->waitForCleanup(std::chrono::seconds(6)))
        throw DiError("WAN_CHILD_CLEANUP_TIMEOUT", "local", "wan-cleanup",
                      "child cleanup did not settle", id);
    };
    std::optional<Result> result;
    std::exception_ptr failure;
    try {
      result.emplace(wan::executeVideo(user, request, current, report, cleanupChild, commit));
    }
    catch (const DiError&) {
      failure = std::current_exception();
    }
    catch (const std::exception& error) {
      failure = std::make_exception_ptr(DiError("WAN_GENERATION_FAILED", "local",
                                               "wan-generation", error.what(), id));
    }
    catch (...) {
      failure = std::make_exception_ptr(DiError("WAN_GENERATION_FAILED", "local",
                                               "wan-generation", "unknown failure", id));
    }
    {
      std::lock_guard lock(control->mutex);
      control->settled = true;
      control->progress.phase = RequestPhase::SUCCEEDED;
      if (failure) {
        try {
          std::rethrow_exception(failure);
        }
        catch (const DiError& error) {
          control->progress.phase = error.code() == "WAN_GENERATION_CANCELLED"
                                    ? RequestPhase::CANCELLED : RequestPhase::FAILED;
          control->progress.failureCode = error.code();
          control->progress.failureBoundary = error.boundary();
        }
      }
    }
    admission.reset();
    if (failure)
      core->fail(std::move(failure));
    else
      core->complete(std::move(*result));
  }).detach();
  return RequestHandle(std::move(state));
}

std::string RequestHandle::id() const
{
  if (!m_state || !m_state->id)
    throw DiError("INVALID_HANDLE", "local", "handle", "request handle is empty");
  return m_state->id();
}

RequestStatus RequestHandle::status() const
{
  if (!m_state || !m_state->status)
    throw DiError("INVALID_HANDLE", "local", "handle", "request handle is empty");
  return m_state->status();
}

RequestProgress
RequestHandle::progress() const
{
  if (!m_state || !m_state->progress)
    throw DiError("INVALID_HANDLE", "local", "handle", "request handle is empty");
  return m_state->progress();
}

Result RequestHandle::result() const
{
  if (!m_state || !m_state->result)
    throw DiError("INVALID_HANDLE", "local", "handle", "request handle is empty");
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
    m_state->deadline - std::chrono::steady_clock::now());
  return result(remaining.count() > 0 ? remaining : std::chrono::milliseconds(0));
}

Result RequestHandle::result(std::chrono::milliseconds timeout) const
{
  if (!m_state || !m_state->result)
    throw DiError("INVALID_HANDLE", "local", "handle", "request handle is empty");
  try {
    return m_state->result(timeout);
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPublicRequestError(error);
  }
}

void RequestHandle::cancel() const
{
  if (m_state && m_state->cancel) m_state->cancel();
}

bool
RequestHandle::waitForCleanup(std::chrono::milliseconds timeout) const
{
  if (!m_state || timeout.count() < 0)
    throw DiError("INVALID_ARGUMENT", "local", "cleanup", "invalid request cleanup wait");
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  if (status() == RequestStatus::Pending) {
    try {
      (void)result(timeout);
    }
    catch (const DiError& error) {
      if (error.code() == "LOCAL_WAIT_TIMEOUT" && status() == RequestStatus::Pending)
        return false;
      if (status() == RequestStatus::Pending)
        throw;
    }
  }
  if (!m_state->waitForCleanup)
    return true;
  return m_state->waitForCleanup(std::max(std::chrono::milliseconds(0),
    std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now())));
}

EventReader RequestHandle::events() const
{
  if (!m_state || !m_state->events)
    throw DiError("INVALID_HANDLE", "local", "events", "request handle is empty");
  try {
    return m_state->events();
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPublicRequestError(error);
  }
}

RequestDiagnostics RequestHandle::diagnostics() const
{
  if (!m_state || !m_state->diagnostics)
    throw DiError("INVALID_HANDLE", "local", "diagnostics", "request handle is empty");
  try {
    return m_state->diagnostics();
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPublicRequestError(error);
  }
}

Subscription RequestHandle::onCompletion(
  std::function<void(std::exception_ptr, std::optional<Result>)> callback) const
{
  if (!m_state || !m_state->onCompletion)
    throw DiError("INVALID_HANDLE", "local", "completion", "request handle is empty");
  if (!callback)
    throw DiError("INVALID_ARGUMENT", "local", "completion", "completion callback is empty");
  try {
    return m_state->onCompletion(std::move(callback));
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPublicRequestError(error);
  }
}

Subscription RequestHandle::resultAsync(
  std::chrono::milliseconds timeout,
  std::function<void(std::exception_ptr, std::optional<Result>)> callback) const
{
  if (!m_state || !m_state->resultAsync)
    throw DiError("INVALID_HANDLE", "local", "completion", "request handle is empty");
  if (!callback)
    throw DiError("INVALID_ARGUMENT", "local", "completion", "result callback is empty");
  if (timeout.count() < 0)
    throw DiError("INVALID_ARGUMENT", "local", "wait", "result timeout is negative");
  try {
    return m_state->resultAsync(timeout, std::move(callback));
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPublicRequestError(error);
  }
}

Subscription RequestHandle::observe(std::function<void(const Event&)> callback) const
{
  if (!m_state || !m_state->observe)
    throw DiError("INVALID_HANDLE", "local", "observer", "request handle is empty");
  if (!callback)
    throw DiError("INVALID_ARGUMENT", "local", "observer", "observer callback is empty");
  try {
    return m_state->observe(std::move(callback));
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPublicRequestError(error);
  }
}

PreparedModel::PreparedModel(std::shared_ptr<const PreparedModelPackage> package,
                             PreparationReceipt receipt, std::shared_ptr<void> lease,
                             ClientFactory clientFactory)
  : m_package(std::move(package)), m_receipt(std::move(receipt)), m_lease(std::move(lease)),
    m_clientFactory(std::move(clientFactory)), m_clientState(std::make_shared<ClientState>())
{
  if (!m_package)
    throw std::invalid_argument("prepared model requires a verified package");
}

const ModelManifest& PreparedModel::manifest() const noexcept
{
  static const ModelManifest empty;
  return m_package ? m_package->manifest : empty;
}

std::string
PreparedModel::serviceName() const
{
  if (!m_package || !m_package->registration)
    throw DiError("INVALID_HANDLE", "local", "model", "prepared model has no registration");
  return nativeParseJson(m_package->registration->configurationJson)
    .at("request").at("service").get<std::string>();
}

std::string
PreparedModel::modelIntentDigest() const
{
  if (!m_package)
    throw DiError("INVALID_HANDLE", "local", "model", "prepared model is empty");
  return m_package->catalog.model.descriptor.intentDigest();
}

const PreparationReceipt& PreparedModel::receipt() const noexcept
{
  return m_receipt;
}

const std::optional<TrainingPreparedBinding>&
PreparedModel::trainingBinding() const noexcept
{
  static const std::optional<TrainingPreparedBinding> empty;
  return m_package ? m_package->trainingBinding : empty;
}

ModelCapabilities PreparedModel::capabilities() const
{
  if (!m_package)
    throw std::runtime_error("prepared model is empty");
  return m_package->capabilities;
}

std::size_t
PreparedModel::maxPayloadBytes() const
{
  if (!m_package)
    throw DiError("INVALID_HANDLE", "local", "model", "prepared model is empty");
  return m_package->catalog.preparation->maxPayloadBytesFor(m_package->catalog.model.descriptor);
}

NativeApplicationInput PreparedModel::encodeInput(const Input& input) const
{
  if (!m_package)
    throw DiError("INVALID_HANDLE", "local", "request", "prepared model is empty");
  NativeApplicationInput native;
  native.taskName = m_package->manifest.taskName;
  native.inputSchemaDigest = m_package->catalog.model.descriptor.adapter.inputSchemaDigest;
  native.optionsSchemaDigest = m_package->catalog.model.descriptor.adapter.optionsSchemaDigest;
  native.options = input.m_applicationOptions;
  switch (input.m_kind) {
  case Input::Kind::InlineBytes:
    if (input.m_payload.empty())
      throw DiError("INVALID_INPUT", "local", "input", "inline input payload is empty");
    native.payload = input.m_payload;
    native.transportMode = NativeInputTransportMode::Inline;
    break;
  case Input::Kind::Text:
    if (std::find(m_package->capabilities.inputKinds.begin(),
                  m_package->capabilities.inputKinds.end(), "UTF8_TEXT") ==
        m_package->capabilities.inputKinds.end())
      throw DiError("UNSUPPORTED_CAPABILITY", "local", "input",
                    "verified adapter does not accept UTF8 text input");
    native.payload.assign(input.m_text.begin(), input.m_text.end());
    native.transportMode = NativeInputTransportMode::Inline;
    break;
  case Input::Kind::Repository:
    try {
      const auto reference = nativeParseJson(input.m_reference.m_canonical);
      if (reference.at("plaintextSize").get<std::uint64_t>() >
          maxPayloadBytes())
        throw DiError("INVALID_DATA_REFERENCE", "local", "input",
                      "repository plaintext size exceeds the verified adapter bound");
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_DATA_REFERENCE", "local", "input", error.what());
    }
    native.transportMode = NativeInputTransportMode::RepositoryReference;
    native.repositoryReference = input.m_reference.m_canonical;
    break;
  }
  return native;
}

std::vector<std::int64_t> PreparedModel::conversationInputTokens(const Input& input) const
{
  const auto native = encodeInput(input);
  if (native.transportMode != NativeInputTransportMode::Inline)
    throw DiError("UNSUPPORTED_CAPABILITY", "conversation", "input",
                  "conversation input tokenization requires inline native input");
  try {
    const auto adapter = m_package->catalog.preparation->adapters()->find(
      m_package->catalog.model.descriptor.adapterId);
    if (!adapter)
      throw std::invalid_argument("verified conversation adapter is unavailable");
    return adapter->conversationInputTokens(native.payload);
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw DiError("UNSUPPORTED_CAPABILITY", "conversation", "input", error.what());
  }
}

NativeRequestOptions PreparedModel::projectOptions(const RequestOptions& options) const
{
  if (!m_package)
    throw DiError("INVALID_HANDLE", "local", "request", "prepared model is empty");
  if (options.timeout.count() <= 0 || options.ackTimeout.count() <= 0 ||
      options.ackTimeout >= options.timeout || options.timeout.count() > std::numeric_limits<int>::max())
    throw DiError("INVALID_ARGUMENT", "local", "request", "request timeout window is invalid");
  if (options.applicationRequestId.size() > 256 ||
      options.applicationRequestId.find('\0') != std::string::npos)
    throw DiError("INVALID_ARGUMENT", "local", "request", "application request id is invalid");
  NativeRequestOptions native;
  native.timeoutMs = static_cast<std::uint64_t>(options.timeout.count());
  native.ackTimeoutMs = static_cast<std::uint64_t>(options.ackTimeout.count());
  native.workStatistics = options.workStatistics;
  native.taskName = m_package->manifest.taskName;
  native.outputMode = options.outputMode.empty() ? "FULL" : options.outputMode;
  native.applicationRequestId = options.applicationRequestId;
  native.maxInlineInputBytes = options.maxInlineInputBytes;
  native.requireTensorSegmentManifests = options.requireTensorSegmentManifests;
  native.preferredProvidersByRole = options.preferredProvidersByRole;
  native.enableRemoteCancellation = options.enableRemoteCancellation;
  for (auto& [role, provider] : native.preferredProvidersByRole) {
    try {
      const ndn::Name parsed(provider);
      if (provider.empty() || provider.front() != '/' || parsed.empty())
        throw std::invalid_argument("preferred Provider identity must be an absolute NDN name");
      provider = parsed.toUri();
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_ARGUMENT", "local", "request", error.what());
    }
  }
  for (const auto& providerName : options.providerNames) {
    try {
      const ndn::Name parsed(providerName);
      if (parsed.empty() || providerName.empty() || providerName.front() != '/')
        throw std::invalid_argument("Provider identity must be an absolute NDN name");
      native.providerNames.push_back(parsed);
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_ARGUMENT", "local", "request",
                    std::string("invalid provider identity: ") + error.what());
    }
  }
  if (native.outputMode == FULL_WITH_PROGRESS) {
    if (m_package->capabilities.streaming || options.generation ||
        (options.stream && (!options.stream->enabled || options.stream->allowReplacement ||
                            options.stream->maxReplacements != 0)))
      throw DiError("INVALID_STREAM_OPTIONS", "local", "request",
                    "full-result progress requires a non-token stream without replacement");
    native.stream.emplace();
    // The reliable transport reserves a cursor for End as well as application events.
    native.stream->maxEvents = 1024;
    if (options.stream) {
      native.stream->interestLifetimeMs = options.stream->interestLifetimeMs;
      native.stream->maxEventRetries = options.stream->maxEventRetries;
    }
    if (options.placement && !options.placement->m_strategy)
      throw DiError("STRATEGY_NOT_FOUND", "local", "request", "placement strategy is unavailable");
    return native;
  }
  if (native.outputMode != "FULL" && native.outputMode != "TOKEN_STREAMING")
    throw DiError("INVALID_ARGUMENT", "local", "request", "unsupported request output mode");
  const bool verifiedStreamingDefault = m_package->capabilities.streaming;
  if (options.stream) {
    if (!options.stream->enabled) {
      if (native.outputMode == "TOKEN_STREAMING" || verifiedStreamingDefault)
        throw DiError("INVALID_ARGUMENT", "local", "request",
                      "disabled stream options cannot carry streaming output");
    }
    else if (options.stream->maxReplacements > 1 ||
             (options.stream->allowReplacement && options.stream->maxReplacements != 1) ||
             (!options.stream->allowReplacement && options.stream->maxReplacements != 0))
      throw DiError("INVALID_ARGUMENT", "local", "request",
                    "stream replacement options require allowReplacement=true and maxReplacements=1");
    else if (!m_package->capabilities.streaming)
      throw DiError("UNSUPPORTED_CAPABILITY", "local", "request",
                    "verified model does not support streaming");
    else {
      native.stream = ndn_service_framework::StreamRequestOptions{};
      native.outputMode = "TOKEN_STREAMING";
      native.stream->allowReplacement = options.stream->allowReplacement;
      native.stream->maxReplacements = options.stream->maxReplacements;
      native.stream->interestLifetimeMs = options.stream->interestLifetimeMs;
      native.stream->maxEventRetries = options.stream->maxEventRetries;
    }
  }
  else if (verifiedStreamingDefault) {
    if (!m_package->capabilities.streaming)
      throw DiError("UNSUPPORTED_CAPABILITY", "local", "request",
                    "verified model does not support streaming output");
    native.stream = ndn_service_framework::StreamRequestOptions{};
    native.outputMode = "TOKEN_STREAMING";
  }
  if (options.generation) {
    if (!m_package->registration || options.generation->maxNewTokens == 0 ||
        options.generation->maxNewTokens > MAX_NATIVE_GENERATED_TOKENS)
      throw DiError("INVALID_GENERATION_OPTIONS", "local", "request",
                    "generation requires a bounded token count");
    try {
      const auto registration = nativeParseJson(m_package->registration->configurationJson);
      const auto mode = registration.at("request").value(
        "generation_mode", std::string("TOKEN_DIAGNOSTIC"));
      if (mode != (native.stream ? "TOKEN_STREAMING" : "TOKEN_FINAL"))
        throw DiError("INVALID_GENERATION_OPTIONS", "local", "request",
                      "generation options disagree with the runtime delivery mode");
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_GENERATION_OPTIONS", "local", "request",
                    std::string("verified generation contract is unavailable: ") + error.what());
    }
    // The application owns the complete tokenizer/EOS/sampling contract, but
    // the public budget is authoritative and must be projected into the same
    // bytes that NativeInferenceClient authenticates.
  }
  if (native.outputMode == "TOKEN_STREAMING") {
    if (!m_package->capabilities.streaming)
      throw DiError("UNSUPPORTED_CAPABILITY", "local", "request",
                    "verified model does not support streaming output");
    if (options.stream && !options.stream->enabled)
      throw DiError("INVALID_ARGUMENT", "local", "request",
                    "TOKEN_STREAMING output requires enabled stream options");
    // An explicit output mode is itself a stream request.  Materialize the
    // complete native stream options here so the Core wire cannot silently
    // downgrade the caller's requested mode when `stream` is omitted.
    if (!native.stream)
      native.stream = ndn_service_framework::StreamRequestOptions{};
  }
  if (options.placement && !options.placement->m_strategy)
    throw DiError("STRATEGY_NOT_FOUND", "local", "request", "placement strategy is unavailable");
  return native;
}

RequestHandle PreparedModel::requestInternal(Input input, const RequestOptions& options) const
{
  return requestInternal(std::move(input), options, std::nullopt, std::nullopt);
}

RequestHandle PreparedModel::requestInternal(
  Input input, const RequestOptions& options,
  std::optional<NativeConversationContinuation> continuation) const
{
  return requestInternal(std::move(input), options, std::move(continuation), std::nullopt);
}

RequestHandle PreparedModel::requestInternal(
  Input input, const RequestOptions& options,
  std::optional<NativeConversationContinuation> continuation,
  std::optional<TrainingSubmission> training) const
{
  if (!m_package || !m_clientFactory)
    throw DiError("RUNTIME_CLOSED", "local", "request",
                  "prepared model is not bound to a native Runtime client");
  auto nativeInput = encodeInput(input);
  auto nativeOptions = projectOptions(options);
  if (training) {
    // A training request never streams, generates or continues a conversation.
    // The projected options are reused for the shared request validation, then
    // the training-specific binding replaces every delivery decision.
    if (nativeOptions.stream || nativeOptions.generation || nativeOptions.conversation ||
        continuation)
      throw DiError("INVALID_TRAINING_OPTIONS", "local", "training-request",
                    "training requests do not accept generation, conversation or streaming");
    nativeOptions.stream.reset();
    nativeOptions.outputMode = "FULL";
    nativeOptions.training = training->binding;
    nativeOptions.trainingProgramMaterial = training->programMaterial;
    nativeOptions.enableRemoteCancellation = true;
  }
  if (continuation) {
    nativeOptions.conversation = *continuation;
    if (!nativeOptions.stream)
      throw DiError("INVALID_CONVERSATION_OPTIONS", "conversation", "request",
                    "conversation requests require an enabled stream");
    if (continuation->generationId.size() != 32 ||
        continuation->generationId.find_first_not_of("0123456789abcdef") != std::string::npos)
      throw DiError("INVALID_CONVERSATION_OPTIONS", "conversation", "request",
                    "conversation generation identity is invalid");
    for (std::size_t i = 0; i < nativeOptions.stream->generationId.size(); ++i) {
      nativeOptions.stream->generationId[i] = static_cast<std::uint8_t>(
        std::stoul(continuation->generationId.substr(i * 2, 2), nullptr, 16));
    }
  }
  if (!training && nativeInput.options.empty() && m_package->registration) {
    const auto defaults = verifiedGenerationDefaults(*m_package);
    if (!defaults.empty())
      nativeInput.options.assign(defaults.begin(), defaults.end());
  }
  if (continuation && !nativeInput.options.empty()) {
    // Conversation owns the generation identity for every turn. Normalize
    // both caller options and model defaults after default merging; a pinned
    // generationId in generation_defaults must never be able to reintroduce
    // an identity from an earlier turn.
    try {
      auto application = nativeParseJson(std::string(nativeInput.options.begin(),
                                                      nativeInput.options.end()));
      if (!application.is_object())
        throw std::invalid_argument("conversation application options must be an object");
      if (application.contains("generationId"))
        application["generationId"] = continuation->generationId;
      if (application.contains("generation_id"))
        application["generation_id"] = continuation->generationId;
      const auto canonical = nativeCanonicalJson(application);
      nativeInput.options.assign(canonical.begin(), canonical.end());
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_GENERATION_OPTIONS", "conversation", "request",
                    std::string("conversation generation options are invalid: ") + error.what());
    }
  }
  if (options.generation) {
    if (nativeInput.options.empty())
      throw DiError("INVALID_GENERATION_OPTIONS", "local", "request",
                    "generation options must carry the verified application generation contract");
    try {
      auto application = nativeParseJson(std::string(nativeInput.options.begin(),
                                                      nativeInput.options.end()));
      if (!application.is_object())
        throw std::invalid_argument("generation application options must be an object");
      application["maxNewTokens"] = options.generation->maxNewTokens;
      const auto canonical = nativeCanonicalJson(application);
      nativeInput.options.assign(canonical.begin(), canonical.end());
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw DiError("INVALID_GENERATION_OPTIONS", "local", "request",
                    std::string("generation application options are invalid: ") + error.what());
    }
  }
  if (options.placement && m_package->runtimeBinding != options.placement->m_runtimeBinding)
    throw DiError("STRATEGY_NOT_FOUND", "local", "request",
                  "placement strategy belongs to a different Runtime");
  std::shared_ptr<NativeInferenceClient> client;
  {
    std::lock_guard<std::mutex> lock(m_clientState->mutex);
    client = m_clientState->client;
  }
  if (!client) {
    std::shared_ptr<NativeInferenceClient> created;
    try {
      created = m_clientFactory(m_package);
    }
    catch (const DiError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw mapPublicRequestError(error);
    }
    {
      std::lock_guard<std::mutex> lock(m_clientState->mutex);
      if (!m_clientState->client)
        m_clientState->client = std::move(created);
      client = m_clientState->client;
    }
  }
  if (!client)
    throw DiError("RUNTIME_CLOSED", "local", "request", "native Runtime client is unavailable");
  NativeModelRef model;
  static_cast<NativeModelDescriptor&>(model) = m_package->catalog.model.descriptor;
  model.artifactReference = m_package->modelReference;
  auto splitter = m_package->catalog.cooperativeSplitter;
  auto placement = options.placement ? options.placement->m_strategy : m_package->defaultPlacement;
  if (!splitter || !placement)
    throw DiError("UNSUPPORTED_CAPABILITY", "local", "request",
                  "verified package has no cooperative strategy binding");
  // A training request is planned by the bounded full-replica strategy. The
  // native client installs it from the bound training binding and the prepared
  // FULL template, so this package splitter is only a placeholder that the
  // training path replaces before planning.
  try {
    auto nativeHandle = client->requestCooperative(
      model, nativeInput, std::move(splitter), std::move(placement), nativeOptions);
    std::shared_ptr<void> requestLease = m_lease;
    if (input.m_reference.m_servingLease) {
      requestLease = std::make_shared<std::pair<std::shared_ptr<void>, std::shared_ptr<void>>>(
        m_lease, input.m_reference.m_servingLease);
    }
    nativeHandle.retain(requestLease);
    auto native = std::make_shared<NativeInferenceHandle>(std::move(nativeHandle));
    auto state = std::make_shared<RequestHandle::State>();
    state->client = client;
    state->packageLease = std::move(requestLease);
    state->defaultTimeout = options.timeout;
    state->id = [native] { return native->requestId(); };
    state->progress = [native] { return native->progress(); };
    state->status = [native] {
      switch (native->status()) {
      case NativeRequestStatus::Pending: return RequestStatus::Pending;
      case NativeRequestStatus::Succeeded: return RequestStatus::Succeeded;
      case NativeRequestStatus::Cancelled: return RequestStatus::Cancelled;
      case NativeRequestStatus::Failed: return RequestStatus::Failed;
      }
      return RequestStatus::Failed;
    };
    const auto expectation = training ? training->expectation
                                      : std::shared_ptr<const TrainingResultExpectation>{};
    state->result = [native, expectation](std::chrono::milliseconds timeout) {
      auto value = native->result(timeout);
      return Result{std::move(value.payload), native->requestId(),
                    std::move(value.modelDigest), std::move(value.planDigest), expectation};
    };
    state->cancel = [native] { native->cancel(); };
    state->waitForCleanup = [native](std::chrono::milliseconds timeout) {
      return native->waitForCleanup(timeout);
    };
    state->deadline = native->deadline();
    state->events = [native, deadline = state->deadline] {
      auto reader = std::make_shared<NativeEventReader>(native->events());
      auto readerState = std::make_shared<EventReader::State>();
      readerState->native = std::move(reader);
      readerState->deadline = deadline;
      return EventReader(std::move(readerState));
    };
    state->diagnostics = [native] {
      const auto value = native->diagnostics();
      return RequestDiagnostics{value.observationDropped, value.leaseDrainConfirmed};
    };
    state->onCompletion = [native, expectation](
      std::function<void(std::exception_ptr, std::optional<Result>)> callback) {
      return native->onCompletion(
        [native, expectation, callback = std::move(callback)](std::exception_ptr error,
                                          std::optional<NativeInferenceResult> value) mutable {
          std::optional<Result> result;
          std::exception_ptr publicError = mapPublicWaitCallbackError(std::move(error));
          try {
            if (value)
              result = publicResult(*value, native->requestId(), expectation);
          }
          catch (...) {
            result.reset();
            publicError = mapPublicWaitCallbackError(std::current_exception());
          }
          callback(std::move(publicError), std::move(result));
        });
    };
    state->resultAsync = [native, expectation](std::chrono::milliseconds timeout,
      std::function<void(std::exception_ptr, std::optional<Result>)> callback) {
      return native->resultAsync(timeout,
        [native, expectation, callback = std::move(callback)](
                                          std::optional<NativeInferenceResult> value,
                                          std::exception_ptr error) mutable {
          std::optional<Result> result;
          std::exception_ptr publicError = mapPublicWaitCallbackError(std::move(error));
          try {
            if (value)
              result = publicResult(*value, native->requestId(), expectation);
          }
          catch (...) {
            result.reset();
            publicError = mapPublicWaitCallbackError(std::current_exception());
          }
          callback(std::move(publicError), std::move(result));
        });
    };
    state->observe = [native](std::function<void(const Event&)> callback) {
      return native->observeSubscription(
        [callback = std::move(callback)](const NativeInferenceEvent& event) {
          callback(publicEvent(event));
        });
    };
    return RequestHandle(std::move(state));
  }
  catch (const DiError&) {
    throw;
  }
  catch (const std::exception& error) {
    throw mapPublicRequestError(error);
  }
}

RequestHandle
PreparedModel::requestTrainingInternal(const TrainingSpec& spec,
                                       const NativeRequestOptions& options,
                                       std::shared_ptr<const PlacementStrategy> placement) const
{
  if (!m_package || !m_clientFactory)
    throw DiError("RUNTIME_CLOSED", "local", "training-request",
                  "prepared model is not bound to a native Runtime client");
  const auto& prepared = m_package->trainingBinding;
  if (!prepared)
    throw DiError("INVALID_TRAINING_MODEL", "local", "training-request",
                  "prepared model is not a prepared training model");
  const auto& planningCache = m_package->catalog.planningCache;
  if (!planningCache || planningCache->candidates.size() != 1 ||
      planningCache->candidates.front().roles.size() != 1)
    throw DiError("INVALID_TRAINING_MODEL", "local", "training-request",
                  "prepared training package has no single FULL source role");
  const auto& ports = planningCache->candidates.front().roles.front().expectedInputs;

  // The prepared package owns the graph geometry. Feature and label widths are
  // the trailing dimensions of the fixed-shape X and Y inputs; a rank-one input
  // is one scalar per row. Sample capacity is the leading X dimension.
  const auto featureShape = trainingPortShape(ports, TRAINING_FEATURES_INPUT);
  const auto labelShape = trainingPortShape(ports, TRAINING_LABELS_INPUT);
  if (featureShape.empty() || featureShape.front() <= 0)
    throw DiError("INVALID_TRAINING_GEOMETRY", "local", "training-request",
                  "training feature input has no fixed sample capacity");
  NativeTrainingGeometryV1 geometry;
  geometry.sampleCapacity = static_cast<std::uint64_t>(featureShape.front());
  geometry.featureWidth = trainingPortWidth(featureShape, "training feature");
  geometry.labelWidth = trainingPortWidth(labelShape, "training label");

  // The trainable parameter table is every prepared graph input that is not a
  // canonical sample input, in the prepared package's own port order.
  std::vector<std::uint64_t> parameterByteSizes;
  auto expectation = std::make_shared<TrainingResultExpectation>();
  std::uint64_t parameterCount = 0;
  for (const auto& name : prepared->inputPorts) {
    if (name == TRAINING_FEATURES_INPUT || name == TRAINING_LABELS_INPUT ||
        name == TRAINING_MASK_INPUT)
      continue;
    const auto shape = trainingPortShape(ports, name);
    const auto elements = checkedShapeElements(shape, "training parameter " + name);
    if (elements > std::numeric_limits<std::uint64_t>::max() / sizeof(float) ||
        parameterCount > std::numeric_limits<std::uint64_t>::max() - elements)
      throw DiError("INVALID_TRAINING_GEOMETRY", "local", "training-request",
                    "training parameter table overflows");
    parameterCount += elements;
    parameterByteSizes.push_back(elements * sizeof(float));
    expectation->parameters.push_back({name, shape});
  }
  if (parameterByteSizes.empty())
    throw DiError("INVALID_TRAINING_MODEL", "local", "training-request",
                  "prepared training package declares no trainable parameter");
  if (parameterByteSizes.size() != prepared->initialValues.size())
    throw DiError("INVALID_TRAINING_MODEL", "local", "training-request",
                  "prepared training package parameter table differs from its initial values");
  for (std::size_t index = 0; index < parameterByteSizes.size(); ++index) {
    if (prepared->initialValues[index].size() * sizeof(float) != parameterByteSizes[index])
      throw DiError("INVALID_TRAINING_MODEL", "local", "training-request",
                    "prepared training package initial values differ from its parameter table");
  }
  geometry.parameterCount = parameterCount;
  try {
    geometry.validate();
    spec.validate();
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_SPEC", "local", "training-request", error.what());
  }
  if (spec.maxResultBytes < nativeTrainingResultBytes(geometry))
    throw DiError("INVALID_TRAINING_SPEC", "local", "training-request",
                  "training result bound is below the encoded result lower bound");

  // Every material identity comes from the prepared package. The requester
  // identity is authenticated by the request envelope and is bound by the
  // native client, so this structure cannot supply it.
  auto binding = std::make_shared<NativeTrainingRequestBinding>();
  binding->programDigest = prepared->programDigest;
  binding->layoutDigest = prepared->layoutDigest;
  binding->initializerDigest = prepared->initializerDigest;
  binding->frozenBaseDigest = prepared->frozenBaseDigest;
  binding->trainingSourceDigest = prepared->trainingSourceDigest;
  binding->trainingGraphDigest = prepared->trainingGraphDigest;
  binding->spec = spec;
  binding->geometry = geometry;
  binding->parameterByteSizes = std::move(parameterByteSizes);

  // The Provider seals exactly this template and reports its digest in the
  // result, so the requester pins the same value from the same binding facts.
  try {
    const auto plan = buildNativeTrainingPlanV1(binding->spec, binding->geometry,
      binding->programDigest, binding->layoutDigest, binding->initializerDigest,
      binding->frozenBaseDigest, binding->trainingSourceDigest,
      binding->trainingGraphDigest, binding->parameterByteSizes);
    expectation->trainingPlanDigest =
      nativePlanningDigest(nativeCanonicalJson(plan.canonicalJson()));
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_SPEC", "local", "training-request", error.what());
  }

  expectation->programDigest = prepared->programDigest;
  expectation->layoutDigest = prepared->layoutDigest;
  expectation->initializerDigest = prepared->initializerDigest;
  expectation->frozenBaseDigest = prepared->frozenBaseDigest;
  expectation->totalSteps = spec.totalSteps();
  expectation->memberCount = spec.replicas;
  expectation->expectsAdamW = spec.optimizer.kind == TrainingOptimizerKind::AdamW;
  expectation->checkpointEvery = spec.checkpointEvery;
  expectation->expectsRestore = spec.restore.has_value();
  expectation->maxResultBytes = spec.maxResultBytes;

  // The training description travels as structured application input; the
  // sealed binding in the request envelope remains the authority.
  const auto description = nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-training-request-input-v1"},
    {"program_digest", prepared->programDigest},
    {"layout_digest", prepared->layoutDigest},
    {"spec_digest", spec.digest()}});
  auto input = Input::inlineBytes(std::vector<std::uint8_t>(description.begin(), description.end()));

  // Reuse the shared option projection for the request window, application
  // request id, Provider names and placement binding. Delivery options that a
  // training request must not carry are rejected by the request path.
  RequestOptions projected;
  projected.timeout = std::chrono::milliseconds(options.timeoutMs);
  projected.ackTimeout = std::chrono::milliseconds(options.ackTimeoutMs);
  projected.applicationRequestId = options.applicationRequestId;
  projected.outputMode = "FULL";
  projected.workStatistics = options.workStatistics;
  projected.maxInlineInputBytes = options.maxInlineInputBytes;
  projected.requireTensorSegmentManifests = options.requireTensorSegmentManifests;
  projected.preferredProvidersByRole = options.preferredProvidersByRole;
  projected.enableRemoteCancellation = true;
  projected.placement = std::move(placement);
  for (const auto& provider : options.providerNames)
    projected.providerNames.push_back(provider.toUri());

  // The request delivers the program material itself; the Provider rebuilds
  // the program from it and re-verifies every digest against the sealed plan.
  std::optional<std::string> programMaterial;
  try {
    programMaterial = encodeTrainingProgramMaterial(
      TrainingProgram::fromCanonicalJson(prepared->programCanonicalJson));
  }
  catch (const std::exception& error) {
    throw DiError("INVALID_TRAINING_MODEL", "local", "training-request", error.what());
  }

  return requestInternal(std::move(input), projected, std::nullopt,
                         TrainingSubmission{std::move(binding), std::move(expectation),
                                            std::move(programMaterial)});
}

} // namespace ndnsf::di
