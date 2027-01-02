#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-strata-session.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/cuda-device-memory.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderResourceProbe.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <iterator>
#include <limits>
#include <memory>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <string_view>
#include <system_error>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace ndnsf::di::deepseek {
namespace {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

constexpr std::size_t kReadChunkBytes = 8192;
constexpr std::size_t kMaxLineBytes = 64 * 1024;
constexpr std::size_t kMaxTokensPerLine = 256;
constexpr std::chrono::milliseconds kMaxTimeout{24 * 60 * 60 * 1000};
constexpr std::chrono::milliseconds kCleanupGrace{2000};
constexpr std::chrono::milliseconds kIdleCleanupGrace{10000};
constexpr std::chrono::milliseconds kTermGrace{500};
constexpr std::chrono::milliseconds kKillGrace{2000};
constexpr int kExecutionGuardPollMs = 10;
std::atomic<std::uint64_t> g_nextStrataInstance{1};

int
remainingMilliseconds(TimePoint deadline)
{
  const auto remaining =
    std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now())
      .count();
  if (remaining <= 0)
    return 0;
  constexpr long long kNanosecondsPerMillisecond = 1000000;
  const auto milliseconds =
    (remaining + kNanosecondsPerMillisecond - 1) / kNanosecondsPerMillisecond;
  return static_cast<int>(
    std::min<long long>(milliseconds, std::numeric_limits<int>::max()));
}

std::vector<std::string_view>
splitTokens(std::string_view line)
{
  std::vector<std::string_view> tokens;
  std::size_t index = 0;
  while (index < line.size()) {
    while (index < line.size() &&
           std::isspace(static_cast<unsigned char>(line[index])) != 0) {
      ++index;
    }
    if (index == line.size())
      break;
    const auto begin = index;
    while (index < line.size() &&
           std::isspace(static_cast<unsigned char>(line[index])) == 0) {
      ++index;
    }
    if (tokens.size() >= kMaxTokensPerLine)
      return {};
    tokens.push_back(line.substr(begin, index - begin));
  }
  return tokens;
}

bool
parseU64(std::string_view text, std::uint64_t& value)
{
  if (text.empty() || text.size() > 20)
    return false;
  value = 0;
  const auto result =
    std::from_chars(text.data(), text.data() + text.size(), value);
  return result.ec == std::errc{} &&
    result.ptr == text.data() + text.size();
}

bool
parseFiniteDouble(std::string_view text, double& value)
{
  if (text.empty() || text.size() > 64)
    return false;
  std::string copy(text);
  char* end = nullptr;
  errno = 0;
  value = std::strtod(copy.c_str(), &end);
  return errno != ERANGE && end == copy.c_str() + copy.size() &&
    std::isfinite(value);
}

} // namespace

std::vector<std::string>
strataChildEnvironment()
{
  std::vector<std::string> environment{"STRATA_NO_ARENA_THP=1", "STRATA_PREFILL_CPU_SHARE=0"};
  // Apptainer --nv supplies the host driver through the process library path.
  // Keep an explicitly empty device mask empty, and omit unrelated Provider settings.
  for (const auto* key : {"LD_LIBRARY_PATH", "CUDA_VISIBLE_DEVICES", "CUDA_DEVICE_ORDER",
                          "CUDA_MPS_PIPE_DIRECTORY", "CUDA_MPS_ACTIVE_THREAD_PERCENTAGE",
                          "CUDA_MPS_PINNED_DEVICE_MEM_LIMIT", "NDNSF_DEPLOYMENT_ACTOR_ID",
                          "NDNSF_DEPLOYMENT_BOOT_ID", "NDNSF_DEPLOYMENT_CONFIG_SHA256"}) {
    if (const auto* value = std::getenv(key))
      environment.emplace_back(std::string(key) + "=" + value);
  }
  return environment;
}

const std::string&
requireStrataOption(const std::vector<std::string>& args, std::string_view name)
{
  const auto it = std::find(args.begin(), args.end(), name);
  if (it == args.end() || std::next(it) == args.end() ||
      std::find(std::next(it), args.end(), name) != args.end())
    throw std::invalid_argument("DI_GGUF_STRATA_RUNNER_OPTIONS");
  return *std::next(it);
}

GgufStrataDeviceBudget::GgufStrataDeviceBudget(const std::vector<std::string>& args)
{
  const auto& gpu = requireStrataOption(args, "--gpu");
  const auto& reserve = requireStrataOption(args, "--vram-reserve-mib");
  std::uint64_t ordinal = 0;
  if (!parseU64(gpu, ordinal) || ordinal > std::numeric_limits<int>::max() ||
      gpu != std::to_string(ordinal) || !parseU64(reserve, reserveMiB) ||
      reserveMiB == 0 || reserveMiB > std::numeric_limits<int>::max() ||
      std::find(args.begin(), args.end(), "--vram-elastic") != args.end())
    throw std::invalid_argument("DI_GGUF_STRATA_RUNNER_OPTIONS");
  device = static_cast<int>(ordinal);
}

void
GgufStrataDeviceBudget::requireHeadroom() const
{
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  // The child is loaded. Idle-device recovery polling cannot free its resident weights.
  CudaDeviceMemoryQuery query(device);
  if (query.query(now, 1, 1, {}, false).freeMemoryMb < reserveMiB)
    throw std::runtime_error("DI_GGUF_STRATA_DEVICE_CAPACITY");
}

struct GgufStrataSession::Process
{
  ~Process();

  void launch(const std::vector<std::string>& argv, const std::vector<std::string>& environment);
  void readReady(TimePoint deadline);
  void start(const std::vector<std::int64_t>& prompt,
             std::uint32_t maxNewTokens);
  std::optional<std::int64_t> next(const std::function<void()>& requireActive);
  void stopAndDrain();

