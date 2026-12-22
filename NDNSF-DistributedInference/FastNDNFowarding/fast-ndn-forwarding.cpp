// NDN-TLV forwarding over Unix streams or connected UDP faces. The legacy shared socket is
// a hub. In routed mode each private socket identifies one Producer prefix.
// The endpoints still own object validation, trust, and service permission.

#include <ndn-cxx/interest.hpp>
#include <ndn-cxx/meta-info.hpp>
#include <ndn-cxx/mgmt/control-response.hpp>
#include <ndn-cxx/mgmt/nfd/control-command.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/util/sha256.hpp>

#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <memory>
#include <sstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr std::size_t READ_CHUNK = 64U * 1024U;
constexpr std::size_t MAX_FRAME = 64U * 1024U * 1024U;
constexpr std::size_t MAX_CLIENTS = 64;
constexpr std::size_t MAX_PENDING = 1024;
constexpr std::size_t MAX_BACKLOG = 4U * 1024U * 1024U;
constexpr unsigned DEFAULT_WORKERS = 2;

static_assert(std::atomic<sig_atomic_t>::is_always_lock_free);
std::atomic<sig_atomic_t> gSignalStop{0};

void
onSignal(int)
{
  gSignalStop = 1;
}

enum class ParseResult { COMPLETE, NEED_MORE, INVALID };

struct Frame
{
  std::uint32_t type = 0;
  std::string_view wire;
  std::string_view value;
};

ParseResult
parseTlv(std::string_view input, Frame& frame, std::size_t limit)
{
  const auto* pos = reinterpret_cast<const std::uint8_t*>(input.data());
  const auto* end = pos + input.size();
  std::uint64_t type = 0;
  std::uint64_t length = 0;
  if (!ndn::tlv::readVarNumber(pos, end, type) || !ndn::tlv::readVarNumber(pos, end, length))
    return ParseResult::NEED_MORE;
  const auto header = input.size() - static_cast<std::size_t>(end - pos);
  if (type == 0 || type > UINT32_MAX ||
      header != ndn::tlv::sizeOfVarNumber(type) + ndn::tlv::sizeOfVarNumber(length) ||
      header > limit || length > limit - header)
    return ParseResult::INVALID;
  if (length > static_cast<std::size_t>(end - pos))
    return ParseResult::NEED_MORE;
  frame = {static_cast<std::uint32_t>(type), input.substr(0, header + length),
           input.substr(header, length)};
  return ParseResult::COMPLETE;
}

