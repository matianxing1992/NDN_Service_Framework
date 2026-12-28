// Spec189 C++ full-path oracle.
//
// The MiniNDN runner owns process and topology orchestration.  This executable
// owns the product assertion: it reads the immutable logs emitted by the real
// requester and Providers, checks the authenticated post-Selection stage
// sequence, and rejects a generic requester timeout as a successful result.

#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeTokenizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionEvidence.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeConversationWire.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGenerationLimits.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "ndnsf-distributed-repo/FilesystemRepoStoreBackend.hpp"
#include "ndnsf-distributed-repo/RepoCore.hpp"
#include "ndnsf-distributed-repo/RepoProtocol.hpp"
#include "Spec189MaterialFetchOracle.hpp"
#include "Spec189ProviderStageOracle.hpp"
#include "deployment-evidence-oracle.hpp"
#include "spec220-onnx-reference-oracle.hpp"

#include <ndn-cxx/util/scope.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace spec189::oracle;
using ndnsf::di::NativeJson;
using ndnsf::di::oracle::readPrivateJson;
using ndnsf::di::oracle::matchesHost;
using ndnsf::di::oracle::validateDeploymentGroups;
using ndnsf::di::oracle::validateAllocation;
using ndnsf::di::oracle::validateGpuAdmission;
using namespace ndnsf_distributed_repo;

[[noreturn]] void chainFailure(const std::string& reason)
{
  throw std::runtime_error("SPEC189_CPP_ORACLE_FAIL boundary=CONVERSATION reason=" + reason);
}

std::string roundJson(const std::string& stem, unsigned round)
{
  return stem + (round == 0 ? "" : "-" + std::to_string(round)) + ".json";
}

NativeJson readJson(const std::filesystem::path& path)
{
  if (!std::filesystem::is_regular_file(path)) chainFailure("missing-round-file");
  return ndnsf::di::nativeParseJson(readFile(path));
}

// Strict marker fields only for new round-routing evidence. The historical
// single-round parsers retain their existing contracts.
std::map<std::string, std::string> markerFields(const std::string& record,
                                              const std::string& marker)
{
  std::map<std::string, std::string> fields;
  std::istringstream input(record.substr(record.find(marker) + marker.size()));
  std::string token;
  while (input >> token) {
    const auto eq = token.find('=');
    if (eq == std::string::npos || eq == 0 ||
        !fields.emplace(token.substr(0, eq), token.substr(eq + 1)).second)
      chainFailure("ambiguous-marker-fields");
  }
  return fields;
}

std::uint64_t nonnegativeInteger(const NativeJson& value)
{
  if (!value.is_number_integer() ||
      (value.is_number_unsigned() ? value.get<std::uint64_t>() > INT64_MAX
                                 : value.get<std::int64_t>() < 0))
    chainFailure("invalid-integer");
  return value.get<std::uint64_t>();
}

std::size_t tokenCount(const NativeJson& value)
{
  if (!value.is_array() || value.empty()) chainFailure("invalid-input-tokens");
  for (const auto& token : value) nonnegativeInteger(token);
  return value.size();
}

// Reuse the unchanged shared file-based stage/material gates on request-scoped
// evidence. Never alter the run directory. Temporary views retain line order,
// include conflicting identities of the SAME request, and are RAII-cleaned.
struct RoundEvidence {
  std::filesystem::path root;
  RoundEvidence()
  {
    auto pattern = (std::filesystem::temp_directory_path() / "spec189-round-oracle-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const auto created = ::mkdtemp(name.data());
    if (!created) chainFailure("temporary-evidence-unavailable");
    root = created;
  }
  ~RoundEvidence() { std::error_code error; std::filesystem::remove_all(root, error); }
  RoundEvidence(const RoundEvidence&) = delete;
  RoundEvidence& operator=(const RoundEvidence&) = delete;
  void write(const std::string& name, const std::string& text) const
  {
    std::ofstream output(root / name);
    output << text;
    output.close();
    if (!output) chainFailure("temporary-evidence-write-failed");
  }
};

std::string scopeProvider(const std::string& text, const std::string& request)
{
  std::istringstream input(text);
  std::string line, scoped;
  while (std::getline(input, line)) {
    const bool complete = !input.eof();
    for (const auto* marker : {"NDNSF_DI_NATIVE_SELECTION_ACCEPTED", "NDNSF_DI_GRANT_VERIFIED",
           "NDNSF_DI_PROVIDER_STAGE", "NDNSF_DI_PROVIDER_MATERIAL_FETCH",
           "NDNSF_DI_PROVIDER_PREPARATION", "NDNSF_DI_CONVERSATION_KV_RESTORED"}) {
      if (line.find(marker) == std::string::npos) continue;
      if (!complete) chainFailure("partial-provider-record");
      const auto fields = markerFields(line, marker);
      const auto id = fields.find("requestId");
      if (id == fields.end() || id->second.empty()) chainFailure("provider-request-missing");
      if (id->second == request) scoped += line + '\n';
      break;
    }
  }
  return scoped;
}

std::vector<std::string>
recordsContaining(const std::string& text, const std::string& needle)
{
  std::vector<std::string> result;
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line)) {
    if (line.find(needle) != std::string::npos)
      result.push_back(std::move(line));
  }
  return result;
}

std::size_t
lineContaining(const std::string& text, const std::string& needle)
{
  std::istringstream lines(text);
  std::string line;
  std::size_t lineNumber = 0;
  while (std::getline(lines, line)) {
    ++lineNumber;
    if (line.find(needle) != std::string::npos) {
      return lineNumber;
    }
  }
  return 0;
}

std::string
recordContaining(const std::string& text, const std::string& needle)
{
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line)) {
    if (line.find(needle) != std::string::npos) {
      return line;
    }
  }
  return {};
}

PlacementObservation
validatePlacementProvider(const std::filesystem::path& path,
                          const std::string& expectedProvider)
{
  const auto text = readFile(path);
  const auto selectionLine = lineContaining(
    text, "NDNSF_DI_NATIVE_SELECTION_ACCEPTED");
  if (selectionLine == 0) {
    throw std::runtime_error("SPEC189_CPP_ORACLE_FAIL boundary=SELECTION log=" +
                             path.string());
  }
  const auto selectionRecord = recordContaining(
    text, "NDNSF_DI_NATIVE_SELECTION_ACCEPTED");
  Marker selection;
  selection.stage = "SELECTION";
  selection.requestId = field(selectionRecord, "requestId");
  selection.attemptEpoch = field(selectionRecord, "attemptEpoch");
  selection.provider = field(selectionRecord, "provider");
  selection.role = field(selectionRecord, "role");
  selection.planDigest = field(selectionRecord, "planDigest");
  selection.manifestDigest = field(selectionRecord, "manifestDigest");
  selection.graphDigest = field(selectionRecord, "graphDigest");
  selection.initializerDigest = field(selectionRecord, "initializerDigest");
  selection.artifactDigest = field(selectionRecord, "artifactDigest");
  selection.layerBegin = field(selectionRecord, "layerBegin");
  selection.layerEnd = field(selectionRecord, "layerEnd");
  selection.line = selectionLine;
  for (const auto* value : {&selection.requestId, &selection.attemptEpoch,
                            &selection.provider, &selection.role,
                            &selection.planDigest, &selection.manifestDigest,
                            &selection.graphDigest, &selection.initializerDigest,
                            &selection.artifactDigest, &selection.layerBegin,
                            &selection.layerEnd}) {
    if (value->empty()) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=SELECTION reason=missing-binding log=" +
        path.string());
    }
  }
  if (selection.provider != expectedProvider) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=SELECTION reason=provider-mismatch log=" +
      path.string());
  }
  std::uint64_t layerBegin = 0;
  std::uint64_t layerEnd = 0;
  try {
    layerBegin = std::stoull(selection.layerBegin);
    layerEnd = std::stoull(selection.layerEnd);
  }
  catch (const std::exception&) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=SELECTION reason=invalid-range log=" +
      path.string());
  }
  if (layerEnd <= layerBegin) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=SELECTION reason=empty-range log=" +
      path.string());
  }

  const auto observed = markers(text);
  const std::vector<std::string> forbiddenBeforeSelection{
    "EXECUTION_ENTERED", "DEPENDENCY_FETCH", "ASSEMBLY_STARTED",
    "RUNNER_READY", "EXECUTION_COMPLETED", "TERMINAL"};
  for (const auto& marker : observed) {
    if (marker.line >= selectionLine)
      break;
    if (std::find(forbiddenBeforeSelection.begin(), forbiddenBeforeSelection.end(),
                  marker.stage) != forbiddenBeforeSelection.end()) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=PRE_SELECTION_SIDE_EFFECT reason=" +
        marker.stage + " log=" + path.string());
    }
  }
  const auto grantRecords = recordsContaining(text, "NDNSF_DI_GRANT_VERIFIED");
  std::size_t grantLine = 0;
  for (const auto& record : grantRecords) {
    const auto candidateLine = lineContaining(text, record);
    if (candidateLine <= selectionLine ||
        field(record, "requestId") != selection.requestId ||
        field(record, "provider") != selection.provider ||
        field(record, "planDigest") != selection.planDigest ||
        field(record, "attemptEpoch") != selection.attemptEpoch)
      continue;
    grantLine = candidateLine;
    break;
  }
  if (grantLine == 0) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=GRANT_VERIFIED reason=missing-or-before-selection log=" +
      path.string());
  }
  return {std::move(selection), selectionLine, grantLine};
}

void
validateProvider(const std::filesystem::path& path,
                 const std::string& expectedProvider,
                 std::string& requestId,
                 std::string& planDigest,
                 bool& terminalSeen)
{
  const auto placement = validatePlacementProvider(path, expectedProvider);
  const auto& selection = placement.selection;
  if ((!requestId.empty() && requestId != selection.requestId) ||
      (!planDigest.empty() && planDigest != selection.planDigest)) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=IDENTITY reason=cross-provider-mismatch");
  }
  const bool terminal = validateProviderStages(
    markers(readFile(path)), placement, expectedProvider);
  // Spec189 freezes the Qwen3-0.6B candidate at 28 layers. Only its last
  // selected range can provide the terminal model response.
  if (selection.layerEnd == "28" && !terminal) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=TERMINAL reason=tail-terminal-missing");
  }
  if (selection.layerEnd != "28" && terminal) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=TERMINAL reason=non-tail-terminal");
  }
  requestId = selection.requestId;
  planDigest = selection.planDigest;
  terminalSeen = terminalSeen || terminal;
}

void validatePlacementOnly(const std::filesystem::path& root, bool cacheCompatibility,
                           bool emitPass);
NativeJson validateMultiTokenOutput(const std::filesystem::path& root, unsigned round = 0,
                                    bool requireMultiToken = true,
                                    const NativeJson* requesterStatistics = nullptr);

void
validateRevocationFailure(const std::filesystem::path& root)
{
  // Reuse the normal production-path checks for the successful first round;
  // this mode adds the C++ assertion for the expected post-revocation stop.
  const auto firstRequester = readFile(root / "requester-0.log");
  const auto firstSuccesses = recordsContaining(firstRequester, "NATIVE_REQUEST_SUCCEEDED");
  const auto firstCommits = recordsContaining(
    firstRequester, "NDNSF_DI_NATIVE_SELECTION_COMMITTED");
  if (firstSuccesses.size() != 1 || firstCommits.size() != 1) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=FIRST_ROUND_IDENTITY reason=success-or-commit-missing-or-duplicate");
  }
  const auto firstSuccess = firstSuccesses.front();
  const auto firstCommit = firstCommits.front();
  const auto firstRequestId = field(firstSuccess, "request");
  const auto firstPlanDigest = field(firstSuccess, "plan");
  const auto firstCommitRequestId = field(firstCommit, "requestId");
  const auto firstCommitPlanDigest = field(firstCommit, "planDigest");
  const auto firstAttemptEpoch = field(firstCommit, "attemptEpoch");
  if (firstRequestId.empty() || firstPlanDigest.empty() ||
      firstCommitRequestId != firstRequestId || firstCommitPlanDigest != firstPlanDigest ||
      firstAttemptEpoch.empty()) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=FIRST_ROUND_IDENTITY reason=success-commit-mismatch");
  }
  validatePlacementOnly(root, false, false);
  const auto generationText = readFile(root / "controller.log");
  const auto applied = recordsContaining(
    generationText, "NDNSF_REVOCATION_APPLIED success=1");
  const auto triggered = recordsContaining(
    generationText, "NDNSF_REVOCATION_TRIGGERED");
  if (applied.size() != 1 || triggered.size() != 1) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=REVOCATION reason=controller-marker-missing-or-duplicate");
  }
  const auto appliedLine = lineContaining(generationText, applied.front());
  const auto triggeredLine = lineContaining(generationText, triggered.front());
  const auto generation = field(applied.front(), "generation");
  const auto epoch = field(applied.front(), "epoch");
  const auto isPositiveInteger = [](const std::string& value) {
    return !value.empty() && value.find_first_not_of("0123456789") == std::string::npos &&
      std::stoull(value) > 0;
  };
  if (appliedLine == 0 || triggeredLine == 0 || appliedLine >= triggeredLine ||
      !isPositiveInteger(generation) || !isPositiveInteger(epoch)) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=REVOCATION reason=controller-marker-order-or-version-invalid");
  }

  const auto continuation = readFile(root / "requester-revoked.log");
  const auto preparationFailures = recordsContaining(
    continuation,
    "NATIVE_REQUEST_STAGE_FAILED code=PREPARATION_FAILED boundary=preparation");
  if (preparationFailures.size() != 1 ||
      continuation.find("PROTECTED_CONTROLLER_VERSION_UNAVAILABLE") == std::string::npos ||
      continuation.find("NATIVE_REQUEST_SUCCEEDED") != std::string::npos) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=REVOCATION reason=continuation-not-fail-closed");
  }

  std::string requestId = firstRequestId;
  std::string planDigest = firstPlanDigest;
  bool terminalSeen = false;
  for (unsigned provider = 0; provider < 2; ++provider) {
    const auto path = root / ("provider-" + std::to_string(provider) + ".log");
    const auto text = readFile(path);
    if (recordsContaining(text, "NDNSF_DI_NATIVE_SELECTION_ACCEPTED").size() != 1 ||
        recordsContaining(text, "stage=ASSEMBLY_STARTED").size() != 1 ||
        recordsContaining(text, "stage=RUNNER_READY").size() != 1 ||
        recordsContaining(text, "stage=EXECUTION_COMPLETED").size() != 1) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=REVOCATION reason=provider-execution-after-revoke log=" +
        path.string());
    }
    validateProvider(path, "/example/ndnsf-qwen06b/provider-" + std::to_string(provider),
                     requestId, planDigest, terminalSeen);
  }
  if (!terminalSeen) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=REVOCATION reason=first-round-terminal-missing");
  }
  const auto generationResult = validateMultiTokenOutput(root, 0, true);
  auto pass = NativeJson::object();
  pass["scope"] = "t007-resident-revocation";
  pass["controllerGeneration"] = generation;
  pass["controllerEpoch"] = epoch;
  pass["requestId"] = requestId;
  pass["providers"] = 2;
  pass["continuationBoundary"] = "PREPARATION_FAILED";
  pass["generatedTokens"] = generationResult.at("generatedTokens");
  std::cout << "SPEC189_CPP_REVOCATION_FAIL_CLOSED_PASS "
            << ndnsf::di::nativeCanonicalJson(pass)
            << '\n';
}

void
validateCacheCompatibilityMode(const std::filesystem::path& root, unsigned round = 0)
{
  // Mode declarations must not contain ambiguous duplicate keys. This is
  // evidence of an explicitly selected diagnostic mode, not cache hash proof.
  const auto modeFields = [](const std::string& record, const std::string& marker) {
    std::map<std::string, std::string> values;
    std::istringstream tokens(record.substr(record.find(marker) + marker.size()));
    std::string token;
    while (tokens >> token) {
      const auto equal = token.find('=');
      if (equal == std::string::npos || equal == 0 ||
          !values.emplace(token.substr(0, equal), token.substr(equal + 1)).second)
        throw std::runtime_error("SPEC189_CPP_ORACLE_FAIL boundary=CACHE_MODE reason=ambiguous-mode-fields");
    }
    return values;
  };
  const auto requester = readFile(root / ("requester-" + std::to_string(round) + ".log"));
  const auto requests = recordsContaining(requester, "NDNSF_DI_CACHE_COMPATIBILITY_REQUESTER");
  if (requests.size() != 1)
    throw std::runtime_error("SPEC189_CPP_ORACLE_FAIL boundary=CACHE_MODE reason=requester-mode-missing-or-mixed");
  auto requestMode = modeFields(requests.front(), "NDNSF_DI_CACHE_COMPATIBILITY_REQUESTER");
  if (requestMode["enabled"] != "true" || requestMode["protectedPublication"] != "skipped")
    throw std::runtime_error("SPEC189_CPP_ORACLE_FAIL boundary=CACHE_MODE reason=requester-mode-missing-or-mixed");
  if (requester.find("NDNSF_DI_PROVIDER_MATERIAL_FETCH") != std::string::npos)
    throw std::runtime_error("SPEC189_CPP_ORACLE_FAIL boundary=CACHE_MODE reason=material-events-in-cache-mode");
  for (const auto* name : {"provider-0.log", "provider-1.log"}) {
    const auto text = readFile(root / name);
    const auto configs = recordsContaining(text, "NDNSF_DI_CACHE_COMPATIBILITY_CONFIG");
    if (configs.size() != 1)
      throw std::runtime_error("SPEC189_CPP_ORACLE_FAIL boundary=CACHE_MODE reason=provider-mode-missing-or-mixed");
    auto providerMode = modeFields(configs.front(), "NDNSF_DI_CACHE_COMPATIBILITY_CONFIG");
    if (providerMode["sourceDir"].empty() || providerMode["repoFetch"] != "skipped-after-selection")
      throw std::runtime_error("SPEC189_CPP_ORACLE_FAIL boundary=CACHE_MODE reason=provider-mode-missing-or-mixed");
    if (text.find("NDNSF_DI_PROVIDER_MATERIAL_FETCH") != std::string::npos)
      throw std::runtime_error("SPEC189_CPP_ORACLE_FAIL boundary=CACHE_MODE reason=material-events-in-cache-mode");
  }
}

void
validatePlacementOnly(const std::filesystem::path& root, bool cacheCompatibility = false,
                      bool emitPass = true)
{
  const auto requester = readFile(root / "requester-0.log");
  if (lineContaining(requester, "NDNSF_DI_NATIVE_SELECTION_COMMITTED") == 0) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=SELECTION_COMMIT reason=missing-core-selection");
  }
  const auto assignmentRecords = recordsContaining(
    requester, "NDNSF_COLLAB_ASSIGNMENT_SELECTED");
  if (assignmentRecords.size() < 2) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=ACK_SELECTION reason=two-provider-selection-missing");
  }
  const auto first = validatePlacementProvider(
    root / "provider-0.log", "/example/ndnsf-qwen06b/provider-0");
  const auto second = validatePlacementProvider(
    root / "provider-1.log", "/example/ndnsf-qwen06b/provider-1");
  const auto& left = first.selection;
  const auto& right = second.selection;
  if (left.requestId != right.requestId || left.attemptEpoch != right.attemptEpoch ||
      left.planDigest != right.planDigest || left.manifestDigest != right.manifestDigest ||
      left.graphDigest != right.graphDigest ||
      left.initializerDigest != right.initializerDigest ||
      left.provider == right.provider || left.role == right.role) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=SELECTION reason=two-provider-binding-mismatch");
  }
  const auto committedRecord = recordContaining(
    requester, "NDNSF_DI_NATIVE_SELECTION_COMMITTED");
  if (committedRecord.empty() ||
      field(committedRecord, "requestId") != left.requestId ||
      field(committedRecord, "attemptEpoch") != left.attemptEpoch ||
      field(committedRecord, "planDigest") != left.planDigest) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=SELECTION_COMMIT reason=identity-mismatch");
  }
  std::map<std::string, std::string> assignments;
  for (const auto& record : assignmentRecords) {
    if (field(record, "requestId") != left.requestId)
      continue;
    const auto provider = field(record, "providerName");
    if (provider != left.provider && provider != right.provider)
      continue;
    const auto role = field(record, "role");
    if (role.empty()) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=ACK_SELECTION reason=assignment-binding-fields-missing");
    }
    const auto [assignmentIt, inserted] = assignments.emplace(provider, role);
    if (!inserted && assignmentIt->second != role) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=ACK_SELECTION reason=assignment-role-conflict");
    }
  }
  if (assignments.size() != 2 || assignments[left.provider] != left.role ||
      assignments[right.provider] != right.role) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=ACK_SELECTION reason=assignment-binding-mismatch");
  }
  const auto leftBegin = std::stoull(left.layerBegin);
  const auto leftEnd = std::stoull(left.layerEnd);
  const auto rightBegin = std::stoull(right.layerBegin);
  const auto rightEnd = std::stoull(right.layerEnd);
  const auto& firstRange = leftBegin <= rightBegin ? left : right;
  const auto& secondRange = leftBegin <= rightBegin ? right : left;
  const auto firstBegin = std::stoull(firstRange.layerBegin);
  const auto firstEnd = std::stoull(firstRange.layerEnd);
  const auto secondBegin = std::stoull(secondRange.layerBegin);
  const auto secondEnd = std::stoull(secondRange.layerEnd);
  constexpr std::uint64_t expectedLayerCount = 28;
  if (firstBegin != 0 || firstEnd != secondBegin || secondEnd != expectedLayerCount) {
    throw std::runtime_error(
      "SPEC189_CPP_ORACLE_FAIL boundary=SELECTION reason=range-coverage-mismatch");
  }
  // Explicit diagnostic scope only: all placement/grant checks above remain,
  // but neither material qualification nor a placement PASS is claimed.
  if (cacheCompatibility) return;
  const auto validateProviderMaterial = [](const std::filesystem::path& path,
                                           const PlacementObservation& placement,
                                           const std::string& expectedProvider) {
    const auto text = readFile(path);
    // CACHE_LOOKUP_HIT is the historical material-cache marker. The native
    // provider now reports the complete cache contract with CACHE_ACQUIRE_DONE
    // so the oracle must accept both without requiring a redundant material
    // fetch. A modern acquire record takes precedence when both are present.
    const auto legacyHits = recordsContaining(text,
      "NDNSF_DI_PROVIDER_PREPARATION phase=CACHE_LOOKUP_HIT");
    const auto acquireHits = recordsContaining(text,
      "NDNSF_DI_PROVIDER_PREPARATION phase=CACHE_ACQUIRE_DONE");
    const auto misses = recordsContaining(text,
      "NDNSF_DI_PROVIDER_PREPARATION phase=CACHE_LOOKUP_MISS");
    const auto liveRunnerHits = recordsContaining(text,
      "NDNSF_DI_PROVIDER_PREPARATION phase=RUNNER_REUSE_HIT");
    const auto cacheAcquire = acquireHits.empty() ? std::string{} :
      field(acquireHits.front(), "detail");
    // A cold provider has a legitimate two-marker cache sequence: the
    // recipe lookup misses, then the material fetch/assembly completes and
    // publishes an assembled-built result. That is not an ambiguous cache
    // outcome; it is the required cold path before runner publication.
    const bool coldAssembly = acquireHits.size() == 1 && misses.size() == 1 &&
      cacheAcquire == "assembled-built";
    if (liveRunnerHits.size() > 1 || acquireHits.size() > 1 ||
        legacyHits.size() > 1 || misses.size() > 1 ||
        (!liveRunnerHits.empty() &&
         (!acquireHits.empty() || !legacyHits.empty() || !misses.empty())) ||
        (!acquireHits.empty() && !misses.empty() && !coldAssembly) ||
        (acquireHits.empty() && !legacyHits.empty() && !misses.empty())) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=CACHE_LOOKUP reason=ambiguous-cache-result log=" +
        path.string());
    }
    if (!liveRunnerHits.empty()) {
      const auto& hit = liveRunnerHits.front();
      if (field(hit, "requestId") != placement.selection.requestId ||
          field(hit, "provider") != expectedProvider ||
          field(hit, "role") != placement.selection.role ||
          field(hit, "detail") != "live-runner") {
        throw std::runtime_error(
          "SPEC189_CPP_ORACLE_FAIL boundary=CACHE_LOOKUP reason=live-runner-identity-mismatch log=" +
          path.string());
      }
      if (text.find("NDNSF_DI_PROVIDER_MATERIAL_FETCH") != std::string::npos) {
        throw std::runtime_error(
          "SPEC189_CPP_ORACLE_FAIL boundary=CACHE_LOOKUP reason=material-events-on-live-runner-hit log=" +
          path.string());
      }
      // A live runner hit is stronger than an assembled/template hit: model
      // material, plaintext staging, ORT session and runner construction were
      // all completed by the prior turn. Only the current authorization and
      // execution path remain observable before inference.
      return MaterialFetchObservation{};
    }
    if (coldAssembly) {
      const auto& built = acquireHits.front();
      if (field(built, "requestId") != placement.selection.requestId ||
          field(built, "provider") != expectedProvider ||
          field(built, "role") != placement.selection.role) {
        throw std::runtime_error(
          "SPEC189_CPP_ORACLE_FAIL boundary=CACHE_LOOKUP reason=identity-mismatch log=" +
          path.string());
      }
      return validateMaterialFetches(path, placement, expectedProvider);
    }
    if (acquireHits.empty() && legacyHits.empty()) {
      return validateMaterialFetches(path, placement, expectedProvider);
    }
    const auto cacheHit = acquireHits.empty() ? legacyHits.front() : acquireHits.front();
    const auto detail = field(cacheHit, "detail");
    if (field(cacheHit, "requestId") != placement.selection.requestId ||
        field(cacheHit, "provider") != expectedProvider ||
        field(cacheHit, "role") != placement.selection.role || detail.empty() ||
        (!acquireHits.empty() && detail != "assembled-disk-hit" && detail != "template-hit")) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=CACHE_LOOKUP reason=identity-mismatch log=" +
        path.string());
    }
    const auto rebinds = recordsContaining(text,
      "NDNSF_DI_PROVIDER_PREPARATION phase=CACHE_TEMPLATE_REBIND");
    if (rebinds.size() > 1 ||
        (!rebinds.empty() && (detail != "template-hit" ||
          field(rebinds.front(), "requestId") != placement.selection.requestId ||
          field(rebinds.front(), "provider") != expectedProvider ||
          field(rebinds.front(), "role") != placement.selection.role ||
          field(rebinds.front(), "detail") != "current-grant-ciphertext"))) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=CACHE_LOOKUP reason=template-rebind-mismatch log=" +
        path.string());
    }
    if (text.find("NDNSF_DI_PROVIDER_MATERIAL_FETCH") != std::string::npos) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=CACHE_LOOKUP reason=material-events-on-cache-hit log=" +
        path.string());
    }
    return MaterialFetchObservation{};
  };
  const auto leftFetches = validateProviderMaterial(
    root / "provider-0.log", first, left.provider);
  const auto rightFetches = validateProviderMaterial(
    root / "provider-1.log", second, right.provider);
  if (emitPass) std::cout << "SPEC189_CPP_PLACEMENT_PASS "
            << ndnsf::di::nativeCanonicalJson(ndnsf::di::NativeJson{
                 {"requestId", left.requestId},
                 {"attemptEpoch", left.attemptEpoch},
                 {"planDigest", left.planDigest},
                 {"manifestDigest", left.manifestDigest},
                 {"graphDigest", left.graphDigest},
                 {"providers", 2},
                 {"preSelectionFetches", leftFetches.preSelection + rightFetches.preSelection},
                 {"postSelectionFetches", leftFetches.postSelection + rightFetches.postSelection},
                 {"layerCount", expectedLayerCount},
                 {"provider0Range", ndnsf::di::NativeJson::array({leftBegin, leftEnd})},
                 {"provider1Range", ndnsf::di::NativeJson::array({rightBegin, rightEnd})}})
            << '\n';
}

NativeJson
validateGenerationOutput(const NativeJson& request, const NativeJson& options,
                         const NativeJson& output, bool requireMultiToken,
                         const NativeJson* requesterStatistics)
{
  using ndnsf::di::NativeJson;
  const auto fail = [](const std::string& reason) {
    throw std::runtime_error("SPEC189_CPP_ORACLE_FAIL boundary=GENERATION reason=" + reason);
  };
  if ((request.contains("allow_replacement") && request.at("allow_replacement") != false) ||
      (request.contains("max_replacements") && request.at("max_replacements") != 0))
    fail("unsupported-request-config");
  const auto validToken = [](const NativeJson& value) {
    return value.is_number_integer() &&
      (value.is_number_unsigned() ? value.get<std::uint64_t>() <= INT64_MAX : value.get<std::int64_t>() >= 0);
  };
  if (!options.contains("maxNewTokens") || !validToken(options.at("maxNewTokens")) ||
      !options.contains("eosTokenIds") || !options.at("eosTokenIds").is_array() ||
      options.at("eosTokenIds").empty()) fail("invalid-generation-options");
  const auto maximum = options.at("maxNewTokens").get<std::uint64_t>();
  if (maximum < (requireMultiToken ? 2U : 1U) ||
      maximum > ndnsf::di::MAX_NATIVE_GENERATED_TOKENS)
    fail("invalid-generation-options");
  if (request.contains("max_new_tokens") &&
      (!validToken(request.at("max_new_tokens")) ||
       request.at("max_new_tokens").get<std::uint64_t>() != maximum))
    fail("generation-budget-override-mismatch");
  std::vector<std::int64_t> eos;
  for (const auto& value : options.at("eosTokenIds")) {
    if (!validToken(value)) fail("invalid-generation-options");
    eos.push_back(value.get<std::int64_t>());
  }
  if (output.value("schema", "") != "NDNSF-DI-FINAL-V1" ||
      !output.contains("text") || !output.at("text").is_string() ||
      output.at("text").get<std::string>().empty() ||
      !output.contains("tokenIds") || !output.at("tokenIds").is_array())
    fail("invalid-final-output");
  const auto& tokens = output.at("tokenIds");
  if (tokens.size() < (requireMultiToken ? 2U : 1U) || tokens.size() > maximum) fail("not-bounded-multi-token");
  for (std::size_t i = 0; i != tokens.size(); ++i) {
    if (!validToken(tokens[i])) fail("invalid-final-token");
    if (i + 1 < tokens.size() &&
        std::find(eos.begin(), eos.end(), tokens[i].get<std::int64_t>()) != eos.end())
      fail("tokens-after-eos");
  }
  const bool ended = std::find(eos.begin(), eos.end(), tokens.back().get<std::int64_t>()) != eos.end();
  const auto reason = output.value("finishReason", "");
  const auto hint = output.value("finishHint", "");
  if (!((reason == "eos" && hint == "EOS" && ended) ||
        (reason == "max_tokens" && hint == "MAX_TOKENS" && !ended && tokens.size() == maximum)))
    fail("invalid-stop-reason");
  if (requesterStatistics) {
    if (requesterStatistics->at("streaming") != true ||
        requesterStatistics->at("terminalSeen") != true ||
        requesterStatistics->at("checkpointWritten") != true ||
        nonnegativeInteger(requesterStatistics->at("observedEvents")) != tokens.size())
      fail("stream-statistics-mismatch");
  }
  return NativeJson{{"generatedTokens", tokens.size()}, {"maxNewTokens", maximum},
                    {"finishReason", reason}};
}

NativeJson
validateMultiTokenOutput(const std::filesystem::path& root, unsigned round,
                         bool requireMultiToken, const NativeJson* requesterStatistics)
{
  const auto config = readJson(root / "requester" / roundJson("config", round));
  const auto& request = config.at("request");
  if (request.value("options_file", "") != roundJson("options", round))
    chainFailure("unsupported-request-config");
  const auto result = validateGenerationOutput(request,
    readJson(root / "requester" / roundJson("options", round)),
    readJson(root / "requester" / ("output-" + std::to_string(round) + ".bin")),
    requireMultiToken, requesterStatistics);
  if (!requesterStatistics) {
    const auto requester = readFile(root / ("requester-" + std::to_string(round) + ".log"));
    const auto eventRecords = recordsContaining(requester, "NATIVE_STREAM_EVENTS=");
    if (eventRecords.size() != 1) chainFailure("stream-count-missing-or-duplicate");
    const auto count = field(eventRecords.front(), "NATIVE_STREAM_EVENTS");
    if (count.empty() || count.find_first_not_of("0123456789") != std::string::npos ||
        std::stoull(count) != result.at("generatedTokens").get<std::size_t>())
      chainFailure("stream-count-mismatch");
    if (recordsContaining(requester, "NATIVE_CONVERSATION_CHECKPOINT_WRITTEN").size() != 1)
      chainFailure("checkpoint-missing-or-duplicate");
  }
  return result;
}

struct StatisticsRows
{
  std::vector<NativeJson> requests;
  std::vector<NativeJson> warmupRequests;
  std::string provider;
  std::string boot;
  std::string actor;
  std::string host;
};

StatisticsRows
readStatistics(const std::filesystem::path& path, const std::string& schema,
               unsigned rounds, bool provider, bool sparse = false,
               std::size_t rolesPerRound = 1)
{
  if (!std::filesystem::is_regular_file(path) ||
      std::filesystem::file_size(path) > 64U * 1024U * 1024U)
    chainFailure("statistics-file-unavailable-or-oversize");
  std::ifstream input(path);
  StatisticsRows rows;
  std::string line;
  unsigned ready = 0;
  const auto maxRequests = rounds * (sparse ? 64U : rolesPerRound);
  while (std::getline(input, line)) {
    if (input.eof()) chainFailure("statistics-truncated-row");
    NativeJson row;
    try {
      row = ndnsf::di::nativeParseJson(line);
    }
    catch (const std::invalid_argument&) {
      chainFailure("statistics-json");
    }
    if (!row.is_object() || row.value("schema", "") != schema)
      chainFailure("statistics-schema");
    if (provider && row.value("type", "") == "serve-ready") {
      if (++ready != 1) chainFailure("statistics-ready-count");
      rows.provider = row.at("provider").get<std::string>();
      rows.boot = row.at("providerBootId").get<std::string>();
      if (rows.provider.empty() || rows.boot.empty()) chainFailure("statistics-ready-binding");
    }
    else {
      if (row.value("type", "") != "request" ||
          rows.requests.size() >= maxRequests)
        chainFailure("statistics-request-count");
      rows.requests.push_back(row);
    }
  }
  if (!input.eof() || (!sparse && rows.requests.size() != maxRequests) ||
      (provider && ready != 1))
    chainFailure("statistics-request-count");
  return rows;
}

using StatisticsInterval = std::pair<std::uint64_t, std::uint64_t>;

std::optional<StatisticsInterval>
statisticsInterval(const NativeJson& row, const char* begin, const char* end,
                   bool allowMissing = false)
{
  if (allowMissing && row.at(begin).is_null() && row.at(end).is_null()) return std::nullopt;
  const auto first = nonnegativeInteger(row.at(begin));
  const auto last = nonnegativeInteger(row.at(end));
  if (last < first || (!allowMissing && (first == 0 || first == last)))
    chainFailure("statistics-clock-order");
  return StatisticsInterval{first, last};
}