  [[noreturn]] void fail(const char* code);
  void cleanup(bool graceful) noexcept;
  bool waitForExit(std::chrono::milliseconds limit) noexcept;
  void drainOutput() noexcept;
  void closeInput() noexcept;
  void closeOutput() noexcept;
  void writeLine(std::string_view line, TimePoint deadline);
  std::string readLine(TimePoint deadline, const std::function<void()>& requireActive = {});
  bool takePendingLine(std::string& line);
  short pollUntil(int descriptor, short events, TimePoint deadline,
                  const std::function<void()>& requireActive = {});
  std::int64_t handleToken(const std::vector<std::string_view>& tokens);
  void handleDone(const std::vector<std::string_view>& tokens, bool draining);
  bool handleMetadata(const std::vector<std::string_view>& tokens);

  template<bool Send>
  void
  transfer(std::conditional_t<Send, const void*, void*> buffer, std::size_t size,
           TimePoint deadline, const std::function<void()>& requireActive);
  void exchangeBlock(TimePoint deadline, const std::function<void()>& requireActive);
  ExpertContributions compute(const ExpertBatch& batch, const std::function<void()>& requireActive);
  void closeRelayChildren() noexcept;

  std::optional<GgufStrataExpertRole> m_role;
  std::optional<GgufStrataDeviceBudget> m_expertDevice;
  int m_relay = -1;
  int m_relayChild[2] = {-1, -1};
  std::uint64_t m_remainingBlocks = 0;
  std::vector<std::size_t> m_gatherPromptRows;
  std::uint64_t m_gatherDecode = 0;
  pid_t m_child = -1;
  const std::uint64_t m_instance = g_nextStrataInstance.fetch_add(1, std::memory_order_relaxed);
  int m_input = -1;
  int m_output = -1;
  std::uint32_t m_contextTokens = 0;
  std::uint32_t m_vocabularySize = 0;
  std::uint32_t m_maxNew = 0;
  std::uint64_t m_promptCount = 0;
  std::uint64_t m_generated = 0;
  std::chrono::milliseconds m_timeout{0};
  bool m_poisoned = false;
  bool m_expertExecutionReleased = false;
  bool m_pollGather = false;
  bool m_active = false;
  bool m_stopSent = false;
  bool m_exitedCleanly = false;
  bool m_forcedExit = false;
  std::string m_pending;
};

GgufStrataSession::Process::~Process()
{
  cleanup(true);
}

void
GgufStrataSession::Process::fail(const char* code)
{
  m_poisoned = true;
  cleanup(false);
  throw std::runtime_error(code);
}

void
GgufStrataSession::Process::closeInput() noexcept
{
  if (m_input >= 0) {
    ::close(m_input);
    m_input = -1;
  }
}

void
GgufStrataSession::Process::closeOutput() noexcept
{
  if (m_output >= 0) {
    ::close(m_output);
    m_output = -1;
  }
}

void
GgufStrataSession::Process::drainOutput() noexcept
{
  if (m_output < 0)
    return;
  char buffer[kReadChunkBytes];
  const auto count = ::read(m_output, buffer, sizeof(buffer));
  if (count == 0 ||
      (count < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
    closeOutput();
  }
}

bool
GgufStrataSession::Process::waitForExit(
  std::chrono::milliseconds limit) noexcept
{
  if (m_child <= 0)
    return true;
  const auto deadline = Clock::now() + limit;
  while (true) {
    int status = 0;
    const auto result = ::waitpid(m_child, &status, WNOHANG);
    if (result == m_child) {
      m_exitedCleanly = WIFEXITED(status) && WEXITSTATUS(status) == 0;
      m_child = -1;
      return true;
    }
    if (result < 0 && errno != EINTR) {
      m_child = -1;
      return true;
    }
    drainOutput();
    if (Clock::now() >= deadline)
      return false;
    ::poll(nullptr, 0, 10);
  }
}

void
GgufStrataSession::Process::cleanup(bool graceful) noexcept
{
  closeRelayChildren();
  if (m_relay >= 0)
    ::close(std::exchange(m_relay, -1));
  closeInput();
  if (m_child > 0) {
    bool reaped = false;
    if (graceful) {
      // Whole-model children also unregister pinned experts after a completed generation.
      const bool idle = m_role ? m_expertExecutionReleased : !m_active && m_maxNew != 0;
      const auto limit = idle && !m_poisoned ? kIdleCleanupGrace : kCleanupGrace;
      reaped = waitForExit(std::min(m_timeout, limit));
    }
    if (!reaped) {
      m_forcedExit = true;
      ::kill(m_child, SIGTERM);
      reaped = waitForExit(std::min(m_timeout, kTermGrace));
    }
    if (!reaped) {
      closeOutput();
      ::kill(m_child, SIGKILL);
      reaped = waitForExit(std::min(m_timeout, kKillGrace));
    }
    if (!reaped) {
      // SIGKILL cannot run user code any more; make the reap certain after the
      // bounded polite TERM/KILL windows above.
      int status = 0;
      while (::waitpid(m_child, &status, 0) < 0 && errno == EINTR) {
      }
      m_child = -1;
    }
  }
  closeOutput();
  m_active = false;
  m_stopSent = false;
}

short
GgufStrataSession::Process::pollUntil(int descriptor, short events,
                                      TimePoint deadline,
                                      const std::function<void()>& requireActive)
{
  // Only a completed local exchange can arm a short wait for the next
  // frame. Startup, partial frames and idle intervals stay blocking.
  bool pollNext = false;
  while (true) {
    if (requireActive)
      requireActive();
    const auto milliseconds = remainingMilliseconds(deadline);
    if (milliseconds == 0)
      return 0;
    const bool dispatch = descriptor == m_output && m_active && m_role &&
                          (!m_role->rank || m_role->gather);
    pollfd entries[] = {{descriptor, events, 0}, {m_relay, POLLIN, 0}};
    const auto wait = requireActive ? std::min(milliseconds, kExecutionGuardPollMs) :
                                      milliseconds;
    int result;
    if (pollNext) {
      pollNext = false;
      const auto until = std::min(deadline, Clock::now() + std::chrono::milliseconds(1));
      do {
        result = ::poll(entries, 2, 0);
      } while (result == 0 && Clock::now() < until);
      if (result == 0)
        continue; // Recheck authority and the remaining time before blocking.
    }
    else {
      result = ::poll(entries, dispatch ? 2 : 1, wait);
    }
    if (result > 0) {
      if (entries[0].revents)
        return entries[0].revents;
      if (!(entries[1].revents & POLLIN))
        fail("GGUF_STRATA_EP_EOF");
      try {
        exchangeBlock(deadline, requireActive);
        pollNext = m_pollGather;
      }
      catch (...) {
        m_poisoned = true;
        cleanup(false);
        throw;
      }
      continue;
    }
    if (result == 0) {
      if (wait == milliseconds)
        return 0;
      continue;
    }
    if (errno != EINTR)
      fail("GGUF_STRATA_POLL");
  }
}

void
GgufStrataSession::Process::closeRelayChildren() noexcept
{
  for (auto& fd : m_relayChild) {
    if (fd >= 0)
      ::close(std::exchange(fd, -1));
  }
}

template<bool Send>
void
GgufStrataSession::Process::transfer(std::conditional_t<Send, const void*, void*> buffer,
                                     std::size_t size, TimePoint deadline,
                                     const std::function<void()>& requireActive)
{
  using Byte = std::conditional_t<Send, const std::uint8_t, std::uint8_t>;
  auto* bytes = static_cast<Byte*>(buffer);
  while (size) {
    if (requireActive)
      requireActive();
    if (Clock::now() >= deadline)
      fail("GGUF_STRATA_EP_TIMEOUT");
    ssize_t n;
    if constexpr (Send)
      n = ::send(m_relay, bytes, size, MSG_DONTWAIT | MSG_NOSIGNAL);
    else
      n = ::recv(m_relay, bytes, size, MSG_DONTWAIT);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!pollUntil(m_relay, Send ? POLLOUT : POLLIN, deadline, requireActive))
        fail("GGUF_STRATA_EP_TIMEOUT");
      continue;
    }
    if (n <= 0)
      fail("GGUF_STRATA_EP_STREAM");
    bytes += n;
    size -= static_cast<std::size_t>(n);
  }
}

