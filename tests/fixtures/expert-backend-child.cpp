#include "expert-backend-child.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/expert-parallel.hpp"

#include <boost/test/unit_test.hpp>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string_view>

#include <sys/socket.h>
#include <unistd.h>

namespace ndnsf::di::deepseek::tests {

std::vector<std::string>
expertChildArguments()
{
  return {"/proc/self/exe", "--run_test=ExpertParallel/BackendChild", "--log_level=nothing",
          "--report_level=no", "--", "--expert-cache", "1"};
}

std::vector<std::string>
expertChildEnvironment(const std::string& mode)
{
  // The umbrella test executable may initialize a KeyChain before this
  // child runs. Sibling backends must not contend for a default SQLite PIB.
  std::vector<std::string> fields{"NDNSF_EP_CHILD=" + mode,
                                  "NDN_CLIENT_PIB=pib-memory:", "NDN_CLIENT_TPM=tpm-memory:"};
  if (const auto* path = std::getenv("LD_LIBRARY_PATH"))
    fields.push_back(std::string("LD_LIBRARY_PATH=") + path);
  return fields;
}

BOOST_AUTO_TEST_SUITE(ExpertParallel)

// A separate process on each end exercises the installed serve protocol and
// the private socket ABI without a model or a GPU. No DI decisions live here.
BOOST_AUTO_TEST_CASE(BackendChild, *boost::unit_test::disabled())
{
  const auto* mode = std::getenv("NDNSF_EP_CHILD");
  if (!mode)
    return;
  const int mainFd = std::stoi(std::getenv("STRATA_NDNSF_EP_MAIN_FD"));
  const int peerFd = std::stoi(std::getenv("STRATA_NDNSF_EP_REMOTE_FD"));
  const bool remote = std::getenv("STRATA_NDNSF_EP_ROLE") != nullptr;
  std::cout << "READY 16 stop\n" << std::flush;
  std::string line;
  if (!remote && (!std::getline(std::cin, line) || line != "GEN 1 1,2,3"))
    return;
  if (std::string(mode) == "closed")
    return;
  if (std::string(mode) == "stall") {
    std::getline(std::cin, line);
    return;
  }
  if (std::string_view(mode) == "fragmented") {
    // One contribution per row lets the child echo the complete frame. Return
    // it in pieces that split the first ID and cross the ID/value boundary.
    BOOST_REQUIRE(remote);
    constexpr auto rows = ExpertBatch::MAX_ROWS;
    std::vector<std::uint8_t> frame(16 + rows * (8 + 2048 * sizeof(float)));
    BOOST_REQUIRE_EQUAL(::recv(mainFd, frame.data(), frame.size(), MSG_WAITALL),
                        static_cast<ssize_t>(frame.size()));
    std::size_t offset = 0;
    for (auto end : {std::size_t{19}, 16 + rows * 8 + 3, frame.size()}) {
      while (offset < end) {
        const auto n = ::send(peerFd, frame.data() + offset, end - offset, MSG_NOSIGNAL);
        BOOST_REQUIRE_GT(n, 0);
        offset += static_cast<std::size_t>(n);
      }
    }
    std::getline(std::cin, line);
    return;
  }
  const bool serialDecode = std::string_view(mode) == "serialDecode";
  const bool gather = std::getenv("STRATA_NDNSF_EP_GATHER") != nullptr;
  if (gather || serialDecode || std::string_view(mode) == "threeProviders") {
    constexpr std::size_t width = 2048;
    const auto rank = std::stoi(std::getenv("STRATA_NDNSF_EP_PARTITION"));
    const auto rows = [](std::initializer_list<std::pair<float, float>> values) {
      std::vector<float> dense(width * values.size());
      std::size_t offset = 0;
      for (const auto& [first, second] : values) {
        dense[offset] = first;
        dense[offset + 1] = second;
        offset += width;
      }
      return dense;
    };
    const auto exchange = [&](const std::vector<std::int64_t>& header,
                              const std::vector<float>& input,
                              const std::vector<float>& expectedRows) {
      const auto transfer = [](int fd, auto& buffer, bool write) {
        if (buffer.empty())
          return;
        const auto bytes = buffer.size() * sizeof(buffer.front());
        const auto n = write ? ::send(fd, buffer.data(), bytes, MSG_NOSIGNAL) :
                               ::recv(fd, buffer.data(), bytes, MSG_WAITALL);
        BOOST_REQUIRE_EQUAL(n, static_cast<ssize_t>(bytes));
      };
      auto receivedHeader = header;
      auto receivedInput = input;
      transfer(mainFd, receivedHeader, !remote);
      transfer(mainFd, receivedInput, !remote);
      BOOST_REQUIRE(receivedHeader == header && receivedInput == input);
      std::vector<float> result(expectedRows.size());
      if (remote) {
        for (std::size_t slot = 0; slot < static_cast<std::size_t>(header[0]); ++slot) {
          const auto id = receivedHeader[slot + 2];
          const auto row = id & ExpertBatch::PROMPT ? (id >> 8) & 255 : 0;
          for (std::size_t i = 0; i < width; ++i)
            result[slot * width + i] = receivedInput[row * width + i] * (id & 255);
        }
      }
      transfer(peerFd, receivedHeader, remote);
      transfer(peerFd, result, remote);
      BOOST_REQUIRE(receivedHeader == header && result == expectedRows);
    };
    const auto p = ExpertBatch::PROMPT;
    const auto nextLayer = std::int64_t{1} << 32;
    if (gather) {
      BOOST_REQUIRE(!remote);
      for (int block = 0; block < 4; ++block) {
        const bool prefill = block < 2;
        const int count = prefill ? 16 : 8;
        std::vector<std::int64_t> header{std::numeric_limits<std::int64_t>::min() + count,
                                         prefill ? 2 : 1};
        std::vector<float> local, peer;
        for (int slot = 0; slot < count; ++slot) {
          // Interleaved prefill followed by an all-remote and an all-local layer.
          const int expert = prefill ? 7 - slot % 8 : 2 * slot + (block == 2);
          const auto prefix = (block % 2 ? nextLayer : 0) | (prefill ? p : 0);
          header.push_back(prefix | ((slot / 8) << 8) | expert);
          auto& values = expert % 2 == rank ? local : peer;
          values.insert(values.end(), width, static_cast<float>(100 * block + slot + 1));
        }
        if (block == 1 && rank && std::string_view(mode) == "gatherOrder")
          std::swap(header[2], header[3]);
        exchange(header, local, peer);
      }
      const auto token = rank && std::string_view(mode) == "gatherToken" ? 6 : 7;
      std::cout << "T " << token << "\nDONE 1 3 1 1 length 0 0 0\n" << std::flush;
      std::getline(std::cin, line);
      return;
    }
    if (serialDecode || rank == 0) {
      exchange({3, 2, p + 5, p + 1, p + 257}, rows({{1, 2}, {3, 4}}),
               rows({{5, 10}, {1, 2}, {3, 4}}));
    }
    if (serialDecode) {
      // A single peer owns every odd expert. Change both the layer and
      // activation on the fixed dispatch so stale replies cannot pass.
      exchange({1, 1, 5}, rows({{4, 7}}), rows({{20, 35}}));
      exchange({2, 1, nextLayer + 7, nextLayer + 3}, rows({{2, 3}}),
               rows({{14, 21}, {6, 9}}));
    }
    else if (rank == 0) {
      exchange({2, 1, 5, 1}, rows({{4, 7}}), rows({{20, 35}, {4, 7}}));
      // Two exact return rows from one peer, deliberately in descending expert order.
      exchange({2, 1, nextLayer + 8, nextLayer + 5}, rows({{2, 3}}),
               rows({{16, 24}, {10, 15}}));
    }
    else if (rank == 1) {
      exchange({2, 2, p + 1, p + 257}, rows({{1, 2}, {3, 4}}),
               rows({{1, 2}, {3, 4}}));
      exchange({1, 1, 1}, rows({{4, 7}}), rows({{4, 7}}));
    }
    else {
      BOOST_REQUIRE_EQUAL(rank, 2);
      exchange({1, 1, p + 5}, rows({{1, 2}}), rows({{5, 10}}));
      exchange({1, 1, 5}, rows({{4, 7}}), rows({{20, 35}}));
      exchange({2, 1, nextLayer + 8, nextLayer + 5}, rows({{2, 3}}),
               rows({{16, 24}, {10, 15}}));
    }
    if (rank == 0)
      std::cout << "T 7\nDONE 1 3 1 1 length 0 0 0\n" << std::flush;
    std::getline(std::cin, line);
    return;
  }
  const auto transfer = [] (int fd, auto& values, bool write) {
    const auto size = sizeof(values);
    const auto n = write ? ::send(fd, values.data(), size, MSG_NOSIGNAL) :
                           ::recv(fd, values.data(), size, MSG_WAITALL);
    BOOST_REQUIRE_EQUAL(n, static_cast<ssize_t>(size));
  };
  const auto* repeat = std::getenv("NDNSF_EP_REPEAT");
  const int rounds = repeat && std::string_view(repeat) == "2" &&
                     std::string_view(mode) == "twoPhases" ? 2 : 1;
  for (int round = 0; round < rounds; ++round) {
    if (round && !remote) {
      BOOST_REQUIRE(std::getline(std::cin, line));
      BOOST_REQUIRE_EQUAL(line, "GEN 1 1,2,3");
    }
    const auto prompt = ExpertBatch::PROMPT;
    std::array<std::int64_t, 5> header{3, 2, prompt + 5, prompt + 1, prompt + 257};
    std::array<float, 4096> activation{1, 2};
    activation[2048] = 3;
    activation[2049] = 4;
    std::array<float, 6144> result{5, 10};
    result[2048] = 1;
    result[2049] = 2;
    result[4096] = 3;
    result[4097] = 4;
    auto wireHeader = header;
    auto wireActivation = activation;
    transfer(mainFd, wireHeader, !remote);
    transfer(mainFd, wireActivation, !remote);
    BOOST_REQUIRE(wireHeader == header && wireActivation == activation);
    if (remote && (std::string_view(mode) == "badRoutes" ||
                   std::string_view(mode) == "badRows")) {
      std::array<std::uint64_t, 2> reply{
        static_cast<std::uint64_t>(wireHeader[0]),
        static_cast<std::uint64_t>(wireHeader[1])};
      if (std::string_view(mode) == "badRoutes")
        ++reply[0];
      else
        ++reply[1];
      transfer(peerFd, reply, true);
      return;
    }
    auto wireResult = result;
    if (std::string_view(mode) == "truncated") {
      BOOST_REQUIRE_EQUAL(::send(peerFd, wireHeader.data(), 19, MSG_NOSIGNAL), 19);
      return;
    }
    if (std::string(mode) == "corrupt")
      ++wireHeader.back();
    transfer(peerFd, wireHeader, remote);
    transfer(peerFd, wireResult, remote);
    if (!remote) {
      BOOST_REQUIRE(wireHeader == header && wireResult == result);
    }
    if (std::string(mode) == "twoPhases") {
      std::array<std::int64_t, 4> decode{2, 1, 3, 1};
      std::array<float, 2048> row{4, 7};
      std::array<float, 4096> rows{12, 21};
      rows[2048] = 4;
      rows[2049] = 7;
      auto ids = decode;
      auto input = row;
      auto output = rows;
      transfer(mainFd, ids, !remote);
      transfer(mainFd, input, !remote);
      BOOST_REQUIRE(ids == decode && input == row);
      transfer(peerFd, ids, remote);
      transfer(peerFd, output, remote);
      BOOST_REQUIRE(ids == decode && output == rows);
    }
    if (!remote) {
      std::cout << "T 7\nDONE 1 3 1 1 length 0 0 0\n" << std::flush;
    }
  }
  std::getline(std::cin, line);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::deepseek::tests
