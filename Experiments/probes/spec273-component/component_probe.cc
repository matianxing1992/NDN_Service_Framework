// Spec 273 T13/T20c component probe on the real 11.86 GB DeepSeek-V4.1 1017
// cut1 component asset.
//
//   --plan  : list the real initializer material, plan C11 parts and verify the
//             partition exactly covers the component bytes.
//   --slice : materialize two per-rank ONNX graphs for one real external-data
//             initializer and verify the rank slices concatenate to the source.
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernel-coverage.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernel-admission.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-rank-artifact.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-partition.hpp"

#include <onnx/onnx_pb.h>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace {

std::uint64_t
elementBytes(int dataType)
{
  switch (dataType) {
    case onnx::TensorProto::FLOAT:
    case onnx::TensorProto::INT32:
      return 4;
    case onnx::TensorProto::FLOAT16:
    case onnx::TensorProto::BFLOAT16:
    case onnx::TensorProto::INT16:
      return 2;
    case onnx::TensorProto::DOUBLE:
    case onnx::TensorProto::INT64:
      return 8;
    case onnx::TensorProto::FLOAT8E4M3FN:
    case onnx::TensorProto::FLOAT8E4M3FNUZ:
    case onnx::TensorProto::FLOAT8E5M2:
    case onnx::TensorProto::INT8:
    case onnx::TensorProto::UINT8:
    case onnx::TensorProto::BOOL:
      return 1;
    default:
      throw std::runtime_error("unsupported initializer dtype " + std::to_string(dataType));
  }
}

std::uint64_t
tensorBytes(const onnx::TensorProto& tensor)
{
  std::uint64_t elements = 1;
  for (const auto dimension : tensor.dims()) {
    if (dimension < 0)
      throw std::runtime_error("initializer " + tensor.name() + " has a negative dim");
    if (dimension == 0)
      return 0;  // empty tensor carries no material
    elements *= static_cast<std::uint64_t>(dimension);
  }
  return elements * elementBytes(tensor.data_type());
}

struct ExternalRange
{
  std::uint64_t offset = 0;
  std::uint64_t length = 0;
};

ExternalRange
externalRange(const onnx::TensorProto& tensor)
{
  ExternalRange range;
  for (const auto& entry : tensor.external_data()) {
    if (entry.key() == "offset") range.offset = std::stoull(entry.value());
    if (entry.key() == "length") range.length = std::stoull(entry.value());
  }
  return range;
}

std::vector<std::uint8_t>
readFile(const std::string& path)
{
  std::ifstream stream(path, std::ios::binary);
  if (!stream) throw std::runtime_error("cannot open " + path);
  stream.seekg(0, std::ios::end);
  const auto size = static_cast<std::size_t>(stream.tellg());
  stream.seekg(0, std::ios::beg);
  std::vector<std::uint8_t> bytes(size);
  stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
  return bytes;
}

onnx::ModelProto
readModel(const std::string& path)
{
  const auto wire = readFile(path);
  onnx::ModelProto model;
  if (!model.ParseFromArray(wire.data(), static_cast<int>(wire.size())))
    throw std::runtime_error("cannot parse " + path);
  return model;
}

int
plan(const std::string& graphPath, std::uint64_t minimumParts, std::uint64_t maxPartBytes)
{
  const auto model = readModel(graphPath);
  std::vector<std::uint64_t> objectBytes;
  std::uint64_t total = 0;
  std::uint64_t largest = 0;
  std::size_t externalObjects = 0;
  for (const auto& initializer : model.graph().initializer()) {
    const auto bytes = tensorBytes(initializer);
    if (bytes == 0)
      continue;
    if (initializer.data_location() == onnx::TensorProto::EXTERNAL) {
      const auto range = externalRange(initializer);
      if (range.length != bytes)
        throw std::runtime_error("external length differs from shape for " +
                                 initializer.name());
      ++externalObjects;
    }
    // One stored object is limited to 1 GiB, so materialize bounded payload
    // chunks for the publication plan (object identity is the payload chunk).
    constexpr std::uint64_t CHUNK = 512ULL << 20;
    for (std::uint64_t offset = 0; offset < bytes; offset += CHUNK) {
      const auto size = std::min(CHUNK, bytes - offset);
      objectBytes.push_back(size);
      total += size;
      largest = std::max(largest, size);
    }
  }
  const auto plan = ndnsf::di::nativePlanStoredModelPartitionByObjects(
    objectBytes, maxPartBytes, minimumParts);
  const auto planned = std::accumulate(plan.partBytes.begin(), plan.partBytes.end(),
                                       std::uint64_t{0});
  if (planned != total)
    throw std::runtime_error("partition does not cover the component bytes");
  std::cout << "{\"schema\":\"ndnsf-spec273-component-plan/1\",\"initializers\":"
            << objectBytes.size() << ",\"externalInitializers\":" << externalObjects
            << ",\"materialBytes\":" << total << ",\"largestObjectBytes\":" << largest
            << ",\"minimumParts\":" << minimumParts << ",\"maxPartBytes\":" << maxPartBytes
            << ",\"parts\":" << plan.partBytes.size() << ",\"plannedBytes\":" << planned
            << ",\"partBytes\":[";
  for (std::size_t index = 0; index < plan.partBytes.size(); ++index) {
    if (index) std::cout << ',';
    std::cout << plan.partBytes[index];
  }
  std::cout << "]}\n";
  return 0;
}