void
validateProviderStatistics(const StatisticsRows& source, const NativeJson& row,
                           const std::string& request, const std::string& plan,
                           const std::string& expectedProvider)
{
  if (source.provider != expectedProvider || row.at("provider") != expectedProvider ||
      row.at("providerBootId") != source.boot || row.at("requestId") != request ||
      row.at("planDigest") != plan || row.at("role").get<std::string>().empty() ||
      nonnegativeInteger(row.at("attemptEpoch")) == 0)
    chainFailure("statistics-binding");
  if (row.at("completionAdmitted") != true || !row.at("failureReason").is_null() ||
      row.at("hasEpochStatistics") != true)
    chainFailure("statistics-incomplete-request");
  if (row.at("counterSemantics") != "cumulative-adapter-snapshots")
    chainFailure("statistics-schema");
  const auto wall = *statisticsInterval(row, "startedSteadyNs", "finishedSteadyNs");
  const auto cpu = statisticsInterval(row, "startedProcessCpuNs", "finishedProcessCpuNs", true);
  const auto count = nonnegativeInteger(row.at("epochsExecuted"));
  const auto& metrics = row.at("runtimeMetrics");
  const auto& cache = row.at("cacheObservations");
  if (count == 0 || count > ndnsf::di::MAX_NATIVE_GENERATED_TOKENS + 32 ||
      !metrics.is_array() || metrics.size() != count ||
      !cache.is_array() || cache.size() != count)
    chainFailure("statistics-epoch-count");
  std::uint64_t previousEnd = wall.first;
  std::optional<std::uint64_t> previousCpuEnd;
  if (cpu) previousCpuEnd = cpu->first;
  std::string session;
  for (std::size_t epoch = 0; epoch < count; ++epoch) {
    const auto& observation = metrics.at(epoch);
    const auto& timing = observation.at("lastBackendExecution");
    if (timing.is_null()) chainFailure("statistics-missing-backend");
    if (observation.at("role") != row.at("role") ||
        nonnegativeInteger(observation.at("inferenceEpoch")) != epoch ||
        timing.at("requestId") != request || timing.at("role") != row.at("role") ||
        timing.at("providerBootId") != source.boot ||
        timing.at("attemptEpoch") != row.at("attemptEpoch") ||
        nonnegativeInteger(timing.at("inferenceEpoch")) != epoch ||
        timing.at("completed") != true ||
        nonnegativeInteger(cache.at(epoch).at("inferenceEpoch")) != epoch)
      chainFailure("statistics-backend-binding");
    const auto currentSession = timing.at("sessionId").get<std::string>();
    if (currentSession.empty() || (epoch && currentSession != session))
      chainFailure("statistics-backend-binding");
    session = currentSession;
    const auto callWall = *statisticsInterval(timing, "startedSteadyNs", "finishedSteadyNs");
    const auto callCpu = statisticsInterval(timing, "startedProcessCpuNs",
                                             "finishedProcessCpuNs", true);
    statisticsInterval(timing, "startedThreadCpuNs", "finishedThreadCpuNs", true);
    if (callWall.first < previousEnd || callWall.second > wall.second ||
        (cpu && callCpu && (callCpu->first < cpu->first || callCpu->second > cpu->second)) ||
        (callCpu && previousCpuEnd && callCpu->first < *previousCpuEnd))
      chainFailure("statistics-backend-window");
    previousEnd = callWall.second;
    if (callCpu) previousCpuEnd = callCpu->second;
  }
}

std::set<std::string>
validateEntryExecutions(const NativeJson& row, const StatisticsRows& source,
                        const std::vector<std::string>& expectedEntries,
                        const std::string& boundary, bool allowInterval = false)
{
  const auto role = row.at("role").get<std::string>();
  const std::set<std::string> expected(expectedEntries.begin(), expectedEntries.end());
  if (expected.size() != expectedEntries.size() || expected.count("") != 0)
    chainFailure(boundary + "contract");
  for (const auto& metrics : row.value("runtimeMetrics", NativeJson::array())) {
    std::set<std::string> observed;
    std::set<std::string> steps;
    bool intervalSeen = false;
    for (const auto& step : metrics.value("stepBackendExecutions", NativeJson::array())) {
      const bool interval = step.at("operation") == "CALL_INTERVAL";
      if (!interval && step.at("operation") != "CALL_SUBGRAPH") continue;
      const auto entry = step.at("entryId").get<std::string>();
      const auto stepId = step.at("stepId").get<std::string>();
      const auto& timing = step.at("identity");
      if (intervalSeen || stepId.empty() || !steps.insert(stepId).second ||
          step.at("completed") != true || timing.is_null() ||
          timing.at("completed") != true || timing.at("requestId") != row.at("requestId") ||
          timing.at("attemptEpoch") != row.at("attemptEpoch") ||
          timing.at("role") != role || timing.at("providerBootId") != source.boot ||
          timing.at("sessionId") != metrics.at("lastBackendExecution").at("sessionId") ||
          timing.at("inferenceEpoch") != metrics.at("inferenceEpoch") ||
          timing.at("startedSteadyNs") != step.at("startedSteadyNs") ||
          timing.at("finishedSteadyNs") != step.at("finishedSteadyNs"))
        chainFailure(boundary + "execution");
      (void)statisticsInterval(timing, "startedSteadyNs", "finishedSteadyNs");
      if (interval) {
        // A single exchange graph covers the suffix. Count the backend once
        // and require disjoint coverage of the original sealed entries.
        if (!allowInterval || !entry.empty() || timing != metrics.at("lastBackendExecution") ||
            !step.contains("coveredEntries") || !step.at("coveredEntries").is_array() ||
            step.at("coveredEntries").empty())
          chainFailure(boundary + "interval");
        intervalSeen = true;
        for (const auto& id : step.at("coveredEntries")) {
          if (!id.is_string() || !observed.insert(id.get<std::string>()).second)
            chainFailure(boundary + "interval");
        }
      }
      else if (!observed.insert(entry).second || step.contains("coveredEntries")) {
        chainFailure(boundary + "execution");
      }
    }
    if (observed != expected)
      chainFailure(boundary + "execution");
  }
  return expected;
}

void
validateGpuExecution(const NativeJson& row, const StatisticsRows& source, unsigned round,
                     const NativeJson& receipt, const std::vector<std::string>& admitted)
{
  if (!row.contains("finalExecutionEvidence") || row.at("finalExecutionEvidence").is_null())
    chainFailure("deployment-gpu-execution-missing");
  const auto evidence = ndnsf::di::executionEvidenceFromJson(row.at("finalExecutionEvidence").dump());
  const auto device = evidence.deviceId;
  if (device.empty() || device.size() > 2 || (device.size() > 1 && device.front() == '0') ||
      device.find_first_not_of("0123456789") != std::string::npos)
    chainFailure("deployment-gpu-logical-device");
  const auto ordinal = std::stoul(device);
  const auto role = row.at("role").get<std::string>();
  const auto admittedModel = row.at("admittedModelDigest").get<std::string>();
  const auto admittedArtifact = row.at("admittedArtifactDigest").get<std::string>();
  const auto artifact = evidence.artifactDigests.find(role);
  const auto expectedEntries = row.value("sealedComputeEntries", std::vector<std::string>{});
  const bool warmupAccepted = evidence.warmupCompleted ||
    (evidence.warmupDeferredDependencyInput && !expectedEntries.empty());
  if (admittedModel.empty() || admittedArtifact.empty() || evidence.modelDigest != admittedModel ||
      artifact == evidence.artifactDigests.end() || artifact->second != admittedArtifact)
    chainFailure("deployment-gpu-model-binding");
  const auto native = std::find_if(receipt.at("launches").begin(), receipt.at("launches").end(),
    [&] (const auto& item) { return item.at("id") == source.actor; });
  if (native == receipt.at("launches").end() || ordinal >= admitted.size() ||
      evidence.runnerKind != ndnsf::di::RunnerKind::OnnxRuntimeCuda || !evidence.realCompute ||
      evidence.deviceKind != "cuda" || evidence.cpuFallbackUsed || !evidence.loadCompleted ||
      !warmupAccepted || !evidence.executionCompleted || evidence.exactForwardCacheHit ||
      evidence.gpuIdentitySource != "cuda-runtime-pci+driver-uuid" ||
      evidence.gpuUuid != admitted.at(ordinal) || evidence.gpuUuids != std::vector<std::string>{evidence.gpuUuid} ||
      evidence.cudaVisibleDevices != receipt.at("gpu_visibility").get<std::string>() ||
      evidence.processId != nonnegativeInteger(native->at(
        receipt.at("cleanup_scope") == "HOST_AND_NATIVE_PROCESS_GROUPS"
          ? "namespace_proof" : "proof").at("pid")) ||
      evidence.providerName != source.provider || evidence.providerBootId != source.boot ||
      evidence.requestId != row.at("requestId").get<std::string>() ||
      evidence.attemptEpoch != nonnegativeInteger(row.at("attemptEpoch")) ||
      evidence.planDigest != row.at("planDigest").get<std::string>() ||
      evidence.roles != std::vector<std::string>{role})
    chainFailure("deployment-gpu-execution-binding");
  const auto profileBound = [&] (const std::string& request, std::uint64_t epoch) {
    for (unsigned index = 0; index <= round; ++index) {
      if (source.requests.at(index).at("requestId") == request &&
          nonnegativeInteger(source.requests.at(index).at("attemptEpoch")) == epoch)
        return true;
    }
    return false;
  };
  const auto expected = validateEntryExecutions(row, source, expectedEntries,
                                                "deployment-gpu-entry-");
  if (expected.empty()) {
    if (!evidence.entryProfiles.empty() ||
        !profileBound(evidence.profileRequestId, evidence.profileAttemptEpoch) ||
        evidence.providerProfilePath.empty())
      chainFailure("deployment-gpu-kernel-proof");
  }
  else {
    std::set<std::string> profiles;
    for (const auto& profile : evidence.entryProfiles) {
      if (profile.requestId != evidence.requestId || profile.attemptEpoch != evidence.attemptEpoch)
        chainFailure("deployment-gpu-entry-profile-binding");
      profiles.insert(profile.entryId);
    }
    if (profiles != expected || row.at("runtimeMetrics").empty())
      chainFailure("deployment-gpu-entry-profile-coverage");
  }
  std::set<std::string> kernelOwners;
  for (const auto& node : evidence.getNodeProviderAssignments()) {
    if (!node.modelNode) continue;
    if ((expected.empty() ? node.role != role : expected.count(node.role) == 0) ||
        node.nodeName.empty() || node.provider != "CUDAExecutionProvider")
      chainFailure("deployment-gpu-kernel-provider");
    kernelOwners.insert(node.role);
  }
  if (expected.empty() ? kernelOwners.empty() : kernelOwners != expected)
    chainFailure("deployment-gpu-kernel-proof");
  if (round && !source.requests.front().at("finalExecutionEvidence").is_null()) {
    const auto first = ndnsf::di::executionEvidenceFromJson(
      source.requests.front().at("finalExecutionEvidence").dump());
    if (first.modelDigest != evidence.modelDigest || first.artifactDigests != evidence.artifactDigests)
      chainFailure("deployment-gpu-model-binding");
  }
}

void
validateMiniNdn(const NativeJson& state, const NativeJson& config,
                const std::string& boot, const std::string& digest)
{
  const auto& facility = state.at("facility");
  if (facility.at("schema") != "ndnsf-di-minindn-facility-v1" ||
      facility.at("status") != "STOPPED" || state.at("execution") != "COMPLETE" ||
      !facility.at("failure").is_null() || !facility.at("namespace_survivors").empty() ||
      !facility.at("remaining_interfaces").empty() || config.at("nodes").size() < 2)
    chainFailure("deployment-minindn-closeout");
  const auto shells = validateDeploymentGroups(facility, boot, digest, true);
  std::map<std::string, std::string> namespaces;
  std::set<std::string> unique;
  const auto namespaceFor = [&] (const std::string& id) {
    const auto& node = facility.at("nodes").at(id);
    const auto value = node.at("network_namespace").get<std::string>();
    if (!std::regex_match(value, std::regex("net:\\[[0-9]+\\]")) ||
        !shells.count(node.at("shell").get<std::string>()))
      chainFailure("deployment-minindn-namespace");
    return value;
  };
  for (const auto& node : config.at("nodes")) {
    const auto id = node.at("id").get<std::string>();
    const auto value = namespaceFor(id);
    if (!unique.insert(value).second ||
        facility.at("nodes").at(id).at("host") != node.at("host"))
      chainFailure("deployment-minindn-namespace");
    namespaces.emplace(id, value);
    const auto shellId = facility.at("nodes").at(id).at("shell");
    for (const auto& launch : facility.at("launches")) {
      if (launch.at("id") == shellId && launch.at("network_namespace") != value)
        chainFailure("deployment-minindn-namespace");
    }
  }
  if (namespaces.size() != facility.at("nodes").size() || shells.size() != namespaces.size())
    chainFailure("deployment-minindn-namespace");
  std::map<std::string, std::string> expected;
  for (const auto& actor : config.at("actors")) {
    expected.emplace(actor.at("id").get<std::string>(),
                     namespaces.at(actor.at("node").get<std::string>()));
    if (config.value("warmup_first_turn", false) && actor.at("kind") == "requester") {
      expected.emplace("requester-warmup", namespaces.at(actor.at("node").get<std::string>()));
    }
  }
  for (const auto& node : config.at("nodes")) {
    const auto id = node.at("id").get<std::string>();
    expected.emplace("nfd." + id, namespaces.at(id));
    if (node.contains("fast_tensor_port"))
      expected.emplace("fast." + id, namespaces.at(id));
  }
  for (const auto& launch : state.at("launches")) {
    const auto id = launch.at("id").get<std::string>();
    if (!expected.count(id) || launch.at("network_namespace") != expected.at(id))
      chainFailure("deployment-minindn-actor-namespace");
    expected.erase(id);
  }
  if (!expected.empty())
    chainFailure("deployment-minindn-actor-namespace");
}

struct ExactConversation
{
  std::uint64_t tokensPerTurn;
  std::uint64_t providers;
};

struct FixedRoleConversation
{
  std::uint64_t inputTokens;
  std::uint64_t outputTokens;
};

// ---------------------------------------------------------------------------
// Spec 272 C8: independent-request DeepSeek tensor reference.
//
// A deployment with request.independent_requests=true serves two independent
// requests from one Runtime/PreparedModel and has no conversation checkpoint.
// This selector independently reads the offline NumPy reference package
// (index.json + little-endian *.bin), binds every captured Provider tensor to
// the authenticated request/role/epoch of the Provider statistics, and
// compares each tensor element by element. No Provider-produced tensor is used
// as an oracle.
// ---------------------------------------------------------------------------

constexpr std::uint64_t MAX_DEEPSEEK_REFERENCE_INDEX_BYTES = 16ULL << 20;
constexpr std::uint64_t MAX_DEEPSEEK_REFERENCE_TOTAL_BYTES = 512ULL << 20;
constexpr std::uint64_t MAX_DEEPSEEK_CAPTURE_REQUEST_BYTES = 32ULL << 20;
constexpr std::size_t MAX_DEEPSEEK_CAPTURE_RECORDS = 4096;
constexpr double MAX_DEEPSEEK_REFERENCE_TOLERANCE = 1e-2;

[[noreturn]] void
deepSeekFailure(const std::string& reason)
{
  throw std::runtime_error(
    "SPEC272_CPP_DEEPSEEK_REFERENCE_FAIL boundary=DEEPSEEK reason=" + reason);
}

std::vector<std::uint8_t>
deepSeekReadBinary(const std::filesystem::path& path, std::uint64_t maxBytes,
                   const std::string& label)
{
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error) || error)
    deepSeekFailure(label + "-missing");
  const auto size = std::filesystem::file_size(path, error);
  if (error || size == 0 || size > maxBytes)
    deepSeekFailure(label + "-size");
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  std::ifstream input(path, std::ios::binary);
  if (!input.read(reinterpret_cast<char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size())))
    deepSeekFailure(label + "-read");
  return bytes;
}

std::string
deepSeekSha256(const std::vector<std::uint8_t>& bytes)
{
  return sha256Hex(bytes);
}

std::uint64_t
deepSeekShapeElements(const std::vector<std::int64_t>& shape, const std::string& context)
{
  if (shape.empty() || shape.size() > 8)
    deepSeekFailure("shape-rank:" + context);
  std::uint64_t elements = 1;
  for (const auto dimension : shape) {
    if (dimension <= 0 || static_cast<std::uint64_t>(dimension) > (UINT64_MAX / elements))
      deepSeekFailure("shape-extent:" + context);
    elements *= static_cast<std::uint64_t>(dimension);
  }
  return elements;
}

std::uint64_t
deepSeekElementWidth(const std::string& dtype)
{
  if (dtype == "float32") return 4;
  if (dtype == "float16" || dtype == "bfloat16") return 2;
  if (dtype == "int64") return 8;
  if (dtype == "int32") return 4;
  if (dtype == "bool") return 1;
  deepSeekFailure("dtype:" + dtype);
}

std::string
deepSeekNormalizedName(const std::string& name)
{
  static const std::string suffix = ".next";
  return name.size() > suffix.size() &&
      name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0
    ? name.substr(0, name.size() - suffix.size()) : name;
}

std::vector<std::int64_t>
deepSeekIntegerArray(const NativeJson& value, const std::string& context)
{
  if (!value.is_array() || value.empty())
    deepSeekFailure("integer-array:" + context);
  std::vector<std::int64_t> result;
  result.reserve(value.size());
  for (const auto& item : value) {
    if (!item.is_number_integer() ||
        (item.is_number_unsigned() ? item.get<std::uint64_t>() > INT64_MAX
                                   : item.get<std::int64_t>() < 0))
      deepSeekFailure("integer-array:" + context);
    result.push_back(item.get<std::int64_t>());
  }
  return result;
}

std::filesystem::path
deepSeekTurnPath(const std::filesystem::path& requesterRoot, const NativeJson& value)
{
  if (!value.is_string() || value.get<std::string>().empty())
    deepSeekFailure("turn-path");
  std::filesystem::path path(value.get<std::string>());
  if (path.is_relative())
    path = requesterRoot / path;
  std::error_code error;
  auto canonical = std::filesystem::weakly_canonical(std::filesystem::absolute(path), error);
  if (error)
    deepSeekFailure("turn-path-resolution");
  return canonical;
}

struct DeepSeekReferenceTensor
{
  std::string name;
  std::string normalized;
  std::string kind;
  std::string dtype;
  std::vector<std::int64_t> shape;
  std::uint64_t offset = 0;
  std::uint64_t bytes = 0;
  std::uint64_t elements = 0;
};

struct DeepSeekReferenceStep
{
  std::uint64_t step = 0;
  std::uint64_t seq = 0;
  std::vector<std::int64_t> inputIds;
  std::int64_t expectedToken = -1;
  std::uint64_t binBytes = 0;
  std::string binSha256;
  std::vector<std::uint8_t> bin;
  std::vector<DeepSeekReferenceTensor> tensors;
};

struct DeepSeekReferenceArtifact
{
  std::string name;
  std::uint64_t layersBegin = 0;
  std::uint64_t layersEnd = 0;
  bool hasLogits = false;
  std::string onnxSha256;
  std::vector<DeepSeekReferenceStep> steps;
};

struct DeepSeekReferenceCase
{
  std::string name;
  std::vector<std::int64_t> prompt;
  std::vector<std::int64_t> expectedTokens;
  std::map<std::string, DeepSeekReferenceArtifact> artifacts;
};

struct DeepSeekReference
{
  std::filesystem::path root;
  std::string indexSha256;
  double atol = 0;
  double rtol = 0;
  std::uint64_t totalTensorBytes = 0;
  std::map<std::string, DeepSeekReferenceCase> cases;
};

void
loadDeepSeekReference(const std::filesystem::path& indexPath, DeepSeekReference& reference)
{
  if (indexPath.empty() || !indexPath.is_absolute())
    deepSeekFailure("reference-index-path");
  const auto bytes = deepSeekReadBinary(indexPath, MAX_DEEPSEEK_REFERENCE_INDEX_BYTES,
                                         "reference-index");
  reference.indexSha256 = deepSeekSha256(bytes);
  reference.root = indexPath.parent_path();
  NativeJson index;
  try {
    index = ndnsf::di::nativeParseJson(std::string(bytes.begin(), bytes.end()));
  }
  catch (const std::exception&) {
    deepSeekFailure("reference-index-json");
  }
  if (!index.is_object() ||
      index.value("schema", "") != "ndnsf.spec272.deepseek_v41_toy.cpp_reference/1" ||
      index.value("byte_order", "") != "little-endian" ||
      index.value("layout", "") != "C-order (row-major)" ||
      index.value("formula", "") !=
        "abs(actual - reference) <= atol + rtol * abs(reference)") {
    deepSeekFailure("reference-index-schema");
  }
  const auto tolerance = [&] (const char* key) {
    if (!index.contains(key) || !index.at(key).is_number())
      deepSeekFailure("reference-tolerance");
    const auto value = index.at(key).get<double>();
    if (!std::isfinite(value) || !(value > 0) ||
        value > MAX_DEEPSEEK_REFERENCE_TOLERANCE)
      deepSeekFailure("reference-tolerance");
    return value;
  };
  reference.atol = tolerance("atol");
  reference.rtol = tolerance("rtol");
  if (!index.contains("artifacts") || !index.at("artifacts").is_object() ||
      index.at("artifacts").empty() ||
      !index.contains("cases") || !index.at("cases").is_object() ||
      index.at("cases").empty()) {
    deepSeekFailure("reference-index-coverage");
  }
  // Artifact identities are recorded, not inferred: the independent reference
  // names the exact exported graph each tensor set came from.
  std::map<std::string, NativeJson> artifactIdentity;
  for (auto artifact = index.at("artifacts").begin();
       artifact != index.at("artifacts").end(); ++artifact) {
    const auto& value = artifact.value();
    if (!value.is_object() || !value.contains("file_sha256") ||
        !value.at("file_sha256").is_string() ||
        value.at("file_sha256").get<std::string>().size() != 64)
      deepSeekFailure("reference-artifact-identity");
    artifactIdentity.emplace(artifact.key(), value);
  }
  for (auto entry = index.at("cases").begin(); entry != index.at("cases").end(); ++entry) {
    const auto& value = entry.value();
    if (!value.is_object() || !value.contains("prompt") || !value.contains("tokens") ||
        !value.contains("expected_outputs") || !value.contains("artifacts"))
      deepSeekFailure("reference-case");
    DeepSeekReferenceCase parsed;
    parsed.name = entry.key();
    parsed.prompt = deepSeekIntegerArray(value.at("prompt"), "case-prompt");
    parsed.expectedTokens = deepSeekIntegerArray(value.at("tokens"), "case-tokens");
    if (nonnegativeInteger(value.at("expected_outputs")) != parsed.expectedTokens.size())
      deepSeekFailure("reference-case-tokens");
    const auto& artifacts = value.at("artifacts");
    if (!artifacts.is_object() || artifacts.empty())
      deepSeekFailure("reference-case-artifacts");
    for (auto artifact = artifacts.begin(); artifact != artifacts.end(); ++artifact) {
      const auto identity = artifactIdentity.find(artifact.key());
      if (identity == artifactIdentity.end())
        deepSeekFailure("reference-artifact-missing:" + artifact.key());
      const auto& descriptor = artifact.value();
      if (!descriptor.is_object() || !descriptor.contains("steps") ||
          !descriptor.at("steps").is_array() || descriptor.at("steps").empty())
        deepSeekFailure("reference-steps:" + artifact.key());
      DeepSeekReferenceArtifact parsedArtifact;
      parsedArtifact.name = artifact.key();
      parsedArtifact.onnxSha256 = identity->second.at("file_sha256").get<std::string>();
      parsedArtifact.hasLogits = identity->second.value("has_logits", false);
      if (identity->second.contains("layers") &&
          identity->second.at("layers").is_array() &&
          identity->second.at("layers").size() == 2) {
        parsedArtifact.layersBegin =
          nonnegativeInteger(identity->second.at("layers").at(0));
        parsedArtifact.layersEnd = nonnegativeInteger(identity->second.at("layers").at(1));
      }
      const auto& steps = descriptor.at("steps");
      for (std::size_t index = 0; index < steps.size(); ++index) {
        const auto& step = steps.at(index);
        if (!step.is_object() || !step.contains("step") || !step.contains("seq") ||
            !step.contains("input_ids") || !step.contains("expected_token") ||
            !step.contains("bin") || !step.contains("bin_bytes") ||
            !step.contains("bin_sha256") || !step.contains("tensors"))
          deepSeekFailure("reference-step:" + artifact.key());
        DeepSeekReferenceStep parsedStep;
        parsedStep.step = nonnegativeInteger(step.at("step"));
        parsedStep.seq = nonnegativeInteger(step.at("seq"));
        parsedStep.inputIds = deepSeekIntegerArray(step.at("input_ids"), "step-input");
        if (parsedStep.step != index || parsedStep.seq != parsedStep.inputIds.size())
          deepSeekFailure("reference-step-order:" + artifact.key());
        parsedStep.expectedToken = static_cast<std::int64_t>(
          nonnegativeInteger(step.at("expected_token")));
        if (!step.at("bin").is_string() || !step.at("bin_sha256").is_string())
          deepSeekFailure("reference-step:" + artifact.key());
        const auto bin = step.at("bin").get<std::string>();
        std::filesystem::path binPath(bin);
        if (bin.empty() || binPath.is_absolute())
          deepSeekFailure("reference-bin-path");
        parsedStep.binBytes = nonnegativeInteger(step.at("bin_bytes"));
        parsedStep.binSha256 = step.at("bin_sha256").get<std::string>();
        if (parsedStep.binBytes == 0 ||
            parsedStep.binBytes > MAX_DEEPSEEK_REFERENCE_TOTAL_BYTES ||
            reference.totalTensorBytes >
              MAX_DEEPSEEK_REFERENCE_TOTAL_BYTES - parsedStep.binBytes)
          deepSeekFailure("reference-bin-budget");
        reference.totalTensorBytes += parsedStep.binBytes;
        parsedStep.bin = deepSeekReadBinary(reference.root / binPath,
                                             parsedStep.binBytes, "reference-bin");
        if (parsedStep.bin.size() != parsedStep.binBytes)
          deepSeekFailure("reference-bin-size:" + bin);
        if (deepSeekSha256(parsedStep.bin) != parsedStep.binSha256)
          deepSeekFailure("reference-bin-digest:" + bin);
        const auto& tensors = step.at("tensors");
        if (!tensors.is_array() || tensors.empty())
          deepSeekFailure("reference-tensors:" + bin);
        std::set<std::string> names;
        std::uint64_t cursor = 0;
        for (const auto& tensor : tensors) {
          if (!tensor.is_object() || !tensor.contains("graph_output") ||
              !tensor.contains("kind") || !tensor.contains("dtype") ||
              !tensor.contains("shape") || !tensor.contains("offset") ||
              !tensor.contains("bytes") || !tensor.contains("elements"))
            deepSeekFailure("reference-tensor:" + bin);
          DeepSeekReferenceTensor parsedTensor;
          parsedTensor.name = tensor.at("graph_output").get<std::string>();
          parsedTensor.normalized = deepSeekNormalizedName(parsedTensor.name);
          parsedTensor.kind = tensor.at("kind").get<std::string>();
          parsedTensor.dtype = tensor.at("dtype").get<std::string>();
          parsedTensor.shape = deepSeekIntegerArray(tensor.at("shape"), "tensor-shape");
          parsedTensor.offset = nonnegativeInteger(tensor.at("offset"));
          parsedTensor.bytes = nonnegativeInteger(tensor.at("bytes"));
          parsedTensor.elements = nonnegativeInteger(tensor.at("elements"));
          if (parsedTensor.name.empty() || parsedTensor.name.size() > 1024 ||
              !names.insert(parsedTensor.normalized).second ||
              (parsedTensor.kind != "logits" && parsedTensor.kind != "epoch_boundary" &&
               parsedTensor.kind != "state" && parsedTensor.kind != "rank_output"))
            deepSeekFailure("reference-tensor:" + bin);
          if (parsedTensor.offset != cursor ||
              parsedTensor.elements !=
                deepSeekShapeElements(parsedTensor.shape, parsedTensor.name) ||
              parsedTensor.bytes != parsedTensor.elements *
                deepSeekElementWidth(parsedTensor.dtype) ||
              parsedTensor.bytes > parsedStep.binBytes - cursor)
            deepSeekFailure("reference-tensor-layout:" + bin + ":" + parsedTensor.name);
          cursor += parsedTensor.bytes;
          parsedStep.tensors.push_back(std::move(parsedTensor));
        }
        if (cursor != parsedStep.binBytes)
          deepSeekFailure("reference-bin-coverage:" + bin);
        parsedArtifact.steps.push_back(std::move(parsedStep));
      }
      parsed.artifacts.emplace(parsedArtifact.name, std::move(parsedArtifact));
    }
    reference.cases.emplace(parsed.name, std::move(parsed));
  }
}

struct DeepSeekRoleObservation
{
  unsigned round = 0;
  std::string role;
  std::string providerIdentity;
  std::string providerActor;
  std::string statisticsPath;
  std::string providerBootId;
  const NativeJson* row = nullptr;
};

struct DeepSeekRankQualification
{
  std::string artifact;
  std::uint64_t layersBegin = 0;
  std::uint64_t layersEnd = 0;
  std::set<std::string> outputs;
  std::map<std::string, std::pair<std::string, unsigned>> routedPartials;
};

std::map<std::string, DeepSeekRankQualification>
deepSeekRankQualification(const NativeJson& catalog, const std::vector<std::string>& roles)
{
  const auto& source = catalog.at("rank_source");
  const auto mode = source.at("parallel_layout").get<std::string>();
  if ((mode == "tp-ep" && roles.size() != 2) ||
      ((mode == "tp" || mode == "ep") && roles.size() != 1) ||
      (mode != "tp-ep" && mode != "tp" && mode != "ep"))
    deepSeekFailure("independent-rank-layout");
  const auto& facts = catalog.at("deepseek_v41");
  const auto layerCount = nonnegativeInteger(facts.at("layerCount"));
  const auto& cuts = facts.at("legalWholeLayerCuts");
  if (!cuts.is_array() || cuts.size() != 1)
    deepSeekFailure("independent-rank-cut");
  const auto cut = nonnegativeInteger(cuts.at(0));
  if (cut == 0 || cut >= layerCount)
    deepSeekFailure("independent-rank-cut");
  std::map<std::string, DeepSeekRankQualification> qualification;
  for (std::size_t stage = 0; stage < roles.size(); ++stage) {
    const auto begin = stage == 0 ? 0 : cut;
    const auto end = stage + 1 == roles.size() ? layerCount : cut;
    for (unsigned rank = 0; rank < 2; ++rank) {
      const auto role = roles[stage] + "/Tensor/Rank/" + std::to_string(rank);
      qualification.emplace(role, DeepSeekRankQualification{
        "rank" + std::to_string(stage) + "-" + std::to_string(rank), begin, end, {}, {}});
    }
  }
  const auto add = [&] (std::uint64_t layer, unsigned rank, const std::string& name) {
    if (layer >= layerCount || name.empty())
      deepSeekFailure("independent-rank-port");
    const auto stage = roles.size() == 2 && layer >= cut ? 1 : 0;
    auto& entry = qualification.at(roles[stage] + "/Tensor/Rank/" + std::to_string(rank));
    if (!entry.outputs.insert(name).second)
      deepSeekFailure("independent-rank-port-duplicate:" + name);
    return &entry;
  };
  const auto diagnostic = [&] (std::uint64_t layer) {
    return "role" + std::to_string(layer >= cut ? 1 : 0) + ".diag.L" +
      std::to_string(layer) + ".";
  };
  const auto& phases = source.at("parallel_phases");
  if (!phases.is_array() || phases.empty())
    deepSeekFailure("independent-rank-phases");
  for (const auto& phase : phases) {
    const auto layer = nonnegativeInteger(phase.at("layer"));
    const auto& ranks = phase.at("ranks");
    if (!ranks.is_array() || ranks.size() != 2)
      deepSeekFailure("independent-rank-phases");
    for (unsigned rank = 0; rank < 2; ++rank) {
      if (nonnegativeInteger(ranks.at(rank).at("rank")) != rank)
        deepSeekFailure("independent-rank-order");
      const auto port = ranks.at(rank).at("partial").get<std::string>();
      auto* entry = add(layer, rank, port);
      if (phase.at("phase") == "routed-experts")
        entry->routedPartials.emplace(port, std::make_pair(diagnostic(layer) + "moe_experts", rank));
    }
    add(layer, 0, phase.at("output").get<std::string>());
    if (phase.at("phase") == "routed-experts") {
      add(layer, 0, diagnostic(layer) + "moe_experts");
      add(layer, 0, diagnostic(layer) + "moe_weights");
    }
  }
  if (mode != "ep") {
    for (const auto& layer : facts.at("layers")) {
      if (!layer.at("candidateSource").get<bool>())
        continue;
      const auto index = nonnegativeInteger(layer.at("index"));
      add(index, 0, diagnostic(index) + "candidates");
    }
  }
  return qualification;
}

struct DeepSeekCapturedTensor
{
  std::string rawName;
  std::string dtype;
  std::vector<std::int64_t> shape;
  std::vector<double> values;
  std::string channel;
  unsigned round = 0;
  std::string role;
  std::uint64_t epoch = 0;
};

struct DeepSeekComparison
{
  std::uint64_t elements = 0;
  std::uint64_t floatElements = 0;
  std::uint64_t discreteElements = 0;
  std::uint64_t unownedStateMissing = 0;
  std::uint64_t unownedStateCaptured = 0;
  // The one shared Engram tail is owned by the upstream role only; the frozen
  // reference still exports its value under every role artifact, so the
  // downstream copy is counted here instead of being compared twice.
  std::uint64_t unownedStateShared = 0;
  // Physical fixed-capacity state slots outside the frozen valid region are
  // retained by the provider and exported by the reference but are not
  // semantic state; the count below records them instead of hiding them.
  std::uint64_t uncomparedStateElements = 0;
  double maxAbsError = 0;
  std::map<std::string, std::uint64_t> coverage;
  NativeJson steps = NativeJson::array();
};

/** One element of the declared / referenced / captured state census. */
struct DeepSeekStateCensusEntry
{
  std::string name;
  // owned | shared-tail | epoch-boundary | sealed-boundary | observed-undeclared
  std::string classification;
};

/** Declared and observed state sets of one (round, role, epoch). */
struct DeepSeekStateCensusEpoch
{
  unsigned round = 0;
  std::string role;
  std::uint64_t epoch = 0;
  std::vector<DeepSeekStateCensusEntry> declared;
  std::vector<DeepSeekStateCensusEntry> reference;
  std::vector<DeepSeekStateCensusEntry> capture;
};

/** Complete declared state contract of one DeepSeek deployment.
 *
 * The catalog prepared-state contract names every persistent state slot of a
 * role and its successor; the splitter owners bind the catalog crossing and
 * sealed boundary projections to the role that produces them. The canonical
 * facts bind each declared slot to its dtype and shape.
 */
