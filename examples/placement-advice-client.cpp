#include "NDNSF-DistributedInference/cpp/ndnsf-di/placement-advice.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace ndnsf::di;
using namespace std::chrono;
using Clock = steady_clock;
namespace http = boost::beast::http;
namespace asio = boost::asio;
using Tcp = asio::ip::tcp;

constexpr char HOST[] = "amr-link.open-design.ai";
constexpr char PROMPT[] =
  "Select the minimum total generation latency. Reply only as JSON {\"choice\":\"id\"} "
  "with one supplied id. Roles [node,first layer,layer count,parallel degree]. "
  "Links [from,to,bytes,RTT us,Mbps]. Timing [[setup ms,prefill ms,ms per decode]]. "
  "Link metrics, timings and token counts are bucketed as 1+ceil(log2(x)), 0 if absent.";

void
require(bool ok)
{
  if (!ok) throw std::runtime_error("invalid placement transport");
}

struct Fd
{
  int value;
  explicit Fd(int fd) : value(fd) { require(fd >= 0); }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  ~Fd() { close(value); }
};

NativeJson
reply(const std::string& status, unsigned code = 0)
{
  return {{"status", status}, {"http", code}};
}

NativeJson
post(const NativeJson& table, const std::string& key)
{
  asio::io_context io;
  asio::ssl::context tls(asio::ssl::context::tls_client);
  tls.set_default_verify_paths();
  tls.set_verify_mode(asio::ssl::verify_peer);
  asio::ssl::stream<Tcp::socket> socket(io, tls);
  require(SSL_set_tlsext_host_name(socket.native_handle(), HOST) == 1 &&
          SSL_set1_host(socket.native_handle(), HOST) == 1);
  Tcp::resolver resolver(io);
  asio::connect(socket.next_layer(), resolver.resolve(HOST, "443"));
  socket.handshake(asio::ssl::stream_base::client);
  http::request<http::string_body> request{http::verb::post, "/v1/responses", 11};
  request.set(http::field::host, HOST);
  request.set(http::field::authorization, "Bearer " + key);
  request.set(http::field::content_type, "application/json");
  request.set(http::field::accept, "text/event-stream");
  request.body() = NativeJson{{"model", "deepseek-v4.1-flash"}, {"store", false},
    {"stream", true}, {"max_output_tokens", 128}, {"reasoning", {{"effort", "none"}}},
    {"input", std::string(PROMPT) + "\n" + nativeCanonicalJson(table)}}.dump();
  request.prepare_payload();
  http::write(socket, request);
  boost::beast::flat_buffer buffer(81920);
  http::response_parser<http::string_body> parser;
  parser.header_limit(16384);
  parser.body_limit(65536);
  http::read_header(socket, buffer, parser);
  const auto code = parser.get().result_int();
  if (code != 200)
    return reply("HTTP", code);
  if (parser.get()[http::field::content_type].find("text/event-stream") != 0)
    return reply("INVALID", code);
  http::read(socket, buffer, parser);
  auto rejection = reply("INVALID", code);
  try {
    const auto result = parseAdviceResponse(table, parser.get().body(), &rejection);
    return {{"status", result.status}, {"http", code}, {"usage", result.usage},
            {"choice", result.choice.value()}};
  }
  catch (...) {
    return rejection;
  }
}

/** One owner-only append log for compatibility, shadow and online calls.
 * The reservation is durable before DNS. A crash never refunds a call. */
bool
reserve(int fd, char kind)
{
  require(flock(fd, LOCK_EX | LOCK_NB) == 0);
  char history[9]{};
  const auto n = pread(fd, history, sizeof(history), 0);
  require(n >= 0);
  const auto count = std::count(history, history + n, kind);
  const bool allowed = n < 7 && std::find(history, history + n, '!') == history + n &&
    count < (kind == 'C' ? 1 : kind == 'S' ? 2 : 4);
  if (allowed)
    require(write(fd, &kind, 1) == 1 && fsync(fd) == 0);
  require(flock(fd, LOCK_UN) == 0);
  return allowed;
}

/** One short-lived native child bounds even a blocking resolver. No exec,
 * detached threads, inherited key environment or unbounded response stream. */
