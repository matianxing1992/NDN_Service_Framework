#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernels.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <optional>
#include <set>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

constexpr const char* ABI_SCHEMA = "ndnsf-di-quant-kernel-abi-v1";

void
require(bool condition, const std::string& message)
{
  if (!condition)
    throw std::invalid_argument("deepseek v41 kernel abi: " + message);
}

std::optional<DeepSeekV41KernelKind>
kindFromString(const std::string& value)
{
  for (const auto kind : {DeepSeekV41KernelKind::FP8_GEMM, DeepSeekV41KernelKind::FP4_GEMM,
                          DeepSeekV41KernelKind::MOE_EXPERTS,
                          DeepSeekV41KernelKind::MOE_ROUTING,
                          DeepSeekV41KernelKind::SINKHORN,
                          DeepSeekV41KernelKind::SWA_SINK,
                          DeepSeekV41KernelKind::ENGRAM_GATHER,
                          DeepSeekV41KernelKind::ACT_QUANT}) {
    if (value == toString(kind))
      return kind;
  }
  return std::nullopt;
}

} // namespace

const char*
toString(DeepSeekV41KernelKind kind) noexcept
{
  switch (kind) {
  case DeepSeekV41KernelKind::FP8_GEMM: return "fp8_gemm";
  case DeepSeekV41KernelKind::FP4_GEMM: return "fp4_gemm";
  case DeepSeekV41KernelKind::MOE_EXPERTS: return "moe_experts";
  case DeepSeekV41KernelKind::MOE_ROUTING: return "moe_routing";
  case DeepSeekV41KernelKind::SINKHORN: return "sinkhorn";
  case DeepSeekV41KernelKind::SWA_SINK: return "swa_sink";
  case DeepSeekV41KernelKind::ENGRAM_GATHER: return "engram_gather";
  case DeepSeekV41KernelKind::ACT_QUANT: return "act_quant";
  }
  return "fp8_gemm";
}

void
DeepSeekV41KernelAbi::validate() const
{
  require(!kernelId.empty() && kernelId.size() <= 128,
          "kernel id is empty or too long");
  for (const char character : kernelId) {
    require((character >= 'a' && character <= 'z') ||
            (character >= 'A' && character <= 'Z') ||
            (character >= '0' && character <= '9') || character == '.' ||
            character == '_' || character == '-', "kernel id has an unsupported character");
  }
  require(!opType.empty(), "op type is empty");
  require(opType.rfind("ndnsf.deepseek::", 0) == 0 && opType.size() > 15,
          "op type must be a ndnsf.deepseek custom-domain op");
  require(version > 0, "kernel version is zero");
  require(!weightQuant.empty() && !actQuant.empty() && !blockScale.empty(),
          "quantization description is incomplete");
  require(!layout.empty(), "kernel layout is empty");
  require(!sourceRevision.empty(), "source revision is empty");
  require(fallbackPolicy == "none",
          "fallback policy must be 'none' (a missing kernel fails closed)");
}

std::string
nativeKernelAbiJson(const DeepSeekV41KernelAbi& abi)
{
  abi.validate();
  return nativeCanonicalJson(NativeJson{
    {"schema", std::string(ABI_SCHEMA)},
    {"kernelId", abi.kernelId},
    {"domain", std::string("ndnsf.deepseek")},
    {"opType", abi.opType},
    {"version", abi.version},
    {"quant", NativeJson{{"weight", abi.weightQuant},
                         {"act", abi.actQuant},
                         {"blockScale", abi.blockScale}}},
    {"layout", abi.layout},
    {"sourceRevision", abi.sourceRevision},
    {"fallbackPolicy", abi.fallbackPolicy},
  });
}

DeepSeekV41KernelAbi
nativeKernelAbiFromJson(const std::string& json)
{
  const auto value = nativeParseJson(json, 8);
  const std::set<std::string> allowed = {"schema", "kernelId", "domain", "opType", "version",
                                        "quant", "layout", "sourceRevision", "fallbackPolicy"};
  if (!value.is_object() || value.size() != allowed.size())
    require(false, "ABI record has an unexpected shape");
  for (const auto& item : value.items()) {
    if (allowed.count(item.key()) == 0)
      require(false, "ABI record has an unexpected field '" + item.key() + "'");
  }
  const auto stringField = [&value](const char* key) {
    const auto found = value.find(key);
    require(found != value.end() && found->is_string(),
            std::string("field '") + key + "' is missing or not a string");
    return found->get<std::string>();
  };
  require(stringField("schema") == ABI_SCHEMA, "unsupported ABI schema");
  require(stringField("domain") == "ndnsf.deepseek", "unsupported kernel domain");
  DeepSeekV41KernelAbi abi;
  // The kernel kind is not encoded separately: it is implied by the op type's
  // maintained mapping. Decode the portable fields here; the table validator
  // checks the mapping against the observed graph.
  abi.kernelId = stringField("kernelId");
  abi.opType = stringField("opType");
  const auto version = value.find("version");
  require(version != value.end() && version->is_number_unsigned(), "version is not unsigned");
  abi.version = version->get<std::uint64_t>();
  const auto quant = value.find("quant");
  require(quant != value.end() && quant->is_object() && quant->size() == 3,
          "quant description has an unexpected shape");
  abi.weightQuant = quant->at("weight").get<std::string>();
  abi.actQuant = quant->at("act").get<std::string>();
  abi.blockScale = quant->at("blockScale").get<std::string>();
  abi.layout = stringField("layout");
  abi.sourceRevision = stringField("sourceRevision");
  abi.fallbackPolicy = stringField("fallbackPolicy");
  abi.validate();
  return abi;
}

