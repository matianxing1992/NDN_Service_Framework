#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "tests/fixtures/test-resource-paths.hpp"

#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/test/unit_test.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

namespace ndnsf::di::tests {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace fs = std::filesystem;
using asio::ip::tcp;

const std::string REQUEST =
  R"({"model":"toy","messages":[{"role":"user","content":"toy"}],"max_tokens":3})";
const std::string RESPONSE = R"({"choices":[{"message":{"role":"assistant","content":"done"}}]})";

class ChatSidecar
{
public:
  ChatSidecar(http::status status, std::string body, bool respond = true)
    : m_acceptor(m_io, tcp::endpoint(asio::ip::address_v4::loopback(), 0))
    , m_socket(m_io)
    , m_port(m_acceptor.local_endpoint().port())
    , m_response(status, 11)
  {
    m_response.body() = std::move(body);
    m_response.prepare_payload();
    m_acceptor.async_accept(m_socket, [this, respond] (beast::error_code error) {
      if (error) return;
      http::async_read(m_socket, m_buffer, request, [this, respond] (beast::error_code err, auto) {
        if (err) return;
        received.store(true);
        if (respond) {
          http::async_write(m_socket, m_response, [] (beast::error_code, auto) {});
        }
        else {
          m_socket.async_read_some(asio::buffer(m_closeProbe), [this] (auto error, auto) {
            peerClosed = error == asio::error::eof;
          });
        }
      });
    });
    m_thread = std::thread([this] {
      m_io.run_for(std::chrono::seconds(3));
      beast::error_code ignored;
      m_socket.close(ignored);
      m_acceptor.close(ignored);
    });
  }

  ~ChatSidecar()
  {
    finish();
  }

  std::string
  endpoint() const
  {
    return "http://127.0.0.1:" + std::to_string(m_port);
  }

  void
  finish()
  {
    if (m_thread.joinable()) m_thread.join();
  }

  http::request<http::string_body> request;
  std::atomic<bool> received{false};
  bool peerClosed = false;

private:
  asio::io_context m_io;
  tcp::acceptor m_acceptor;
  tcp::socket m_socket;
  std::uint16_t m_port;
  beast::flat_buffer m_buffer;
  std::array<char, 1> m_closeProbe{};
  http::response<http::string_body> m_response;
  std::thread m_thread;
};

class ManagedChatFixture
{
public:
  ManagedChatFixture()
  {
    auto path = (fs::temp_directory_path() / "di-llama-managed-XXXXXX").string();
    BOOST_REQUIRE(::mkdtemp(path.data()) != nullptr);
    m_root = std::move(path);
    fs::copy_file(ndnsf::test::testFixturePath("llama-server/managed-chat.py"), file("sidecar"));
    fs::permissions(file("sidecar"), fs::perms::owner_exec, fs::perm_options::add);
    std::ofstream(file("model.toy")) << "known toy answer";
  }

  ~ManagedChatFixture()
  {
    std::error_code error;
    fs::remove_all(m_root, error);
  }

  fs::path
  file(const std::string& name) const
  {
    return m_root / name;
  }

private:
  fs::path m_root;
};

NativeModelRunnerSpec
runnerSpec(const std::string& endpoint)
{
  NativeModelRunnerSpec config;
  config.kind = config.backend = "llama-server";
  config.role = "Chat";
  config.metadata = {{"chatEndpoint", endpoint}, {"chatModel", "toy"},
    {"evidence.providerName", "/Provider"},
    {"evidence.providerBootId", "boot"}, {"evidence.modelDigest", "model"},
    {"evidence.planDigest", "plan"}, {"evidence.artifactDigest", "artifact"},
    {"evidence.createdAtMs", "1"}};
  return config;
}

RoleExecutionContext
chatInput(const std::string& body)
{
  const NamedTensor tensor{"chat_request", TensorElementType::UInt8,
    {static_cast<std::int64_t>(body.size())}, {body.begin(), body.end()}};
  RoleExecutionContext ctx;
  ctx.inputsByScope.emplace("chat", makeEncodedTensorBundle("chat", {tensor}));
  return ctx;
}

} // namespace