// Only exact, unfragmented Interests are routed on the tensor sockets.
std::chrono::milliseconds
getLifetime(std::string_view fields)
{
  auto result = std::chrono::milliseconds(ndn::DEFAULT_INTEREST_LIFETIME.count());
  bool seen = false;
  while (!fields.empty()) {
    Frame field;
    if (parseTlv(fields, field, ndn::MAX_NDN_PACKET_SIZE) != ParseResult::COMPLETE)
      return 0ms;
    if (field.type == ndn::tlv::InterestLifetime) {
      const auto n = field.value.size();
      if (seen || (n != 1 && n != 2 && n != 4 && n != 8))
        return 0ms;
      seen = true;
      const auto* pos = reinterpret_cast<const std::uint8_t*>(field.value.data());
      const auto ms = ndn::tlv::readNonNegativeInteger(n, pos, pos + n);
      if (ms > 3600000)
        return 0ms;
      result = std::chrono::milliseconds(ms);
    }
    else if (!(field.type == ndn::tlv::MustBeFresh && field.value.empty()) &&
             !(field.type == ndn::tlv::Nonce && field.value.size() == 4)) {
      return 0ms;
    }
    fields.remove_prefix(field.wire.size());
  }
  return result;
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

struct Client;

using Digest = std::array<std::uint8_t, ndn::util::Sha256::DIGEST_SIZE>;

bool
splitDigest(std::string_view& components, std::optional<Digest>& digest)
{
  // The implicit digest is present in the Interest full name only. Check
  // component boundaries so that a suffix inside a binary label is opaque.
  auto remaining = components;
  while (!remaining.empty()) {
    Frame component;
    if (parseTlv(remaining, component, ndn::MAX_NDN_PACKET_SIZE) != ParseResult::COMPLETE)
      return false;
    remaining.remove_prefix(component.wire.size());
    if (component.type == ndn::tlv::ImplicitSha256DigestComponent) {
      if (!remaining.empty() || component.value.size() != ndn::util::Sha256::DIGEST_SIZE)
        return false;
      std::memcpy(digest.emplace().data(), component.value.data(), component.value.size());
      components.remove_suffix(component.wire.size());
    }
  }
  return !components.empty();
}

struct Waiter
{
  std::weak_ptr<Client> face;
  Clock::time_point expires;
  std::optional<Digest> digest;
};

struct Worker
{
  int wakeFd = -1;
  std::mutex pendingMutex;
  std::vector<std::shared_ptr<Client>> pending;
  std::vector<std::shared_ptr<Client>> owned;
  std::thread thread;

  void
  wake()
  {
    const std::uint64_t one = 1;
    while (write(wakeFd, &one, sizeof(one)) < 0 && errno == EINTR) {
    }
  }
};

struct Client
{
  Client(int socket, Worker* owner, std::size_t queueLimit)
    : fd(socket)
    , worker(owner)
    , limit(queueLimit)
  {
  }

  ~Client()
  {
    close(fd);
  }

  // Only the destination lock is held across send. On backpressure the
  // owner polls for POLLOUT and drains the unsent suffix before new frames.
  void
  writeLocked(std::string_view& wire)
  {
    while (!wire.empty() && !dead) {
      const auto n = send(fd, wire.data(), wire.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
      if (n > 0)
        wire.remove_prefix(static_cast<std::size_t>(n));
      else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return;
      else if (n == 0 || errno != EINTR)
        dead = true;
    }
  }

  void
  flush()
  {
    std::lock_guard<std::mutex> lock(mutex);
    std::string_view remaining(backlog);
    remaining.remove_prefix(consumed);
    writeLocked(remaining);
    if (remaining.empty()) {
      backlog.clear();
      consumed = 0;
    }
    else {
      consumed = backlog.size() - remaining.size();
    }
  }

  bool
  forwardLocked(std::string_view wire, bool batchStream = false)
  {
    if (dead)
      return false;
    if (limit == 0) {
      // Datagram boundaries must survive backpressure. A failed send is
      // recovered by the consumer's ordinary Interest retransmission.
      ssize_t n;
      do {
        n = send(fd, wire.data(), wire.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
      } while (n < 0 && errno == EINTR);
      if (n != static_cast<ssize_t>(wire.size())) {
        ++dropped;
        return false;
      }
      ++sentPackets;
      return true;
    }
    const bool direct = !batchStream && backlog.empty();
    if (direct)
      writeLocked(wire);
    if (dead || wire.empty())
      return !dead;
    if (backlog.size() + wire.size() > limit && consumed != 0) {
      backlog.erase(0, consumed);
      consumed = 0;
    }
    if (backlog.size() + wire.size() > limit)
      dead = true;
    else
      backlog.append(wire);
    if (worker && (direct || dead))
      worker->wake();
    return !dead;
  }

  bool
  forward(std::string_view wire)
  {
    std::lock_guard<std::mutex> lock(mutex);
    return forwardLocked(wire);
  }

  void
  sweepLocked(Clock::time_point now)
  {
    for (auto it = pending.begin(); it != pending.end();) {
      if (it->second.expires <= now || it->second.face.expired())
        it = pending.erase(it);
      else
        ++it;
    }
    nextSweep = now + 50ms;
  }

  bool
  request(const std::shared_ptr<Client>& from, std::string_view components, std::string_view wire,
          std::chrono::milliseconds lifetime)
  {
    std::optional<Digest> digest;
    if (!splitDigest(components, digest))
      return false;
    std::string name(components);
    std::lock_guard<std::mutex> lock(mutex);
    const auto now = Clock::now();
    if (pending.size() >= MAX_PENDING && now >= nextSweep)
      sweepLocked(now);
    auto range = pending.equal_range(name);
    bool aggregate = false;
    for (auto it = range.first; it != range.second; ++it) {
      if (it->second.digest != digest)
        continue;
      if (it->second.face.lock() == from) {
        it->second.expires = now + lifetime;
        return forwardLocked(wire);
      }
      // UDP has fixed faces and no Content Store. All matches require
      // original Data. Preserve same-face retry forwarding.
      if (!worker && it->second.expires > now)
        aggregate = true;
    }
    if (pending.size() >= MAX_PENDING || (!aggregate && !forwardLocked(wire)))
      return false;
    if (aggregate)
      ++aggregated;
    pending.emplace(std::move(name), Waiter{from, now + lifetime, digest});
    return true;
  }

  bool
  reply(const std::string& name, std::string_view wire)
  {
    // Consume the exact match once. Never hold two Client locks at once.
    std::shared_ptr<Client> first;
    std::vector<std::shared_ptr<Client>> others;
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto range = pending.equal_range(name);
      if (range.first == range.second)
        return false;
      ndn::ConstBufferPtr digest;
      const auto now = Clock::now();
      for (auto it = range.first; it != range.second;) {
        const auto& waiter = it->second;
        auto face = waiter.face.lock();
        if (face && waiter.expires > now) {
          if (waiter.digest) {
            if (!digest) {
              digest = ndn::util::Sha256::computeDigest(
                {reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size()});
            }
            if (!std::equal(digest->begin(), digest->end(), waiter.digest->begin())) {
              ++it;
              continue;
            }
          }
          if (!first)
            first = std::move(face);
          else if (first != face && std::find(others.begin(), others.end(), face) == others.end())
            others.push_back(std::move(face));
        }
        it = pending.erase(it);
      }
    }
    bool sent = first && first->forward(wire);
    for (const auto& face : others)
      sent |= face->forward(wire);
    return sent;
  }

  int fd;
  Worker* worker; // Stream owner, unused for datagrams.
  std::uint64_t sentPackets = 0;
  std::uint64_t aggregated = 0;
  std::uint64_t dropped = 0;
  const std::size_t limit;
  std::atomic<bool> dead{false};
  std::vector<char> rx;
  std::size_t used = 0;
  std::mutex mutex;
  std::string backlog;
  std::size_t consumed = 0;
  std::unordered_multimap<std::string, Waiter> pending;
  Clock::time_point nextSweep{};
};

template<typename Handler>
void
receiveStream(Client& source, std::size_t limit, Handler handle)
{
  if (source.rx.size() == source.used)
    source.rx.resize(source.used + READ_CHUNK);
  const auto received = recv(source.fd, source.rx.data() + source.used,
                             source.rx.size() - source.used, MSG_DONTWAIT);
  if (received <= 0) {
    if (received == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK))
      source.dead = true;
    return;
  }
  source.used += static_cast<std::size_t>(received);
  std::string_view input(source.rx.data(), source.used);
  while (!input.empty()) {
    Frame packet;
    const auto result = parseTlv(input, packet, limit);
    if (result == ParseResult::NEED_MORE)
      break;
    if (result == ParseResult::INVALID) {
      source.dead = true;
      break;
    }

    handle(packet);
    input.remove_prefix(packet.wire.size());
  }
  if (input.size() != source.used && !input.empty())
    std::memmove(source.rx.data(), input.data(), input.size());
  source.used = input.size();
}

struct Listener
{
  std::string path;
  std::string peer;
  std::string prefix;
  std::mutex mutex;
  std::weak_ptr<Client> active;
  int fd = -1;

  ~Listener()
  {
    if (fd >= 0) {
      close(fd);
      unlink(path.c_str());
    }
  }
};

struct Forwarder
{
  bool timing = false;
  bool pollAfterRead = false;
  std::atomic<bool> stop{false};
  std::mutex clientsMutex;
  std::vector<std::shared_ptr<Client>> clients;
  std::vector<std::unique_ptr<Listener>> listeners;
  std::mutex timingMutex;
  Timing dataTiming;
  Timing interestTiming;
  Timing otherTiming;

  bool
  routed() const
  {
    return !listeners.front()->prefix.empty();
  }

  bool
  route(const std::shared_ptr<Client>& source, const Frame& packet)
  {
    if (!routed()) {
      std::vector<std::shared_ptr<Client>> destinations;
      {
        std::lock_guard<std::mutex> lock(clientsMutex);
        destinations = clients;
      }
      bool sent = false;
      for (const auto& client : destinations) {
        if (client != source)
          sent |= client->forward(packet.wire);
      }
      return sent;
    }

    Frame name;
    if (parseTlv(packet.value, name, ndn::MAX_NDN_PACKET_SIZE) != ParseResult::COMPLETE ||
        name.type != ndn::tlv::Name || name.value.empty())
      return false;
    if (packet.type == ndn::tlv::Data)
      return source->reply(std::string(name.value), packet.wire);
    if (packet.type != ndn::tlv::Interest)
      return false;
    const auto lifetime = getLifetime(packet.value.substr(name.wire.size()));
    if (lifetime == 0ms)
      return false;

    // Prefixes are complete wire components, sorted longest first. A missing
    // Producer cannot fall through to a shorter prefix.
    for (const auto& listener : listeners) {
      if (name.value.compare(0, listener->prefix.size(), listener->prefix) != 0)
        continue;
      std::shared_ptr<Client> to;
      {
        std::lock_guard<std::mutex> lock(listener->mutex);
        to = listener->active.lock();
      }
      return to && to != source &&
             to->request(source, name.value, packet.wire, lifetime);
    }
    return false;
  }

  void
  receive(const std::shared_ptr<Client>& client)
  {
    receiveStream(*client, routed() ? ndn::MAX_NDN_PACKET_SIZE : MAX_FRAME + 18,
                  [&](const Frame& packet) {
      const auto start = timing ? Clock::now() : Clock::time_point{};
      if (route(client, packet) && timing) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
          Clock::now() - start);
        std::lock_guard<std::mutex> lock(timingMutex);
        auto& stats = packet.type == ndn::tlv::Data ? dataTiming :
                      packet.type == ndn::tlv::Interest ? interestTiming : otherTiming;
        stats.add(elapsed.count());
      }
    });
  }

  void
  run(Worker& worker)
  {
    std::vector<pollfd> fds;
    Clock::time_point pollUntil{};
    while (!stop) {
      std::uint64_t value;
      while (read(worker.wakeFd, &value, sizeof(value)) > 0) {
      }
      {
        std::lock_guard<std::mutex> lock(worker.pendingMutex);
        for (auto& client : worker.pending)
          worker.owned.push_back(std::move(client));
        worker.pending.clear();
      }
      fds.clear();
      fds.push_back({worker.wakeFd, POLLIN, 0});
      for (const auto& client : worker.owned) {
        std::lock_guard<std::mutex> lock(client->mutex);
        if (!client->pending.empty() && Clock::now() >= client->nextSweep)
          client->sweepLocked(Clock::now());
        const short events = client->backlog.empty() ? POLLIN : POLLIN | POLLOUT;
        fds.push_back({client->fd, events, 0});
      }
      // Already active clients often have more segments in flight. Keep the
      // wake fd and backpressure events in the same poll set during the burst.
      int ready;
      if (pollAfterRead && Clock::now() < pollUntil) {
        do {
          ready = poll(fds.data(), fds.size(), 0);
        } while (ready == 0 && Clock::now() < pollUntil && !stop);
      }
      else {
        ready = poll(fds.data(), fds.size(), 50);
      }
      if (ready < 0) {
        if (errno == EINTR)
          continue;
        stop = true;
        break;
      }
      for (std::size_t i = 0; i < worker.owned.size(); ++i) {
        const auto& client = worker.owned[i];
        const auto events = fds[i + 1].revents;
        if (client->dead)
          continue;
        if (events & POLLIN) {
          if (pollAfterRead)
            pollUntil = Clock::now() + 1ms;
          receive(client);
        }
        else if (events & (POLLERR | POLLHUP | POLLNVAL))
          client->dead = true;
        if (events & POLLOUT)
          client->flush();
      }
      for (auto it = worker.owned.begin(); it != worker.owned.end();) {
        if (!(*it)->dead) {
          ++it;
          continue;
        }
        std::lock_guard<std::mutex> lock(clientsMutex);
        clients.erase(std::remove(clients.begin(), clients.end(), *it), clients.end());
        it = worker.owned.erase(it);
      }
    }
  }
};