struct DeepSeekStateDeclaration
{
  std::map<std::string, std::vector<std::string>> owned;
  std::map<std::string, std::vector<std::string>> sealed;
  std::map<std::string, std::vector<std::string>> boundary;
  std::map<std::string, std::string> semanticByPhysical;
  std::map<std::string, std::string> outputByInput;
  std::map<std::string, std::string> dtypeByPhysical;
  std::map<std::string, std::vector<std::int64_t>> shapeByPhysical;
};

/** Three-way declared/reference/captured state reconciliation totals. */
struct DeepSeekStateReconciliation
{
  std::uint64_t epochs = 0;
  std::uint64_t declaredOwned = 0;
  std::uint64_t declaredSealedBoundary = 0;
  std::uint64_t declaredEpochBoundary = 0;
  std::uint64_t referenceOwned = 0;
  std::uint64_t captureOwned = 0;
  std::uint64_t matchedOwned = 0;
  std::uint64_t referenceEpochBoundary = 0;
  std::uint64_t captureEpochBoundary = 0;
  std::uint64_t matchedEpochBoundary = 0;
  std::uint64_t sharedTail = 0;
  std::uint64_t sealedBoundaryCaptured = 0;
  std::uint64_t sealedBoundaryUncaptured = 0;
  std::uint64_t observedUndeclared = 0;
  std::uint64_t observedUndeclaredCaptured = 0;
  std::vector<std::string> failures;
  NativeJson receipt;
};

std::string
deepSeekErrorText(double value)
{
  std::ostringstream text;
  text.precision(9);
  text << value;
  return text.str();
}

float
deepSeekReferenceFloat(const std::uint8_t* data, const std::string& dtype)
{
  const auto raw = static_cast<std::uint32_t>(data[0]) |
                   (static_cast<std::uint32_t>(data[1]) << 8);
  std::uint32_t bits = 0;
  if (dtype == "float32") {
    bits = raw | (static_cast<std::uint32_t>(data[2]) << 16) |
           (static_cast<std::uint32_t>(data[3]) << 24);
  }
  else if (dtype == "bfloat16") {
    bits = raw << 16;
  }
  else {
    const auto exponent = (raw >> 10) & 0x1f;
    const auto fraction = raw & 0x3ff;
    if (exponent == 0x1f)
      return std::numeric_limits<float>::quiet_NaN();
    const auto magnitude = exponent == 0
      ? std::ldexp(static_cast<float>(fraction), -24)
      : std::ldexp(static_cast<float>(1024 + fraction), static_cast<int>(exponent) - 25);
    return (raw & 0x8000) != 0 ? -magnitude : magnitude;
  }
  float value;
  static_assert(sizeof(value) == sizeof(bits));
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

void
deepSeekCompareTensor(const std::string& context, const DeepSeekReferenceTensor& expected,
                      const std::uint8_t* data, const DeepSeekCapturedTensor& observed,
                      double atol, double rtol, std::uint64_t compareElements,
                      bool continueOnMismatch, std::vector<std::string>& mismatches,
                      DeepSeekComparison& comparison)
{
  // Structural mismatches cannot be compared element-wise; they always end
  // this tensor. Element mismatches are recorded and skipped in diagnostic
  // mode so the complete census is visible.
  const auto structural = [&] (const std::string& reason) {
    if (continueOnMismatch) {
      mismatches.push_back(reason);
      return;
    }
    deepSeekFailure(reason);
  };
  const auto elementFailure = [&] (const std::string& reason) {
    if (continueOnMismatch) {
      mismatches.push_back(reason);
      return;
    }
    deepSeekFailure(reason);
  };
  if (expected.shape != observed.shape) {
    structural("shape-mismatch:" + context);
    return;
  }
  if (expected.dtype != observed.dtype) {
    structural("dtype-mismatch:" + context);
    return;
  }
  if (observed.values.size() != expected.elements ||
      compareElements > expected.elements) {
    structural("element-count:" + context);
    return;
  }
  comparison.uncomparedStateElements += expected.elements - compareElements;
  const bool floating = expected.dtype == "float32" || expected.dtype == "float16" ||
                        expected.dtype == "bfloat16";
  if (!floating && expected.dtype != "int64" &&
      expected.dtype != "int32" && expected.dtype != "bool") {
    structural("reference-dtype:" + context);
    return;
  }
  const auto width = deepSeekElementWidth(expected.dtype);
  for (std::size_t index = 0; index < compareElements; ++index) {
    const auto actual = observed.values[index];
    if (!std::isfinite(actual)) {
      elementFailure("nonfinite-observation:" + context);
      continue;
    }
    if (floating) {
      const auto reference = static_cast<double>(
        deepSeekReferenceFloat(data + index * width, expected.dtype));
      if (!std::isfinite(reference)) {
        elementFailure("nonfinite-reference:" + context);
        continue;
      }
      const auto tolerance = atol + rtol * std::abs(reference);
      const auto error = std::abs(actual - reference);
      if (!(error <= tolerance))
        elementFailure("float-mismatch:" + context + ":index=" +
                       std::to_string(index) + ":error=" +
                       deepSeekErrorText(error) + ":tolerance=" +
                       deepSeekErrorText(tolerance));
      comparison.maxAbsError = std::max(comparison.maxAbsError, error);
      ++comparison.floatElements;
    }
    else if (expected.dtype == "int64") {
      std::int64_t reference = 0;
      std::memcpy(&reference, data + index * sizeof(reference), sizeof(reference));
      constexpr double EXACT_INTEGER_LIMIT = 9007199254740992.0;
      if (std::abs(static_cast<double>(reference)) >= EXACT_INTEGER_LIMIT ||
          actual != static_cast<double>(reference))
        elementFailure("discrete-mismatch:" + context + ":index=" +
                       std::to_string(index) + ":actual=" + deepSeekErrorText(actual) +
                       ":reference=" +
                       deepSeekErrorText(static_cast<double>(reference)));
      ++comparison.discreteElements;
    }
    else if (expected.dtype == "int32") {
      std::int32_t reference = 0;
      std::memcpy(&reference, data + index * sizeof(reference), sizeof(reference));
      if (actual != static_cast<double>(reference))
        elementFailure("discrete-mismatch:" + context + ":index=" +
                       std::to_string(index));
      ++comparison.discreteElements;
    }
    else {
      const auto reference = data[index];
      if (reference > 1 || actual != reference)
        elementFailure("discrete-mismatch:" + context + ":index=" + std::to_string(index));
      ++comparison.discreteElements;
    }
    ++comparison.elements;
  }
  comparison.coverage[expected.kind] += compareElements;
}

void
deepSeekLoadCaptureDirectory(const std::filesystem::path& directory,
                             const std::string& provider,
                             std::vector<std::pair<NativeJson, std::uint64_t>>& records)
{
  if (!directory.is_absolute())
    deepSeekFailure("capture-directory-path");
  struct stat info{};
  if (::lstat(directory.c_str(), &info) != 0)
    deepSeekFailure("capture-directory-missing");
  if (!S_ISDIR(info.st_mode) || info.st_uid != ::getuid() ||
      (info.st_mode & 0777) != 0700 ||
      std::filesystem::canonical(directory) != directory.lexically_normal())
    deepSeekFailure("capture-directory-private");
  std::size_t files = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    struct stat fileInfo{};
    if (++files > MAX_DEEPSEEK_CAPTURE_RECORDS ||
        ::lstat(entry.path().c_str(), &fileInfo) != 0 || !S_ISREG(fileInfo.st_mode) ||
        fileInfo.st_uid != ::getuid() || (fileInfo.st_mode & 0777) != 0600 ||
        fileInfo.st_size <= 0)
      deepSeekFailure("capture-record-file");
    const auto bytes = deepSeekReadBinary(entry.path(), 16ULL << 20, "capture-record");
    NativeJson document;
    try {
      document = ndnsf::di::nativeParseJson(std::string(bytes.begin(), bytes.end()));
    }
    catch (const std::exception&) {
      deepSeekFailure("capture-record-json");
    }
    if (!document.is_object() ||
        document.value("schema", "") != "ndnsf-di-kv-complete-v1" ||
        document.value("provider", "") != provider ||
        !document.contains("record") || !document.at("record").is_object())
      deepSeekFailure("capture-record-schema");
    records.emplace_back(std::move(document), static_cast<std::uint64_t>(bytes.size()));
  }
  if (files == 0)
    deepSeekFailure("capture-directory-empty");
}

/** One reference tensor resolved onto the deployed tensor that carries it. */
struct DeepSeekDeploymentTensor
{
  std::string role;
  std::string name;
  // True only for a tensor the deployment's frozen state contract declares as
  // persistent state; a per-layer window cursor the canonical source dropped
  // from that contract is an observed activation, not state.
  bool stateOwned = false;
};

/** Reference-name to deployment-name resolution of one DeepSeek deployment.
 *
 * The independent reference names tensors after the exported artifact that
 * produced them (`full.*` for the whole canvas, `role0`/`role1` for the two
 * stage exports). The same-source canonical deployment keeps the semantics but
 * names persistent state after the physical lane that owns it (`role0.*`/
 * `role1.*`), exposes the stage handoff under the consuming artifact's
 * epoch-input name and the result head as the generic `logits` output.
 * Resolving those names is all this owner does; dtype, shape, element count,
 * tolerance and the compared valid region still come from the frozen reference.
 */
struct DeepSeekNameResolution
{
  std::map<std::pair<std::string, std::string>, DeepSeekDeploymentTensor> tensors;
  std::vector<std::pair<std::string, std::string>> boundaries;
  std::vector<std::string> sealedBoundaries;
  std::vector<std::string> sharedStates;
  // Producer role of each deployed crossing / sealed boundary projection. The
  // declared-state reconciliation expects a projection in the epoch census of
  // the role that produces it.
  std::map<std::string, std::string> boundaryOwners;
  std::map<std::string, std::string> sealedBoundaryOwners;
};

/** Strip one ONNX successor suffix (`.next`) without other rewriting. */
std::string
deepSeekSuccessorBase(const std::string& name)
{
  static const std::string suffix = ".next";
  return name.size() > suffix.size() &&
      name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0
    ? name.substr(0, name.size() - suffix.size()) : name;
}

/** Split ``<owner>.<rest>`` into owner and rest; both must be non-empty. */
std::pair<std::string, std::string>
deepSeekSplitOwner(const std::string& name)
{
  const auto dot = name.find('.');
  if (dot == std::string::npos || dot == 0 || dot + 1 >= name.size())
    deepSeekFailure("independent-deployment-state-name:" + name);
  return {name.substr(0, dot), name.substr(dot + 1)};
}

/** Layer ordinal of a canonical state slot name (`layer4.window_kv`). */
std::uint64_t
deepSeekSlotLayer(const std::string& semantic, std::uint64_t layerCount)
{
  static const std::string prefix = "layer";
  const auto dot = semantic.find('.');
  if (semantic.size() <= prefix.size() ||
      semantic.compare(0, prefix.size(), prefix) != 0 ||
      dot == std::string::npos || dot <= prefix.size())
    deepSeekFailure("independent-deployment-state-slot:" + semantic);
  std::uint64_t layer = 0;
  for (std::size_t index = prefix.size(); index < dot; ++index) {
    if (semantic[index] < '0' || semantic[index] > '9' || layer > 1000000)
      deepSeekFailure("independent-deployment-state-slot:" + semantic);
    layer = layer * 10 + static_cast<std::uint64_t>(semantic[index] - '0');
  }
  if (layer >= layerCount)
    deepSeekFailure("independent-deployment-state-slot:" + semantic);
  return layer;
}

/** Classified census entries a declared state contract expects for one role. */
std::vector<DeepSeekStateCensusEntry>
deepSeekDeclaredCensusEntries(const DeepSeekStateDeclaration& declaration,
                              const std::string& role)
{
  std::vector<DeepSeekStateCensusEntry> entries;
  const auto append = [&] (const std::map<std::string, std::vector<std::string>>& byRole,
                           const char* classification) {
    const auto found = byRole.find(role);
    if (found == byRole.end())
      return;
    for (const auto& name : found->second)
      entries.push_back(DeepSeekStateCensusEntry{name, classification});
  };
  append(declaration.owned, "owned");
  append(declaration.sealed, "sealed-boundary");
  append(declaration.boundary, "epoch-boundary");
  return entries;
}

/** Derive the declared state contract from the catalog prepared state contract.
 *
 * Every role declares its persistent state inputs and their successors; a
 * declared input/output pair must be one ``.next`` step, and a physical state
 * name may belong to exactly one role.
 */
DeepSeekStateDeclaration
deepSeekDeclareStates(const NativeJson& catalog,
                      const std::vector<std::string>& roleOrder,
                      const std::map<std::string, std::string>& boundaryOwners,
                      const std::map<std::string, std::string>& sealedOwners)
{
  if (!catalog.contains("state_inputs") || !catalog.contains("state_outputs") ||
      !catalog.at("state_inputs").is_object() ||
      !catalog.at("state_outputs").is_object())
    deepSeekFailure("independent-state-contract:missing");
  const auto& inputs = catalog.at("state_inputs");
  const auto& outputs = catalog.at("state_outputs");
  const std::set<std::string> roles(roleOrder.begin(), roleOrder.end());
  if (roles.size() != roleOrder.size() || inputs.size() != roles.size() ||
      outputs.size() != roles.size())
    deepSeekFailure("independent-state-contract:roles");
  DeepSeekStateDeclaration declaration;
  std::set<std::string> physicalNames;
  for (const auto& role : roleOrder) {
    if (!inputs.contains(role) || !outputs.contains(role) ||
        !inputs.at(role).is_object() || !outputs.at(role).is_object() ||
        inputs.at(role).empty() || inputs.at(role).size() != outputs.at(role).size())
      deepSeekFailure("independent-state-contract:" + role);
    for (auto slot = inputs.at(role).begin(); slot != inputs.at(role).end(); ++slot) {
      if (!slot.value().is_array() || slot.value().size() != 1 ||
          !slot.value().at(0).is_string() ||
          !outputs.at(role).contains(slot.key()) ||
          !outputs.at(role).at(slot.key()).is_array() ||
          outputs.at(role).at(slot.key()).size() != 1 ||
          !outputs.at(role).at(slot.key()).at(0).is_string())
        deepSeekFailure("independent-state-contract:" + slot.key());
      const auto input = slot.value().at(0).get<std::string>();
      const auto output = outputs.at(role).at(slot.key()).at(0).get<std::string>();
      if (input.empty() || !physicalNames.insert(input).second ||
          deepSeekSuccessorBase(output) != input)
        deepSeekFailure("independent-state-contract:" + slot.key());
      declaration.owned[role].push_back(input);
      declaration.semanticByPhysical[input] = slot.key();
      declaration.outputByInput[input] = output;
    }
  }
  const auto bindOwners = [&] (const std::map<std::string, std::string>& owners,
                               std::map<std::string, std::vector<std::string>>& target,
                               const char* label) {
    for (const auto& [name, owner] : owners) {
      if (!roles.count(owner))
        deepSeekFailure(std::string("independent-state-contract:") + label + ":" + owner);
      target[owner].push_back(name);
    }
  };
  bindOwners(boundaryOwners, declaration.boundary, "boundary");
  bindOwners(sealedOwners, declaration.sealed, "sealed");
  return declaration;
}

/** Bind the canonical facts slots to the declared state contract.
 *
 * The facts are the model's own statement of every persistent state slot of a
 * layer. Each role artifact covers the layer span the reference records, so a
 * role's declared slots must be exactly the facts slots of that span; the
 * declared dtype and shape come from the same facts, not from the reference or
 * the capture.
 */
void
deepSeekBindDeclaredStateFacts(const NativeJson& catalog,
                               const std::vector<std::string>& roleOrder,
                               const std::map<std::string, std::string>& roleArtifacts,
                               const DeepSeekReference& reference,
                               DeepSeekStateDeclaration& declaration)
{
  if (!catalog.contains("deepseek_v41") || !catalog.at("deepseek_v41").is_object())
    deepSeekFailure("state-declaration-facts");
  const auto& facts = catalog.at("deepseek_v41");
  if (!facts.contains("layers") || !facts.at("layers").is_array() ||
      facts.at("layers").empty() || !facts.contains("layerCount"))
    deepSeekFailure("state-declaration-facts");
  const auto layerCount = nonnegativeInteger(facts.at("layerCount"));
  if (facts.at("layers").size() != layerCount)
    deepSeekFailure("state-declaration-facts");
  std::vector<std::set<std::string>> slotsByLayer(layerCount);
  std::map<std::string, std::pair<std::string, std::vector<std::int64_t>>> slotFacts;
  for (const auto& layer : facts.at("layers")) {
    if (!layer.is_object() || !layer.contains("index") ||
        !layer.contains("stateSlots") || !layer.at("stateSlots").is_array())
      deepSeekFailure("state-declaration-facts");
    const auto index = nonnegativeInteger(layer.at("index"));
    if (index >= layerCount)
      deepSeekFailure("state-declaration-facts");
    for (const auto& slot : layer.at("stateSlots")) {
      if (!slot.is_object() || !slot.contains("name") ||
          !slot.at("name").is_string() || !slot.contains("dtype") ||
          !slot.at("dtype").is_string() || !slot.contains("shape"))
        deepSeekFailure("state-declaration-facts");
      const auto name = slot.at("name").get<std::string>();
      if (name.empty() || deepSeekSlotLayer(name, layerCount) != index ||
          !slotsByLayer.at(static_cast<std::size_t>(index)).insert(name).second)
        deepSeekFailure("state-declaration-facts:" + name);
      slotFacts[name] = {slot.at("dtype").get<std::string>(),
                         deepSeekIntegerArray(slot.at("shape"), "state-declaration-shape")};
    }
  }
  for (const auto& role : roleOrder) {
    const auto artifact = roleArtifacts.find(role);
    if (artifact == roleArtifacts.end())
      deepSeekFailure("state-declaration-artifact:" + role);
    std::uint64_t layersBegin = 0;
    std::uint64_t layersEnd = 0;
    bool found = false;
    for (const auto& caseEntry : reference.cases) {
      const auto parsed = caseEntry.second.artifacts.find(artifact->second);
      if (parsed == caseEntry.second.artifacts.end())
        continue;
      layersBegin = parsed->second.layersBegin;
      layersEnd = parsed->second.layersEnd;
      found = true;
      break;
    }
    if (!found || layersEnd <= layersBegin || layersEnd > layerCount)
      deepSeekFailure("state-declaration-span:" + role);
    std::set<std::string> expected;
    for (auto layer = layersBegin; layer < layersEnd; ++layer) {
      const auto& slots = slotsByLayer.at(static_cast<std::size_t>(layer));
      expected.insert(slots.begin(), slots.end());
    }
    const auto owned = declaration.owned.find(role);
    if (owned == declaration.owned.end() || owned->second.empty())
      deepSeekFailure("state-declaration-slot:" + role);
    std::set<std::string> declared;
    for (const auto& physical : owned->second) {
      const auto semantic = declaration.semanticByPhysical.find(physical);
      const auto factsSlot = semantic == declaration.semanticByPhysical.end()
        ? slotFacts.end() : slotFacts.find(semantic->second);
      if (factsSlot == slotFacts.end())
        deepSeekFailure("state-declaration-slot:" + physical);
      declared.insert(semantic->second);
      declaration.dtypeByPhysical[physical] = factsSlot->second.first;
      declaration.shapeByPhysical[physical] = factsSlot->second.second;
    }
    if (declared != expected)
      deepSeekFailure("state-declaration-slot:" + role);
  }
}

/** Reconcile the declared full state set with the reference and the capture.
 *
 * The tensor comparison alone is reference-driven: a declared slot that both
 * the reference and the capture omit would pass. This three-way reconciliation
 * makes the catalog/facts declaration the authority and fails explicitly when
 * the sources disagree, when a declared slot is unaccounted, or when a tensor
 * is classified under the wrong state role. A sealed boundary is the epoch
 * projection of an owned state slot; it has no independent reference tensor and
 * its value is covered by the owned slot that is reconciled here.
 */
DeepSeekStateReconciliation
deepSeekReconcileStateCensus(const std::vector<DeepSeekStateCensusEpoch>& epochs)
{
  DeepSeekStateReconciliation reconciliation;
  reconciliation.epochs = epochs.size();
  const std::set<std::string> declaredClasses{
    "owned", "sealed-boundary", "epoch-boundary"};
  const std::set<std::string> referenceClasses{
    "owned", "shared-tail", "epoch-boundary", "observed-undeclared"};
  const std::set<std::string> captureClasses{
    "owned", "sealed-boundary", "epoch-boundary", "observed-undeclared"};
  NativeJson coverage = NativeJson::array();
  std::set<std::tuple<unsigned, std::string, std::uint64_t>> epochKeys;
  const auto classify = [&] (const std::vector<DeepSeekStateCensusEntry>& entries,
                             const std::set<std::string>& allowed,
                             const std::string& source,
                             std::map<std::string, std::string>& classified) {
    for (const auto& entry : entries) {
      if (allowed.count(entry.classification) == 0) {
        reconciliation.failures.push_back("state-classification-mismatch:" +
          entry.name + ":" + source + "=" + entry.classification);
        continue;
      }
      if (!classified.emplace(entry.name, entry.classification).second)
        reconciliation.failures.push_back("state-census-duplicate:" + source + ":" +
                                          entry.name);
    }
  };
  for (const auto& epoch : epochs) {
    if (!epochKeys.insert(std::make_tuple(epoch.round, epoch.role, epoch.epoch)).second)
      reconciliation.failures.push_back("state-census-epoch-duplicate:" + epoch.role +
        ":round=" + std::to_string(epoch.round) +
        ":epoch=" + std::to_string(epoch.epoch));
    std::map<std::string, std::string> declared, reference, capture;
    classify(epoch.declared, declaredClasses, "declared", declared);
    classify(epoch.reference, referenceClasses, "reference", reference);
    classify(epoch.capture, captureClasses, "capture", capture);
    if (declared.empty() || reference.empty() || capture.empty())
      reconciliation.failures.push_back("state-census-empty:" + epoch.role +
        ":round=" + std::to_string(epoch.round) +
        ":epoch=" + std::to_string(epoch.epoch));
    std::uint64_t declaredOwned = 0, declaredSealed = 0, declaredBoundary = 0;
    std::uint64_t matchedOwned = 0, matchedBoundary = 0, sealedCaptured = 0;
    std::uint64_t sharedTail = 0, observed = 0, observedCaptured = 0;
    for (const auto& [name, classification] : declared) {
      if (classification == "owned") {
        ++declaredOwned;
        const auto referenceEntry = reference.find(name);
        const auto captureEntry = capture.find(name);
        const bool referenced =
          referenceEntry != reference.end() && referenceEntry->second == "owned";
        const bool capturedInState =
          captureEntry != capture.end() && captureEntry->second == "owned";
        if (referenced && capturedInState) {
          ++matchedOwned;
          continue;
        }
        if (!referenced && capturedInState)
          reconciliation.failures.push_back("reference-missing-state:" + name);
        else if (referenced && !capturedInState)
          reconciliation.failures.push_back("capture-missing-state:" + name);
        else
          reconciliation.failures.push_back("unaccounted-declared-state:" + name);
        if (referenceEntry != reference.end() && !referenced)
          reconciliation.failures.push_back("state-classification-mismatch:" + name +
            ":reference=" + referenceEntry->second);
        if (captureEntry != capture.end() && !capturedInState)
          reconciliation.failures.push_back("state-classification-mismatch:" + name +
            ":capture=" + captureEntry->second);
      }
      else if (classification == "sealed-boundary") {
        ++declaredSealed;
        if (reference.count(name) != 0)
          reconciliation.failures.push_back("sealed-boundary-reference-leak:" + name);
        const auto captureEntry = capture.find(name);
        if (captureEntry == capture.end())
          ++reconciliation.sealedBoundaryUncaptured;
        else if (captureEntry->second != "sealed-boundary")
          reconciliation.failures.push_back("state-classification-mismatch:" + name +
            ":capture=" + captureEntry->second);
        else {
          ++sealedCaptured;
          ++reconciliation.sealedBoundaryCaptured;
        }
      }
      else {
        ++declaredBoundary;
        const auto referenceEntry = reference.find(name);
        const auto captureEntry = capture.find(name);
        const bool referenced = referenceEntry != reference.end() &&
          referenceEntry->second == "epoch-boundary";
        const bool capturedInOutput = captureEntry != capture.end() &&
          captureEntry->second == "epoch-boundary";
        if (referenced && capturedInOutput) {
          ++matchedBoundary;
          continue;
        }
        if (!referenced && capturedInOutput)
          reconciliation.failures.push_back("reference-missing-boundary:" + name);
        else if (referenced && !capturedInOutput)
          reconciliation.failures.push_back("capture-missing-boundary:" + name);
        else
          reconciliation.failures.push_back("unaccounted-declared-boundary:" + name);
        if (referenceEntry != reference.end() && !referenced)
          reconciliation.failures.push_back("state-classification-mismatch:" + name +
            ":reference=" + referenceEntry->second);
        if (captureEntry != capture.end() && !capturedInOutput)
          reconciliation.failures.push_back("state-classification-mismatch:" + name +
            ":capture=" + captureEntry->second);
      }
    }
    for (const auto& [name, classification] : reference) {
      if (declared.count(name) != 0)
        continue;
      if (classification == "observed-undeclared") {
        ++observed;
        const auto captureEntry = capture.find(name);
        if (captureEntry != capture.end()) {
          if (captureEntry->second != "observed-undeclared")
            reconciliation.failures.push_back("state-classification-mismatch:" +
              name + ":capture=" + captureEntry->second);
          else
            ++observedCaptured;
        }
      }
      else if (classification == "shared-tail") {
        ++sharedTail;
        if (capture.count(name) != 0)
          reconciliation.failures.push_back("state-classification-mismatch:" + name +
            ":capture=" + capture.at(name));
      }
      else if (classification == "owned")
        reconciliation.failures.push_back("unaccounted-reference-state:" + name);
      else
        reconciliation.failures.push_back("unaccounted-reference-boundary:" + name);
    }
    for (const auto& [name, classification] : capture) {
      if (declared.count(name) != 0 || reference.count(name) != 0)
        continue;
      if (classification == "owned")
        reconciliation.failures.push_back("unaccounted-capture-state:" + name);
      else if (classification == "epoch-boundary")
        reconciliation.failures.push_back("unaccounted-capture-boundary:" + name);
      else if (classification == "sealed-boundary")
        reconciliation.failures.push_back("unaccounted-capture-sealed-boundary:" + name);
      else
        reconciliation.failures.push_back("unaccounted-capture-observation:" + name);
    }
    std::uint64_t referenceOwned = 0, captureOwned = 0;
    std::uint64_t referenceBoundary = 0, captureBoundary = 0;
    for (const auto& [name, classification] : reference) {
      if (classification == "owned") ++referenceOwned;
      else if (classification == "epoch-boundary") ++referenceBoundary;
    }
    for (const auto& [name, classification] : capture) {
      if (classification == "owned") ++captureOwned;
      else if (classification == "epoch-boundary") ++captureBoundary;
    }
    reconciliation.declaredOwned += declaredOwned;
    reconciliation.declaredSealedBoundary += declaredSealed;
    reconciliation.declaredEpochBoundary += declaredBoundary;
    reconciliation.referenceOwned += referenceOwned;
    reconciliation.captureOwned += captureOwned;
    reconciliation.matchedOwned += matchedOwned;
    reconciliation.referenceEpochBoundary += referenceBoundary;
    reconciliation.captureEpochBoundary += captureBoundary;
    reconciliation.matchedEpochBoundary += matchedBoundary;
    reconciliation.sharedTail += sharedTail;
    reconciliation.observedUndeclared += observed;
    reconciliation.observedUndeclaredCaptured += observedCaptured;
    coverage.push_back(NativeJson{
      {"round", epoch.round}, {"role", epoch.role}, {"epoch", epoch.epoch},
      {"declaredOwned", declaredOwned},
      {"declaredSealedBoundary", declaredSealed},
      {"declaredEpochBoundary", declaredBoundary},
      {"referenceOwned", referenceOwned}, {"captureOwned", captureOwned},
      {"matchedOwned", matchedOwned}, {"sharedTail", sharedTail},
      {"sealedBoundaryCaptured", sealedCaptured},
      {"referenceEpochBoundary", referenceBoundary},
      {"captureEpochBoundary", captureBoundary},
      {"matchedEpochBoundary", matchedBoundary},
      {"observedUndeclared", observed},
      {"observedUndeclaredCaptured", observedCaptured}});
  }
  reconciliation.receipt = NativeJson{
    {"schema", "spec272-deepseek-state-reconciliation/1"},
    {"epochs", reconciliation.epochs},
    {"declared", {{"owned", reconciliation.declaredOwned},
                  {"sealedBoundary", reconciliation.declaredSealedBoundary},
                  {"epochBoundary", reconciliation.declaredEpochBoundary}}},
    {"reference", {{"owned", reconciliation.referenceOwned},
                   {"sharedTail", reconciliation.sharedTail},
                   {"epochBoundary", reconciliation.referenceEpochBoundary},
                   {"observedUndeclared", reconciliation.observedUndeclared}}},
    {"capture", {{"owned", reconciliation.captureOwned},
                 {"sealedBoundary", reconciliation.sealedBoundaryCaptured},
                 {"epochBoundary", reconciliation.captureEpochBoundary},
                 {"observedUndeclared", reconciliation.observedUndeclaredCaptured}}},
    {"matched", {{"owned", reconciliation.matchedOwned},
                 {"epochBoundary", reconciliation.matchedEpochBoundary}}},
    {"sealedBoundaryUncaptured", reconciliation.sealedBoundaryUncaptured},
    {"coverage", coverage},
    {"failures", reconciliation.failures},
    {"status", reconciliation.failures.empty() ? "PASS" : "FAIL"}};
  return reconciliation;
}

/** Build the reference-name -> deployment-name map of one DeepSeek run.
 *
 * Only name resolution happens here. The deployment catalog is the authority
 * for every deployed name: physical state names come from
 * ``state_inputs``/``state_outputs``, pipeline handoffs from
 * ``splitter.boundary_outputs``, and the single-role canvas derives the
 * consuming lane of its internal whole-layer cut from the same state tables.
 * Ambiguous, missing or unexpected names fail explicitly.
 */