BOOST_AUTO_TEST_SUITE(NativeLlamaServerRunner)

BOOST_AUTO_TEST_CASE(RegisteredRunnerReturnsOneCompleteChat)
{
  ChatSidecar sidecar(http::status::ok, RESPONSE);
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  const auto runner = factory.create(runnerSpec(sidecar.endpoint()));
  const auto outputs = runner->run(chatInput(REQUEST));
  sidecar.finish();

  BOOST_CHECK(sidecar.received);
  BOOST_CHECK(sidecar.request.method() == http::verb::post);
  BOOST_CHECK(sidecar.request.target() == "/v1/chat/completions");
  BOOST_CHECK_EQUAL(sidecar.request.body(), REQUEST);
  BOOST_REQUIRE_EQUAL(outputs.size(), 1U);
  const auto tensors = decodeTensorBundle(outputs.at("final-response").payload);
  BOOST_REQUIRE_EQUAL(tensors.size(), 1U);
  BOOST_CHECK_EQUAL(tensors.front().name, "chat_response");
  BOOST_CHECK(tensors.front().elementType == TensorElementType::UInt8);
  BOOST_CHECK_EQUAL(std::string(tensors.front().payload.begin(), tensors.front().payload.end()),
                    RESPONSE);
}

BOOST_AUTO_TEST_CASE(RejectsStreamingAndFailedHttpResponses)
{
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  BOOST_CHECK_THROW(factory.create(runnerSpec("http://127.0.0.1:8080/redirect")),
                    std::invalid_argument);

  ChatSidecar sidecar(http::status::bad_request, R"({"error":"toy"})");
  const auto runner = factory.create(runnerSpec(sidecar.endpoint()));
  BOOST_CHECK_EXCEPTION(
    runner->run(chatInput(R"({"messages":[{"role":"user","content":"toy"}],"stream":true})")),
    std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "LLAMA_SERVER_CHAT_REQUEST_INVALID";
    });
  BOOST_CHECK_EXCEPTION(
    runner->run(chatInput(R"({"model":"other","messages":[{"role":"user","content":"toy"}]})")),
    std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "LLAMA_SERVER_CHAT_MODEL_MISMATCH";
    });
  BOOST_CHECK(!sidecar.received);
  BOOST_CHECK_EXCEPTION(runner->run(chatInput(REQUEST)), std::runtime_error,
    [] (const auto& error) { return std::string(error.what()) == "LLAMA_SERVER_HTTP_STATUS: 400"; });
  sidecar.finish();
  BOOST_CHECK(sidecar.received);
}

BOOST_AUTO_TEST_CASE(CancelsAnActiveResponseRead)
{
  ChatSidecar sidecar(http::status::ok, RESPONSE, false);
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  const auto runner = factory.create(runnerSpec(sidecar.endpoint()));
  auto ctx = chatInput(REQUEST);
  ctx.executionGuard = [&] {
    if (sidecar.received) throw std::runtime_error("cancelled by role owner");
  };
  BOOST_CHECK_EXCEPTION(runner->run(ctx), std::runtime_error,
    [] (const auto& error) { return std::string(error.what()) == "cancelled by role owner"; });
  sidecar.finish();
  BOOST_CHECK(sidecar.received);
  BOOST_CHECK(sidecar.peerClosed);
}

BOOST_AUTO_TEST_CASE(RejectsHttpSuccessWithoutACompleteChat)
{
  ChatSidecar sidecar(http::status::ok, R"({"choices":[{}]})");
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  const auto runner = factory.create(runnerSpec(sidecar.endpoint()));
  BOOST_CHECK_EXCEPTION(runner->run(chatInput(REQUEST)), std::runtime_error,
    [] (const auto& error) {
      return std::string(error.what()) == "LLAMA_SERVER_CHAT_RESPONSE_INVALID";
    });
  sidecar.finish();
  BOOST_CHECK(sidecar.received);
}