bool
parseEndpoint(const std::string& text, sockaddr_in& endpoint)
{
  const auto colon = text.find(':');
  if (colon == std::string::npos ||
      inet_pton(AF_INET, text.substr(0, colon).c_str(), &endpoint.sin_addr) != 1 ||
      endpoint.sin_addr.s_addr == INADDR_ANY)
    return false;
  std::uint16_t port = 0;
  const auto* end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data() + colon + 1, end, port);
  if (parsed.ec != std::errc{} || parsed.ptr != end || port == 0)
    return false;
  endpoint.sin_family = AF_INET;
  endpoint.sin_port = htons(port);
  return true;
}

std::shared_ptr<Client>
openLink(const std::string& localAddress, const std::string& peerAddress)
{
  sockaddr_in local{}, peer{};
  if (!parseEndpoint(localAddress, local) || !parseEndpoint(peerAddress, peer))
    return nullptr;
  const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0)
    return nullptr;
  auto face = std::make_shared<Client>(fd, nullptr, 0);
  int buffer = 1 << 20;
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
  if (bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0 ||
      connect(fd, reinterpret_cast<sockaddr*>(&peer), sizeof(peer)) != 0) {
    std::perror("UDP face");
    return nullptr;
  }
  return face;
}

// Each connected socket accepts only its configured leaf NFD. The same
// longest-prefix lookup, pending table and exact Data matching serve both modes.
int
runUdp(Forwarder& server, std::chrono::milliseconds duration)
{
  std::vector<pollfd> inputs;
  for (auto& listener : server.listeners) {
    auto face = openLink(listener->path, listener->peer);
    if (!face)
      return 1;
    const int fd = face->fd;
    inputs.push_back({fd, POLLIN, 0});
    listener->active = face;
    server.clients.push_back(std::move(face));
  }
  std::fprintf(stderr, "FASTNDN_UDP_READY faces=%zu\n", inputs.size());
  std::array<char, ndn::MAX_NDN_PACKET_SIZE + 1> bytes;
  std::uint64_t interests = 0, data = 0, invalid = 0;
  const auto start = Clock::now();
  while (!gSignalStop && (!duration.count() || Clock::now() - start < duration)) {
    const int ready = poll(inputs.data(), inputs.size(), 50);
    if (ready < 0 && errno == EINTR)
      continue;
    if (ready < 0)
      return 1;
    const auto now = Clock::now();
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      auto& face = server.clients[i];
      if (!face->pending.empty() && now >= face->nextSweep)
        face->sweepLocked(now);
      if (inputs[i].revents & (POLLERR | POLLHUP | POLLNVAL))
        return 1;
      if (!(inputs[i].revents & POLLIN))
        continue;
      const auto n = recv(face->fd, bytes.data(), bytes.size(), MSG_DONTWAIT);
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
          continue;
        return 1;
      }
      Frame packet;
      const std::string_view wire(bytes.data(), static_cast<std::size_t>(n));
      if (parseTlv(wire, packet, ndn::MAX_NDN_PACKET_SIZE) != ParseResult::COMPLETE ||
          packet.wire.size() != wire.size() ||
          (packet.type != ndn::tlv::Data && packet.type != ndn::tlv::Interest)) {
        ++invalid;
        continue;
      }
      if (server.route(face, packet)) {
        if (packet.type == ndn::tlv::Data)
          ++data;
        else
          ++interests;
      }
    }
  }
  std::uint64_t sent = 0, aggregated = 0, dropped = 0;
  for (const auto& face : server.clients) {
    sent += face->sentPackets;
    aggregated += face->aggregated;
    dropped += face->dropped;
  }
  std::fprintf(stderr, "FASTNDN_UDP interests=%llu data=%llu sent=%llu aggregated=%llu "
                       "dropped=%llu invalid=%llu\n",
               static_cast<unsigned long long>(interests), static_cast<unsigned long long>(data),
               static_cast<unsigned long long>(sent), static_cast<unsigned long long>(aggregated),
               static_cast<unsigned long long>(dropped), static_cast<unsigned long long>(invalid));
  return 0;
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

