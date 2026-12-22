// Exercise the production forwarder with real NDN packets over Unix streams.
#include "Experiments/qwen4-ep/tensor-exchange.hpp"
#include "Experiments/qwen4-ep/tensor-segment.hpp"
#include "tests/boost-test.hpp"
#include "tests/fixtures/test-resource-paths.hpp"

#include <ndn-cxx/data.hpp>
#include <ndn-cxx/interest.hpp>
#include <ndn-cxx/mgmt/control-response.hpp>
#include <ndn-cxx/mgmt/nfd/control-parameters.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>

#include <boost/asio/ip/udp.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Socket = boost::asio::local::stream_protocol::socket;

void
check(bool ok, const char* message)
{
  BOOST_REQUIRE_MESSAGE(ok, message);
}

class Forwarder
{
public:
  Forwarder(const char* binary, bool pollsAfterRead)
  {
    std::vector<std::string> args{
      binary, "--route", "/ep", "a", "--route", "/ep/b", "b",
      "--route", "/ep/c", "c", "--route", "/ep/d", "d", "--timing",
    };
    if (pollsAfterRead) {
      args.push_back("--workers");
      args.push_back("1");
      args.push_back("--poll-after-read");
    }
    start(args);
  }

  explicit
  Forwarder(std::vector<std::string> args)
  {
    start(args);
  }

private:
  void
  start(std::vector<std::string>& args)
  {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& arg : args)
      argv.push_back(arg.data());
    argv.push_back(nullptr);

    auto path = (std::filesystem::temp_directory_path() / "ndnsf-forward-XXXXXX").string();
    check(mkdtemp(path.data()) != nullptr, "mkdtemp");
    m_path = path;
    m_child = fork();
    if (m_child == 0) {
      alarm(30);
      if (chdir(path.c_str()) == 0)
        execv(argv.front(), argv.data());
      _exit(126);
    }
    if (m_child < 0) {
      rmdir(path.c_str());
      throw std::runtime_error("fork");
    }
  }

public:
  ~Forwarder()
  {
    if (m_child > 0)
      stop();
    std::error_code ec;
    std::filesystem::remove_all(m_path, ec);
  }

  bool
  stop()
  {
    kill(m_child, SIGTERM);
    int status = -1;
    while (waitpid(m_child, &status, 0) < 0 && errno == EINTR) {
    }
    m_child = -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
           std::filesystem::is_empty(m_path);
  }

  Socket
  connect(const std::string& name)
  {
    for (unsigned i = 0; i < 300; ++i) {
      Socket socket(m_io);
      boost::system::error_code error;
      socket.connect(boost::asio::local::stream_protocol::endpoint(m_path + "/" + name), error);
      if (!error)
        return socket;
      std::this_thread::sleep_for(10ms);
    }
    throw std::runtime_error("forwarder not ready");
  }

private:
  std::string m_path;
  pid_t m_child = -1;
  boost::asio::io_context m_io;
};

void
sendFrame(Socket& socket, const ndn::Block& block)
{
  boost::asio::write(socket, boost::asio::buffer(block.data(), block.size()));
}

void
expectFrame(Socket& socket, const ndn::Block& block)
{
  pollfd descriptor{socket.native_handle(), POLLIN, 0};
  check(poll(&descriptor, 1, 2000) == 1, "no forwarded packet");
  std::vector<std::uint8_t> bytes(block.size());
  boost::asio::read(socket, boost::asio::buffer(bytes));
  check(std::equal(bytes.begin(), bytes.end(), block.data()), "wrong wire packet");
}

void
expectQuiet(Socket& socket)
{
  pollfd fd{socket.native_handle(), POLLIN, 0};
  check(poll(&fd, 1, 25) == 0, "unrequested frame or disconnect");
}

ndn::Block
interest(const ndn::Name& name)
{
  return ndn::Interest(name).setMustBeFresh(true).wireEncode();
}

