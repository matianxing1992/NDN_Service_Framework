#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-strata-session.hpp"

#include <algorithm>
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
#include <limits>
#include <memory>
#include <poll.h>
#include <stdexcept>
#include <string>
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
  bool m_active = false;
  bool m_stopSent = false;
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
    if (result == m_child || (result < 0 && errno == ECHILD)) {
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
  closeInput();
  if (m_child > 0) {
    bool reaped = false;
    if (graceful)
      reaped = waitForExit(std::min(m_timeout, kCleanupGrace));
    if (!reaped) {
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
  while (true) {
    if (requireActive)
      requireActive();
    const auto milliseconds = remainingMilliseconds(deadline);
    if (milliseconds == 0)
      return 0;
    pollfd entry{descriptor, events, 0};
    const auto wait = requireActive ? std::min(milliseconds, kExecutionGuardPollMs) :
                                      milliseconds;
    const auto result = ::poll(&entry, 1, wait);
    if (result > 0)
      return entry.revents;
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
  m_child = child;
  m_input = inputPair[1];
  m_output = outputPair[0];
}

void
GgufStrataSession::Process::readReady(TimePoint deadline)
{
  while (true) {
    const auto line = readLine(deadline);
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

  m_active = true;
  m_stopSent = false;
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

  m_process = std::make_unique<Process>();
  m_process->m_timeout = timeout;
  m_process->m_contextTokens = contextTokens;
  m_process->m_vocabularySize = vocabularySize;
  const auto deadline = Clock::now() + timeout;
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
GgufStrataSession::instanceIdentity() const noexcept
{
  return m_process->m_instance;
}

} // namespace ndnsf::di::deepseek