int
slice(const std::string& graphPath, const std::string& dataPath, std::uint64_t degree)
{
  const auto model = readModel(graphPath);
  const auto data = readFile(dataPath);
  const onnx::TensorProto* selected = nullptr;
  std::uint64_t selectedBytes = 0;
  for (const auto& initializer : model.graph().initializer()) {
    if (initializer.data_location() != onnx::TensorProto::EXTERNAL ||
        initializer.dims_size() < 2)
      continue;
    const auto bytes = tensorBytes(initializer);
    if (bytes < (1ULL << 20) || bytes > (256ULL << 20))
      continue;
    if (bytes > selectedBytes) {
      selected = &initializer;
      selectedBytes = bytes;
    }
  }
  if (selected == nullptr)
    throw std::runtime_error("no suitable external initializer for the slice probe");
  const auto range = externalRange(*selected);
  if (range.offset + range.length > data.size())
    throw std::runtime_error("external range is outside the data file");
  const auto loader = [&data] (const std::string&) { return data; };

  std::uint64_t pieces = 0;
  std::vector<std::uint8_t> concatenated;
  for (std::uint64_t rank = 0; rank < degree; ++rank) {
    ndnsf::di::deepseek::DeepSeekV41RankInitializerSlice slice;
    slice.name = selected->name();
    slice.dimension = 0;
    slice.extent = static_cast<std::uint64_t>(selected->dims(0)) / degree;
    slice.offset = rank * slice.extent;
    const auto derived = ndnsf::di::deepseek::nativeMaterializeRankOnnx(
      [&] {
        std::string wire;
        model.SerializeToString(&wire);
        return std::vector<std::uint8_t>(wire.begin(), wire.end());
      }(), {slice}, loader);
    onnx::ModelProto derivedModel;
    if (!derivedModel.ParseFromArray(derived.data(), static_cast<int>(derived.size())))
      throw std::runtime_error("derived rank graph cannot be parsed");
    const onnx::TensorProto* derivedTensor = nullptr;
    for (const auto& initializer : derivedModel.graph().initializer())
      if (initializer.name() == selected->name()) derivedTensor = &initializer;
    if (derivedTensor == nullptr)
      throw std::runtime_error("derived graph lost the selected initializer");
    if (derivedTensor->dims(0) != static_cast<std::int64_t>(slice.extent))
      throw std::runtime_error("derived rank tensor has the wrong row count");
    const auto expectedBytes = tensorBytes(*derivedTensor);
    if (derivedTensor->raw_data().size() != expectedBytes)
      throw std::runtime_error("derived rank tensor bytes differ from its shape");
    concatenated.insert(concatenated.end(), derivedTensor->raw_data().begin(),
                        derivedTensor->raw_data().end());
    pieces += expectedBytes;
  }
  if (pieces != selectedBytes)
    throw std::runtime_error("rank slices do not sum to the selected tensor");
  const auto* source = data.data() + range.offset;
  if (!std::equal(concatenated.begin(), concatenated.end(), source))
    throw std::runtime_error("concatenated rank slices differ from the source tensor");
  std::cout << "{\"schema\":\"ndnsf-spec273-component-slice/1\",\"tensor\":\""
            << selected->name() << "\",\"degree\":" << degree
            << ",\"rows\":" << selected->dims(0)
            << ",\"bytes\":" << selectedBytes << ",\"rankBytes\":" << (pieces / degree)
            << ",\"concatenatedMatchesSource\":true}\n";
  return 0;
}

} // namespace