// The private Strata socket ABI is little-endian int64 and IEEE binary32.
// No private descriptor crosses a Provider boundary.
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && sizeof(float) == 4 &&
              std::numeric_limits<float>::is_iec559);

void
GgufStrataSession::Process::exchangeBlock(TimePoint deadline,
                                         const std::function<void()>& requireActive)
{
  if (!m_remainingBlocks)
    fail("GGUF_STRATA_EP_LIMIT");
  --m_remainingBlocks;
  std::array<std::uint64_t, 2> header{};
  transfer<false>(header.data(), sizeof(header), deadline, requireActive);
  constexpr auto marker = std::uint64_t{1} << 63;
  const auto routes = header[0] & ~marker;
  const auto rows = header[1];
  if (static_cast<bool>(header[0] & marker) != static_cast<bool>(m_role->gather))
    fail("GGUF_STRATA_EP_MODE");
  if (!rows || rows > ExpertBatch::MAX_ROWS || !routes || routes > rows * ExpertBatch::MAX_TOP_K)
    fail("GGUF_STRATA_EP_SHAPE");
  if (m_role->gather) {
    const auto& plan = m_role->plan;
    ExpertContributions local;
    local.rowCount = rows;
    local.expertIds.resize(routes);
    transfer<false>(local.expertIds.data(), routes * sizeof(std::int64_t), deadline, requireActive);
    const auto owned = plan.gatherRows(m_role->rank, local.expertIds, rows);
    const auto first = local.expertIds.front();
    const auto layer = static_cast<std::size_t>((first & ~ExpertBatch::PROMPT) >> 32);
    if (first & ExpertBatch::PROMPT) {
      auto& next = m_gatherPromptRows.at(layer);
      if (m_gatherDecode || next != static_cast<std::size_t>((first >> 16) & 65535) ||
          next + rows >= m_promptCount || (layer && m_gatherPromptRows[layer - 1] < next + rows))
        fail("GGUF_STRATA_EP_PROMPT_ORDER");
      next += rows;
    }
    else {
      if (m_gatherPromptRows.back() != m_promptCount - 1 ||
          layer != m_gatherDecode % plan.layers() || m_gatherDecode / plan.layers() >= m_maxNew)
        fail("GGUF_STRATA_EP_LAYER_ORDER");
      ++m_gatherDecode;
    }
    local.contributions.resize(owned * plan.width());
    transfer<false>(local.contributions.data(), local.contributions.size() * sizeof(float),
                    deadline, requireActive);
    const auto finite = [] (float x) { return std::isfinite(x); };
    if (!std::all_of(local.contributions.begin(), local.contributions.end(), finite))
      fail("GGUF_STRATA_EP_GATHER_LOCAL");
    auto peer = m_role->gather(local);
    if (peer.size() != (routes - owned) * plan.width() ||
        !std::all_of(peer.begin(), peer.end(), finite))
      fail("GGUF_STRATA_EP_GATHER_PEER");
    transfer<true>(header.data(), sizeof(header), deadline, requireActive);
    transfer<true>(local.expertIds.data(), routes * sizeof(std::int64_t), deadline, requireActive);
    transfer<true>(peer.data(), peer.size() * sizeof(float), deadline, requireActive);
    return;
  }
  ExpertBatch batch;
  batch.rowCount = rows;
  batch.expertIds.resize(routes);
  batch.activations.resize(rows * m_role->plan.width());
  transfer<false>(batch.expertIds.data(), routes * sizeof(std::int64_t), deadline, requireActive);
  transfer<false>(batch.activations.data(), batch.activations.size() * sizeof(float), deadline,
           requireActive);
  if ((!batch.isPrompt() && rows != 1) ||
      (batch.isPrompt() && (m_generated ||
       ((batch.expertIds[0] >> 16) & 65535) + rows >= m_promptCount)))
    fail("GGUF_STRATA_EP_POSITION");
  const auto checkDeadline = [&] {
    if (requireActive)
      requireActive();
    if (Clock::now() >= deadline)
      fail("GGUF_STRATA_EP_TIMEOUT");
  };
  auto result = m_role->plan.dispatch(batch, m_role->dispatch, checkDeadline);
  transfer<true>(header.data(), sizeof(header), deadline, requireActive);
  transfer<true>(result.expertIds.data(), routes * sizeof(std::int64_t), deadline, requireActive);
  transfer<true>(result.contributions.data(), result.contributions.size() * sizeof(float),
                 deadline, requireActive);
}

