#include "ndnsf-di/api.hpp"
#include "interruptible-preparation.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/wan/wan-generation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeQwenPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeTokenizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-private-checkpoint-file.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/runtime-logging.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/statistics-file.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/work-statistics-json.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/protected-preparation-index.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-filesystem-artifacts.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-capability.hpp"
#include "ndnsf-distributed-repo/FilesystemRepoStoreBackend.hpp"
#include "ndnsf-distributed-repo/RepoEncryptedLargeDataStore.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/native-owned-initializer-file.hpp"
#include "ndnsf-distributed-repo/RepoSourceProvider.hpp"
#include "ndnsf-distributed-repo/RepoStoreBackend.hpp"
#include "ndnsf-distributed-repo/RepoClient.hpp"
#include "ndnsf-distributed-repo/repo-client-types.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"
#include "ndn-service-framework/PublishedContentName.hpp"

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/scope_exit.hpp>
#include <ndn-cxx/util/logger.hpp>
#include <ndn-cxx/util/sha256.hpp>
#include <ndn-cxx/util/string-helper.hpp>

#include <algorithm>
#include <atomic>
#include <array>
#include <condition_variable>
#include <csignal>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <cmath>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <future>
#include <exception>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace {

NDN_LOG_INIT(ndnsf.di.NativeRequester);

bool
diagnosticOutputEnabled()
{
  return ndn_cxx_getLogger().isLevelEnabled(ndn::util::LogLevel::WARN);
}

void
logSpec220PreparationStage(const char* stage)
{
  NDN_LOG_DEBUG(std::string("SPEC220_PREP_STAGE requester.") + stage);
}

using namespace ndnsf::di;
using boost::property_tree::ptree;

constexpr std::uint64_t MAX_NATIVE_INPUT_BYTES = 16 * 1024 * 1024;

static_assert(std::atomic<std::sig_atomic_t>::is_always_lock_free);
std::atomic<std::sig_atomic_t> interrupted{0};
std::atomic<std::sig_atomic_t> cancelCurrent{0};

std::string_view
requestPhaseName(RequestPhase phase)
{
  switch (phase) {
    case RequestPhase::QUEUED: return "QUEUED";
    case RequestPhase::PREPARING_INPUT: return "PREPARING_INPUT";
    case RequestPhase::DISCOVERING: return "DISCOVERING";
    case RequestPhase::PLANNING: return "PLANNING";
    case RequestPhase::AWAITING_EXECUTION: return "AWAITING_EXECUTION";
    case RequestPhase::EXECUTING: return "EXECUTING";
    case RequestPhase::FINALIZING: return "FINALIZING";
    case RequestPhase::SUCCEEDED: return "SUCCEEDED";
    case RequestPhase::FAILED: return "FAILED";
    case RequestPhase::CANCELLED: return "CANCELLED";
  }
  return "UNKNOWN";
}

void
logRequestProgress(const std::string& requestId, const RequestProgress& progress,
                   const char* boundary)
{
  NativeJson snapshot = {{"requestId", requestId}, {"boundary", boundary},
    {"phase", requestPhaseName(progress.phase)},
    {"completed", progress.completed ? NativeJson(*progress.completed) : NativeJson(nullptr)},
    {"total", progress.total ? NativeJson(*progress.total) : NativeJson(nullptr)}};
  if (!progress.failureCode.empty()) {
    snapshot["failureCode"] = progress.failureCode;
    snapshot["failureBoundary"] = progress.failureBoundary;
  }
  std::cout << "NATIVE_REQUEST_PROGRESS " << nativeCanonicalJson(snapshot) << std::endl;
}

void
logRequestProgress(const RequestHandle& handle, const char* boundary)
{
  logRequestProgress(handle.id(), handle.progress(), boundary);
}

void
onSignal(int)
{
  interrupted.store(1, std::memory_order_relaxed);
}

std::vector<std::uint8_t>
readBytes(const std::filesystem::path& path, std::uint64_t limit,
          std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::time_point::max())
{
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input)
    throw std::runtime_error("requester input file is unavailable: " + path.string());
  const auto size = input.tellg();
  if (size < 0 || static_cast<std::uint64_t>(size) > limit)
    throw std::runtime_error("requester input file exceeds its configured limit");
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  input.seekg(0);
  for (std::size_t offset = 0; offset < bytes.size();) {
    if (std::chrono::steady_clock::now() >= deadline)
      throw std::runtime_error("requester input file deadline expired");
    const auto length = std::min<std::size_t>(1U << 20, bytes.size() - offset);
    if (!input.read(reinterpret_cast<char*>(bytes.data() + offset), length))
      throw std::runtime_error("requester input file read failed");
    offset += length;
  }
  return bytes;
}

ptree
readJson(const std::filesystem::path& path)
{
  ptree value;
  const auto bytes = readBytes(path, NATIVE_RUNTIME_CONFIG_MAX_BYTES);
  std::istringstream input(std::string(bytes.begin(), bytes.end()));
  boost::property_tree::read_json(input, value);
  return value;
}

std::filesystem::path
relativeTo(const std::filesystem::path& base, const std::string& value)
{
  const auto path = std::filesystem::path(value);
  return path.is_absolute() ? path : base / path;
}

struct KvHandoffOptions
{
  std::size_t afterTurn = 0;
  std::chrono::milliseconds timeout{120000};
  bool waitForDeparture = false;
  std::map<std::string, std::string> destinations;
  std::map<std::string, NativeRemoteProtectedKvRoleTrustPolicyV1> trust;
};

KvHandoffOptions
readKvHandoffOptions(const ptree& value)
{
  KvHandoffOptions result;
  result.afterTurn = value.get<std::size_t>("after_turn");
  const auto timeout = value.get<int>("timeout_ms", 120000);
  if (timeout <= 0 || timeout > 600000)
    throw std::invalid_argument("kv_handoff timeout_ms must be in [1,600000]");
  result.timeout = std::chrono::milliseconds(timeout);
  result.waitForDeparture = value.get<bool>("wait_for_departure", false);
  for (const auto& entry : value.get_child("roles")) {
    if (entry.first.empty() || result.trust.size() >= 64)
      throw std::invalid_argument("kv_handoff requires bounded, named roles");
    const auto& role = entry.second;
    NativeRemoteProtectedKvRoleTrustPolicyV1 trust;
    trust.target.repoNode = role.get<std::string>("repo_node");
    trust.target.providerIdentity = role.get<std::string>("repo_provider_identity");
    trust.target.servicePrefix = role.get<std::string>("repo_service_prefix");
    if (trust.target.repoNode.empty() || trust.target.providerIdentity.empty() ||
        trust.target.servicePrefix.empty())
      throw std::invalid_argument("kv_handoff requires a complete Repo target");
    if (!result.waitForDeparture) {
      const auto destination = role.get<std::string>("destination_provider");
      if (destination.empty() || ndn::Name(destination).empty() ||
          !result.destinations.emplace(entry.first, destination).second)
        throw std::invalid_argument("kv_handoff has an invalid destination");
    }
    if (!result.trust.emplace(entry.first, std::move(trust)).second)
      throw std::invalid_argument("kv_handoff has an invalid or duplicate role");
  }
  if (result.trust.empty())
    throw std::invalid_argument("kv_handoff requires at least one role");
  return result;
}

std::vector<std::uint8_t>
readOptions(const ptree& request, const std::filesystem::path& base)
{
  const auto path = request.get_optional<std::string>("options_file");
  return path ? readBytes(relativeTo(base, *path), 4 * 1024 * 1024)
              : std::vector<std::uint8_t>{};
}

class CacheCompatibilityArtifactPublisher final : public RepositoryArtifactPublisher
{
public:
  explicit CacheCompatibilityArtifactPublisher(std::string sourceNamespace)
    : m_sourceNamespace(std::move(sourceNamespace))
  {
    if (m_sourceNamespace.rfind("sha256:", 0) != 0 || m_sourceNamespace.size() != 71 ||
        !std::all_of(m_sourceNamespace.begin() + 7, m_sourceNamespace.end(), [] (char value) {
          return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
        }))
      throw std::invalid_argument("cache compatibility source namespace is invalid");
  }

  NativePreparedCanonicalPublication publish(
    const std::string& modelKey, const std::string& serviceName,
    const NativeInspectedModel& model, const NativeCanonicalSource& source,
    const NativeCanonicalPublicationOptions& options,
    const NativeRequestControl& control) const override
  {
    control.requireActive();
    model.validate();
    const bool hasPostSelectionMaterial = source.materializedRole ||
      !source.materialPayloads.empty() || !source.layerPayloads.empty();
    if (modelKey.empty() || serviceName.empty() || hasPostSelectionMaterial ||
        source.modelBytes.size() != model.canonicalSourceBytes ||
        nativePlanningDigest(source.modelBytes.data(), source.modelBytes.size()) !=
          model.canonicalSourceDigest ||
        source.initializerBytes.has_value() != (model.canonicalInitializerBytes != 0) ||
        (source.initializerBytes &&
         (source.initializerBytes->size() != model.canonicalInitializerBytes ||
          nativePlanningDigest(source.initializerBytes->data(), source.initializerBytes->size()) !=
            model.canonicalInitializerObjectDigest)))
      throw std::runtime_error("DI_CACHE_COMPATIBILITY_SOURCE_NOT_PLAIN_CANONICAL");

    const auto prefix = std::string("/cache-compatible/") + m_sourceNamespace.substr(7);
    NativePreparedCanonicalPublication result;
    result.sourceDataName = prefix + "/source";
    result.rootDataName = prefix + "/root";
    result.artifactPrefetchRequired = false;
    if (model.canonicalInitializerBytes != 0)
      result.initializerDataName = prefix + "/initializer";
    result.artifactProfileDigest = options.artifactProfileDigest;
    result.layerManifestDigests = options.layerManifestDigests;
    for (const auto& digest : options.layerManifestDigests)
      result.layerDataNames.push_back(prefix + "/layer/" + digest.substr(7));

    NativeJson metadata{{"canonicalSourceBytes", model.canonicalSourceBytes},
      {"canonicalSourceDataName", result.sourceDataName},
      {"canonicalSourceDigest", model.canonicalSourceDigest},
      {"cacheCompatibilityNamespace", m_sourceNamespace}};
    if (model.canonicalInitializerBytes != 0) {
      metadata["canonicalInitializerBytes"] = model.canonicalInitializerBytes;
      metadata["canonicalInitializerDataName"] = result.initializerDataName;
      metadata["canonicalInitializerObjectDigest"] = model.canonicalInitializerObjectDigest;
    }
    if (!options.packageManifestDigest.empty())
      metadata["packageManifestDigest"] = options.packageManifestDigest;
    NativeJson root{{"schema", "ndnsf-di-canonical-model-manifest-v1"},
      {"state", "ACTIVE"}, {"artifactProfileDigest", options.artifactProfileDigest},
      {"modelIdentityDigest", model.descriptor.contentDigest},
      {"modelName", model.descriptor.modelName}, {"metadata", std::move(metadata)}};
    if (!options.layerManifestDigests.empty())
      root["layerManifestDigests"] = options.layerManifestDigests;
    result.canonicalManifestJson = nativeCanonicalJson(root);
    result.manifestDigest = nativePlanningDigest(result.canonicalManifestJson);
    result.publishedBytes = 0;
    result.rollbackOwned = false;
    result.validate();
    control.requireActive();
    return result;
  }

  void rollback(const NativePreparedCanonicalPublication&) const noexcept override
  {
    // The compatibility receipt owns no Core publication or serving lease.
  }

private:
  std::string m_sourceNamespace;
};

std::vector<std::string>
providerNames(const ptree& request)
{
  std::vector<std::string> result;
  const auto providers = request.get_child_optional("provider_names");
  if (!providers)
    return result;
  for (const auto& item : *providers) {
    if (!item.first.empty())
      throw std::invalid_argument("request.provider_names must be an array");
    const auto value = item.second.get_value<std::string>();
    if (value.empty() || value.front() != '/')
      throw std::invalid_argument("request.provider_names entries must be absolute names");
    result.push_back(value);
  }
  return result;
}

std::optional<std::vector<std::uint8_t>>
parentCheckpoint(const ptree& root, const std::filesystem::path& base)
{
  const auto conversation = root.get_child_optional("conversation");
  if (!conversation)
    return std::nullopt;
  const auto turn = conversation->get_child_optional("turn");
  if (!turn)
    return std::nullopt;
  const auto parent = turn->get_optional<std::string>("parent_state_file");
  if (!parent)
    return std::nullopt;
  const auto bytes = readBytes(relativeTo(base, *parent), 4 * 1024 * 1024);
  // The retired requester wrote a JSON envelope. Accept it while the public
  // API itself remains opaque and owns only the authenticated wire.
  try {
    std::stringstream stream(std::string(bytes.begin(), bytes.end()));
    ptree state;
    boost::property_tree::read_json(stream, state);
    if (const auto wire = state.get_optional<std::string>("checkpoint_wire"))
      return std::vector<std::uint8_t>(wire->begin(), wire->end());
  }
  catch (const std::exception&) {
    // A raw public checkpoint is also accepted.
  }
  return bytes;
}

std::vector<std::int64_t>
integerArray(const ptree& value, const std::string& key,
             const std::string& failure = "NATIVE_STREAM_ORACLE_FAILED")
{
  try {
    std::vector<std::int64_t> result;
    const auto array = value.get_child_optional(key);
    if (!array)
      throw std::invalid_argument(key + " must be an array");
    for (const auto& item : *array) {
      if (!item.first.empty())
        throw std::invalid_argument(key + " must be an array");
      result.push_back(item.second.get_value<std::int64_t>());
    }
    return result;
  }
  catch (const std::exception& error) {
    throw std::runtime_error(failure + ": " + error.what());
  }
}

std::vector<float>
floatArray(const ptree& value, const std::string& key)
{
  std::vector<float> result;
  const auto array = value.get_child_optional(key);
  if (!array)
    throw std::invalid_argument(key + " must be an array");
  for (const auto& item : *array) {
    if (!item.first.empty())
      throw std::invalid_argument(key + " must be an array");
    result.push_back(item.second.get_value<float>());
  }
  return result;
}

void
validateStreamOracle(const ptree& root, const Result& result, std::size_t observed)
{
  try {
    const auto oracle = root.get_child_optional("stream_oracle");
    if (!oracle)
      return;
    const auto expected = integerArray(*oracle, "token_ids");
    if (expected.empty())
      throw std::invalid_argument("stream_oracle.token_ids must not be empty");
    std::stringstream stream(std::string(result.payload.begin(), result.payload.end()));
    ptree final;
    boost::property_tree::read_json(stream, final);
    if (final.get<std::string>("schema", {}) != "NDNSF-DI-FINAL-V1" ||
        integerArray(final, "tokenIds") != expected || observed != expected.size())
      throw std::runtime_error("final sequence mismatch");
    if (diagnosticOutputEnabled())
      std::cout << "NATIVE_STREAM_ORACLE_PASS tokens=" << expected.size()
                << " events=" << observed << '\n';
  }
  catch (const std::exception& error) {
    const std::string message = error.what();
    if (message.rfind("NATIVE_STREAM_ORACLE_FAILED: ", 0) == 0)
      throw;
    throw std::runtime_error("NATIVE_STREAM_ORACLE_FAILED: malformed final payload: " + message);
  }
}

