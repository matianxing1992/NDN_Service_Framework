// FastNDNFowarding: a local NDN face hub over Unix stream sockets.
//
// The socket protocol is the same raw NDN-TLV stream that ndn-cxx uses for
// unix:// faces: top-level Interest/Data blocks are concatenated without an
// extra length prefix or NDNLPv2 framing. This process parses only the TLV
// length so it can forward each complete frame unchanged to every other
// connected face. It never decodes, re-encodes, signs or inspects NDN names.
//
// Performance choices:
// - a fixed worker pool (default 2) owns connection input buffers and does
//   frame parsing/forwarding without per-packet threads or queues;
// - received bytes are read directly into the connection buffer;
// - the same buffer is handed to send() for every destination (one kernel
//   copy per destination, no intermediate application copy);
// - normal operation emits no log. One timing summary is printed only when
//   --timing is explicitly requested.

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr std::size_t READ_CHUNK = 64U * 1024U;
constexpr std::size_t MAX_FRAME = 64U * 1024U * 1024U;
constexpr std::size_t MAX_CLIENTS = 64;
constexpr unsigned DEFAULT_WORKERS = 2;

volatile sig_atomic_t gSignalStop = 0;
std::atomic<bool> gStop{false};

void
onSignal(int)
{
  gSignalStop = 1;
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
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
      continue;
    return false;
  }
  return true;
}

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

struct Client
{
  int fd = -1;
  std::vector<std::uint8_t> rx;
  std::atomic<bool> dead{false};
};

std::mutex gClientsMutex;
std::vector<std::shared_ptr<Client>> gClients;
std::mutex gTimingMutex;
Timing gDataTiming;
Timing gInterestTiming;
Timing gOtherTiming;
bool gTiming = false;

void
recordTiming(std::uint64_t type, std::uint64_t elapsed)
{
  std::lock_guard<std::mutex> lock(gTimingMutex);
  if (type == 6)
    gDataTiming.add(elapsed);
  else if (type == 5)
    gInterestTiming.add(elapsed);
  else
    gOtherTiming.add(elapsed);
}

struct Worker
{
  int wakeFd = -1;
  std::mutex pendingMutex;
  std::vector<std::shared_ptr<Client>> pending;
  std::vector<std::shared_ptr<Client>> owned;
  std::thread thread;
};

void
wakeWorker(Worker& worker)
{
  const std::uint64_t one = 1;
  const ssize_t ignored = write(worker.wakeFd, &one, sizeof(one));
  (void) ignored;
}

void
drainWake(int fd)
{
  std::uint64_t value = 0;
  while (read(fd, &value, sizeof(value)) == static_cast<ssize_t>(sizeof(value))) {}
}

void
processClient(Client& source)
{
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
      source.dead.store(true);
      break;
    }

    const std::uint64_t beginNs = gTiming ? nowNs() : 0;
    bool forwarded = false;
    {
      std::lock_guard<std::mutex> lock(gClientsMutex);
      for (const auto& destination : gClients) {
        if (destination.get() == &source || destination->dead.load())
          continue;
        if (sendAll(destination->fd, source.rx.data() + offset, total))
          forwarded = true;
        else
          destination->dead.store(true);
      }
    }
    if (gTiming && forwarded)
      recordTiming(type, nowNs() - beginNs);
    offset += total;
  }
  if (offset != 0)
    source.rx.erase(source.rx.begin(), source.rx.begin() + offset);
}

void
workerLoop(Worker& worker)
{
  std::vector<pollfd> fds;
  while (!gStop.load()) {
    {
      std::lock_guard<std::mutex> lock(worker.pendingMutex);
      for (auto& client : worker.pending)
        worker.owned.push_back(std::move(client));
      worker.pending.clear();
    }
    drainWake(worker.wakeFd);

    fds.clear();
    fds.reserve(1 + worker.owned.size());
    fds.push_back({worker.wakeFd, POLLIN, 0});
    for (const auto& client : worker.owned)
      fds.push_back({client->fd, POLLIN, 0});

    const int ready = poll(fds.data(), fds.size(), 50);
    if (ready < 0 && errno != EINTR) {
      gStop.store(true);
      break;
    }
    if (ready > 0 && (fds[0].revents & POLLIN))
      drainWake(worker.wakeFd);

    for (std::size_t index = 0; index < worker.owned.size(); ++index) {
      Client& client = *worker.owned[index];
      if (client.dead.load())
        continue;
      const short revents = index + 1 < fds.size() ? fds[index + 1].revents : 0;
      if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
        client.dead.store(true);
        continue;
      }
      if (!(revents & POLLIN))
        continue;

      const std::size_t oldSize = client.rx.size();
      client.rx.resize(oldSize + READ_CHUNK);
      const ssize_t received = recv(client.fd, client.rx.data() + oldSize,
                                    READ_CHUNK, 0);
      if (received <= 0) {
        client.rx.resize(oldSize);
        if (received < 0 && errno == EINTR)
          continue;
        client.dead.store(true);
        continue;
      }
      client.rx.resize(oldSize + static_cast<std::size_t>(received));
      processClient(client);
    }

    for (auto it = worker.owned.begin(); it != worker.owned.end();) {
      if (!(*it)->dead.load()) {
        ++it;
        continue;
      }
      {
        std::lock_guard<std::mutex> lock(gClientsMutex);
        gClients.erase(std::remove(gClients.begin(), gClients.end(), *it),
                       gClients.end());
        close((*it)->fd);
      }
      it = worker.owned.erase(it);
    }
  }

  std::lock_guard<std::mutex> lock(gClientsMutex);
  for (const auto& client : worker.owned) {
    gClients.erase(std::remove(gClients.begin(), gClients.end(), client),
                   gClients.end());
    close(client->fd);
  }
}