void
test(const char* binary, bool pollsAfterRead)
{
  Forwarder server(binary, pollsAfterRead);
  auto a = server.connect("a");
  auto b = server.connect("b");
  auto c = server.connect("c");
  auto d = server.connect("d");
  // A duplicate live connection cannot replace the Producer.
  auto duplicate = server.connect("d");
  std::uint8_t byte;
  boost::system::error_code ec;
  duplicate.read_some(boost::asio::buffer(&byte, 1), ec);
  check(ec == boost::asio::error::eof, "duplicate face");

  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  auto data = [&keys](const ndn::Name& name) {
    ndn::Data packet(name);
    packet.setContent(std::vector<std::uint8_t>(8192, 0x52));
    keys.sign(packet, ndn::signingWithSha256());
    return packet.wireEncode();
  };
  const auto na = ndn::Name("/ep/bb").appendSegment(252);
  const auto nb = ndn::Name("/ep/b").appendSegment(252);
  const auto nc = ndn::Name("/ep/c").appendSegment(252);
  const auto ia = interest(na), ib = interest(nb), ic = interest(nc);
  const auto da = data(na), db = data(nb), dc = data(nc);

  // 252 is the final single-octet VAR-NUMBER, including in a Name length.
  const auto boundary = ndn::Name("/ep/b").append(std::string(243, 'v'));
  BOOST_REQUIRE_EQUAL(boundary.wireEncode().value_size(), 252);
  const auto request = interest(boundary);
  const auto response = data(boundary);
  sendFrame(a, request);
  expectFrame(b, request);
  sendFrame(b, response);
  expectFrame(a, response);

  // The EP manifest binds each source segment by implicit digest. An
  // unrelated encoding of the same explicit Name cannot consume that entry.
  const auto full = interest(ndn::Data(db).getFullName());
  ndn::Data other(nb);
  other.setContent(std::vector<std::uint8_t>(8192, 0x51));
  keys.sign(other, ndn::signingWithSha256());
  sendFrame(a, full);
  expectFrame(b, full);
  sendFrame(c, ib);
  expectFrame(b, ib);
  sendFrame(b, other.wireEncode());
  expectFrame(c, other.wireEncode());
  expectQuiet(a);
  sendFrame(b, db);
  expectFrame(a, db);
  expectQuiet(c);
  sendFrame(a, full);
  expectFrame(b, full);
  sendFrame(a, ib);
  expectFrame(b, ib);
  sendFrame(b, db);
  expectFrame(a, db);
  expectQuiet(a);

  // Concurrent directed ring. Each connection both produces and consumes.
  for (int i = 0; i < 100; ++i) {
    sendFrame(a, ib);
    sendFrame(b, ic);
    sendFrame(c, ia);
    expectFrame(a, ia);
    expectFrame(b, ib);
    expectFrame(c, ic);
    sendFrame(a, da);
    sendFrame(b, db);
    sendFrame(c, dc);
    expectFrame(a, db);
    expectFrame(b, dc);
    expectFrame(c, da);
  }
  expectQuiet(d);

  // Fragmented writes, duplicate requests, two downstreams, and wrong source.
  boost::asio::write(a, boost::asio::buffer(ib.data(), 1));
  expectQuiet(b);
  boost::asio::write(a, boost::asio::buffer(ib.data() + 1, ib.size() - 1));
  expectFrame(b, ib);
  sendFrame(a, ib);
  expectFrame(b, ib);
  sendFrame(c, ib);
  expectFrame(b, ib);
  sendFrame(d, db);
  sendFrame(b, dc);
  expectQuiet(a);
  expectQuiet(c);
  sendFrame(b, db);
  expectFrame(a, db);
  expectFrame(c, db);
  sendFrame(b, db);
  expectQuiet(a);
  expectQuiet(c);
  expectQuiet(b);
  expectQuiet(d);

  sendFrame(a, interest(ndn::Name("/elsewhere")));
  sendFrame(a, ndn::Interest(nb).setCanBePrefix(true).wireEncode());
  expectQuiet(b);
  const auto brief = ndn::Interest(nb, ndn::time::milliseconds(10)).wireEncode();
  sendFrame(a, brief);
  expectFrame(b, brief);
  std::this_thread::sleep_for(25ms);
  sendFrame(b, db);
  expectQuiet(a);

  sendFrame(c, ib);
  expectFrame(b, ib);
  c.close();
  std::this_thread::sleep_for(100ms);
  c = server.connect("c");
  sendFrame(c, ia);
  expectFrame(a, ia);
  sendFrame(b, db);
  expectQuiet(c);
  sendFrame(a, da);
  expectFrame(c, da);

  // Queue more than the kernel send buffer to an unread D. An Interest
  // behind those frames must still reach C before D starts reading.
  std::vector<ndn::Block> burst;
  for (int i = 0; i < 440; ++i) {
    burst.push_back(interest(ndn::Name("/ep/d").append(std::string(8192, 'z')).appendSegment(i)));
    sendFrame(a, burst.back());
  }
  sendFrame(a, ic);
  expectFrame(c, ic);
  sendFrame(c, dc);
  expectFrame(a, dc);
  for (const auto& frame : burst)
    expectFrame(d, frame);

  // Repeated Interests refresh existing entries. Only D is disconnected
  // on overflow. No shutdown path depends on D draining its socket.
  for (int pass = 0; pass < 2; ++pass) {
    for (const auto& frame : burst)
      sendFrame(a, frame);
  }
  sendFrame(a, ib);
  expectFrame(b, ib);
  sendFrame(b, db);
  expectFrame(a, db);
  std::vector<std::uint8_t> drain(65536);
  while (d.read_some(boost::asio::buffer(drain), ec) > 0) {
  }
  check(ec == boost::asio::error::eof, "slow client did not disconnect");

  // An offline longer route cannot fall back to A. Pending records are
  // bounded per Producer and disappear with that Producer connection.
  sendFrame(c, burst.front());
  expectQuiet(a);
  for (int i = 0; i < 1024; ++i) {
    const auto frame = interest(ndn::Name("/ep/c").appendSequenceNumber(i));
    sendFrame(a, frame);
    expectFrame(c, frame);
  }
  sendFrame(a, ic);
  expectQuiet(c);
  c.close();
  std::this_thread::sleep_for(100ms);
  c = server.connect("c");
  sendFrame(c, ia);
  expectFrame(a, ia);
  sendFrame(a, da);
  expectFrame(c, da);
  sendFrame(a, ic);
  expectFrame(c, ic);
  sendFrame(c, dc);
  expectFrame(a, dc);
  check(server.stop(), "unclean shutdown");
}

} // namespace

