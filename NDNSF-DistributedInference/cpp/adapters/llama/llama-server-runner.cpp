#include "NDNSF-DistributedInference/cpp/adapters/llama/llama-server-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"

#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

namespace ndnsf::di {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using asio::ip::tcp;

constexpr std::size_t MAX_REQUEST_BYTES = 1U << 20;
constexpr std::size_t MAX_RESPONSE_BYTES = 8U << 20;
constexpr std::size_t MAX_CHAT_JSON_DEPTH = 32;
constexpr std::string_view LOOPBACK_URL = "http://127.0.0.1:";
constexpr std::string_view LOCALHOST_URL = "http://localhost:";

std::uint16_t
sidecarPort(std::string_view endpoint)
{
  if (endpoint.substr(0, LOOPBACK_URL.size()) == LOOPBACK_URL) {
    endpoint.remove_prefix(LOOPBACK_URL.size());
  }
  else if (endpoint.substr(0, LOCALHOST_URL.size()) == LOCALHOST_URL) {
    endpoint.remove_prefix(LOCALHOST_URL.size());
  }
  else {
    throw std::invalid_argument("LLAMA_SERVER_ENDPOINT_MUST_BE_LOCAL_HTTP");
  }
  if (!endpoint.empty() && endpoint.back() == '/') endpoint.remove_suffix(1);
  std::uint16_t port = 0;
  const auto result = std::from_chars(endpoint.data(), endpoint.data() + endpoint.size(), port);
  if (result.ec != std::errc{} || result.ptr != endpoint.data() + endpoint.size() || port == 0)
    throw std::invalid_argument("LLAMA_SERVER_ENDPOINT_PORT_INVALID");
  return port;
}

struct ChatRequest
{
  std::string body;
  NativeJson json;
  std::string cacheHint;
};

ChatRequest
requestBody(const RoleExecutionContext& ctx, const std::string& model)
{
  const auto& inputs = ctx.activeStep ? ctx.stepInputsBySlot : ctx.inputsByScope;
  if (inputs.size() != 1)
    throw std::invalid_argument("LLAMA_SERVER_REQUIRES_ONE_CHAT_REQUEST");
  const auto tensors = decodeTensorBundleViews(inputs.begin()->second, ctx.workStatistics);
  if (tensors.size() != 1 || tensors.front().name != "chat_request" ||
      tensors.front().elementType != TensorElementType::UInt8 ||
      tensors.front().shape.size() != 1 || tensors.front().payload.empty() ||
      tensors.front().payload.size() > MAX_REQUEST_BYTES) {
    throw std::invalid_argument("LLAMA_SERVER_CHAT_REQUEST_TENSOR_INVALID");
  }
  const auto& bytes = tensors.front().payload;
  std::string body(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  auto parsed = nativeParseJson(body, MAX_CHAT_JSON_DEPTH);
  if (!parsed.is_object() || !parsed.contains("messages") || !parsed["messages"].is_array() ||
      parsed["messages"].empty() ||
      (parsed.contains("stream") && parsed["stream"] != false)) {
    throw std::invalid_argument("LLAMA_SERVER_CHAT_REQUEST_INVALID");
  }
  if (!parsed.contains("model") || parsed["model"] != model)
    throw std::invalid_argument("LLAMA_SERVER_CHAT_MODEL_MISMATCH");
  std::string cacheHint;
  if (parsed.contains(LLAMA_CACHE_HINT_INPUT_FIELD)) {
    const auto& token = parsed.at(LLAMA_CACHE_HINT_INPUT_FIELD);
    if (!token.is_string() || !isLlamaCacheHintToken(token.get_ref<const std::string&>()))
      throw std::invalid_argument("LLAMA_CHAT_CACHE_HINT_INPUT_INVALID");
    cacheHint = token.get<std::string>();
    parsed.erase(LLAMA_CACHE_HINT_INPUT_FIELD);
    body = nativeCanonicalJson(parsed);
  }
  return {std::move(body), std::move(parsed), std::move(cacheHint)};
}

using HttpResponse = http::response<http::string_body>;
using Clock = std::chrono::steady_clock;

class HttpTransportError : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

HttpResponse
exchange(std::uint16_t port, std::string_view path, std::string body,
         const std::string& key, const RoleExecutionContext& ctx, Clock::time_point deadline,
         const std::function<void(std::uint16_t)>& verifyPeer = {})
{
  asio::io_context io;
  beast::tcp_stream stream(io);
  const auto active = [&] {
    if (ctx.executionGuard) ctx.executionGuard();
    if (std::chrono::steady_clock::now() >= deadline)
      throw HttpTransportError("LLAMA_SERVER_HTTP_DEADLINE");
  };
  // The runner thread owns the connection. Cancellation closes it and drains
  // the pending operation before any borrowed message/parser state is released.
  const auto perform = [&] (auto start) {
    active();
    io.restart();
    bool complete = false;
    beast::error_code failure;
    start([&] (beast::error_code error, auto...) {
      failure = error;
      complete = true;
    });
    try {
      while (!complete) {
        io.run_for(std::chrono::milliseconds(20));
        active();
      }
    }
    catch (...) {
      beast::error_code ignored;
      stream.socket().close(ignored);
      io.restart();
      io.run();
      throw;
    }
    if (failure)
      throw HttpTransportError("LLAMA_SERVER_HTTP_TRANSPORT_FAILED: " + failure.message());
  };

  perform([&] (auto done) {
    stream.async_connect(tcp::endpoint(asio::ip::address_v4::loopback(), port), done);
  });
  if (verifyPeer)
    verifyPeer(stream.socket().local_endpoint().port());
  http::request<http::string_body> request(http::verb::post, std::string(path), 11);
  request.set(http::field::host, "127.0.0.1:" + std::to_string(port));
  request.set(http::field::content_type, "application/json");
  if (!key.empty())
    request.set(http::field::authorization, "Bearer " + key);
  request.keep_alive(false);
  request.body() = std::move(body);
  request.prepare_payload();
  perform([&] (auto done) { http::async_write(stream, request, done); });

  beast::flat_buffer buffer(64U << 10);
  http::response_parser<http::string_body> parser;
  parser.body_limit(MAX_RESPONSE_BYTES);
  perform([&] (auto done) { http::async_read(stream, buffer, parser, done); });
  return parser.release();
}

std::string
finishChat(HttpResponse response)
{
  if (response.result() != http::status::ok)
    throw std::runtime_error("LLAMA_SERVER_HTTP_STATUS: " + std::to_string(response.result_int()));
  NativeJson parsed;
  try {
    parsed = nativeParseJson(response.body(), MAX_CHAT_JSON_DEPTH);
  }
  catch (const std::invalid_argument&) {
    throw std::runtime_error("LLAMA_SERVER_CHAT_RESPONSE_INVALID");
  }
  if (!parsed.is_object() || parsed.contains("error") || !parsed.contains("choices") ||
      !parsed["choices"].is_array() || parsed["choices"].empty()) {
    throw std::runtime_error("LLAMA_SERVER_CHAT_RESPONSE_INVALID");
  }
  for (const auto& choice : parsed["choices"]) {
    if (!choice.is_object() || !choice.contains("message") || !choice["message"].is_object() ||
        !choice["message"].contains("content") || !choice["message"]["content"].is_string()) {
      throw std::runtime_error("LLAMA_SERVER_CHAT_RESPONSE_INVALID");
    }
  }
  return std::move(response.body());
}

} // namespace

class LlamaChatResponseCache
{
public:
  LlamaChatResponseCache(std::size_t capacityBytes,
                         const std::vector<std::vector<std::string>>& groups)
    : m_capacityBytes(capacityBytes)
    , m_key(groups)
  {
    if (capacityBytes == 0 || capacityBytes > (32U << 20))
      throw std::invalid_argument("LLAMA_CHAT_CACHE_CONFIG_INVALID");
  }

