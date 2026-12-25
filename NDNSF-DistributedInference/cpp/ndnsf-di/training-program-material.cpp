#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program-material.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace ndnsf::di {
namespace {

constexpr std::size_t MATERIAL_MAX_DEPTH = 64;

bool
isDigest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [] (unsigned char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::uint64_t
shapeElements(const std::vector<std::int64_t>& shape, const std::string& name)
{
  std::uint64_t count = 1;
  for (const auto dimension : shape) {
    if (dimension <= 0)
      throw std::invalid_argument("training material parameter shape is not positive: " + name);
    const auto value = static_cast<std::uint64_t>(dimension);
    if (count > std::numeric_limits<std::uint64_t>::max() / value)
      throw std::overflow_error("training material parameter shape overflows: " + name);
    count *= value;
  }
  return count;
}

void
requireSameDigest(const std::string& actual, const std::string& expected, const char* what)
{
  if (actual != expected)
    throw std::invalid_argument(std::string("training program material ") + what +
                                " differs from its sealed value");
}

} // namespace

std::string
encodeTrainingProgramMaterial(const TrainingProgram& program)
{
  const auto& layout = program.layout();
  layout.validate();
  if (program.trainingModelKey().empty() || program.predictionModelKey().empty())
    throw std::invalid_argument("training program material requires both model keys");
  if (program.initialValues().size() != layout.parameters.size())
    throw std::invalid_argument("training program material value table does not match the layout");
  for (std::size_t index = 0; index < layout.parameters.size(); ++index) {
    const auto& parameter = layout.parameters[index];
    const auto& values = program.initialValues()[index];
    if (values.size() != shapeElements(parameter.shape, parameter.name))
      throw std::invalid_argument("training program material value size differs from parameter: " +
                                  parameter.name);
    for (const auto value : values) {
      if (!std::isfinite(value))
        throw std::invalid_argument("training program material value is not finite: " +
                                    parameter.name);
    }
  }
  if (!isDigest(program.frozenBaseDigest()) && !program.frozenBaseDigest().empty())
    throw std::invalid_argument("training program material frozen base digest is malformed");

  const NativeJson root{
    {"schema", TRAINING_PROGRAM_MATERIAL_SCHEMA_V1},
    {"program_digest", program.digest()},
    {"layout_digest", program.layoutDigest()},
    {"initializer_digest", program.initializerDigest()},
    {"frozen_base_digest", program.frozenBaseDigest()},
    {"program", nativeParseJson(program.canonicalJson())}};
  return nativeCanonicalJson(root);
}

TrainingProgram
decodeTrainingProgramMaterial(const std::string& material)
{
  const auto root = nativeParseJson(material, MATERIAL_MAX_DEPTH);
  if (!root.is_object() || root.size() != 6 ||
      !root.contains("schema") || !root.contains("program_digest") ||
      !root.contains("layout_digest") || !root.contains("initializer_digest") ||
      !root.contains("frozen_base_digest") || !root.contains("program") ||
      root.at("schema") != TRAINING_PROGRAM_MATERIAL_SCHEMA_V1 ||
      !root.at("program").is_object())
    throw std::invalid_argument("training program material schema or field cover is invalid");
  for (const auto* key : {"program_digest", "layout_digest", "initializer_digest"}) {
    if (!root.at(key).is_string() || !isDigest(root.at(key).get<std::string>()))
      throw std::invalid_argument("training program material digest is malformed");
  }
  if (!root.at("frozen_base_digest").is_string())
    throw std::invalid_argument("training program material frozen base digest is malformed");
  if (nativeCanonicalJson(root) != material)
    throw std::invalid_argument("training program material is not canonical JSON");

  // fromCanonicalJson re-validates the layout, the value table and the inner
  // layout/initializer digests, and rejects a non-canonical program encoding.
  auto program = TrainingProgram::fromCanonicalJson(
    nativeCanonicalJson(root.at("program")));
  requireSameDigest(program.digest(), root.at("program_digest").get<std::string>(),
                    "program digest");
  requireSameDigest(program.layoutDigest(), root.at("layout_digest").get<std::string>(),
                    "layout digest");
  requireSameDigest(program.initializerDigest(),
                    root.at("initializer_digest").get<std::string>(), "initializer digest");
  requireSameDigest(program.frozenBaseDigest(),
                    root.at("frozen_base_digest").get<std::string>(), "frozen base digest");
  return program;
}

TrainingProgram
reconstructTrainingProgram(const std::string& material,
                           const NativeTrainingRoleBindingV1& binding)
{
  auto program = decodeTrainingProgramMaterial(material);
  requireSameDigest(program.digest(), binding.programDigest, "program digest");
  requireSameDigest(program.layoutDigest(), binding.layoutDigest, "layout digest");
  requireSameDigest(program.initializerDigest(), binding.initializerDigest,
                    "initializer digest");
  // The sealed role binding carries the frozen-base digest computed from the
  // actual source and is the authority a Provider checks. A program may pin its
  // own value, which stays covered by the program digest above.
  if (program.layout().parameterCount() != binding.geometry.parameterCount ||
      program.layout().sampleCapacity != binding.geometry.sampleCapacity)
    throw std::invalid_argument("training program material geometry differs from the sealed binding");
  return program;
}

} // namespace ndnsf::di