void
validateStreamEvent(const std::vector<std::int64_t>& expected,
                    const Event& event, std::size_t index)
{
  try {
    std::stringstream stream(std::string(event.payload.begin(), event.payload.end()));
    ptree value;
    boost::property_tree::read_json(stream, value);
    const auto schemaMatches = value.get<std::string>("schema", {}) == "GenerationTokenEventV1";
    const auto token = value.get<std::int64_t>("tokenId", std::numeric_limits<std::int64_t>::min());
    const auto epoch = value.get<std::uint64_t>("tokenEpoch", 0);
    if (!schemaMatches || token != expected[index] || epoch != index + 1) {
      throw std::runtime_error("event sequence mismatch at epoch " + std::to_string(index + 1) +
        " expectedToken=" + std::to_string(expected[index]) +
        " observedToken=" + std::to_string(token) + " observedEpoch=" + std::to_string(epoch) +
        " schemaMatches=" + (schemaMatches ? "true" : "false"));
    }
  }
  catch (const std::exception& error) {
    const std::string message = error.what();
    if (message.rfind("NATIVE_STREAM_ORACLE_FAILED: ", 0) == 0)
      throw;
    throw std::runtime_error("NATIVE_STREAM_ORACLE_FAILED: malformed event: " + message);
  }
}

std::string
streamEventText(const Event& event)
{
  std::stringstream stream(std::string(event.payload.begin(), event.payload.end()));
  ptree value;
  boost::property_tree::read_json(stream, value);
  if (value.get<std::string>("schema", {}) != "GenerationTokenEventV1")
    throw std::runtime_error("NATIVE_STREAM_ORACLE_FAILED: malformed event schema");
  return value.get<std::string>("textDelta", {});
}

void
waitForTestStreamBarrier(const ptree& config, const std::filesystem::path& base,
                         std::size_t turnIndex, std::size_t observedEvents,
                         const char* configurationKey = "test_stream_barrier")
{
  if (turnIndex != 0 || observedEvents != 1)
    return;
  const auto barrier = config.get_child_optional(configurationKey);
  if (!barrier)
    return;
  if (!config.get<bool>("test_only", false))
    throw std::invalid_argument(std::string(configurationKey) + " requires test_only=true");
  const auto readyValue = barrier->get_optional<std::string>("ready_file");
  const auto releaseValue = barrier->get_optional<std::string>("release_file");
  const auto timeoutMs = barrier->get<std::uint64_t>("timeout_ms", 10000);
  const std::uint64_t timeoutLimitMs =
    std::string(configurationKey) == "test_handoff_barrier" &&
    config.get<bool>("kv_handoff.wait_for_departure", false) ? 650000 : 60000;
  if (!readyValue || !releaseValue || readyValue->empty() || releaseValue->empty() ||
      timeoutMs == 0 || timeoutMs > timeoutLimitMs)
    throw std::invalid_argument("test_stream_barrier is invalid");
  const auto ready = relativeTo(base, *readyValue);
  const auto release = relativeTo(base, *releaseValue);
  std::ofstream readyOutput(ready, std::ios::trunc);
  if (!readyOutput)
    throw std::runtime_error("test stream barrier ready file could not be written");
  readyOutput << "first-event-flushed\n";
  readyOutput.flush();
  const auto deadline = std::chrono::steady_clock::now() +
    std::chrono::milliseconds(timeoutMs);
  while (!std::filesystem::exists(release)) {
    if (interrupted)
      throw std::runtime_error("NATIVE_REQUEST_INTERRUPTED");
    if (std::chrono::steady_clock::now() >= deadline)
      throw std::runtime_error("test stream barrier release timed out");
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

void
writeCheckpoint(const Conversation& conversation, const std::filesystem::path& path)
{
  const auto bytes = conversation.checkpoint().bytes();
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output || (!bytes.empty() && !output.write(
      reinterpret_cast<const char*>(bytes.data()), bytes.size())))
    throw std::runtime_error("conversation checkpoint could not be written");
}

struct TurnSpec
{
  std::filesystem::path input;
  std::filesystem::path options;
  std::filesystem::path output;
  std::optional<std::filesystem::path> checkpoint;
  std::optional<std::string> conversationId;
};

struct RequestWorkload
{
  std::size_t concurrency;
  std::chrono::milliseconds interval;
  bool openLoop;
};

std::optional<RequestWorkload>
readWorkload(const ptree& request)
{
  const auto workload = request.get_child_optional("workload");
  if (!workload)
    return std::nullopt;
  const auto mode = workload->get<std::string>("mode");
  const auto concurrency = workload->get<std::size_t>("concurrency");
  const auto interval = workload->get<std::int64_t>("interval_ms", 0);
  if ((mode != "closed-loop" && mode != "open-loop") || concurrency == 0 ||
      concurrency > 32 || interval < 0 || interval > 60'000 ||
      (mode == "open-loop" && interval == 0))
    throw std::invalid_argument("request.workload has invalid mode, concurrency, or interval");
  return RequestWorkload{concurrency, std::chrono::milliseconds(interval), mode == "open-loop"};
}

std::filesystem::path
canonicalTurnPath(const std::filesystem::path& path, const char* failure)
{
  std::error_code error;
  auto canonical = std::filesystem::weakly_canonical(
    std::filesystem::absolute(path), error);
  if (error)
    throw std::invalid_argument(std::string(failure) + " path cannot be resolved");
  return canonical;
}

bool
refersToSameTurnFile(const std::filesystem::path& first,
                     const std::filesystem::path& second, const char* failure)
{
  if (canonicalTurnPath(first, failure) == canonicalTurnPath(second, failure))
    return true;
  std::error_code error;
  const bool firstExists = std::filesystem::exists(first, error);
  if (error)
    throw std::invalid_argument(std::string(failure) + " path cannot be inspected");
  const bool secondExists = std::filesystem::exists(second, error);
  if (error)
    throw std::invalid_argument(std::string(failure) + " path cannot be inspected");
  if (!firstExists || !secondExists)
    return false;
  const bool equivalent = std::filesystem::equivalent(first, second, error);
  if (error)
    throw std::invalid_argument(std::string(failure) + " path cannot be compared");
  return equivalent;
}

std::string
declaredGenerationId(const std::vector<std::uint8_t>& bytes)
{
  ptree options;
  try {
    std::stringstream stream(std::string(bytes.begin(), bytes.end()));
    boost::property_tree::read_json(stream, options);
  }
  catch (const std::exception&) {
    throw std::invalid_argument("independent request options are unreadable");
  }
  const auto camel = options.get_optional<std::string>("generationId");
  const auto snake = options.get_optional<std::string>("generation_id");
  if (camel && snake && *camel != *snake)
    throw std::invalid_argument(
      "turn options declare conflicting generation identities");
  return camel ? *camel : snake ? *snake : std::string{};
}

std::vector<TurnSpec>
readTurnSpecs(const ptree& config, const std::filesystem::path& base,
             const std::optional<std::filesystem::path>& legacyInput,
             const std::optional<std::filesystem::path>& legacyOutput,
             bool independentRequests, bool workload = false)
{
  const auto turns = config.get_child_optional("turns");
  if (!turns) {
    if (!legacyInput || !legacyOutput)
      throw std::invalid_argument(
        "requester turns are absent; provide --input and --output for a single turn");
    return {{*legacyInput, {}, *legacyOutput, std::nullopt, std::nullopt}};
  }

  std::vector<TurnSpec> result;
  for (const auto& item : *turns) {
    if (workload && result.size() == 1024)
      throw std::invalid_argument("request.workload exceeds 1024 turns");
    if (!item.first.empty())
      throw std::invalid_argument("turns must be an array");
    const auto input = item.second.get_optional<std::string>("input_file");
    const auto options = item.second.get_optional<std::string>("options_file");
    const auto output = item.second.get_optional<std::string>("output_file");
    if (!input || input->empty() || !options || options->empty() ||
        !output || output->empty())
      throw std::invalid_argument(
        "each turns entry requires input_file, options_file, and output_file");
    const auto checkpoint = item.second.get_optional<std::string>(
      "checkpoint_output_file");
    const auto conversationId = item.second.get_optional<std::string>("conversation_id");
    if (checkpoint && checkpoint->empty())
      throw std::invalid_argument("turn checkpoint_output_file must not be empty");
    if (conversationId && conversationId->empty())
      throw std::invalid_argument("turn conversation_id must not be empty");
    // Reject malformed explicit IDs before preparing the model. Conversation
    // remains responsible for admitting the ID when the conversation opens.
    if (conversationId && (conversationId->size() < 16 ||
                           conversationId->find_first_of("/\\") != std::string::npos))
      throw std::invalid_argument(
        "turn conversation_id must contain at least 16 characters and no slash");
    result.push_back({relativeTo(base, *input), relativeTo(base, *options),
                      relativeTo(base, *output), checkpoint
                        ? std::optional<std::filesystem::path>(relativeTo(base, *checkpoint))
                        : std::nullopt,
                      conversationId ? std::optional<std::string>(*conversationId)
                                     : std::nullopt});
  }
  if (result.empty())
    throw std::invalid_argument("turns must contain at least one entry");

  const bool grouped = result.front().conversationId.has_value();
  for (const auto& turn : result) {
    if (turn.conversationId.has_value() != grouped)
      throw std::invalid_argument("turn conversation_id must be present on every turn or none");
  }
  if (independentRequests || workload) {
    // Each independent request owns its input, options, and output references.
    if (grouped)
      throw std::invalid_argument(
        "independent_requests requires turns without conversation_id");
    if (independentRequests && result.size() != 2)
      throw std::invalid_argument("independent_requests requires exactly two turns");
    // A round writes its result with truncation before the later round reloads
    // its own input and options, so every output is compared against every
    // round's read-only files, not only the files of the round that owns it.
    // The comparison is inode-based (existing refersToSameTurnFile helper), so
    // a hard link, a relative/absolute spelling, or a symbolic link is caught.
    struct PreflightFile
    {
      std::filesystem::path path;
      std::string label;
    };
    const auto describe = [](const PreflightFile& file) {
      return file.label + " " + file.path.string();
    };
    std::vector<PreflightFile> readOnlyFiles;
    std::vector<PreflightFile> outputFiles;
    for (std::size_t index = 0; index < result.size(); ++index) {
      const auto& turn = result[index];
      if (turn.checkpoint)
        throw std::invalid_argument(
          "independent_requests forbids turn checkpoint_output_file");
      const auto prefix = "turn " + std::to_string(index);
      readOnlyFiles.push_back({turn.input, prefix + " input_file"});
      readOnlyFiles.push_back({turn.options, prefix + " options_file"});
    }
    if (const auto statisticsFile = config.get_optional<std::string>("statistics_file")) {
      if (statisticsFile->empty())
        throw std::invalid_argument("statistics_file must not be empty");
      const auto path = relativeTo(base, *statisticsFile);
      for (const auto& source : readOnlyFiles) {
        if (refersToSameTurnFile(path, source.path, "independent request"))
          throw std::invalid_argument(
            "statistics_file " + path.string() + " conflicts with independent request " +
            describe(source));
      }
      outputFiles.push_back({path, "statistics_file"});
    }
    for (std::size_t index = 0; index < result.size(); ++index) {
      const PreflightFile output{result[index].output,
        "turn " + std::to_string(index) + " output_file"};
      for (const auto& source : readOnlyFiles) {
        if (refersToSameTurnFile(output.path, source.path, "independent request"))
          throw std::invalid_argument(
            "independent request output " + describe(output) + " conflicts with " +
            describe(source));
      }
      for (const auto& previous : outputFiles) {
        if (refersToSameTurnFile(output.path, previous.path, "independent request"))
          throw std::invalid_argument(
            "independent request output " + describe(output) + " conflicts with " +
            describe(previous));
      }
      outputFiles.push_back(output);
    }
    // Independent requests must not share a generation identity. A
    // missing identity is allocated per request by the native owner.
    std::set<std::string> generationIds;
    for (const auto& turn : result) {
      const auto generationId = declaredGenerationId(readBytes(turn.options, 4 * 1024 * 1024));
      if (!generationId.empty() && !generationIds.insert(generationId).second)
        throw std::invalid_argument(
          "independent requests require distinct generation identities");
    }
  }
  else if (grouped) {
    if (result.size() > 10 || result.size() % 2 != 0)
      throw std::invalid_argument(
        "independent conversation groups require two turns each and at most five groups");
    std::set<std::string> conversationIds;
    std::vector<std::filesystem::path> readOnlyPaths;
    std::vector<std::filesystem::path> outputPaths;
    for (std::size_t index = 0; index < result.size(); index += 2) {
      const auto& first = result[index];
      const auto& second = result[index + 1];
      const auto& conversationId = *first.conversationId;
      if (*second.conversationId != conversationId ||
          !conversationIds.insert(conversationId).second)
        throw std::invalid_argument(
          "each independent conversation_id must name exactly two adjacent turns");
      for (const auto* turn : {&first, &second}) {
        if (!turn->checkpoint)
          throw std::invalid_argument(
            "independent conversation turns require checkpoint_output_file");
        readOnlyPaths.push_back(turn->input);
        readOnlyPaths.push_back(turn->options);
      }
    }
    if (const auto statisticsFile = config.get_optional<std::string>("statistics_file")) {
      if (statisticsFile->empty())
        throw std::invalid_argument("statistics_file must not be empty");
      const auto path = relativeTo(base, *statisticsFile);
      for (const auto& source : readOnlyPaths) {
        if (refersToSameTurnFile(path, source, "independent conversation"))
          throw std::invalid_argument(
            "statistics_file cannot overwrite turn input or options");
      }
      outputPaths.push_back(path);
    }
    for (const auto& turn : result) {
      for (const auto& destination : {turn.output, *turn.checkpoint}) {
        for (const auto& source : readOnlyPaths) {
          if (refersToSameTurnFile(destination, source, "independent conversation"))
            throw std::invalid_argument(
              "independent conversation output cannot overwrite input, options, or statistics");
        }
        for (const auto& previous : outputPaths) {
          if (refersToSameTurnFile(destination, previous, "independent conversation"))
            throw std::invalid_argument(
              "independent conversation output and checkpoint paths must be unique");
        }
        outputPaths.push_back(destination);
      }
    }
  }
  return result;
}

void
writeResult(const Result& result, const std::filesystem::path& path)
{
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output || (!result.payload.empty() && !output.write(
      reinterpret_cast<const char*>(result.payload.data()), result.payload.size())))
    throw std::runtime_error("requester output could not be written");
}

void
validateNumericalOracle(const ptree& config, const Result& result)
{
  if (const auto oracle = config.get_child_optional("oracle")) {
    const auto tensor = oracle->get<std::string>("tensor", {});
    const auto expected = floatArray(*oracle, "float32");
    const auto tolerance = oracle->get<double>("tolerance", 1e-5);
    const auto rowWidth = oracle->get<std::uint64_t>("row_width", 0);
    const bool detections = oracle->get<bool>("detections", false);
    const auto shape = oracle->get_child_optional("shape");
    const auto absolute = oracle->get_optional<double>("atol");
    const auto relative = oracle->get_optional<double>("rtol");
    bool matched = false;
    if (shape || oracle->count("atol") || oracle->count("rtol")) {
      if (!shape || !absolute || !relative || detections || rowWidth != 0 ||
          oracle->count("tolerance"))
        throw std::runtime_error(
          "NATIVE_NUMERICAL_ORACLE_FAILED: shape, atol and rtol require elementwise comparison");
      matched = result.matchesFloat32Tensor(tensor, expected,
        integerArray(*oracle, "shape", "NATIVE_NUMERICAL_ORACLE_FAILED"), *absolute, *relative);
    }
    else if (detections) {
      matched = result.matchesFloat32Detections(
        tensor, expected, rowWidth == 0 ? 6 : rowWidth,
        oracle->get<double>("coordinate_tolerance", 1e-2),
        oracle->get<double>("score_tolerance", tolerance),
        oracle->get<double>("iou_floor", 0.999));
    }
    else if (rowWidth == 0) {
      matched = result.matchesFloat32Tensor(tensor, expected, tolerance);
    }
    else {
      matched = result.matchesFloat32TensorRows(tensor, expected, tolerance, rowWidth);
    }
    if (tensor.empty() || expected.empty() || !std::isfinite(tolerance) || tolerance < 0.0 ||
        !matched)
      throw std::runtime_error("NATIVE_NUMERICAL_ORACLE_FAILED: tensor value mismatch");
    if (diagnosticOutputEnabled())
      std::cout << "NATIVE_NUMERICAL_ORACLE_PASS tensor=" << tensor
                << " values=" << expected.size() << '\n';
  }
}