  std::string
  key(const std::string& scope, NativeJson& request) const
  {
    if (!m_key.normalize(request))
      return {};
    return nativePlanningDigest(nativeCanonicalJson(NativeJson::array({scope, request})));
  }

  bool
  containsHint(const NativeJson& scope, std::string_view fingerprint) const
  {
    const auto key = bindHint(scope, fingerprint);
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::any_of(m_entries.begin(), m_entries.end(),
      [&] (const auto& entry) {
        return entry.key.size() == 2 * key.size() &&
               entry.key.compare(key.size(), key.size(), key) == 0;
      });
  }

  std::optional<std::string>
  find(const std::string& key)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto entry = std::find_if(m_entries.begin(), m_entries.end(),
      [&] (const auto& value) { return value.key.compare(0, key.size(), key) == 0; });
    if (entry == m_entries.end())
      return std::nullopt;
    m_entries.splice(m_entries.begin(), m_entries, entry);
    return entry->response;
  }

  void
  insert(const std::string& key, const std::string& response,
         const NativeJson& scope, std::string_view fingerprint)
  {
    const auto hintKey = scope.empty() || fingerprint.empty() ? std::string{} :
                         bindHint(scope, fingerprint);
    const auto bytes = sizeof(Entry) + key.size() + response.size() + hintKey.size();
    if (bytes > m_capacityBytes)
      return;
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto existing = std::find_if(m_entries.begin(), m_entries.end(),
      [&] (const auto& value) { return value.key.compare(0, key.size(), key) == 0; });
    if (existing != m_entries.end()) {
      m_entries.splice(m_entries.begin(), m_entries, existing);
      return;
    }
    while (bytes > m_capacityBytes - m_bytes || m_entries.size() == 1024) {
      m_bytes -= m_entries.back().bytes;
      m_entries.pop_back();
    }
    m_entries.push_front({key + hintKey, response, bytes});
    m_bytes += bytes;
  }

private:
  static std::string
  bindHint(const NativeJson& scope, std::string_view fingerprint)
  {
    return nativePlanningDigest(nativeCanonicalJson(NativeJson::array({scope, fingerprint})));
  }