NativeJson
ask(const NativeJson& table, const std::string& key, int ledger, char kind, int peer)
{
  validateAdviceTable(table);
  if (key.empty()) return reply("UNAVAILABLE");
  int descriptors[2];
  require(pipe2(descriptors, O_CLOEXEC) == 0);
  Fd reader(descriptors[0]);
  Fd writer(descriptors[1]);
  if (!reserve(ledger, kind)) return reply("BUDGET");
  const auto start = Clock::now();
  const auto owner = getpid();
  const auto pid = fork();
  require(pid >= 0);
  if (pid == 0) {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != owner) _exit(1);
    close(reader.value);
    if (peer >= 0) close(peer);
    close(ledger);
    try {
      const auto response = post(table, key).dump();
      if (response.size() < 1024 && write(writer.value, response.data(), response.size()) ==
          static_cast<ssize_t>(response.size())) _exit(0);
    }
    catch (...) {}
    _exit(1);
  }
  close(writer.value);
  writer.value = -1;
  const auto deadline = start + milliseconds(peer < 0 ? 15000 : 1500);
  pollfd fds[]{{reader.value, POLLIN, 0}, {peer, POLLIN, 0}};
  int ready;
  do {
    const auto left = duration_cast<milliseconds>(deadline - Clock::now()).count();
    ready = poll(fds, 2, static_cast<int>(std::max<long>(0, left)));
  } while (ready < 0 && errno == EINTR && Clock::now() < deadline);
  const bool timeout = ready <= 0 || fds[1].revents != 0 || Clock::now() >= deadline;
  if (timeout) kill(pid, SIGKILL);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) require(errno == EINTR);
  auto result = reply(timeout ? "TIMEOUT" : "TRANSPORT");
  if (!timeout && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    std::array<char, 1024> data{};
    const auto length = read(reader.value, data.data(), data.size());
    require(length > 0);
    result = nativeParseJson(std::string(data.data(), length), 5);
  }
  const auto code = result.at("http").get<unsigned>();
  if (code == 401 || code == 403 || code == 429)
    require(write(ledger, "!", 1) == 1 && fsync(ledger) == 0);
  result["elapsed_ms"] = duration_cast<milliseconds>(Clock::now() - start).count();
  return result;
}

void
readBytes(int fd, void* out, size_t size)
{
  require(recv(fd, out, size, MSG_WAITALL) == static_cast<ssize_t>(size));
}

std::string
receive(int fd)
{
  uint32_t length = 0;
  readBytes(fd, &length, sizeof(length));
  require(ntohl(length) > 0 && ntohl(length) <= 16384);
  std::string result(ntohl(length), '\0');
  readBytes(fd, result.data(), result.size());
  return result;
}