bool
runRequestWorkload(const RequestWorkload& workload, const std::vector<TurnSpec>& turns,
                   const ptree& config, User& user, const PreparedModel& prepared,
                   const RequestOptions& options,
                   const std::shared_ptr<ndnsf::di::detail::StatisticsFile>& statistics)
{
  using Clock = std::chrono::steady_clock;
  using Milliseconds = std::chrono::duration<double, std::milli>;
  using namespace std::chrono_literals;
  struct Completion
  {
    Clock::time_point time;
    std::exception_ptr error;
    std::optional<Result> result;
  };
  struct Running
  {
    RequestHandle handle;
    Clock::time_point started;
    std::future<Completion> completion;
    Subscription subscription;
    std::shared_ptr<NativeWorkStatistics> workStatistics;
    std::string generationId;
  };
  struct Wakeup
  {
    std::mutex mutex;
    std::condition_variable condition;
    std::size_t completions = 0;
  };
  const auto wakeup = std::make_shared<Wakeup>();
  std::map<std::size_t, Running> running;
  const auto cancel = [] (const RequestHandle& handle) noexcept {
    try {
      handle.cancel();
    }
    catch (...) {
      // The enclosing RuntimeGuard still closes and drains the native owner.
    }
  };
  BOOST_SCOPE_EXIT_ALL(&) {
    for (const auto& [index, entry] : running)
      cancel(entry.handle);
  };
  const auto start = Clock::now();
  auto nextArrival = start;
  std::size_t next = 0;
  std::size_t succeeded = 0;
  std::size_t failed = 0;
  std::size_t dropped = 0;
  std::size_t peak = 0;
  const auto mode = workload.openLoop ? "open-loop" : "closed-loop";
  const bool finalOnly = config.get<std::string>("request.generation_mode", "") == "TOKEN_FINAL";
  const bool requireDrain = finalOnly && config.get<bool>("request.require_resource_evidence", false);
  std::set<std::string> submittedIds;
  const auto service = config.get<std::string>("request.service");
  const auto emit = [] (const char* marker, const NativeJson& row) {
    // Diagnostics may share the destination with stdout. Frame the compact
    // receipt in one write, with its own line boundaries.
    const auto line = "\n" + std::string(marker) + " " + row.dump() + "\n";
    std::size_t written = 0;
    while (written < line.size()) {
      const auto count = ::write(STDOUT_FILENO, line.data() + written, line.size() - written);
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        throw std::runtime_error("NATIVE_WORKLOAD_RECEIPT_WRITE_FAILED");
      written += static_cast<std::size_t>(count);
    }
  };
  const auto report = [&](std::size_t index, NativeJson row,
                          const std::shared_ptr<NativeWorkStatistics>& work = {}) {
    row.update(NativeJson{{"requestIndex", index + 1}, {"requestCount", turns.size()},
                          {"concurrency", workload.concurrency}, {"mode", mode},
                          {"service", service}});
    emit("NDNSF_DI_NATIVE_TRACER_USER_REQUEST", row);
    if (statistics) {
      row.update(NativeJson{{"schema", "ndnsf-di-native-requester-statistics-v1"},
                            {"type", "workload-request"},
                            {"workStatistics", work
                              ? ndnsf::di::detail::workStatisticsJsonValue(work->snapshot())
                              : NativeJson(nullptr)}});
      statistics->write(row.dump());
    }
  };
  const auto describeError = [] (NativeJson& row, const std::exception& error) {
    row.update(NativeJson{{"status", "failed"}, {"responseStatus", false},
                          {"payloadBytes", 0}, {"error", error.what()}});
    if (const auto* nativeError = dynamic_cast<const DiError*>(&error)) {
      row.update(NativeJson{{"errorCode", nativeError->code()}, {"domain", nativeError->domain()},
                            {"boundary", nativeError->boundary()}});
    }
  };

  while (next != turns.size() || !running.empty()) {
    if (interrupted) {
      for (const auto& [index, entry] : running)
        cancel(entry.handle);
      const auto deadline = Clock::now() + 6s;
      for (const auto& [index, entry] : running) {
        const auto remaining = std::max(0ms,
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()));
        if (!entry.handle.waitForCleanup(remaining))
          throw std::runtime_error("NATIVE_WORKLOAD_CANCEL_DRAIN_TIMEOUT");
      }
      running.clear();
      throw std::runtime_error("NATIVE_WORKLOAD_INTERRUPTED");
    }
    std::size_t observedCompletions = 0;
    {
      std::lock_guard<std::mutex> lock(wakeup->mutex);
      observedCompletions = wakeup->completions;
    }
    for (auto it = running.begin(); it != running.end();) {
      auto& entry = it->second;
      if (entry.completion.wait_for(0ms) != std::future_status::ready) {
        ++it;
        continue;
      }
      auto end = entry.completion.get();
      NativeJson row{{"requestId", entry.handle.id()},
        {"submittedMs", Milliseconds(entry.started - start).count()},
        {"elapsedMs", Milliseconds(end.time - entry.started).count()}};
      try {
        if (end.error)
          std::rethrow_exception(end.error);
        if (!end.result)
          throw std::runtime_error("native workload completion did not return a result");
        if (requireDrain) {
          const auto confirmed = entry.handle.diagnostics().leaseDrainConfirmed;
          row["leaseDrainConfirmed"] = confirmed.value_or(false);
          if (!confirmed.value_or(false)) {
            // Preserve the API result but stop this measurement block. The next
            // placement cannot use an offer still charged to this request.
            next = turns.size();
            throw std::runtime_error("Provider lease release was not confirmed");
          }
        }
        validateNumericalOracle(config, *end.result);
        writeResult(*end.result, turns[it->first].output);
        row.update(NativeJson{{"status", "executed"}, {"responseStatus", true},
          {"payloadBytes", end.result->payload.size()}, {"planDigest", end.result->planDigest},
          {"error", ""}});
        ++succeeded;
      }
      catch (const std::exception& error) {
        describeError(row, error);
        ++failed;
      }
      if (!entry.generationId.empty()) row["generationId"] = entry.generationId;
      report(it->first, std::move(row), entry.workStatistics);
      it = running.erase(it);
    }
    if (!interrupted && next != turns.size() && Clock::now() >= nextArrival &&
        (workload.openLoop || running.size() < workload.concurrency)) {
      const auto index = next++;
      const auto due = nextArrival;
      if (workload.openLoop)
        nextArrival += workload.interval;
      if (running.size() == workload.concurrency) {
        report(index, NativeJson{{"status", "dropped"}, {"responseStatus", false},
          {"payloadBytes", 0}, {"elapsedMs", 0.0}, {"error", "workload concurrency limit"},
          {"scheduledMs", Milliseconds(due - start).count()}});
        ++dropped;
        continue;
      }
      const auto& turn = turns[index];
      try {
        auto payload = readBytes(turn.input, MAX_NATIVE_INPUT_BYTES);
        auto applicationOptions = readBytes(turn.options, 4 * 1024 * 1024);
        // The files may have changed since preflight. Bind the receipt to the bytes
        // actually submitted, outside the request latency interval.
        auto generationId = finalOnly ? declaredGenerationId(applicationOptions) : std::string{};
        if (!generationId.empty() && !submittedIds.insert(generationId).second)
          throw std::invalid_argument("workload reused a generation identity");
        auto localOptions = options;
        localOptions.enableRemoteCancellation = true;
        if (statistics) {
          localOptions.workStatistics = makeNativeWorkStatistics();
          localOptions.workStatistics->addCount("request.inputPlaintextBytes", payload.size());
          localOptions.workStatistics->addCount("request.optionsPlaintextBytes",
                                                applicationOptions.size());
        }
        const auto submitted = Clock::now();
        if (!workload.openLoop)
          nextArrival = submitted + workload.interval;
        auto ready = std::make_shared<std::promise<Completion>>();
        auto completion = ready->get_future();
        auto handle = user.request(prepared, Input::inlineBytes(
          std::move(payload), std::move(applicationOptions)), localOptions);
        bool registered = false;
        BOOST_SCOPE_EXIT_ALL(&) {
          if (!registered)
            cancel(handle);
        };
        auto subscription = handle.onCompletion(
          [ready, wakeup] (std::exception_ptr error, std::optional<Result> result) {
            ready->set_value({Clock::now(), std::move(error), std::move(result)});
            {
              std::lock_guard<std::mutex> lock(wakeup->mutex);
              ++wakeup->completions;
            }
            wakeup->condition.notify_one();
          });
        const auto requestId = handle.id();
        running.emplace(index, Running{handle, submitted, std::move(completion),
                                      std::move(subscription), localOptions.workStatistics,
                                      std::move(generationId)});
        registered = true;
        peak = std::max(peak, running.size());
        emit("NDNSF_DI_NATIVE_TRACER_USER_SUBMIT",
             NativeJson{{"requestIndex", index + 1}, {"requestId", requestId},
                        {"requestCount", turns.size()}, {"concurrency", workload.concurrency},
                        {"scheduledMs", Milliseconds(due - start).count()},
                        {"submittedMs", Milliseconds(submitted - start).count()}});
      }
      catch (const std::exception& error) {
        NativeJson row = NativeJson::object();
        describeError(row, error);
        report(index, std::move(row));
        ++failed;
      }
    }
    if (next != turns.size() || !running.empty()) {
      // Completion and arrival events drive scheduling. The bounded wait
      // also lets the main thread observe a process signal.
      auto deadline = Clock::now() + 100ms;
      if (next != turns.size() && (workload.openLoop || running.size() < workload.concurrency))
        deadline = std::min(deadline, nextArrival);
      std::unique_lock<std::mutex> lock(wakeup->mutex);
      wakeup->condition.wait_until(lock, deadline, [&] {
        return wakeup->completions != observedCompletions;
      });
    }
  }
  emit("NDNSF_DI_NATIVE_REQUEST_WORKLOAD",
       NativeJson{{"mode", mode}, {"planned", turns.size()}, {"succeeded", succeeded},
                  {"failed", failed}, {"dropped", dropped}, {"peakInFlight", peak}});
  return failed == 0 && succeeded != 0;
}

wan::WanPromptTokens
readWanPrompt(const ptree& config)
{
  wan::WanPromptTokens result;
  result.validTokens = config.get<std::size_t>("valid_tokens");
  for (const auto& item : config.get_child("ids")) {
    if (!item.first.empty() || result.ids.size() == 512)
      throw std::invalid_argument("Wan token IDs must be a bounded array");
    result.ids.push_back(item.second.get_value<std::int64_t>());
  }
  return result;
}

void
validateWanPlacement(const ptree& text, const ptree& denoiser, const ptree& decoder,
                     const std::map<std::string, std::string>& providerByRole)
{
  const std::vector<std::size_t> single{1}, tp{2}, pp{1, 1};
  const std::vector<std::size_t> ppTp{1, 2}, tpPp{2, 1}, vaePp{1, 1, 1};
  const std::array<const ptree*, 3> components{&text, &denoiser, &decoder};
  std::array<std::vector<std::size_t>, 3> allDegrees;
  std::array<std::vector<ndn::Name>, 3> allProviders;
  for (std::size_t i = 0; i < components.size(); ++i) {
    std::vector<std::size_t> degrees;
    std::vector<ndn::Name> providers;
    std::set<ndn::Name> unique;
    for (const auto& stage : components[i]->get_child(
           "catalog.splitter.step_template_v2.stage_layout")) {
      const auto& roles = stage.second.get_child("unit_role_ids");
      degrees.push_back(roles.size());
      for (const auto& role : roles) {
        const auto mapping = providerByRole.find(role.second.get_value<std::string>());
        if (mapping == providerByRole.end())
          throw std::invalid_argument("Wan fixed placement is missing a component role");
        ndn::Name provider(mapping->second);
        if (provider.empty() || !unique.insert(provider).second)
          throw std::invalid_argument("Wan component requires distinct Provider identities");
        providers.push_back(std::move(provider));
      }
    }
    if (degrees != single && degrees != tp && degrees != pp &&
        !(i == 1 && (degrees == ppTp || degrees == tpPp)) &&
        !(i == 2 && degrees == vaePp))
      throw std::invalid_argument(
        "Wan component placements do not form a supported generation layout");
    allDegrees[i] = std::move(degrees);
    allProviders[i] = std::move(providers);
  }
  // Single-role DiT and VAE share one Provider. The Requester consumes the
  // text result before invoking DiT, so UMT5 may use a separate Provider.
  if (allDegrees[0] == single && allDegrees[1] == single && allDegrees[2] == single &&
      allProviders[1] != allProviders[2])
    throw std::invalid_argument("Wan single layout requires the same DiT and VAE Provider");
  if (allDegrees[0] == tp && allDegrees[1] == tp && allDegrees[2] == tp &&
      (allProviders[0] != allProviders[1] || allProviders[0] != allProviders[2]))
    throw std::invalid_argument("Wan component placements must share the same Provider identities");
}

PreparedModel
prepareWanComponent(const User& user, const std::string& key, const std::filesystem::path& path,
                    const std::optional<ndnsf_distributed_repo::RepoArtifactTarget>& target,
                    Milliseconds preparationTimeout,
                    std::chrono::steady_clock::time_point deadline, Runtime& runtime,
                    const std::function<void()>& current)
{
  current();
  const auto modelInput = readJson(path).get_child("model_input");
  const auto mode = modelInput.get<std::string>("mode");
  const auto remaining = std::chrono::duration_cast<Milliseconds>(
    deadline - std::chrono::steady_clock::now());
  const auto budget = std::min(remaining, preparationTimeout);
  if (budget.count() <= 0)
    throw DiError("WAN_GENERATION_TIMEOUT", "local", "wan-prepare",
                  "remaining generation deadline cannot cover preparation");
  if (mode != "source" && mode != "stored")
    throw std::invalid_argument("Wan secondary model must use source or stored mode");
  return ndnsf::examples::runInterruptiblePreparation([&] {
    if (!target) {
      if (mode != "source" || modelInput.size() != 1)
        throw std::invalid_argument("Wan local cache requires source-only component records");
      PrepareOptions prepareOptions;
      prepareOptions.timeout = budget;
      return user.prepare(key, prepareOptions);
    }
    const auto handle = relativeTo(path.parent_path(),
                                   modelInput.get<std::string>("private_handle_file"));
    if (mode == "stored") return user.openStoredModel(key, handle, *target, budget);
    return user.prepareStoredModel(key, *target,
      relativeTo(path.parent_path(), modelInput.get<std::string>("preparation_state_file")),
      handle, budget);
  }, current, [&runtime] { runtime.close(); });
}