  struct Entry
  {
    // One fixed-length response digest followed by an optional fixed-length hint digest.
    std::string key;
    std::string response;
    std::size_t bytes;
  };

  const std::size_t m_capacityBytes;
  LlamaChatCacheKey m_key;
  mutable std::mutex m_mutex;
  std::list<Entry> m_entries;
  std::size_t m_bytes = 0;
};

std::shared_ptr<LlamaChatResponseCache>
makeLlamaChatResponseCache(std::size_t capacityBytes,
                           const std::vector<std::vector<std::string>>& equivalentPrompts)
{
  return std::make_shared<LlamaChatResponseCache>(capacityBytes, equivalentPrompts);
}

bool
hasLlamaChatCacheHint(const LlamaChatResponseCache& cache, const NativeJson& scope,
                      std::string_view fingerprint)
{
  return cache.containsHint(scope, fingerprint);
}

// The admitted role owns this child. Its credentials and process are never
// shared with another independently configured endpoint.
class ManagedLlamaSidecar
{
public:
  ManagedLlamaSidecar(std::string executable, std::string path, std::string model, std::uint16_t port,
                    std::shared_ptr<const void> materials, std::string context = {},
                    std::shared_ptr<LlamaChatResponseCache> cache = {}, std::string cacheScope = {},
                    NativeJson hintScope = {})
    : m_executable(std::move(executable))
    , m_path(std::move(path))
    , m_model(std::move(model))
    , m_port(port)
    , m_materials(std::move(materials))
    , m_context(std::move(context))
    , m_cache(std::move(cache))
    , m_cacheScope(std::move(cacheScope))
    , m_hintScope(std::move(hintScope))
  {
    if (!std::filesystem::path(m_executable).is_absolute() ||
        !std::filesystem::is_regular_file(m_executable) ||
        !std::filesystem::path(m_path).is_absolute() || !std::filesystem::is_regular_file(m_path)) {
      throw std::invalid_argument("LLAMA_SERVER_MANAGED_MATERIAL_INVALID");
    }
  }

  ~ManagedLlamaSidecar() { stop(); }

  void
  prepare(const std::function<void()>& requireActive)
  {
    RoleExecutionContext ctx;
    ctx.executionGuard = requireActive;
    start(ctx);
  }