DeepSeekNameResolution
deepSeekDeploymentNames(const NativeJson& catalog, const NativeJson& splitter,
                        const std::vector<std::string>& roleOrder,
                        const std::map<std::string, std::string>& roleArtifacts,
                        const DeepSeekReference& reference)
{
  if (!catalog.contains("deepseek_v41") ||
      !catalog.contains("state_inputs") ||
      !catalog.contains("state_outputs") ||
      !catalog.at("deepseek_v41").is_object() ||
      !catalog.at("state_inputs").is_object() ||
      !catalog.at("state_outputs").is_object())
    deepSeekFailure("independent-catalog-state");
  const auto& facts = catalog.at("deepseek_v41");
  const auto layerCount = nonnegativeInteger(facts.at("layerCount"));
  const auto& stateInputs = catalog.at("state_inputs");
  const auto& stateOutputs = catalog.at("state_outputs");
  const std::set<std::string> configuredRoles(roleOrder.begin(), roleOrder.end());
  if (stateInputs.size() != configuredRoles.size() ||
      stateOutputs.size() != configuredRoles.size())
    deepSeekFailure("independent-catalog-state-roles");

  struct PhysicalState
  {
    std::string role;
    std::string name;
  };
  std::map<std::string, PhysicalState> statesByTail;
  std::map<std::uint64_t, std::string> laneByLayer;
  std::map<std::uint64_t, std::string> roleByLayer;
  for (const auto& role : configuredRoles) {
    if (!stateInputs.contains(role) || !stateOutputs.contains(role))
      deepSeekFailure("independent-catalog-state-roles");
    const auto& inputs = stateInputs.at(role);
    const auto& outputs = stateOutputs.at(role);
    if (!inputs.is_object() || !outputs.is_object() || inputs.empty() ||
        inputs.size() != outputs.size())
      deepSeekFailure("independent-catalog-state-roles");
    for (auto slot = inputs.begin(); slot != inputs.end(); ++slot) {
      if (!slot.value().is_array() || slot.value().size() != 1 ||
          !slot.value().at(0).is_string())
        deepSeekFailure("independent-catalog-state-name:" + slot.key());
      const auto input = slot.value().at(0).get<std::string>();
      const auto split = deepSeekSplitOwner(input);
      if (!outputs.contains(slot.key()) ||
          !outputs.at(slot.key()).is_array() ||
          outputs.at(slot.key()).size() != 1 ||
          !outputs.at(slot.key()).at(0).is_string() ||
          deepSeekSuccessorBase(outputs.at(slot.key()).at(0).get<std::string>()) !=
            input)
        deepSeekFailure("independent-catalog-state-successor:" + slot.key());
      const auto inserted = statesByTail.emplace(split.second,
        PhysicalState{role, input});
      if (!inserted.second &&
          (inserted.first->second.role != role ||
           inserted.first->second.name != input))
        deepSeekFailure("independent-catalog-state-ambiguous:" + split.second);
      const auto layer = deepSeekSlotLayer(slot.key(), layerCount);
      const auto knownLane = laneByLayer.emplace(layer, split.first);
      if (!knownLane.second && knownLane.first->second != split.first)
        deepSeekFailure("independent-catalog-state-lane:" + slot.key());
      const auto knownOwner = roleByLayer.emplace(layer, role);
      if (!knownOwner.second && knownOwner.first->second != role)
        deepSeekFailure("independent-catalog-state-owner:" + slot.key());
    }
    for (auto slot = outputs.begin(); slot != outputs.end(); ++slot)
      if (!inputs.contains(slot.key()))
        deepSeekFailure("independent-catalog-state-roles");
  }

  std::map<std::string, std::string> artifactRoles;
  for (const auto& [role, artifact] : roleArtifacts)
    if (!artifactRoles.emplace(artifact, role).second)
      deepSeekFailure("independent-reference-artifact:" + artifact);

  DeepSeekNameResolution resolution;
  const auto addTensor = [&] (const std::string& artifactName,
                              const std::string& referenceName,
                              const std::string& role,
                              const std::string& deployed,
                              bool stateOwned,
                              const std::string& label) {
    const auto inserted = resolution.tensors.emplace(
      std::make_pair(artifactName, referenceName),
      DeepSeekDeploymentTensor{role, deployed, stateOwned});
    if (!inserted.second &&
        (inserted.first->second.role != role ||
         inserted.first->second.name != deployed ||
         inserted.first->second.stateOwned != stateOwned))
      deepSeekFailure("independent-tensor-alias:" + label + ":" + referenceName);
  };

  // Persistent state: every reference artifact names the artifact-local owner,
  // while the deployment names the physical lane that owns the tensor. The one
  // shared Engram tail is owned upstream; its downstream export is not a
  // second tensor.
  for (const auto& [artifactName, role] : artifactRoles) {
    bool seen = false;
    for (const auto& caseEntry : reference.cases) {
      const auto artifact = caseEntry.second.artifacts.find(artifactName);
      if (artifact == caseEntry.second.artifacts.end())
        continue;
      seen = true;
      for (const auto& step : artifact->second.steps) {
        for (const auto& tensor : step.tensors) {
          if (tensor.kind != "state")
            continue;
          const auto prefix = artifactName + ".";
          if (tensor.normalized.size() <= prefix.size() ||
              tensor.normalized.compare(0, prefix.size(), prefix) != 0)
            deepSeekFailure("independent-state-name:" + tensor.normalized);
          const auto tail = tensor.normalized.substr(prefix.size());
          const auto state = statesByTail.find(tail);
          if (state == statesByTail.end()) {
            // The frozen reference exports a window cursor for every layer,
            // but the canonical state contract declares only the live cursors.
            // An undeclared cursor is a dead observation: it has no deployed
            // state tensor and is counted, never compared under another name.
            static const std::string cursor = ".window_cursor";
            if (tail.size() <= cursor.size() ||
                tail.compare(tail.size() - cursor.size(), cursor.size(),
                             cursor) != 0)
              deepSeekFailure("independent-state-name:" + tensor.normalized);
            const auto layer = deepSeekSlotLayer(tail, layerCount);
            bool declared = false;
            for (const auto& slot : facts.at("layers").at(
                   static_cast<std::size_t>(layer)).at("stateSlots"))
              declared = declared || slot.value("name", std::string()) == tail;
            if (declared)
              deepSeekFailure("independent-state-name:" + tensor.normalized);
            const auto cursorLane = laneByLayer.find(layer);
            if (cursorLane == laneByLayer.end())
              deepSeekFailure("independent-state-name:" + tensor.normalized);
            const auto cursorRole = roleByLayer.find(layer);
            if (cursorRole == roleByLayer.end())
              deepSeekFailure("independent-state-name:" + tensor.normalized);
            addTensor(artifactName, tensor.normalized, cursorRole->second,
                      cursorLane->second + "." + tail, false, "cursor");
            continue;
          }
          const auto& physical = state->second;
          if (physical.role == role) {
            addTensor(artifactName, tensor.normalized, role, physical.name,
                      true, "state");
            continue;
          }
          // Shared persistent state (the one canonical Engram tail) is owned by
          // the upstream role; the owner's reference artifact must carry the
          // same canonical tensor, so the value is still compared exactly once.
          const auto ownerArtifact = roleArtifacts.at(physical.role);
          bool ownerCompares = false;
          for (const auto& ownerCase : reference.cases) {
            const auto owner = ownerCase.second.artifacts.find(ownerArtifact);
            if (owner == ownerCase.second.artifacts.end())
              continue;
            for (const auto& ownerStep : owner->second.steps)
              for (const auto& ownerTensor : ownerStep.tensors)
                ownerCompares = ownerCompares ||
                  (ownerTensor.kind == "state" &&
                   ownerTensor.normalized == ownerArtifact + "." + tail);
          }
          if (!ownerCompares)
            deepSeekFailure("independent-state-owner:" + tensor.normalized);
          addTensor(artifactName, tensor.normalized, physical.role,
                    physical.name, true, "shared-state");
          resolution.sharedStates.push_back(tensor.normalized + "->" +
                                            physical.name);
        }
      }
    }
    if (!seen)
      deepSeekFailure("independent-reference-artifact:" + artifactName);
  }

  if (!splitter.contains("boundary_outputs") ||
      !splitter.at("boundary_outputs").is_array())
    deepSeekFailure("independent-boundary-alias:catalog");
  std::set<std::string> catalogBoundaries;
  for (const auto& name : splitter.at("boundary_outputs")) {
    if (!name.is_string() || name.get<std::string>().empty() ||
        !catalogBoundaries.insert(name.get<std::string>()).second)
      deepSeekFailure("independent-boundary-alias:catalog");
  }
  std::set<std::string> recordedBoundaries;
  std::set<std::string> mappedDeployedBoundaries;
  if (roleOrder.size() > 1) {
    for (std::size_t index = 0; index + 1 < roleOrder.size(); ++index) {
      const auto& producerRole = roleOrder.at(index);
      const auto& consumerRole = roleOrder.at(index + 1);
      const auto& producerArtifact = roleArtifacts.at(producerRole);
      const auto& consumerArtifact = roleArtifacts.at(consumerRole);
      const auto prefix = producerArtifact + ".epoch_output.";
      for (const auto& caseEntry : reference.cases) {
        const auto artifact = caseEntry.second.artifacts.find(producerArtifact);
        if (artifact == caseEntry.second.artifacts.end())
          deepSeekFailure("independent-reference-artifact:" + producerArtifact);
        for (const auto& step : artifact->second.steps) {
          for (const auto& tensor : step.tensors) {
            if (tensor.kind != "epoch_boundary")
              continue;
            if (tensor.normalized.size() <= prefix.size() ||
                tensor.normalized.compare(0, prefix.size(), prefix) != 0)
              deepSeekFailure("independent-boundary-alias:" +
                              tensor.normalized);
            const auto suffix = tensor.normalized.substr(prefix.size());
            std::string deployed;
            const auto expected = consumerArtifact + ".epoch_input." + suffix;
            if (catalogBoundaries.count(expected) != 0) {
              deployed = expected;
            }
            else {
              // The catalog is the authority; accept another exposing name for
              // the same field only when exactly one consumer input matches.
              const auto field = "." + suffix;
              for (const auto& name : catalogBoundaries) {
                if (name.size() <= field.size() ||
                    name.compare(name.size() - field.size(), field.size(),
                                 field) != 0 ||
                    name.size() <= consumerArtifact.size() ||
                    name.compare(0, consumerArtifact.size() + 1,
                                 consumerArtifact + ".") != 0)
                  continue;
                if (!deployed.empty())
                  deepSeekFailure("independent-boundary-alias:" +
                                  tensor.normalized);
                deployed = name;
              }
              if (deployed.empty())
                deepSeekFailure("independent-boundary-alias:" +
                                tensor.normalized);
            }
            addTensor(producerArtifact, tensor.normalized, producerRole,
                      deployed, false, "boundary");
            mappedDeployedBoundaries.insert(deployed);
            const auto owner = resolution.boundaryOwners.emplace(deployed,
              producerRole);
            if (!owner.second && owner.first->second != producerRole)
              deepSeekFailure("independent-boundary-owner:" + deployed);
            if (recordedBoundaries.insert(tensor.normalized).second)
              resolution.boundaries.emplace_back(tensor.normalized, deployed);
          }
        }
      }
      // The shared Engram tail crosses as a sealed epoch projection with no
      // independent tensor of its own; its value is the owner's state slot
      // asserted above, never a silent comparison gap.
      const auto sealed = consumerArtifact + ".engram_tail.epoch";
      const auto tailState = statesByTail.find("engram_tail");
      if (tailState == statesByTail.end() ||
          tailState->second.role != producerRole)
        deepSeekFailure("independent-boundary-owner:" + sealed);
      if (catalogBoundaries.count(sealed) == 0) {
        const auto observed = consumerArtifact + ".epoch_input.engram_tail";
        const auto owner = resolution.boundaryOwners.find(observed);
        if (owner == resolution.boundaryOwners.end() || owner->second != producerRole)
          deepSeekFailure("independent-boundary-missing:" + observed);
        continue;
      }
      resolution.sealedBoundaries.push_back(sealed);
      const auto sealedOwner =
        resolution.sealedBoundaryOwners.emplace(sealed, producerRole);
      if (!sealedOwner.second && sealedOwner.first->second != producerRole)
        deepSeekFailure("independent-boundary-owner:" + sealed);
    }
    for (const auto& name : catalogBoundaries)
      if (!mappedDeployedBoundaries.count(name) &&
          std::find(resolution.sealedBoundaries.begin(),
                    resolution.sealedBoundaries.end(), name) ==
            resolution.sealedBoundaries.end())
        deepSeekFailure("independent-boundary-unresolved:" + name);
  }
  else {
    // The single-role canvas has no catalog crossing set; its exported epoch
    // handoff is internal. The consuming lane of its one legal whole-layer cut
    // is authoritative for the deployed epoch-input names.
    if (!catalogBoundaries.empty())
      deepSeekFailure("independent-boundary-alias:catalog");
    const auto& cuts = facts.at("legalWholeLayerCuts");
    if (!cuts.is_array() || cuts.size() != 1)
      deepSeekFailure("independent-boundary-cut");
    const auto cut = nonnegativeInteger(cuts.at(0));
    if (cut == 0 || cut >= layerCount)
      deepSeekFailure("independent-boundary-cut");
    const auto producerLane = laneByLayer.find(cut - 1);
    const auto consumerLane = laneByLayer.find(cut);
    if (producerLane == laneByLayer.end() ||
        consumerLane == laneByLayer.end() ||
        producerLane->second == consumerLane->second)
      deepSeekFailure("independent-boundary-lane");
    const auto& role = roleOrder.at(0);
    const auto& artifactName = roleArtifacts.at(role);
    const auto prefix = artifactName + ".epoch_output.";
    for (const auto& caseEntry : reference.cases) {
      const auto artifact = caseEntry.second.artifacts.find(artifactName);
      if (artifact == caseEntry.second.artifacts.end())
        deepSeekFailure("independent-reference-artifact:" + artifactName);
      if (artifact->second.layersBegin != 0 ||
          artifact->second.layersEnd != layerCount)
        deepSeekFailure("independent-boundary-layer-span:" + artifactName);
      for (const auto& step : artifact->second.steps) {
        for (const auto& tensor : step.tensors) {
          if (tensor.kind != "epoch_boundary")
            continue;
          if (tensor.normalized.size() <= prefix.size() ||
              tensor.normalized.compare(0, prefix.size(), prefix) != 0)
            deepSeekFailure("independent-boundary-alias:" + tensor.normalized);
          const auto suffix = tensor.normalized.substr(prefix.size());
          const auto deployed = consumerLane->second + ".epoch_input." + suffix;
          addTensor(artifactName, tensor.normalized, role, deployed, false,
                    "boundary");
          // The single-role canvas produces its internal whole-layer handoff in
          // the one deployment role; the declared-state reconciliation binds the
          // handoff to that role from the unique legal cut above.
          const auto owner = resolution.boundaryOwners.emplace(deployed, role);
          if (!owner.second && owner.first->second != role)
            deepSeekFailure("independent-boundary-owner:" + deployed);
          if (recordedBoundaries.insert(tensor.normalized).second)
            resolution.boundaries.emplace_back(tensor.normalized, deployed);
        }
      }
    }
  }

  // The assembled artifact exposes the result head as the generic output name
  // "logits"; the reference names the exported graph output.
  for (const auto& [artifactName, role] : artifactRoles) {
    for (const auto& caseEntry : reference.cases) {
      const auto artifact = caseEntry.second.artifacts.find(artifactName);
      if (artifact == caseEntry.second.artifacts.end())
        continue;
      for (const auto& step : artifact->second.steps) {
        for (const auto& tensor : step.tensors) {
          if (tensor.kind != "logits")
            continue;
          if (!artifact->second.hasLogits ||
              tensor.normalized != artifactName + ".logits")
            deepSeekFailure("independent-logits-name:" + tensor.normalized);
          addTensor(artifactName, tensor.normalized, role, "logits", false,
                    "logits");
        }
      }
    }
  }
  if (resolution.tensors.empty())
    deepSeekFailure("independent-name-resolution-empty");
  return resolution;
}

/** One role's approved-C5 host-integer audit accumulated over observations.
 *
 * Provider statistics rows are cumulative snapshots: the same request/epoch
 * capture appears in later rows and must be counted once. Each node keeps the
 * maximum element count over every capture, never the first observation.
 */
struct DeepSeekHostIntegerAggregate
{
  std::vector<ndnsf::di::ExecutionEvidence::CpuIntegerMetadataTensor> tensors;
  std::vector<NativeJson> samples;
  std::set<std::tuple<std::string, std::string, std::uint64_t, std::uint64_t>> sampleKeys;
};

void
accumulateDeepSeekHostIntegerObservation(
  std::map<std::string, DeepSeekHostIntegerAggregate>& aggregates,
  unsigned round, const std::string& role,
  const ndnsf::di::ExecutionEvidence& evidence)
{
  auto& aggregate = aggregates[role];
  for (const auto& tensor : evidence.cpuIntegerMetadataTensors) {
    const auto existing = std::find_if(
      aggregate.tensors.begin(), aggregate.tensors.end(),
      [&] (const auto& value) { return value.nodeName == tensor.nodeName; });
    if (existing == aggregate.tensors.end()) {
      aggregate.tensors.push_back(tensor);
      continue;
    }
    if (existing->op != tensor.op || existing->category != tensor.category)
      deepSeekFailure("integer-host-node-identity:role=" + role +
                      ":node=" + tensor.nodeName);
    existing->elements = std::max(existing->elements, tensor.elements);
  }
  // A CUDA Provider whose profile never exposed per-epoch coverage cannot prove
  // the C5 exception; the receipt must not fall back to a single aggregate.
  if (evidence.runnerKind == ndnsf::di::RunnerKind::OnnxRuntimeCuda &&
      evidence.profileCoverage.empty())
    deepSeekFailure("integer-host-profile-coverage-missing:role=" + role);
  for (const auto& coverage : evidence.profileCoverage) {
    // Cumulative snapshots repeat samples. An epoch can also have several
    // distinct entry profiles belonging to the same role.
    if (!aggregate.sampleKeys.emplace(coverage.path, coverage.requestId,
                                       coverage.attemptEpoch, coverage.epoch).second)
      continue;
    aggregate.samples.push_back(NativeJson{
      {"round", round},
      {"requestId", coverage.requestId},
      {"attemptEpoch", coverage.attemptEpoch},
      {"epoch", coverage.epoch},
      {"profilePath", coverage.path},
      {"observedNodes", coverage.observedNodes},
      {"maxElements", coverage.maxElements}});
  }
}

NativeJson
buildDeepSeekIntegerHostReceipt(
  const std::map<std::string, DeepSeekHostIntegerAggregate>& hostIntegerTensors)
{
  NativeJson integerByRole = NativeJson::object();
  std::map<std::string, std::uint64_t> integerCategories;
  std::uint64_t integerTensors = 0;
  std::size_t largestRoleTensorCount = 0;
  std::uint64_t integerMaxElements = 0;
  NativeJson integerCoverage = NativeJson::array();
  std::uint64_t integerProfileSamples = 0;
  std::uint64_t integerCoveredMaxElements = 0;
  std::uint64_t integerWorstMargin = 4096;
  for (const auto& entry : hostIntegerTensors) {
    largestRoleTensorCount = std::max(largestRoleTensorCount, entry.second.tensors.size());
    NativeJson rows = NativeJson::array();
    for (const auto& tensor : entry.second.tensors) {
      ++integerTensors;
      ++integerCategories[tensor.category];
      integerMaxElements = std::max(integerMaxElements, tensor.elements);
      rows.push_back(NativeJson{{"node", tensor.nodeName}, {"op", tensor.op},
                                {"dtype", "integral/bool"},
                                {"category", tensor.category},
                                {"elements", tensor.elements}});
    }
    integerByRole[entry.first] = rows;
    for (const auto& sample : entry.second.samples) {
      ++integerProfileSamples;
      const auto sampleMax = sample.at("maxElements").get<std::uint64_t>();
      integerCoveredMaxElements = std::max(integerCoveredMaxElements, sampleMax);
      integerWorstMargin = std::min(integerWorstMargin, 4096 - sampleMax);
      NativeJson row = sample;
      row["role"] = entry.first;
      row["marginElements"] = 4096 - sampleMax;
      integerCoverage.push_back(std::move(row));
    }
  }
  // The persisted per-node maximum must match the worst capture across every
  // request/epoch; a first-observation-only aggregate is rejected here.
  if (integerTensors != 0 && integerMaxElements != integerCoveredMaxElements)
    deepSeekFailure("integer-host-aggregate-under-reported");
  if (largestRoleTensorCount > 1024)
    deepSeekFailure("integer-host-role-tensor-count");
  NativeJson integerCategoryReceipt = NativeJson::object();
  for (const auto& entry : integerCategories)
    integerCategoryReceipt[entry.first] = entry.second;
  return NativeJson{
    {"status", "APPROVED_EXCEPTION"},
    {"contract", "bounded integer control/index/cursor/state host exception"},
    {"limits", {{"maxElementsPerTensor", 4096}, {"maxTensors", 1024},
                {"tensorCountScope", "provider-role"}}},
    {"observed", {{"tensors", integerTensors},
                  {"maxElements", integerMaxElements},
                  {"categories", integerCategoryReceipt},
                  {"marginElements", 4096 - integerMaxElements},
                  {"marginTensors", 1024 - largestRoleTensorCount},
                  {"profileSamples", integerProfileSamples},
                  {"worstSampleMarginElements", integerWorstMargin}}},
    {"coverage", integerCoverage},
    {"byRole", integerByRole},
    {"integerToFloatConversion", "CUDA_CAST_ONLY"}};
}

NativeJson
projectedRequester(const NativeJson& config)
{
  auto expectedRequester = config.at("requester");
  if (expectedRequester.contains("model_input") &&
      expectedRequester.at("model_input").value("mode", "") == "source-cache") {
    const auto& input = expectedRequester.at("model_input");
    expectedRequester["cache_compatibility"] = NativeJson{
      {"enabled", true}, {"source_directory", input.at("source_directory")},
      {"source_namespace", input.at("source_namespace")}};
    expectedRequester.erase("model_input");
  }
  return expectedRequester;
}