bool
listenUnix(Listener& listener)
{
  sockaddr_un address{};
  const auto& path = listener.path;
  if (path.empty() || path.size() >= sizeof(address.sun_path)) {
    std::fprintf(stderr, "invalid socket path\n");
    return false;
  }
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    std::fprintf(stderr, "bind %s: %s\n", path.c_str(), std::strerror(errno));
    if (fd >= 0)
      close(fd);
    return false;
  }
  listener.fd = fd;
  if (listen(fd, MAX_CLIENTS) != 0) {
    std::fprintf(stderr, "listen %s: %s\n", path.c_str(), std::strerror(errno));
    return false;
  }
  return true;
}

std::atomic<sig_atomic_t> gSnapshot{0};

void
onSnapshot(int)
{
  gSnapshot = 1;
}

std::string_view
asWire(const ndn::Block& block)
{
  return {reinterpret_cast<const char*>(block.data()), block.size()};
}

ndn::Block
asBlock(std::string_view wire)
{
  return ndn::Block({reinterpret_cast<const uint8_t*>(wire.data()), wire.size()});
}

std::string
componentsOf(const ndn::Name& name)
{
  const auto& block = name.wireEncode();
  return {reinterpret_cast<const char*>(block.value()), block.value_size()};
}

bool
matchesDigest(const std::optional<Digest>& expected, std::string_view wire,
              ndn::ConstBufferPtr& digest)
{
  if (!expected)
    return true;
  if (!digest)
    digest = ndn::util::Sha256::computeDigest(
      {reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size()});
  return std::equal(digest->begin(), digest->end(), expected->begin());
}

// After PIT matching, read only MetaInfo for canonical SHA-256 envelopes.
// The CS retains the original wire. Consumers still authenticate each packet.
std::int64_t
cacheFreshnessMs(const Frame& packet, std::string_view fields)
{
  static const auto digestInfo = ndn::SignatureInfo(ndn::tlv::DigestSha256).wireEncode();
  static const auto macInfo = ndn::SignatureInfo(ndn::tlv::SignatureHmacWithSha256).wireEncode();
  auto take = [&](Frame& field, std::uint32_t type) {
    if (parseTlv(fields, field, ndn::MAX_NDN_PACKET_SIZE) != ParseResult::COMPLETE ||
        field.type != type)
      return false;
    fields.remove_prefix(field.wire.size());
    return true;
  };
  Frame meta, field;
  if (take(meta, ndn::tlv::MetaInfo) && take(field, ndn::tlv::Content) &&
      take(field, ndn::tlv::SignatureInfo) &&
      (field.wire == asWire(digestInfo) || field.wire == asWire(macInfo)) &&
      take(field, ndn::tlv::SignatureValue) && field.value.size() == ndn::util::Sha256::DIGEST_SIZE &&
      fields.empty()) {
    return ndn::MetaInfo(asBlock(meta.wire)).getFreshnessPeriod().count();
  }
  return ndn::Data(asBlock(packet.wire)).getFreshnessPeriod().count();
}

// A single poll loop owns forwarding decisions. Only fixed UDP links can
// delegate sends. Their sockets outlive the send queues.
class FastNode
{
  static constexpr std::size_t MAX_FACES = MAX_CLIENTS * 2;
  static constexpr std::size_t MAX_CACHE_BYTES = 64 * 1024 * 1024;
  using Faces = std::bitset<MAX_FACES>;
  using Wire = std::shared_ptr<const std::string>;

  struct Face
  {
    std::shared_ptr<Client> client;
    std::string peer;
    std::vector<std::pair<std::string, std::string>> prefixes;
    struct Counts
    {
      std::uint64_t interests = 0, data = 0, bytes = 0;
    } in, out;

    bool
    send(std::string_view wire, bool isData, bool batch = false)
    {
      if (!client->forwardLocked(wire, batch))
        return false;
      ++(isData ? out.data : out.interests);
      out.bytes += wire.size();
      return true;
    }
  };

  // Only the poll loop enqueues. It can send unicast directly on an idle queue.
  // The head stays reserved until send returns, including under backpressure.
  class UdpSender
  {
  public:
    UdpSender()
      : m_thread([this] { run(); })
    {
    }

    ~UdpSender()
    {
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
      }
      m_work.notify_one();
      m_thread.join();
    }