  std::string
  chat(ChatRequest request, const RoleExecutionContext& ctx)
  {
    if (!m_cache)
      return requestCompletion(std::move(request.body), ctx);
    if (ctx.executionGuard) ctx.executionGuard();
    const auto key = m_cache->key(m_cacheScope, request.json);
    if (!key.empty()) {
      if (auto cached = m_cache->find(key)) {
        if (ctx.executionGuard) ctx.executionGuard();
        logRuntimeInfo("NDNSF_DI_LLAMA_CACHE status=hit requestId=" + ctx.requestId);
        return std::move(*cached);
      }
    }
    auto response = requestCompletion(std::move(request.body), ctx);
    if (ctx.executionGuard) ctx.executionGuard();
    if (!key.empty())
      m_cache->insert(key, response, m_hintScope, request.cacheHint);
    logRuntimeInfo("NDNSF_DI_LLAMA_CACHE status=miss requestId=" + ctx.requestId);
    return response;
  }

private:
  std::string
  requestCompletion(std::string input, const RoleExecutionContext& ctx)
  {
    using namespace std::chrono_literals;
    const auto deadline = Clock::now() + 60s;
    std::unique_lock<std::timed_mutex> lock(m_mutex, std::defer_lock);
    while (!lock.try_lock_for(20ms)) {
      if (ctx.executionGuard) ctx.executionGuard();
      if (Clock::now() >= deadline)
        throw std::runtime_error("LLAMA_SERVER_MANAGED_QUEUE_DEADLINE");
    }
    try {
      if (ctx.executionGuard) ctx.executionGuard();
      if (m_pid == -1 && m_context.empty()) start(ctx);
      requireRunning();
      auto response = exchange(m_port, "/v1/chat/completions", std::move(input), m_key, ctx,
                               deadline, peerVerifier(ctx));
      return finishChat(std::move(response));
    }
    catch (...) {
      stop();
      throw;
    }
  }

private:
  void
  start(const RoleExecutionContext& ctx)
  {
    if (ctx.executionGuard) ctx.executionGuard();
    asio::io_context io;
    tcp::acceptor reservation(io);
    beast::error_code error;
    reservation.open(tcp::v4(), error);
    if (!error)
      reservation.set_option(tcp::acceptor::reuse_address(true), error);
    if (!error)
      reservation.bind(tcp::endpoint(asio::ip::address_v4::loopback(), m_port), error);
    if (!error)
      reservation.listen(1, error);
    if (error)
      throw std::runtime_error("LLAMA_SERVER_MANAGED_PORT_UNAVAILABLE");
    m_port = reservation.local_endpoint().port();
    reservation.close();

    std::array<unsigned char, 32> random{};
    if (RAND_bytes(random.data(), random.size()) != 1)
      throw std::runtime_error("LLAMA_SERVER_MANAGED_CREDENTIAL_FAILED");
    static constexpr std::string_view DIGITS = "0123456789abcdef";
    m_key.clear();
    for (const auto byte : random) {
      m_key += DIGITS[byte >> 4];
      m_key += DIGITS[byte & 0xf];
    }
    std::vector<std::string> environment{"LLAMA_API_KEY=" + m_key};
    // The deployment owner audits every member of the Provider process group.
    for (const auto* variable : {"PATH", "LD_LIBRARY_PATH", "LANG",
         "NDNSF_DEPLOYMENT_ACTOR_ID", "NDNSF_DEPLOYMENT_BOOT_ID",
         "NDNSF_DEPLOYMENT_CONFIG_SHA256"}) {
      if (const auto* value = std::getenv(variable))
        environment.emplace_back(std::string(variable) + '=' + value);
    }
    std::vector<std::string> arguments{m_executable, "-m", m_path, "--alias", m_model,
      "--host", "127.0.0.1", "--port", std::to_string(m_port), "--n-gpu-layers", "0"};
    if (!m_context.empty()) {
      arguments.insert(arguments.end(), {"--ctx-size", m_context, "--threads", "1",
                                         "--threads-batch", "1", "--parallel", "1"});
    }
    std::vector<char*> argv, envp;
    for (auto& arg : arguments) argv.push_back(arg.data());
    for (auto& value : environment) envp.push_back(value.data());
    argv.push_back(nullptr);
    envp.push_back(nullptr);
    pid_t child = -1;
    if (posix_spawn(&child, m_executable.c_str(), nullptr, nullptr, argv.data(), envp.data()) != 0)
      throw std::runtime_error("LLAMA_SERVER_MANAGED_SPAWN_FAILED");
    m_pid = child;

    using namespace std::chrono_literals;
    const auto deadline = Clock::now() + 15s;
    constexpr auto probe = R"({"content":""})";
    while (Clock::now() < deadline) {
      requireRunning();
      if (ctx.executionGuard) ctx.executionGuard();
      try {
        const auto authorized = exchange(m_port, "/tokenize", probe, m_key, ctx,
                                         std::min(deadline, Clock::now() + 500ms), peerVerifier(ctx));
        if (authorized.result() == http::status::ok) {
          const auto probeResult = nativeParseJson(authorized.body(), MAX_CHAT_JSON_DEPTH);
          if (!probeResult.is_object() || !probeResult.contains("tokens") ||
              !probeResult["tokens"].is_array())
            throw std::runtime_error("LLAMA_SERVER_MANAGED_TOKENIZER_PROBE_INVALID");
          const auto publicResponse = exchange(m_port, "/tokenize", probe, {}, ctx,
                                               std::min(deadline, Clock::now() + 500ms),
                                               peerVerifier(ctx));
          if (publicResponse.result() != http::status::unauthorized)
            throw std::runtime_error("LLAMA_SERVER_MANAGED_CREDENTIAL_NOT_REQUIRED");
          requireRunning();
          return;
        }
        if (authorized.result() != http::status::service_unavailable)
          throw std::runtime_error("LLAMA_SERVER_MANAGED_ENDPOINT_REJECTED");
      }
      catch (const HttpTransportError&) {
        // The owned child can still be starting or loading its model.
      }
      std::this_thread::sleep_for(50ms);
    }
    throw std::runtime_error("LLAMA_SERVER_MANAGED_START_DEADLINE");
  }

