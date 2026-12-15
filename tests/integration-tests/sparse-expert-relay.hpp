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
  // One peer block per participating layer, including warm-up and two generations.
  static constexpr std::size_t MAX_PEER_DISPATCHES = 49152;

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
  SparseExpertRelay(
    int mainFd, int remoteFd, int peerMainFd, int peerRemoteFd,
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
  static constexpr std::size_t MAX_BATCH_EXPERTS = 8;

  /** One block of de-duplicated activation rows for a fixed expert set. */
  struct BatchRequest
  {
    std::vector<std::int64_t> expertIds;   // 1..MAX_BATCH_EXPERTS, distinct
    std::vector<float> activations;        // rowCount * WIDTH, row-major
    std::size_t rowCount = 0;
  };

  /** Every selected expert's contribution for every dispatched row. */
  struct BatchResult
  {
    std::vector<std::int64_t> expertIds;
    std::vector<float> contributions;      // expertCount * rowCount * WIDTH
    std::size_t rowCount = 0;
  };

  using BatchDispatchHandler =
    std::function<BatchRequest(std::size_t index, const BatchRequest& request)>;
  using BatchReturnHandler =
    std::function<BatchResult(std::size_t index, const BatchResult& result,
                              const BatchRequest& request)>;

  /**
   * Run the bounded request loop with block frames. A dispatch is a 16-byte
   * little-endian header (expert count, row count) followed by the expert ids
   * and the de-duplicated activation rows; the return repeats the header and
   * carries one contribution row per expert and dispatched row. The admitted
   * request and result must repeat the backend frames exactly, and an expert or
   * row count mismatch, truncation, invalid ID, duplicate ID or non-finite value
   * throws.
   */
  std::size_t
  runBatched(const BatchDispatchHandler& dispatch, const BatchReturnHandler& returned);

  /**
   * Run the peer-computes relay loop. The main backend writes a dispatch
   * frame to m_mainFd; the admitted request is forwarded to peerMainFd (the
   * expert role), whose admission and contribution frames are read from
   * peerRemoteFd and forwarded to m_remoteFd (the main backend). The return
   * handler still performs the protected NDN return exchange, so the main
   * backend receives an authenticated contribution. The main backend never
   * reads m_mainFd for this job.
   */
  std::size_t
  runPeerBatched(const BatchDispatchHandler& dispatch,
                 const BatchReturnHandler& returned);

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
  int m_peerMainFd = -1;
  int m_peerRemoteFd = -1;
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

  static constexpr std::size_t HEADER_BYTES = 16;

  static std::vector<std::uint8_t>
  encodeBatchHeader(std::size_t experts, std::size_t rows);

  static void
  decodeBatchHeader(const std::vector<std::uint8_t>& bytes, std::size_t& experts,
                    std::size_t& rows);

  static std::vector<std::uint8_t>
  encodeBatchRequest(const BatchRequest& request);

  static BatchRequest
  decodeBatchRequest(const std::vector<std::uint8_t>& bytes, std::size_t experts,
                     std::size_t rows);

  static std::vector<std::uint8_t>
  encodeBatchResult(const BatchResult& result);

  static BatchResult
  decodeBatchResult(const std::vector<std::uint8_t>& bytes, std::size_t experts,
                    std::size_t rows);

  static void
  validateBatchRequest(const BatchRequest& request);

  static void
  validateBatchResult(const BatchResult& result, const BatchRequest& request);

  static bool
  sameBatchRequest(const BatchRequest& left, const BatchRequest& right);

  static bool
  sameBatchResult(const BatchResult& left, const BatchResult& right);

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

inline SparseExpertRelay::SparseExpertRelay(
  int mainFd, int remoteFd, int peerMainFd, int peerRemoteFd,
  std::chrono::milliseconds frameTimeout)
  : m_frameTimeout(frameTimeout)
{
  if (mainFd == remoteFd || mainFd == peerMainFd || mainFd == peerRemoteFd ||
      remoteFd == peerMainFd || remoteFd == peerRemoteFd ||
      peerMainFd == peerRemoteFd)
    throw std::invalid_argument("relay descriptors must all differ");
  if (!validDescriptor(mainFd) || !validDescriptor(remoteFd) ||
      !validDescriptor(peerMainFd) || !validDescriptor(peerRemoteFd))
    throw std::invalid_argument(
      "relay descriptors must be connected Unix stream sockets above stderr");
  if (frameTimeout <= std::chrono::milliseconds::zero())
    throw std::invalid_argument("relay frame timeout must be positive");
  m_mainFd = mainFd;
  m_remoteFd = remoteFd;
  m_peerMainFd = peerMainFd;
  m_peerRemoteFd = peerRemoteFd;
}

inline SparseExpertRelay::~SparseExpertRelay()
{
  if (m_mainFd >= 0)
    ::close(m_mainFd);
  if (m_remoteFd >= 0)
    ::close(m_remoteFd);
  if (m_peerMainFd >= 0)
    ::close(m_peerMainFd);
  if (m_peerRemoteFd >= 0)
    ::close(m_peerRemoteFd);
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

inline std::vector<std::uint8_t>
SparseExpertRelay::encodeBatchHeader(std::size_t experts, std::size_t rows)
{
  std::vector<std::uint8_t> bytes(HEADER_BYTES, 0);
  const std::uint64_t values[2] = {static_cast<std::uint64_t>(experts),
                                   static_cast<std::uint64_t>(rows)};
  for (std::size_t field = 0; field < 2; ++field)
    for (std::size_t index = 0; index < 8; ++index)
      bytes[field * 8 + index] = static_cast<std::uint8_t>(values[field] >> (8 * index));
  return bytes;
}

inline void
SparseExpertRelay::decodeBatchHeader(const std::vector<std::uint8_t>& bytes,
                                     std::size_t& experts, std::size_t& rows)
{
  if (bytes.size() != HEADER_BYTES)
    throw std::runtime_error("batched relay header has the wrong size");
  std::uint64_t values[2] = {0, 0};
  for (std::size_t field = 0; field < 2; ++field)
    for (std::size_t index = 0; index < 8; ++index)
      values[field] |= static_cast<std::uint64_t>(bytes[field * 8 + index]) << (8 * index);
  experts = static_cast<std::size_t>(values[0]);
  rows = static_cast<std::size_t>(values[1]);
}

inline std::vector<std::uint8_t>
SparseExpertRelay::encodeBatchRequest(const BatchRequest& request)
{
  std::vector<std::uint8_t> bytes(request.expertIds.size() * ID_BYTES +
                                  request.activations.size() * FLOAT_BYTES);
  std::size_t offset = 0;
  for (const auto id : request.expertIds) {
    const auto value = static_cast<std::uint64_t>(id);
    for (std::size_t index = 0; index < ID_BYTES; ++index)
      bytes[offset + index] = static_cast<std::uint8_t>(value >> (8 * index));
    offset += ID_BYTES;
  }
  for (const auto activation : request.activations) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &activation, sizeof(bits));
    for (std::size_t index = 0; index < FLOAT_BYTES; ++index)
      bytes[offset + index] = static_cast<std::uint8_t>(bits >> (8 * index));
    offset += FLOAT_BYTES;
  }
  return bytes;
}