BOOST_AUTO_TEST_CASE(OwnsManagedChildAndRejoinsItAcrossTwoChatRequests)
{
  ManagedChatFixture fixture;
  asio::io_context io;
  tcp::acceptor port(io, tcp::endpoint(asio::ip::address_v4::loopback(), 0));
  auto spec = runnerSpec("http://127.0.0.1:" + std::to_string(port.local_endpoint().port()));
  port.close();
  spec.path = fixture.file("model.toy").string();
  spec.metadata["chatExecutable"] = fixture.file("sidecar").string();
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  auto runner = factory.create(spec);
  BOOST_CHECK_THROW(runner->run(chatInput("{}")), std::invalid_argument);
  BOOST_CHECK(!fs::exists(fixture.file("model.pid")));
  int firstPid = 0;
  for (int turn = 0; turn < 2; ++turn) {
    const auto outputs = runner->run(chatInput(REQUEST));
    const auto tensors = decodeTensorBundle(outputs.at("final-response").payload);
    BOOST_REQUIRE_EQUAL(tensors.size(), 1U);
    const std::string body(tensors.front().payload.begin(), tensors.front().payload.end());
    BOOST_CHECK_NE(body.find("known toy answer"), std::string::npos);
    int currentPid = 0;
    BOOST_REQUIRE(static_cast<bool>(std::ifstream(fixture.file("model.pid")) >> currentPid));
    BOOST_REQUIRE_GT(currentPid, 0);
    if (turn == 0) firstPid = currentPid;
    BOOST_CHECK_EQUAL(currentPid, firstPid);
  }
  std::ifstream requestLog(fixture.file("model.requests"));
  const std::string requests((std::istreambuf_iterator<char>(requestLog)), {});
  BOOST_CHECK_EQUAL(requests, "toy\ntoy\n");
  runner.reset();
  BOOST_CHECK(!fs::exists(fs::path("/proc") / std::to_string(firstPid)));
}

BOOST_AUTO_TEST_CASE(OccupiedManagedEndpointNeverReceivesAPrompt)
{
  ManagedChatFixture fixture;
  ChatSidecar occupied(http::status::ok, RESPONSE);
  auto spec = runnerSpec(occupied.endpoint());
  spec.path = fixture.file("model.toy").string();
  spec.metadata["chatExecutable"] = fixture.file("sidecar").string();
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  const auto runner = factory.create(spec);
  BOOST_CHECK_EXCEPTION(runner->run(chatInput(REQUEST)), std::runtime_error,
    [] (const auto& error) {
      return std::string(error.what()) == "LLAMA_SERVER_MANAGED_PORT_UNAVAILABLE";
    });
  BOOST_CHECK(!occupied.received);
  BOOST_CHECK(!fs::exists(fixture.file("model.pid")));
}

BOOST_AUTO_TEST_CASE(ManagedCancellationReapsChildBeforeReturning)
{
  ManagedChatFixture fixture;
  asio::io_context io;
  tcp::acceptor port(io, tcp::endpoint(asio::ip::address_v4::loopback(), 0));
  auto spec = runnerSpec("http://127.0.0.1:" + std::to_string(port.local_endpoint().port()));
  port.close();
  spec.path = fixture.file("model.toy").string();
  spec.metadata["chatExecutable"] = fixture.file("sidecar").string();
  RegistryNativeModelRunnerFactory factory;
  registerMaintainedNativeProviderBackends(factory, nullptr);
  factory.freeze();
  const auto runner = factory.create(spec);
  auto ctx = chatInput(
    R"({"model":"toy","messages":[{"role":"user","content":"hold response"}]})");
  ctx.executionGuard = [&] {
    if (fs::exists(fixture.file("model.requests")))
      throw std::runtime_error("cancelled after prompt delivery");
  };
  BOOST_CHECK_EXCEPTION(runner->run(ctx), std::runtime_error,
    [] (const auto& error) {
      return std::string(error.what()) == "cancelled after prompt delivery";
    });
  int pid = 0;
  BOOST_REQUIRE(static_cast<bool>(std::ifstream(fixture.file("model.pid")) >> pid));
  BOOST_REQUIRE_GT(pid, 0);
  BOOST_CHECK(!fs::exists(fs::path("/proc") / std::to_string(pid)));
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::tests