static void
checkUdpAggregation(bool node)
{
  using Udp = boost::asio::ip::udp;
  boost::asio::io_context io;
  const Udp::endpoint local(boost::asio::ip::address_v4::loopback(), 0);
  std::vector<Udp::socket> leaves, reservations;
  std::vector<Udp::endpoint> ports;
  std::vector<std::string> args{ndnsf::test::testBinaryPath("fast-ndn-forwarding").string()};
  if (node)
    args.insert(args.end(), {"--node", "n", "--cs-max-packets", "64"});
  for (int i = 0; i < (node ? 4 : 3); ++i) {
    leaves.emplace_back(io, local);
    reservations.emplace_back(io, local);
    ports.push_back(reservations.back().local_endpoint());
    const auto prefix = "/leaf/" + std::to_string(i);
    const auto from = "127.0.0.1:" + std::to_string(ports.back().port());
    const auto to = "127.0.0.1:" + std::to_string(leaves.back().local_endpoint().port());
    if (node)
      args.insert(args.end(), {"--link", from, to, "--prefix", prefix});
    else
      args.insert(args.end(), {"--udp-route", prefix, from, to});
  }
  reservations.clear();
  Forwarder server(std::move(args));
  const auto send = [&](unsigned leaf, const ndn::Block& block) {
    leaves[leaf].send_to(boost::asio::buffer(block.data(), block.size()), ports[leaf]);
  };
  const auto ready = [&](unsigned leaf, int ms) {
    pollfd fd{leaves[leaf].native_handle(), POLLIN, 0};
    return poll(&fd, 1, ms) == 1 && (fd.revents & POLLIN);
  };
  const auto expect = [&](unsigned leaf, const ndn::Block& block) {
    BOOST_REQUIRE(ready(leaf, 1000));
    std::array<std::uint8_t, ndn::MAX_NDN_PACKET_SIZE> bytes;
    Udp::endpoint from;
    const auto n = leaves[leaf].receive_from(boost::asio::buffer(bytes), from);
    BOOST_REQUIRE(from == ports[leaf]);
    BOOST_REQUIRE_EQUAL(n, block.size());
    BOOST_CHECK(std::equal(bytes.begin(), bytes.begin() + n, block.data()));
  };
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  ndn::Data packet(ndn::Name("/leaf/0/x").appendSegment(0));
  packet.setContent(std::vector<std::uint8_t>(7168, 42));
  keys.sign(packet, ndn::signingWithSha256());
  const auto query = interest(packet.getFullName());
  for (int i = 0; i < 100; ++i) {
    send(1, query);
    if (ready(0, 25))
      break;
  }
  expect(0, query);
  send(2, query);
  BOOST_CHECK(!ready(0, 50));
  send(1, query);
  expect(0, query);
  send(2, packet.wireEncode());
  BOOST_CHECK(!ready(1, 25));
  send(0, packet.wireEncode());
  expect(1, packet.wireEncode());
  expect(2, packet.wireEncode());
  send(0, packet.wireEncode());
  BOOST_CHECK(!ready(1, 25));
  BOOST_CHECK(!ready(2, 25));
  if (node) {
    // Cross the queue capacity and force the receive buffers to be reused.
    std::vector<ndn::Block> originals;
    constexpr unsigned COUNT = 80;
    for (unsigned i = 1; i <= COUNT; ++i) {
      ndn::Data data(ndn::Name("/leaf/0/x").appendSegment(i));
      data.setFreshnessPeriod(ndn::time::milliseconds(60000));
      data.setContent(std::vector<std::uint8_t>(512, i));
      keys.sign(data, ndn::signingWithSha256());
      originals.push_back(data.wireEncode());
      const auto request = interest(data.getName());
      send(1, request);
      expect(0, request);
      // The final unicast must stay behind all preceding multicast replies.
      if (i != COUNT) {
        send(2, request);
        send(3, request);
      }
    }
    BOOST_REQUIRE(!ready(0, 50));
    for (const auto& original : originals)
      send(0, original);
    for (const auto& original : originals) {
      expect(1, original);
      if (&original != &originals.back()) {
        expect(2, original);
        expect(3, original);
      }
    }
    BOOST_CHECK(!ready(2, 25));
    BOOST_CHECK(!ready(3, 25));
    // Both downstreams sharing a queue must receive even the packets evicted
    // from the 64-entry CS. Late full-name hits use the retained wire.
    for (auto it = originals.end() - 64; it != originals.end(); ++it)
      send(1, interest(ndn::Data(*it).getFullName()));
    for (auto it = originals.end() - 64; it != originals.end(); ++it)
      expect(1, *it);
    BOOST_CHECK(!ready(0, 25));
    const auto evicted = interest(ndn::Data(originals.front()).getFullName());
    send(3, evicted);
    expect(0, evicted);
    send(0, originals.front());
    expect(3, originals.front());
  }
  BOOST_CHECK(server.stop());
}