    bool
    enqueue(Face& face, std::string_view wire, bool data, bool multicast, const Wire& owner)
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      if (!multicast && m_size == 0)
        return false;
      m_progress.wait(lock, [&] { return m_size < m_queue.size(); });
      auto& item = m_queue[(m_head + m_size) % m_queue.size()];
      item.face = &face;
      item.wire = owner ? owner : std::make_shared<const std::string>(wire);
      item.data = data;
      if (++m_size == 1)
        m_work.notify_one();
      return true;
    }

    void
    drain()
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      m_progress.wait(lock, [&] { return m_size == 0; });
    }

  private:
    void
    run()
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      for (;;) {
        m_work.wait(lock, [&] { return m_stop || m_size != 0; });
        if (m_size == 0)
          return;
        auto item = std::move(m_queue[m_head]);
        lock.unlock();
        item.face->send(*item.wire, item.data);
        item.wire.reset();
        lock.lock();
        m_head = (m_head + 1) % m_queue.size();
        if (--m_size == 0 || m_size == m_queue.size() - 1)
          m_progress.notify_one();
      }
    }

    struct Item
    {
      Face* face;
      Wire wire;
      bool data;
    };
    std::array<Item, 32> m_queue;
    std::size_t m_head = 0, m_size = 0;
    bool m_stop = false;
    std::mutex m_mutex;
    std::condition_variable m_work, m_progress;
    std::thread m_thread;
  };

  struct Pending
  {
    std::size_t requester;
    Faces upstream;
    Clock::time_point expires;
    std::optional<Digest> digest;
    bool fresh;
  };

  using Table = std::unordered_multimap<std::string, Pending>;
  struct Entry
  {
    Wire wire;
    Clock::time_point expires;
    std::list<const std::string*>::iterator position;
  };

public:
  int
  run(int argc, char** argv)
  {
    if (argc < 5 || std::string_view(argv[3]) != "--cs-max-packets")
      return 2;
    m_listener.path = argv[2];
    const char* end = argv[4] + std::strlen(argv[4]);
    const auto cap = std::from_chars(argv[4], end, m_capacity);
    if (cap.ec != std::errc{} || cap.ptr != end || m_capacity > 65536)
      return 2;
    for (int i = 5; i < argc; ++i) {
      const std::string_view arg(argv[i]);
      if (arg == "--multicast" && i + 1 < argc && m_group.empty()) {
        m_group = componentsOf(ndn::Name(argv[++i]));
      }
      else if (arg == "--link" && i + 2 < argc && m_links < MAX_CLIENTS) {
        auto& face = m_faces[m_links++];
        face.peer = argv[i + 2];
        face.client = openLink(argv[i + 1], face.peer);
        if (!face.client)
          return 1;
        i += 2;
      }
      else if (arg == "--prefix" && i + 1 < argc && m_links) {
        ndn::Name name(argv[++i]);
        m_faces[m_links - 1].prefixes.emplace_back(componentsOf(name), name.toUri());
      }
      else {
        return 2;
      }
    }
    m_end = m_links;
    struct sigaction action{};
    sigemptyset(&action.sa_mask);
    action.sa_handler = onSignal;
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    action.sa_handler = onSnapshot;
    sigaction(SIGUSR1, &action, nullptr);
    if (!listenUnix(m_listener))
      return 1;
    if (m_links >= 3) {
      for (auto& sender : m_senders)
        sender = std::make_unique<UdpSender>();
    }
    std::fprintf(stderr, "FASTNDN_NODE_READY links=%zu\n", m_links);
    auto nextSweep = Clock::now();
    while (!gSignalStop) {
      if (gSnapshot.exchange(0)) {
        report();
      }
      if (Clock::now() >= nextSweep) {
        sweep();
        nextSweep = Clock::now() + 50ms;
      }
      pollOnce();
    }
    report();
    return 0;
  }