inline SparseExpertRelay::BatchRequest
SparseExpertRelay::decodeBatchRequest(const std::vector<std::uint8_t>& bytes,
                                      std::size_t experts, std::size_t rows)
{
  if (bytes.size() != experts * ID_BYTES + rows * WIDTH * FLOAT_BYTES)
    throw std::runtime_error("batched relay dispatch payload has the wrong size");
  BatchRequest request;
  request.rowCount = rows;
  std::size_t offset = 0;
  request.expertIds.reserve(experts);
  for (std::size_t expert = 0; expert < experts; ++expert) {
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < ID_BYTES; ++index)
      value |= static_cast<std::uint64_t>(bytes[offset + index]) << (8 * index);
    offset += ID_BYTES;
    request.expertIds.push_back(static_cast<std::int64_t>(value));
  }
  request.activations.resize(rows * WIDTH);
  for (auto& activation : request.activations) {
    std::uint32_t bits = 0;
    for (std::size_t index = 0; index < FLOAT_BYTES; ++index)
      bits |= static_cast<std::uint32_t>(bytes[offset + index]) << (8 * index);
    offset += FLOAT_BYTES;
    std::memcpy(&activation, &bits, sizeof(activation));
  }
  return request;
}

inline std::vector<std::uint8_t>
SparseExpertRelay::encodeBatchResult(const BatchResult& result)
{
  std::vector<std::uint8_t> bytes(result.expertIds.size() * ID_BYTES +
                                  result.contributions.size() * FLOAT_BYTES);
  std::size_t offset = 0;
  for (const auto id : result.expertIds) {
    const auto value = static_cast<std::uint64_t>(id);
    for (std::size_t index = 0; index < ID_BYTES; ++index)
      bytes[offset + index] = static_cast<std::uint8_t>(value >> (8 * index));
    offset += ID_BYTES;
  }
  for (const auto contribution : result.contributions) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &contribution, sizeof(bits));
    for (std::size_t index = 0; index < FLOAT_BYTES; ++index)
      bytes[offset + index] = static_cast<std::uint8_t>(bits >> (8 * index));
    offset += FLOAT_BYTES;
  }
  return bytes;
}