void
printTiming(const char* label, const Timing& timing)
{
  if (timing.count == 0)
    return;
  std::fprintf(stderr,
               "FASTNDNFORWARDING_TIMING %s count=%llu min_us=%.3f mean_us=%.3f max_us=%.3f\n",
               label, static_cast<unsigned long long>(timing.count),
               static_cast<double>(timing.minNs) / 1000.0,
               static_cast<double>(timing.sumNs / timing.count) / 1000.0,
               static_cast<double>(timing.maxNs) / 1000.0);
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
  unsigned workersCount = DEFAULT_WORKERS;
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
    else if (arg == "--workers" || arg == "-w") {
      if (++i >= argc) {
        std::fprintf(stderr, "missing worker count\n");
        return 2;
      }
      char* end = nullptr;
      const unsigned long parsed = std::strtoul(argv[i], &end, 10);
      if (end == argv[i] || *end != '\0' || parsed == 0 || parsed > 32) {
        std::fprintf(stderr, "invalid worker count\n");
        return 2;
      }
      workersCount = static_cast<unsigned>(parsed);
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
                   "usage: fast-ndn-forwarding [--socket PATH] [--workers N] [--timing] [--duration SECONDS]\n");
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

  gTiming = timing;
  std::vector<std::unique_ptr<Worker>> workers;
  workers.reserve(workersCount);
  for (unsigned index = 0; index < workersCount; ++index) {
    auto worker = std::make_unique<Worker>();
    worker->wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (worker->wakeFd < 0) {
      std::fprintf(stderr, "eventfd: %s\n", std::strerror(errno));
      for (auto& created : workers) {
        gStop.store(true);
        wakeWorker(*created);
        if (created->thread.joinable())
          created->thread.join();
        if (created->wakeFd >= 0)
          close(created->wakeFd);
      }
      close(listenFd);
      unlink(socketPath.c_str());
      return 1;
    }
    Worker* const raw = worker.get();
    workers.push_back(std::move(worker));
    raw->thread = std::thread([raw] { workerLoop(*raw); });
  }

  const auto started = std::chrono::steady_clock::now();
  unsigned nextWorker = 0;
  while (!gStop.load()) {
    if (gSignalStop != 0) {
      gStop.store(true);
      break;
    }
    if (durationMs != 0 &&
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - started).count() >=
          static_cast<long long>(durationMs)) {
      gStop.store(true);
      break;
    }

    pollfd listener{listenFd, POLLIN, 0};
    const int ready = poll(&listener, 1, 100);
    if (ready < 0 && errno != EINTR)
      break;
    if (ready <= 0 || !(listener.revents & POLLIN))
      continue;

    while (!gStop.load()) {
      const int fd = accept(listenFd, nullptr, nullptr);
      if (fd < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      {
        std::lock_guard<std::mutex> lock(gClientsMutex);
        if (gClients.size() >= MAX_CLIENTS) {
          close(fd);
          continue;
        }
      }
      int buffer = 1 << 20;
      setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
      setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
      auto client = std::make_shared<Client>();
      client->fd = fd;
      {
        std::lock_guard<std::mutex> lock(gClientsMutex);
        gClients.push_back(client);
      }
      Worker& target = *workers[nextWorker];
      nextWorker = (nextWorker + 1) % workersCount;
      {
        std::lock_guard<std::mutex> lock(target.pendingMutex);
        target.pending.push_back(std::move(client));
      }
      wakeWorker(target);
    }
  }

  gStop.store(true);
  close(listenFd);
  for (auto& worker : workers)
    wakeWorker(*worker);
  for (auto& worker : workers) {
    if (worker->thread.joinable())
      worker->thread.join();
  }
  {
    std::lock_guard<std::mutex> lock(gClientsMutex);
    for (const auto& client : gClients)
      close(client->fd);
    gClients.clear();
  }
  for (auto& worker : workers) {
    if (worker->wakeFd >= 0)
      close(worker->wakeFd);
  }
  unlink(socketPath.c_str());

  if (timing) {
    std::lock_guard<std::mutex> lock(gTimingMutex);
    printTiming("DATA", gDataTiming);
    printTiming("INTEREST", gInterestTiming);
    if (gOtherTiming.count != 0)
      printTiming("OTHER", gOtherTiming);
  }
  return 0;
}