int
coverage(const std::string& graphPath)
{
  namespace ds = ndnsf::di::deepseek;
  const auto model = readModel(graphPath);
  std::map<std::string, std::uint64_t> standardOps;
  std::map<std::string, std::uint64_t> customOps;
  for (const auto& node : model.graph().node()) {
    const auto key = node.domain().empty() ? node.op_type() : node.domain() + "::" + node.op_type();
    if (node.domain().empty()) ++standardOps[key]; else ++customOps[key];
  }
  std::vector<ds::DeepSeekV41KernelAbi> abis;
  for (const auto kind : {ds::DeepSeekV41KernelKind::FP8_GEMM,
                          ds::DeepSeekV41KernelKind::FP4_GEMM,
                          ds::DeepSeekV41KernelKind::MOE_EXPERTS,
                          ds::DeepSeekV41KernelKind::MOE_ROUTING,
                          ds::DeepSeekV41KernelKind::SINKHORN,
                          ds::DeepSeekV41KernelKind::SWA_SINK,
                          ds::DeepSeekV41KernelKind::ENGRAM_GATHER,
                          ds::DeepSeekV41KernelKind::ACT_QUANT}) {
    ds::DeepSeekV41KernelAbi abi;
    abi.kind = kind;
    abi.kernelId = std::string("probe.") + ds::toString(kind);
    abi.opType = std::string("ndnsf.ds::") + ds::toString(kind);
    abi.version = 1;
    abi.weightQuant = "fp8-e4m3x32-ue8m0";
    abi.actQuant = "bf16";
    abi.blockScale = "ue8m0";
    abi.layout = "row-major";
    abi.sourceRevision = "spec273-coverage-probe";
    abis.push_back(std::move(abi));
  }
  ds::NativeKernelCoverageRequest request;
  for (const auto& [op, count] : standardOps)
    for (std::uint64_t index = 0; index < count; ++index) request.nodeOpTypes.push_back(op);
  for (const auto& [op, count] : customOps)
    for (std::uint64_t index = 0; index < count; ++index) request.nodeOpTypes.push_back(op);
  request.kernelAbi = abis;
  // Declared builtin set for the standard ONNX ops observed in this graph. This
  // is an explicit assumption, not a measured CUDA EP coverage list.
  for (const auto& [op, count] : standardOps) request.builtinOps.push_back(op);
  const auto audit = ds::nativeAuditKernelCoverage(request);
  std::cout << "{\"schema\":\"ndnsf-spec273-kernel-coverage/1\",\"nodes\":"
            << audit.nodeCount << ",\"standardOps\":{";
  bool first = true;
  for (const auto& [op, count] : standardOps) {
    if (!first) std::cout << ',';
    first = false;
    std::cout << "\"" << op << "\":" << count;
  }
  std::cout << "},\"customOps\":{";
  first = true;
  for (const auto& [op, count] : customOps) {
    if (!first) std::cout << ',';
    first = false;
    std::cout << "\"" << op << "\":" << count;
  }
  std::cout << "},\"cudaBuiltinNodes\":";
  std::uint64_t builtinNodes = 0;
  for (const auto& item : audit.cudaBuiltinCounts) builtinNodes += item.second;
  std::cout << builtinNodes << ",\"customOpNodes\":";
  std::uint64_t customNodes = 0;
  for (const auto& item : audit.customOpCounts) customNodes += item.second;
  std::cout << customNodes << ",\"exceptionNodes\":" << audit.exceptionNodeCount
            << ",\"uncoveredNodes\":" << audit.uncoveredOps.size() << "}\n";
  return 0;
}

int
main(int argc, char** argv)
{
  try {
    if (argc < 3) {
      std::cerr << "usage: " << argv[0] << " --plan graph.onnx [minParts maxPartBytes] |"
                << " --slice graph.onnx data.bin [degree] | --coverage graph.onnx\n";
      return 2;
    }
    const std::string mode = argv[1];
    if (mode == "--coverage") {
      return coverage(argv[2]);
    }
    if (mode == "--plan") {
      const auto minimumParts = argc > 3 ? std::stoull(argv[3]) : 6;
      const auto maxPartBytes = argc > 4 ? std::stoull(argv[4]) : (96ULL << 30);
      return plan(argv[2], minimumParts, maxPartBytes);
    }
    if (mode == "--slice") {
      if (argc < 4) return 2;
      const auto degree = argc > 4 ? std::stoull(argv[4]) : 2;
      return slice(argv[2], argv[3], degree);
    }
    return 2;
  }
  catch (const std::exception& error) {
    std::cerr << "PROBE_FAILED " << error.what() << "\n";
    return 1;
  }
}
