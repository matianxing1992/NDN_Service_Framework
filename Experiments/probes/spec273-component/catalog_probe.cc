#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-filesystem-artifacts.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernels.hpp"

#include <chrono>
#include <fstream>
#include <utility>
#include <iostream>

using namespace ndnsf::di;

static std::vector<std::uint8_t> readFile(const std::string& path) {
  std::ifstream stream(path, std::ios::binary);
  stream.seekg(0, std::ios::end);
  const auto size = static_cast<std::size_t>(stream.tellg());
  stream.seekg(0, std::ios::beg);
  std::vector<std::uint8_t> bytes(size);
  stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
  return bytes;
}

static deepseek::DeepSeekV41KernelAbi makeAbi(deepseek::DeepSeekV41KernelKind kind,
                                         const std::string& op) {
  deepseek::DeepSeekV41KernelAbi value;
  value.kind = kind;
  value.kernelId = op;
  value.opType = "ndnsf.deepseek::" + op;
  value.version = 1;
  value.weightQuant = "fp8-e4m3x32-ue8m0";
  value.actQuant = "fp8-e4m3x32-ue8m0";
  value.blockScale = "32x32";
  value.layout = "row-major";
  value.sourceRevision = "spec273-probe";
  return value;
}

int main(int argc, char** argv) {
  try {
    if (argc < 3) return 2;
    auto catalogText = readFile(argv[1]);
    auto value = nativeParseJson(std::string(catalogText.begin(), catalogText.end()));
    if (argc > 3 && std::string(argv[3]) == "quantized") {
      // The portable ABI is bound independently of the descriptor subtype; keep
      // the real fp32 descriptor/recipe untouched and only add kernel_abi.
      std::vector<deepseek::DeepSeekV41KernelAbi> abis;
      for (const auto& item : std::vector<std::pair<deepseek::DeepSeekV41KernelKind,
                                                     std::string>>{
             {deepseek::DeepSeekV41KernelKind::FP8_GEMM, "FP8Gemm"},
             {deepseek::DeepSeekV41KernelKind::FP4_GEMM, "FP4Gemm"},
             {deepseek::DeepSeekV41KernelKind::MOE_EXPERTS, "MoeExperts"},
             {deepseek::DeepSeekV41KernelKind::MOE_ROUTING, "MoeRouting"},
             {deepseek::DeepSeekV41KernelKind::SINKHORN, "Sinkhorn"},
             {deepseek::DeepSeekV41KernelKind::SWA_SINK, "SwaSink"},
             {deepseek::DeepSeekV41KernelKind::ENGRAM_GATHER, "EngramGather"},
             {deepseek::DeepSeekV41KernelKind::ACT_QUANT, "ActQuant"}})
        abis.push_back(makeAbi(item.first, item.second));
      value["kernel_abi"] = nativeParseJson(
        deepseek::nativeKernelAbiTableJson(abis));
    }
    value["source"]["initializer_digest"] =
      std::string("sha256:9c9fbd3e42af9d3cb6fa50a096a46a9c04fdb085a162e2a3031f45ce5b8f639d");
    value["source"]["initializer_bytes"] = static_cast<std::uint64_t>(11862540288ULL);
    const auto mutated = nativeCanonicalJson(value);
    const auto control = NativeAssemblyControl{
      std::chrono::steady_clock::now() + std::chrono::seconds(1800),
      [] {}, 20ULL << 30, 20ULL << 30};
    RepositorySourceRequest request;
    request.modelKey = "default";
    request.catalogConfigurationJson = mutated;
    request.maxSourceBytes = 20ULL << 30;
    request.deadline = control.deadline;
    request.baseDirectory = std::filesystem::path(argv[2]);
    NativeFilesystemSourceProvider provider{std::filesystem::path(argv[2])};
    auto source = provider.load(request, [] (const RepositorySourceRequest&) {
      return NativeCanonicalSource{};
    });
    const auto catalog = NativeRequestCatalog::load(mutated, std::move(source), control);
    std::cout << "LOADED kernelAbi=" << (catalog.kernelAbi ? catalog.kernelAbi->size() : 0)
              << " candidates=" << (catalog.planningCache ? catalog.planningCache->candidates.size() : 0)
              << "\n";
    if (catalog.planningCache && !catalog.planningCache->candidates.empty()) {
      const auto& prepared = catalog.planningCache->candidates.front();
      const auto withDomains = prepared.candidate.computedDigest();
      auto withoutDomainsCandidate = prepared.candidate;
      withoutDomainsCandidate.customOpDomains.clear();
      const auto withoutDomains = withoutDomainsCandidate.computedDigest();
      std::cout << "CANDIDATE_DIGEST with=" << withDomains
                << " without=" << withoutDomains
                << " bound=" << (withDomains != withoutDomains ? "true" : "false") << "\n";
      std::cout << "CANDIDATE_DOMAINS=" << prepared.candidate.customOpDomains.size();
      for (const auto& domain : prepared.candidate.customOpDomains)
        std::cout << " " << domain;
      std::cout << "\nROLE_DOMAINS";
      for (const auto& role : prepared.roles) {
        std::cout << " [" << role.selectedRole;
        for (const auto& domain : role.customOpDomains) std::cout << " " << domain;
        std::cout << "]";
      }
      std::cout << "\n";
      const auto* roles = catalog.planningCache->preparedRoleJson(0);
      if (roles) {
        std::cout << "ROLE " << roles->dump() << "\n";
        try {
          const auto role = nativeSelectionRoleV3FromJson(roles->dump(), "probe");
          std::cout << "DOMAINS";
          for (const auto& domain : role.customOpDomains) std::cout << " " << domain;
          std::cout << "\n";
        } catch (const std::exception& error) {
          std::cout << "ROLE_DECODE_FAILED " << error.what() << "\n";
        }
      }
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "CATALOG_PROBE_FAILED " << error.what() << "\n";
    return 1;
  }
}