int
runWanRequester(const ptree& config, const std::filesystem::path& base, Runtime& runtime,
                const User& user, const PreparedModel& textEncoder,
                const std::optional<ndnsf_distributed_repo::RepoArtifactTarget>& target,
                const std::map<std::string, std::filesystem::path>& componentConfigs,
                Milliseconds preparationTimeout, const RequestOptions& childOptions,
                std::uint64_t traceMaxBytes)
{
  wan::WanGenerationOptions options;
  auto dim = options.latentShape.begin();
  for (const auto& item : config.get_child("latent_shape")) {
    if (!item.first.empty() || dim == options.latentShape.end())
      throw std::invalid_argument("Wan latent_shape must be [C,T,H,W]");
    *dim++ = item.second.get_value<std::int64_t>();
  }
  if (dim != options.latentShape.end())
    throw std::invalid_argument("Wan latent_shape must be [C,T,H,W]");
  options.paddedVideoTokens = config.get<std::int64_t>("padded_video_tokens");
  options.textWidth = config.get<std::int64_t>("text_width");
  options.vaeSpatialStride = config.get<std::int64_t>("vae_spatial_stride", 8);
  if (traceMaxBytes != 0) options.traceMaxBytes = traceMaxBytes;
  options.steps = config.get<std::size_t>("steps");
  options.singleRequest = config.get<bool>("single_request", false);
  options.shift = config.get<double>("shift");
  options.guidance = config.get<float>("guidance");
  options.seed = config.get<std::uint64_t>("seed");
  options.inlineLimit = config.get<std::size_t>("inline_limit_bytes", 4096);
  options.generationId = config.get<std::string>("generation_id");
  const auto timeout = config.get<std::int64_t>("timeout_ms");
  options.deadline = std::chrono::steady_clock::now() + Milliseconds(timeout);
  options.childRequest = childOptions;
  const auto prompts = [&] {
    if (const auto tokenizer = config.get_child_optional("tokenizer")) {
      if (config.get_child_optional("positive_tokens") ||
          config.get_child_optional("negative_tokens"))
        throw std::invalid_argument("Wan text prompts conflict with pre-tokenized inputs");
      const auto path = relativeTo(base, tokenizer->get<std::string>("file"));
      return wan::tokenizeWanPrompts(path.string(), tokenizer->get<std::string>("digest"),
        tokenizer->get<std::size_t>("slots"), config.get<std::string>("positive_prompt"),
        config.get<std::string>("negative_prompt"));
    }
    if (config.get_optional<std::string>("positive_prompt") ||
        config.get_optional<std::string>("negative_prompt"))
      throw std::invalid_argument("Wan text prompts require a digest-bound UMT5 tokenizer");
    return std::array<wan::WanPromptTokens, 2>{
      readWanPrompt(config.get_child("positive_tokens")),
      readWanPrompt(config.get_child("negative_tokens"))};
  }();
  const auto framesPerSecond = config.get<std::uint32_t>("frames_per_second", 16);
  if (framesPerSecond == 0)
    throw std::invalid_argument("Wan frames_per_second must be positive");
  const auto destination = relativeTo(base, config.get<std::string>("output_directory"));
  const auto current = [&] {
    if (interrupted)
      throw DiError("WAN_GENERATION_CANCELLED", "local", "wan-generation", "interrupted");
    if (std::chrono::steady_clock::now() >= options.deadline)
      throw DiError("WAN_GENERATION_TIMEOUT", "local", "wan-generation", "deadline expired");
  };
  RequestProgress progress{RequestPhase::PREPARING_INPUT, 0, options.steps, {}, {}};
  logRequestProgress(options.generationId, progress, "wan-progress");
  bool closing = false;
  const auto drain = [&](std::chrono::seconds budget) {
    closing = true;
    runtime.close();
    if (!runtime.drain(budget))
      throw DiError("WAN_GENERATION_DRAIN_TIMEOUT", "local", "wan-cleanup",
                    "runtime did not drain");
  };
  // Prepared models retain their native clients through the cleanup barrier.
  std::optional<PreparedModel> denoiser;
  std::optional<PreparedModel> decoder;
  try {
    denoiser.emplace(prepareWanComponent(user, "wan-denoiser",
      componentConfigs.at("wan-denoiser"), target, preparationTimeout, options.deadline,
      runtime, current));
    decoder.emplace(prepareWanComponent(user, "wan-decoder",
      componentConfigs.at("wan-decoder"), target, preparationTimeout, options.deadline,
      runtime, current));
    auto video = user.request(wan::VideoRequest{textEncoder, *denoiser, *decoder,
      prompts[0], prompts[1], options, destination, framesPerSecond, traceMaxBytes != 0});
    for (;;) {
      if (interrupted)
        video.cancel();
      const auto next = video.progress();
      if ((next.phase == RequestPhase::EXECUTING || next.phase == RequestPhase::FINALIZING) &&
          (progress.phase != next.phase || progress.completed != next.completed)) {
        progress = next;
        logRequestProgress(video.id(), progress, "wan-progress");
      }
      try {
        (void)video.result(Milliseconds{10});
      }
      catch (const DiError& error) {
        if (error.code() == "WAIT_TIMEOUT")
          continue;
        progress = video.progress();
        throw;
      }
      progress = video.progress();
      drain(std::chrono::seconds(5));
      break;
    }
  }
  catch (...) {
    try {
      throw;
    }
    catch (const DiError& error) {
      progress.phase = error.code() == "WAN_GENERATION_CANCELLED"
                         ? RequestPhase::CANCELLED : RequestPhase::FAILED;
      progress.failureCode = error.code();
      progress.failureBoundary = error.boundary();
    }
    catch (...) {
      if (progress.failureCode.empty()) {
        progress.failureCode = "WAN_CLIP_DELIVERY_FAILED";
        progress.failureBoundary = "wan-clip";
      }
      progress.phase = RequestPhase::FAILED;
    }
    logRequestProgress(options.generationId, progress, "wan-result");
    if (!closing) {
      try {
        drain(std::chrono::seconds(6));
      }
      catch (const std::exception& error) {
        std::cerr << "Wan request cleanup: " << error.what() << '\n';
      }
    }
    throw;
  }
  progress.phase = RequestPhase::SUCCEEDED;
  logRequestProgress(options.generationId, progress, "wan-result");
  return 0;
}

class NativeRepoSourceOwner final : public RepositorySourceProvider
{
public:
  NativeRepoSourceOwner(std::filesystem::path root, ndn::Name producer,
                        std::shared_ptr<ndnsf_distributed_repo::RepoSourceProvider> preparedOwner,
                        std::filesystem::path preparedIndexRoot)
    : m_root(std::move(root)), m_producer(std::move(producer)),
      m_preparedOwner(std::move(preparedOwner)),
      m_protectedIndex(std::move(preparedIndexRoot), m_producer),
      m_api(ndnsf_distributed_repo::RepoClient::makeInApp(
        {m_root, m_producer.toUri(ndn::name::UriFormat::CANONICAL)}))
  {
    if (m_producer.empty())
      throw std::invalid_argument("native Repo source Producer is missing");
  }

  NativeCanonicalSource load(const RepositorySourceRequest& request,
                             const Fallback&) const override
  try {
    const auto catalog = nativeParseJson(request.catalogConfigurationJson);
    const auto& source = catalog.at("source");
    if (!request.baseDirectory.is_absolute())
      throw std::invalid_argument("native Repo source configuration directory is missing");
    const auto checkDeadline = [&] {
      if (std::chrono::steady_clock::now() >= request.deadline)
        throw RepositorySourceError(RepositorySourceError::Kind::Timeout,
                                    "native Repo source deadline expired");
    };
    const auto loadFile = [&] (const char* fileField, const char* digestField,
                              const char* label, const auto& consume) {
      checkDeadline();
      const auto path = (request.baseDirectory / source.at(fileField).get<std::string>())
                          .lexically_normal();
      const auto digest = source.at(digestField).get<std::string>();
      const auto sizeField = std::string(label) == "source" ? "bytes" : "initializer_bytes";
      const auto size = source.contains(sizeField)
        ? source.at(sizeField).get<std::uint64_t>() : std::filesystem::file_size(path);
      if (digest.size() != 71 || digest.rfind("sha256:", 0) != 0 ||
          size == 0 || size > request.maxSourceBytes)
        throw RepositorySourceError(RepositorySourceError::Kind::Unavailable,
                                    "native Repo source identity or size is invalid");
      ndnsf_distributed_repo::FileReference reference;
      const auto modelName = catalog.at("model").at("model_name").get<std::string>();
      const auto modelDigest = source.at("model_manifest_digest").get<std::string>();
      if (modelDigest.size() != 71 || modelDigest.rfind("sha256:", 0) != 0)
        throw std::runtime_error("native Repo source lacks verified model identity");
      const auto modelHash = ndn_service_framework::makeNamingDigestComponent(modelDigest.substr(7));
      ndn_service_framework::PublishedContentName semantic;
      semantic.kind = std::string(label) == "source"
        ? ndn_service_framework::ContentDataKind::ModelFile
        : ndn_service_framework::ContentDataKind::Initializer;
      semantic.label = path.filename().string();
      semantic.modelName = modelName;
      semantic.modelIdentity = ndn_service_framework::computeNamingDigest("ndnsf-naming/sdk-model", {
        {1, 2, std::vector<std::uint8_t>(modelName.begin(), modelName.end())},
        {2, 4, std::vector<std::uint8_t>(modelHash.value(), modelHash.value() + modelHash.value_size())}});
      auto name = semantic.contentPrefix(m_producer, digest.substr(7));
      reference.logicalName = name.toUri(ndn::name::UriFormat::CANONICAL);
      reference.publisherIdentity = m_producer.toUri(ndn::name::UriFormat::CANONICAL);
      reference.contentDigest = digest.substr(7);
      reference.sizeBytes = size;
      ndn_service_framework::checkNamingNameSize(name);
      reference.formatVersion = "raw-file-v1";
      reference.policyEpoch = "plaintext-v1";
      ndnsf_distributed_repo::RepoOperationOptions options;
      options.deadline = request.deadline;
      ndnsf_distributed_repo::RepoHandle handle;
      handle.reference = reference;
      ndnsf_distributed_repo::RepoInspectionRequest inspection;
      inspection.kind = ndnsf_distributed_repo::RepoInspectionRequest::Kind::OBJECT;
      inspection.object = handle;
      const auto existing = m_api.inspect(inspection, options);
      if (existing.availability != ndnsf_distributed_repo::RepoInspection::Availability::AVAILABLE) {
        ndnsf_distributed_repo::RepoFilePublication publication;
        publication.sourcePath = path.string();
        publication.reference = reference;
        const auto published = m_api.publishFile(publication, options);
        if (published.state != ndnsf_distributed_repo::RepoPublishState::COMMITTED ||
            !published.committedHandle)
          throw std::runtime_error("native Repo source publication has no receipt");
      }
      checkDeadline();
      const auto directory = m_root / "materialized";
      std::filesystem::create_directories(directory);
      const auto pattern = (directory / (digest.substr(7) + "-XXXXXX")).string();
      std::vector<char> outputPattern(pattern.begin(), pattern.end());
      outputPattern.push_back('\0');
      int temporaryFd = -1;
      bool created = false;
      BOOST_SCOPE_EXIT_ALL(&) {
        if (temporaryFd >= 0) ::close(temporaryFd);
        if (created) ::unlink(outputPattern.data());
      };
      temporaryFd = ::mkstemp(outputPattern.data());
      if (temporaryFd < 0)
        throw std::runtime_error("native Repo source materialization could not be reserved");
      created = true;
      const auto closeStatus = ::close(temporaryFd);
      temporaryFd = -1;
      if (closeStatus != 0)
        throw std::runtime_error("native Repo source materialization reservation could not close");
      const std::filesystem::path output(outputPattern.data());
      ndnsf_distributed_repo::RepoFileFetch fetch;
      fetch.reference = reference;
      fetch.targetPath = output.string();
      m_api.fetchFile(fetch, options);
      checkDeadline();
      auto value = consume(output, size, digest);
      checkDeadline();
      if (diagnosticOutputEnabled())
        std::cout << "NATIVE_REPO_SOURCE_API label=" << label << " bytes=" << size
                  << " deduplicated="
                  << (existing.availability ==
                      ndnsf_distributed_repo::RepoInspection::Availability::AVAILABLE)
                  << std::endl;
      return value;
    };
    NativeCanonicalSource result;
    result.modelBytes = loadFile("file", "digest", "source",
      [&] (const auto& path, std::uint64_t size, const std::string& expected) {
        auto bytes = readBytes(path, request.maxSourceBytes, request.deadline);
        if (bytes.size() != size || nativePlanningDigest(bytes.data(), bytes.size()) != expected)
          throw std::runtime_error("native Repo source fetch failed content verification");
        return bytes;
      });
    if (source.contains("initializer_file"))
      result.initializerRangeSource = loadFile("initializer_file", "initializer_digest", "initializer",
        [&] (const auto& path, std::uint64_t size, const std::string& expected) {
          return takeNativeCanonicalInitializerFile(path.string(), size, expected,
            {request.deadline, checkDeadline, request.maxSourceBytes, request.maxSourceBytes});
        });
    return result;
  }
  catch (const std::exception&) {
    if (std::chrono::steady_clock::now() >= request.deadline)
      throw RepositorySourceError(RepositorySourceError::Kind::Timeout,
                                  "native Repo source deadline expired");
    throw;
  }

  std::optional<NativePreparedCanonicalPublication> lookupPrepared(
    const RepositoryPreparedLookupRequest& request) const override
  {
    if (auto prepared = m_protectedIndex.lookupWithLegacy(request, m_root))
      return prepared;
    return m_preparedOwner->lookupPrepared(request);
  }

  void rememberPrepared(const RepositoryPreparedLookupRequest& request,
                        const NativePreparedCanonicalPublication& publication) const override
  {
    m_protectedIndex.remember(request, publication);
  }

private:
  std::filesystem::path m_root;
  ndn::Name m_producer;
  std::shared_ptr<ndnsf_distributed_repo::RepoSourceProvider> m_preparedOwner;
  ProtectedPreparationIndex m_protectedIndex;
  mutable ndnsf_distributed_repo::RepoClient m_api;
};