BOOST_AUTO_TEST_CASE(FastNdnUdpAggregatesExactInterestsAndPreservesRetries)
{
  checkUdpAggregation(false);
}

BOOST_AUTO_TEST_CASE(FastNodeOrdersMulticastAndCachedUdpReplies)
{
  checkUdpAggregation(true);
}

BOOST_AUTO_TEST_CASE(FastNdnForwardingRoutesExactPackets)
{
  const auto binary = ndnsf::test::testBinaryPath("fast-ndn-forwarding");
  test(binary.c_str(), false);
}

BOOST_AUTO_TEST_CASE(FastNdnForwardingPollsAfterRead)
{
  const auto binary = ndnsf::test::testBinaryPath("fast-ndn-forwarding");
  test(binary.c_str(), true);
}

BOOST_AUTO_TEST_CASE(FastNdnForwardingBareTensorSegmentHint)
{
  using ndnsf::di::ep::isBareTensorSegment;
  const ndn::Name prefix("/ep/a");
  const auto name = ndn::Name(prefix).append(std::string(250, 'p')).appendSegment(7);
  BOOST_REQUIRE_GT(name.wireEncode().value_size(), 252);

  const auto request = interest(name);
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  ndn::Data packet(name);
  packet.setContent(std::vector<std::uint8_t>(16, 0x52));
  keys.sign(packet, ndn::signingWithSha256());
  const auto response = packet.wireEncode();
  const std::vector<std::uint8_t> requestWire(request.begin(), request.end());
  const std::vector<std::uint8_t> responseWire(response.begin(), response.end());

  BOOST_CHECK(isBareTensorSegment(request, prefix));
  BOOST_CHECK(isBareTensorSegment(response, prefix));
  BOOST_CHECK_EQUAL_COLLECTIONS(request.begin(), request.end(), requestWire.begin(),
                                requestWire.end());
  BOOST_CHECK_EQUAL_COLLECTIONS(response.begin(), response.end(), responseWire.begin(),
                                responseWire.end());

  BOOST_CHECK(!isBareTensorSegment(response, ndn::Name("/ep/b")));

  const auto similar = ndn::Name("/ep/ab").appendSegment(7);
  BOOST_CHECK(!isBareTensorSegment(interest(similar), prefix));

  const auto manifest = ndn::Name(prefix).append("MANIFEST");
  BOOST_CHECK(!isBareTensorSegment(interest(manifest), prefix));

  const auto middle = ndn::Name(prefix).appendSegment(7).append("tail");
  BOOST_CHECK(!isBareTensorSegment(interest(middle), prefix));

  const auto wrongOuter = ndn::Block(ndn::tlv::Content, name.wireEncode());
  BOOST_CHECK(!isBareTensorSegment(wrongOuter, prefix));

  BOOST_CHECK(!isBareTensorSegment(request, ndn::Name()));

  const auto embedded = ndn::Name(prefix).append(std::string("\x32\x01\x07", 3));
  BOOST_CHECK(!isBareTensorSegment(interest(embedded), prefix));

  // A Name length outside the packet, then a segment length outside the Name.
  const std::uint8_t truncated[] = {5, 8, 7, 7, 8, 1, 'a', 50, 1, 7};
  const std::uint8_t overrun[] = {5, 9, 7, 6, 8, 1, 'a', 50, 2, 7, 0};
  BOOST_CHECK(!isBareTensorSegment(ndn::Block(truncated), ndn::Name("/a")));
  BOOST_CHECK(!isBareTensorSegment(ndn::Block(overrun), ndn::Name("/a")));
}

