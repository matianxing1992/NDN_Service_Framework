#ifndef NDNSF_TESTS_INTEGRATION_SPARSE_EXPERT_RELAY_HPP
#define NDNSF_TESTS_INTEGRATION_SPARSE_EXPERT_RELAY_HPP

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace ndn_service_framework::test {

static_assert(sizeof(float) == 4, "relay frames require 32-bit floats");
static_assert(sizeof(std::int64_t) == 8, "relay frames require 64-bit IDs");

/**
 * Host-side experiment bridge for one sparse-expert dispatch/return pair.
 *
 * Each logical Provider owns one full-duplex blocking backend stream. The
 * relay owns both descriptors, reads one fixed frame from the main backend,
 * delegates NDN publication/admission to the caller, and writes the admitted
 * frame to the peer backend. It never connects the two Provider channels.
 *
 * The local backend frame is fixed-size little-endian:
 * input [int64 ids[2], float x[2048]] and output
 * [int64 ids[2], float ys[2][2048]].
 */
class SparseExpertRelay
{
public:
  static constexpr std::size_t WIDTH = 2048;
  static constexpr std::size_t EXPERT_COUNT = 2;
  static constexpr std::size_t MAX_DISPATCHES = 1024;

  struct Input
  {
    std::array<std::int64_t, EXPERT_COUNT> expertIds{};
    std::array<float, WIDTH> activation{};
  };

  struct Output
  {
    std::array<std::int64_t, EXPERT_COUNT> expertIds{};
    std::array<float, EXPERT_COUNT * WIDTH> expertRows{};
  };

  using DispatchHandler =
    std::function<Input(std::size_t index, const Input& frame)>;
  using ReturnHandler =
    std::function<Output(std::size_t index, const Output& frame)>;

  SparseExpertRelay(
    int mainFd, int remoteFd,
    std::chrono::milliseconds frameTimeout = std::chrono::seconds(60));
  ~SparseExpertRelay();

  SparseExpertRelay(const SparseExpertRelay&) = delete;
  SparseExpertRelay& operator=(const SparseExpertRelay&) = delete;
  SparseExpertRelay(SparseExpertRelay&&) = delete;
  SparseExpertRelay& operator=(SparseExpertRelay&&) = delete;

  /**
   * Run the bounded request loop. A clean EOF between requests ends the loop
   * after at least one completed dispatch. Truncation, descriptor failure,
   * duplicate or out-of-range IDs, non-finite values, mismatched admitted
   * frames and exceeding MAX_DISPATCHES throw.
   */
  std::size_t
  run(const DispatchHandler& dispatch, const ReturnHandler& returned);

  static constexpr std::size_t MAX_BATCH_ROWS = 32;

  using BatchDispatchHandler =
    std::function<std::vector<Input>(std::size_t index, const std::vector<Input>& requests)>;
  using BatchReturnHandler =
    std::function<std::vector<Output>(std::size_t index, const std::vector<Output>& results,
                                      const std::vector<Input>& requests)>;

  /**
   * Run the bounded request loop with batched frames. Every request starts with
   * a fixed 8-byte little-endian row count followed by that many input frames,
   * so one batch maps to one multi-row exchange on the caller's side. The same
   * admission rules as run() apply per row: the admitted dispatch and return
   * batches must repeat the backend frames exactly, and a row-count mismatch,
   * truncation, invalid ID or non-finite value throws.
   */
  std::size_t
  runBatched(const BatchDispatchHandler& dispatch, const BatchReturnHandler& returned);

private:
  static constexpr std::size_t ID_BYTES = 8;
  static constexpr std::size_t FLOAT_BYTES = 4;
  static constexpr std::size_t INPUT_BYTES =
    EXPERT_COUNT * ID_BYTES + WIDTH * FLOAT_BYTES;
  static constexpr std::size_t OUTPUT_BYTES =
    EXPERT_COUNT * ID_BYTES + EXPERT_COUNT * WIDTH * FLOAT_BYTES;

  using Clock = std::chrono::steady_clock;

  int m_mainFd = -1;
  int m_remoteFd = -1;
  std::chrono::milliseconds m_frameTimeout;

  static bool
  validDescriptor(int fd);

  static Input
  decodeInput(const std::array<std::uint8_t, INPUT_BYTES>& bytes);

  static Output
  decodeOutput(const std::array<std::uint8_t, OUTPUT_BYTES>& bytes);

  template<std::size_t Count>
  static auto
  encodeFrame(const std::array<std::int64_t, EXPERT_COUNT>& ids,
              const std::array<float, Count>& values);

  static void
  validateInput(const Input& frame);

  static void
  validateOutput(const Output& frame, const Input& request);

  static bool
  sameInput(const Input& left, const Input& right);

  static bool
  sameOutput(const Output& left, const Output& right);

  static constexpr std::size_t HEADER_BYTES = 8;

  static std::array<std::uint8_t, HEADER_BYTES>
  encodeBatchHeader(std::size_t rows);

  static std::size_t
  decodeBatchHeader(const std::array<std::uint8_t, HEADER_BYTES>& bytes);

  static bool
  readFrame(int fd, std::uint8_t* bytes, std::size_t size,
            Clock::time_point deadline, const char* channel);

  static void
  writeFrame(int fd, const std::uint8_t* bytes, std::size_t size,
             Clock::time_point deadline, const char* channel);
};

inline bool
SparseExpertRelay::validDescriptor(int fd)
{
  if (fd <= STDERR_FILENO)
    return false;
  int type = 0;
  socklen_t typeSize = sizeof(type);
  sockaddr_storage peer{};
  socklen_t peerSize = sizeof(peer);
  return ::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &typeSize) == 0 &&
    type == SOCK_STREAM &&
    ::getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &peerSize) == 0 &&
    peer.ss_family == AF_UNIX;
}