int
run(int argc, char** argv, bool& drainFailed)
{
  if (argc == 3 && std::string_view(argv[1]) == "--derive-qwen-layouts") {
    const auto bytes = readBytes(argv[2], 4 * 1024 * 1024);
    auto input = nativeParseJson(std::string(bytes.begin(), bytes.end()));
    if (input.size() != 3 || !input.at("max_candidates").is_number_unsigned())
      throw std::invalid_argument("invalid Qwen layout request");
    const auto catalog = qwen::deriveQwenLayoutCatalog(std::move(input.at("catalog")),
      input.at("layouts"), input.at("max_candidates").get<std::size_t>());
    std::cout << nativeCanonicalJson(catalog) << '\n';
    return 0;
  }
  if (argc == 6 && std::string_view(argv[1]) == "--import-legacy-handle") {
    const auto protection = nativeFileProtectionKeyFromEnvironment();
    if (!protection)
      throw std::invalid_argument("legacy handle import requires NDNSF_FILE_KEYRING");
    nativeImportLegacyStoredModelHandle(argv[2], argv[3], ndn::Name(argv[4]), argv[5], *protection);
    return 0;
  }
  if (argc == 2 && std::string(argv[1]) == "--help") {
    std::cout << "Usage: DI_NativeRequester --config FILE "
                 "[--prepare-only | --input FILE --output FILE]\n"
                 "       DI_NativeRequester --config TRAIN_CONFIG --train PROGRAM_JSON "
                 "--spec SPEC_JSON --prediction-config PREDICT_CONFIG --output FILE\n"
                 "       DI_NativeRequester --derive-qwen-layouts FILE\n"
                 "       DI_NativeRequester --import-legacy-handle SOURCE DEST ROOT WIRE_DIGEST\n"
                 "       DI_NativeRequester --config FILE --import-legacy-journal PREFIX\n"
                 "Config schema: ndnsf-di-native-requester-v1\n"
                 "Training uses canonical TrainingProgram and TrainingSpec JSON. "
                 "Keep resultDigest separately for TrainingResult::load.\n"
                 "Optional statistics_file writes one JSONL timing row per turn.\n"
                 "A config with a turns array runs every turn in one native Conversation, or\n"
                 "exactly two independent requests when request.independent_requests is true.\n"
                 "The request uses Runtime -> native model preparation -> User::request.\n";
    return 0;
  }
  const bool legacyArgs = argc == 7 && std::string(argv[1]) == "--config" &&
    std::string(argv[3]) == "--input" && std::string(argv[5]) == "--output";
  const bool trainingArgs = argc == 11 && std::string(argv[1]) == "--config" &&
    std::string(argv[3]) == "--train" && std::string(argv[5]) == "--spec" &&
    std::string(argv[7]) == "--prediction-config" && std::string(argv[9]) == "--output";
  const bool turnsArgs = argc == 3 && std::string(argv[1]) == "--config";
  const bool importLegacyJournal = argc == 5 && std::string(argv[1]) == "--config" &&
    std::string(argv[3]) == "--import-legacy-journal";
  const bool prepareOnly = importLegacyJournal ||
    (argc == 4 && std::string(argv[1]) == "--config" && std::string(argv[3]) == "--prepare-only");
  if (!legacyArgs && !turnsArgs && !prepareOnly && !trainingArgs) {
    std::cerr << "Usage: DI_NativeRequester --config FILE "
                 "[--prepare-only | --input FILE --output FILE | "
                 "--train PROGRAM_JSON --spec SPEC_JSON --prediction-config FILE --output FILE]\n";
    return 2;
  }

  const auto configPath = std::filesystem::absolute(argv[2]).lexically_normal();
  detail::configureSynchronousLogging(std::clog);
  const auto base = configPath.parent_path();
  const auto config = readJson(configPath);
  if (config.get<std::string>("schema", {}) != "ndnsf-di-native-requester-v1")
    throw std::invalid_argument("unsupported requester configuration schema");
  const auto modelInput = config.get_child_optional("model_input");
  const auto wanConfig = config.get_child_optional("wan_generation");
  std::optional<TrainingProgram> trainingProgram;
  TrainingSpec trainingSpec;
  if (trainingArgs) {
    if (modelInput || wanConfig || config.get_child_optional("model_repository") ||
        config.get_child_optional("turns") || config.get_child_optional("conversation") ||
        config.get_child_optional("kv_handoff") || config.get_child_optional("stream_oracle") ||
        config.get_child_optional("request.workload") ||
        config.get<bool>("request.independent_requests", false) ||
        config.get<std::string>("request.input_transport", "INLINE") != "INLINE" ||
        config.get<std::string>("request.generation_mode", "TOKEN_DIAGNOSTIC") !=
          "TOKEN_DIAGNOSTIC" || config.get<std::string>("request.output_mode", "FULL") != "FULL")
      throw std::invalid_argument("training requires one source-model request with full output");
    const auto output = std::filesystem::absolute(argv[10]).lexically_normal();
    if (output.filename().empty() || !std::filesystem::is_directory(output.parent_path()) ||
        std::filesystem::is_symlink(output))
      throw std::invalid_argument("training output path is invalid");
    if (std::filesystem::exists(output)) {
      for (const int input : {2, 4, 6, 8}) {
        if (std::filesystem::equivalent(output, argv[input]))
          throw std::invalid_argument("training output cannot replace a request input");
      }
    }
    const auto readCanonical = [] (const char* path) {
      const auto bytes = readBytes(path, MAX_NATIVE_INPUT_BYTES);
      return std::string(bytes.begin(), bytes.end());
    };
    trainingProgram = TrainingProgram::fromCanonicalJson(readCanonical(argv[4]));
    trainingSpec = TrainingSpec::fromCanonicalJson(readCanonical(argv[6]));
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
  }
  const bool localWanCache = wanConfig && !modelInput &&
    config.get<bool>("cache_compatibility.enabled", false) &&
    !config.get<std::string>("cache_compatibility.source_directory", "").empty();
  const bool localGguf = NativeRequestCatalog::isLocalGgufSplitter(
    config.get<std::string>("catalog.splitter.kind", ""));
  const auto modelInputMode = modelInput
    ? modelInput->get<std::string>("mode", "") : std::string("source");
  const bool repositoryGguf = ((modelInputMode == "publish-stored" && prepareOnly) ||
                               (modelInputMode == "stored" && !prepareOnly)) &&
    config.get<std::string>("catalog.splitter.kind", "") == GGUF_FOLDER_SPLITTER &&
    config.get<std::string>("catalog.model.adapter.name", "") == GGUF_CHAT_ADAPTER;
  // A local-cache preparation run keeps source-mode model inspection but writes
  // canonical materials through cache_compatibility instead of a model Repo.
  const bool cachePrepare = prepareOnly &&
    config.get_child_optional("cache_compatibility") &&
    modelInputMode == "source" && !importLegacyJournal;
  if (modelInputMode != "source" && modelInputMode != "publish-stored" &&
      modelInputMode != "stored")
    throw std::invalid_argument("model_input.mode is unsupported");
  if (localGguf && ((!repositoryGguf && (modelInputMode != "source" ||
                    config.get_child_optional("model_input.repo_target") ||
                    config.get_child_optional("model_input.preparation_state_file") ||
                    config.get_child_optional("model_input.private_handle_file"))) || wanConfig ||
                    config.get_child_optional("repository") ||
                    config.get_child_optional("model_repository") ||
                    config.get_child_optional("encrypted_repository") ||
                    config.get_child_optional("cache_compatibility")))
    throw std::invalid_argument("local GGUF catalog cannot use model Repo configuration");
  std::optional<std::chrono::milliseconds> publicationTimeout;
  if (const auto value = config.get_optional<std::uint64_t>("limits.publication_ms")) {
    if (*value == 0 || *value > 86400000)
      throw std::invalid_argument("limits.publication_ms must be within 1..86400000");
    publicationTimeout.emplace(*value);
  }
  if (config.get_child_optional("catalog.publication.stored_part_material_bytes")) {
    if (modelInputMode == "source")
      throw std::invalid_argument("multipart publication requires model_input.mode=publish-stored");
    if (modelInputMode == "publish-stored" && !publicationTimeout)
      throw std::invalid_argument("multipart publication requires limits.publication_ms");
  }
  ndn::Name legacyJournalPrefix;
  if (importLegacyJournal) {
    legacyJournalPrefix = ndn::Name(argv[4]);
    if (modelInputMode != "publish-stored" || legacyJournalPrefix.empty())
      throw std::invalid_argument("legacy journal import requires publish-stored mode and a prefix");
  }

  std::optional<ndnsf_distributed_repo::RepoArtifactTarget> modelRepository;
  if (const auto target = config.get_child_optional("model_repository")) {
    modelRepository.emplace(ndnsf_distributed_repo::RepoArtifactTarget{
      target->get<std::string>("repo_node"), target->get<std::string>("provider_identity"),
      target->get<std::string>("service_prefix")});
    nativeValidateModelRepositoryTarget(*modelRepository,
      ndn::Name(config.get<std::string>("core.requester_identity")));
  }
  std::optional<ndnsf_distributed_repo::RepoArtifactTarget> storedModelRepository;
  std::filesystem::path storedPreparationState;
  std::filesystem::path storedPrivateHandle;
  if (!cachePrepare &&
      (modelInputMode == "publish-stored" ||
       (modelInputMode == "source" && !legacyArgs && !trainingArgs && !localWanCache &&
        !localGguf))) {
    if ((modelInputMode == "publish-stored" && !prepareOnly) || modelRepository ||
        config.get_child_optional("encrypted_repository") ||
        config.get_child_optional("cache_compatibility"))
      throw std::invalid_argument(
        "source/stored publication cannot select another publication mode; "
        "publish-stored requires --prepare-only");
    if (!modelInput)
      throw std::invalid_argument("source mode requires explicit model_input publication fields");
    const auto target = modelInput->get_child_optional("repo_target");
    if (!target)
      throw std::invalid_argument("model_input.repo_target is required for model preparation");
    storedModelRepository.emplace(ndnsf_distributed_repo::RepoArtifactTarget{
      target->get<std::string>("repo_node"), target->get<std::string>("provider_identity"),
      target->get<std::string>("service_prefix")});
    nativeValidateModelRepositoryTarget(*storedModelRepository,
      ndn::Name(config.get<std::string>("core.requester_identity")));
    const auto stateFile = modelInput->get_optional<std::string>("preparation_state_file");
    const auto handleFile = modelInput->get_optional<std::string>("private_handle_file");
    if (!stateFile || !handleFile || stateFile->empty() || handleFile->empty())
      throw std::invalid_argument(
        "model preparation requires preparation_state_file and private_handle_file");
    storedPreparationState = relativeTo(base, *stateFile);
    storedPrivateHandle = relativeTo(base, *handleFile);
    if (std::filesystem::absolute(storedPreparationState).lexically_normal() ==
        std::filesystem::absolute(storedPrivateHandle).lexically_normal())
      throw std::invalid_argument(
        "preparation_state_file and private_handle_file must be different files");
  }
  else if (modelInputMode == "stored") {
    if (prepareOnly || modelRepository || config.get_child_optional("encrypted_repository") ||
        config.get_child_optional("cache_compatibility") ||
        modelInput->get_optional<std::string>("preparation_state_file"))
      throw std::invalid_argument(
        "stored mode requires inference and cannot select source or publication inputs");
    const auto target = modelInput->get_child_optional("repo_target");
    const auto handleFile = modelInput->get_optional<std::string>("private_handle_file");
    if (!target || !handleFile || handleFile->empty())
      throw std::invalid_argument(
        "stored mode requires model_input.repo_target and private_handle_file");
    storedModelRepository.emplace(ndnsf_distributed_repo::RepoArtifactTarget{
      target->get<std::string>("repo_node"), target->get<std::string>("provider_identity"),
      target->get<std::string>("service_prefix")});
    storedPrivateHandle = relativeTo(base, *handleFile);
  }
  const auto& request = config.get_child("request");
  if (localWanCache && (modelRepository || config.get_child_optional("encrypted_repository") ||
                        config.get_child_optional("repository")))
    throw std::invalid_argument("Wan local cache cannot combine model publication modes");
  if (wanConfig) {
    const auto timeout = wanConfig->get<std::int64_t>("timeout_ms");
    if (timeout <= 0 || timeout > 259'200'000)
      throw std::invalid_argument("Wan generation timeout_ms is outside the supported range");
  }
  const auto captureFixtureTrace = config.get<bool>("test_wan_fixture_trace", false);
  if (captureFixtureTrace && (!wanConfig || !config.get<bool>("test_only", false)))
    throw std::invalid_argument("test_wan_fixture_trace requires Wan generation and test_only=true");
  if (config.get_child_optional("test_wan_fixture_trace_max_bytes") && !captureFixtureTrace)
    throw std::invalid_argument("Wan trace byte limit requires test_wan_fixture_trace=true");
  const auto traceMaxBytes = captureFixtureTrace
    ? (config.get_child_optional("test_wan_fixture_trace_max_bytes")
         ? config.get<std::uint64_t>("test_wan_fixture_trace_max_bytes")
         : wan::WAN_FIXTURE_TRACE_MAX_BYTES)
    : 0;
  if (captureFixtureTrace && (traceMaxBytes == 0 || traceMaxBytes > wan::WAN_TRACE_HARD_MAX_BYTES))
    throw std::invalid_argument("Wan trace byte limit must be in [1,2147483648]");
  if (wanConfig && (legacyArgs || (prepareOnly && !localWanCache) ||
                   config.get_child_optional("turns") ||
                   config.get_child_optional("conversation") ||
                   !config.get_child_optional("fixed_placement")))
    throw std::invalid_argument("Wan generation requires fixed placement and its own clip options");
  // An independent-request round runs the same PreparedModel twice with no
  // conversation checkpoint between the requests.  The flag is an inference
  // option: a prepare-only invocation carries no turns and ignores it.
  const bool independentRequests = !prepareOnly && !wanConfig &&
    request.get<bool>("independent_requests", false);
  const auto workload = prepareOnly ? std::optional<RequestWorkload>{} : readWorkload(request);
  if (workload &&
      (independentRequests || wanConfig || !config.get_child_optional("turns") ||
       config.get_child_optional("conversation") || config.get_child_optional("kv_handoff") ||
       config.get_child_optional("stream_oracle") ||
       request.get<std::string>("input_transport", "INLINE") != "INLINE" ||
       request.get<std::string>("generation_mode", "TOKEN_DIAGNOSTIC") == "TOKEN_STREAMING" ||
       request.get<std::string>("output_mode", "FULL") != "FULL" ||
       !request.get<std::string>("application_request_id", {}).empty()))
    throw std::invalid_argument("request.workload requires independent inline full-result turns");
  const auto turns = prepareOnly || wanConfig || trainingArgs
    ? std::vector<TurnSpec>{} : readTurnSpecs(
    config, base,
    legacyArgs ? std::optional<std::filesystem::path>(
      std::filesystem::absolute(argv[4]).lexically_normal()) : std::nullopt,
    legacyArgs ? std::optional<std::filesystem::path>(
      std::filesystem::absolute(argv[6]).lexically_normal()) : std::nullopt,
    independentRequests, workload.has_value());
  const bool groupedTurns = !turns.empty() && turns.front().conversationId.has_value();
  if (independentRequests) {
    if (config.get_child_optional("conversation"))
      throw std::invalid_argument(
        "request.independent_requests cannot be combined with conversation");
    if (config.get_child_optional("kv_handoff"))
      throw std::invalid_argument(
        "request.independent_requests cannot be combined with kv_handoff");
    if (turns.size() != 2)
      throw std::invalid_argument(
        "request.independent_requests requires exactly two turns");
  }
  else if (!workload && turns.size() > 1 && !config.get_child_optional("conversation")) {
    throw std::invalid_argument("NATIVE_TURNS_REQUIRES_CONVERSATION");
  }
  if (groupedTurns) {
    const auto conversationConfig = config.get_child_optional("conversation");
    if (!conversationConfig)
      throw std::invalid_argument("independent conversation turns require conversation options");
    const auto turn = conversationConfig->get_child_optional("turn");
    if (!turn || turn->get<std::string>("mode", {}) != "FULL_CONTEXT" ||
        turn->get_optional<std::string>("parent_state_file") ||
        turn->get_optional<std::string>("parent_checkpoint_digest") ||
        turn->get_optional<std::string>("conversation_id"))
      throw std::invalid_argument(
        "independent conversation turns require per-turn IDs, explicit FULL_CONTEXT, and no parent checkpoint");
    if (conversationConfig->get_optional<std::string>("checkpoint_output_file"))
      throw std::invalid_argument(
        "independent conversation turns require per-turn checkpoint_output_file values");
  }
  std::shared_ptr<ndnsf::di::detail::StatisticsFile> statisticsOutput;
  if (const auto path = config.get_optional<std::string>("statistics_file"))
    statisticsOutput = std::make_shared<ndnsf::di::detail::StatisticsFile>(
      relativeTo(base, *path).string());
  bool statisticsWriteFailed = false;

  RuntimeConfig runtimeConfig;
  runtimeConfig.nativeConfigPath = configPath.string();
  if (trainingProgram) {
    const auto predictionPath = std::filesystem::absolute(argv[8]).lexically_normal().string();
    if (trainingProgram->trainingModelKey() != "default")
      runtimeConfig.models.push_back({trainingProgram->trainingModelKey(), configPath.string()});
    if (trainingProgram->predictionModelKey() == "default")
      runtimeConfig.nativeConfigPath = predictionPath;
    else
      runtimeConfig.models.push_back({trainingProgram->predictionModelKey(), predictionPath});
  }
  std::map<std::string, std::filesystem::path> wanComponentConfigs;
  if (wanConfig) {
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    for (const auto* component : {"denoiser", "decoder"}) {
      const auto key = std::string("wan-") + component;
      const auto path = relativeTo(base, wanConfig->get<std::string>(
        std::string(component) + "_config_file"));
      wanComponentConfigs.emplace(key, path);
      runtimeConfig.models.push_back({key, path.string()});
    }
  }
  std::string fixedPlacementStrategyId;
  std::string requestPlacementStrategyId;
  const auto placementScoreMode = request.get<std::string>(
    "placement_score_mode", "preparation-and-network");
  if (const auto placement = request.get_optional<std::string>("placement_strategy")) {
    if (placement->empty())
      throw std::invalid_argument("request.placement_strategy must not be empty");
    if (config.get_child_optional("fixed_placement"))
      throw std::invalid_argument(
        "request.placement_strategy cannot be combined with fixed_placement");
    requestPlacementStrategyId = *placement;
  }
  const auto advisor = request.get<std::string>("placement_advisor", "off");
  if (advisor != "off" && ((advisor != "online" && advisor != "shadow") ||
      (placementScoreMode != "request-cost" &&
       placementScoreMode != "request-cost-v2" &&
       placementScoreMode != "preparation-and-network") ||
      request.get<unsigned>("max_candidates", 1) < 2 ||
      !request.get<bool>("independent_requests", false)))
    throw std::invalid_argument("incompatible request.placement_advisor");
  if (placementScoreMode != "preparation-and-network" &&
      placementScoreMode != "network-only" && placementScoreMode != "request-cost" &&
      placementScoreMode != "request-cost-v2" &&
      placementScoreMode != "learned-cost" && placementScoreMode != "linear-rank")
    throw std::invalid_argument("request.placement_score_mode is unsupported");
  if (placementScoreMode != "preparation-and-network" &&
      requestPlacementStrategyId != "native-observation-aware-v4")
    throw std::invalid_argument(
      "request.placement_score_mode requires native-observation-aware-v4");
  if (const auto fixedPlacement = config.get_child_optional("fixed_placement")) {
    const auto roleProviders = fixedPlacement->get_child_optional("role_providers");
    if (!roleProviders || roleProviders->empty())
      throw std::invalid_argument("fixed_placement.role_providers is required");
    std::map<std::string, std::string> providerByRole;
    for (const auto& item : *roleProviders) {
      if (item.first.empty() || item.second.data().empty() ||
          !providerByRole.emplace(item.first, item.second.data()).second)
        throw std::invalid_argument("fixed_placement.role_providers contains an invalid or duplicate role");
    }
    if (wanConfig)
      validateWanPlacement(config, readJson(wanComponentConfigs.at("wan-denoiser")),
                            readJson(wanComponentConfigs.at("wan-decoder")), providerByRole);
    auto strategy = std::make_shared<NativeFixedProviderPlacement>(std::move(providerByRole));
    fixedPlacementStrategyId = strategy->identity().name;
    runtimeConfig.fixedPlacementStrategy = std::move(strategy);
  }
  if (const auto repository = config.get_child_optional("repository")) {
    auto path = std::filesystem::path(repository->get<std::string>("path"));
    if (path.is_relative())
      path = base / path;
    if (!std::filesystem::exists(path)) {
      std::filesystem::create_directories(path);
      std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    }
    ndnsf_distributed_repo::StorageCapability capability;
    capability.repoNode = "/local/canonical-model-materials";
    capability.repoMode = "persistent";
    capability.freeBytes = repository->get<std::uint64_t>("max_bytes", 4ULL << 30);
    auto repo = std::make_shared<ndnsf_distributed_repo::RepoCore>(
      std::move(capability), ndnsf_distributed_repo::makeFilesystemRepoStore(
        path.string(), 1U << 20, 1U << 20, "native-requester-canonical"));
    auto sourceOwner = std::make_shared<ndnsf_distributed_repo::RepoSourceProvider>(
      std::move(repo));
    auto sourceCachePath = std::filesystem::path(
      repository->get<std::string>("source_cache_path", (path / "native-artifact-api").string()));
    if (sourceCachePath.empty())
      throw std::invalid_argument("repository.source_cache_path must not be empty");
    if (sourceCachePath.is_relative())
      sourceCachePath = base / sourceCachePath;
    runtimeConfig.repositorySourceProvider = std::make_shared<NativeRepoSourceOwner>(
      std::move(sourceCachePath),
      ndn::Name(config.get<std::string>("core.requester_identity")), std::move(sourceOwner), path);
  }
  if (const auto compatibility = config.get_child_optional("cache_compatibility")) {
    if (compatibility->get<bool>("enabled", false)) {
      if (config.get_child_optional("encrypted_repository"))
        throw std::invalid_argument(
          "cache compatibility must not configure an encrypted repository");
      const auto sourceNamespace = compatibility->get<std::string>("source_namespace", {});
      const auto sourceDirectory = compatibility->get<std::string>("source_directory", {});
      if (!sourceDirectory.empty()) {
        // A prepare-only cache writer publishes materials into the directory but
        // must not treat the (not yet written) directory as its model source.
        if (!compatibility->get<bool>("publish_only", false)) {
          runtimeConfig.repositorySourceProvider =
            std::make_shared<NativeFilesystemSourceProvider>(sourceDirectory);
        }
        const auto digest = config.get<std::string>("catalog.publication.tokenizer_digest", {});
        std::vector<std::uint8_t> tokenizer;
        if (!digest.empty()) {
          if (digest != request.get<std::string>("tokenizer_digest"))
            throw std::invalid_argument("DI_FILESYSTEM_TOKENIZER_MISMATCH");
          tokenizer = readBytes(relativeTo(base, request.get<std::string>("tokenizer_file")),
                                NATIVE_TOKENIZER_MAX_BYTES);
        }
        runtimeConfig.repositoryArtifactPublisher =
          std::make_shared<NativeFilesystemArtifactPublisher>(sourceDirectory,
            ndn::Name(config.get<std::string>("core.requester_identity")), sourceNamespace,
            digest, tokenizer);
      }
      else {
        runtimeConfig.repositoryArtifactPublisher =
          std::make_shared<CacheCompatibilityArtifactPublisher>(sourceNamespace);
      }
      if (diagnosticOutputEnabled())
        std::cout << "NDNSF_DI_CACHE_COMPATIBILITY_REQUESTER enabled=true "
                   "protectedPublication=skipped" << std::endl;
    }
  }
  if (const auto repository = config.get_child_optional("encrypted_repository")) {
    auto path = std::filesystem::path(repository->get<std::string>("path"));
    if (path.is_relative())
      path = base / path;
    if (!std::filesystem::exists(path)) {
      std::filesystem::create_directories(path);
      std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    }
    ndnsf_distributed_repo::StorageCapability capability;
    capability.repoNode = "/local/encrypted-model-materials";
    capability.repoMode = "persistent";
    capability.freeBytes = repository->get<std::uint64_t>("max_bytes", 4ULL << 30);
    auto repo = std::make_shared<ndnsf_distributed_repo::RepoCore>(
      std::move(capability), ndnsf_distributed_repo::makeFilesystemRepoStore(
        path.string(), 1U << 20, 1U << 20, "native-requester"));
    runtimeConfig.encryptedRangeStore =
      std::make_shared<ndnsf_distributed_repo::RepoEncryptedLargeDataStore>(std::move(repo));
  }
  if (const auto limits = config.get_child_optional("limits")) {
    if (const auto value = limits->get_optional<std::uint64_t>("bootstrap_ms"))
      runtimeConfig.preparationJobTimeout = std::chrono::milliseconds(*value);
    if (const auto value = limits->get_optional<std::uint64_t>("max_prepared_bytes")) {
      if (*value > std::numeric_limits<std::size_t>::max())
        throw std::invalid_argument("limits.max_prepared_bytes exceeds size_t");
      runtimeConfig.maxPreparedBytes = static_cast<std::size_t>(*value);
    }
    if (const auto value = limits->get_optional<std::uint64_t>("max_prepared_entries")) {
      if (*value > std::numeric_limits<std::size_t>::max())
        throw std::invalid_argument("limits.max_prepared_entries exceeds size_t");
      runtimeConfig.maxPreparedEntries = static_cast<std::size_t>(*value);
    }
  }
  PrepareOptions prepareOptions;
  prepareOptions.timeout = runtimeConfig.preparationJobTimeout;
  logSpec220PreparationStage("runtime-open.begin");
  std::optional<KvHandoffOptions> kvHandoff;
  if (const auto handoffConfig = config.get_child_optional("kv_handoff");
      !prepareOnly && handoffConfig) {
    kvHandoff = readKvHandoffOptions(*handoffConfig);
    if (groupedTurns || !config.get_child_optional("conversation") || turns.size() < 2 ||
        kvHandoff->afterTurn >= turns.size() - 1)
      throw std::invalid_argument("kv_handoff requires a conversation and a following turn");
    if (config.get_child_optional("fixed_placement"))
      throw std::invalid_argument("kv_handoff requires live compatible-Provider placement");
  }
  auto runtime = Runtime::open(std::move(runtimeConfig));
  struct RuntimeGuard
  {
    Runtime& runtime;
    bool& drainFailed;
    bool attempted = false;

    bool
    close(std::chrono::milliseconds timeout) noexcept
    {
      attempted = true;
      drainFailed = true;
      runtime.close();
      try {
        drainFailed = !runtime.drain(timeout);
      }
      catch (...) {
        // A drain exception cannot replace the request's terminal error.
      }
      return !drainFailed;
    }

    ~RuntimeGuard()
    {
      if (!attempted)
        close(std::chrono::seconds(5));
    }
  } runtimeGuard{*runtime, drainFailed};
  logSpec220PreparationStage("runtime-open.complete");
  std::shared_ptr<const PlacementStrategy> requestPlacementStrategy;
  if (!prepareOnly && !requestPlacementStrategyId.empty()) {
    requestPlacementStrategy = runtime->placementStrategy(requestPlacementStrategyId);
    if (diagnosticOutputEnabled())
      std::cout << "NATIVE_REQUEST_PLACEMENT strategy="
              << requestPlacementStrategyId << std::endl;
  }
  auto user = runtime->user();
  if (modelInputMode == "publish-stored") {
    const auto timeout = publicationTimeout.value_or(prepareOptions.timeout);
    const auto receipt = importLegacyJournal
      ? user.publishStoredModel("default", *storedModelRepository, storedPreparationState,
          storedPrivateHandle, timeout, legacyJournalPrefix)
      : user.publishStoredModel("default", *storedModelRepository, storedPreparationState,
          storedPrivateHandle, timeout);
    if (!runtimeGuard.close(std::chrono::seconds(5)))
      throw std::runtime_error("NATIVE_PREPARATION_DRAIN_TIMEOUT");
    std::cout << nativeCanonicalJson(NativeJson{
      {"type", "ndnsf-di-stored-model-preparation"}, {"status", "PUBLISHED"},
      {"model", {
        {"producer", receipt.producer.toUri(ndn::name::UriFormat::CANONICAL)},
        {"repository", receipt.repository.toUri(ndn::name::UriFormat::CANONICAL)},
        {"rootName", receipt.rootName.toUri(ndn::name::UriFormat::CANONICAL)},
        {"rootWireDigest", receipt.rootWireDigest},
      }},
      {"sourceBytes", receipt.sourceBytes}, {"wireBytes", receipt.wireBytes},
      {"packetGroups", receipt.packetGroups}, {"objects", receipt.objectCount},
      {"bootstrapTimeoutMs", prepareOptions.timeout.count()},
      {"publicationTimeoutMs", timeout.count()},
    }) << std::endl;
    return 0;
  }
  logSpec220PreparationStage("user-prepare.begin");
  std::optional<PreparedModel> preparedView;
  const auto prepareMainModel = [&] {
    if (trainingProgram)
      return user.prepareTraining(*trainingProgram, prepareOptions);
    if (modelInputMode == "stored") {
      if (!storedModelRepository)
        throw std::logic_error("stored model Repo target was not configured");
      return user.openStoredModel("default", storedPrivateHandle,
        *storedModelRepository, prepareOptions.timeout);
    }
    if (!cachePrepare && !legacyArgs && !localWanCache && !localGguf) {
      if (!storedModelRepository)
        throw std::logic_error("source model Repo target was not configured");
      return user.prepareStoredModel("default", *storedModelRepository,
        storedPreparationState, storedPrivateHandle, prepareOptions.timeout);
    }
    return user.prepare("default", prepareOptions);
  };
  if (wanConfig || trainingArgs) {
    const auto deadline = std::chrono::steady_clock::now() + prepareOptions.timeout;
    const auto boundary = trainingArgs ? "training-prepare" : "wan-prepare";
    preparedView.emplace(ndnsf::examples::runInterruptiblePreparation(prepareMainModel, [&] {
      if (interrupted)
        throw DiError(trainingArgs ? "TRAINING_CANCELLED" : "WAN_GENERATION_CANCELLED",
                      "local", boundary, "interrupted");
      if (std::chrono::steady_clock::now() >= deadline)
        throw DiError("PREPARATION_TIMEOUT", "local", boundary, "preparation expired");
    }, [&runtime] { runtime->close(); }));
  }
  else {
    preparedView.emplace(prepareMainModel());
  }
  logSpec220PreparationStage("user-prepare.complete");
  std::optional<NativeModelRepositoryReceipt> stored;
  if (modelRepository)
    stored = user.storePreparedModel(*preparedView, *modelRepository, prepareOptions.timeout);
  if (prepareOnly) {
    const auto receipt = preparedView->receipt();
    NativeJson components = NativeJson::object();
    if (localWanCache) {
      const auto deadline = std::chrono::steady_clock::now() +
        Milliseconds(wanConfig->get<std::int64_t>("timeout_ms"));
      const auto current = [&] {
        if (interrupted)
          throw DiError("WAN_GENERATION_CANCELLED", "local", "wan-prepare", "interrupted");
        if (std::chrono::steady_clock::now() >= deadline)
          throw DiError("PREPARATION_TIMEOUT", "local", "wan-prepare", "preparation expired");
      };
      for (const auto* key : {"wan-denoiser", "wan-decoder"}) {
        const auto component = prepareWanComponent(user, key, wanComponentConfigs.at(key),
          std::nullopt, prepareOptions.timeout, deadline, *runtime, current);
        const auto evidence = component.receipt();
        components[key] = NativeJson{{"preparationKeyDigest", evidence.preparationKeyDigest},
                                     {"manifestDigest", evidence.manifestDigest},
                                     {"elapsedMs", evidence.elapsed.count()}};
      }
    }
    preparedView.reset();
    if (!runtimeGuard.close(std::chrono::seconds(5)))
      throw std::runtime_error("NATIVE_PREPARATION_DRAIN_TIMEOUT");
    NativeJson result{
      {"type", "ndnsf-di-native-preparation"}, {"status", "PREPARED"},
      {"preparationKeyDigest", receipt.preparationKeyDigest},
      {"manifestDigest", receipt.manifestDigest}, {"elapsedMs", receipt.elapsed.count()}
    };
    if (!components.empty()) {
      result["components"] = std::move(components);
    }
    if (stored) {
      result["originalPacketRepository"] = NativeJson{
        {"repoNode", modelRepository->repoNode},
        {"providerIdentity", modelRepository->providerIdentity},
        {"servicePrefix", modelRepository->servicePrefix},
        {"producer", stored->producer.toUri(ndn::name::UriFormat::CANONICAL)},
        {"certificateName", stored->certificateName.toUri(ndn::name::UriFormat::CANONICAL)},
        {"rootName", stored->rootName.toUri(ndn::name::UriFormat::CANONICAL)},
        {"rootDigest", stored->rootDigest},
        {"metadataName", stored->metadataName.toUri(ndn::name::UriFormat::CANONICAL)},
        {"metadataDigest", stored->metadataDigest}, {"wireBytes", stored->wireBytes},
        {"packetGroups", stored->packetGroups}, {"protectedObjects", stored->protectedObjects}
      };
    }
    std::cout << nativeCanonicalJson(result) << std::endl;
    return 0;
  }
  const auto& prepared = *preparedView;

  RequestOptions options;
  options.timeout = std::chrono::milliseconds(
    request.get<std::uint64_t>("timeout_ms", options.timeout.count()));
  options.ackTimeout = std::chrono::milliseconds(
    request.get<std::uint64_t>("ack_timeout_ms", options.ackTimeout.count()));
  options.applicationRequestId = request.get<std::string>("application_request_id", {});
  options.providerNames = providerNames(request);
  if (const auto preferences = request.get_child_optional("preferred_providers_by_role")) {
    if (!preferences->data().empty() || config.get_child_optional("fixed_placement"))
      throw std::invalid_argument("request.preferred_providers_by_role requires dynamic placement");
    for (const auto& item : *preferences) {
      if (item.first.empty() || !item.second.empty() ||
          !options.preferredProvidersByRole.emplace(item.first, item.second.data()).second)
        throw std::invalid_argument("request.preferred_providers_by_role must be a role-to-name map");
    }
  }
  if (requestPlacementStrategy) {
    options.placement = std::move(requestPlacementStrategy);
  }
  else if (!fixedPlacementStrategyId.empty()) {
    options.placement = runtime->placementStrategy(fixedPlacementStrategyId);
    if (diagnosticOutputEnabled())
      std::cout << "NATIVE_FIXED_PLACEMENT strategy=" << fixedPlacementStrategyId << std::endl;
  }
  if (wanConfig) {
    return runWanRequester(*wanConfig, base, *runtime, user, prepared, storedModelRepository,
                           wanComponentConfigs, prepareOptions.timeout, options,
                           traceMaxBytes);
  }
  if (options.timeout.count() <= 0 || options.ackTimeout.count() <= 0 ||
      options.ackTimeout >= options.timeout) {
    throw std::invalid_argument(
      "request ACK window must be positive and smaller than the request deadline");
  }
  if (trainingArgs) {
    TrainingRequest training{prepared, std::move(trainingSpec), {}, options.placement};
    training.options.timeoutMs = options.timeout.count();
    training.options.ackTimeoutMs = options.ackTimeout.count();
    training.options.applicationRequestId = options.applicationRequestId;
    training.options.preferredProvidersByRole = std::move(options.preferredProvidersByRole);
    for (const auto& name : options.providerNames)
      training.options.providerNames.emplace_back(name);
    const auto handle = user.request(std::move(training));
    std::optional<RequestProgress> previous;
    while (handle.status() == RequestStatus::Pending) {
      if (interrupted) {
        handle.cancel();
        if (!handle.waitForCleanup(std::chrono::seconds(6)))
          throw std::runtime_error("NATIVE_TRAINING_CLEANUP_TIMEOUT");
        logRequestProgress(handle, "training-cancel");
        throw DiError("TRAINING_CANCELLED", "local", "training-request", "interrupted");
      }
      const auto progress = handle.progress();
      if (!previous || previous->phase != progress.phase ||
          previous->completed != progress.completed || previous->total != progress.total) {
        logRequestProgress(handle.id(), progress, "training");
        previous = progress;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    logRequestProgress(handle, "training-terminal");
    const auto result = handle.result();
    const auto trained = result.training();
    if (!runtimeGuard.close(std::chrono::seconds(5)))
      throw std::runtime_error("NATIVE_RUNTIME_DRAIN_INCOMPLETE");
    const std::string_view wire(reinterpret_cast<const char*>(result.payload.data()),
                                result.payload.size());
    detail::writePrivateCheckpointBytes(argv[10], wire);
    std::cout << "NDNSF_DI_TRAINING_RESULT " << nativeCanonicalJson(NativeJson{
      {"requestId", trained.requestId}, {"finalVersion", trained.finalVersion},
      {"memberCount", trained.memberCount}, {"parameterDigest", trained.parameterDigest},
      {"optimizerDigest", trained.optimizerDigest}, {"restoredVersion", trained.restoredVersion},
      {"resultDigest", nativePlanningDigest(result.payload.data(), result.payload.size())}
    }) << std::endl;
    return 0;
  }
  if (diagnosticOutputEnabled())
    std::cout << "SPEC190_ACK_WINDOW_NATIVE {\"ackTimeoutMs\":"
              << options.ackTimeout.count()
              << ",\"requestTimeoutMs\":" << options.timeout.count()
              << "}" << std::endl;

  const auto generationMode = request.get<std::string>("generation_mode", "TOKEN_DIAGNOSTIC");
  const bool streaming = generationMode == "TOKEN_STREAMING" ||
    request.get<std::string>("output_mode", "FULL") == "TOKEN_STREAMING";
  if (streaming) {
    options.outputMode = "TOKEN_STREAMING";
    StreamOptions streamOptions;
    streamOptions.enabled = true;
    // A streamed request may be silent while a Provider performs the
    // authenticated post-Selection material fetch and runner assembly.  Keep
    // these values explicit in the requester contract instead of relying on
    // the generic 3x500ms defaults.  StreamRequestOptions::validate() still
    // enforces the protocol bounds before the request is published.
    if (const auto value = request.get_optional<std::uint64_t>(
          "interest_lifetime_ms")) {
      if (*value > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("request.interest_lifetime_ms exceeds uint32");
      streamOptions.interestLifetimeMs = static_cast<std::uint32_t>(*value);
    }
    if (const auto value = request.get_optional<std::uint64_t>(
          "max_event_retries")) {
      if (*value > std::numeric_limits<std::uint8_t>::max())
        throw std::invalid_argument("request.max_event_retries exceeds uint8");
      streamOptions.maxEventRetries = static_cast<std::uint8_t>(*value);
    }
    streamOptions.allowReplacement = request.get<bool>("allow_replacement", false);
    const auto maxReplacements = request.get<unsigned>(
      "max_replacements", streamOptions.allowReplacement ? 1u : 0u);
    if (maxReplacements > 1 ||
        (!streamOptions.allowReplacement && maxReplacements != 0))
      throw std::invalid_argument(
        "request replacement options require allow_replacement=true and max_replacements=1");
    streamOptions.maxReplacements = static_cast<std::uint8_t>(maxReplacements);
    options.stream = streamOptions;
  }
  if (streaming || generationMode == "TOKEN_FINAL") {
    if (const auto maxTokens = request.get_optional<std::size_t>("max_new_tokens"))
      options.generation = GenerationOptions{*maxTokens};
  }

  std::signal(SIGINT, onSignal);
  std::signal(SIGTERM, onSignal);
  if (diagnosticOutputEnabled())
    std::cout << "NATIVE_REQUEST_ROUTE=Runtime.open->User.prepare->User.request\n";
  if (workload) {
    const bool succeeded = runRequestWorkload(*workload, turns, config, user, prepared, options,
                                               statisticsOutput);
    if (!runtimeGuard.close(std::chrono::seconds(5)))
      throw std::runtime_error("NATIVE_RUNTIME_DRAIN_INCOMPLETE");
    return succeeded ? 0 : 1;
  }

  std::optional<Conversation> conversation;
  std::optional<std::string> activeConversationId;
  if (const auto conversationConfig = config.get_child_optional("conversation");
      !groupedTurns && conversationConfig) {
    ConversationOptions conversationOptions;
    const auto turn = conversationConfig->get_child_optional("turn");
    const bool hasParent = turn && turn->get_optional<std::string>("parent_state_file").has_value();
    if (turn) {
      const auto mode = turn->get<std::string>("mode", hasParent ? "APPEND_DELTA" : "FULL_CONTEXT");
      const auto expectedMode = hasParent ? "APPEND_DELTA" : "FULL_CONTEXT";
      if (mode != expectedMode)
        throw std::runtime_error("DI_NATIVE_CONVERSATION_PARENT_MISMATCH: invalid continuation mode");
    }
    if (const auto turn = conversationConfig->get_child_optional("turn")) {
      if (const auto id = turn->get_optional<std::string>("conversation_id"))
        conversationOptions.conversationId = *id;
    }
    const auto checkpoint = parentCheckpoint(config, base);
    if (turn) {
      if (const auto expectedDigest = turn->get_optional<std::string>("parent_checkpoint_digest")) {
        if (!checkpoint)
          throw std::runtime_error("DI_NATIVE_CONVERSATION_PARENT_MISMATCH: parent checkpoint is missing");
        try {
          std::stringstream stream(std::string(checkpoint->begin(), checkpoint->end()));
          ptree wire;
          boost::property_tree::read_json(stream, wire);
          if (wire.get<std::string>("checkpointDigest", {}) != *expectedDigest)
            throw std::runtime_error("DI_NATIVE_CONVERSATION_PARENT_MISMATCH: checkpoint digest mismatch");
        }
        catch (const std::runtime_error&) {
          throw;
        }
        catch (const std::exception& error) {
          throw std::runtime_error(std::string("DI_NATIVE_CONVERSATION_PARENT_MISMATCH: malformed checkpoint: ") + error.what());
        }
      }
    }
    if (checkpoint)
      conversationOptions.checkpoint = ConversationCheckpoint::fromBytes(*checkpoint);
    logSpec220PreparationStage("conversation-open.begin");
    conversation.emplace(user.openConversation(prepared, conversationOptions));
    logSpec220PreparationStage("conversation-open.complete");
  }

  std::vector<std::int64_t> streamExpected;
  if (const auto oracle = config.get_child_optional("stream_oracle"))
    streamExpected = integerArray(*oracle, "token_ids");
  std::optional<ConversationHandoffHandle> providerSwitch;
  const auto finishProviderSwitch = [&] {
    if (providerSwitch) {
      providerSwitch->result(std::chrono::seconds(5));
      std::cout << "NATIVE_KV_HANDOFF_APPEND_SUCCEEDED operation="
                << providerSwitch->operationId() << std::endl;
      providerSwitch.reset();
    }
  };
  // A diagnostic client can cancel one independent stream without closing
  // the Runtime. SIGINT and SIGTERM retain their whole-process semantics.
  const bool canCancelCurrent = independentRequests && streaming && isRuntimeEvidenceEnabled();
  if (canCancelCurrent) {
    auto handler = [](int) { cancelCurrent.store(1, std::memory_order_relaxed); };
    if (std::signal(SIGUSR1, handler) == SIG_ERR)
      throw std::runtime_error("cannot register independent request cancellation");
    std::cout << "NATIVE_INDEPENDENT_CANCEL_READY" << std::endl;
  }
  bool anyCancelled = false;
  for (std::size_t turnIndex = 0; turnIndex < turns.size(); ++turnIndex) {
    finishProviderSwitch();
    if (independentRequests && turnIndex == 1)
      waitForTestStreamBarrier(config, base, 0, 1, "test_network_barrier");
    if (kvHandoff && turnIndex == kvHandoff->afterTurn + 1) {
      const auto deadline = std::chrono::steady_clock::now() + kvHandoff->timeout;
      if (kvHandoff->waitForDeparture) {
        NativeDepartureWatchOptionsV1 watchOptions;
        watchOptions.deadline = deadline;
        watchOptions.saveTimeout = kvHandoff->timeout;
        watchOptions.trustedSourcePolicyByRole = kvHandoff->trust;
        auto watch = conversation->watchProviderDeparture(watchOptions);
        std::cout << "NATIVE_KV_DEPARTURE_WATCH_READY index=" << kvHandoff->afterTurn << std::endl;
        while (watch.status() == NativeDepartureWatchStatusV1::Watching ||
               watch.status() == NativeDepartureWatchStatusV1::Saving) {
          if (interrupted || std::chrono::steady_clock::now() >= deadline) {
            watch.close();
            throw std::runtime_error("KV departure watch interrupted or timed out");
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const auto saved = watch.result(std::chrono::milliseconds(0));
        watch.close();
        if (saved.status != NativeDepartureWatchStatusV1::Saved)
          throw std::runtime_error("KV departure save failed: " + saved.reason);
        std::cout << "NATIVE_KV_DEPARTURE_SAVED operation=" << saved.saveOperationId << std::endl;
      }
      else {
        providerSwitch = conversation->switchProviders(
          kvHandoff->destinations, kvHandoff->trust, deadline);
        while (providerSwitch->status() == ConversationHandoffStatus::Pending) {
          if (interrupted || std::chrono::steady_clock::now() >= deadline) {
            const auto accepted = providerSwitch->cancel();
            std::cout << "NATIVE_KV_HANDOFF_CANCEL_REQUESTED accepted="
                      << (accepted ? 1 : 0) << std::endl;
            throw std::runtime_error("KV Provider switch interrupted or timed out");
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (providerSwitch->status() != ConversationHandoffStatus::PromotedAwaitingAppend)
          providerSwitch->result(std::chrono::milliseconds(0));
        std::cout << "NATIVE_KV_HANDOFF_PROMOTED operation="
                  << providerSwitch->operationId() << std::endl;
      }
      // An initial source-only filter must not constrain the continuation.
      // Conversation supplies the authenticated destination map after a switch.
      options.providerNames.clear();
      waitForTestStreamBarrier(config, base, 0, 1, "test_handoff_barrier");
    }
    const auto& turn = turns[turnIndex];
    if (groupedTurns && (!activeConversationId ||
                         *activeConversationId != *turn.conversationId)) {
      if (conversation) {
        conversation->close();
        conversation.reset();
      }
      ConversationOptions conversationOptions;
      conversationOptions.conversationId = *turn.conversationId;
      logSpec220PreparationStage("conversation-open.begin");
      conversation.emplace(user.openConversation(prepared, conversationOptions));
      activeConversationId = *turn.conversationId;
      logSpec220PreparationStage("conversation-open.complete");
    }
    Result result;
    std::string statisticsRequestId;
    bool statisticsCompleted = false;
    std::size_t observedEvents = 0;
    bool terminalSeen = false;
    bool checkpointWritten = false;
    options.workStatistics = statisticsOutput
      ? makeNativeWorkStatistics() : nullptr;
    std::int64_t requestSubmittedSteadyNs = 0;
    std::int64_t requestSubmittedCpuNs = -1;
    std::int64_t firstTokenEmittedSteadyNs = 0;
    std::int64_t lastTokenEmittedSteadyNs = 0;
    std::vector<std::int64_t> tokenEmissionIntervals;
    const auto statisticsStartedCpu = statisticsOutput
      ? ndnsf::di::detail::nativeProcessCpuTimeNs() : -1;
    const auto statisticsStarted = statisticsOutput
      ? std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count() : 0;
    BOOST_SCOPE_EXIT_ALL(&) {
      if (statisticsOutput) {
        try {
          const auto finished = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
          const auto finishedCpu = ndnsf::di::detail::nativeProcessCpuTimeNs();
          const auto clockDomain = nativeWorkClockDomain();
          NativeJson interTokenMedian = nullptr;
          NativeJson interTokenP95 = nullptr;
          if (!tokenEmissionIntervals.empty()) {
            std::sort(tokenEmissionIntervals.begin(), tokenEmissionIntervals.end());
            const auto middle = tokenEmissionIntervals.size() / 2;
            const auto high = tokenEmissionIntervals[middle];
            const auto low = tokenEmissionIntervals[(tokenEmissionIntervals.size() - 1) / 2];
            interTokenMedian = low + (high - low) / 2;
            const auto count = tokenEmissionIntervals.size();
            interTokenP95 = tokenEmissionIntervals[count - 1 - count / 20];
          }
          statisticsOutput->write(NativeJson{
            {"schema", "ndnsf-di-native-requester-statistics-v1"}, {"type", "request"},
            {"turn", turnIndex}, {"requestId", statisticsRequestId},
            {"planDigest", result.planDigest}, {"completed", statisticsCompleted},
            {"streaming", streaming}, {"observedEvents", observedEvents},
            {"terminalSeen", terminalSeen}, {"checkpointWritten", checkpointWritten},
            {"startedSteadyNs", statisticsStarted}, {"finishedSteadyNs", finished},
            {"requestSubmittedSteadyNs", requestSubmittedSteadyNs == 0
              ? NativeJson(nullptr) : NativeJson(requestSubmittedSteadyNs)},
            {"requestSubmittedProcessCpuNs", requestSubmittedCpuNs < 0
              ? NativeJson(nullptr) : NativeJson(requestSubmittedCpuNs)},
            {"firstStreamEventEmittedSteadyNs", firstTokenEmittedSteadyNs == 0
              ? NativeJson(nullptr) : NativeJson(firstTokenEmittedSteadyNs)},
            {"firstTokenEmittedSteadyNs", firstTokenEmittedSteadyNs == 0
              ? NativeJson(nullptr) : NativeJson(firstTokenEmittedSteadyNs)},
            {"lastTokenEmittedSteadyNs", lastTokenEmittedSteadyNs == 0
              ? NativeJson(nullptr) : NativeJson(lastTokenEmittedSteadyNs)},
            {"interTokenEmissionP50Ns", interTokenMedian},
            {"interTokenEmissionP95Ns", interTokenP95},
            {"startedBoundary", "before-input-and-options-read"},
            {"submittedBoundary", "before-native-request-call"},
            {"clockDomain", clockDomain ? NativeJson(*clockDomain) : NativeJson(nullptr)},
            {"workStatistics", options.workStatistics
              ? detail::workStatisticsJsonValue(options.workStatistics->snapshot())
              : NativeJson(nullptr)},
            {"startedProcessCpuNs", statisticsStartedCpu < 0
              ? NativeJson(nullptr) : NativeJson(statisticsStartedCpu)},
            {"finishedProcessCpuNs", finishedCpu < 0
              ? NativeJson(nullptr) : NativeJson(finishedCpu)}}.dump());
        }
        catch (...) {
          statisticsWriteFailed = true;
        }
      }
    };
    const auto payload = readBytes(turn.input, MAX_NATIVE_INPUT_BYTES);
    const auto optionsBytes = turn.options.empty()
      ? readOptions(request, base) : readBytes(turn.options, 4 * 1024 * 1024);
    if (options.workStatistics) {
      options.workStatistics->addCount("request.inputPlaintextBytes", payload.size());
      options.workStatistics->addCount("request.optionsPlaintextBytes", optionsBytes.size());
    }
    if (statisticsOutput) {
      requestSubmittedCpuNs = ndnsf::di::detail::nativeProcessCpuTimeNs();
      requestSubmittedSteadyNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    const auto transport = request.get<std::string>("input_transport", "INLINE");
    if (transport != "INLINE" && transport != "REPO_REF")
      throw std::invalid_argument("request.input_transport must be INLINE or REPO_REF");
    if (conversation && transport == "REPO_REF")
      throw std::invalid_argument("conversation input requires INLINE token ownership");
    if (independentRequests && diagnosticOutputEnabled())
      std::cout << "NATIVE_INDEPENDENT_REQUEST_BEGIN index=" << turnIndex << std::endl;
    if (canCancelCurrent)
      cancelCurrent.store(0, std::memory_order_relaxed);
    RequestHandle handle = [&] {
      if (transport == "REPO_REF") {
        const auto reference = user.publishInput(prepared, payload, options.timeout);
        return user.request(prepared, Input::repository(reference, optionsBytes), options);
      }
      return conversation
        ? conversation->request(Input::inlineBytes(payload, optionsBytes), options)
        : user.request(prepared, Input::inlineBytes(payload, optionsBytes), options);
    }();
    if (statisticsOutput) {
      try {
        statisticsRequestId = handle.id();
      }
      catch (const std::bad_alloc&) {
        statisticsWriteFailed = true;
      }
    }
    if (diagnosticOutputEnabled())
      std::cout << "NATIVE_CONVERSATION_TURN_START index=" << turnIndex
                << " request=" << handle.id() << std::endl;

    const auto cancelAndDrain = [&] {
      handle.cancel();
      if (diagnosticOutputEnabled())
        logRequestProgress(handle, "cancel");
      if (!runtimeGuard.close(std::chrono::seconds(6)))
        throw std::runtime_error("NATIVE_REQUEST_CANCEL_DRAIN_TIMEOUT");
      std::cout << "NATIVE_REQUEST_CANCEL_DRAINED request=" << handle.id() << std::endl;
      throw std::runtime_error("NATIVE_REQUEST_INTERRUPTED");
    };

    if (streaming) {
      auto reader = handle.events();
      bool cancelled = false;
      bool livePendingReported = false;
      if (diagnosticOutputEnabled())
        std::cout << "NATIVE_STREAM_READER_OPENED index=" << turnIndex
                  << " request=" << handle.id() << std::endl;
      while (!terminalSeen) {
        if (interrupted) {
          reader.close();
          cancelAndDrain();
        }
        if (canCancelCurrent && cancelCurrent.exchange(0, std::memory_order_relaxed)) {
          handle.cancel();
          reader.close();
          if (!handle.waitForCleanup(std::chrono::seconds(6)) ||
              handle.status() != RequestStatus::Cancelled)
            throw std::runtime_error("NATIVE_REQUEST_CANCEL_UNCONFIRMED");
          std::cout << "NATIVE_INDEPENDENT_REQUEST_CANCELLED index=" << turnIndex
                    << " request=" << handle.id() << std::endl;
          anyCancelled = cancelled = true;
          break;
        }
        const auto remaining = reader.remainingTimeout();
        if (remaining.count() <= 0) {
          handle.cancel();
          throw std::runtime_error(
            "NATIVE_STREAM_ORACLE_FAILED: terminal event timeout");
        }
        const auto wait = std::min(remaining, std::chrono::milliseconds(100));
        if (!livePendingReported && observedEvents == 0 &&
            handle.status() == RequestStatus::Pending) {
          if (diagnosticOutputEnabled())
            std::cout << "NATIVE_STREAM_LIVE_PENDING index=" << turnIndex
                    << " request=" << handle.id() << std::endl;
          livePendingReported = true;
        }
        std::optional<Event> event;
        try {
          event = reader.next(wait);
        }
        catch (const DiError& error) {
          // EventReader::next reports a bounded local read timeout as
          // WAIT_TIMEOUT.  A streamed request may legitimately remain quiet
          // while ACK/Selection completes authenticated material fetch and
          // runner assembly; only the absolute request deadline is terminal.
          if (error.code() != "WAIT_TIMEOUT")
            throw;
          if (handle.status() == RequestStatus::Pending)
            continue;
          result = handle.result(std::chrono::milliseconds(0));
          throw std::runtime_error(
            "NATIVE_STREAM_ORACLE_FAILED: terminal event missing");
        }
        if (!event) {
          // A local read timeout is not EOF.  Continue until the business
          // deadline; a failed handle is surfaced by result() below.
          if (handle.status() != RequestStatus::Pending) {
            result = handle.result(std::chrono::milliseconds(0));
            throw std::runtime_error(
              "NATIVE_STREAM_ORACLE_FAILED: terminal event missing");
          }
          continue;
        }
        if (event->terminal) {
          terminalSeen = true;
          if (diagnosticOutputEnabled())
            std::cout << "NATIVE_STREAM_TERMINAL index=" << turnIndex
                    << " request=" << handle.id() << std::endl;
          break;
        }
        const auto firstEventStatus = observedEvents == 0
          ? handle.status() : RequestStatus::Pending;
        const bool firstEventPending = observedEvents == 0 &&
          firstEventStatus == RequestStatus::Pending;
        if (observedEvents == 0 && config.get_child_optional("test_stream_barrier") &&
            !firstEventPending)
          throw std::runtime_error(
            "NATIVE_STREAM_ORACLE_FAILED: first event arrived after native completion");
        if (!streamExpected.empty()) {
          if (observedEvents >= streamExpected.size())
            throw std::runtime_error("NATIVE_STREAM_ORACLE_FAILED: too many events");
          validateStreamEvent(streamExpected, *event, observedEvents);
        }
        const bool firstEvent = observedEvents == 0;
        std::cout << streamEventText(*event);
        ++observedEvents;
        // NativeInferenceClient records API queue delivery separately.  This
        // marker follows actual text output from the requester executable and
        // its flush boundary, with a distinct execution role.
        std::cout.flush();
        if (statisticsOutput) {
          const auto emitted = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
          if (firstEvent) {
            firstTokenEmittedSteadyNs = emitted;
          }
          else {
            tokenEmissionIntervals.push_back(emitted - lastTokenEmittedSteadyNs);
          }
          lastTokenEmittedSteadyNs = emitted;
        }
        if (firstEvent && diagnosticOutputEnabled()) {
          logRequestProgress(handle, "first-token");
          std::cout << "NATIVE_STREAM_FIRST_EVENT index=" << turnIndex
                    << " request=" << handle.id() << std::endl;
          std::cout << "NATIVE_STREAM_FIRST_EVENT_STATUS="
                    << (firstEventPending ? "PENDING" : "TERMINAL")
                    << " index=" << turnIndex << " request=" << handle.id() << std::endl;
        }
        if (diagnosticOutputEnabled()) {
          logRuntimePhase(
            "di-cli", "tokenEmitted", handle.id(), "request",
            {{"executionRole", "cli-output"},
             {"conversationId", "none"},
             {"tokenIndex", std::to_string(observedEvents)}});
        }
        waitForTestStreamBarrier(config, base, turnIndex, observedEvents);
      }
      if (cancelled)
        continue;
      auto completionWait = reader.remainingTimeout();
      if (completionWait.count() <= 0)
        completionWait = std::chrono::milliseconds(100);
      result = handle.result(completionWait);
      if (diagnosticOutputEnabled())
        std::cout << "NATIVE_STREAM_EVENTS index=" << turnIndex
                  << " NATIVE_STREAM_EVENTS=" << observedEvents << '\n';
    }
    else {
      while (true) {
        if (interrupted)
          cancelAndDrain();
        try {
          result = handle.result(std::chrono::milliseconds(100));
          break;
        }
        catch (const DiError& error) {
          if (error.code() != "LOCAL_WAIT_TIMEOUT") throw;
          if (handle.status() != RequestStatus::Pending) {
            result = handle.result(std::chrono::milliseconds(0));
            break;
          }
        }
      }
    }
    if (diagnosticOutputEnabled())
      logRequestProgress(handle, "result");
    if (streaming && !terminalSeen)
      throw std::runtime_error("NATIVE_STREAM_ORACLE_FAILED: terminal event missing");
    validateStreamOracle(config, result, observedEvents);
    validateNumericalOracle(config, result);
    if (conversation) {
      if (const auto conversationConfig = config.get_child_optional("conversation")) {
        std::optional<std::filesystem::path> path;
        if (turn.checkpoint)
          path = *turn.checkpoint;
        else if (const auto configured = conversationConfig->get_optional<std::string>(
                   "checkpoint_output_file"))
          path = relativeTo(base, *configured);
        if (path) {
          writeCheckpoint(*conversation, *path);
          checkpointWritten = true;
          if (diagnosticOutputEnabled())
            std::cout << "NATIVE_CONVERSATION_CHECKPOINT_WRITTEN index="
                      << turnIndex << '\n';
        }
      }
    }
    writeResult(result, turn.output);
    if (diagnosticOutputEnabled() || anyCancelled) {
      std::cout << "NATIVE_CONVERSATION_TURN_COMPLETE index=" << turnIndex
                << " request=" << handle.id() << " plan=" << result.planDigest << '\n';
      std::cout << "NATIVE_REQUEST_SUCCEEDED request=" << handle.id()
                << " plan=" << result.planDigest << '\n';
      if (independentRequests)
        std::cout << "NATIVE_INDEPENDENT_REQUEST_SUCCEEDED index=" << turnIndex
                  << " request=" << handle.id() << " plan=" << result.planDigest << '\n';
    }
    statisticsCompleted = true;
  }
  finishProviderSwitch();
  if (turns.size() > 1 && !independentRequests && diagnosticOutputEnabled())
    std::cout << "NATIVE_CONVERSATION_TURNS_SUCCEEDED count=" << turns.size() << '\n';
  if (independentRequests && !anyCancelled && diagnosticOutputEnabled())
    std::cout << "NATIVE_INDEPENDENT_REQUESTS_SUCCEEDED count=" << turns.size() << '\n';
  if (conversation) {
    conversation->close();
    conversation.reset();
  }
  const bool drained = runtimeGuard.close(std::chrono::seconds(5));
  if (statisticsWriteFailed)
    throw std::runtime_error("NATIVE_STATISTICS_WRITE_FAILED");
  if (!drained)
    throw std::runtime_error("NATIVE_RUNTIME_DRAIN_INCOMPLETE");
  return anyCancelled ? 130 : 0;
}

} // namespace

int
main(int argc, char** argv)
{
  bool drainFailed = false;
  int exitCode = 1;
  try {
    return run(argc, argv, drainFailed);
  }
  catch (const DiError& error) {
    exitCode = interrupted ? 130 : 1;
    std::cerr << "NATIVE_REQUEST_STAGE_FAILED code=" << error.code()
              << " boundary=" << error.boundary() << '\n';
    std::cerr << error.code() << " domain=" << error.domain()
              << " boundary=" << error.boundary() << " message=" << error.what() << '\n';
    if (diagnosticOutputEnabled() && !error.requestId().empty()) {
      const auto epochMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
      std::cerr << "NDNSF_DI_REQUEST_TERMINAL " << nativeCanonicalJson(NativeJson{
        {"requestId", error.requestId()}, {"attemptEpoch", error.attempt()},
        {"epochMs", epochMs}, {"code", error.code()}, {"boundary", error.boundary()},
        {"message", error.what()}
      }) << std::endl;
    }
  }
  catch (const std::exception& error) {
    std::cerr << "NATIVE_REQUESTER_FAILED: " << error.what() << '\n';
  }
  if (drainFailed) {
    std::cerr << "NATIVE_RUNTIME_DRAIN_INCOMPLETE" << std::endl;
    return 2;
  }
  return exitCode;
}