ExpertContributions
GgufStrataSession::Process::compute(const ExpertBatch& batch,
                                    const std::function<void()>& requireActive)
{
  if (m_poisoned || !m_role || !m_role->rank || m_role->gather || m_expertExecutionReleased || !requireActive)
    throw std::logic_error("GGUF_STRATA_EP_ROLE");
  m_role->plan.validateAssignment(m_role->rank, batch);
  if (!batch.isPrompt() && batch.rowCount != 1)
    throw std::invalid_argument("GGUF_STRATA_EP_DECODE_ROWS");
  const auto deadline = Clock::now() + m_timeout;
  std::array<std::uint64_t, 2> header{batch.expertIds.size(), batch.rowCount};
  ExpertContributions result{batch.expertIds, {}, batch.rowCount};
  result.contributions.resize(batch.contributionRows() * m_role->plan.width());
  try {
    transfer<true>(header.data(), sizeof(header), deadline, requireActive);
    const auto idBytes = batch.expertIds.size() * sizeof(std::int64_t);
    transfer<true>(result.expertIds.data(), idBytes, deadline, requireActive);
    transfer<true>(batch.activations.data(), batch.activations.size() * sizeof(float),
                   deadline, requireActive);
    std::array<std::uint64_t, 2> response{};
    transfer<false>(response.data(), sizeof(response), deadline, requireActive);
    if (response != header)
      fail("GGUF_STRATA_EP_RETURN_SHAPE");
    transfer<false>(result.expertIds.data(), idBytes, deadline, requireActive);
    transfer<false>(result.contributions.data(), result.contributions.size() * sizeof(float),
                   deadline, requireActive);
    m_role->plan.validateReturn(batch, result);
    requireActive();
    return result;
  }
  catch (...) {
    m_poisoned = true;
    cleanup(false);
    throw;
  }
}

void
GgufStrataSession::Process::writeLine(std::string_view line,
                                      TimePoint deadline)
{
  std::size_t offset = 0;
  while (offset < line.size()) {
    const auto revents = pollUntil(m_input, POLLOUT, deadline);
    if (revents == 0)
      fail("GGUF_STRATA_TIMEOUT");
    if ((revents & POLLNVAL) != 0)
      fail("GGUF_STRATA_WRITE");
    const auto written = ::send(m_input, line.data() + offset,
                                line.size() - offset, MSG_NOSIGNAL);
    if (written > 0) {
      offset += static_cast<std::size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR)
      continue;
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
      continue;
    fail("GGUF_STRATA_WRITE");
  }
}

bool
GgufStrataSession::Process::takePendingLine(std::string& line)
{
  const auto newline = m_pending.find('\n');
  if (newline == std::string::npos) {
    if (m_pending.size() > kMaxLineBytes)
      fail("GGUF_STRATA_LINE");
    return false;
  }
  line = m_pending.substr(0, newline);
  m_pending.erase(0, newline + 1);
  if (!line.empty() && line.back() == '\r')
    line.pop_back();
  if (line.size() > kMaxLineBytes)
    fail("GGUF_STRATA_LINE");
  return true;
}

std::string
GgufStrataSession::Process::readLine(TimePoint deadline,
                                   const std::function<void()>& requireActive)
{
  bool hungUp = false;
  std::string line;
  while (true) {
    if (requireActive)
      requireActive();
    if (Clock::now() >= deadline)
      fail("GGUF_STRATA_TIMEOUT");
    if (takePendingLine(line))
      return line;

    char buffer[kReadChunkBytes];
    const auto count = ::read(m_output, buffer, sizeof(buffer));
    if (count > 0) {
      m_pending.append(buffer, static_cast<std::size_t>(count));
      continue;
    }
    if (count == 0)
      fail("GGUF_STRATA_EOF");
    if (errno == EINTR)
      continue;
    if (errno != EAGAIN && errno != EWOULDBLOCK)
      fail("GGUF_STRATA_READ");
    if (hungUp)
      fail("GGUF_STRATA_EOF");
    const auto revents = pollUntil(m_output, POLLIN, deadline, requireActive);
    if (revents == 0)
      fail("GGUF_STRATA_TIMEOUT");
    if ((revents & POLLNVAL) != 0)
      fail("GGUF_STRATA_READ");
    // POLLHUP may arrive with bytes still buffered.  Drain them first; the
    // read above turns the following zero-byte read into EOF.
    hungUp = (revents & (POLLHUP | POLLERR)) != 0;
  }
}

