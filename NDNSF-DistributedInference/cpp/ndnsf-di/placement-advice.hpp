#ifndef NDNSF_DI_PLACEMENT_ADVICE_HPP
#define NDNSF_DI_PLACEMENT_ADVICE_HPP

#include "NativePlanning.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

enum class NativePlacementAdvisorMode { Off, Shadow, Online };

NativePlacementAdvisorMode
parsePlacementAdvisor(const std::string& mode);

struct NativePlacementAdviceResult
{
  std::string status = "UNAVAILABLE";
  std::optional<std::string> choice;
  NativeJson usage = nullptr;
  unsigned http = 0;
};

/** Local to a single application operation, serialized by its planning worker. */
struct NativePlacementAdviceState
{
  bool attempted = false;
  std::chrono::steady_clock::time_point deadline{};
  std::function<NativePlacementAdviceResult(const NativeJson&, const ExtensionControl&)> transport;
};

struct NativeAdviceTable
{
  NativeJson values;
  std::vector<std::size_t> indices;
};

NativeAdviceTable
makeAdviceTable(const std::vector<const NativeRolePlacementProposalV3*>& choices,
                std::uint64_t inputTokens, std::uint64_t outputTokens);

void
validateAdviceTable(const NativeJson& table);

NativePlacementAdviceResult
parseAdviceResponse(const NativeJson& table, const std::string& stream,
                    NativeJson* rejection = nullptr);

NativePlacementAdviceResult
requestPlacementAdvice(const NativeJson& table, NativePlacementAdviceState& state,
                       const ExtensionControl& control);

std::string
adviceDirectory(const std::string& configDigest);

} // namespace ndnsf::di

#endif // NDNSF_DI_PLACEMENT_ADVICE_HPP