inline SparseExpertRelay::Input
SparseExpertRelay::decodeInput(
  const std::array<std::uint8_t, INPUT_BYTES>& bytes)
{
  Input frame;
  std::size_t offset = 0;
  for (auto& id : frame.expertIds) {
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < ID_BYTES; ++index)
      value |= static_cast<std::uint64_t>(bytes[offset + index]) << (8 * index);
    offset += ID_BYTES;
    id = static_cast<std::int64_t>(value);
  }
  for (auto& value : frame.activation) {
    std::uint32_t bits = 0;
    for (std::size_t index = 0; index < FLOAT_BYTES; ++index)
      bits |= static_cast<std::uint32_t>(bytes[offset + index]) << (8 * index);
    offset += FLOAT_BYTES;
    std::memcpy(&value, &bits, sizeof(value));
  }
  return frame;
}

inline SparseExpertRelay::Output
SparseExpertRelay::decodeOutput(
  const std::array<std::uint8_t, OUTPUT_BYTES>& bytes)
{
  Output frame;
  std::size_t offset = 0;
  for (auto& id : frame.expertIds) {
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < ID_BYTES; ++index)
      value |= static_cast<std::uint64_t>(bytes[offset + index]) << (8 * index);
    offset += ID_BYTES;
    id = static_cast<std::int64_t>(value);
  }
  for (auto& value : frame.expertRows) {
    std::uint32_t bits = 0;
    for (std::size_t index = 0; index < FLOAT_BYTES; ++index)
      bits |= static_cast<std::uint32_t>(bytes[offset + index]) << (8 * index);
    offset += FLOAT_BYTES;
    std::memcpy(&value, &bits, sizeof(value));
  }
  return frame;
}

template<std::size_t Count>
inline auto
SparseExpertRelay::encodeFrame(const std::array<std::int64_t, EXPERT_COUNT>& ids,
                               const std::array<float, Count>& values)
{
  std::array<std::uint8_t, EXPERT_COUNT * ID_BYTES + Count * FLOAT_BYTES> bytes{};
  std::size_t offset = 0;
  const auto append = [&](auto bits) {
    for (std::size_t index = 0; index < sizeof(bits); ++index)
      bytes[offset++] = static_cast<std::uint8_t>(bits >> (8 * index));
  };
  for (auto id : ids)
    append(static_cast<std::uint64_t>(id));
  for (float value : values) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    append(bits);
  }
  return bytes;
}

inline void
SparseExpertRelay::validateInput(const Input& frame)
{
  for (const auto id : frame.expertIds) {
    if (id < 0 || id > 255)
      throw std::runtime_error("relay input expert ID is outside 0..255");
  }
  if (frame.expertIds[0] == frame.expertIds[1])
    throw std::runtime_error("relay input contains duplicate expert IDs");
  for (const auto value : frame.activation) {
    if (!std::isfinite(value))
      throw std::runtime_error("relay input activation is not finite");
  }
}