void
writeFrame(int fd, const std::string& wire)
{
  const auto length = htonl(static_cast<uint32_t>(wire.size()));
  require(send(fd, &length, sizeof(length), MSG_NOSIGNAL) == sizeof(length));
  require(send(fd, wire.data(), wire.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(wire.size()));
}

bool
authorized(int fd, const std::string& proof)
{
  ucred peer{};
  socklen_t size = sizeof(peer);
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 ||
      peer.uid != 0 || peer.pid <= 1)
    return false;
  Fd file(open(proof.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  struct stat info{};
  require(fstat(file.value, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == 0 &&
          (info.st_mode & 0777) == 0444);
  char data[256];
  const auto count = read(file.value, data, sizeof(data));
  require(count > 0 && count < static_cast<ssize_t>(sizeof(data)));
  const auto identity = nativeParseJson(std::string(data, count), 3);
  if (identity.at("pid") != peer.pid) return false;
  std::ifstream statFile("/proc/" + std::to_string(peer.pid) + "/stat");
  std::string line;
  require(bool(std::getline(statFile, line)) && line.rfind(')') != std::string::npos);
  std::istringstream fields(line.substr(line.rfind(')') + 1));
  std::string token;
  for (int i = 0; i < 20; ++i)
    require(bool(fields >> token));
  return identity.at("start") == std::stoull(token) && receive(fd) == identity.at("boot");
}

void
serve(const std::string& config, const std::string& key, int ledger, unsigned replayLayers)
{
  const auto dir = adviceDirectory(config);
  const auto path = dir + "/socket";
  require(mkdir(dir.c_str(), 0700) == 0);
  struct Cleanup
  {
    std::string dir;
    ~Cleanup()
    {
      unlink((dir + "/socket").c_str());
      unlink((dir + "/requester").c_str());
      rmdir(dir.c_str());
    }
  } cleanup{dir};
  Fd server(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  require(path.size() < sizeof(address.sun_path));
  std::copy(path.begin(), path.end(), address.sun_path);
  require(bind(server.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
          listen(server.value, 1) == 0);
  std::cout << "READY" << std::endl;
  const auto deadline = Clock::now() + minutes(10);
  unsigned calls = 0;
  while (calls < 2 && Clock::now() < deadline) {
    pollfd fds[]{{server.value, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}};
    int ready = poll(fds, 2, 500);
    if (ready < 0 || fds[1].revents) break;
    if (ready == 0) continue;
    Fd peer(accept4(server.value, nullptr, nullptr, SOCK_CLOEXEC));
    timeval timeout{1, 500000};
    require(setsockopt(peer.value, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    require(setsockopt(peer.value, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0);
    bool replied = false;
    try {
      if (!authorized(peer.value, dir + "/requester")) continue;
      writeFrame(peer.value, "READY");
      const auto table = nativeParseJson(receive(peer.value), 8);
      ++calls;
      NativeJson result;
      if (replayLayers != 0) {
        // Offline acceptance replays a predeclared cut without contacting
        // the API or accepting an arbitrary option from the environment.
        validateAdviceTable(table);
        result = reply("INVALID");
        for (const auto& option : table.at("choices")) {
          const auto& roles = option.at("roles");
          if (roles.size() == 2 && roles.at(0).at(2) == replayLayers) {
            result = {{"status", "REPLAY"}, {"http", 0U}, {"usage", nullptr},
                      {"choice", option.at("id")}};
            break;
          }
        }
      }
      else {
        result = ask(table, key, ledger, 'O', peer.value);
      }
      const auto wire = result.dump();
      std::cout << wire << std::endl;
      replied = true;
      writeFrame(peer.value, wire);
    }
    catch (...) {
      // A caller that timed out has already closed the socket. Its outcome
      // above is the only event for this call.
      if (!replied)
        std::cout << "REJECTED" << std::endl;
    }
  }
}

} // namespace

int
main(int argc, char** argv)
{
  try {
    require(getuid() != 0 && geteuid() == getuid() && (argc == 3 || argc == 4 || argc == 5));
    rlimit noCore{0, 0};
    require(setrlimit(RLIMIT_CORE, &noCore) == 0);
    umask(0077);
    signal(SIGPIPE, SIG_IGN);
    const std::string mode(argv[1]);
    const char* value = std::getenv("OPEN_DESIGN_API_KEY");
    const std::string key = value ? value : "";
    unsetenv("OPEN_DESIGN_API_KEY");
    require(key.size() <= 4096 && key.find_first_of("\r\n") == std::string::npos);
    Fd ledger(open(argv[2], O_RDWR | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600));
    struct stat info{};
    require(fstat(ledger.value, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == getuid() &&
            (info.st_mode & 0777) == 0600 && info.st_nlink == 1);
    if (mode == "--replay" && argc == 5) {
      require(key.empty());
      const auto cut = std::stoul(argv[4]);
      require(cut > 0 && cut <= 48);
      serve(argv[3], key, ledger.value, static_cast<unsigned>(cut));
      return 0;
    }
    if (mode == "--serve" && argc == 4) {
      serve(argv[3], key, ledger.value, 0);
      return 0;
    }
    require(argc == 3 && (mode == "--compatibility" || mode == "--shadow"));
    std::array<char, 16385> input{};
    std::cin.read(input.data(), input.size());
    require(std::cin.eof() && std::cin.gcount() > 0);
    const auto table = nativeParseJson(std::string(input.data(), std::cin.gcount()), 8);
    const auto result = ask(table, key, ledger.value, mode == "--shadow" ? 'S' : 'C', -1);
    std::cout << result.dump() << std::endl;
    return result.at("status") == "ACCEPTED" ? 0 : 2;
  }
  catch (...) {
    std::cerr << "ADVICE_REJECTED\n";
    return 1;
  }
}