private:
  void
  pollOnce()
  {
    std::array<pollfd, MAX_FACES + 1> inputs;
    std::array<std::size_t, MAX_FACES + 1> slots;
    inputs[0] = {m_listener.fd, POLLIN, 0};
    std::size_t count = 1;
    for (std::size_t i = 0; i < m_end; ++i) {
      auto& client = m_faces[i].client;
      if (!client)
        continue;
      if (client->dead) {
        sweep(i);
        m_faces[i] = {};
        continue;
      }
      slots[count] = i;
      inputs[count++] = {client->fd, POLLIN, 0};
      if (!client->backlog.empty())
        inputs[count - 1].events |= POLLOUT;
    }
    if (poll(inputs.data(), count, 50) < 0) {
      if (errno == EINTR)
        return;
      throw std::system_error(errno, std::generic_category(), "poll");
    }
    if (inputs[0].revents & POLLIN) {
      const int fd = accept4(m_listener.fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
      if (fd >= 0) {
        auto slot = m_links;
        while (slot < MAX_FACES && m_faces[slot].client)
          ++slot;
        if (slot == MAX_FACES)
          close(fd);
        else {
          m_faces[slot].client = std::make_shared<Client>(fd, nullptr, MAX_BACKLOG);
          m_end = std::max(m_end, slot + 1);
        }
      }
    }
    for (std::size_t j = 1; j < count; ++j) {
      const auto events = inputs[j].revents;
      if (!events)
        continue;
      const auto i = slots[j];
      auto& client = *m_faces[i].client;
      if (events & (POLLERR | POLLHUP | POLLNVAL)) {
        if (i < m_links)
          throw std::runtime_error("UDP link failed");
        client.dead = true;
        continue;
      }
      if (events & POLLOUT)
        client.flush();
      if (!(events & POLLIN))
        continue;
      if (i >= m_links) {
        receiveStream(client, ndn::MAX_NDN_PACKET_SIZE,
                      [&](const Frame& frame) { process(i, frame); });
        continue;
      }
      // Drain one bounded burst per ready link. Never wait to fill it.
      constexpr std::size_t BURST = 8;
      std::array<std::array<char, ndn::MAX_NDN_PACKET_SIZE>, BURST> bytes;
      std::array<iovec, BURST> buffers;
      std::array<mmsghdr, BURST> messages{};
      for (std::size_t n = 0; n < BURST; ++n) {
        buffers[n] = {bytes[n].data(), bytes[n].size()};
        messages[n].msg_hdr.msg_iov = &buffers[n];
        messages[n].msg_hdr.msg_iovlen = 1;
      }
      const auto received = recvmmsg(client.fd, messages.data(), BURST, MSG_DONTWAIT, nullptr);
      m_batchStreams = received > 1 && m_end > m_links;
      for (int n = 0; n < received; ++n) {
        Frame frame;
        std::string_view wire(bytes[n].data(), messages[n].msg_len);
        if (!(messages[n].msg_hdr.msg_flags & MSG_TRUNC) &&
            parseTlv(wire, frame, ndn::MAX_NDN_PACKET_SIZE) == ParseResult::COMPLETE &&
            frame.wire.size() == wire.size())
          process(i, frame);
        else
          ++m_invalid;
      }
      // Reuse the bounded stream queues for this burst only. A short
      // write leaves the suffix for POLLOUT. UDP stays packet-oriented.
      if (m_batchStreams) {
        m_batchStreams = false;
        for (auto slot = m_links; slot < m_end; ++slot) {
          if (m_flush[slot])
            m_faces[slot].client->flush();
        }
        m_flush.reset();
      }
    }
  }

  void
  sweep(std::size_t closing = MAX_FACES)
  {
    const auto now = Clock::now();
    for (auto* table : {&m_exact, &m_prefix}) {
      for (auto it = table->begin(); it != table->end();) {
        auto& p = it->second;
        if (closing != MAX_FACES)
          p.upstream.reset(closing);
        if (p.expires <= now || p.requester == closing || p.upstream.none())
          it = table->erase(it);
        else
          ++it;
      }
    }
  }

  void
  sendTo(std::size_t i, std::string_view wire, bool data, bool multicast = false,
         const Wire& owner = {})
  {
    auto& face = m_faces[i];
    if (i < m_links && m_senders[0] &&
        m_senders[i % m_senders.size()]->enqueue(face, wire, data, multicast, owner))
      return;
    const bool batch = m_batchStreams && i >= m_links;
    if (face.send(wire, data, batch) && batch)
      m_flush.set(i);
  }

  void
  registerPrefix(std::size_t i, const ndn::Name& command)
  {
    using namespace ndn::nfd;
    static const ndn::Name add("/localhost/nfd/rib/register");
    static const ndn::Name remove("/localhost/nfd/rib/unregister");
    if (command.size() < 5 || !(add.isPrefixOf(command) || remove.isPrefixOf(command)))
      return;
    const bool insert = add.isPrefixOf(command);
    ControlParameters p(command[4].blockFromValue());
    if (insert) {
      RibRegisterCommand::validateRequest(p);
      RibRegisterCommand::applyDefaultsToRequest(p);
    }
    else {
      RibUnregisterCommand::validateRequest(p);
      RibUnregisterCommand::applyDefaultsToRequest(p);
    }
    auto& prefixes = m_faces[i].prefixes;
    const auto path = componentsOf(p.getName());
    auto it = std::find_if(prefixes.begin(), prefixes.end(),
                           [&](const auto& row) { return row.first == path; });
    ndn::mgmt::ControlResponse response(200, "OK");
    if (p.getFaceId() != 0 || p.hasExpirationPeriod() || path.empty() ||
        (insert && it == prefixes.end() && prefixes.size() >= MAX_PENDING)) {
      response = ndn::mgmt::ControlResponse(400, "Unsupported registration");
    }
    else {
      if (insert && it == prefixes.end())
        prefixes.emplace_back(path, p.getName().toUri());
      if (!insert && it != prefixes.end())
        prefixes.erase(it);
      response.setBody(p.setFaceId(256 + i).wireEncode());
    }
    ndn::Data data(command);
    data.setContent(response.wireEncode());
    m_keys.sign(data, ndn::signingWithSha256());
    sendTo(i, asWire(data.wireEncode()), true);
  }

  void
  process(std::size_t i, const Frame& packet)
  {
    Frame name;
    const bool data = packet.type == ndn::tlv::Data;
    if ((!data && packet.type != ndn::tlv::Interest) ||
        parseTlv(packet.value, name, ndn::MAX_NDN_PACKET_SIZE) != ParseResult::COMPLETE ||
        name.type != ndn::tlv::Name || name.value.empty()) {
      ++m_invalid;
      return;
    }
    auto& in = m_faces[i].in;
    ++(data ? in.data : in.interests);
    in.bytes += packet.wire.size();
    try {
      static const auto local = componentsOf(ndn::Name("/localhost"));
      if (name.value.substr(0, local.size()) == local) {
        if (!data && i >= m_links)
          registerPrefix(i, ndn::Name(asBlock(name.wire)));
        return;
      }
      if (data)
        reply(i, name, packet);
      else
        request(i, name, packet);
    }
    catch (const std::exception&) {
      ++m_invalid;
    }
  }

  void
  request(std::size_t i, const Frame& name, const Frame& packet)
  {
    auto wire = packet.wire;
    auto fields = packet.value.substr(name.wire.size());
    auto lifetime = getLifetime(fields);
    bool fresh = false, prefix = false, localOnly = false;
    std::optional<ndn::Interest> parsed;
    if (lifetime == 0ms) {
      auto& interest = parsed.emplace(asBlock(wire));
      const auto ms = interest.getInterestLifetime().count();
      if (ms <= 0 || ms > 3600000 || !interest.getForwardingHint().empty())
        return;
      lifetime = std::chrono::milliseconds(ms);
      fresh = interest.getMustBeFresh();
      prefix = interest.getCanBePrefix();
      if (auto hop = interest.getHopLimit()) {
        if (!*hop)
          return;
        localOnly = *hop == 1;
        wire = asWire(interest.setHopLimit(*hop - 1).wireEncode());
      }
    }
    else {
      fresh = !fields.empty() && static_cast<unsigned char>(fields.front()) == ndn::tlv::MustBeFresh;
    }
    auto path = name.value;
    std::optional<Digest> digest;
    if (!splitDigest(path, digest))
      return;
    std::string key(path);
    const auto now = Clock::now();
    if (m_capacity && !prefix) {
      auto it = m_cache.find(key);
      ndn::ConstBufferPtr hash;
      if (it != m_cache.end() && it->second.expires > now &&
          matchesDigest(digest, *it->second.wire, hash)) {
        ++m_hits;
        sendTo(i, *it->second.wire, true, false, it->second.wire);
        return;
      }
      ++m_misses;
    }

    Faces upstream;
    // A more specific local subscription (e.g. an SVS version) inherits
    // multicast next hops. More specific static Producer routes capture.
    Faces inherited;
    std::size_t longest = 0;
    for (std::size_t j = localOnly ? m_links : 0; j < m_end; ++j) {
      if (j == m_links && longest == m_group.size() && path.substr(0, longest) == m_group)
        inherited = upstream;
      for (const auto& row : m_faces[j].prefixes) {
        if (row.first.size() >= longest && path.substr(0, row.first.size()) == row.first) {
          if (longest < row.first.size())
            upstream.reset();
          longest = row.first.size();
          upstream.set(j);
        }
      }
    }
    upstream |= inherited;
    upstream.reset(i);
    if (upstream.none())
      return;
    auto& table = prefix ? m_prefix : m_exact;
    const auto range = table.equal_range(key);
    bool aggregate = false;
    for (auto it = range.first; it != range.second; ++it) {
      auto& p = it->second;
      if (p.digest != digest || p.fresh != fresh)
        continue;
      if (p.requester == i) {
        table.erase(it);
        aggregate = false;
        break;
      }
      if (p.expires > now && p.upstream == upstream)
        aggregate = true;
    }
    if (table.size() >= MAX_PENDING * 4)
      return;
    table.emplace(std::move(key), Pending{i, upstream, now + lifetime, digest, fresh});
    if (aggregate) {
      ++m_aggregated;
      return;
    }
    for (std::size_t j = 0; j < m_end; ++j) {
      if (upstream[j])
        sendTo(j, wire, false);
    }
  }

  void
  reply(std::size_t i, const Frame& label, const Frame& packet)
  {
    const auto wire = packet.wire;
    std::string name(label.value);
    Faces targets;
    ndn::ConstBufferPtr hash;
    const auto now = Clock::now();
    auto satisfy = [&](Table& table, auto range) {
      for (auto it = range.first; it != range.second;) {
        const auto& p = it->second;
        if (p.upstream[i] && p.expires > now && matchesDigest(p.digest, wire, hash)) {
          targets.set(p.requester);
          it = table.erase(it);
        }
        else
          ++it;
      }
    };
    satisfy(m_exact, m_exact.equal_range(name));
    if (!m_prefix.empty()) {
      std::string key;
      key.reserve(name.size());
      std::string_view rest(name);
      while (!rest.empty()) {
        Frame part;
        if (parseTlv(rest, part, ndn::MAX_NDN_PACKET_SIZE) != ParseResult::COMPLETE)
          return;
        rest.remove_prefix(part.wire.size());
        key.append(part.wire);
        satisfy(m_prefix, m_prefix.equal_range(key));
      }
    }
    if (targets.none())
      return;
    const bool multicast = targets.count() > 1;
    // Each outgoing datagram and the CS retain the same immutable bytes.
    // The receive buffer is reused on the next poll and cannot escape here.
    Wire owner;
    if (multicast && m_senders[0])
      owner = std::make_shared<const std::string>(wire);
    for (std::size_t j = 0; j < m_end; ++j) {
      if (targets[j])
        sendTo(j, wire, true, multicast, owner);
    }
    if (m_capacity)
      store(std::move(name), packet, packet.value.substr(label.wire.size()), now, std::move(owner));
  }

  void
  store(std::string key, const Frame& packet, std::string_view fields, Clock::time_point now,
        Wire owner)
  {
    const auto wire = packet.wire;
    const auto ms = cacheFreshnessMs(packet, fields);
    if (ms <= 0)
      return;
    auto previous = m_cache.find(key);
    if (previous != m_cache.end()) {
      m_bytes -= key.size() + previous->second.wire->size();
      m_order.erase(previous->second.position);
      m_cache.erase(previous);
    }
    // FIFO holds pointers to stable map keys. Cache hits never grow a queue.
    const auto size = key.size() + wire.size();
    while (m_cache.size() >= m_capacity || m_bytes + size > MAX_CACHE_BYTES) {
      auto& oldest = *m_order.front();
      m_order.pop_front();
      auto it = m_cache.find(oldest);
      m_bytes -= oldest.size() + it->second.wire->size();
      m_cache.erase(it);
      ++m_evicted;
    }
    if (!owner)
      owner = std::make_shared<const std::string>(wire);
    auto it = m_cache.emplace(std::move(key), Entry{std::move(owner),
      now + std::chrono::milliseconds(std::min<int64_t>(ms, 3600000)), {}}).first;
    it->second.position = m_order.insert(m_order.end(), &it->first);
    m_bytes += size;
  }

  void
  report() const
  {
    for (const auto& sender : m_senders) {
      if (sender)
        sender->drain();
    }
    std::ostringstream out;
    out << "FASTNDN_SNAPSHOT\n";
    for (std::size_t i = 0; i < m_links; ++i) {
      const auto& f = m_faces[i];
      out << "face " << i << " " << f.peer << " " << f.in.interests << " " << f.in.data
          << " " << f.in.bytes << " " << f.out.interests << " " << f.out.data
          << " " << f.out.bytes << " " << f.client->dropped << "\n";
      for (const auto& row : f.prefixes)
        out << "route " << i << " " << row.second << "\n";
    }
    out << "cs capacity=" << m_capacity << " nEntries=" << m_cache.size()
        << " nBytes=" << m_bytes << " nHits=" << m_hits << " nMisses=" << m_misses
        << " nEvicted=" << m_evicted << " aggregated=" << m_aggregated
        << " invalid=" << m_invalid << "\nFASTNDN_END\n";
    std::fputs(out.str().c_str(), stderr);
  }

private:
  std::string m_group;
  Listener m_listener;
  ndn::KeyChain m_keys{"pib-memory:", "tpm-memory:"};
  std::array<Face, MAX_FACES> m_faces;
  std::array<std::unique_ptr<UdpSender>, 2> m_senders;
  std::size_t m_links = 0, m_end = 0;
  bool m_batchStreams = false;
  Faces m_flush;
  Table m_exact, m_prefix;
  std::unordered_map<std::string, Entry> m_cache;
  std::list<const std::string*> m_order;
  std::size_t m_capacity = 0, m_bytes = 0;
  std::uint64_t m_hits = 0, m_misses = 0, m_evicted = 0, m_aggregated = 0, m_invalid = 0;
};

} // namespace

