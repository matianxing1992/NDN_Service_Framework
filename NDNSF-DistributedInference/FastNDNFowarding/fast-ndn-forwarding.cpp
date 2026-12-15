// FastNDNFowarding: a local NDN face hub over Unix stream sockets.
//
// The socket protocol is the same raw NDN-TLV stream that ndn-cxx uses for
// unix:// faces: top-level Interest/Data blocks are concatenated without an
// extra length prefix or NDNLPv2 framing. This process parses only the TLV
// length so it can forward each complete frame unchanged to every other
// connected face. It never decodes, re-encodes, signs or inspects NDN names.
//
// Performance choices:
// - one epoll/poll loop avoids thread switches and inter-thread queues;
// - received bytes are read directly into the connection buffer;
// - the same buffer is handed to send() for every destination (one kernel
//   copy per destination, no intermediate application copy);
// - blocking local Unix sends are used to keep the path allocation-free and
//   simple; two-provider EP-2 sockets normally drain immediately;
// - normal operation emits no log. One timing summary is printed only when
//   --timing is explicitly requested.

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr std::size_t READ_CHUNK = 64U * 1024U;
constexpr std::size_t MAX_FRAME = 64U * 1024U * 1024U;
constexpr std::size_t MAX_CLIENTS = 64;

volatile sig_atomic_t gStop = 0;

void
onSignal(int)
{
  gStop = 1;
}

std::uint64_t
nowNs()
{
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

enum class ParseResult { Complete, NeedMore, Invalid };

// Read an NDN-TLV variable-length integer (1, 3, 5, or 9 bytes).
bool
readVar(const std::uint8_t* data, std::size_t size, std::size_t& pos,
        std::uint64_t& value)
{
  if (pos >= size)
    return false;
  const std::uint8_t first = data[pos++];
  if (first < 252) {
    value = first;
    return true;
  }
  const std::size_t extra = first == 253 ? 2U : first == 254 ? 4U : 8U;
  if (size - pos < extra)
    return false;
  std::uint64_t result = 0;
  for (std::size_t i = 0; i < extra; ++i)
    result = (result << 8) | data[pos++];
  value = result;
  return true;
}

ParseResult
parseTlv(const std::uint8_t* data, std::size_t size, std::size_t& total,
         std::uint64_t& type)
{
  std::size_t pos = 0;
  if (!readVar(data, size, pos, type))
    return ParseResult::NeedMore;
  std::uint64_t valueSize = 0;
  if (!readVar(data, size, pos, valueSize))
    return ParseResult::NeedMore;
  if (valueSize > MAX_FRAME ||
      valueSize > std::numeric_limits<std::size_t>::max() - pos)
    return ParseResult::Invalid;
  total = pos + static_cast<std::size_t>(valueSize);
  if (size < total)
    return ParseResult::NeedMore;
  return ParseResult::Complete;
}

bool
sendAll(int fd, const std::uint8_t* data, std::size_t size)
{
  while (size > 0) {
    const ssize_t n = send(fd, data, size, MSG_NOSIGNAL);
    if (n > 0) {
      data += n;
      size -= static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      // Local Unix sockets normally accept the whole small NDN frame. Keep
      // the blocking contract; only a transient interruption loops.
      continue;
    }
    return false;
  }
  return true;
}

struct Client
{
  int fd = -1;
  std::vector<std::uint8_t> rx;
  bool dead = false;
};

struct Timing
{
  std::uint64_t count = 0;
  std::uint64_t minNs = ~std::uint64_t{0};
  std::uint64_t maxNs = 0;
  long double sumNs = 0;

  void
  add(std::uint64_t value)
  {
    ++count;
    minNs = std::min(minNs, value);
    maxNs = std::max(maxNs, value);
    sumNs += static_cast<long double>(value);
  }
};

void
printTiming(const char* label, const Timing& t)
{
  if (t.count == 0)
    return;
  std::fprintf(stderr,
               "FASTNDNFORWARDING_TIMING %s count=%llu min_us=%.3f mean_us=%.3f max_us=%.3f\n",
               label, static_cast<unsigned long long>(t.count),
               static_cast<double>(t.minNs) / 1000.0,
               static_cast<double>(t.sumNs / t.count) / 1000.0,
               static_cast<double>(t.maxNs) / 1000.0);
}

std::string
stripUnixUri(std::string path)
{
  static const std::string prefix = "unix://";
  if (path.compare(0, prefix.size(), prefix) == 0)
    path.erase(0, prefix.size());
  return path;
}

} // namespace