void
GgufStrataSession::Process::launch(const std::vector<std::string>& argv,
                                  const std::vector<std::string>& environment)
{
  std::vector<char*> childArgv;
  childArgv.reserve(argv.size() + 1);
  for (const auto& argument : argv)
    childArgv.push_back(const_cast<char*>(argument.c_str()));
  childArgv.push_back(nullptr);
  std::vector<char*> childEnv;
  childEnv.reserve(environment.size() + 1);
  for (const auto& field : environment)
    childEnv.push_back(const_cast<char*>(field.c_str()));
  childEnv.push_back(nullptr);

  int inputPair[2] = {-1, -1};
  int outputPair[2] = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, inputPair) != 0)
    throw std::runtime_error("GGUF_STRATA_SOCKET");
  if (::pipe2(outputPair, O_CLOEXEC) != 0) {
    ::close(inputPair[0]);
    ::close(inputPair[1]);
    throw std::runtime_error("GGUF_STRATA_PIPE");
  }

  const auto setNonBlocking = [] (int descriptor) {
    const auto flags = ::fcntl(descriptor, F_GETFL, 0);
    return flags >= 0 &&
      ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) == 0;
  };
  if (!setNonBlocking(inputPair[1]) || !setNonBlocking(outputPair[0])) {
    ::close(inputPair[0]);
    ::close(inputPair[1]);
    ::close(outputPair[0]);
    ::close(outputPair[1]);
    throw std::runtime_error("GGUF_STRATA_PIPE");
  }

  const auto child = ::fork();
  if (child < 0) {
    ::close(inputPair[0]);
    ::close(inputPair[1]);
    ::close(outputPair[0]);
    ::close(outputPair[1]);
    throw std::runtime_error("GGUF_STRATA_FORK");
  }
  if (child == 0) {
    if (::dup2(inputPair[0], STDIN_FILENO) < 0 ||
        ::dup2(outputPair[1], STDOUT_FILENO) < 0) {
      ::_exit(127);
    }
    const auto clearCloexec = [] (int descriptor) {
      const auto flags = ::fcntl(descriptor, F_GETFD, 0);
      if (flags < 0 || ::fcntl(descriptor, F_SETFD, flags & ~FD_CLOEXEC) < 0)
        ::_exit(127);
    };
    if (m_role) {
      clearCloexec(m_relayChild[0]);
      clearCloexec(m_relayChild[1]);
    }
    clearCloexec(STDIN_FILENO);
    clearCloexec(STDOUT_FILENO);
    if (inputPair[0] != STDIN_FILENO && inputPair[0] != STDOUT_FILENO)
      ::close(inputPair[0]);
    if (outputPair[1] != STDIN_FILENO && outputPair[1] != STDOUT_FILENO)
      ::close(outputPair[1]);
    if (inputPair[1] != STDIN_FILENO && inputPair[1] != STDOUT_FILENO)
      ::close(inputPair[1]);
    if (outputPair[0] != STDIN_FILENO && outputPair[0] != STDOUT_FILENO)
      ::close(outputPair[0]);
    if (environment.empty())
      ::execv(childArgv[0], childArgv.data());
    else
      ::execve(childArgv[0], childArgv.data(), childEnv.data());
    ::_exit(127);
  }

  ::close(inputPair[0]);
  ::close(outputPair[1]);
  closeRelayChildren();
  m_child = child;
  m_input = inputPair[1];
  m_output = outputPair[0];
}

void
GgufStrataSession::Process::readReady(TimePoint deadline)
{
  const auto guard = m_role ? m_role->requireActive : std::function<void()>{};
  while (true) {
    const auto line = readLine(deadline, guard);
    const auto tokens = splitTokens(line);
    if (tokens.empty())
      fail("GGUF_STRATA_PRELUDE");
    if (tokens[0] == "INFO")
      continue;
    if (tokens[0] == "ERR")
      fail("GGUF_STRATA_ERR");
    if (tokens[0] != "READY")
      fail("GGUF_STRATA_PRELUDE");
    if (tokens.size() < 3)
      fail("GGUF_STRATA_READY");
    std::uint64_t context = 0;
    if (!parseU64(tokens[1], context) || context != m_contextTokens)
      fail("GGUF_STRATA_READY_CONTEXT");
    bool hasStop = false;
    for (std::size_t index = 2; index < tokens.size(); ++index) {
      if (tokens[index] == "stop") {
        if (hasStop)
          fail("GGUF_STRATA_READY");
        hasStop = true;
      } else if (tokens[index] == "hold" || tokens[index] == "holdb") {
        continue;
      } else {
        fail("GGUF_STRATA_READY");
      }
    }
    if (!hasStop)
      fail("GGUF_STRATA_READY_STOP");
    return;
  }
}

void
GgufStrataSession::Process::start(
  const std::vector<std::int64_t>& prompt, std::uint32_t maxNewTokens)
{
  if (m_poisoned)
    throw std::runtime_error("GGUF_STRATA_POISONED");
  if (m_role && !m_role->gather && (m_role->rank || !m_role->dispatch))
    throw std::logic_error("GGUF_STRATA_EP_ROLE");
  if (m_active)
    throw std::logic_error("GGUF_STRATA_BUSY");
  if (prompt.empty() || maxNewTokens == 0 || maxNewTokens >= m_contextTokens ||
      prompt.size() > m_contextTokens - maxNewTokens) {
    throw std::invalid_argument("GGUF_STRATA_CONTEXT");
  }
  for (const auto token : prompt) {
    if (token < 0 || static_cast<std::uint64_t>(token) >= m_vocabularySize)
      throw std::invalid_argument("GGUF_STRATA_INPUT");
  }

  std::string line = "GEN ";
  line += std::to_string(maxNewTokens);
  if (!prompt.empty()) {
    line += ' ';
    for (std::size_t index = 0; index < prompt.size(); ++index) {
      if (index != 0)
        line += ',';
      line += std::to_string(prompt[index]);
    }
  }
  line += '\n';

  if (m_role)
    m_remainingBlocks = m_role->plan.layers() * (prompt.size() - 1 + maxNewTokens);
  m_active = true;
  m_stopSent = false;
  if (m_role && m_role->gather) {
    std::fill(m_gatherPromptRows.begin(), m_gatherPromptRows.end(), 0);
    m_gatherDecode = 0;
  }
  m_generated = 0;
  m_promptCount = prompt.size();
  m_maxNew = maxNewTokens;
  const auto deadline = Clock::now() + m_timeout;
  writeLine(line, deadline);
}