inline SparseExpertRelay::BatchResult
SparseExpertRelay::decodeBatchResult(const std::vector<std::uint8_t>& bytes,
                                     std::size_t experts, std::size_t rows)
{
  if (bytes.size() != experts * ID_BYTES + experts * rows * WIDTH * FLOAT_BYTES)
    throw std::runtime_error("batched relay return payload has the wrong size");
  BatchResult result;
  result.rowCount = rows;
  std::size_t offset = 0;
  result.expertIds.reserve(experts);
  for (std::size_t expert = 0; expert < experts; ++expert) {
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < ID_BYTES; ++index)
      value |= static_cast<std::uint64_t>(bytes[offset + index]) << (8 * index);
    offset += ID_BYTES;
    result.expertIds.push_back(static_cast<std::int64_t>(value));
  }
  result.contributions.resize(experts * rows * WIDTH);
  for (auto& contribution : result.contributions) {
    std::uint32_t bits = 0;
    for (std::size_t index = 0; index < FLOAT_BYTES; ++index)
      bits |= static_cast<std::uint32_t>(bytes[offset + index]) << (8 * index);
    offset += FLOAT_BYTES;
    std::memcpy(&contribution, &bits, sizeof(contribution));
  }
  return result;
}

inline void
SparseExpertRelay::validateBatchRequest(const BatchRequest& request)
{
  if (request.expertIds.empty() || request.expertIds.size() > MAX_BATCH_EXPERTS)
    throw std::runtime_error("batched relay declares an unsupported expert count");
  if (request.rowCount == 0 || request.rowCount > MAX_BATCH_ROWS)
    throw std::runtime_error("batched relay declares an unsupported row count");
  if (request.activations.size() != request.rowCount * WIDTH)
    throw std::runtime_error("batched relay activation size does not match its row count");
  for (const auto id : request.expertIds) {
    const auto expert = static_cast<std::uint64_t>(id) & 0xffffffffULL;
    const auto layer = static_cast<std::uint64_t>(id) >> 32;
    if (layer != (static_cast<std::uint64_t>(request.expertIds.front()) >> 32))
      throw std::runtime_error("relay input spans multiple layers");
    if (expert > 255)
      throw std::runtime_error("relay input expert ID is outside 0..255");
  }
  for (std::size_t first = 0; first < request.expertIds.size(); ++first)
    for (std::size_t second = first + 1; second < request.expertIds.size(); ++second)
      if ((static_cast<std::uint64_t>(request.expertIds[first]) & 0xffffffffULL) ==
          (static_cast<std::uint64_t>(request.expertIds[second]) & 0xffffffffULL))
        throw std::runtime_error("relay input contains duplicate expert IDs");
  for (const auto value : request.activations) {
    if (!std::isfinite(value))
      throw std::runtime_error("relay input activation is not finite");
  }
}

inline void
SparseExpertRelay::validateBatchResult(const BatchResult& result, const BatchRequest& request)
{
  if (result.expertIds != request.expertIds)
    throw std::runtime_error("relay output expert IDs differ from the request");
  if (result.rowCount != request.rowCount)
    throw std::runtime_error("relay output row count differs from the request");
  if (result.contributions.size() != request.expertIds.size() * request.rowCount * WIDTH)
    throw std::runtime_error("relay output contribution size does not match the request");
  for (const auto value : result.contributions) {
    if (!std::isfinite(value))
      throw std::runtime_error("relay output row is not finite");
  }
}

inline bool
SparseExpertRelay::sameBatchRequest(const BatchRequest& left, const BatchRequest& right)
{
  return left.expertIds == right.expertIds && left.rowCount == right.rowCount &&
    left.activations.size() == right.activations.size() &&
    std::memcmp(left.activations.data(), right.activations.data(),
                left.activations.size() * sizeof(float)) == 0;
}

inline bool
SparseExpertRelay::sameBatchResult(const BatchResult& left, const BatchResult& right)
{
  return left.expertIds == right.expertIds && left.rowCount == right.rowCount &&
    left.contributions.size() == right.contributions.size() &&
    std::memcmp(left.contributions.data(), right.contributions.data(),
                left.contributions.size() * sizeof(float)) == 0;
}