NativeJson
validateIndependentDeepSeekDeployment(
  const std::filesystem::path& root, const NativeJson& config, const NativeJson& state,
  const std::string& boot, const std::string& digest, const std::string& requesterId,
  const std::filesystem::path& requesterRoot, const NativeJson& requesterConfig,
  const std::map<std::string, NativeJson>& roleReceipts,
  const std::filesystem::path& referenceIndexPath, bool continueOnMismatch,
  bool requireDistributedGpu)
{
  if (referenceIndexPath.empty())
    deepSeekFailure("independent-reference-required");
  // A Slurm allocation keeps each actor's configuration, runtime state and
  // receipt under its own runtime directory instead of the operation root.
  // The independent-request branch resolves every evidence path through that
  // same layout and validates the per-role allocation receipt, exactly like the
  // conversation branch, so no host-only assumption leaks into the tensor
  // comparison.
  const bool slurm = state.contains("job_id");
  const auto deploymentId = config.at("deployment_id").get<std::string>();
  const auto actorRoot = [&] (const std::string& id) -> std::filesystem::path {
    return slurm ? root / "actors" / id / "runtime" / deploymentId : root;
  };
  const auto roleReceipt = [&] (const std::string& id) -> const NativeJson& {
    const auto found = roleReceipts.find(id);
    if (!slurm || found == roleReceipts.end())
      deepSeekFailure("independent-role-receipt:" + id);
    return found->second;
  };
  const std::string requesterHost = slurm
    ? roleReceipt(requesterId).at("host").get<std::string>() : "";
  const auto& request = requesterConfig.at("request");
  if (!request.contains("independent_requests") ||
      !request.at("independent_requests").is_boolean() ||
      request.at("independent_requests") != true)
    deepSeekFailure("independent-requests-marker");
  // This branch accepts one Provider per role on one shared node.
  // A caller that requires distributed GPU nodes
  // must fail explicitly instead of treating a same-host run as qualified.
  if (requireDistributedGpu)
    deepSeekFailure("independent-distributed-gpu-unsupported");
  if (request.value("generation_mode", "") != "TOKEN_STREAMING")
    deepSeekFailure("independent-generation-mode");
  if (requesterConfig.contains("conversation") || requesterConfig.contains("kv_handoff"))
    deepSeekFailure("independent-conversation-or-handoff");
  if (!requesterConfig.contains("statistics_file") ||
      !requesterConfig.at("statistics_file").is_string())
    deepSeekFailure("independent-statistics-file");
  const auto& turns = requesterConfig.at("turns");
  if (!turns.is_array() || turns.size() != 2)
    deepSeekFailure("independent-turn-count");
  for (const auto& turn : turns) {
    if (!turn.is_object())
      deepSeekFailure("independent-turn-shape");
    for (const auto* field : {"input_file", "options_file", "output_file"}) {
      if (!turn.contains(field) || !turn.at(field).is_string() ||
          turn.at(field).get<std::string>().empty())
        deepSeekFailure("independent-turn-fields");
    }
    for (const auto* field : {"conversation_id", "parent_state_file",
                              "parent_checkpoint_digest", "checkpoint_output_file",
                              "parent_context_epoch"}) {
      if (turn.contains(field))
        deepSeekFailure("independent-turn-conversation-fields");
    }
  }
  if (!requesterConfig.contains("fixed_placement"))
    deepSeekFailure("independent-placement-required");
  const auto& placement = requesterConfig.at("fixed_placement").at("role_providers");
  if (!placement.is_object() || placement.empty())
    deepSeekFailure("independent-placement");
  std::map<std::string, std::string> roleProviders;
  for (auto entry = placement.begin(); entry != placement.end(); ++entry) {
    if (!entry.value().is_string() || entry.value().get<std::string>().empty())
      deepSeekFailure("independent-placement");
    roleProviders.emplace(entry.key(), entry.value().get<std::string>());
  }
  if (!requesterConfig.contains("catalog") ||
      !requesterConfig.at("catalog").contains("splitter") ||
      !requesterConfig.at("catalog").contains("state_inputs") ||
      !requesterConfig.at("catalog").contains("state_outputs"))
    deepSeekFailure("independent-catalog");
  const auto& catalog = requesterConfig.at("catalog");
  const auto& splitter = catalog.at("splitter");
  if (splitter.value("kind", "") != "DEEPSEEK_V41")
    deepSeekFailure("independent-catalog-family");
  const auto& catalogRoles = splitter.at("roles");
  if (!catalogRoles.is_array() || catalogRoles.empty() || catalogRoles.size() > 2)
    deepSeekFailure("independent-catalog-roles");
  std::vector<std::string> roleOrder;
  for (const auto& role : catalogRoles) {
    if (!role.is_string())
      deepSeekFailure("independent-catalog-roles");
    roleOrder.push_back(role.get<std::string>());
  }
  const auto rankQualification = catalog.contains("rank_source")
    ? deepSeekRankQualification(catalog, roleOrder)
    : std::map<std::string, DeepSeekRankQualification>{};
  if (roleProviders.size() != (rankQualification.empty() ? roleOrder.size()
                                                        : rankQualification.size()))
    deepSeekFailure("independent-catalog-roles");
  std::map<std::string, std::string> stateRoleByProviderRole;
  for (const auto& role : roleOrder) {
    const auto physical = rankQualification.empty() ? role : role + "/Tensor/Rank/0";
    if (!roleProviders.count(physical) || !stateRoleByProviderRole.emplace(physical, role).second)
      deepSeekFailure("independent-catalog-roles");
  }
  for (const auto& [role, qualification] : rankQualification) {
    if (!roleProviders.count(role) || qualification.outputs.empty())
      deepSeekFailure("independent-catalog-rank:" + role);
  }
  // The requester configuration written to evidence must be the frozen
  // deployment configuration with only its derived runtime paths removed.
  auto boundRequester = requesterConfig;
  auto expectedRequester = projectedRequester(config);
  const auto requesterStatisticsPath =
    requesterConfig.at("statistics_file").get<std::string>();
  if (!config.at("requester").contains("statistics_file")) {
    if (std::filesystem::path(requesterStatisticsPath) !=
        requesterRoot / (requesterId + "-statistics.jsonl"))
      deepSeekFailure("independent-statistics-path");
    boundRequester.erase("statistics_file");
  }
  if (expectedRequester != boundRequester)
    deepSeekFailure("independent-requester-configuration");

  DeepSeekReference reference;
  loadDeepSeekReference(referenceIndexPath, reference);

  // Request plan: exactly two turns, distinct requestIds, completion order.
  const auto requester = readStatistics(requesterStatisticsPath,
    "ndnsf-di-native-requester-statistics-v1", 2, false);
  std::vector<std::string> requestIds;
  std::vector<std::string> requestPlans;
  std::uint64_t previousFinish = 0;
  for (unsigned round = 0; round < 2; ++round) {
    const auto& row = requester.requests.at(round);
    const auto requestId = row.at("requestId").get<std::string>();
    const auto plan = row.at("planDigest").get<std::string>();
    if (nonnegativeInteger(row.at("turn")) != round || row.at("completed") != true ||
        requestId.empty() || plan.empty() ||
        std::find(requestIds.begin(), requestIds.end(), requestId) != requestIds.end())
      deepSeekFailure("independent-request-statistics:turn=" + std::to_string(round));
    const auto interval = *statisticsInterval(row, "startedSteadyNs", "finishedSteadyNs");
    if (round != 0 && interval.first < previousFinish)
      deepSeekFailure("independent-request-order");
    previousFinish = interval.second;
    if (row.value("streaming", false) != true ||
        row.value("terminalSeen", false) != true ||
        row.value("checkpointWritten", true) != false)
      deepSeekFailure("independent-request-progress:turn=" + std::to_string(round));
    requestIds.push_back(requestId);
    requestPlans.push_back(plan);
  }

  // Provider statistics: every configured Provider serves exactly one fixed
  // role and exactly one request row per turn.
  struct ProviderEvidence
  {
    std::string actor;
    std::string identity;
    std::string statisticsPath;
    std::string host;
    std::vector<std::string> admittedDevices;
    StatisticsRows rows;
  };
  std::vector<ProviderEvidence> providers;
  std::set<std::string> providerIdentities;
  std::set<std::string> admittedGpuUuids;
  for (const auto& actor : config.at("actors")) {
    if (actor.at("kind") != "provider")
      continue;
    const auto id = actor.at("id").get<std::string>();
    const auto identity = actor.at("identity").get<std::string>();
    if (!providerIdentities.insert(identity).second)
      deepSeekFailure("independent-provider-identity");
    const auto roleCount = std::count_if(roleProviders.begin(), roleProviders.end(),
      [&] (const auto& entry) { return entry.second == identity; });
    if (roleCount != 1)
      deepSeekFailure("independent-provider-role-count");
    ProviderEvidence evidence;
    evidence.actor = id;
    evidence.identity = identity;
    evidence.statisticsPath = actor.contains("parameters")
      ? actor.at("parameters").value("statistics-file",
          (actorRoot(id) / (id + "-statistics.jsonl")).string())
      : (actorRoot(id) / (id + "-statistics.jsonl")).string();
    evidence.rows = readStatistics(evidence.statisticsPath,
      "ndnsf-di-native-request-statistics-v1", 2, true, false, 1);
    // The GPU/process proof resolves the Provider's launch row by this actor id;
    // leaving it empty made every Slurm independent run fail at
    // deployment-gpu-execution-binding before any tensor was compared.
    evidence.rows.actor = id;
    if (evidence.rows.provider != identity)
      deepSeekFailure("independent-provider-identity");
    if (slurm) {
      // The allocation receipt binds the host and the exact admitted GPU
      // identities of this Provider process; a CPU-run role has no devices.
      const auto& receipt = roleReceipt(id);
      evidence.host = receipt.at("host").get<std::string>();
      if (evidence.host.empty() || !matchesHost(requesterHost, evidence.host))
        deepSeekFailure("independent-provider-host:" + id);
      if (!actor.at("resources").at("gpu_devices").empty())
        evidence.admittedDevices =
          validateGpuAdmission(root, state, config, actor, receipt);
      if (evidence.admittedDevices.empty())
        deepSeekFailure("independent-provider-gpu-missing:" + id);
      for (const auto& uuid : evidence.admittedDevices) {
        if (!admittedGpuUuids.insert(uuid).second)
          deepSeekFailure("independent-provider-gpu-reused:" + id);
      }
    }
    providers.push_back(std::move(evidence));
  }
  if (providers.size() != roleProviders.size())
    deepSeekFailure("independent-provider-coverage");

  std::vector<DeepSeekRoleObservation> observations;
  for (unsigned round = 0; round < 2; ++round) {
    std::map<std::string, std::string> observedPlacement;
    for (auto& provider : providers) {
      const auto& row = provider.rows.requests.at(round);
      validateProviderStatistics(provider.rows, row, requestIds.at(round),
                                 requestPlans.at(round), provider.identity);
      const auto role = row.at("role").get<std::string>();
      if (role.empty() || !roleProviders.count(role) ||
          roleProviders.at(role) != provider.identity ||
          !observedPlacement.emplace(role, provider.identity).second)
        deepSeekFailure("independent-role-placement:turn=" + std::to_string(round));
      if (slurm) {
        // The admitted GPU, the CUDA device identity and the native process of
        // this Provider request must be the ones the allocation receipt recorded;
        // a CPU fallback or a shared device fails closed here.
        const auto& receipt = roleReceipt(provider.actor);
        validateGpuExecution(row, provider.rows, round, receipt,
                             provider.admittedDevices);
        const auto interval = *statisticsInterval(row, "startedSteadyNs", "finishedSteadyNs");
        const auto requesterInterval = *statisticsInterval(
          requester.requests.at(round), "startedSteadyNs", "finishedSteadyNs");
        // The backend work produces the Requester's result. The Provider may
        // still be draining a terminal edge or recording its completion.
        const auto lastCall = *statisticsInterval(
          row.at("runtimeMetrics").back().at("lastBackendExecution"),
          "startedSteadyNs", "finishedSteadyNs");
        if (interval.first < requesterInterval.first ||
            lastCall.second > requesterInterval.second)
          deepSeekFailure("independent-provider-request-window:role=" + role +
                          ":turn=" + std::to_string(round));
      }
      DeepSeekRoleObservation observation;
      observation.round = round;
      observation.role = role;
      observation.providerIdentity = provider.identity;
      observation.providerActor = provider.actor;
      observation.statisticsPath = provider.statisticsPath;
      observation.providerBootId = provider.rows.boot;
      observation.row = &row;
      observations.push_back(std::move(observation));
    }
    if (observedPlacement.size() != roleProviders.size())
      deepSeekFailure("independent-role-coverage:turn=" + std::to_string(round));
  }

  // A single source-defined stage exports one whole artifact; a two-stage
  // split exports the reference's stage artifacts in splitter order.
  std::map<std::string, std::string> roleArtifacts;
  for (std::size_t index = 0; index < roleOrder.size(); ++index) {
    roleArtifacts.emplace(roleOrder[index],
      roleOrder.size() == 1 ? "full" : "role" + std::to_string(index));
  }
  const auto nameResolution =
    deepSeekDeploymentNames(catalog, splitter, roleOrder, roleArtifacts,
                            reference);

  struct TurnEvidence
  {
    std::vector<std::int64_t> inputTokens;
    std::vector<std::int64_t> outputTokens;
    std::uint64_t generatedTokens = 0;
    std::uint64_t epochs = 0;
    NativeJson options;
    std::vector<std::string> stateInputs;
    std::string caseName;
  };
  std::vector<TurnEvidence> turnEvidence;
  std::set<std::string> caseNames;
  std::set<std::string> generationIds;
  for (unsigned round = 0; round < 2; ++round) {
    const auto& turn = turns.at(round);
    const auto optionsPath = deepSeekTurnPath(requesterRoot, turn.at("options_file"));
    const auto outputPath = deepSeekTurnPath(requesterRoot, turn.at("output_file"));
    const auto inputPath = deepSeekTurnPath(requesterRoot, turn.at("input_file"));
    const auto options = readJson(optionsPath);
    const auto output = readJson(outputPath);
    // Independent requests have no checkpoint pass, so the conversation
    // statistic branch of validateGenerationOutput does not apply; the same
    // streaming/event facts are checked explicitly below.
    const auto generation = validateGenerationOutput(request, options, output, true,
                                                    nullptr);
    if (nonnegativeInteger(requester.requests.at(round).at("observedEvents")) !=
        generation.at("generatedTokens").get<std::uint64_t>())
      deepSeekFailure("independent-stream-statistics:turn=" + std::to_string(round));
    if (options.value("outputMode", "") != "TOKEN_STREAMING" ||
        options.value("tokenInputName", "") != "input_ids" ||
        options.value("useCache", false) != true ||
        !options.contains("sampling") || !options.at("sampling").is_object() ||
        options.at("sampling").value("mode", "") != "Greedy" ||
        options.at("sampling").value("temperature", -1.0) != 0.0 ||
        options.at("sampling").value("topK", -1) != 1 ||
        !options.contains("generationId") || !options.at("generationId").is_string() ||
        options.at("generationId").get<std::string>().empty())
      deepSeekFailure("independent-generation-options:turn=" + std::to_string(round));
    if (!generationIds.insert(options.at("generationId").get<std::string>()).second)
      deepSeekFailure("independent-generation-id");
    TurnEvidence evidence;
    evidence.options = options;
    evidence.generatedTokens = generation.at("generatedTokens").get<std::uint64_t>();
    const auto& stateInputs = options.at("stateInputNames");
    if (!stateInputs.is_array() || stateInputs.empty())
      deepSeekFailure("independent-state-contract:turn=" + std::to_string(round));
    for (const auto& name : stateInputs) {
      if (!name.is_string() || name.get<std::string>().empty())
        deepSeekFailure("independent-state-contract:turn=" + std::to_string(round));
      evidence.stateInputs.push_back(name.get<std::string>());
    }
    // Input bundle: exactly one int64 input_ids tensor and no other inputs.
    const auto bytes = deepSeekReadBinary(inputPath, 16ULL << 20, "turn-input");
    const auto tensors = ndnsf::di::decodeTensorBundle(
      std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
    unsigned inputTensors = 0;
    for (const auto& tensor : tensors) {
      if (tensor.name != "input_ids")
        continue;
      ++inputTensors;
      if (tensor.elementType != ndnsf::di::TensorElementType::Int64 ||
          tensor.shape.size() != 2 || tensor.shape.front() != 1 ||
          tensor.shape.back() <= 0 ||
          tensor.payload.size() != static_cast<std::size_t>(tensor.shape.back()) * 8)
        deepSeekFailure("independent-input-layout:turn=" + std::to_string(round));
      for (std::size_t offset = 0; offset < tensor.payload.size(); offset += 8) {
        std::uint64_t token = 0;
        for (unsigned byte = 0; byte < 8; ++byte)
          token |= std::uint64_t(tensor.payload[offset + byte]) << (byte * 8);
        if (token > INT64_MAX)
          deepSeekFailure("independent-input-token");
        evidence.inputTokens.push_back(static_cast<std::int64_t>(token));
      }
    }
    if (inputTensors != 1)
      deepSeekFailure("independent-input-count:turn=" + std::to_string(round));
    if (!output.contains("tokenIds") || !output.at("tokenIds").is_array() ||
        output.at("tokenIds").size() != evidence.generatedTokens)
      deepSeekFailure("independent-output-count:turn=" + std::to_string(round));
    for (const auto& token : output.at("tokenIds"))
      evidence.outputTokens.push_back(token.get<std::int64_t>());
    // Case selection is by the frozen prompt tokens, not by a caller-provided
    // name: the deployed workload has to match one independent reference case.
    const DeepSeekReferenceCase* matched = nullptr;
    for (const auto& candidate : reference.cases) {
      if (candidate.second.prompt != evidence.inputTokens)
        continue;
      if (matched)
        deepSeekFailure("independent-reference-case-ambiguous");
      matched = &candidate.second;
    }
    if (!matched)
      deepSeekFailure("independent-reference-case-missing:turn=" + std::to_string(round));
    if (matched->expectedTokens != evidence.outputTokens)
      deepSeekFailure("independent-token-mismatch:turn=" + std::to_string(round));
    evidence.epochs = matched->expectedTokens.size();
    if (evidence.generatedTokens != evidence.epochs)
      deepSeekFailure("independent-reference-output-count");
    evidence.caseName = matched->name;
    if (!caseNames.insert(matched->name).second)
      deepSeekFailure("independent-reference-case-reused");
    for (const auto& [artifact, parsedArtifact] : matched->artifacts) {
      if (parsedArtifact.steps.size() != evidence.epochs)
        deepSeekFailure("independent-reference-step-count:case=" + matched->name +
                        ":artifact=" + artifact);
      for (const auto& step : parsedArtifact.steps) {
        if (step.seq != (step.step == 0 ? evidence.inputTokens.size() : 1U))
          deepSeekFailure("independent-reference-step-input:case=" + matched->name);
      }
    }
    turnEvidence.push_back(std::move(evidence));
  }

  // Approved C5 exception evidence: each Provider's admitted host integer
  // control/state tensors are listed for the qualification receipt. Provider
  // statistics rows are cumulative snapshots, so the audit aggregates per role
  // with a per-node maximum and keeps every request/epoch profile sample; a
  // later request extends the coverage instead of replacing the earlier one.
  std::map<std::string, DeepSeekHostIntegerAggregate> hostIntegerTensors;
  // Provider execution evidence: each observation is the actual process the
  // deployment launched for that role, and it executed this request's lineage.
  for (const auto& observation : observations) {
    const auto& row = *observation.row;
    if (!row.contains("finalExecutionEvidence") ||
        row.at("finalExecutionEvidence").is_null())
      deepSeekFailure("independent-execution-evidence:role=" + observation.role);
    const auto evidence =
      ndnsf::di::executionEvidenceFromJson(row.at("finalExecutionEvidence").dump());
    accumulateDeepSeekHostIntegerObservation(
      hostIntegerTensors, observation.round, observation.role, evidence);
    // A Slurm allocation records the native Provider process in the role receipt
    // (the host launcher's own `proof` pid is the allocation step, not the
    // Provider). Single-host operation keeps the operation's launch records.
    const auto& launchReceipt = slurm ? roleReceipt(observation.providerActor) : state;
    const auto& launches = launchReceipt.at("launches");
    const char* processProof = slurm &&
      launchReceipt.at("cleanup_scope") == "HOST_AND_NATIVE_PROCESS_GROUPS"
        ? "namespace_proof" : "proof";
    const auto launch = std::find_if(launches.begin(), launches.end(),
      [&] (const auto& item) { return item.at("id") == observation.providerActor; });
    const auto admittedModel = row.at("admittedModelDigest").get<std::string>();
    const auto admittedArtifact = row.at("admittedArtifactDigest").get<std::string>();
    const auto artifact = evidence.artifactDigests.find(observation.role);
    if (launch == launches.end() || evidence.processId == 0 ||
        evidence.processId != nonnegativeInteger(launch->at(processProof).at("pid")) ||
        admittedModel.empty() || admittedArtifact.empty() ||
        evidence.providerName != observation.providerIdentity ||
        evidence.providerBootId != observation.providerBootId ||
        evidence.requestId != requestIds.at(observation.round) ||
        evidence.planDigest != requestPlans.at(observation.round) ||
        evidence.attemptEpoch != nonnegativeInteger(row.at("attemptEpoch")) ||
        !evidence.realCompute || !evidence.executionCompleted ||
        evidence.exactForwardCacheHit || evidence.modelDigest != admittedModel ||
        artifact == evidence.artifactDigests.end() ||
        artifact->second != admittedArtifact ||
        evidence.roles != std::vector<std::string>{observation.role})
      deepSeekFailure("independent-execution-evidence:role=" + observation.role);
    if (slurm) {
      // The per-role receipt must prove this exact request row executed in the
      // same allocation; reading it here (not only the operation launches) keeps
      // the tensor comparison bound to the deployed container process.
      const auto& receiptLaunches = launchReceipt.at("launches");
      if (receiptLaunches.empty() ||
          launchReceipt.at("boot_id") != boot ||
          launchReceipt.at("configuration_sha256") != digest)
        deepSeekFailure("independent-role-receipt-binding:" + observation.role);
    }
    if (nonnegativeInteger(row.at("epochsExecuted")) !=
        turnEvidence.at(observation.round).epochs)
      deepSeekFailure("independent-epoch-count:role=" + observation.role);
  }
  for (unsigned round = 0; round < 2; ++round) {
    unsigned publishers = 0;
    for (const auto& observation : observations) {
      if (observation.round != round)
        continue;
      const auto events = nonnegativeInteger(observation.row->at("eventsPublished"));
      if (events != 0) {
        ++publishers;
        if (events != turnEvidence.at(round).generatedTokens)
          deepSeekFailure("independent-event-count");
      }
    }
    if (publishers != 1)
      deepSeekFailure("independent-event-coverage");
  }

  // Captures: bounded, private, and bound to the authenticated request,
  // role, epoch and session of the Provider statistics.
  std::map<std::tuple<unsigned, std::string, std::uint64_t, std::string>,
           DeepSeekCapturedTensor> captured;
  decltype(captured) rankCaptures;
  std::map<std::string, std::uint64_t> requestCaptureBytes;
  std::uint64_t captureRecords = 0;
  for (const auto& provider : providers) {
    std::vector<std::pair<NativeJson, std::uint64_t>> records;
    deepSeekLoadCaptureDirectory(
      std::filesystem::path(provider.statisticsPath + ".kv-complete"),
      provider.identity, records);
    for (auto& [document, bytes] : records) {
      ++captureRecords;
      const auto& record = document.at("record");
      if (!record.is_object() || !record.contains("requestId") ||
          !record.at("requestId").is_string() || !record.contains("role") ||
          !record.at("role").is_string() || !record.contains("providerBootId") ||
          !record.contains("attemptEpoch") || !record.contains("inferenceEpoch") ||
          !record.contains("sessionId") || !record.contains("planDigest") ||
          !record.contains("transitionKind") ||
          !record.contains("logicalPrefixTokenCount"))
        deepSeekFailure("independent-capture-fields");
      const auto requestId = record.at("requestId").get<std::string>();
      const auto round = static_cast<unsigned>(
        std::find(requestIds.begin(), requestIds.end(), requestId) - requestIds.begin());
      if (round >= requestIds.size())
        deepSeekFailure("independent-capture-request");
      const auto observation = std::find_if(observations.begin(), observations.end(),
        [&] (const auto& item) {
          return item.round == round && item.providerIdentity == provider.identity;
        });
      if (observation == observations.end())
        deepSeekFailure("independent-capture-provider");
      const auto& row = *observation->row;
      const auto epoch = nonnegativeInteger(record.at("inferenceEpoch"));
      const auto transition = record.at("transitionKind").get<std::string>();
      if (record.at("role") != observation->role ||
          record.at("providerBootId") != provider.rows.boot ||
          record.at("attemptEpoch") != row.at("attemptEpoch") ||
          record.at("planDigest") != requestPlans.at(round) ||
          epoch >= nonnegativeInteger(row.at("epochsExecuted")) ||
          record.at("sessionId") != row.at("runtimeMetrics").at(epoch)
            .at("lastBackendExecution").at("sessionId") ||
          nonnegativeInteger(record.at("logicalPrefixTokenCount")) !=
            nonnegativeInteger(row.at("cacheObservations").at(epoch)
              .at("representedPrefixTokenCount")) ||
          transition != (epoch == 0 ? "PREFILL" : "DECODE"))
        deepSeekFailure("independent-capture-binding:role=" + observation->role +
                        ":epoch=" + std::to_string(epoch));
      auto& requestBytes = requestCaptureBytes[requestId];
      requestBytes += bytes;
      if (requestBytes > MAX_DEEPSEEK_CAPTURE_REQUEST_BYTES)
        deepSeekFailure("independent-capture-request-bound:turn=" + std::to_string(round));
      const bool stateChannel = record.contains("tensors") && !record.contains("logits");
      if (stateChannel == record.contains("logits"))
        deepSeekFailure("independent-capture-channel");
      const auto& array = stateChannel ? record.at("tensors") : record.at("logits");
      if (!array.is_array() || array.empty() || array.size() > 256)
        deepSeekFailure("independent-capture-channel-size");
      if (!stateChannel && array.size() != 1)
        deepSeekFailure("independent-capture-output-size");
      for (const auto& tensor : array) {
        DeepSeekCapturedTensor parsed;
        if (!tensor.is_object() || !tensor.contains("inputName") ||
            !tensor.at("inputName").is_string() || !tensor.contains("elementType") ||
            !tensor.at("elementType").is_string() || !tensor.contains("shape") ||
            !tensor.contains("values") || !tensor.at("values").is_array())
          deepSeekFailure("independent-capture-tensor");
        parsed.rawName = tensor.at("inputName").get<std::string>();
        parsed.dtype = tensor.at("elementType").get<std::string>();
        parsed.shape = deepSeekIntegerArray(tensor.at("shape"), "capture-shape");
        if (parsed.rawName.empty() || parsed.rawName.size() > 1024 ||
            deepSeekShapeElements(parsed.shape, parsed.rawName) !=
              tensor.at("values").size())
          deepSeekFailure("independent-capture-shape:" + parsed.rawName);
        if (parsed.dtype != "float32" && parsed.dtype != "float16" && parsed.dtype != "bfloat16" &&
            parsed.dtype != "int64" && parsed.dtype != "int32" &&
            !(parsed.dtype == "bool" && !stateChannel))
          deepSeekFailure("independent-capture-dtype:" + parsed.rawName);
        for (const auto& value : tensor.at("values")) {
          if (!value.is_number())
            deepSeekFailure("independent-capture-value:" + parsed.rawName);
          const auto number = value.get<double>();
          if (!std::isfinite(number))
            deepSeekFailure("independent-capture-value:" + parsed.rawName);
          parsed.values.push_back(number);
        }
        parsed.channel = stateChannel ? "state" : "output";
        parsed.round = round;
        const auto rank = rankQualification.find(observation->role);
        if (!stateChannel && rank != rankQualification.end() &&
            rank->second.outputs.count(parsed.rawName) != 0) {
          parsed.role = observation->role;
          const auto key = std::make_tuple(round, parsed.role, epoch, parsed.rawName);
          if (!rankCaptures.emplace(key, std::move(parsed)).second)
            deepSeekFailure("independent-rank-capture-duplicate:" + std::get<3>(key));
          continue;
        }
        const auto owner = stateRoleByProviderRole.find(observation->role);
        if (owner == stateRoleByProviderRole.end())
          deepSeekFailure("independent-rank-capture-unexpected:" + parsed.rawName);
        parsed.role = owner->second;
        parsed.epoch = epoch;
        if (stateChannel) {
          const auto& allowed = turnEvidence.at(round).stateInputs;
          if (std::find(allowed.begin(), allowed.end(), parsed.rawName) == allowed.end())
            deepSeekFailure("independent-capture-state-owner:" + parsed.rawName +
                            ":role=" + observation->role);
          const auto& catalogStates = catalog.at("state_inputs").at(parsed.role);
          bool catalogOwned = false;
          for (auto slot = catalogStates.begin(); slot != catalogStates.end(); ++slot)
            for (const auto& name : slot.value())
              catalogOwned = catalogOwned || name == parsed.rawName;
          if (!catalogOwned)
            deepSeekFailure("independent-capture-state-owner:" + parsed.rawName +
                            ":role=" + observation->role);
        }
        const auto key = std::make_tuple(round, parsed.role, epoch,
                                         deepSeekNormalizedName(parsed.rawName));
        if (!captured.emplace(key, std::move(parsed)).second)
          deepSeekFailure("independent-capture-duplicate:role=" + observation->role +
                          ":epoch=" + std::to_string(epoch));
      }
    }
  }
  if (captured.empty())
    deepSeekFailure("independent-capture-empty");

  // Numeric comparison against the independent NumPy reference. Diagnostic
  // mode continues past element mismatches to report the complete census; the
  // receipt still FAILs and the process still exits non-zero.
  DeepSeekComparison comparison;
  std::vector<std::string> mismatches;
  std::set<std::tuple<unsigned, std::string, std::uint64_t, std::string>> consumed;
  decltype(consumed) consumedRanks;
  std::uint64_t noHitRows = 0;
  std::vector<DeepSeekRoleObservation> stateObservations;
  for (const auto& physical : observations) {
    if (const auto owner = stateRoleByProviderRole.find(physical.role);
        owner != stateRoleByProviderRole.end()) {
      auto observation = physical;
      observation.role = owner->second;
      stateObservations.push_back(std::move(observation));
    }
    const auto rank = rankQualification.find(physical.role);
    if (rank == rankQualification.end())
      continue;
    if (!stateRoleByProviderRole.count(physical.role) && physical.row->at("stoppedByUpstream") != true)
      deepSeekFailure("independent-rank-drain:" + physical.role);
    const auto& qualification = rank->second;
    const auto& turn = turnEvidence.at(physical.round);
    const auto& artifacts = reference.cases.at(turn.caseName).artifacts;
    const auto found = artifacts.find(qualification.artifact);
    if (found == artifacts.end() ||
        "sha256:" + found->second.onnxSha256 != catalog.at("rank_source").at("digest") ||
        found->second.layersBegin != qualification.layersBegin ||
        found->second.layersEnd != qualification.layersEnd)
      deepSeekFailure("independent-rank-reference:" + physical.role);
    for (const auto& step : found->second.steps) {
      const auto epoch = step.step;
      const auto context = "role=" + physical.role + ":epoch=" + std::to_string(epoch);
      const auto input = epoch == 0 ? turn.inputTokens :
        std::vector<std::int64_t>{turn.outputTokens.at(epoch - 1)};
      if (step.inputIds != input || step.tensors.size() != qualification.outputs.size())
        deepSeekFailure("independent-rank-reference-coverage:" + context);
      for (const auto& tensor : step.tensors) {
        if (tensor.kind != "rank_output" || !qualification.outputs.count(tensor.name))
          deepSeekFailure("independent-rank-port-unexpected:" + tensor.name + ":" + context);
        const auto key = std::make_tuple(physical.round, physical.role, epoch, tensor.name);
        const auto observation = rankCaptures.find(key);
        if (observation == rankCaptures.end() || !consumedRanks.insert(key).second)
          deepSeekFailure("independent-rank-capture-missing:" + tensor.name + ":" + context);
        deepSeekCompareTensor(tensor.name + ":" + context, tensor, step.bin.data() + tensor.offset,
                              observation->second, reference.atol, reference.rtol, tensor.elements,
                              continueOnMismatch, mismatches, comparison);
        const auto routed = qualification.routedPartials.find(tensor.name);
        if (routed == qualification.routedPartials.end())
          continue;
        const auto [routerPort, rankIndex] = routed->second;
        const auto primary = physical.role.substr(0, physical.role.size() - 1) + "0";
        const auto routing = rankCaptures.find(
          std::make_tuple(physical.round, primary, epoch, routerPort));
        const auto& partial = observation->second;
        if (routing == rankCaptures.end() || partial.shape.size() != 2 ||
            routing->second.shape.size() != 3 || routing->second.shape.front() != 1 ||
            routing->second.shape[1] != partial.shape.front())
          deepSeekFailure("independent-rank-routing-shape:" + context);
        const auto topK = static_cast<std::size_t>(routing->second.shape.back());
        const auto hiddenSize = static_cast<std::size_t>(partial.shape.back());
        const auto& experts = routing->second.values;
        for (std::size_t row = 0; row < static_cast<std::size_t>(partial.shape.front()); ++row) {
          constexpr double TOY_EXPERTS_PER_RANK = 4;
          const auto firstExpert = experts.begin() + row * topK;
          const bool hit = std::any_of(firstExpert, firstExpert + topK, [rankIndex] (double expert) {
            return expert >= rankIndex * TOY_EXPERTS_PER_RANK &&
                   expert < (rankIndex + 1) * TOY_EXPERTS_PER_RANK;
          });
          if (!hit) {
            const auto start = partial.values.begin() + row * hiddenSize;
            if (std::any_of(start, start + hiddenSize, [] (double value) { return value != 0; }))
              deepSeekFailure("independent-rank-unselected-nonzero:" + context);
            ++noHitRows;
          }
        }
      }
    }
  }
  if (consumedRanks.size() != rankCaptures.size())
    deepSeekFailure("independent-rank-capture-coverage");
  if (std::any_of(rankQualification.begin(), rankQualification.end(), [] (const auto& entry) {
        return !entry.second.routedPartials.empty();
      }) && noHitRows == 0)
    deepSeekFailure("independent-rank-unselected-coverage");
  for (const auto& observation : stateObservations) {
    const auto& turn = turnEvidence.at(observation.round);
    const auto artifactName = roleArtifacts.at(observation.role);
    const auto& matched = reference.cases.at(turn.caseName);
    const auto parsedArtifact = matched.artifacts.find(artifactName);
    if (parsedArtifact == matched.artifacts.end())
      deepSeekFailure("independent-reference-artifact-missing:" + artifactName);
    std::set<std::string> ownedState;
    for (const auto& name : turn.stateInputs)
      ownedState.insert(name);
    for (const auto& step : parsedArtifact->second.steps) {
      const auto epoch = step.step;
      const std::vector<std::int64_t> expectedInput = epoch == 0 ? turn.inputTokens :
        std::vector<std::int64_t>{turn.outputTokens.at(
          static_cast<std::size_t>(epoch - 1))};
      if (step.inputIds != expectedInput || step.seq != expectedInput.size())
        deepSeekFailure("independent-step-input:role=" + observation.role +
                        ":epoch=" + std::to_string(epoch));
      std::uint64_t stepElements = 0;
      const DeepSeekReferenceTensor* expectedLogits = nullptr;
      std::string expectedLogitsName;
      // The reference exports fixed-capacity state; only its frozen valid
      // window is semantic. Valid extents come from the same reference: each
      // layer's absolute window cursor is one of the exported state tensors.
      std::map<std::string, std::int64_t> referenceCursors;
      const auto endsWith = [] (const std::string& value, const std::string& suffix) {
        return value.size() > suffix.size() &&
          value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
      };
      for (const auto& tensor : step.tensors) {
        if (tensor.kind != "state" || tensor.dtype != "int64" ||
            !endsWith(tensor.normalized, ".window_cursor"))
          continue;
        std::int64_t cursor = 0;
        std::memcpy(&cursor, step.bin.data() + tensor.offset, sizeof(cursor));
        referenceCursors.emplace(tensor.normalized, cursor);
      }
      for (const auto& expected : step.tensors) {
        const auto mapping = nameResolution.tensors.find(
          std::make_pair(artifactName, expected.normalized));
        auto capturedName = expected.normalized;
        auto capturedRole = observation.role;
        bool owned = false;
        if (mapping != nameResolution.tensors.end()) {
          capturedName = mapping->second.name;
          capturedRole = mapping->second.role;
          if (expected.kind == "state") {
            if (!mapping->second.stateOwned) {
              // An observed activation only: the canonical state contract does
              // not declare this per-layer cursor, so it is compared when the
              // capture records it and counted otherwise.
            }
            else if (capturedRole != observation.role) {
              // The one shared Engram tail is owned upstream and observed
              // there; this artifact's copy is not a second deployed tensor.
              ++comparison.unownedStateShared;
              continue;
            }
            else {
              owned = ownedState.count(capturedName) != 0;
              if (!owned)
                deepSeekFailure("independent-state-contract:" + expected.name +
                                ":role=" + observation.role);
            }
          }
        }
        else if (expected.kind != "state") {
          deepSeekFailure("independent-tensor-name:" + expected.name +
                          ":role=" + observation.role);
        }
        // A state tensor without a canonical slot (the exported per-layer
        // window cursors the shared state contract does not declare) is only
        // compared when the capture names it; otherwise it is counted.
        const auto key = std::make_tuple(observation.round, capturedRole, epoch,
                                         capturedName);
        auto found = captured.find(key);
        const std::string expectedChannel = owned ? "state" : "output";
        if (found == captured.end()) {
          if (expected.kind == "state" && !owned) {
            ++comparison.unownedStateMissing;
            continue;
          }
          deepSeekFailure("independent-tensor-missing:" + expected.name +
                          ":role=" + observation.role +
                          ":epoch=" + std::to_string(epoch));
        }
        if (found->second.channel != expectedChannel)
          deepSeekFailure("independent-tensor-channel:" + expected.name);
        if (!consumed.insert(found->first).second)
          deepSeekFailure("independent-tensor-duplicate:" + expected.name);
        if (expected.kind == "logits") {
          expectedLogits = &expected;
          expectedLogitsName = capturedName;
        }
        if (expected.kind == "state" && expectedChannel == "output")
          ++comparison.unownedStateCaptured;
        std::uint64_t compareElements = expected.elements;
        const auto& normalized = expected.normalized;
        const bool window = normalized.size() > 10 &&
          normalized.compare(normalized.size() - 10, 10, ".window_kv") == 0;
        const bool pending = (normalized.size() > 9 &&
          normalized.compare(normalized.size() - 9, 9, ".kv_state") == 0) ||
          (normalized.size() > 12 &&
           normalized.compare(normalized.size() - 12, 12, ".score_state") == 0);
        if (expected.kind == "state" && (window || pending)) {
          const auto dot = normalized.rfind('.');
          if (dot == std::string::npos)
            deepSeekFailure("independent-state-layer:" + normalized);
          const auto layerEnd = dot;
          const auto layerStart = normalized.rfind('.', layerEnd - 1);
          if (layerStart == std::string::npos)
            deepSeekFailure("independent-state-layer:" + normalized);
          const auto cursor = referenceCursors.find(
            normalized.substr(0, layerStart) +
            normalized.substr(layerStart, layerEnd - layerStart) +
            ".window_cursor");
          if (cursor == referenceCursors.end() || expected.shape.size() != 3 ||
              expected.shape.at(0) != 1)
            deepSeekFailure("independent-reference-cursor:" + normalized);
          const auto cursorValue = static_cast<std::uint64_t>(
            std::max<std::int64_t>(cursor->second, 0));
          std::uint64_t rows = 0;
          if (window)
            rows = std::min<std::uint64_t>(cursorValue,
              static_cast<std::uint64_t>(expected.shape.at(1)));
          else
            rows = cursorValue % static_cast<std::uint64_t>(expected.shape.at(1));
          compareElements = rows * static_cast<std::uint64_t>(expected.shape.at(2));
        }
        deepSeekCompareTensor("role=" + observation.role + ":epoch=" +
                              std::to_string(epoch) + ":tensor=" + expected.name,
                              expected, step.bin.data() + expected.offset,
                              found->second, reference.atol, reference.rtol,
                              compareElements, continueOnMismatch, mismatches,
                              comparison);
        stepElements += compareElements;
      }
      // The captured logits of the artifact that owns the head must decode the
      // frozen greedy token of this step.
      if (parsedArtifact->second.hasLogits) {
        if (!expectedLogits)
          deepSeekFailure("independent-reference-logits-missing:role=" +
                          observation.role);
        auto logits = captured.find(std::make_tuple(observation.round,
          observation.role, epoch, expectedLogitsName));
        if (logits == captured.end())
          deepSeekFailure("independent-logits-missing:role=" + observation.role);
        const auto& shape = expectedLogits->shape;
        if (shape.size() != 3 || shape.front() != 1 || shape.back() <= 0 ||
            static_cast<std::uint64_t>(shape.at(1)) != step.seq ||
            logits->second.values.size() !=
              static_cast<std::size_t>(step.seq) * static_cast<std::size_t>(shape.back()))
          deepSeekFailure("independent-logits-shape:role=" + observation.role);
        const auto vocabulary = static_cast<std::size_t>(shape.back());
        const auto last = static_cast<std::size_t>(step.seq - 1) * vocabulary;
        std::size_t best = 0;
        for (std::size_t index = 1; index < vocabulary; ++index) {
          if (logits->second.values[last + index] > logits->second.values[last + best])
            best = index;
        }
        if (static_cast<std::int64_t>(best) != step.expectedToken)
          deepSeekFailure("independent-logits-token:role=" + observation.role +
                          ":epoch=" + std::to_string(epoch));
      }
      comparison.steps.push_back(NativeJson{{"round", observation.round},
        {"role", observation.role}, {"artifact", artifactName}, {"epoch", epoch},
        {"elements", stepElements}, {"expectedToken", step.expectedToken}});
    }
  }
  for (const auto& [key, value] : captured) {
    if (!consumed.count(key))
      deepSeekFailure("independent-tensor-unexpected:" + std::get<3>(key));
  }
  if (comparison.elements == 0)
    deepSeekFailure("independent-coverage-zero");

  // Spec 272 C8 audit AUD-d4e3b845: the comparison above is reference-driven, so
  // a declared state slot that both the reference and the capture omit would
  // pass. Derive the complete declared state set from the catalog prepared state
  // contract and the canonical facts slots, classify each tensor's state role,
  // and reconcile the declaration with the reference and the recorded capture
  // epoch by epoch.
  auto declaration = deepSeekDeclareStates(
    catalog, roleOrder, nameResolution.boundaryOwners,
    nameResolution.sealedBoundaryOwners);
  deepSeekBindDeclaredStateFacts(catalog, roleOrder, roleArtifacts, reference,
                                 declaration);
  // The requester's frozen turn options must carry exactly the same contract: a
  // plan that silently drops a declared slot is a capture-side declaration gap
  // even before the capture records are examined.
  for (unsigned round = 0; round < 2; ++round) {
    const auto& options = turnEvidence.at(round).options;
    const auto& stateInputNames = options.at("stateInputNames");
    const auto& stateOutputNames = options.at("stateOutputNames");
    if (!stateInputNames.is_array() || stateInputNames.empty() ||
        !stateOutputNames.is_array() || stateOutputNames.empty() ||
        !options.contains("stateSuccessorMap") ||
        !options.at("stateSuccessorMap").is_string())
      deepSeekFailure("independent-state-contract:turn=" + std::to_string(round));
    std::set<std::string> optionInputs, optionOutputs;
    for (const auto& name : stateInputNames) {
      if (!name.is_string() || name.get<std::string>().empty() ||
          !optionInputs.insert(name.get<std::string>()).second)
        deepSeekFailure("independent-state-contract:turn=" + std::to_string(round));
    }
    for (const auto& name : stateOutputNames) {
      if (!name.is_string() || name.get<std::string>().empty() ||
          !optionOutputs.insert(name.get<std::string>()).second)
        deepSeekFailure("independent-state-contract:turn=" + std::to_string(round));
    }
    std::set<std::string> declaredInputs, declaredOutputs;
    for (const auto& [input, output] : declaration.outputByInput) {
      declaredInputs.insert(input);
      declaredOutputs.insert(output);
    }
    if (optionInputs != declaredInputs || optionOutputs != declaredOutputs)
      deepSeekFailure("independent-state-contract:turn=" + std::to_string(round));
    std::map<std::string, std::string> optionSuccessors;
    const auto successorText = options.at("stateSuccessorMap").get<std::string>();
    std::size_t begin = 0;
    while (true) {
      const auto separator = successorText.find('=', begin);
      const auto end = separator == std::string::npos
        ? std::string::npos : successorText.find(',', separator + 1);
      if (separator == std::string::npos || separator <= begin ||
          separator + 1 >= successorText.size())
        deepSeekFailure("independent-state-contract:turn=" + std::to_string(round));
      const auto input = successorText.substr(begin, separator - begin);
      const auto output = successorText.substr(separator + 1,
        end == std::string::npos ? std::string::npos : end - separator - 1);
      if (input.empty() || output.empty() ||
          !optionSuccessors.emplace(input, output).second)
        deepSeekFailure("independent-state-contract:turn=" + std::to_string(round));
      if (end == std::string::npos)
        break;
      begin = end + 1;
    }
    if (optionSuccessors != declaration.outputByInput)
      deepSeekFailure("independent-state-contract:turn=" + std::to_string(round));
  }

  // Capture census: the Provider state channel carries owned persistent state;
  // the output channel carries logits, the crossing handoffs and the per-layer
  // cursors the canonical state contract does not declare (observations).
  std::set<std::string> observedUndeclared;
  for (const auto& entry : roleArtifacts) {
    const auto& artifactName = entry.second;
    for (const auto& caseEntry : reference.cases) {
      const auto artifact = caseEntry.second.artifacts.find(artifactName);
      if (artifact == caseEntry.second.artifacts.end())
        continue;
      for (const auto& step : artifact->second.steps) {
        for (const auto& tensor : step.tensors) {
          if (tensor.kind != "state")
            continue;
          const auto mapping = nameResolution.tensors.find(
            std::make_pair(artifactName, tensor.normalized));
          if (mapping == nameResolution.tensors.end())
            deepSeekFailure("state-census-reference-unmapped:" + tensor.normalized);
          if (!mapping->second.stateOwned)
            observedUndeclared.insert(mapping->second.name);
        }
      }
    }
  }
  using CensusKey = std::tuple<unsigned, std::string, std::uint64_t>;
  std::map<CensusKey, std::vector<DeepSeekStateCensusEntry>> capturedCensus;
  for (const auto& [key, tensor] : captured) {
    const CensusKey epochKey{std::get<0>(key), std::get<1>(key), std::get<2>(key)};
    DeepSeekStateCensusEntry entry;
    if (tensor.channel == "state") {
      const auto owned = declaration.owned.find(tensor.role);
      if (owned == declaration.owned.end() ||
          std::find(owned->second.begin(), owned->second.end(), tensor.rawName) ==
            owned->second.end())
        deepSeekFailure("unaccounted-capture-state:" + tensor.rawName +
                        ":role=" + tensor.role);
      entry = DeepSeekStateCensusEntry{tensor.rawName, "owned"};
    }
    else {
      const auto normalized = deepSeekNormalizedName(tensor.rawName);
      if (normalized == "logits")
        continue;
      if (nameResolution.boundaryOwners.count(normalized) != 0)
        entry = DeepSeekStateCensusEntry{normalized, "epoch-boundary"};
      else if (nameResolution.sealedBoundaryOwners.count(normalized) != 0)
        entry = DeepSeekStateCensusEntry{normalized, "sealed-boundary"};
      else if (observedUndeclared.count(normalized) != 0)
        entry = DeepSeekStateCensusEntry{normalized, "observed-undeclared"};
      else
        deepSeekFailure("unaccounted-capture-output:" + tensor.rawName);
    }
    capturedCensus[epochKey].push_back(std::move(entry));
  }
  std::vector<DeepSeekStateCensusEpoch> census;
  std::set<CensusKey> censusKeys;
  for (const auto& observation : stateObservations) {
    const auto& turn = turnEvidence.at(observation.round);
    const auto artifactName = roleArtifacts.at(observation.role);
    const auto& matched = reference.cases.at(turn.caseName);
    const auto parsedArtifact = matched.artifacts.find(artifactName);
    if (parsedArtifact == matched.artifacts.end())
      deepSeekFailure("independent-reference-artifact-missing:" + artifactName);
    for (const auto& step : parsedArtifact->second.steps) {
      DeepSeekStateCensusEpoch row;
      row.round = observation.round;
      row.role = observation.role;
      row.epoch = step.step;
      row.declared = deepSeekDeclaredCensusEntries(declaration, observation.role);
      for (const auto& tensor : step.tensors) {
        const auto mapping = nameResolution.tensors.find(
          std::make_pair(artifactName, tensor.normalized));
        if (mapping == nameResolution.tensors.end()) {
          if (tensor.kind == "state")
            deepSeekFailure("state-census-reference-unmapped:" + tensor.normalized);
          continue;
        }
        std::string classification;
        if (tensor.kind == "state") {
          if (!mapping->second.stateOwned)
            classification = "observed-undeclared";
          else if (mapping->second.role == observation.role)
            classification = "owned";
          else
            classification = "shared-tail";
          if (classification == "owned") {
            const auto dtype = declaration.dtypeByPhysical.find(mapping->second.name);
            const auto shape = declaration.shapeByPhysical.find(mapping->second.name);
            if (dtype == declaration.dtypeByPhysical.end() ||
                shape == declaration.shapeByPhysical.end() ||
                dtype->second != tensor.dtype || shape->second != tensor.shape)
              deepSeekFailure("state-declaration-shape:" + mapping->second.name);
          }
        }
        else if (tensor.kind == "epoch_boundary")
          classification = "epoch-boundary";
        else
          continue;
        row.reference.push_back(
          DeepSeekStateCensusEntry{mapping->second.name, classification});
      }
      const CensusKey epochKey{observation.round, observation.role, step.step};
      const auto capturedEpoch = capturedCensus.find(epochKey);
      if (capturedEpoch != capturedCensus.end())
        row.capture = capturedEpoch->second;
      if (!censusKeys.insert(epochKey).second)
        deepSeekFailure("state-census-epoch-duplicate:" + observation.role);
      census.push_back(std::move(row));
    }
  }
  for (const auto& [key, entries] : capturedCensus)
    if (censusKeys.count(key) == 0)
      deepSeekFailure("state-census-capture-orphan:" + std::get<1>(key) +
                      ":round=" + std::to_string(std::get<0>(key)) +
                      ":epoch=" + std::to_string(std::get<2>(key)));
  for (const auto& observation : stateObservations) {
    std::size_t rows = 0;
    for (const auto& row : census)
      if (row.round == observation.round && row.role == observation.role)
        ++rows;
    if (rows != turnEvidence.at(observation.round).epochs)
      deepSeekFailure("state-census-epoch-count:" + observation.role);
  }
  const auto stateReconciliation = deepSeekReconcileStateCensus(census);
  if (!stateReconciliation.failures.empty()) {
    if (!continueOnMismatch)
      deepSeekFailure(stateReconciliation.failures.front());
    for (const auto& failure : stateReconciliation.failures)
      mismatches.push_back(failure);
  }

  NativeJson requestReceipt = NativeJson::array();
  for (unsigned round = 0; round < 2; ++round) {
    requestReceipt.push_back(NativeJson{{"turn", round},
      {"requestId", requestIds.at(round)}, {"planDigest", requestPlans.at(round)},
      {"case", turnEvidence.at(round).caseName},
      {"inputTokens", turnEvidence.at(round).inputTokens},
      {"expectedTokens",
        reference.cases.at(turnEvidence.at(round).caseName).expectedTokens},
      {"generatedTokens", turnEvidence.at(round).generatedTokens}});
  }
  NativeJson captureReceipt = NativeJson::array();
  for (const auto& [requestId, bytes] : requestCaptureBytes)
    captureReceipt.push_back(NativeJson{{"requestId", requestId}, {"bytes", bytes}});
  NativeJson boundaryReceipt = NativeJson::array();
  for (const auto& [referenceName, deployed] : nameResolution.boundaries)
    boundaryReceipt.push_back(
      NativeJson{{"reference", referenceName}, {"deployed", deployed}});
  NativeJson nameResolutionReceipt{
    {"schema", "spec272-deepseek-deployment-name-resolution/1"},
    {"mappedTensors", nameResolution.tensors.size()},
    {"boundaries", boundaryReceipt},
    {"sealedBoundaries", nameResolution.sealedBoundaries},
    {"stateRoleByProviderRole", stateRoleByProviderRole},
    {"sharedStates", nameResolution.sharedStates}};
  auto integerHostReceipt = buildDeepSeekIntegerHostReceipt(hostIntegerTensors);
  integerHostReceipt["floatCompute"] = slurm ? "CUDA_ONLY" : "CPU";
  if (slurm && !rankQualification.empty())
    integerHostReceipt["floatCompute"] = "CUDA_ONNX_AND_HOST_SUM";
  NativeJson gpuReceipt = NativeJson::array();
  for (const auto& provider : providers) {
    for (const auto& uuid : provider.admittedDevices)
      gpuReceipt.push_back(NativeJson{{"actor", provider.actor},
                                      {"host", provider.host}, {"gpuUuid", uuid}});
  }
  return NativeJson{{"schema", "spec272-cpp-deepseek-reference-v1"},
    {"scope", "deepseek-independent-tensor-reference"},
    {"platform", slurm ? "slurm-apptainer" : "single-host"},
    {"gpuAdmission", gpuReceipt},
    {"rankReduction", rankQualification.empty() ? "NOT_APPLICABLE" : "HOST_FP32_SUM"},
    {"integerHostException", integerHostReceipt},
    {"bootId", boot}, {"configurationSha256", digest},
    {"deploymentId", config.at("deployment_id")},
    {"requests", requestReceipt},
    {"reference", {{"indexSha256", reference.indexSha256},
                   {"schema", "ndnsf.spec272.deepseek_v41_toy.cpp_reference/1"},
                   {"atol", reference.atol}, {"rtol", reference.rtol},
                   {"binBytes", reference.totalTensorBytes}}},
    {"capture", {{"records", captureRecords},
                 {"requestBytes", captureReceipt},
                 {"requestBoundBytes", MAX_DEEPSEEK_CAPTURE_REQUEST_BYTES}}},
    {"comparison", {{"elements", comparison.elements},
                    {"floatElements", comparison.floatElements},
                    {"discreteElements", comparison.discreteElements},
                    {"maxAbsError", comparison.maxAbsError},
                    {"atol", reference.atol}, {"rtol", reference.rtol},
                    {"coverage", comparison.coverage},
                    {"steps", comparison.steps},
                    {"unownedStateCaptured", comparison.unownedStateCaptured},
                    {"unownedStateMissing", comparison.unownedStateMissing},
                    {"unownedStateShared", comparison.unownedStateShared},
                    {"uncomparedStateElements", comparison.uncomparedStateElements}}},
    {"rankComparison", {{"tensors", consumedRanks.size()}, {"noHitRows", noHitRows}}},
    {"nameResolution", nameResolutionReceipt},
    {"stateReconciliation", stateReconciliation.receipt},
    {"status", mismatches.empty() ? "PASS" : "FAIL"},
    {"tokens", "PASS"},
    {"stateOwnership",
      stateReconciliation.failures.empty() ? "PASS" : "FAIL"},
    {"numerics", mismatches.empty() ? "PASS" : "FAIL"},
    {"failures", mismatches},
    {"deploymentEvidence", "PASS"}, {"performance", "NOT_RUN"},
    {"cleanup", "ZERO_NONFORCED"},
    {"fullPathQualification", "NOT_RUN"}};
}


/** Re-run the declared-state reconciliation of the strict oracle on a receipt.
 *
 * The strict oracle derives its census from a real deployment. This probe takes
 * a synthetic three-way census receipt (the catalog prepared state contract plus
 * per-epoch reference and capture name lists) so a counterexample such as "one
 * declared slot removed from both the reference list and the capture list" is an
 * executable regression of the same reconciliation rules, not a claim.
 */
NativeJson
validateDeepSeekStateReconciliationProbe(const std::filesystem::path& path)
{
  if (path.empty() || !path.is_absolute())
    deepSeekFailure("state-reconciliation-probe-path");
  const auto bytes = deepSeekReadBinary(path, MAX_DEEPSEEK_REFERENCE_INDEX_BYTES,
                                         "state-reconciliation-probe");
  NativeJson probe;
  try {
    probe = ndnsf::di::nativeParseJson(std::string(bytes.begin(), bytes.end()));
  }
  catch (const std::exception&) {
    deepSeekFailure("state-reconciliation-probe-json");
  }
  if (!probe.is_object() ||
      probe.value("schema", "") != "spec272-deepseek-state-reconciliation-probe/1" ||
      !probe.contains("catalog") || !probe.at("catalog").is_object() ||
      !probe.contains("roles") || !probe.at("roles").is_array() ||
      probe.at("roles").empty() || !probe.contains("epochs") ||
      !probe.at("epochs").is_array() || probe.at("epochs").empty())
    deepSeekFailure("state-reconciliation-probe-schema");
  std::vector<std::string> roles;
  std::set<std::string> roleNames;
  for (const auto& role : probe.at("roles")) {
    if (!role.is_string() || role.get<std::string>().empty() ||
        !roleNames.insert(role.get<std::string>()).second)
      deepSeekFailure("state-reconciliation-probe-roles");
    roles.push_back(role.get<std::string>());
  }
  std::map<std::string, std::string> boundaryOwners, sealedOwners;
  if (probe.contains("declarations")) {
    const auto& declarations = probe.at("declarations");
    if (!declarations.is_object())
      deepSeekFailure("state-reconciliation-probe-declarations");
    const auto parseOwners = [&] (const char* label,
                                  std::map<std::string, std::string>& owners) {
      if (!declarations.contains(label))
        return;
      const auto& byRole = declarations.at(label);
      if (!byRole.is_object())
        deepSeekFailure(std::string("state-reconciliation-probe-declarations:") + label);
      for (auto role = byRole.begin(); role != byRole.end(); ++role) {
        if (!roleNames.count(role.key()) || !role.value().is_array())
          deepSeekFailure(std::string("state-reconciliation-probe-declarations:") +
                          label);
        for (const auto& name : role.value()) {
          if (!name.is_string() || name.get<std::string>().empty() ||
              !owners.emplace(name.get<std::string>(), role.key()).second)
            deepSeekFailure(std::string("state-reconciliation-probe-declarations:") +
                            label);
        }
      }
    };
    parseOwners("boundary", boundaryOwners);
    parseOwners("sealed", sealedOwners);
  }
  const auto declaration = deepSeekDeclareStates(probe.at("catalog"), roles,
                                                 boundaryOwners, sealedOwners);
  std::vector<DeepSeekStateCensusEpoch> census;
  for (const auto& epoch : probe.at("epochs")) {
    if (!epoch.is_object() || !epoch.contains("round") || !epoch.contains("role") ||
        !epoch.contains("epoch") || !epoch.contains("reference") ||
        !epoch.contains("capture") || !epoch.at("reference").is_array() ||
        !epoch.at("capture").is_array() || !epoch.at("role").is_string() ||
        !roleNames.count(epoch.at("role").get<std::string>()))
      deepSeekFailure("state-reconciliation-probe-epoch");
    const auto round = nonnegativeInteger(epoch.at("round"));
    if (round > 0xFFFFFFFFULL)
      deepSeekFailure("state-reconciliation-probe-epoch");
    DeepSeekStateCensusEpoch row;
    row.round = static_cast<unsigned>(round);
    row.role = epoch.at("role").get<std::string>();
    row.epoch = nonnegativeInteger(epoch.at("epoch"));
    row.declared = deepSeekDeclaredCensusEntries(declaration, row.role);
    const auto parseEntries = [&] (const NativeJson& entries,
                                   std::vector<DeepSeekStateCensusEntry>& target) {
      for (const auto& entry : entries) {
        if (!entry.is_object() || !entry.contains("name") ||
            !entry.at("name").is_string() || !entry.contains("class") ||
            !entry.at("class").is_string())
          deepSeekFailure("state-reconciliation-probe-entry");
        target.push_back(DeepSeekStateCensusEntry{
          entry.at("name").get<std::string>(),
          entry.at("class").get<std::string>()});
      }
    };
    parseEntries(epoch.at("reference"), row.reference);
    parseEntries(epoch.at("capture"), row.capture);
    census.push_back(std::move(row));
  }
  return deepSeekReconcileStateCensus(census).receipt;
}

NativeJson
bindReferenceSource(const NativeJson& requesterConfig,
                    const std::filesystem::path& referenceSourcePath, NativeJson& receipt)
{
  auto referenceRequester = requesterConfig;
  if (!referenceSourcePath.empty()) {
    const int sourceFd = ::open(referenceSourcePath.c_str(),
                               O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (sourceFd < 0) chainFailure("reference-source-descriptor-open");
    const auto closeSource = ndn::make_scope_exit([sourceFd] { ::close(sourceFd); });
    struct stat sourceStat{};
    if (::fstat(sourceFd, &sourceStat) != 0 || !S_ISREG(sourceStat.st_mode) ||
        sourceStat.st_size < 0 || sourceStat.st_size > 16384)
      chainFailure("reference-source-descriptor-bound");
    std::array<char, 16385> sourceBytes{};
    std::size_t sourceSize = 0;
    while (sourceSize < sourceBytes.size()) {
      const auto count = ::read(sourceFd, sourceBytes.data() + sourceSize,
                                sourceBytes.size() - sourceSize);
      if (count < 0 && errno == EINTR) continue;
      if (count < 0) chainFailure("reference-source-descriptor-read");
      if (count == 0) break;
      sourceSize += static_cast<std::size_t>(count);
    }
    if (sourceSize > 16384) chainFailure("reference-source-descriptor-bound");
    const auto descriptor = ndnsf::di::nativeParseJson(
      std::string(sourceBytes.data(), sourceSize));
    if (!descriptor.is_object() || descriptor.size() != 2 ||
        descriptor.value("schema", "") != "ndnsf-di-model-reference-source-v1" ||
        !descriptor.contains("source") || !descriptor.at("source").is_object())
      chainFailure("reference-source-descriptor");
    const auto& supplied = descriptor.at("source");
    auto expectedIdentity = requesterConfig.at("catalog").at("source");
    auto suppliedIdentity = supplied;
    for (const auto* key : {"file", "initializer_file"}) {
      expectedIdentity.erase(key);
      suppliedIdentity.erase(key);
    }
    if (suppliedIdentity != expectedIdentity) chainFailure("reference-source-identity");
    auto& referenceSource = referenceRequester.at("catalog").at("source");
    for (const auto* key : {"file", "initializer_file"}) {
      const bool required = std::string(key) == "file" ||
        expectedIdentity.value("initializer_bytes", std::uint64_t{0}) != 0;
      if (!required && supplied.contains(key)) chainFailure("reference-source-extra-path");
      if (!required) continue;
      if (!supplied.contains(key) || !supplied.at(key).is_string() ||
          supplied.at(key).get<std::string>().empty() ||
          !std::filesystem::path(supplied.at(key).get<std::string>()).is_absolute())
        chainFailure("reference-source-absolute-path");
      referenceSource[key] = supplied.at(key);
    }
    receipt["referenceSourceIdentity"] = ndnsf::di::nativePlanningDigest(
      ndnsf::di::nativeCanonicalJson(expectedIdentity));
  }
  return referenceRequester;
}

// Match a single declared layout. Projected rank roles are separate units,
// so the physical rank is encoded in the role name even for a one-rank stage.
bool
matchesQwenLayout(const NativeJson& layout, const NativeJson& selection)
{
  const auto& degrees = layout.at("tensor_degrees");
  const auto& roles = layout.at("roles");
  const auto& ranges = layout.at("layer_ranges");
  const bool ranked = std::any_of(degrees.begin(), degrees.end(),
    [](const auto& value) { return nonnegativeInteger(value) > 1; });
  if (degrees.size() != roles.size() || ranges.size() != roles.size()) return false;
  std::size_t count = 0;
  for (std::size_t i = 0; i < roles.size(); ++i) {
    const auto stage = roles.at(i).get<std::string>();
    const auto degree = nonnegativeInteger(degrees.at(i));
    if (!degree || degree > selection.size()) return false;
    for (std::size_t rank = 0; rank < degree; ++rank) {
      const auto name = ranked ? stage + "/Tensor/Rank/" + std::to_string(rank) : stage;
      if (!selection.contains(name)) return false;
      const auto& role = selection.at(name);
      const auto& artifact = degree == 1 ? layout.at("artifact_digests_by_role").at(stage)
        : layout.at("rank_artifact_digests_by_role").at(stage).at(rank);
      // Expanded units have local rank zero. The shard identity is separate.
      if (role.at("rank") != 0 || role.at("tensorRank") != rank ||
          role.at("tensorDegree") != (degree > 1 ? degree : 0) ||
          role.at("artifact") != artifact || role.at("begin") != ranges.at(i).at(0) ||
          role.at("end") != ranges.at(i).at(1) || role.at("begin") >= role.at("end"))
        return false;
      ++count;
    }
  }
  return count == selection.size();
}

NativeJson
validateIndependentOnnxDeployment(const NativeJson& config, const NativeJson& requester,
                                  const std::filesystem::path& root,
                                  const std::string& requesterId,
                                  const std::string& boot, const std::string& digest,
                                  const std::filesystem::path& referenceSource,
                                  bool requireMultiToken)
{
  if (requester.at("request").value("generation_mode", "") != "TOKEN_STREAMING" ||
      requester.at("request").value("task", "") != "text-generation" ||
      requester.contains("conversation") || requester.contains("kv_handoff") ||
      config.value("warmup_first_turn", false))
    chainFailure("independent-onnx-configuration");
  const auto& turns = requester.at("turns");
  if (!turns.is_array() || turns.empty() || turns.size() > 8)
    chainFailure("independent-onnx-turn-count");
  const auto rounds = static_cast<unsigned>(turns.size());
  const auto statsPath = requester.at("statistics_file").get<std::string>();
  auto expected = projectedRequester(config);
  if (!expected.contains("statistics_file")) {
    const auto defaultPath = root / (requesterId + "-statistics.jsonl");
    if (std::filesystem::path(statsPath) != defaultPath)
      chainFailure("independent-onnx-statistics-path");
    expected["statistics_file"] = defaultPath.string();
  }
  if (expected != requester)
    chainFailure("independent-onnx-requester-binding");

  const auto requesterRows = readStatistics(statsPath,
    "ndnsf-di-native-requester-statistics-v1", rounds, false);
  std::map<std::string, unsigned> requestTurns;
  std::set<std::filesystem::path> outputPaths;
  for (unsigned i = 0; i < rounds; ++i) {
    const auto& row = requesterRows.requests.at(i);
    const auto id = row.at("requestId").get<std::string>();
    const auto out = std::filesystem::canonical(turns.at(i).at("output_file").get<std::string>());
    if (id.empty() || !requestTurns.emplace(id, i).second || !outputPaths.insert(out).second ||
        nonnegativeInteger(row.at("turn")) != i || row.at("completed") != true ||
        row.at("terminalSeen") != true || row.at("streaming") != true ||
        row.at("checkpointWritten") != false)
      chainFailure("independent-onnx-terminal-or-output");
  }

  const auto& split = requester.at("catalog").at("splitter");
  const bool qwen = split.at("kind") == "QWEN";
  std::vector<NativeJson> selected(rounds, NativeJson::object());
  std::vector<std::string> attempts(rounds);
  if (qwen) {
    const auto log = readFile(root / (requesterId + ".log"));
    for (const auto& line : recordsContaining(log, "NDNSF_DI_NATIVE_SELECTION_COMMITTED ")) {
      const auto fields = markerFields(line.substr(0, line.find(" manifestJson=")),
                                       "NDNSF_DI_NATIVE_SELECTION_COMMITTED");
      const auto request = requestTurns.find(fields.at("requestId"));
      if (request == requestTurns.end()) chainFailure("independent-onnx-foreign-commit");
      const auto turn = request->second;
      if (requesterRows.requests.at(turn).at("planDigest") != fields.at("planDigest"))
        continue; // An earlier cancelled attempt cannot qualify a terminal request.
      if (!attempts[turn].empty()) chainFailure("independent-onnx-duplicate-commit");
      attempts[turn] = fields.at("attemptEpoch");
      const auto rows = ndnsf::di::nativeParseJson(fields.at("selectedRolesJson"));
      if (!rows.is_array() || rows.empty()) chainFailure("independent-onnx-empty-selection");
      for (const auto& item : rows) {
        const auto key = item.at("role").get<std::string>();
        if (key.empty() || selected[turn].contains(key))
          chainFailure("independent-onnx-duplicate-role");
        selected[turn][key] = item;
      }
      const auto matches = [&](const auto& layout) {
        return matchesQwenLayout(layout, selected[turn]);
      };
      if (split.contains("layouts") ?
          std::none_of(split.at("layouts").begin(), split.at("layouts").end(), matches) :
          !matches(split))
        chainFailure("independent-onnx-layout-mismatch");
    }
  }
  std::vector<std::set<std::string>> executedRoles(rounds);
  std::set<std::string> runtimeVersions;
  for (const auto& actor : config.at("actors")) {
    if (actor.at("kind") != "provider") continue;
    const auto id = actor.at("id").get<std::string>();
    const auto defaultPath = (root / (id + "-statistics.jsonl")).string();
    const auto path = actor.value("parameters", NativeJson::object())
      .value("statistics-file", defaultPath);
    const auto rows = readStatistics(path, "ndnsf-di-native-request-statistics-v1",
                                     rounds, true, true);
    if (rows.provider != actor.at("identity"))
      chainFailure("independent-onnx-provider-identity");
    std::map<std::pair<std::string, std::string>, std::map<std::string, std::string>> accepted;
    if (qwen) {
      const auto log = readFile(root / (id + ".log"));
      for (const auto& line : recordsContaining(log, "NDNSF_DI_NATIVE_SELECTION_ACCEPTED ")) {
        const auto fields = markerFields(line, "NDNSF_DI_NATIVE_SELECTION_ACCEPTED");
        const auto request = requestTurns.find(fields.at("requestId"));
        if (request == requestTurns.end()) chainFailure("independent-onnx-foreign-selection");
        const auto turn = request->second;
        if (fields.at("attemptEpoch") != attempts[turn]) continue;
        const auto key = std::make_pair(request->first, fields.at("role"));
        if (!accepted.emplace(key, fields).second)
          chainFailure("independent-onnx-duplicate-selection");
      }
    }
    for (const auto& row : rows.requests) {
      const auto request = requestTurns.find(row.at("requestId").get<std::string>());
      if (request == requestTurns.end())
        chainFailure("independent-onnx-provider-request");
      const auto turn = request->second;
      const auto& evidence = row.at("finalExecutionEvidence");
      const auto role = row.at("role").get<std::string>();
      if (role.empty() || !executedRoles.at(turn).insert(role).second ||
          row.at("provider") != rows.provider || row.at("providerBootId") != rows.boot ||
          row.at("completionAdmitted") != true || !row.at("failureReason").is_null() ||
          row.at("planDigest") != requesterRows.requests.at(turn).at("planDigest") ||
          evidence.at("requestId") != request->first || evidence.at("planDigest") != row.at("planDigest") ||
          evidence.at("executionCompleted") != "true" || evidence.at("realCompute") != "true" ||
          evidence.at("device").at("kind") != "cpu")
        chainFailure("independent-onnx-provider-execution");
      if (qwen) {
        const auto acceptedRole = accepted.find({request->first, role});
        if (acceptedRole == accepted.end() || !selected[turn].contains(role))
          chainFailure("independent-onnx-unselected-role");
        const auto& binding = acceptedRole->second;
        const auto& choice = selected[turn].at(role);
        if (choice.at("provider") != rows.provider || binding.at("provider") != rows.provider ||
            choice.at("boot") != rows.boot || binding.at("providerBootId") != rows.boot ||
            binding.at("planDigest") != row.at("planDigest") ||
            std::to_string(nonnegativeInteger(row.at("attemptEpoch"))) != attempts[turn] ||
            binding.at("rank") != std::to_string(nonnegativeInteger(choice.at("rank"))) ||
            binding.at("tensorRank") != std::to_string(nonnegativeInteger(choice.at("tensorRank"))) ||
            binding.at("tensorDegree") !=
              std::to_string(nonnegativeInteger(choice.at("tensorDegree"))) ||
            binding.at("layerBegin") != std::to_string(nonnegativeInteger(choice.at("begin"))) ||
            binding.at("layerEnd") != std::to_string(nonnegativeInteger(choice.at("end"))) ||
            binding.at("artifactDigest") != choice.at("artifact") ||
            binding.at("manifestDigest") != choice.at("manifest") ||
            binding.at("graphDigest") != choice.at("graph") ||
            row.at("admittedModelDigest") != choice.at("manifest") ||
            row.at("admittedArtifactDigest") != choice.at("artifact"))
          chainFailure("independent-onnx-role-binding");
        accepted.erase(acceptedRole);
      }
      runtimeVersions.insert(evidence.at("runtimeVersion").get<std::string>());
    }
    if (!accepted.empty()) chainFailure("independent-onnx-missing-execution");
  }
  for (unsigned i = 0; qwen && i < rounds; ++i) {
    if (attempts[i].empty() || selected[i].size() != executedRoles[i].size())
      chainFailure("independent-onnx-incomplete-selection");
  }
  if (runtimeVersions.size() != 1 ||
      std::any_of(executedRoles.begin(), executedRoles.end(),
                  [] (const auto& roles) { return roles.empty(); }))
    chainFailure("independent-onnx-provider-runtime");
  NativeJson receipt = {{"scope", "deployment-unsplit-independent-output"},
    {"bootId", boot}, {"configurationSha256", digest}, {"cleanup", "ZERO_NONFORCED"}};
  const auto referenceRequester = bindReferenceSource(requester, referenceSource, receipt);
  auto reference = spec220::oracle::validateOnnxReference(referenceRequester, *runtimeVersions.begin());
  for (unsigned i = 0; i < rounds; ++i) {
    const auto& row = requesterRows.requests.at(i);
    auto& round = reference.at("rounds").at(i);
    const auto count = round.at("tokenIds").size();
    if (nonnegativeInteger(row.at("observedEvents")) != count || (requireMultiToken && count < 2))
      chainFailure("independent-onnx-stream-count");
    round["requestId"] = row.at("requestId");
    round["executedRoles"] = executedRoles.at(i);
    if (qwen) {
      round["selectedRoles"] = selected.at(i);
      round["attemptEpoch"] = attempts.at(i);
      round["planDigest"] = row.at("planDigest");
    }
  }
  receipt["modelReference"] = std::move(reference);
  return receipt;
}

NativeJson
validateDeployment(const std::filesystem::path& statePath, bool requireMultiToken,
                   bool requireDistributedGpu = false, bool modelReference = false,
                   const std::filesystem::path& referenceSourcePath = {},
                   const std::optional<ExactConversation>& exact = {},
                   const std::optional<FixedRoleConversation>& fixed = {},
                   const std::filesystem::path& deepseekReferenceIndex = {},
                   bool deepseekDiagnostic = false,
                   std::optional<int> cudaReferenceDevice = std::nullopt)
{
  const auto state = readJson(statePath);
  const bool slurm = state.contains("job_id");
  const std::filesystem::path root = slurm ? statePath.parent_path()
    : std::filesystem::path(state.at("evidence_root").get<std::string>());
  const auto config = readJson(root / "configuration.json");
  const bool minindn = config.at("platform").at("kind") == "minindn";
  const auto boot = state.at("boot_id").get<std::string>();
  const auto digest = state.at("configuration_sha256").get<std::string>();
  if (state.at("schema") != "ndnsf-di-host-operation-v1" || boot.empty() ||
      state.at("deployment_id") != config.at("deployment_id") ||
      state.at("status") != "STOPPED" || (!slurm && state.value("needs_closeout", true)) ||
      config.at("platform").at("kind") != (slurm ? "slurm-apptainer" : minindn ? "minindn" : "host") ||
      (!slurm && ((!minindn && config.at("nodes").size() != 1) || requireDistributedGpu)) ||
      (state.contains("failure") && !state.at("failure").is_null()) ||
      ndnsf::di::nativePlanningDigest(ndnsf::di::nativeCanonicalJson(config)) !=
        "sha256:" + digest)
    chainFailure("deployment-state-or-configuration");
  auto launched = validateDeploymentGroups(state, boot, digest, slurm || minindn);
  if (minindn)
    validateMiniNdn(state, config, boot, digest);
  std::map<std::string, NativeJson> roleReceipts;
  if (slurm) {
    readPrivateJson(statePath);
    readPrivateJson(root / "configuration.json");
    roleReceipts = validateAllocation(root, state, config, boot, digest);
    for (const auto& [id, receipt] : roleReceipts) launched.insert(id);
  }
  else {
    const auto& terminal = state.at("requester");
    if (terminal.at("completion") != "EXITED" ||
        nonnegativeInteger(terminal.at("exit_code")) != 0)
      chainFailure("deployment-requester-exit");
  }
  if (!state.at("external_references").empty())
    chainFailure("deployment-external-actor-not-qualified");

  std::string requesterId;
  for (const auto& actor : config.at("actors")) {
    if (actor.at("kind") != "requester") continue;
    if (!requesterId.empty()) chainFailure("deployment-requester-count");
    requesterId = actor.at("id").get<std::string>();
  }
  if (requesterId.empty()) chainFailure("deployment-requester-count");
  const auto actorRoot = [&] (const std::string& id) {
    return slurm ? root / "actors" / id / "runtime" /
      config.at("deployment_id").get<std::string>() : root;
  };
  const auto requesterRoot = actorRoot(requesterId);
  const auto requesterConfig = readJson(requesterRoot / (requesterId + ".json"));
  const auto& turns = requesterConfig.at("turns");
  const auto& request = requesterConfig.at("request");
  const bool finalOnly = request.value("generation_mode", "") == "TOKEN_FINAL";
  const bool sampled = finalOnly && !config.value("performance_only", false) &&
                       state.value("runtime_timing", false) && modelReference;
  if (sampled || config.value("performance_only", false)) {
    if (finalOnly) {
      const auto& workload = request.at("workload");
      if (requesterConfig.contains("conversation") || request.value("independent_requests", false) ||
          request.at("output_mode") != "FULL" || workload.at("mode") != "closed-loop" ||
          workload.at("concurrency") != 1 || workload.value("interval_ms", 0) != 0)
        chainFailure("deployment-performance-final-workload");
    }
    if (state.value("performance_only", false) == sampled || !minindn || !modelReference || exact ||
        requireDistributedGpu || cudaReferenceDevice || !referenceSourcePath.empty() ||
        state.value("diagnostic_logging", false) || state.value("runtime_timing", false) != sampled ||
        requesterConfig.contains("statistics_file") != sampled || requesterConfig.contains("oracle") ||
        (!finalOnly && requesterConfig.at("conversation").contains("checkpoint_output_file")))
      chainFailure("deployment-performance-only-configuration");
    auto expected = projectedRequester(config);
    if (!expected.contains("schema")) expected["schema"] = "ndnsf-di-native-requester-v1";
    if (sampled)
      expected["statistics_file"] = (requesterRoot / (requesterId + "-statistics.jsonl")).string();
    else
      expected.erase("statistics_file");
    expected.erase("oracle");
    if (!finalOnly) expected.at("conversation").erase("checkpoint_output_file");
    for (auto& turn : expected.at("turns")) turn.erase("checkpoint_output_file");
    if (expected != requesterConfig || (fixed && turns.size() < 2))
      chainFailure("deployment-performance-requester-binding");
    if (config.value("warmup_first_turn", false)) {
      const auto& warmup = state.at("warmup");
      if (launched.count("requester-warmup") != 1 || warmup.at("completion") != "EXITED" ||
          nonnegativeInteger(warmup.at("exit_code")) != 0 ||
          warmup.at("cleanup").at("status") != "ZERO" || warmup.at("cleanup").at("forced") != false)
        chainFailure("deployment-performance-warmup");
    }
    for (const auto& row : state.at("launches")) {
      if (sampled) continue;
      const auto& argv = row.at("argv");
      for (const auto* option : {"--statistics-file", "--sample-kv-state-values",
                                  "--capture-complete-kv-state", "--capture-logits-output",
                                  "--capture-ort-profiles"}) {
        if (std::find(argv.begin(), argv.end(), option) != argv.end())
          chainFailure("deployment-performance-only-capture");
      }
    }
    for (const auto& turn : turns) {
      if (turn.contains("checkpoint_output_file"))
        chainFailure("deployment-performance-only-capture");
    }
    std::vector<NativeJson> receipts;
    if (finalOnly) {
      ndnsf::di::qwen::NativeTokenizer tokenizer(request.at("tokenizer_file").get<std::string>(),
                                                request.at("tokenizer_digest").get<std::string>());
      std::istringstream log(readFile(requesterRoot / (requesterId + ".log")));
      const std::string marker = "NDNSF_DI_NATIVE_TRACER_USER_REQUEST ";
      std::size_t completed = 0;
      for (std::string line; std::getline(log, line);) {
        if (line.compare(0, marker.size(), marker) != 0)
          continue;
        const auto row = ndnsf::di::nativeParseJson(line.substr(marker.size()));
        if (completed >= turns.size() || row.at("requestIndex") != completed + 1 ||
            row.at("requestCount") != turns.size() || row.at("status") != "executed" ||
            row.at("responseStatus") != true || row.at("error") != "" ||
            (request.value("require_resource_evidence", false) &&
             !row.value("leaseDrainConfirmed", false)) ||
            row.at("planDigest").get<std::string>().empty())
          chainFailure("deployment-final-request-receipt");
        const auto output = readJson(turns.at(completed++).at("output_file").get<std::string>());
        if (output.at("requestId") != row.at("requestId") ||
            output.at("generationId") != row.at("generationId") ||
            output.at("text") != tokenizer.decode(output.at("tokenIds").get<std::vector<std::int64_t>>()))
          chainFailure("deployment-final-result-binding");
        receipts.push_back(row);
      }
      if (completed != turns.size()) chainFailure("deployment-final-request-count");
    }
    std::vector<StatisticsRows> providers;
    std::vector<spec220::oracle::CompleteKvCapture> captures;
    std::optional<std::string> runtimeVersion;
    const bool sampledFixed = sampled && requesterConfig.contains("fixed_placement");
    if (sampledFixed) {
      providers.reserve(config.at("actors").size()); // Captures borrow the request vectors.
      const auto& assignment = requesterConfig.at("fixed_placement").at("role_providers");
      const auto& split = requesterConfig.at("catalog").at("splitter");
      const auto& degrees = split.at("tensor_degrees");
      // A pure pipeline executes one graph per stage. Only ranked layouts
      // seal subgraph entries and identify the logits owner by its HEAD call.
      const bool pipeline = assignment.size() > 1 && split.at("kind") == "QWEN" &&
        degrees.size() == assignment.size() &&
        std::all_of(degrees.begin(), degrees.end(), [](const auto& d) { return d == 1; });
      if (pipeline && (split.at("roles").size() != assignment.size() ||
                       split.at("result_egress_role") != split.at("roles").back()))
        chainFailure("sampled-generation-pipeline-layout");
      std::set<std::string> roles;
      if (receipts.size() != 1 || !request.value("require_resource_evidence", false))
        chainFailure("sampled-qualification-requires-one-strict-request");
      const auto& receipt = receipts.front();
      const auto generated = tokenCount(readJson(
        turns.front().at("output_file").get<std::string>()).at("tokenIds"));
      for (const auto& actor : config.at("actors")) {
        if (actor.at("kind") != "provider") continue;
        const auto id = actor.at("id").get<std::string>();
        const auto& parameters = actor.at("parameters");
        if (!parameters.value("sample-kv-state-values", false) ||
            parameters.value("capture-logits-output", "") != "logits")
          chainFailure("sampled-generation-probe");
        const auto path = (root / (id + "-statistics.jsonl")).string();
        providers.push_back(readStatistics(path, "ndnsf-di-native-request-statistics-v1", 1, true));
        auto& rows = providers.back();
        auto& record = rows.requests.front();
        const auto role = record.at("role").get<std::string>();
        validateProviderStatistics(rows, record, receipt.at("requestId").get<std::string>(),
                                   receipt.at("planDigest").get<std::string>(),
                                   actor.at("identity").get<std::string>());
        const auto& entries = record.at("sealedComputeEntries");
        const auto& evidence = record.at("finalExecutionEvidence");
        const auto version = evidence.at("runtimeVersion").get<std::string>();
        if (assignment.at(role) != rows.provider || !roles.insert(role).second ||
            nonnegativeInteger(record.at("epochsExecuted")) != generated ||
            evidence.at("executionCompleted") != "true" || evidence.at("cpuFallbackUsed") != "false" ||
            evidence.at("device").at("kind") != "cpu" ||
            evidence.at("runnerKind") != "onnxruntime-cpu" || evidence.at("realCompute") != "true" ||
            evidence.at("loadCompleted") != "true" || evidence.at("exactForwardCacheHit") != "false" ||
            evidence.at("roles") != NativeJson::array({role}) ||
            evidence.at("providerName") != rows.provider || evidence.at("providerBootId") != rows.boot ||
            evidence.at("requestId") != record.at("requestId") ||
            evidence.at("planDigest") != record.at("planDigest") ||
            evidence.at("attemptEpoch") != std::to_string(nonnegativeInteger(record.at("attemptEpoch"))) ||
            evidence.at("modelDigest") != record.at("admittedModelDigest") ||
            evidence.at("artifactDigests").at(role) != record.at("admittedArtifactDigest") ||
            (pipeline && (!entries.empty() ||
              split.at("artifact_digests_by_role").at(role) != record.at("admittedArtifactDigest"))) ||
            (!pipeline && assignment.size() > 1 && entries.empty()) ||
            (runtimeVersion && *runtimeVersion != version))
          chainFailure("sampled-generation-provider-binding");
        validateEntryExecutions(record, rows, entries.get<std::vector<std::string>>(),
                                "sampled-generation-entry-",
                                parameters.value("compile-tp-onnx", false));
        runtimeVersion = version;
        record["generationId"] = receipt.at("generationId");
        const bool head = assignment.size() == 1 ||
          (pipeline && split.at("result_egress_role") == role) ||
          std::any_of(entries.begin(), entries.end(), [&](const auto& entry) {
            return entry.template get<std::string>().rfind(role + "/HEAD/", 0) == 0;
          });
        captures.push_back({path + ".generation-samples", rows.provider, rows.boot,
                            rows.requests, head});
      }
      if (roles.empty() || roles.size() != assignment.size() ||
          std::count_if(captures.begin(), captures.end(),
            [](const auto& capture) { return capture.captureLogits; }) != 1)
        chainFailure("sampled-generation-owner-cover");
    }
    else if (sampled) {
      if (!request.value("require_resource_evidence", false) ||
          receipts.empty() || receipts.size() != turns.size())
        chainFailure("dynamic-final-qualification-requires-strict-receipts");
    }
    auto reference = spec220::oracle::validateOnnxReference(requesterConfig, runtimeVersion, captures);
    NativeJson results = NativeJson::array();
    for (const auto& round : reference.at("rounds")) {
      const auto generated = round.at("tokenIds").size();
      const auto input = nonnegativeInteger(round.at("inputTokens"));
      if ((requireMultiToken && generated < 2) ||
          (fixed && (input != fixed->inputTokens || generated != fixed->outputTokens)))
        chainFailure("deployment-performance-token-budget");
      results.push_back({{"newInputTokens", input}, {"generatedTokens", generated},
                         {"prefixTokens", round.at("prefixTokens")}});
    }
    return {{"scope", sampledFixed ? "deployment-sampled-generation" :
                      (sampled ? "deployment-dynamic-final-reference" :
                                 "deployment-production-timing-reference")}, {"bootId", boot},
      {"configurationSha256", digest}, {"rounds", std::move(results)},
      {"modelReference", std::move(reference)},
      {"checkpointAuthentication", finalOnly ? "NOT_APPLICABLE" : "VERIFIED"},
      {"providerRuntimeVersionMatch", sampledFixed ? "VERIFIED" : "NOT_EVALUATED"},
      {"cleanup", "ZERO_NONFORCED"}};
  }
  if (request.value("independent_requests", false)) {
    if (modelReference) {
      if (slurm || requireDistributedGpu || cudaReferenceDevice || exact || fixed ||
          !deepseekReferenceIndex.empty())
        chainFailure("independent-onnx-reference-options");
      return validateIndependentOnnxDeployment(config, requesterConfig, requesterRoot,
        requesterId, boot, digest, referenceSourcePath, requireMultiToken);
    }
    return validateIndependentDeepSeekDeployment(root, config, state, boot, digest,
      requesterId, requesterRoot, requesterConfig, roleReceipts,
      deepseekReferenceIndex, deepseekDiagnostic, requireDistributedGpu);
  }
  const auto& conversation = requesterConfig.at("conversation");
  const auto& owner = conversation.at("owner");
  const bool handoff = requesterConfig.contains("kv_handoff");
  const bool automaticPlacement = !requesterConfig.contains("fixed_placement");
  NativeJson placement = automaticPlacement ? NativeJson::object() :
    requesterConfig.at("fixed_placement").at("role_providers");
  if (!automaticPlacement && (!placement.is_object() || placement.empty()))
    chainFailure("deployment-role-map");
  std::map<std::string, std::size_t> roleCounts;
  for (const auto& provider : placement) {
    if (!provider.is_string() || provider.get_ref<const std::string&>().empty())
      chainFailure("deployment-role-map");
    ++roleCounts[provider.get_ref<const std::string&>()];
  }
  const bool hasSharedRoles = std::any_of(roleCounts.begin(), roleCounts.end(),
    [] (const auto& entry) { return entry.second > 1; });
  if (handoff && (requesterConfig.contains("fixed_placement") ||
      !requesterConfig.at("kv_handoff").at("roles").is_object() ||
      requesterConfig.at("kv_handoff").at("roles").empty() ||
      nonnegativeInteger(requesterConfig.at("kv_handoff").at("after_turn")) >= turns.size() - 1))
    chainFailure("deployment-handoff-configuration");
  auto boundRequester = requesterConfig;
  auto expectedRequester = projectedRequester(config);
  const auto requesterStatisticsPath = requesterConfig.at("statistics_file").get<std::string>();
  if (!config.at("requester").contains("statistics_file")) {
    if (std::filesystem::path(requesterStatisticsPath) !=
        requesterRoot / (requesterId + "-statistics.jsonl"))
      chainFailure("deployment-statistics-path");
    boundRequester.erase("statistics_file");
  }
  if (!turns.is_array() || turns.empty() ||
      conversation.at("turn").at("mode") != "FULL_CONTEXT" ||
      request.at("generation_mode") != "TOKEN_STREAMING" ||
      expectedRequester != boundRequester)
    chainFailure("deployment-turn-configuration");
  const bool groupedTurns = turns.at(0).contains("conversation_id");
  if (exact && (!minindn || groupedTurns || turns.size() < 2 || automaticPlacement ||
                handoff || placement.size() != exact->providers))
    chainFailure("deployment-exact-conversation-configuration");
  if (fixed && ((!minindn && !slurm) || groupedTurns || turns.size() < 2 ||
                automaticPlacement || (slurm && (turns.size() != 2 || roleCounts.size() != 2 ||
                                                  placement.size() != 2))))
    chainFailure("deployment-fixed-role-conversation-configuration");
  std::set<std::string> tokenInputRoles;
  if (exact) {
    // Each rank of the first Qwen stage admits the token input. Later stages
    // admit activations, whose element count has different units.
    const auto& split = requesterConfig.at("catalog").at("splitter");
    const auto& stages = split.at("roles");
    const auto& degrees = split.at("tensor_degrees");
    if (split.at("kind") != "QWEN" || !stages.is_array() || stages.empty() ||
        !degrees.is_array() || degrees.size() != stages.size())
      chainFailure("deployment-exact-token-ingress-layout");
    const auto& first = stages.at(0).get_ref<const std::string&>();
    const auto width = nonnegativeInteger(degrees.at(0));
    if (first.empty() || width == 0 || width > exact->providers)
      chainFailure("deployment-exact-token-ingress-layout");
    for (std::uint64_t rank = 0; rank < width; ++rank) {
      const auto role = width == 1 ? first : first + "/Tensor/Rank/" + std::to_string(rank);
      if (!placement.contains(role))
        chainFailure("deployment-exact-token-ingress-role:" + role);
      tokenInputRoles.insert(role);
    }
  }
  std::set<std::string> conversationIds;
  std::vector<std::filesystem::path> readOnlyTurnPaths;
  std::vector<std::filesystem::path> outputTurnPaths;
  const auto turnPath = [&] (const NativeJson& value) {
    std::filesystem::path path(value.get<std::string>());
    if (path.is_relative())
      path = requesterRoot / path;
    std::error_code error;
    auto canonical = std::filesystem::weakly_canonical(
      std::filesystem::absolute(path), error);
    if (error)
      chainFailure("deployment-turn-path-resolution");
    return canonical;
  };
  const auto sameTurnPath = [&] (const std::filesystem::path& first,
                                 const std::filesystem::path& second) {
    if (first == second)
      return true;
    std::error_code error;
    const bool firstExists = std::filesystem::exists(first, error);
    if (error)
      chainFailure("deployment-turn-path-inspection");
    const bool secondExists = std::filesystem::exists(second, error);
    if (error)
      chainFailure("deployment-turn-path-inspection");
    if (!firstExists || !secondExists)
      return false;
    const bool equivalent = std::filesystem::equivalent(first, second, error);
    if (error)
      chainFailure("deployment-turn-path-comparison");
    return equivalent;
  };
  for (const auto& turn : turns) {
    const bool hasConversationId = turn.contains("conversation_id");
    if (hasConversationId != groupedTurns)
      chainFailure("deployment-turn-conversation-id-coverage");
    if (groupedTurns && (!turn.at("conversation_id").is_string() ||
                         turn.at("conversation_id").get<std::string>().empty()))
      chainFailure("deployment-turn-conversation-id");
    readOnlyTurnPaths.push_back(turnPath(turn.at("input_file")));
    readOnlyTurnPaths.push_back(turnPath(turn.at("options_file")));
  }
  if (groupedTurns) {
    const auto& conversationTurn = conversation.at("turn");
    if (turns.size() > 10 || turns.size() % 2 != 0 ||
        conversationTurn.contains("conversation_id") ||
        conversationTurn.contains("parent_state_file") ||
        conversationTurn.contains("parent_checkpoint_digest") ||
        conversation.contains("checkpoint_output_file"))
      chainFailure("deployment-independent-conversation-configuration");
    const auto statisticsPath = turnPath(NativeJson(requesterStatisticsPath));
    for (const auto& source : readOnlyTurnPaths) {
      if (sameTurnPath(statisticsPath, source))
        chainFailure("deployment-turn-statistics-path-collision");
    }
    outputTurnPaths.push_back(statisticsPath);
    for (unsigned round = 0; round < turns.size(); round += 2) {
      const auto& firstId = turns.at(round).at("conversation_id").get<std::string>();
      const auto& secondId = turns.at(round + 1).at("conversation_id").get<std::string>();
      if (firstId != secondId || !conversationIds.insert(firstId).second)
        chainFailure("deployment-independent-conversation-groups");
    }
  }
  else if (turns.size() > 8) {
    chainFailure("deployment-turn-configuration");
  }
  for (const auto& turn : turns) {
    if (groupedTurns && !turn.contains("checkpoint_output_file"))
      chainFailure("deployment-independent-conversation-checkpoint-path");
    for (const auto* field : {"output_file", "checkpoint_output_file"}) {
      if (!turn.contains(field))
        continue;
      const auto path = turnPath(turn.at(field));
      for (const auto& source : readOnlyTurnPaths) {
        if (sameTurnPath(path, source))
          chainFailure("deployment-turn-output-path-collision");
      }
      for (const auto& previous : outputTurnPaths) {
        if (sameTurnPath(path, previous))
          chainFailure("deployment-turn-output-path-collision");
      }
      outputTurnPaths.push_back(path);
    }
  }
  const auto rounds = static_cast<unsigned>(turns.size());
  const auto requester = readStatistics(requesterStatisticsPath,
    "ndnsf-di-native-requester-statistics-v1", rounds, false);
  std::optional<NativeJson> warmup;
  if (config.value("warmup_first_turn", false)) {
    if (!minindn || automaticPlacement || !launched.count("requester-warmup"))
      chainFailure("deployment-warmup-configuration");
    const auto& terminal = state.at("warmup");
    const auto& measured = requester.requests.front();
    const auto warmupRoot = root / "warmup";
    const auto warmupConfigPath = warmupRoot / (requesterId + ".json");
    const auto& launches = state.at("launches");
    const auto launch = std::find_if(launches.begin(), launches.end(), [] (const auto& item) {
      return item.at("id") == "requester-warmup";
    });
    if (launch == launches.end() || launch->at("kind") != "requester" ||
        launch->at("proof").at("pid") != terminal.at("pid") ||
        launch->at("argv") != NativeJson::array({
          (std::filesystem::path(config.at("release").at("prefix").get<std::string>()) /
            "bin/DI_NativeRequester").string(), "--config", warmupConfigPath.string()}))
      chainFailure("deployment-warmup-launch");
    auto warmConfig = readJson(warmupConfigPath);
    const auto warmTurn = warmConfig.at("turns").at(0);
    const auto warmConversation = warmConfig.at("conversation");
    const auto warmStats = warmupRoot / "requester-statistics.jsonl";
    const auto warmCheckpoint = warmupRoot / "checkpoint.json";
    if (warmConfig.at("turns").size() != 1 ||
        warmTurn.at("input_file") != turns.at(0).at("input_file") ||
        warmTurn.at("options_file") != (warmupRoot / "options.json").string() ||
        warmTurn.at("output_file") != (warmupRoot / "output.json").string() ||
        warmTurn.at("checkpoint_output_file") != warmCheckpoint.string() ||
        warmConfig.at("statistics_file") != warmStats.string() ||
        warmConversation.at("owner") != owner ||
        warmConversation.at("journal").at("state_root") != (warmupRoot / "journal").string() ||
        readPrivateJson(warmCheckpoint).at("conversationId") ==
          readPrivateJson(turns.at(0).at("checkpoint_output_file").get<std::string>())
            .at("conversationId"))
      chainFailure("deployment-warmup-configuration");
    auto measuredConfig = requesterConfig;
    for (const auto* key : {"turns", "conversation", "statistics_file"}) {
      warmConfig.erase(key);
      measuredConfig.erase(key);
    }
    if (warmConfig != measuredConfig)
      chainFailure("deployment-warmup-model-or-placement");
    warmup = readStatistics(warmStats,
      "ndnsf-di-native-requester-statistics-v1", 1, false).requests.front();
    if (terminal.at("completion") != "EXITED" || terminal.at("exit_code") != 0 ||
        terminal.at("pid") == state.at("requester").at("pid") ||
        warmup->at("turn") != 0 || warmup->at("completed") != true ||
        warmup->at("checkpointWritten") != true || warmup->at("planDigest") == "" ||
        warmup->at("requestId") == "" || warmup->at("clockDomain") != measured.at("clockDomain") ||
        nonnegativeInteger(warmup->at("finishedSteadyNs")) >
          nonnegativeInteger(measured.at("startedSteadyNs")))
      chainFailure("deployment-warmup-request");
    for (const auto& round : requester.requests) {
      if (round.at("requestId") == warmup->at("requestId"))
        chainFailure("deployment-warmup-request-reused");
    }
  }
  std::vector<StatisticsRows> providers;
  std::vector<std::pair<std::filesystem::path, bool>> providerKvCaptures;
  std::map<std::string, std::vector<std::string>> gpuUuids;
  std::set<std::string> gpuNodes;
  const auto requesterHost = slurm ? roleReceipts.at(requesterId).at("host").get<std::string>() : "";
  std::set<std::string> identities;
  unsigned requesters = 0;
  for (const auto& actor : config.at("actors")) {
    const auto id = actor.at("id").get<std::string>();
    if (!launched.count(id)) chainFailure("deployment-actor-not-launched");
    if (actor.at("kind") == "requester") {
      ++requesters;
      if (actor.at("identity") != owner.at("requester_identity"))
        chainFailure("deployment-requester-identity");
    }
    if (actor.at("kind") != "provider") continue;
    const auto identity = actor.at("identity").get<std::string>();
    if (!identities.insert(identity).second) chainFailure("deployment-provider-identity");
    const auto roleCount = roleCounts.find(identity);
    if (!automaticPlacement && roleCount == roleCounts.end())
      chainFailure("deployment-role-map");
    const auto statisticsPath = actor.contains("parameters")
      ? actor.at("parameters").value("statistics-file", (actorRoot(id) / (id + "-statistics.jsonl")).string())
      : (actorRoot(id) / (id + "-statistics.jsonl")).string();
    const auto rolesPerRound = roleCount == roleCounts.end() ? 1 : roleCount->second;
    providers.push_back(readStatistics(statisticsPath,
      "ndnsf-di-native-request-statistics-v1", rounds + (warmup ? 1U : 0U), true,
      automaticPlacement, rolesPerRound));
    if (warmup) {
      auto& provider = providers.back();
      std::set<std::string> warmedRoles;
      auto end = provider.requests.begin() + static_cast<std::ptrdiff_t>(rolesPerRound);
      for (auto row = provider.requests.begin(); row != end; ++row) {
        const auto role = row->at("role").get<std::string>();
        if (!placement.contains(role) || placement.at(role) != identity ||
            !warmedRoles.insert(role).second || row->at("clockDomain") != warmup->at("clockDomain") ||
            nonnegativeInteger(row->at("finishedSteadyNs")) >
              nonnegativeInteger(requester.requests.front().at("startedSteadyNs")))
          chainFailure("deployment-warmup-role");
        validateProviderStatistics(provider, *row, warmup->at("requestId").get<std::string>(),
                                   warmup->at("planDigest").get<std::string>(), identity);
      }
      provider.warmupRequests.assign(provider.requests.begin(), end);
      provider.requests.erase(provider.requests.begin(), end);
    }
    if (exact) {
      const bool captureLogits = actor.contains("parameters") &&
        actor.at("parameters").contains("capture-logits-output");
      providerKvCaptures.emplace_back(statisticsPath + ".kv-complete", captureLogits);
    }
    providers.back().actor = id;
    if (slurm) {
      providers.back().host = roleReceipts.at(id).at("host").get<std::string>();
      if (!actor.at("resources").at("gpu_devices").empty()) {
        gpuUuids.emplace(id, validateGpuAdmission(root, state, config, actor, roleReceipts.at(id)));
        gpuNodes.insert(actor.at("node").get<std::string>());
      }
    }
    if (providers.back().provider != identity)
      chainFailure("deployment-provider-identity");
  }
  // Deployment mode also supports a declared single-stage CPU workload.
  // Per-round role/checkpoint coverage below still admits every executed role.
  if (providers.empty() || requesters != 1)
    chainFailure("deployment-role-coverage");
  if (exact && providers.size() != exact->providers)
    chainFailure("deployment-exact-provider-count");
  if (requireDistributedGpu && gpuNodes.size() < 2)
    chainFailure("deployment-distributed-gpu-required");

  NativeJson results = NativeJson::array();
  NativeJson initial;
  std::vector<std::int64_t> prefix;
  std::set<std::string> requests;
  std::set<const NativeJson*> consumedObservations;
  NativeJson initialPlacement;
  std::uint64_t previousFinish = 0;
  for (unsigned round = 0; round < rounds; ++round) {
    if (groupedTurns && round % 2 == 0)
      prefix.clear();
    const auto parentPrefixTokens = prefix.size();
    const auto& row = requester.requests.at(round);
    const auto requestId = row.at("requestId").get<std::string>();
    const auto plan = row.at("planDigest").get<std::string>();
    if (nonnegativeInteger(row.at("turn")) != round || row.at("completed") != true || plan.empty() ||
        requestId.empty() || !requests.insert(requestId).second)
      chainFailure("deployment-request-incomplete");
    std::vector<std::pair<const StatisticsRows*, const NativeJson*>> observations;
    NativeJson observedPlacement = NativeJson::object();
    for (const auto& provider : providers) {
      const bool matchRequestId = automaticPlacement || roleCounts.at(provider.provider) > 1;
      for (std::size_t index = 0; index < provider.requests.size(); ++index) {
        const auto& observation = provider.requests.at(index);
        if (matchRequestId ? observation.at("requestId") != requestId : index != round)
          continue;
        const auto role = observation.at("role").get<std::string>();
        if (role.empty() || observedPlacement.contains(role) ||
            !consumedObservations.insert(&observation).second)
          chainFailure("deployment-checkpoint-role-coverage");
        observedPlacement[role] = provider.provider;
        observations.emplace_back(&provider, &observation);
      }
    }
    if (handoff) {
      const auto& control = requesterConfig.at("kv_handoff");
      const auto& expectedRoles = control.at("roles");
      if (observedPlacement.size() != expectedRoles.size())
        chainFailure("deployment-handoff-role-coverage");
      for (auto role = expectedRoles.begin(); role != expectedRoles.end(); ++role) {
        if (!observedPlacement.contains(role.key()))
          chainFailure("deployment-handoff-role-coverage");
      }
      if (round == 0) {
        initialPlacement = observedPlacement;
        if (request.contains("provider_names") && !request.at("provider_names").empty()) {
          for (const auto& provider : observedPlacement) {
            if (std::find(request.at("provider_names").begin(),
                          request.at("provider_names").end(), provider) ==
                request.at("provider_names").end())
              chainFailure("deployment-handoff-initial-provider");
          }
        }
      }
      if (round <= nonnegativeInteger(control.at("after_turn"))) {
        if (observedPlacement != initialPlacement)
          chainFailure("deployment-handoff-early-placement-change");
      }
      else if (control.value("wait_for_departure", false)) {
        if (observedPlacement == initialPlacement)
          chainFailure("deployment-handoff-placement-unchanged");
      }
      else {
        for (auto role = expectedRoles.begin(); role != expectedRoles.end(); ++role) {
          if (observedPlacement.at(role.key()) != role.value().at("destination_provider"))
            chainFailure("deployment-handoff-destination");
        }
      }
      placement = observedPlacement;
    }
    else if (automaticPlacement && round == 0) {
      if (observedPlacement.empty())
        chainFailure("deployment-role-map");
      if (request.contains("provider_names") && !request.at("provider_names").empty()) {
        for (const auto& provider : observedPlacement) {
          if (std::find(request.at("provider_names").begin(),
                        request.at("provider_names").end(), provider) ==
              request.at("provider_names").end())
            chainFailure("deployment-initial-provider");
        }
      }
      placement = observedPlacement;
    }
    if (observedPlacement != placement)
      chainFailure("deployment-role-map");
    if (minindn) {
      std::set<std::string> executionNamespaces;
      for (const auto& observation : observations) {
        for (const auto& actor : config.at("actors")) {
          if (actor.at("id") == observation.first->actor)
            executionNamespaces.insert(state.at("facility").at("nodes")
              .at(actor.at("node").get<std::string>()).at("network_namespace")
              .get<std::string>());
        }
      }
      if (exact && (observations.size() != exact->providers ||
                    executionNamespaces.size() != exact->providers))
        chainFailure("deployment-exact-provider-namespace-cover");
      if (providers.size() == 1) {
        std::string requesterNamespace;
        for (const auto& actor : config.at("actors")) {
          if (actor.at("id") == requesterId) {
            requesterNamespace = state.at("facility").at("nodes")
              .at(actor.at("node").get<std::string>()).at("network_namespace")
              .get<std::string>();
          }
        }
        if (observations.size() != placement.size() || executionNamespaces.size() != 1 ||
            requesterNamespace.empty() || executionNamespaces.count(requesterNamespace) != 0)
          chainFailure("deployment-minindn-single-stage-not-remote");
      }
      else if (executionNamespaces.size() < 2)
        chainFailure("deployment-minindn-execution-not-distributed");
    }
    NativeJson roleMap = NativeJson::array();
    for (auto role = placement.begin(); role != placement.end(); ++role)
      roleMap.push_back(NativeJson::array({role.key(), role.value()}));
    const auto roleMapDigest = ndnsf::di::nativePlanningDigest(
      ndnsf::di::nativeCanonicalJson(roleMap));
    const auto interval = *statisticsInterval(row, "startedSteadyNs", "finishedSteadyNs");
    if (interval.first < previousFinish) chainFailure("deployment-turn-order");
    previousFinish = interval.second;
    const auto& turn = turns.at(round);
    const auto output = readJson(turn.at("output_file").get<std::string>());
    const auto generation = validateGenerationOutput(request,
      readJson(turn.at("options_file").get<std::string>()), output,
      requireMultiToken, &row);
    const auto tokenTotal = generation.at("generatedTokens").get<std::uint64_t>();
    if (exact && (tokenTotal != exact->tokensPerTurn ||
                  generation.at("maxNewTokens") != exact->tokensPerTurn ||
                  generation.at("finishReason") != "max_tokens"))
      chainFailure("deployment-exact-token-budget:turn=" + std::to_string(round) +
                   ":expected=" + std::to_string(exact->tokensPerTurn) +
                   ":actual=" + std::to_string(tokenTotal));
    if (fixed && (tokenTotal != fixed->outputTokens ||
                  generation.at("maxNewTokens") != fixed->outputTokens ||
                  generation.at("finishReason") != "max_tokens"))
      chainFailure("deployment-fixed-role-output-budget:turn=" + std::to_string(round));
    const std::filesystem::path inputPath(turn.at("input_file").get<std::string>());
    if (!std::filesystem::is_regular_file(inputPath) ||
        std::filesystem::file_size(inputPath) > 16U * 1024U * 1024U)
      chainFailure("deployment-input-bound");
    const auto bytes = readFile(inputPath);
    const auto tensors = ndnsf::di::decodeTensorBundle(
      std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
    unsigned inputTensors = 0;
    for (const auto& tensor : tensors) {
      if (tensor.name != "input_ids") continue;
      ++inputTensors;
      if (tensor.elementType != ndnsf::di::TensorElementType::Int64 ||
          tensor.shape.size() != 2 || tensor.shape.front() != 1 ||
          tensor.shape.back() <= 0 || tensor.payload.size() / 8 !=
            static_cast<std::size_t>(tensor.shape.back()) || tensor.payload.size() % 8)
        chainFailure("deployment-input-token-layout");
      for (std::size_t offset = 0; offset < tensor.payload.size(); offset += 8) {
        std::uint64_t token = 0;
        for (unsigned byte = 0; byte < 8; ++byte)
          token |= std::uint64_t(tensor.payload[offset + byte]) << (byte * 8);
        if (token > INT64_MAX) chainFailure("deployment-input-token");
        prefix.push_back(static_cast<std::int64_t>(token));
      }
    }
    if (inputTensors != 1) chainFailure("deployment-input-token-count");
    const auto prefillPrefixTokens = prefix.size();
    if (fixed && prefillPrefixTokens - parentPrefixTokens != fixed->inputTokens)
      chainFailure("deployment-fixed-role-input-budget:turn=" + std::to_string(round));
    for (const auto& token : output.at("tokenIds")) prefix.push_back(token.get<std::int64_t>());
    const auto checkpoint = readJson(turn.at("checkpoint_output_file").get<std::string>());
    const auto contextEpoch = groupedTurns ? round % 2 + 1 : round + 1;
    const auto parentContextEpoch = groupedTurns ? round % 2 : round;
    const auto configuredConversationId = conversation.at("turn").value(
      "conversation_id", std::string{});
    const auto expectedConversationId = groupedTurns
      ? turn.at("conversation_id").get<std::string>()
      : !configuredConversationId.empty() ? configuredConversationId
        : (round == 0 ? checkpoint : initial).at("conversationId").get<std::string>();
    if (expectedConversationId.size() < 16 ||
        expectedConversationId.find_first_of("/\\") != std::string::npos)
      chainFailure("deployment-checkpoint-conversation-id");
    if (checkpoint.at("schema") != "ndnsf-di-conversation-checkpoint-v1" ||
        nonnegativeInteger(checkpoint.at("version")) != 1 ||
        nonnegativeInteger(checkpoint.at("contextEpoch")) != contextEpoch ||
        nonnegativeInteger(checkpoint.at("parentContextEpoch")) != parentContextEpoch ||
        nonnegativeInteger(checkpoint.at("prefixTokenCount")) != prefix.size() ||
        checkpoint.at("logicalPrefixDigest") != ndnsf::di::nativeConversationPrefixDigest(prefix) ||
        checkpoint.at("conversationId") != expectedConversationId ||
        checkpoint.at("serviceName") != owner.at("service_name") ||
        checkpoint.at("serviceName") != request.at("service") ||
        checkpoint.at("requesterIdentity") != owner.at("requester_identity") ||
        checkpoint.at("securityDomainDigest") != owner.at("security_domain_digest") ||
        checkpoint.at("securityDomainDigest") != request.at("security_policy_digest") ||
        checkpoint.at("planRoleMapDigest") != roleMapDigest ||
        nonnegativeInteger(checkpoint.at("issuedAtMs")) >=
          nonnegativeInteger(checkpoint.at("expiresAtMs")))
      chainFailure("deployment-checkpoint-binding");
    auto unsignedCheckpoint = checkpoint;
    unsignedCheckpoint.erase("checkpointDigest");
    unsignedCheckpoint.erase("signature");
    if (checkpoint.at("checkpointDigest") != ndnsf::di::nativePlanningDigest(
          ndnsf::di::nativeConversationCanonicalJson(unsignedCheckpoint)))
      chainFailure("deployment-checkpoint-digest");
    if (round == 0) initial = checkpoint;
    for (const auto* key : {"modelContractDigest", "securityDomainDigest", "planRoleMapDigest"}) {
      if (!checkpoint.at(key).is_string() || checkpoint.at(key).get<std::string>().empty() ||
          ((!handoff || std::string(key) != "planRoleMapDigest") &&
           checkpoint.at(key) != initial.at(key)))
        chainFailure("deployment-checkpoint-contract");
    }
    const auto& receipts = checkpoint.at("roleReceiptDigests");
    std::set<std::string> roles;
    std::map<std::pair<std::string, std::uint64_t>, std::string> executionPids;
    unsigned publishers = 0;
    std::optional<std::uint64_t> attempt;
    for (const auto& observed : observations) {
      const auto& provider = *observed.first;
      const auto& observation = *observed.second;
      validateProviderStatistics(provider, observation, requestId, plan, provider.provider);
      const auto devices = gpuUuids.find(provider.actor);
      if (devices != gpuUuids.end())
        validateGpuExecution(observation, provider, round, roleReceipts.at(provider.actor), devices->second);
      const auto role = observation.at("role").get<std::string>();
      if (!roles.insert(role).second || !receipts.contains(role) ||
          !placement.contains(role) || placement.at(role) != provider.provider ||
          !receipts.at(role).is_string() || receipts.at(role).get<std::string>().empty() ||
          nonnegativeInteger(observation.at("epochsExecuted")) != tokenTotal + 1)
        chainFailure("deployment-checkpoint-role-coverage");
      const auto currentAttempt = nonnegativeInteger(observation.at("attemptEpoch"));
      if (attempt && *attempt != currentAttempt) chainFailure("deployment-attempt-binding");
      attempt = currentAttempt;
      if (exact || (fixed && slurm)) {
        const auto& prefill = observation.at("cacheObservations").at(0);
        if (prefill.at("conversationStateHit") != (round != 0) ||
            nonnegativeInteger(prefill.at("prefixWorkAvoided")) != parentPrefixTokens ||
            nonnegativeInteger(prefill.at("representedPrefixTokenCount")) != prefillPrefixTokens)
          chainFailure("deployment-exact-parent-state:turn=" + std::to_string(round) +
                       ":role=" + role);
        if (tokenInputRoles.count(role)) {
          const auto& cache = observation.at("cacheObservations");
          for (std::size_t epoch = 0; epoch < cache.size(); ++epoch) {
            const auto expected = epoch == 0 ? prefillPrefixTokens - parentPrefixTokens : 1;
            const auto observed = nonnegativeInteger(cache.at(epoch).at("actualNewInputExtent"));
            if (observed != expected)
              chainFailure("deployment-exact-token-input:turn=" + std::to_string(round) +
                           ":epoch=" + std::to_string(epoch) + ":role=" + role +
                           ":expected=" + std::to_string(expected) +
                           ":actual=" + std::to_string(observed));
          }
        }
      }
      if (exact || fixed || hasSharedRoles) {
        const std::string binding = exact ? "deployment-exact-execution" :
                                           "deployment-role-execution";
        const auto& finalExecution = observation.at("finalExecutionEvidence");
        if (finalExecution.is_null())
          chainFailure(binding + "-missing");
        const auto evidence = ndnsf::di::executionEvidenceFromJson(finalExecution.dump());
        const auto artifact = evidence.artifactDigests.find(role);
        const auto admittedModel = observation.at("admittedModelDigest").get<std::string>();
        const auto admittedArtifact =
          observation.at("admittedArtifactDigest").get<std::string>();
        const auto& launchReceipt = slurm ? roleReceipts.at(provider.actor) : state;
        const auto& launches = launchReceipt.at("launches");
        const char* processProof = slurm &&
          launchReceipt.at("cleanup_scope") == "HOST_AND_NATIVE_PROCESS_GROUPS"
            ? "namespace_proof" : "proof";
        const auto launch = std::find_if(launches.begin(), launches.end(), [&] (const auto& item) {
          return item.at("id") == provider.actor;
        });
        if (launch == launches.end() || evidence.processId == 0 ||
            evidence.processId != nonnegativeInteger(launch->at(processProof).at("pid")) ||
            executionPids.emplace(std::make_pair(provider.host, evidence.processId),
                                  provider.actor).first->second != provider.actor ||
            admittedModel.empty() || evidence.modelDigest != admittedModel ||
            admittedArtifact.empty() || artifact == evidence.artifactDigests.end() ||
            artifact->second != admittedArtifact ||
            !evidence.realCompute || !evidence.executionCompleted || evidence.exactForwardCacheHit ||
            evidence.providerName != provider.provider || evidence.providerBootId != provider.boot ||
            evidence.requestId != requestId || evidence.planDigest != plan ||
            evidence.attemptEpoch != currentAttempt ||
            evidence.roles != std::vector<std::string>{role})
          chainFailure(binding + "-binding:turn=" + std::to_string(round) +
                       ":role=" + role);
      }
      const auto providerInterval = *statisticsInterval(
        observation, "startedSteadyNs", "finishedSteadyNs");
      if ((!slurm || matchesHost(requesterHost, provider.host)) &&
          (providerInterval.first < interval.first || providerInterval.second > interval.second)) {
        // Say which role and by how much. A bare reason string left this failure unreadable: the
        // interval comparison that produced it could not be reproduced from the statistics I
        // could see, so the next occurrence has to identify itself.
        std::ostringstream detail;
        detail << "deployment-provider-request-window"
               << " round=" << round
               << " role=" << role
               << " provider=" << provider.provider
               << " beforeByNs=" << (interval.first > providerInterval.first
                   ? interval.first - providerInterval.first : 0)
               << " afterByNs=" << (providerInterval.second > interval.second
                   ? providerInterval.second - interval.second : 0);
        chainFailure(detail.str());
      }
      const auto events = nonnegativeInteger(observation.at("eventsPublished"));
      if (events) {
        ++publishers;
        if (events != tokenTotal) chainFailure("deployment-stream-event-count");
      }
    }
    if (publishers != 1 || !receipts.is_object() || receipts.size() != roles.size())
      chainFailure("deployment-stream-role-coverage");
    results.push_back({{"requestId", requestId}, {"planDigest", plan},
      {"generatedTokens", tokenTotal}, {"contextEpoch", contextEpoch},
      {"newInputTokens", prefillPrefixTokens - parentPrefixTokens},
      {"prefixTokens", prefix.size()}, {"finishReason", generation.at("finishReason")}});
  }
  for (const auto& provider : providers) {
    for (const auto& observation : provider.requests) {
      if (!consumedObservations.count(&observation))
        chainFailure("deployment-unconsumed-provider-request");
    }
  }
  NativeJson receipt{{"scope", "deployment-quiet-execution"}, {"bootId", boot},
    {"platform", slurm ? "slurm-apptainer" : minindn ? "minindn" : "single-host"},
    {"declaredComputeProviders", providers.size()},
    {"gpuNodes", gpuNodes}, {"distributedGpu", requireDistributedGpu ? "VERIFIED" : "NOT_REQUIRED"},
    {"configurationSha256", digest}, {"rounds", results}, {"cleanup", "ZERO_NONFORCED"},
    {"materialFetch", "NOT_EVALUATED"}, {"grantAudit", "NOT_EVALUATED"},
    {"placementAudit", "NOT_EVALUATED"}, {"restoreAudit", "NOT_EVALUATED"},
    {"checkpointAuthentication", "NOT_EVALUATED"}, {"fullPathQualification", "NOT_RUN"}};
  if (warmup) {
    receipt["warmupRequestId"] = warmup->at("requestId");
  }
  if (modelReference) {
    std::set<std::string> versions;
    for (const auto& provider : providers)
      for (const auto& row : provider.requests)
        versions.insert(row.at("finalExecutionEvidence").at("runtimeVersion").get<std::string>());
    if (versions.size() != 1) chainFailure("reference-provider-runtime-version");
    auto referenceRequester = bindReferenceSource(requesterConfig, referenceSourcePath, receipt);
    std::vector<spec220::oracle::CompleteKvCapture> captures;
    if (exact) {
      for (std::size_t i = 0; i < providers.size(); ++i) {
        const auto& provider = providers[i];
        const auto& [directory, captureLogits] = providerKvCaptures.at(i);
        captures.push_back({directory, provider.provider, provider.boot, provider.requests,
                            captureLogits, &provider.warmupRequests});
      }
    }
    receipt["modelReference"] = spec220::oracle::validateOnnxReference(
      referenceRequester, *versions.begin(), captures, cudaReferenceDevice);
    receipt["checkpointAuthentication"] = receipt.at("modelReference").at("checkpointAuthentication");
    receipt["scope"] = cudaReferenceDevice ? "deployment-unsplit-cuda-diagnostic"
                                          : "deployment-unsplit-model-reference";
    if (cudaReferenceDevice) receipt["referenceCudaDevice"] = *cudaReferenceDevice;
  }
  if (exact) {
    receipt["exactConversation"] = {{"tokensPerTurn", exact->tokensPerTurn},
      {"providersPerTurn", exact->providers}, {"parentContinuationCounters", "MATCHED"},
      {"tokenInputRoles", tokenInputRoles}, {"tokenInputExtent", "MATCHED"}};
  }
  return receipt;
}

NativeJson validateRounds(const std::filesystem::path& root, unsigned rounds,
                         bool cacheCompatibility, bool requireMultiToken,
                         bool quietPerformance = false)
{
  std::set<std::string> requestIds;
  NativeJson receipt{{"schema", "spec189-cpp-oracle-v1"}, {"providers", 2},
                     {"terminal", true}, {"rounds", rounds}, {"roundResults", NativeJson::array()}};
  NativeJson previous, initial;
  std::map<std::string, NativeJson> roleBindings;
  RoundEvidence view;
  StatisticsRows requesterStatistics;
  std::array<StatisticsRows, 2> providerStatistics;
  if (quietPerformance) {
    requesterStatistics = readStatistics(root / "requester-statistics.jsonl",
      "ndnsf-di-native-requester-statistics-v1", rounds, false);
    for (unsigned provider = 0; provider < 2; ++provider)
      providerStatistics[provider] = readStatistics(
        root / ("provider-" + std::to_string(provider) + "-statistics.jsonl"),
        "ndnsf-di-native-request-statistics-v1", rounds, true);
  }
  for (unsigned round = 0; round < rounds; ++round) {
    std::string requestId, planDigest;
    if (quietPerformance) {
      const auto& requester = requesterStatistics.requests.at(round);
      requestId = requester.at("requestId").get<std::string>();
      planDigest = requester.at("planDigest").get<std::string>();
      if (requestId.empty() || planDigest.empty() || requester.at("completed") != true)
        chainFailure("statistics-incomplete-request");
      if (!requestIds.insert(requestId).second) chainFailure("duplicate-request-id");
      const auto requestWall = *statisticsInterval(requester,
                                                   "startedSteadyNs", "finishedSteadyNs");
      statisticsInterval(requester, "startedProcessCpuNs", "finishedProcessCpuNs", true);
      for (unsigned provider = 0; provider < 2; ++provider) {
        validateProviderStatistics(providerStatistics[provider],
          providerStatistics[provider].requests.at(round), requestId, planDigest,
          "/example/ndnsf-qwen06b/provider-" + std::to_string(provider));
        const auto& metrics = providerStatistics[provider].requests.at(round).at("runtimeMetrics");
        for (const auto& sample : metrics) {
          const auto call = *statisticsInterval(sample.at("lastBackendExecution"),
                                                "startedSteadyNs", "finishedSteadyNs");
          if (call.first < requestWall.first || call.second > requestWall.second)
            chainFailure("statistics-request-window");
        }
      }
      if (providerStatistics[0].requests.at(round).at("role") ==
            providerStatistics[1].requests.at(round).at("role") ||
          providerStatistics[0].requests.at(round).at("attemptEpoch") !=
            providerStatistics[1].requests.at(round).at("attemptEpoch"))
        chainFailure("statistics-binding");
    }
    else {
      const auto logPath = root / ("requester-" + std::to_string(round) + ".log");
      if (!std::filesystem::is_regular_file(logPath)) chainFailure("missing-round-file");
      const auto requester = readFile(logPath);
      const auto successes = recordsContaining(requester, "NATIVE_REQUEST_SUCCEEDED");
      if (successes.size() != 1) chainFailure("requester-not-success");
      auto success = markerFields(successes.front(), "NATIVE_REQUEST_SUCCEEDED");
      requestId = success["request"];
      planDigest = success["plan"];
      if (requestId.empty() || planDigest.empty()) chainFailure("requester-identity-missing");
      if (!requestIds.insert(requestId).second) chainFailure("duplicate-request-id");
      if (requester.find("NATIVE_REQUEST_FAILED") != std::string::npos ||
          requester.find("NATIVE_REQUEST_STAGE_FAILED") != std::string::npos)
        chainFailure("requester-failed");
      const auto commits = recordsContaining(requester, "NDNSF_DI_NATIVE_SELECTION_COMMITTED");
      if (commits.size() != 1) chainFailure("selection-commit-missing-or-duplicate");
      auto commit = markerFields(commits.front(), "NDNSF_DI_NATIVE_SELECTION_COMMITTED");
      if (commit["requestId"] != requestId || commit["planDigest"] != planDigest ||
          commit["attemptEpoch"].empty()) chainFailure("identity-mismatch");
      if (cacheCompatibility) validateCacheCompatibilityMode(root, round);
      view.write("requester-0.log", requester);
      for (unsigned provider = 0; provider < 2; ++provider) {
        const auto name = "provider-" + std::to_string(provider) + ".log";
        const auto scoped = scopeProvider(readFile(root / name), requestId);
        const auto selections = recordsContaining(scoped, "NDNSF_DI_NATIVE_SELECTION_ACCEPTED");
        if (selections.size() != 1) chainFailure("round-selection-missing-or-duplicate");
        auto selected = markerFields(selections.front(), "NDNSF_DI_NATIVE_SELECTION_ACCEPTED");
        if (selected["planDigest"] != planDigest || selected["attemptEpoch"] != commit["attemptEpoch"])
          chainFailure("identity-mismatch");
        view.write(name, scoped);
      }
      // All existing full-path material and authorization gates remain in force;
      // suppress intermediate PASS so a bad later round cannot yield any PASS.
      validatePlacementOnly(view.root, cacheCompatibility, false);
      std::string observedRequest = requestId, observedPlan = planDigest;
      bool terminal = false;
      for (unsigned provider = 0; provider < 2; ++provider)
        validateProvider(view.root / ("provider-" + std::to_string(provider) + ".log"),
          "/example/ndnsf-qwen06b/provider-" + std::to_string(provider),
          observedRequest, observedPlan, terminal);
      if (!terminal) chainFailure("tail-terminal-missing");
    }
    const auto generation = validateMultiTokenOutput(root, round, requireMultiToken,
      quietPerformance ? &requesterStatistics.requests.at(round) : nullptr);
    if (quietPerformance) {
      unsigned publishingProviders = 0;
      for (const auto& provider : providerStatistics) {
        const auto& observation = provider.requests.at(round);
        // Conversation completion includes one state-only checkpoint pass.
        if (nonnegativeInteger(observation.at("epochsExecuted")) !=
              generation.at("generatedTokens").get<std::uint64_t>() + 1)
          chainFailure("statistics-generation-coverage");
        const auto events = nonnegativeInteger(observation.at("eventsPublished"));
        if (events != 0) {
          ++publishingProviders;
          if (events != generation.at("generatedTokens"))
            chainFailure("statistics-event-count");
        }
      }
      if (publishingProviders != 1) chainFailure("statistics-event-count");
    }
    const auto config = readJson(root / "requester" / roundJson("config", round));
    const auto checkpoint = readJson(root / "requester" / roundJson("conversation-state", round));
    const auto& conversation = config.at("conversation");
    const auto& turn = conversation.at("turn");
    if (conversation.value("checkpoint_output_file", "") != roundJson("conversation-state", round))
      chainFailure("checkpoint-output-path-mismatch");
    if (checkpoint.value("schema", "") != "ndnsf-di-conversation-checkpoint-v1" ||
        nonnegativeInteger(checkpoint.at("version")) != 1 ||
        nonnegativeInteger(checkpoint.at("contextEpoch")) != round + 1 ||
        nonnegativeInteger(checkpoint.at("parentContextEpoch")) != round)
      chainFailure("checkpoint-epoch-mismatch");
    for (const auto* key : {"conversationId", "serviceName", "requesterIdentity", "modelContractDigest",
                            "securityDomainDigest", "planRoleMapDigest", "checkpointDigest"}) {
      if (!checkpoint.at(key).is_string() || checkpoint.at(key).get<std::string>().empty())
        chainFailure("checkpoint-binding-missing");
      if (round && std::string(key) != "checkpointDigest" && checkpoint.at(key) != initial.at(key))
        chainFailure("checkpoint-binding-mismatch");
    }
    const auto& owner = conversation.at("owner");
    if (owner.at("requester_identity") != checkpoint.at("requesterIdentity") ||
        owner.at("service_name") != checkpoint.at("serviceName") ||
        owner.at("security_domain_digest") != checkpoint.at("securityDomainDigest") ||
        config.at("request").at("service") != checkpoint.at("serviceName") ||
        config.at("request").at("security_policy_digest") != checkpoint.at("securityDomainDigest"))
      chainFailure("config-binding-mismatch");
    std::uint64_t parentCount = 0;
    std::size_t inputCount = 0;
    if (round == 0) {
      if (turn.value("mode", "") != "FULL_CONTEXT" || turn.contains("parent_state_file") ||
          nonnegativeInteger(turn.at("parent_context_epoch")) != 0 ||
          turn.at("conversation_id") != checkpoint.at("conversationId"))
        chainFailure("initial-context-mismatch");
      inputCount = tokenCount(turn.at("canonical_token_ids"));
      initial = checkpoint;
    }
    else {
      if (turn.value("mode", "") != "APPEND_DELTA" ||
          turn.value("parent_state_file", "") != roundJson("conversation-state", round - 1) ||
          (turn.contains("parent_context_epoch") && nonnegativeInteger(turn.at("parent_context_epoch")) != round) ||
          (turn.contains("conversation_id") && turn.at("conversation_id") != initial.at("conversationId")) ||
          (turn.contains("parent_checkpoint_digest") && turn.at("parent_checkpoint_digest") != previous.at("checkpointDigest")))
        chainFailure("parent-config-mismatch");
      parentCount = nonnegativeInteger(previous.at("prefixTokenCount"));
      inputCount = tokenCount(turn.at("delta_token_ids"));
    }
    const auto count = nonnegativeInteger(checkpoint.at("prefixTokenCount"));
    if (count < parentCount || count - parentCount != inputCount + generation.at("generatedTokens").get<std::size_t>())
      chainFailure("checkpoint-prefix-mismatch");
    const auto& roleReceipts = checkpoint.at("roleReceiptDigests");
    if (!roleReceipts.is_object() || roleReceipts.size() != 2) chainFailure("checkpoint-roles-mismatch");
    for (unsigned provider = 0; provider < 2; ++provider) {
      if (quietPerformance) {
        const auto& observation = providerStatistics[provider].requests.at(round);
        const auto role = observation.at("role").get<std::string>();
        if (!roleReceipts.contains(role) || !roleReceipts.at(role).is_string() ||
            roleReceipts.at(role).get<std::string>().empty())
          chainFailure("checkpoint-roles-mismatch");
        const auto owner = observation.at("provider").get<std::string>();
        if (round && roleBindings.at(owner) != role) chainFailure("placement-binding-changed");
        roleBindings[owner] = role;
        continue;
      }
      const auto path = view.root / ("provider-" + std::to_string(provider) + ".log");
      const auto text = readFile(path);
      const auto placement = validatePlacementProvider(path,
        "/example/ndnsf-qwen06b/provider-" + std::to_string(provider));
      const auto& s = placement.selection;
      if (!roleReceipts.contains(s.role) || !roleReceipts.at(s.role).is_string() ||
          roleReceipts.at(s.role).get<std::string>().empty()) chainFailure("checkpoint-roles-mismatch");
      const NativeJson binding{{"role", s.role}, {"manifest", s.manifestDigest}, {"graph", s.graphDigest},
        {"initializer", s.initializerDigest}, {"artifact", s.artifactDigest}, {"begin", s.layerBegin}, {"end", s.layerEnd}};
      if (!round) roleBindings[s.provider] = binding;
      else if (roleBindings.at(s.provider) != binding) chainFailure("placement-binding-changed");
      if (!round) continue;
      const auto restores = recordsContaining(text, "NDNSF_DI_CONVERSATION_KV_RESTORED");
      if (restores.size() != 1) chainFailure("restore-missing-or-duplicate");
      auto restore = markerFields(restores.front(), "NDNSF_DI_CONVERSATION_KV_RESTORED");
      if (restore["requestId"] != requestId || restore["role"] != s.role ||
          restore["parentContextEpoch"] != std::to_string(round) ||
          restore["prefixTokenCount"] != std::to_string(parentCount))
        chainFailure("restore-binding-mismatch");
      const auto restoredAt = lineContaining(text, restores.front());
      const auto stages = markers(text);
      const auto completed = std::find_if(stages.begin(), stages.end(), [](const Marker& marker) {
        return marker.stage == "EXECUTION_COMPLETED";
      });
      if (restoredAt <= placement.grantLine || completed == stages.end() || restoredAt >= completed->line)
        chainFailure("restore-outside-execution");
    }
    receipt["roundResults"].push_back(NativeJson{{"round", round}, {"requestId", requestId},
      {"planDigest", planDigest}, {"generation", generation}, {"contextEpoch", round + 1},
      {"parentContextEpoch", round}, {"prefixTokenCount", count}});
    previous = checkpoint;
  }
  return receipt;
}

void
requireRepo(bool condition, const std::string& reason)
{
  if (!condition) {
    throw std::runtime_error("SPEC190_CPP_REPO_ORACLE_FAIL boundary=REPO reason=" + reason);
  }
}

std::vector<uint8_t>
repoPayload(std::size_t size, uint8_t seed)
{
  std::vector<uint8_t> payload(size);
  for (std::size_t index = 0; index < payload.size(); ++index) {
    payload[index] = static_cast<uint8_t>((index * 29U + seed) & 0xffU);
  }
  return payload;
}

std::shared_ptr<RepoCore>
openRepoOracle(const std::filesystem::path& root,
               const std::string& owner,
               std::shared_ptr<FilesystemRepoStoreBackend>& backend)
{
  StorageCapability capability;
  capability.repoNode = "/spec190/t010/repo-oracle";
  capability.freeBytes = 16U * 1024U * 1024U;
  capability.repoMode = "persistent";
  capability.storageClasses = {"model", "intermediate"};
  backend = std::make_shared<FilesystemRepoStoreBackend>(
    root.string(), 4U * 1024U * 1024U, 1U * 1024U * 1024U, owner);
  return std::make_shared<RepoCore>(std::move(capability), backend);
}

void
validateRepoLifecycle(const std::filesystem::path& repoRoot)
{
  requireRepo(repoRoot.is_absolute(), "repo-root-must-be-absolute");
  requireRepo(repoRoot != repoRoot.root_path(), "repo-root-must-not-be-filesystem-root");
  std::error_code error;
  std::filesystem::create_directories(repoRoot, error);
  requireRepo(!error, "repo-root-create-failed");
  std::filesystem::permissions(repoRoot, std::filesystem::perms::owner_all,
                                std::filesystem::perm_options::replace, error);
  requireRepo(!error, "repo-root-permissions-failed");

  // This marker is outside the disposable workload tree. Its survival proves
  // the fixed Repo root is not treated as run-scoped cleanup staging.
  const auto fixedRootMarker = repoRoot / ".spec190-fixed-repo-root";
  if (!std::filesystem::exists(fixedRootMarker)) {
    std::ofstream marker(fixedRootMarker);
    marker << "spec190-fixed-repo-root-v1\n";
    requireRepo(static_cast<bool>(marker), "repo-root-marker-write-failed");
  }

  const auto uniqueTicks = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto uniqueSuffix = std::to_string(::getpid()) + "-" +
    std::to_string(uniqueTicks);
  const std::string objectName =
    "/example/ndnsf/spec190/t010/repo-oracle/" + uniqueSuffix;
  const std::string unrelatedName = objectName + "/unrelated";
  const auto unrelatedPayload = repoPayload(17, 3);
  const auto payloadSeed = static_cast<uint8_t>(uniqueTicks & 0xff);
  const auto firstPayload = repoPayload(4096, payloadSeed);
  const auto replacementPayload = repoPayload(4224, static_cast<uint8_t>(payloadSeed ^ 0x5a));
  std::shared_ptr<FilesystemRepoStoreBackend> backend;
  auto repo = openRepoOracle(repoRoot, "spec190-t010-oracle", backend);
  const auto baselineBytes = backend->usedBytes();

  const auto unrelated = repo->put(unrelatedName, unrelatedPayload, "stale-fixture");
  requireRepo(unrelated.objectName == unrelatedName &&
                repo->get(unrelatedName) == unrelatedPayload,
              "unrelated-existing-data-round-trip-failed");
  const auto beforeCandidateBytes = backend->usedBytes();

  RepoObjectManifest first;
  first.objectName = objectName;
  first.objectType = "model-stage";
  first.sha256 = sha256Hex(firstPayload);
  first.size = firstPayload.size();
  first.segmentCount = 1;
  first.policyEpoch = "spec190-t010";
  const auto storeWire = encodeStoreRequest(first, firstPayload);
  RepoObjectManifest decodedFirst;
  std::vector<uint8_t> decodedPayload;
  decodeStoreRequest(storeWire, decodedFirst, decodedPayload);
  requireRepo(decodedFirst.objectName == first.objectName &&
                decodedFirst.sha256 == first.sha256 && decodedPayload == firstPayload,
              "store-wire-decode-mismatch");
  const auto firstReply = parseManifestJson(toString(repo->handleStore(storeWire)));
  requireRepo(firstReply.objectName == objectName &&
                firstReply.sha256 == first.sha256 && firstReply.size == firstPayload.size(),
              "store-wire-commit-mismatch");
  requireRepo(repo->handleFetch(toBytes(objectName)) == firstPayload,
              "store-wire-fetch-mismatch");
  const auto firstManifest = parseManifestJson(
    toString(repo->handleManifest(toBytes(objectName))));
  requireRepo(firstManifest.toJson() == firstReply.toJson(),
              "manifest-query-mismatch");
  const auto catalog = parseCatalogEntryJson(toString(repo->handleCatalogLookup(
    encodeCatalogLookupRequest(objectName))));
  requireRepo(catalog.manifest.objectName == objectName &&
                catalog.manifest.sha256 == firstReply.sha256 && catalog.state == "AVAILABLE",
              "catalog-query-mismatch");
  requireRepo(backend->usedBytes() == beforeCandidateBytes + firstPayload.size(),
              "initial-payload-accounting-mismatch");

  auto replacement = first;
  replacement.sha256 = sha256Hex(replacementPayload);
  replacement.size = replacementPayload.size();
  replacement.generation = 0;
  const auto replacementReply = parseManifestJson(toString(repo->handleStore(
    encodeStoreRequest(replacement, replacementPayload))));
  requireRepo(replacementReply.objectName == objectName &&
                replacementReply.sha256 == replacement.sha256 &&
                replacementReply.generation > firstReply.generation,
              "replacement-manifest-mismatch");
  requireRepo(repo->handleFetch(toBytes(objectName)) == replacementPayload,
              "replacement-wire-fetch-mismatch");
  requireRepo(backend->usedBytes() == beforeCandidateBytes + replacementPayload.size(),
              "payload-delta-double-counted");
  const auto inventory = toString(repo->handleInventory());
  requireRepo(inventory.find(objectName) != std::string::npos &&
                inventory.find(unrelatedName) != std::string::npos,
              "inventory-lost-existing-data");

  bool competingWriterRejected = false;
  try {
    auto competing = std::make_shared<FilesystemRepoStoreBackend>(
      repoRoot.string(), 4U * 1024U * 1024U, 1U * 1024U * 1024U, "spec190-t010-competing");
    competing.reset();
  }
  catch (const std::exception& exception) {
    competingWriterRejected = std::string(exception.what()).find(
      "repo-persistence-owned") != std::string::npos;
  }
  requireRepo(competingWriterRejected, "single-writer-owner-not-enforced");

  repo.reset();
  backend.reset();
  requireRepo(std::filesystem::is_regular_file(fixedRootMarker),
              "fixed-repo-root-marker-removed");

  std::shared_ptr<FilesystemRepoStoreBackend> restartedBackend;
  auto restarted = openRepoOracle(repoRoot, "spec190-t010-restarted", restartedBackend);
  const auto restartedManifest = parseManifestJson(
    toString(restarted->handleManifest(toBytes(objectName))));
  requireRepo(restartedManifest.sha256 == replacementReply.sha256 &&
                restarted->handleFetch(toBytes(objectName)) == replacementPayload,
              "restart-read-mismatch");
  const auto restartedCatalog = parseCatalogEntryJson(toString(
    restarted->handleCatalogLookup(encodeCatalogLookupRequest(objectName))));
  requireRepo(restartedCatalog.manifest.sha256 == replacementReply.sha256 &&
                restartedCatalog.state == "AVAILABLE",
              "restart-query-mismatch");
  const auto restartedInventory = toString(restarted->handleInventory());
  requireRepo(restartedInventory.find(objectName) != std::string::npos &&
                restartedInventory.find(unrelatedName) != std::string::npos &&
                restartedBackend->usedBytes() == beforeCandidateBytes + replacementPayload.size(),
              "restart-payload-accounting-mismatch");
  requireRepo(restarted->get(unrelatedName) == unrelatedPayload,
              "restart-existing-data-mismatch");

  const auto receipt = NativeJson{
    {"schema", "spec190-cpp-repo-oracle-v1"},
    {"repoRoot", repoRoot.string()},
    {"objectName", objectName},
    {"baselineBytes", baselineBytes},
    {"beforeCandidateBytes", beforeCandidateBytes},
    {"firstPayloadBytes", firstPayload.size()},
    {"replacementPayloadBytes", replacementPayload.size()},
    {"replacementGeneration", replacementReply.generation},
    {"restartedBytes", restartedBackend->usedBytes()},
    {"wireStoreBytes", storeWire.size()},
    {"singleWriter", "PASS"},
    {"restartRead", "PASS"},
    {"payloadDelta", "PASS"},
  };
  std::cout << "SPEC190_CPP_REPO_ORACLE_PASS "
            << ndnsf::di::nativeCanonicalJson(receipt) << '\n';
}

} // namespace

int
main(int argc, char** argv)
{
  if (argc == 2 && std::string(argv[1]) == "--help") {
    std::cout << "usage: " << argv[0]
              << " [--placement-only | --cache-compatibility | --expect-revocation-failure |"
                 " --quiet-performance] [--require-multi-token] [--rounds 1..8]"
                 " --run-root DIRECTORY\n"
              << "       " << argv[0] << " --deployment-state FILE [--require-multi-token]"
                 " [--require-distributed-gpu] [--model-reference]"
                 " [--model-reference-source FILE] [--model-reference-cuda DEVICE]"
                 " [--require-exact-conversation TOKENS PROVIDERS |"
                 " --require-fixed-role-conversation INPUT_TOKENS OUTPUT_TOKENS]"
                 " [--deepseek-reference-index FILE [--deepseek-diagnostic]]\n"
              << "       " << argv[0]
                 << " --deepseek-state-reconciliation-probe FILE\n"
              << "       " << argv[0] << " --repo-lifecycle --repo-root DIRECTORY\n";
    return 0;
  }
  bool placementOnly = false, cacheCompatibility = false, expectedRevocationFailure = false,
       multiToken = false, repoLifecycle = false, invalidOptions = false,
       quietPerformance = false, distributedGpu = false, modelReference = false,
       deepseekDiagnostic = false;
  unsigned rounds = 1;
  bool roundsSeen = false;
  std::optional<ExactConversation> exact;
  std::optional<FixedRoleConversation> fixed;
  const char* runRootArg = nullptr;
  const char* repoRootArg = nullptr;
  const char* deploymentStateArg = nullptr;
  const char* referenceSourceArg = nullptr;
  const char* deepseekReferenceArg = nullptr;
  const char* reconciliationProbeArg = nullptr;
  std::optional<int> cudaReferenceDevice;
  const auto parseCount = [] (std::string_view input, std::uint64_t& count) {
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, count);
    return result.ec == std::errc{} && result.ptr == end && count > 0;
  };
  for (int i = 1; i < argc; ++i) {
    const std::string option(argv[i]);
    if (option == "--placement-only" && !placementOnly) placementOnly = true;
    else if (option == "--cache-compatibility" && !cacheCompatibility) cacheCompatibility = true;
    else if (option == "--quiet-performance" && !quietPerformance) quietPerformance = true;
    else if (option == "--expect-revocation-failure" && !expectedRevocationFailure)
      expectedRevocationFailure = true;
    else if (option == "--require-multi-token" && !multiToken) multiToken = true;
    else if (option == "--require-distributed-gpu" && !distributedGpu) distributedGpu = true;
    else if (option == "--model-reference" && !modelReference) modelReference = true;
    else if (option == "--model-reference-cuda" && !cudaReferenceDevice && i + 1 < argc) {
      const std::string_view value(argv[++i]);
      const auto end = value.data() + value.size();
      int device = -1;
      const auto parsed = std::from_chars(value.data(), end, device);
      if (parsed.ec != std::errc{} || parsed.ptr != end || device < 0) invalidOptions = true;
      else cudaReferenceDevice = device;
    }
    else if (option == "--model-reference-source" && !referenceSourceArg && i + 1 < argc)
      referenceSourceArg = argv[++i];
    else if (option == "--deepseek-reference-index" && !deepseekReferenceArg && i + 1 < argc)
      deepseekReferenceArg = argv[++i];
    else if (option == "--deepseek-diagnostic" && !deepseekDiagnostic)
      deepseekDiagnostic = true;
    else if (option == "--deepseek-state-reconciliation-probe" &&
             !reconciliationProbeArg && i + 1 < argc)
      reconciliationProbeArg = argv[++i];
    else if (option == "--require-exact-conversation" && !exact && i + 2 < argc) {
      ExactConversation counts{};
      const std::string_view tokens(argv[++i]);
      const std::string_view providers(argv[++i]);
      if (parseCount(tokens, counts.tokensPerTurn) &&
          counts.tokensPerTurn >= 2 &&
          counts.tokensPerTurn <= ndnsf::di::MAX_NATIVE_GENERATED_TOKENS &&
          parseCount(providers, counts.providers) && counts.providers >= 1)
        exact = counts;
      else
        invalidOptions = true;
    }
    else if (option == "--require-fixed-role-conversation" && !fixed && i + 2 < argc) {
      FixedRoleConversation counts{};
      const std::string_view inputTokens(argv[++i]);
      const std::string_view outputTokens(argv[++i]);
      if (parseCount(inputTokens, counts.inputTokens) &&
          parseCount(outputTokens, counts.outputTokens) &&
          counts.outputTokens <= ndnsf::di::MAX_NATIVE_GENERATED_TOKENS)
        fixed = counts;
      else
        invalidOptions = true;
    }
    else if (option == "--repo-lifecycle" && !repoLifecycle) repoLifecycle = true;
    else if (option == "--run-root" && !runRootArg && i + 1 < argc) runRootArg = argv[++i];
    else if (option == "--repo-root" && !repoRootArg && i + 1 < argc) repoRootArg = argv[++i];
    else if (option == "--deployment-state" && !deploymentStateArg && i + 1 < argc)
      deploymentStateArg = argv[++i];
    else if (option == "--rounds" && !roundsSeen && i + 1 < argc) {
      roundsSeen = true;
      const std::string count(argv[++i]);
      if (count.size() != 1 || count[0] < '1' || count[0] > '8') invalidOptions = true;
      else rounds = static_cast<unsigned>(count[0] - '0');
    }
    else invalidOptions = true;
  }
  if (invalidOptions || ((distributedGpu || modelReference) && !deploymentStateArg) ||
      (referenceSourceArg && (!modelReference || !deploymentStateArg)) ||
      (cudaReferenceDevice && (!modelReference || !deploymentStateArg || exact || fixed ||
                               deepseekReferenceArg)) ||
      (deepseekReferenceArg && !deploymentStateArg) ||
      (deepseekDiagnostic && !deepseekReferenceArg) ||
      (reconciliationProbeArg && (repoLifecycle || deploymentStateArg ||
        runRootArg != nullptr || repoRootArg != nullptr || placementOnly ||
        cacheCompatibility || expectedRevocationFailure || multiToken || roundsSeen ||
        quietPerformance || distributedGpu || modelReference || referenceSourceArg ||
        deepseekReferenceArg || deepseekDiagnostic)) ||
      (exact && (!modelReference || distributedGpu)) ||
      (fixed && (!deploymentStateArg || exact)) ||
      (deploymentStateArg && (repoLifecycle || repoRootArg || runRootArg || placementOnly ||
        cacheCompatibility || expectedRevocationFailure || quietPerformance || roundsSeen)) ||
      (repoLifecycle && (repoRootArg == nullptr || runRootArg != nullptr ||
                         placementOnly || cacheCompatibility || expectedRevocationFailure ||
                         multiToken || roundsSeen || quietPerformance)) ||
      (!repoLifecycle && !deploymentStateArg && !reconciliationProbeArg &&
        (runRootArg == nullptr || repoRootArg != nullptr)) ||
      (placementOnly && (cacheCompatibility || expectedRevocationFailure || multiToken || rounds > 1)) ||
      (expectedRevocationFailure && (placementOnly || cacheCompatibility || multiToken || roundsSeen)) ||
      (quietPerformance && (placementOnly || cacheCompatibility || expectedRevocationFailure))) {
    std::cerr << "usage: " << argv[0]
              << " [--placement-only | --cache-compatibility | --expect-revocation-failure |"
                 " --quiet-performance] [--require-multi-token] [--rounds 1..8]"
                 " --run-root DIRECTORY\n"
              << "       " << argv[0] << " --deployment-state FILE [--require-multi-token]"
                 " [--require-distributed-gpu] [--model-reference]"
                 " [--model-reference-source FILE] [--model-reference-cuda DEVICE]"
                 " [--require-exact-conversation TOKENS PROVIDERS |"
                 " --require-fixed-role-conversation INPUT_TOKENS OUTPUT_TOKENS]"
                 " [--deepseek-reference-index FILE [--deepseek-diagnostic]]\n"
              << "       " << argv[0]
                 << " --deepseek-state-reconciliation-probe FILE\n"
              << "       " << argv[0] << " --repo-lifecycle --repo-root DIRECTORY\n";
    return 2;
  }
  try {
    if (deploymentStateArg) {
      const auto receipt = validateDeployment(
        std::filesystem::absolute(deploymentStateArg), multiToken, distributedGpu, modelReference,
        referenceSourceArg ? std::filesystem::absolute(referenceSourceArg) : std::filesystem::path{},
        exact, fixed,
        deepseekReferenceArg ? std::filesystem::absolute(deepseekReferenceArg)
                             : std::filesystem::path{},
        deepseekDiagnostic, cudaReferenceDevice);
      const bool deepseekReference =
        receipt.value("scope", "") == "deepseek-independent-tensor-reference";
      const bool deepseekPass = receipt.value("status", "PASS") == "PASS";
      std::cout << (deepseekReference ?
                      (deepseekPass ? "SPEC272_CPP_DEEPSEEK_REFERENCE_PASS " :
                                      "SPEC272_CPP_DEEPSEEK_REFERENCE_FAIL ") :
                    cudaReferenceDevice ? "SPEC220_CPP_CUDA_REFERENCE_PASS " :
                    modelReference ? "SPEC220_CPP_MODEL_REFERENCE_PASS " :
                                    "SPEC217_CPP_DEPLOYMENT_EXECUTION_PASS ")
                << ndnsf::di::nativeCanonicalJson(receipt) << '\n';
      return receipt.value("status", "PASS") == "PASS" ? 0 : 1;
    }
    if (reconciliationProbeArg) {
      const auto receipt = validateDeepSeekStateReconciliationProbe(
        std::filesystem::absolute(reconciliationProbeArg));
      const bool pass = receipt.value("status", "FAIL") == "PASS";
      std::cout << (pass ? "SPEC272_CPP_DEEPSEEK_STATE_RECONCILIATION_PASS " :
                           "SPEC272_CPP_DEEPSEEK_STATE_RECONCILIATION_FAIL ")
                << ndnsf::di::nativeCanonicalJson(receipt) << '\n';
      return pass ? 0 : 1;
    }
    if (repoLifecycle) {
      validateRepoLifecycle(std::filesystem::absolute(repoRootArg));
      return 0;
    }
    const auto root = std::filesystem::absolute(runRootArg);
    if (expectedRevocationFailure) {
      validateRevocationFailure(root);
      return 0;
    }
    if (rounds > 1 || quietPerformance) {
      auto receipt = validateRounds(root, rounds, cacheCompatibility, multiToken, quietPerformance);
      if (quietPerformance) {
        receipt["scope"] = "quiet-performance";
        receipt["fullPathQualification"] = "NOT_RUN";
        for (const auto* check : {"materialFetch", "grantAudit", "placementAudit", "restoreAudit"})
          receipt[check] = "NOT_EVALUATED";
        std::cout << "SPEC189_CPP_QUIET_PERFORMANCE_PASS "
                  << ndnsf::di::nativeCanonicalJson(receipt) << '\n';
        return 0;
      }
      if (cacheCompatibility) {
        receipt["scope"] = "cache-compatible-execution";
        receipt["materialFetch"] = "NOT_EVALUATED";
        receipt["fullPathQualification"] = "NOT_RUN";
      }
      std::cout << (cacheCompatibility ? "SPEC189_CPP_CACHE_DIAGNOSTIC_PASS " : "SPEC189_CPP_ORACLE_PASS ")
                << ndnsf::di::nativeCanonicalJson(receipt) << '\n';
      return 0;
    }
    if (placementOnly) {
      validatePlacementOnly(root);
      return 0;
    }
    if (cacheCompatibility) validateCacheCompatibilityMode(root);
    // The default full execution path retains the placement material gate.
    validatePlacementOnly(root, cacheCompatibility);
    const auto requester = readFile(root / "requester-0.log");
    const auto requesterRecord = recordContaining(
      requester, "NATIVE_REQUEST_SUCCEEDED");
    if (requesterRecord.empty()) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=REQUEST_TERMINAL reason=requester-not-success");
    }
    const auto requesterId = field(requesterRecord, "request");
    const auto requesterPlan = field(requesterRecord, "plan");
    if (requesterId.empty() || requesterPlan.empty()) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=REQUEST_TERMINAL reason=requester-identity-missing");
    }
    std::string requestId;
    std::string planDigest;
    bool terminalSeen = false;
    validateProvider(root / "provider-0.log", "/example/ndnsf-qwen06b/provider-0",
                     requestId, planDigest, terminalSeen);
    validateProvider(root / "provider-1.log", "/example/ndnsf-qwen06b/provider-1",
                     requestId, planDigest, terminalSeen);
    if (requesterId != requestId || requesterPlan != planDigest) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=REQUEST_TERMINAL reason=identity-mismatch");
    }
    if (!terminalSeen) {
      throw std::runtime_error(
        "SPEC189_CPP_ORACLE_FAIL boundary=TERMINAL reason=no-terminal-provider");
    }
    // Exercise the production canonical JSON boundary so this selector is
    // linked to the same DI library used by the native request path.
    ndnsf::di::NativeJson receipt{{"schema", "spec189-cpp-oracle-v1"},
                                  {"requestId", requestId},
                                  {"planDigest", planDigest},
                                  {"providers", 2},
                                  {"terminal", true}};
    if (multiToken) receipt["generation"] = validateMultiTokenOutput(root);
    if (cacheCompatibility) {
      receipt["scope"] = "cache-compatible-execution";
      receipt["materialFetch"] = "NOT_EVALUATED";
      receipt["fullPathQualification"] = "NOT_RUN";
    }
    std::cout << (cacheCompatibility ? "SPEC189_CPP_CACHE_DIAGNOSTIC_PASS " : "SPEC189_CPP_ORACLE_PASS ")
              << ndnsf::di::nativeCanonicalJson(receipt) << '\n';
    return 0;
  }
  catch (const std::exception& error) {
    if (cudaReferenceDevice) std::cerr << "SPEC220_CPP_CUDA_REFERENCE_FAIL ";
    std::cerr << error.what() << '\n';
    return 1;
  }
}