BOOST_AUTO_TEST_CASE(FastTensorExchangeRecordsFollowRetriesAcrossRequests)
{
  using namespace ndnsf::di::ep;
  const ndn::Name prefix("/ep/a");
  TensorExchangeLog log(3, false);
  const auto record = [&](const char* request, const char* op, int segment,
                          bool data, std::size_t bytes, std::int64_t us) {
    auto name = ndn::Name(prefix).append("REQUEST").append(request).append("OP")
                                .append("EXPERT_RETURN").append("INDEX").append(op)
                                .append("RANK").append("1").appendSegment(segment);
    const auto packet = interest(name);
    ndn::span<const std::uint8_t> value;
    BOOST_REQUIRE(isBareTensorSegment(packet, prefix, &value));
    const auto encoded = name.wireEncode().value_bytes();
    BOOST_REQUIRE_EQUAL_COLLECTIONS(value.begin(), value.end(), encoded.begin(), encoded.end());
    log.recordSegment(value, prefix.size(), bytes, data, !data, us);
  };
  record("cold", "1", 0, false, 80, 10);
  record("cold", "1", 1, false, 81, 11);
  record("cold", "1", 0, true, 300, 20);
  record("cold", "10", 0, false, 82, 21);
  record("warm", "1", 0, false, 83, 22);
  record("warm", "2", 1, false, 84, 23); // Capacity reached.
  record("cold", "1", 1, false, 85, 24);
  record("cold", "1", 1, true, 301, 30);

  std::ostringstream output;
  log.report(output);
  const auto text = output.str();
  const std::string cold = "/8=ep/8=a/8=REQUEST/8=cold/8=OP/8=EXPERT_RETURN/8=INDEX/8=";
  BOOST_CHECK_NE(text.find(cold + "1 interests=3 interestBytes=246 data=0 "
                           "dataBytes=0 receivedInterests=0 receivedInterestBytes=0 "
                           "receivedData=2 receivedDataBytes=601 firstInterestUs=10 lastDataUs=30"),
                 std::string::npos);
  BOOST_CHECK_NE(text.find(cold + "10 interests=1 interestBytes=82"), std::string::npos);
  BOOST_CHECK_NE(text.find("8=warm/8=OP/8=EXPERT_RETURN/8=INDEX/8=1 interests=1 interestBytes=83"),
                 std::string::npos);
  BOOST_CHECK_NE(text.find("EP_EXCHANGE_WIRE_LIMIT reached"), std::string::npos);
  BOOST_CHECK_EQUAL(std::count(text.begin(), text.end(), '\n'), 4);
}