int
main(int argc, char** argv)
{
  if (argc > 1 && std::string_view(argv[1]) == "--node") {
    try {
      return FastNode().run(argc, argv);
    }
    catch (const std::exception& error) {
      std::fprintf(stderr, "Fast node: %s\n", error.what());
      return 1;
    }
  }
  std::string socketPath = "/tmp/fast-ndn-forwarding.sock";
  unsigned workersCount = DEFAULT_WORKERS;
  bool workersSpecified = false;
  Forwarder server;
  bool hub = false;
  std::uint64_t durationMs = 0;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--socket" || arg == "-s") {
      if (++i >= argc) {
        std::fprintf(stderr, "missing socket path\n");
        return 2;
      }
      hub = true;
      socketPath = argv[i];
    }
    else if (arg == "--route" || arg == "--udp-route") {
      const bool udp = arg == "--udp-route";
      if (i + (udp ? 3 : 2) >= argc || server.listeners.size() >= MAX_CLIENTS) {
        std::fprintf(stderr, "expected --route PREFIX PATH, up to 64 routes\n");
        return 2;
      }
      auto listener = std::make_unique<Listener>();
      try {
        ndn::Name prefix(argv[++i]);
        const auto& block = prefix.wireEncode();
        if (prefix.empty() || block.size() > ndn::MAX_NDN_PACKET_SIZE)
          return 2;
        listener->prefix.assign(reinterpret_cast<const char*>(block.value()), block.value_size());
      }
      catch (const std::exception& e) {
        std::fprintf(stderr, "invalid route: %s\n", e.what());
        return 2;
      }
      if (udp) {
        listener->path = argv[++i];
        listener->peer = argv[++i];
        if (listener->peer.empty())
          return 2;
      }
      else {
        listener->path = stripUnixUri(argv[++i]);
      }
      for (const auto& existing : server.listeners) {
        if (udp == existing->peer.empty() || (udp && listener->peer == existing->peer))
          return 2;
        if (listener->path == existing->path || listener->prefix == existing->prefix) {
          std::fprintf(stderr, "duplicate route or socket\n");
          return 2;
        }
      }
      server.listeners.push_back(std::move(listener));
    }
    else if (arg == "--workers" || arg == "-w") {
      workersSpecified = true;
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
      server.timing = true;
    }
    else if (arg == "--poll-after-read") {
      server.pollAfterRead = true;
    }
    else if (arg == "--duration") {
      if (++i >= argc) {
        std::fprintf(stderr, "missing duration\n");
        return 2;
      }
      char* end = nullptr;
      const unsigned long seconds = std::strtoul(argv[i], &end, 10);
      if (end == argv[i] || *end != '\0' || seconds == 0 || seconds > UINT32_MAX) {
        std::fprintf(stderr, "invalid duration\n");
        return 2;
      }
      durationMs = static_cast<std::uint64_t>(seconds) * 1000U;
    }
    else if (arg == "--help" || arg == "-h") {
      std::fprintf(stderr,
                   "usage: fast-ndn-forwarding [--socket PATH | --route PREFIX PATH ...]\n"
                   "       fast-ndn-forwarding --udp-route PREFIX LOCAL_IP:PORT PEER_IP:PORT ...\n"
                   "       [--workers N] [--poll-after-read] [--timing] [--duration SECONDS]\n");
      return 0;
    }
    else if (arg.size() > 0 && arg[0] != '-') {
      hub = true;
      socketPath = arg;
    }
    else {
      std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
      return 2;
    }
  }
  if (hub && !server.listeners.empty()) {
    std::fprintf(stderr, "use either --socket or repeated --route PREFIX PATH\n");
    return 2;
  }
  if (server.listeners.empty()) {
    auto listener = std::make_unique<Listener>();
    listener->path = stripUnixUri(socketPath);
    server.listeners.push_back(std::move(listener));
  }
  else if (server.listeners.size() < 2) {
    std::fprintf(stderr, "at least two Provider routes are required\n");
    return 2;
  }
  std::sort(server.listeners.begin(), server.listeners.end(), [](const auto& a, const auto& b) {
    return a->prefix.size() > b->prefix.size();
  });

  struct sigaction action{};
  action.sa_handler = onSignal;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);

  if (!server.listeners.front()->peer.empty()) {
    if (server.pollAfterRead || server.timing || workersSpecified) {
      std::fprintf(stderr, "UDP uses one poll loop and aggregate counters only\n");
      return 2;
    }
    return runUdp(server, std::chrono::milliseconds(durationMs));
  }

  std::vector<pollfd> inputs;
  for (auto& listener : server.listeners) {
    if (!listenUnix(*listener))
      return 1;
    const int fd = listener->fd;
    inputs.push_back({fd, POLLIN, 0});
  }

  std::vector<std::unique_ptr<Worker>> workers;
  int status = 0;
  try {
    for (unsigned i = 0; i < workersCount; ++i) {
      workers.push_back(std::make_unique<Worker>());
      auto& worker = *workers.back();
      worker.wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
      if (worker.wakeFd < 0)
        throw std::system_error(errno, std::generic_category(), "eventfd");
      worker.thread = std::thread([&server, &worker] { server.run(worker); });
    }
  }
  catch (const std::system_error& e) {
    std::fprintf(stderr, "worker: %s\n", e.what());
    status = 1;
  }

  const auto started = Clock::now();
  unsigned nextWorker = 0;
  while (!status && !server.stop && !gSignalStop &&
         (!durationMs || Clock::now() - started < std::chrono::milliseconds(durationMs))) {
    const int ready = poll(inputs.data(), inputs.size(), 100);
    if (ready < 0 && errno != EINTR) {
      status = 1;
      break;
    }
    if (ready <= 0)
      continue;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      if (!(inputs[i].revents & POLLIN))
        continue;
      const int fd = accept4(inputs[i].fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
      if (fd < 0) {
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
          status = 1;
        continue;
      }
      int buffer = 1 << 20;
      setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
      setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
      auto& target = *workers[nextWorker];
      auto client = std::make_shared<Client>(fd, &target,
                                             server.routed() ? MAX_BACKLOG : MAX_FRAME + 18);
      {
        std::lock_guard<std::mutex> lock(server.clientsMutex);
        auto& listener = *server.listeners[i];
        if (server.clients.size() >= MAX_CLIENTS)
          continue;
        if (server.routed()) {
          std::lock_guard<std::mutex> routeLock(listener.mutex);
          auto previous = listener.active.lock();
          if (previous && !previous->dead)
            continue;
          listener.active = client;
        }
        server.clients.push_back(client);
      }
      nextWorker = (nextWorker + 1) % workersCount;
      {
        std::lock_guard<std::mutex> lock(target.pendingMutex);
        target.pending.push_back(std::move(client));
      }
      target.wake();
    }
  }

  if (server.stop)
    status = 1;
  server.stop = true;
  for (const auto& worker : workers) {
    if (worker->wakeFd >= 0)
      worker->wake();
  }
  for (const auto& worker : workers) {
    if (worker->thread.joinable())
      worker->thread.join();
  }
  for (const auto& worker : workers) {
    if (worker->wakeFd >= 0)
      close(worker->wakeFd);
  }
  if (server.timing) {
    printTiming("DATA", server.dataTiming);
    printTiming("INTEREST", server.interestTiming);
    printTiming("OTHER", server.otherTiming);
  }
  return status;
}