std::string
nativeKernelAbiTableJson(const std::vector<DeepSeekV41KernelAbi>& abis)
{
  nativeValidateKernelAbiTable(abis);
  NativeJson kernels = NativeJson::array();
  for (const auto& abi : abis) {
    NativeJson entry = nativeParseJson(nativeKernelAbiJson(abi), 4);
    entry["kernelKind"] = toString(abi.kind);
    kernels.push_back(std::move(entry));
  }
  return nativeCanonicalJson(NativeJson{
    {"schema", std::string("ndnsf-di-quant-kernel-abi-table-v1")},
    {"kernels", std::move(kernels)}});
}

std::vector<DeepSeekV41KernelAbi>
nativeParseKernelAbiTable(const NativeJson& value)
{
  require(value.is_object() && value.size() == 2, "ABI table has an unexpected shape");
  require(value.at("schema").is_string() &&
          value.at("schema").get<std::string>() == "ndnsf-di-quant-kernel-abi-table-v1",
          "unsupported ABI table schema");
  const auto& kernels = value.at("kernels");
  require(kernels.is_array() && !kernels.empty(), "ABI table has no kernel");
  std::vector<DeepSeekV41KernelAbi> result;
  for (const auto& entry : kernels) {
    require(entry.is_object(), "ABI table entry is not an object");
    const auto kindValue = entry.find("kernelKind");
    require(kindValue != entry.end() && kindValue->is_string(),
            "ABI table entry has no kernelKind");
    const auto kind = kindFromString(kindValue->get<std::string>());
    require(kind.has_value(), "ABI table entry has an unknown kernelKind");
    NativeJson record = entry;
    record.erase("kernelKind");
    auto abi = nativeKernelAbiFromJson(nativeCanonicalJson(record));
    abi.kind = *kind;
    result.push_back(std::move(abi));
  }
  nativeValidateKernelAbiTable(result);
  return result;
}

void
nativeValidateKernelAbiTable(const std::vector<DeepSeekV41KernelAbi>& abis)
{
  require(!abis.empty(), "the kernel ABI table is empty");
  std::set<DeepSeekV41KernelKind> kinds;
  std::set<std::string> ids;
  std::set<std::string> opTypes;
  for (const auto& abi : abis) {
    abi.validate();
    require(kinds.insert(abi.kind).second,
            std::string("kernel kind '") + toString(abi.kind) + "' is declared twice");
    require(ids.insert(abi.kernelId).second, "kernel id is declared twice");
    require(opTypes.insert(abi.opType).second, "op type is declared twice");
  }
  for (const auto kind : {DeepSeekV41KernelKind::FP8_GEMM, DeepSeekV41KernelKind::FP4_GEMM,
                          DeepSeekV41KernelKind::MOE_EXPERTS,
                          DeepSeekV41KernelKind::MOE_ROUTING,
                          DeepSeekV41KernelKind::SINKHORN,
                          DeepSeekV41KernelKind::SWA_SINK,
                          DeepSeekV41KernelKind::ENGRAM_GATHER,
                          DeepSeekV41KernelKind::ACT_QUANT}) {
    require(kinds.count(kind) == 1,
            std::string("kernel kind '") + toString(kind) + "' has no declared ABI");
  }
}

DeepSeekV41KernelCoverage
nativeKernelCoverage(const std::vector<DeepSeekV41KernelAbi>& abis,
                     const std::map<std::string, DeepSeekV41KernelKind>& opTypeToKind,
                     const std::vector<std::string>& observedOpTypes)
{
  nativeValidateKernelAbiTable(abis);
  std::set<DeepSeekV41KernelKind> declared;
  for (const auto& abi : abis)
    declared.insert(abi.kind);
  DeepSeekV41KernelCoverage coverage;
  std::set<DeepSeekV41KernelKind> covered;
  for (const auto& opType : observedOpTypes) {
    const auto mapping = opTypeToKind.find(opType);
    if (mapping == opTypeToKind.end() || declared.count(mapping->second) == 0) {
      coverage.uncoveredOpTypes.push_back(opType);
      continue;
    }
    covered.insert(mapping->second);
  }
  coverage.coveredKinds.assign(covered.begin(), covered.end());
  std::sort(coverage.coveredKinds.begin(), coverage.coveredKinds.end());
  return coverage;
}

} // namespace ndnsf::di::deepseek