BOOST_AUTO_TEST_CASE(FastTensorExchangeBinaryKeysOwnDetailedSamples)
{
  using namespace ndnsf::di::ep;
  TensorExchangeLog log(2, true);
  const auto record = [&] (const char* request, std::int64_t us) {
    auto name = ndn::Name(request).append("OP").append("EXPERT_RETURN").append("INDEX")
                                  .append("1").appendSegment(2);
    log.record(name, 2, 100, false, true, us);
    log.record(name, 2, 200, true, false, us + 1);
  };
  record("/ep/a/REQUEST/x%00a", 11);
  record("/ep/a/REQUEST/x%00b", 21);

  std::ostringstream output;
  log.report(output);
  std::istringstream input(output.str());
  std::string line;
  bool seenA = false;
  bool seenB = false;
  while (std::getline(input, line)) {
    const bool a = line.find("/8=REQUEST/8=x%00a/") != std::string::npos;
    const bool b = line.find("/8=REQUEST/8=x%00b/") != std::string::npos;
    BOOST_REQUIRE(a != b);
    BOOST_CHECK(!(a ? seenA : seenB));
    (a ? seenA : seenB) = true;
    BOOST_CHECK_NE(line.find(a ? "segmentInterestUs=0,0,11," : "segmentInterestUs=0,0,21,"),
                   std::string::npos);
    BOOST_CHECK_NE(line.find(a ? "segmentDataUs=0,0,12," : "segmentDataUs=0,0,22,"),
                   std::string::npos);
  }
  BOOST_CHECK(seenA && seenB);
}