inline std::size_t
SparseExpertRelay::runBatched(const BatchDispatchHandler& dispatch,
                              const BatchReturnHandler& returned)
{
  if (!dispatch || !returned)
    throw std::invalid_argument("relay handlers must be set");
  std::size_t completed = 0;
  std::vector<std::uint8_t> headerBytes(HEADER_BYTES);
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
    std::size_t experts = 0;
    std::size_t rows = 0;
    decodeBatchHeader(headerBytes, experts, rows);
    if (experts == 0 || experts > MAX_BATCH_EXPERTS || rows == 0 || rows > MAX_BATCH_ROWS)
      throw std::runtime_error("batched relay frame declares an unsupported geometry");
    std::vector<std::uint8_t> requestBytes(experts * ID_BYTES + rows * WIDTH * FLOAT_BYTES);
    if (!readFrame(m_mainFd, requestBytes.data(), requestBytes.size(),
                   Clock::now() + m_frameTimeout, "main"))
      throw std::runtime_error("main relay stream ended inside a batch");
    const BatchRequest request = decodeBatchRequest(requestBytes, experts, rows);
    validateBatchRequest(request);

    const BatchRequest admitted = dispatch(completed, request);
    if (!sameBatchRequest(admitted, request))
      throw std::runtime_error(
        "admitted dispatch differs from the main backend frame");
    const auto admittedHeader = encodeBatchHeader(experts, rows);
    const auto admittedBytes = encodeBatchRequest(admitted);
    writeFrame(m_remoteFd, admittedHeader.data(), admittedHeader.size(),
               Clock::now() + m_frameTimeout, "remote");
    writeFrame(m_remoteFd, admittedBytes.data(), admittedBytes.size(),
               Clock::now() + m_frameTimeout, "remote");

    if (!readFrame(m_remoteFd, headerBytes.data(), headerBytes.size(),
                   Clock::now() + m_frameTimeout, "remote"))
      throw std::runtime_error("remote relay stream ended before a result");
    std::size_t returnedExperts = 0;
    std::size_t returnedRows = 0;
    decodeBatchHeader(headerBytes, returnedExperts, returnedRows);
    if (returnedExperts != experts || returnedRows != rows)
      throw std::runtime_error("remote backend returned a different geometry");
    std::vector<std::uint8_t> resultBytes(experts * ID_BYTES +
                                          experts * rows * WIDTH * FLOAT_BYTES);
    if (!readFrame(m_remoteFd, resultBytes.data(), resultBytes.size(),
                   Clock::now() + m_frameTimeout, "remote"))
      throw std::runtime_error("remote relay stream ended inside a batch");
    const BatchResult result = decodeBatchResult(resultBytes, experts, rows);
    validateBatchResult(result, request);

    const BatchResult admittedResult = returned(completed, result, request);
    if (!sameBatchResult(admittedResult, result))
      throw std::runtime_error(
        "admitted return differs from the remote backend frame");
    const auto admittedResultBytes = encodeBatchResult(admittedResult);
    writeFrame(m_mainFd, admittedHeader.data(), admittedHeader.size(),
               Clock::now() + m_frameTimeout, "main");
    writeFrame(m_mainFd, admittedResultBytes.data(), admittedResultBytes.size(),
               Clock::now() + m_frameTimeout, "main");
    ++completed;
  }
  return completed;
}