  // TCP loopback has no peer-credential socket option. Identify the accepted
  // socket by both ends and require its inode in the owned child's fd table
  // before sending either the credential or the prompt.
  std::function<void(std::uint16_t)>
  peerVerifier(const RoleExecutionContext& ctx)
  {
    return [this, &ctx] (std::uint16_t clientPort) {
      using namespace std::chrono_literals;
      const auto deadline = Clock::now() + 250ms;
      const auto loopback = [] (std::uint16_t port) {
        std::ostringstream endpoint;
        endpoint << "0100007F:" << std::uppercase << std::hex << std::setw(4)
                 << std::setfill('0') << port;
        return endpoint.str();
      };
      const auto server = loopback(m_port);
      const auto client = loopback(clientPort);
      const auto proc = std::filesystem::path("/proc") / std::to_string(m_pid);
      while (Clock::now() < deadline) {
        requireRunning();
        if (ctx.executionGuard) ctx.executionGuard();
        std::ifstream sockets(proc / "net/tcp");
        if (!sockets)
          throw std::runtime_error("LLAMA_SERVER_MANAGED_PEER_INSPECTION_FAILED");
        std::string line;
        while (std::getline(sockets, line)) {
          std::istringstream row(line);
          std::string slot, local, remote, state, queues, timer, retransmit, uid, timeout, inode;
          row >> slot >> local >> remote >> state >> queues >> timer >> retransmit >> uid >>
            timeout >> inode;
          if (local != server || remote != client || state != "01" || inode.empty() || inode == "0")
            continue;
          std::error_code error;
          for (const auto& fd : std::filesystem::directory_iterator(proc / "fd", error)) {
            if (std::filesystem::read_symlink(fd.path(), error) == "socket:[" + inode + "]")
              return;
          }
          throw std::runtime_error("LLAMA_SERVER_MANAGED_PEER_NOT_OWNED");
        }
        std::this_thread::sleep_for(10ms);
      }
      throw std::runtime_error("LLAMA_SERVER_MANAGED_PEER_NOT_OWNED");
    };
  }

  bool
  exited() noexcept
  {
    if (m_pid < 0) return true;
    int status = 0;
    const auto result = waitpid(m_pid, &status, WNOHANG);
    if (result == m_pid || (result < 0 && errno == ECHILD)) {
      m_pid = -1;
      return true;
    }
    return false;
  }

  void
  requireRunning()
  {
    if (exited())
      throw std::runtime_error("LLAMA_SERVER_MANAGED_CHILD_EXITED");
  }