BOOST_AUTO_TEST_CASE(FastNodeRegistersAndBoundsOriginalData)
{
  const auto binary = ndnsf::test::testBinaryPath("fast-ndn-forwarding");
  Forwarder server({binary.string(), "--node", "n", "--cs-max-packets", "1"});
  auto producer = server.connect("n");
  auto a = server.connect("n");
  auto b = server.connect("n");
  auto registration = [&](bool add) {
    ndn::nfd::ControlParameters params;
    params.setName(ndn::Name("/test"));
    ndn::Name name("/localhost/nfd/rib");
    name.append(add ? "register" : "unregister").append(params.wireEncode());
    sendFrame(producer, interest(name));
    std::array<uint8_t, 4096> wire;
    pollfd fd{producer.native_handle(), POLLIN, 0};
    check(poll(&fd, 1, 2000) == 1, "registration timed out");
    const auto n = producer.read_some(boost::asio::buffer(wire));
    const ndn::Data response(ndn::Block({wire.data(), n}));
    check(response.getName() == name, "mismatched RIB reply");
    ndn::mgmt::ControlResponse result(response.getContent().blockFromValue());
    check(result.getCode() == 200, "registration rejected");
  };
  registration(true);
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  auto makeData = [&](const char* name, int ms) {
    ndn::Data data{ndn::Name(name)};
    data.setFreshnessPeriod(ndn::time::milliseconds(ms));
    keys.sign(data, ndn::signingWithSha256());
    return data.wireEncode();
  };
  const auto first = makeData("/test/one", 60000);
  const auto second = makeData("/test/two", 80);
  const auto ia = interest(ndn::Name("/test/one"));
  const auto ib = interest(ndn::Name("/test/two"));
  sendFrame(a, ia);
  expectFrame(producer, ia);
  sendFrame(b, ia);
  expectQuiet(producer);
  sendFrame(b, first);
  expectQuiet(a);
  sendFrame(producer, first);
  expectFrame(a, first);
  expectFrame(b, first);
  const auto full = interest(ndn::Data(first).getFullName());
  sendFrame(a, full);
  expectFrame(a, first);
  expectQuiet(producer);
  const auto wrong = interest(ndn::Data(makeData("/test/one", 1234)).getFullName());
  sendFrame(a, wrong);
  expectFrame(producer, wrong);
  sendFrame(producer, first);
  expectQuiet(a);
  sendFrame(a, ib);
  expectFrame(producer, ib);
  sendFrame(producer, second);
  expectFrame(a, second);
  sendFrame(a, ia);
  expectFrame(producer, ia); // First entry was evicted at capacity.
  std::this_thread::sleep_for(100ms);
  sendFrame(a, ib);
  expectFrame(producer, ib);
  auto prefix = ndn::Interest(ndn::Name("/test")).setCanBePrefix(true).wireEncode();
  sendFrame(b, prefix);
  expectFrame(producer, prefix);
  sendFrame(producer, first);
  expectFrame(b, first);
  expectFrame(a, first);
  registration(false);
  sendFrame(a, ib);
  expectQuiet(producer);
  registration(true);
  sendFrame(a, ib);
  expectFrame(producer, ib);
  producer.close();
  std::this_thread::sleep_for(50ms);
  auto replacement = server.connect("n");
  sendFrame(replacement, second);
  expectQuiet(a);
  check(server.stop(), "Fast node shutdown");
}

BOOST_AUTO_TEST_CASE(FastNodeInheritsGroupAcrossVersionedLocalRegistration)
{
  using Udp = boost::asio::ip::udp;
  boost::asio::io_context io;
  const Udp::endpoint local(boost::asio::ip::address_v4::loopback(), 0);
  Udp::socket peer(io, local), reservation(io, local);
  const auto address = [](const Udp::socket& socket) {
    return "127.0.0.1:" + std::to_string(socket.local_endpoint().port());
  };
  const auto endpoint = address(reservation);
  reservation.close();
  Forwarder server({ndnsf::test::testBinaryPath("fast-ndn-forwarding").string(),
                    "--node", "n", "--cs-max-packets", "0", "--multicast", "/g",
                    "--link", endpoint, address(peer), "--prefix", "/g"});
  auto participant = server.connect("n");
  ndn::nfd::ControlParameters params;
  ndn::Name version("/g");
  version.appendVersion(3);
  params.setName(version);
  ndn::Name name("/localhost/nfd/rib/register");
  sendFrame(participant, interest(name.append(params.wireEncode())));
  std::array<uint8_t, ndn::MAX_NDN_PACKET_SIZE> bytes;
  pollfd fd{participant.native_handle(), POLLIN, 0};
  check(poll(&fd, 1, 2000) == 1, "registration timed out");
  participant.read_some(boost::asio::buffer(bytes));
  const auto sync = ndn::Interest(version).setApplicationParameters(
    ndn::Block(ndn::tlv::ApplicationParameters)).wireEncode();
  sendFrame(participant, sync);
  pollfd network{peer.native_handle(), POLLIN, 0};
  check(poll(&network, 1, 2000) == 1, "local registration hid the multicast route");
  const auto size = peer.receive(boost::asio::buffer(bytes));
  BOOST_REQUIRE_EQUAL(size, sync.size());
  BOOST_CHECK(std::equal(bytes.begin(), bytes.begin() + size, sync.data()));
  expectQuiet(participant);
  check(server.stop(), "Fast node shutdown");
}