std::int64_t
GgufStrataSession::Process::handleToken(
  const std::vector<std::string_view>& tokens)
{
  if (tokens.size() != 2)
    fail("GGUF_STRATA_TOKEN");
  std::uint64_t token = 0;
  if (!parseU64(tokens[1], token) || token >= m_vocabularySize)
    fail("GGUF_STRATA_TOKEN");
  if (m_generated >= m_maxNew)
    fail("GGUF_STRATA_DONE");
  ++m_generated;
  return static_cast<std::int64_t>(token);
}

bool
GgufStrataSession::Process::handleMetadata(
  const std::vector<std::string_view>& tokens)
{
  const auto kind = tokens[0];
  if (kind == "INFO" || kind == "STAT" || kind == "PP")
    return true;
  if (kind == "RESUME") {
    std::uint64_t value = 0;
    if (tokens.size() != 2 || !parseU64(tokens[1], value) || value != 0)
      fail("GGUF_STRATA_RESUME");
    return true;
  }
  if (kind == "REUSED") {
    std::uint64_t value = 0;
    if (tokens.size() != 2 || !parseU64(tokens[1], value) || value != 0)
      fail("GGUF_STRATA_REUSED");
    return true;
  }
  return false;
}

void
GgufStrataSession::Process::handleDone(
  const std::vector<std::string_view>& tokens, bool draining)
{
  if (tokens.size() < 9)
    fail("GGUF_STRATA_DONE");
  std::uint64_t count = 0;
  std::uint64_t prompt = 0;
  std::uint64_t accepted = 0;
  std::uint64_t offered = 0;
  std::uint64_t reused = 0;
  double prefillMs = 0;
  double decodeMs = 0;
  if (!parseU64(tokens[1], count) ||
      !parseU64(tokens[2], prompt) ||
      !parseFiniteDouble(tokens[3], prefillMs) ||
      !parseFiniteDouble(tokens[4], decodeMs) ||
      !parseU64(tokens[6], accepted) ||
      !parseU64(tokens[7], offered) ||
      !parseU64(tokens[8], reused)) {
    fail("GGUF_STRATA_DONE");
  }
  (void)prefillMs;
  (void)decodeMs;
  if (prefillMs < 0 || decodeMs < 0 || count != m_generated)
    fail("GGUF_STRATA_DONE");
  if (!draining && m_role && m_role->gather && m_gatherDecode != count * m_role->plan.layers())
    fail("GGUF_STRATA_EP_INCOMPLETE");
  if (prompt != m_promptCount)
    fail("GGUF_STRATA_PROMPT");
  if (accepted != 0 || offered != 0 || reused != 0)
    fail("GGUF_STRATA_DONE");
  if (count > m_maxNew)
    fail("GGUF_STRATA_DONE");

  const auto finish = tokens[5];
  if (finish == "length") {
    if (count != m_maxNew)
      fail("GGUF_STRATA_DONE");
  } else if (finish == "eos" || finish == "stop") {
    // The local Strata sender emits at least one true sampled token before a
    // natural early terminal.  A zero-token eos/stop is therefore malformed.
    if (count == 0)
      fail("GGUF_STRATA_EMPTY");
  } else if (finish == "cancel") {
    if (!draining || !m_stopSent)
      fail("GGUF_STRATA_CANCEL");
  } else {
    fail("GGUF_STRATA_DONE");
  }

  m_active = false;
  m_stopSent = false;
}

std::optional<std::int64_t>
GgufStrataSession::Process::next(const std::function<void()>& requireActive)
{
  if (m_poisoned)
    throw std::runtime_error("GGUF_STRATA_POISONED");
  if (!m_active)
    throw std::logic_error("GGUF_STRATA_NOT_STARTED");
  const auto deadline = Clock::now() + m_timeout;
  while (true) {
    const auto line = readLine(deadline, requireActive);
    const auto tokens = splitTokens(line);
    if (tokens.empty())
      fail("GGUF_STRATA_PROTOCOL");
    const auto kind = tokens[0];
    if (kind == "T")
      return handleToken(tokens);
    if (kind == "DONE") {
      handleDone(tokens, false);
      return std::nullopt;
    }
    if (kind == "ERR")
      fail("GGUF_STRATA_ERR");
    if (handleMetadata(tokens))
      continue;
    fail("GGUF_STRATA_PROTOCOL");
  }
}