inline void
SparseExpertRelay::validateOutput(const Output& frame, const Input& request)
{
  for (const auto id : frame.expertIds) {
    if (id < 0 || id > 255)
      throw std::runtime_error("relay output expert ID is outside 0..255");
  }
  if (frame.expertIds[0] == frame.expertIds[1])
    throw std::runtime_error("relay output contains duplicate expert IDs");
  if (frame.expertIds != request.expertIds)
    throw std::runtime_error("relay output expert IDs differ from the request");
  for (const auto value : frame.expertRows) {
    if (!std::isfinite(value))
      throw std::runtime_error("relay output row is not finite");
  }
}

inline bool
SparseExpertRelay::sameInput(const Input& left, const Input& right)
{
  return left.expertIds == right.expertIds &&
    std::memcmp(left.activation.data(), right.activation.data(),
                WIDTH * sizeof(float)) == 0;
}

inline bool
SparseExpertRelay::sameOutput(const Output& left, const Output& right)
{
  return left.expertIds == right.expertIds &&
    std::memcmp(left.expertRows.data(), right.expertRows.data(),
                EXPERT_COUNT * WIDTH * sizeof(float)) == 0;
}

inline bool
SparseExpertRelay::readFrame(int fd, std::uint8_t* bytes, std::size_t size,
                             Clock::time_point deadline, const char* channel)
{
  std::size_t offset = 0;
  while (offset < size) {
    const auto now = Clock::now();
    if (now >= deadline)
      throw std::runtime_error(std::string(channel) +
                               " relay read deadline expired");
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - now).count();
    const auto bounded = std::min<std::int64_t>(
      std::max<std::int64_t>(remaining, 1),
      std::numeric_limits<int>::max());
    pollfd descriptor{fd, POLLIN, 0};
    int ready = 0;
    do {
      ready = ::poll(&descriptor, 1, static_cast<int>(bounded));
    } while (ready < 0 && errno == EINTR);
    if (ready < 0)
      throw std::runtime_error(std::string(channel) +
                               " relay poll failed: " + std::strerror(errno));
    if (ready == 0)
      throw std::runtime_error(std::string(channel) +
                               " relay read deadline expired");
    if ((descriptor.revents & (POLLERR | POLLNVAL)) != 0)
      throw std::runtime_error(std::string(channel) +
                               " relay descriptor is invalid");
    if ((descriptor.revents & (POLLIN | POLLHUP)) == 0)
      continue;
    const ssize_t count = ::recv(fd, bytes + offset, size - offset, MSG_DONTWAIT);
    if (count == 0) {
      if (offset == 0)
        return false;
      throw std::runtime_error(std::string(channel) +
                               " relay frame was truncated");
    }
    if (count < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        continue;
      throw std::runtime_error(std::string(channel) +
                               " relay read failed: " + std::strerror(errno));
    }
    offset += static_cast<std::size_t>(count);
  }
  return true;
}

inline void
SparseExpertRelay::writeFrame(int fd, const std::uint8_t* bytes,
                              std::size_t size, Clock::time_point deadline,
                              const char* channel)
{
  std::size_t offset = 0;
  while (offset < size) {
    const auto now = Clock::now();
    if (now >= deadline)
      throw std::runtime_error(std::string(channel) +
                               " relay write deadline expired");
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - now).count();
    const auto bounded = std::min<std::int64_t>(
      std::max<std::int64_t>(remaining, 1),
      std::numeric_limits<int>::max());
    pollfd descriptor{fd, POLLOUT, 0};
    int ready = 0;
    do {
      ready = ::poll(&descriptor, 1, static_cast<int>(bounded));
    } while (ready < 0 && errno == EINTR);
    if (ready < 0)
      throw std::runtime_error(std::string(channel) +
                               " relay poll failed: " + std::strerror(errno));
    if (ready == 0)
      throw std::runtime_error(std::string(channel) +
                               " relay write deadline expired");
    if ((descriptor.revents & (POLLERR | POLLNVAL)) != 0)
      throw std::runtime_error(std::string(channel) +
                               " relay descriptor is invalid");
    if ((descriptor.revents & POLLOUT) == 0) {
      if ((descriptor.revents & POLLHUP) != 0)
        throw std::runtime_error(std::string(channel) +
                                 " relay channel is closed");
      continue;
    }
    const ssize_t count = ::send(fd, bytes + offset, size - offset,
                                 MSG_NOSIGNAL | MSG_DONTWAIT);
    if (count < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        continue;
      throw std::runtime_error(std::string(channel) +
                               " relay write failed: " + std::strerror(errno));
    }
    if (count == 0)
      throw std::runtime_error(std::string(channel) +
                               " relay write made no progress");
    offset += static_cast<std::size_t>(count);
  }
}