inline std::size_t
SparseExpertRelay::runPeerBatched(const BatchDispatchHandler& dispatch,
                                  const BatchReturnHandler& returned)
{
  if (!dispatch || !returned)
    throw std::invalid_argument("relay handlers must be set");
  if (m_peerMainFd < 0 || m_peerRemoteFd < 0)
    throw std::logic_error("peer relay descriptors are not configured");
  std::size_t completed = 0;
  std::vector<std::uint8_t> headerBytes(HEADER_BYTES);
  while (true) {
    if (!readFrame(m_mainFd, headerBytes.data(), HEADER_BYTES,
                   Clock::now() + m_frameTimeout, "main")) {
      if (completed == 0)
        throw std::runtime_error(
          "main relay stream ended before a completed dispatch");
      break;
    }
    if (completed == MAX_PEER_DISPATCHES)
      throw std::runtime_error(
        "relay accepts at most " + std::to_string(MAX_PEER_DISPATCHES) +
        " dispatches");
    std::size_t experts = 0;
    std::size_t rows = 0;
    decodeBatchHeader(headerBytes, experts, rows);
    if (experts == 0 || experts > MAX_BATCH_EXPERTS || rows == 0 ||
        rows > MAX_BATCH_ROWS)
      throw std::runtime_error("batched relay frame declares an unsupported geometry");
    std::vector<std::uint8_t> requestBytes(
      experts * ID_BYTES + rows * WIDTH * FLOAT_BYTES);
    if (!readFrame(m_mainFd, requestBytes.data(), requestBytes.size(),
                   Clock::now() + m_frameTimeout, "main"))
      throw std::runtime_error("main relay stream ended inside a batch");
    const BatchRequest request = decodeBatchRequest(requestBytes, experts, rows);
    validateBatchRequest(request);

    const BatchRequest admitted = dispatch(completed, request);
    if (!sameBatchRequest(admitted, request))
      throw std::runtime_error(
        "admitted dispatch differs from the main backend frame");

    // Dispatch the admitted request to the expert-role process.
    const auto admittedHeader = encodeBatchHeader(experts, rows);
    const auto admittedBytes = encodeBatchRequest(admitted);
    writeFrame(m_peerMainFd, admittedHeader.data(), admittedHeader.size(),
               Clock::now() + m_frameTimeout, "peer-main");
    writeFrame(m_peerMainFd, admittedBytes.data(), admittedBytes.size(),
               Clock::now() + m_frameTimeout, "peer-main");

    // Expert role: admission echoes the dispatch; forward it to the main
    // backend's receive stream first, then its contribution.  The no-admission
    // cost-probe protocol removes this separate round trip on both peers.
    const bool noAdmission = std::getenv("NDNSF_MOE_PROBE_EP_NO_ADMISSION") != nullptr;
    if (!noAdmission) {
      if (!readFrame(m_peerRemoteFd, headerBytes.data(), HEADER_BYTES,
                     Clock::now() + m_frameTimeout, "peer-remote"))
        throw std::runtime_error("peer relay stream ended before admission");
      std::size_t admittedExperts = 0;
      std::size_t admittedRows = 0;
      decodeBatchHeader(headerBytes, admittedExperts, admittedRows);
      if (admittedExperts != experts || admittedRows != rows)
        throw std::runtime_error("peer admission declares a different geometry");
      if (!readFrame(m_peerRemoteFd, requestBytes.data(), requestBytes.size(),
                     Clock::now() + m_frameTimeout, "peer-remote"))
        throw std::runtime_error("peer relay stream ended inside admission");
      const BatchRequest admission = decodeBatchRequest(requestBytes, experts, rows);
      if (!sameBatchRequest(admission, request))
        throw std::runtime_error("peer admission differs from the dispatch frame");
      writeFrame(m_remoteFd, admittedHeader.data(), admittedHeader.size(),
                 Clock::now() + m_frameTimeout, "main-out");
      writeFrame(m_remoteFd, requestBytes.data(), requestBytes.size(),
                 Clock::now() + m_frameTimeout, "main-out");
    }

    if (!readFrame(m_peerRemoteFd, headerBytes.data(), HEADER_BYTES,
                   Clock::now() + m_frameTimeout, "peer-remote"))
      throw std::runtime_error("peer relay stream ended before a contribution");
    std::size_t returnedExperts = 0;
    std::size_t returnedRows = 0;
    decodeBatchHeader(headerBytes, returnedExperts, returnedRows);
    if (returnedExperts != experts || returnedRows != rows)
      throw std::runtime_error("peer contribution declares a different geometry");
    std::vector<std::uint8_t> resultBytes(
      experts * ID_BYTES + experts * rows * WIDTH * FLOAT_BYTES);
    if (!readFrame(m_peerRemoteFd, resultBytes.data(), resultBytes.size(),
                   Clock::now() + m_frameTimeout, "peer-remote"))
      throw std::runtime_error("peer relay stream ended inside a contribution");
    const BatchResult result = decodeBatchResult(resultBytes, experts, rows);
    validateBatchResult(result, request);

    const BatchResult admittedResult = returned(completed, result, request);
    if (!sameBatchResult(admittedResult, result))
      throw std::runtime_error(
        "admitted return differs from the remote backend frame");
    const auto admittedResultBytes = encodeBatchResult(admittedResult);
    writeFrame(m_remoteFd, admittedHeader.data(), admittedHeader.size(),
               Clock::now() + m_frameTimeout, "main-out");
    writeFrame(m_remoteFd, admittedResultBytes.data(), admittedResultBytes.size(),
               Clock::now() + m_frameTimeout, "main-out");
    ++completed;
  }
  return completed;
}

} // namespace ndn_service_framework::test

#endif // NDNSF_TESTS_INTEGRATION_SPARSE_EXPERT_RELAY_HPP