void
GgufStrataSession::Process::stopAndDrain()
{
  if (m_poisoned)
    throw std::runtime_error("GGUF_STRATA_POISONED");
  if (!m_active)
    return;
  if (m_role) {
    // STOP cannot interrupt an engine waiting for a contribution. Fence the
    // child instead of issuing another dependency after cancellation.
    m_poisoned = true;
    cleanup(false);
    return;
  }

  const auto deadline = Clock::now() + m_timeout;
  std::string line;
  while (true) {
    while (Clock::now() < deadline && takePendingLine(line)) {
      const auto tokens = splitTokens(line);
      if (tokens.empty())
        fail("GGUF_STRATA_PROTOCOL");
      const auto kind = tokens[0];
      if (kind == "T") {
        (void)handleToken(tokens);
        continue;
      }
      if (kind == "DONE") {
        handleDone(tokens, true);
        return;
      }
      if (kind == "ERR")
        fail("GGUF_STRATA_ERR");
      if (handleMetadata(tokens))
        continue;
      fail("GGUF_STRATA_PROTOCOL");
    }
    if (remainingMilliseconds(deadline) == 0)
      fail("GGUF_STRATA_TIMEOUT");

    char buffer[kReadChunkBytes];
    const auto count = ::read(m_output, buffer, sizeof(buffer));
    if (count > 0) {
      m_pending.append(buffer, static_cast<std::size_t>(count));
      continue;
    }
    if (count == 0)
      fail("GGUF_STRATA_EOF");
    if (errno == EINTR)
      continue;
    if (errno != EAGAIN && errno != EWOULDBLOCK)
      fail("GGUF_STRATA_READ");
    break;
  }
  if (remainingMilliseconds(deadline) == 0)
    fail("GGUF_STRATA_TIMEOUT");

  m_stopSent = true;
  writeLine("STOP\n", deadline);
  while (true) {
    const auto nextLine = readLine(deadline);
    const auto tokens = splitTokens(nextLine);
    if (tokens.empty())
      fail("GGUF_STRATA_PROTOCOL");
    const auto kind = tokens[0];
    if (kind == "T") {
      (void)handleToken(tokens);
      continue;
    }
    if (kind == "DONE") {
      handleDone(tokens, true);
      return;
    }
    if (kind == "ERR")
      fail("GGUF_STRATA_ERR");
    if (handleMetadata(tokens))
      continue;
    fail("GGUF_STRATA_PROTOCOL");
  }
}

GgufStrataSession::GgufStrataSession(std::vector<std::string> argv,
                                     std::uint32_t contextTokens,
                                     std::uint32_t vocabularySize,
                                     std::chrono::milliseconds timeout,
                                     const std::vector<std::string>& environment)
{
  m_process = std::make_unique<Process>();
  launch(std::move(argv), contextTokens, vocabularySize, timeout, environment);
}

GgufStrataSession::GgufStrataSession(std::vector<std::string> argv, std::uint32_t contextTokens,
                                     std::uint32_t vocabularySize,
                                     std::chrono::milliseconds timeout,
                                     std::vector<std::string> environment,
                                     GgufStrataExpertRole role)
  : m_process(std::make_unique<Process>())
{
  // NdnsfEpRelay::WIDTH in the Strata socket ABI is fixed, independent
  // of the generic plan's geometry.
  if (role.plan.width() != 2048 || role.rank >= role.plan.degree() || !role.hotSlots ||
      !role.validCallbacks() ||
      std::find(argv.begin(), argv.end(), "--expert-partition") != argv.end() ||
      std::find(argv.begin(), argv.end(), "--expert-cache-device1") != argv.end())
    throw std::invalid_argument("GGUF_STRATA_EP_ROLE");
  for (const auto& field : environment) {
    if (field.rfind("STRATA_NDNSF_EP_", 0) == 0 || field.rfind("STRATA_WINDOW_WARM=", 0) == 0 ||
        field.rfind("STRATA_ROUTE_TAIL_SKIP=", 0) == 0)
      throw std::invalid_argument("GGUF_STRATA_EP_ENVIRONMENT");
  }
  const auto cache = std::find(argv.begin(), argv.end(), "--expert-cache");
  if (cache == argv.end() || std::next(cache) == argv.end() ||
      std::count(argv.begin(), argv.end(), "--expert-cache") != 1)
    throw std::invalid_argument("GGUF_STRATA_EP_CACHE");
  if (std::find(argv.begin(), argv.end(), "--gpu") != argv.end() ||
      std::find(argv.begin(), argv.end(), "--vram-reserve-mib") != argv.end())
    m_process->m_expertDevice.emplace(argv);
  const bool expertOnly = role.rank && !role.gather;
  if (role.gather) {
    m_process->m_gatherPromptRows.resize(role.plan.layers());
    environment.push_back("STRATA_NDNSF_EP_GATHER=1");
  }
  *std::next(cache) = expertOnly ? "1" : std::to_string(role.hotSlots);
  const auto share = std::to_string(role.rank) + "/" + std::to_string(role.plan.degree());
  argv.insert(argv.end(), {"--expert-partition", share, "--expert-cache-device1",
                           expertOnly ? std::to_string(role.hotSlots) : "1"});
  int pair[2];
  if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
    throw std::runtime_error("GGUF_STRATA_EP_SOCKET");
  m_process->m_relay = pair[0];
  m_process->m_relayChild[0] = pair[1];
  m_process->m_relayChild[1] = ::fcntl(pair[1], F_DUPFD_CLOEXEC, 3);
  if (pair[1] < 3 || m_process->m_relayChild[1] < 0)
    throw std::runtime_error("GGUF_STRATA_EP_DESCRIPTOR");
  environment.insert(environment.end(), {
    "STRATA_NDNSF_EP_TRUE_EP=1", "STRATA_NDNSF_EP_BLOCK=1", "STRATA_NDNSF_EP_NO_ADMISSION=1",
    "STRATA_WINDOW_WARM=0", "STRATA_ROUTE_TAIL_SKIP=0", "STRATA_NDNSF_EP_PARTITION=" + share,
    expertOnly ? "STRATA_NDNSF_EP_ROLE=remote" : "STRATA_NDNSF_EP_PEER_COMPUTES=1",
    "STRATA_NDNSF_EP_MAIN_FD=" + std::to_string(pair[1]),
    "STRATA_NDNSF_EP_REMOTE_FD=" + std::to_string(m_process->m_relayChild[1])});
  m_process->m_role.emplace(std::move(role));
  launch(std::move(argv), contextTokens, vocabularySize, timeout, environment);
  if (m_process->m_expertDevice)
    m_process->m_expertDevice->requireHeadroom();
}