BOOST_AUTO_TEST_CASE(FastNodeBoundsUdpBurstsAndKeepsOnlyFreshOriginals)
{
  using Udp = boost::asio::ip::udp;
  boost::asio::io_context io;
  const Udp::endpoint local(boost::asio::ip::address_v4::loopback(), 0);
  Udp::socket peer(io, local), reservation(io, local);
  const auto address = [](const Udp::endpoint& ep) {
    return "127.0.0.1:" + std::to_string(ep.port());
  };
  const auto target = reservation.local_endpoint();
  reservation.close();
  Forwarder server({ndnsf::test::testBinaryPath("fast-ndn-forwarding").string(),
                    "--node", "n", "--cs-max-packets", "2",
                    "--link", address(target), address(peer.local_endpoint()), "--prefix", "/p"});
  auto reader = server.connect("n");
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto cert = keys.createIdentity(ndn::Name("/p")).getDefaultKey().getDefaultCertificate();
  std::vector<ndn::Block> packets;
  pollfd network{peer.native_handle(), POLLIN, 0};
  auto request = [&](const ndn::Name& name) {
    auto wire = interest(name);
    sendFrame(reader, wire);
    check(poll(&network, 1, 2000) == 1, "missing upstream Interest");
    std::array<uint8_t, ndn::MAX_NDN_PACKET_SIZE> bytes;
    const auto size = peer.receive(boost::asio::buffer(bytes));
    BOOST_REQUIRE_EQUAL(size, wire.size());
    BOOST_CHECK(std::equal(bytes.begin(), bytes.begin() + size, wire.data()));
  };
  for (unsigned i = 0; i < 19; ++i) {
    ndn::Data packet(ndn::Name("/p").appendSegment(i));
    request(packet.getName());
    packet.setFreshnessPeriod(ndn::time::milliseconds(i == 18 ? 0 : 60000));
    packet.setContent(std::vector<uint8_t>(4100, 1));
    keys.sign(packet, i == 17 ? ndn::security::signingByCertificate(cert)
                              : ndn::signingWithSha256());
    if (i == 0) {
      // A truncated datagram must not masquerade as a maximum-sized Data.
      const auto size = ndn::MAX_NDN_PACKET_SIZE - packet.wireEncode().size() + 4100;
      packet.setContent(std::vector<uint8_t>(size, 1));
      keys.sign(packet, ndn::signingWithSha256());
      const auto& full = packet.wireEncode();
      BOOST_REQUIRE_EQUAL(full.size(), ndn::MAX_NDN_PACKET_SIZE);
      ndn::Buffer oversized(full.begin(), full.end());
      oversized.push_back(0);
      peer.send_to(boost::asio::buffer(oversized.data(), oversized.size()), target);
      expectQuiet(reader);
    }
    packets.push_back(packet.wireEncode());
  }
  for (const auto& packet : packets)
    peer.send_to(boost::asio::buffer(packet.data(), packet.size()), target);
  for (const auto& packet : packets)
    expectFrame(reader, packet);
  for (auto i : {16, 17}) {
    sendFrame(reader, interest(ndn::Data(packets[i]).getFullName()));
    expectFrame(reader, packets[i]);
  }
  request(ndn::Data(packets[15]).getName());
  request(ndn::Data(packets[18]).getName());

  // Exercise the key-locator-free HMAC envelope used by group members.
  // The forwarder treats the tag as opaque and preserves the entire packet.
  for (int ms : {60000, 0}) {
    ndn::Data packet(ndn::Name("/p/group").appendSegment(ms));
    packet.setFreshnessPeriod(ndn::time::milliseconds(ms));
    packet.setContent(std::vector<uint8_t>(7168, 0x42));
    packet.setSignatureInfo(ndn::SignatureInfo(ndn::tlv::SignatureHmacWithSha256));
    packet.setSignatureValue(std::vector<uint8_t>(32, 0xa5));
    request(packet.getName());
    const auto& wire = packet.wireEncode();
    peer.send_to(boost::asio::buffer(wire.data(), wire.size()), target);
    expectFrame(reader, wire);
    if (ms > 0) {
      sendFrame(reader, interest(packet.getFullName()));
      expectFrame(reader, wire);
    }
    else {
      request(packet.getName());
    }
  }
  check(server.stop(), "Fast node shutdown");
}