int
main(int argc, char** argv)
{
  std::string socketPath = "/tmp/fast-ndn-forwarding.sock";
  bool timing = false;
  std::uint64_t durationMs = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--socket" || arg == "-s") {
      if (++i >= argc) {
        std::fprintf(stderr, "missing socket path\n");
        return 2;
      }
      socketPath = argv[i];
    }
    else if (arg == "--timing") {
      timing = true;
    }
    else if (arg == "--duration") {
      if (++i >= argc) {
        std::fprintf(stderr, "missing duration\n");
        return 2;
      }
      char* end = nullptr;
      const unsigned long seconds = std::strtoul(argv[i], &end, 10);
      if (end == argv[i] || *end != '\0' || seconds == 0) {
        std::fprintf(stderr, "invalid duration\n");
        return 2;
      }
      durationMs = static_cast<std::uint64_t>(seconds) * 1000U;
    }
    else if (arg == "--help" || arg == "-h") {
      std::fprintf(stderr,
                   "usage: fast-ndn-forwarding [--socket PATH] [--timing] [--duration SECONDS]\n");
      return 0;
    }
    else if (arg.size() > 0 && arg[0] != '-') {
      socketPath = arg;
    }
    else {
      std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
      return 2;
    }
  }
  socketPath = stripUnixUri(socketPath);
  if (socketPath.size() >= sizeof(sockaddr_un::sun_path)) {
    std::fprintf(stderr, "socket path is too long\n");
    return 2;
  }

  struct sigaction action{};
  action.sa_handler = onSignal;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);

  const int listenFd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listenFd < 0) {
    std::fprintf(stderr, "socket: %s\n", std::strerror(errno));
    return 1;
  }
  const int listenFlags = fcntl(listenFd, F_GETFL, 0);
  if (listenFlags < 0 || fcntl(listenFd, F_SETFL, listenFlags | O_NONBLOCK) < 0) {
    std::fprintf(stderr, "fcntl: %s\n", std::strerror(errno));
    close(listenFd);
    return 1;
  }
  unlink(socketPath.c_str());
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, socketPath.c_str(), socketPath.size() + 1);
  if (bind(listenFd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
      listen(listenFd, 16) != 0) {
    std::fprintf(stderr, "bind/listen %s: %s\n", socketPath.c_str(), std::strerror(errno));
    close(listenFd);
    return 1;
  }

  std::vector<std::unique_ptr<Client>> clients;
  Timing dataTiming;
  Timing interestTiming;
  Timing otherTiming;
  const auto started = std::chrono::steady_clock::now();

  while (!gStop) {
    if (durationMs != 0 &&
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - started).count() >=
          static_cast<long long>(durationMs)) {
      break;
    }

    std::vector<pollfd> fds;
    fds.reserve(1 + clients.size());
    fds.push_back({listenFd, POLLIN, 0});
    for (const auto& client : clients)
      fds.push_back({client->fd, static_cast<short>(client->dead ? 0 : POLLIN), 0});

    const int ready = poll(fds.data(), fds.size(), 100);
    if (ready < 0) {
      if (errno == EINTR)
        continue;
      std::fprintf(stderr, "poll: %s\n", std::strerror(errno));
      break;
    }

    if (fds[0].revents & POLLIN) {
      while (true) {
        const int fd = accept(listenFd, nullptr, nullptr);
        if (fd < 0) {
          if (errno == EINTR)
            continue;
          break;
        }
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        if (clients.size() >= MAX_CLIENTS) {
          close(fd);
          continue;
        }
        int buffer = 1 << 20;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
        auto client = std::make_unique<Client>();
        client->fd = fd;
        clients.push_back(std::move(client));
      }
    }

    for (std::size_t index = 0; index < clients.size(); ++index) {
      Client& source = *clients[index];
      if (source.dead)
        continue;
      if ((index + 1 < fds.size()) && (fds[index + 1].revents & (POLLERR | POLLHUP | POLLNVAL))) {
        source.dead = true;
        continue;
      }
      if ((index + 1 >= fds.size()) || !(fds[index + 1].revents & POLLIN))
        continue;

      const std::size_t oldSize = source.rx.size();
      source.rx.resize(oldSize + READ_CHUNK);
      const ssize_t received = recv(source.fd, source.rx.data() + oldSize, READ_CHUNK, 0);
      if (received <= 0) {
        source.rx.resize(oldSize);
        if (received < 0 && errno == EINTR)
          continue;
        source.dead = true;
        continue;
      }
      source.rx.resize(oldSize + static_cast<std::size_t>(received));

      std::size_t offset = 0;
      while (offset < source.rx.size()) {
        std::size_t total = 0;
        std::uint64_t type = 0;
        const ParseResult parsed = parseTlv(source.rx.data() + offset,
                                            source.rx.size() - offset,
                                            total, type);
        if (parsed == ParseResult::NeedMore)
          break;
        if (parsed == ParseResult::Invalid) {
          source.dead = true;
          break;
        }

        const std::uint64_t beginNs = timing ? nowNs() : 0;
        bool forwarded = false;
        for (std::size_t destination = 0; destination < clients.size(); ++destination) {
          if (destination == index || clients[destination]->dead)
            continue;
          if (sendAll(clients[destination]->fd, source.rx.data() + offset, total))
            forwarded = true;
          else
            clients[destination]->dead = true;
        }
        if (timing && forwarded) {
          const std::uint64_t elapsed = nowNs() - beginNs;
          if (type == 6)
            dataTiming.add(elapsed);
          else if (type == 5)
            interestTiming.add(elapsed);
          else
            otherTiming.add(elapsed);
        }
        offset += total;
      }
      if (offset != 0)
        source.rx.erase(source.rx.begin(), source.rx.begin() + offset);
    }

    clients.erase(std::remove_if(clients.begin(), clients.end(),
                                 [](const std::unique_ptr<Client>& client) {
                                   if (!client->dead)
                                     return false;
                                   close(client->fd);
                                   return true;
                                 }),
                  clients.end());
  }

  for (const auto& client : clients)
    close(client->fd);
  close(listenFd);
  unlink(socketPath.c_str());

  if (timing) {
    // One bounded summary only when explicitly enabled; no per-packet log.
    std::fprintf(stderr,
                 "FASTNDNFORWARDING_TIMING_BEGIN\n");
    printTiming("DATA", dataTiming);
    printTiming("INTEREST", interestTiming);
    if (otherTiming.count != 0)
      printTiming("OTHER", otherTiming);
    std::fprintf(stderr,
                 "FASTNDNFORWARDING_TIMING_END\n");
  }
  return 0;
}