inline SparseExpertRelay::SparseExpertRelay(
  int mainFd, int remoteFd, std::chrono::milliseconds frameTimeout)
  : m_frameTimeout(frameTimeout)
{
  if (mainFd == remoteFd)
    throw std::invalid_argument("relay main and remote descriptors must differ");
  if (!validDescriptor(mainFd) || !validDescriptor(remoteFd))
    throw std::invalid_argument(
      "relay descriptors must be connected Unix stream sockets above stderr");
  if (frameTimeout <= std::chrono::milliseconds::zero())
    throw std::invalid_argument("relay frame timeout must be positive");
  m_mainFd = mainFd;
  m_remoteFd = remoteFd;
}

inline SparseExpertRelay::~SparseExpertRelay()
{
  if (m_mainFd >= 0)
    ::close(m_mainFd);
  if (m_remoteFd >= 0)
    ::close(m_remoteFd);
}

inline std::size_t
SparseExpertRelay::run(const DispatchHandler& dispatch,
                       const ReturnHandler& returned)
{
  if (!dispatch || !returned)
    throw std::invalid_argument("relay handlers must be set");
  std::size_t completed = 0;
  std::array<std::uint8_t, INPUT_BYTES> inputBytes{};
  std::array<std::uint8_t, OUTPUT_BYTES> outputBytes{};
  while (true) {
    if (!readFrame(m_mainFd, inputBytes.data(), inputBytes.size(),
                   Clock::now() + m_frameTimeout, "main")) {
      if (completed == 0)
        throw std::runtime_error(
          "main relay stream ended before a completed dispatch");
      break;
    }
    if (completed == MAX_DISPATCHES)
      throw std::runtime_error(
        "relay accepts at most " + std::to_string(MAX_DISPATCHES) +
        " dispatches");
    const Input request = decodeInput(inputBytes);
    validateInput(request);
    const Input admitted = dispatch(completed, request);
    if (!sameInput(admitted, request))
      throw std::runtime_error(
        "admitted dispatch differs from the main backend frame");
    const auto admittedBytes = encodeFrame(admitted.expertIds, admitted.activation);
    writeFrame(m_remoteFd, admittedBytes.data(), admittedBytes.size(),
               Clock::now() + m_frameTimeout, "remote");
    if (!readFrame(m_remoteFd, outputBytes.data(), outputBytes.size(),
                   Clock::now() + m_frameTimeout, "remote"))
      throw std::runtime_error("remote relay stream ended before a result");
    const Output result = decodeOutput(outputBytes);
    validateOutput(result, request);
    const Output admittedResult = returned(completed, result);
    if (!sameOutput(admittedResult, result))
      throw std::runtime_error(
        "admitted return differs from the remote backend frame");
    const auto admittedResultBytes = encodeFrame(admittedResult.expertIds,
                                                 admittedResult.expertRows);
    writeFrame(m_mainFd, admittedResultBytes.data(), admittedResultBytes.size(),
               Clock::now() + m_frameTimeout, "main");
    ++completed;
  }
  return completed;
}

inline std::array<std::uint8_t, SparseExpertRelay::HEADER_BYTES>
SparseExpertRelay::encodeBatchHeader(std::size_t rows)
{
  std::array<std::uint8_t, HEADER_BYTES> bytes{};
  const auto value = static_cast<std::uint64_t>(rows);
  for (std::size_t index = 0; index < HEADER_BYTES; ++index)
    bytes[index] = static_cast<std::uint8_t>(value >> (8 * index));
  return bytes;
}

inline std::size_t
SparseExpertRelay::decodeBatchHeader(const std::array<std::uint8_t, HEADER_BYTES>& bytes)
{
  std::uint64_t value = 0;
  for (std::size_t index = 0; index < HEADER_BYTES; ++index)
    value |= static_cast<std::uint64_t>(bytes[index]) << (8 * index);
  return static_cast<std::size_t>(value);
}