void
GgufStrataSession::bindExpertExecution(GgufStrataExpertRole role, std::chrono::milliseconds timeout)
{
  auto& bound = m_process->m_role;
  if (!isAlive() || !m_process->m_expertExecutionReleased || !bound ||
      role.rank != bound->rank || role.hotSlots != bound->hotSlots || !(role.plan == bound->plan) ||
      static_cast<bool>(role.gather) != !m_process->m_gatherPromptRows.empty() ||
      !role.validCallbacks() || !role.requireActive ||
      timeout <= std::chrono::milliseconds::zero() || timeout > kMaxTimeout)
    throw std::invalid_argument("GGUF_STRATA_EP_REBIND");
  role.requireActive();
  pollfd pending[] = {{m_process->m_output, POLLIN, 0}, {m_process->m_relay, POLLIN, 0}};
  if (!m_process->m_pending.empty() || ::poll(pending, 2, 0) != 0)
    m_process->fail("GGUF_STRATA_EP_TRAILING_OUTPUT");
  if (m_process->m_expertDevice)
    m_process->m_expertDevice->requireHeadroom();
  m_process->m_timeout = timeout;
  bound->dispatch = std::move(role.dispatch);
  bound->gather = std::move(role.gather);
  bound->requireActive = std::move(role.requireActive);
  m_process->m_expertExecutionReleased = false;
}

void
GgufStrataSession::enableGatherPolling()
{
  if (!m_process->m_role || !m_process->m_role->gather || m_process->m_active)
    throw std::logic_error("GGUF_STRATA_EP_POLL_REQUIRES_GATHER");
  m_process->m_pollGather = true;
}

void
GgufStrataSession::releaseExpertExecution()
{
  if (!m_process->m_role || m_process->m_active || m_process->m_expertExecutionReleased)
    throw std::logic_error("GGUF_STRATA_EP_ACTIVE");
  m_process->m_role->dispatch = {};
  m_process->m_role->gather = {};
  m_process->m_role->requireActive = {};
  m_process->m_pollGather = false;
  m_process->m_expertExecutionReleased = true;
}

ExpertContributions
GgufStrataSession::computeExperts(const ExpertBatch& batch,
                                  const std::function<void()>& requireActive)
{
  return m_process->compute(batch, requireActive);
}

void
GgufStrataSession::launch(std::vector<std::string> argv, std::uint32_t contextTokens,
                           std::uint32_t vocabularySize, std::chrono::milliseconds timeout,
                           const std::vector<std::string>& environment)
{
  if (argv.empty() || argv[0].empty() || argv[0].front() != '/' ||
      contextTokens == 0 || vocabularySize == 0 ||
      timeout <= std::chrono::milliseconds::zero() || timeout > kMaxTimeout) {
    throw std::invalid_argument("GGUF_STRATA_ARGUMENT");
  }
  for (const auto& argument : argv) {
    if (argument.find('\0') != std::string::npos)
      throw std::invalid_argument("GGUF_STRATA_ARGUMENT");
  }
  for (const auto& field : environment) {
    const auto separator = field.find('=');
    if (separator == 0 || separator == field.npos || field.find('\0') != field.npos)
      throw std::invalid_argument("GGUF_STRATA_ENVIRONMENT");
  }
  if (::access(argv[0].c_str(), X_OK) != 0)
    throw std::invalid_argument("GGUF_STRATA_EXECUTABLE");

  m_process->m_timeout = timeout;
  m_process->m_contextTokens = contextTokens;
  m_process->m_vocabularySize = vocabularySize;
  const auto deadline = Clock::now() + timeout;
  if (m_process->m_role && m_process->m_role->requireActive)
    m_process->m_role->requireActive();
  m_process->launch(argv, environment);
  m_process->readReady(deadline);
}

GgufStrataSession::~GgufStrataSession() = default;

void
GgufStrataSession::start(const std::vector<std::int64_t>& prompt,
                         std::uint32_t maxNewTokens)
{
  if (!isUsable())
    throw std::runtime_error("GGUF_STRATA_POISONED");
  m_process->start(prompt, maxNewTokens);
}

std::optional<std::int64_t>
GgufStrataSession::next(const std::function<void()>& requireActive)
{
  if (!isUsable())
    throw std::runtime_error("GGUF_STRATA_POISONED");
  return m_process->next(requireActive);
}

void
GgufStrataSession::stopAndDrain()
{
  if (!isUsable())
    throw std::runtime_error("GGUF_STRATA_POISONED");
  m_process->stopAndDrain();
}

bool
GgufStrataSession::close() noexcept
{
  m_process->cleanup(true);
  return m_process->m_exitedCleanly && !m_process->m_forcedExit;
}

bool
GgufStrataSession::isUsable() const noexcept
{
  return m_process && !m_process->m_poisoned && m_process->m_child > 0;
}

bool
GgufStrataSession::isAlive() const noexcept
{
  if (!isUsable())
    return false;
  siginfo_t status{};
  return ::waitid(P_PID, m_process->m_child, &status, WEXITED | WNOHANG | WNOWAIT) == 0 &&
         status.si_pid == 0;
}

std::uint64_t
GgufStrataSession::privateHostBytes() const
{
  if (!isAlive() || m_process->m_active)
    return 0;
  const auto bytes = LinuxProviderResourceProbe::privateAnonymousBytes(m_process->m_child);
  return isAlive() ? bytes : 0;
}

std::uint64_t
GgufStrataSession::instanceIdentity() const noexcept
{
  return m_process->m_instance;
}

} // namespace ndnsf::di::deepseek