  void
  stop() noexcept
  {
    if (exited()) return;
    using namespace std::chrono_literals;
    kill(m_pid, SIGTERM);
    const auto deadline = Clock::now() + 2s;
    while (!exited() && Clock::now() < deadline)
      std::this_thread::sleep_for(10ms);
    if (m_pid >= 0) {
      kill(m_pid, SIGKILL);
      int status = 0;
      while (waitpid(m_pid, &status, 0) < 0 && errno == EINTR) {}
      m_pid = -1;
    }
  }

  const std::string m_executable;
  const std::string m_path;
  const std::string m_model;
  std::uint16_t m_port;
  const std::shared_ptr<const void> m_materials;
  const std::string m_context;
  const std::shared_ptr<LlamaChatResponseCache> m_cache;
  const std::string m_cacheScope;
  const NativeJson m_hintScope;
  pid_t m_pid = -1;
  std::string m_key;
  std::timed_mutex m_mutex;
};

void
prepareLlamaServerSidecar(NativeModelRunnerSpec& spec, const std::function<void()>& requireActive,
                         std::shared_ptr<LlamaChatResponseCache> cache, std::string cacheScope,
                         NativeJson hintScope)
{
  if (spec.backend != GGUF_CHAT_CPU_BACKEND || !spec.ggufPipelineMaterials || spec.path.empty())
    throw std::invalid_argument("DI_GGUF_CHAT_MATERIAL_REQUIRED");
  auto sidecar = std::make_shared<ManagedLlamaSidecar>(spec.metadata.at("chatExecutable"),
    spec.path, spec.metadata.at("chatModel"), 0,
    spec.lifetime ? spec.lifetime : spec.ggufPipelineMaterials,
    spec.metadata.at("chatContextTokens"), std::move(cache), std::move(cacheScope),
    std::move(hintScope));
  sidecar->prepare(requireActive);
  spec.preparedLlamaSidecar = std::move(sidecar);
}

std::shared_ptr<NativeModelRunner>
makeLlamaServerRunner(const NativeModelRunnerSpec& spec)
{
  const bool admitted = spec.backend == GGUF_CHAT_CPU_BACKEND && spec.preparedLlamaSidecar;
  if (spec.kind != "llama-server" || (!admitted && spec.backend != "llama-server"))
    throw std::invalid_argument("LLAMA_SERVER_REQUIRES_A_SIDECAR");
  const auto port = admitted ? 0 : sidecarPort(spec.metadata.at("chatEndpoint"));
  const auto& model = spec.metadata.at("chatModel");
  if (model.empty())
    throw std::invalid_argument("LLAMA_SERVER_CHAT_MODEL_REQUIRED");
  auto evidence = executionEvidenceFromRunnerSpec(
    spec, RunnerKind::LlamaServer, "llama-server-http-v1",
    admitted ? "cpu" : "sidecar", admitted ? "0" : "");
  auto managed = spec.preparedLlamaSidecar;
  if (admitted) {
    evidence.loadCompleted = true;
    evidence.warmupDeferredDependencyInput = true;
  }
  else if (!spec.path.empty()) {
    managed = std::make_shared<ManagedLlamaSidecar>(spec.metadata.at("chatExecutable"),
                                                   spec.path, model, port, spec.lifetime);
  }
  return makeNativeModelRunner([port, model, managed = std::move(managed)] (
                                  const RoleExecutionContext& ctx) {
    auto request = requestBody(ctx, model);
    const auto response = managed ? managed->chat(std::move(request), ctx) :
      finishChat(exchange(port, "/v1/chat/completions", std::move(request.body), {}, ctx,
                          Clock::now() + std::chrono::seconds(60)));
    const NamedTensor tensor{"chat_response", TensorElementType::UInt8,
      {static_cast<std::int64_t>(response.size())}, {response.begin(), response.end()}};
    auto payload = encodeTensorBundle({tensor}, ctx.workStatistics);
    const auto size = payload.size();
    return std::map<std::string, TensorBundle>{
      {"final-response", TensorBundle{"final-response", std::move(payload), 1, size}}};
  }, std::move(evidence));
}

} // namespace ndnsf::di