inline std::size_t
SparseExpertRelay::runBatched(const BatchDispatchHandler& dispatch,
                              const BatchReturnHandler& returned)
{
  if (!dispatch || !returned)
    throw std::invalid_argument("relay handlers must be set");
  std::size_t completed = 0;
  std::array<std::uint8_t, HEADER_BYTES> headerBytes{};
  std::array<std::uint8_t, INPUT_BYTES> inputBytes{};
  std::array<std::uint8_t, OUTPUT_BYTES> outputBytes{};
  while (true) {
    if (!readFrame(m_mainFd, headerBytes.data(), headerBytes.size(),
                   Clock::now() + m_frameTimeout, "main")) {
      if (completed == 0)
        throw std::runtime_error(
          "main relay stream ended before a completed dispatch");
      break;
    }
    if (completed == MAX_DISPATCHES)
      throw std::runtime_error(
        "relay accepts at most " + std::to_string(MAX_DISPATCHES) +
        " dispatches");
    const std::size_t rows = decodeBatchHeader(headerBytes);
    if (rows == 0 || rows > MAX_BATCH_ROWS)
      throw std::runtime_error("batched relay frame declares an unsupported row count");
    std::vector<Input> requests;
    requests.reserve(rows);
    for (std::size_t row = 0; row < rows; ++row) {
      if (!readFrame(m_mainFd, inputBytes.data(), inputBytes.size(),
                     Clock::now() + m_frameTimeout, "main"))
        throw std::runtime_error("main relay stream ended inside a batch");
      const Input request = decodeInput(inputBytes);
      validateInput(request);
      requests.push_back(request);
    }
    const std::vector<Input> admitted = dispatch(completed, requests);
    if (admitted.size() != requests.size())
      throw std::runtime_error(
        "admitted dispatch batch size differs from the main backend frame");
    for (std::size_t row = 0; row < rows; ++row)
      if (!sameInput(admitted[row], requests[row]))
        throw std::runtime_error(
          "admitted dispatch differs from the main backend frame");
    const auto admittedHeader = encodeBatchHeader(rows);
    writeFrame(m_remoteFd, admittedHeader.data(), admittedHeader.size(),
               Clock::now() + m_frameTimeout, "remote");
    for (const auto& frame : admitted) {
      const auto bytes = encodeFrame(frame.expertIds, frame.activation);
      writeFrame(m_remoteFd, bytes.data(), bytes.size(),
                 Clock::now() + m_frameTimeout, "remote");
    }
    if (!readFrame(m_remoteFd, headerBytes.data(), headerBytes.size(),
                   Clock::now() + m_frameTimeout, "remote"))
      throw std::runtime_error("remote relay stream ended before a result");
    if (decodeBatchHeader(headerBytes) != rows)
      throw std::runtime_error("remote backend returned a different row count");
    std::vector<Output> results;
    results.reserve(rows);
    for (std::size_t row = 0; row < rows; ++row) {
      if (!readFrame(m_remoteFd, outputBytes.data(), outputBytes.size(),
                     Clock::now() + m_frameTimeout, "remote"))
        throw std::runtime_error("remote relay stream ended inside a batch");
      const Output result = decodeOutput(outputBytes);
      validateOutput(result, requests[row]);
      results.push_back(result);
    }
    const std::vector<Output> admittedResults = returned(completed, results, requests);
    if (admittedResults.size() != results.size())
      throw std::runtime_error(
        "admitted return batch size differs from the remote backend frame");
    for (std::size_t row = 0; row < rows; ++row)
      if (!sameOutput(admittedResults[row], results[row]))
        throw std::runtime_error(
          "admitted return differs from the remote backend frame");
    writeFrame(m_mainFd, admittedHeader.data(), admittedHeader.size(),
               Clock::now() + m_frameTimeout, "main");
    for (const auto& frame : admittedResults) {
      const auto bytes = encodeFrame(frame.expertIds, frame.expertRows);
      writeFrame(m_mainFd, bytes.data(), bytes.size(),
                 Clock::now() + m_frameTimeout, "main");
    }
    ++completed;
  }
  return completed;
}

} // namespace ndn_service_framework::test

#endif // NDNSF_TESTS_INTEGRATION_SPARSE_EXPERT_RELAY_HPP
