#include "selected-expert.hpp"
#include "tensor-segment.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/runtime-logging.hpp"
#include "ndn-service-framework/CertificatePublisher.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"
#include "ndn-service-framework/common.hpp"

#include <ndn-cxx/lp/fields.hpp>
#include <ndn-cxx/lp/packet.hpp>
#include <ndn-cxx/transport/unix-transport.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <string_view>

namespace {

using namespace ndn_service_framework;
using namespace ndnsf::di;
using namespace ndnsf::di::ep;
using namespace std::chrono_literals;

// Fixed placement for the two-card qualification. Use the existing MiniNDN
// trust hierarchy with a separate PIB/TPM in every process.
const ndn::Name GROUP("/example/uav");
const ndn::Name CONTROLLER("/example/uav/controller");
const ndn::Name USER("/example/uav/gs");
const ndn::Name SERVICE("/Inference/ExpertStream");
const ndn::Name MAIN("/example/uav/compute");
const ndn::Name REMOTE("/example/uav/source-adapter/UAV1");
const std::string GROUP_ID = "expert-stream";
constexpr int TIMEOUT_MS = 3600000;
constexpr int ACK_MS = 2000;

// Observe the actual outgoing Unix Face. Retries add bytes and packets,
// never an extra logical exchange. No content is retained.
class TensorTransport final : public ndn::UnixTransport
{
public:
  TensorTransport(const std::string& socket, const ndn::Name& producer, const ndn::Name& peer,
                  bool edgeMac, std::size_t rounds, const char* tensorSocket)
    : ndn::UnixTransport(socket)
    , m_fast(tensorSocket ? std::make_unique<ndn::UnixTransport>(tensorSocket) : nullptr)
    , m_local(makeProducerDataPrefix(producer, "NDNSF-DI", "tensor"))
    , m_peer(makeProducerDataPrefix(peer, "NDNSF-DI", "tensor"))
    , m_edgeMac(edgeMac)
    , m_rootLimit(25601 * rounds)
    , m_timing(std::getenv("NDNSF_DI_RUNTIME_TIMING") != nullptr)
  {
  }

  void
  connect(boost::asio::io_context& io, ReceiveCallback callback) override
  {
    if (m_fast) {
      m_fast->connect(io, [this, receive = callback](const ndn::Block& wire) {
        if (!observe(wire, false))
          throw std::runtime_error("unexpected Fast tensor frame");
        receive(wire);
      });
    }
    auto control = [this, receive = std::move(callback)](const ndn::Block& wire) {
      if (m_timing || m_fast) {
        try {
          if (observe(wire, false) && m_fast)
            throw std::runtime_error("unexpected tensor on NFD control socket");
        }
        catch (const ndn::tlv::Error&) {
          // The Face owns packet admission. The observer only counts complete wire packets.
        }
      }
      receive(wire);
    };
    ndn::UnixTransport::connect(io, std::move(control));
  }

  bool
  startTensorReads()
  {
    if (!m_fast)
      return true;
    // A producer may receive the first Interest before it sends anything.
    if (m_fast->getState() == State::PAUSED)
      m_fast->resume();
    return m_fast->getState() == State::RUNNING;
  }

  void
  close() override
  {
    if (m_fast && m_fast->getState() != State::CLOSED)
      m_fast->close();
    ndn::UnixTransport::close();
  }

  void
  send(const ndn::Block& wire) override
  {
    const bool tensor = observe(wire, true);
    if (tensor && m_fast) {
      if (wire.type() != ndn::tlv::Data && wire.type() != ndn::tlv::Interest)
        throw std::runtime_error("Fast requires bare tensor packets");
      m_fast->send(wire);
      ++m_fastFrames;
      return;
    }
    ndn::UnixTransport::send(wire);
  }

  void
  report(bool gather) const
  {
    for (const auto& [name, exchange] : m_exchangeWire) {
      std::cout << "EP_EXCHANGE_WIRE name=" << name.toUri(ndn::name::UriFormat::CANONICAL)
                << " interests=" << exchange.sentInterests.count
                << " interestBytes=" << exchange.sentInterests.bytes
                << " data=" << exchange.sentData.count
                << " dataBytes=" << exchange.sentData.bytes
                << " receivedInterests=" << exchange.receivedInterests.count
                << " receivedInterestBytes=" << exchange.receivedInterests.bytes
                << " receivedData=" << exchange.receivedData.count
                << " receivedDataBytes=" << exchange.receivedData.bytes
                << " firstInterestUs=" << exchange.firstInterestUs
                << " lastDataUs=" << exchange.lastDataUs
                << " segmentInterestUs=";
      for (std::size_t i = 0; i < exchange.segmentInterestUs.size(); ++i)
        std::cout << (i ? "," : "") << exchange.segmentInterestUs[i];
      std::cout << " segmentDataUs=";
      for (std::size_t i = 0; i < exchange.segmentDataUs.size(); ++i)
        std::cout << (i ? "," : "") << exchange.segmentDataUs[i];
      std::cout << '\n';
    }
    if (m_exchangeWireTruncated)
      std::cout << "EP_EXCHANGE_WIRE_LIMIT reached\n";
    if (m_fast && m_fastFrames != m_packets + m_interests)
      throw std::runtime_error("incomplete Fast tensor forwarding");
    std::cout << "EP_TRAFFIC roots=" << m_roots.size() << " data=" << m_packets
              << " dataBytes=" << m_dataBytes << " interests=" << m_interests
              << " interestBytes=" << m_interestBytes
              << " fastFrames=" << m_fastFrames << std::endl;
    if ((gather ? !m_roots.empty() : m_roots.size() <= 1) || m_roots.size() > m_rootLimit ||
        m_interests == 0 || m_packets == 0 ||
        m_wrongRootSignature)
      throw std::runtime_error("EP unexpected traffic or manifest protection");
  }

private:
  struct PacketTotals
  {
    std::uint64_t count = 0;
    std::uint64_t bytes = 0;
  };

  struct ExchangeWire
  {
    // One full top-k decode reply fits in ten segments in this fixture.
    // Prefill and retries still contribute to the complete totals below.
    static constexpr std::size_t SAMPLED_SEGMENTS = 10;

    PacketTotals sentInterests;
    PacketTotals receivedInterests;
    PacketTotals sentData;
    PacketTotals receivedData;
    std::int64_t firstInterestUs = 0;
    std::int64_t lastDataUs = 0;
    std::array<std::int64_t, SAMPLED_SEGMENTS> segmentInterestUs{};
    std::array<std::int64_t, SAMPLED_SEGMENTS> segmentDataUs{};
  };

  static void
  recordSegment(ExchangeWire& exchange, const ndn::Name& name, bool data, std::int64_t us)
  {
    const auto& component = name.get(-1);
    if (!component.isSegment())
      return;
    std::uint64_t segment;
    try {
      segment = component.toSegment();
    }
    catch (const ndn::tlv::Error&) {
      return;
    }
    if (segment >= exchange.segmentInterestUs.size())
      return;
    auto& stamp = data ? exchange.segmentDataUs[segment]
                       : exchange.segmentInterestUs[segment];
    if (!stamp)
      stamp = us;
  }

  void
  recordExchange(const ndn::Name& name, std::size_t prefixSize, std::size_t wireBytes,
                 bool data, bool outgoing, std::chrono::steady_clock::time_point at)
  {
    static const ndn::name::Component operation("OP");
    static const ndn::name::Component index("INDEX");
    for (std::size_t i = prefixSize; i + 3 < name.size(); ++i) {
      if (name.get(i) != operation || name.get(i + 2) != index)
        continue;
      auto key = name.getPrefix(i + 4);
      auto pos = m_exchangeWire.lower_bound(key);
      if (pos == m_exchangeWire.end() || pos->first != key) {
        if (m_exchangeWire.size() >= 2 * m_rootLimit) {
          m_exchangeWireTruncated = true;
          return;
        }
        pos = m_exchangeWire.emplace_hint(pos, std::move(key), ExchangeWire{});
      }
      auto& exchange = pos->second;
      auto& totals = data ? (outgoing ? exchange.sentData : exchange.receivedData)
                          : (outgoing ? exchange.sentInterests : exchange.receivedInterests);
      ++totals.count;
      totals.bytes += wireBytes;
      const auto us = std::chrono::duration_cast<std::chrono::microseconds>(at.time_since_epoch());
      if (!data && outgoing && !exchange.firstInterestUs)
        exchange.firstInterestUs = us.count();
      if (data && !outgoing)
        exchange.lastDataUs = us.count();
      recordSegment(exchange, name, data, us.count());
      return;
    }
  }

  bool
  observe(const ndn::Block& wire, bool outgoing)
  {
    const auto at = m_timing ? std::chrono::steady_clock::now()
                             : std::chrono::steady_clock::time_point{};
    ndn::Block fragment;
    if (wire.type() == ndn::lp::tlv::LpPacket) {
      const ndn::lp::Packet lp(wire);
      if (!lp.has<ndn::lp::FragmentField>() ||
          (lp.has<ndn::lp::FragCountField>() && lp.get<ndn::lp::FragCountField>() > 1))
        return false;
      const auto bytes = lp.get<ndn::lp::FragmentField>();
      fragment = ndn::Block(ndn::span<const uint8_t>(bytes.first, bytes.second));
    }

    const auto& packet = fragment.isValid() ? fragment : wire;
    const bool data = packet.type() == ndn::tlv::Data;
    const auto& prefix = (data == outgoing) ? m_local : m_peer;
    const bool segment = m_fast && !m_timing && isBareTensorSegment(wire, prefix);
    if (!segment && !observeDetails(packet, prefix, outgoing, wire.size(), at))
      return false;
    if (outgoing) {
      if (data) {
        ++m_packets;
        m_dataBytes += wire.size();
      }
      else {
        ++m_interests;
        m_interestBytes += wire.size();
      }
    }
    return true;
  }

  bool
  observeDetails(const ndn::Block& packet, const ndn::Name& prefix, bool outgoing,
                 std::size_t wireBytes, std::chrono::steady_clock::time_point at)
  {
    if (packet.type() == ndn::tlv::Data) {
      const ndn::Data data(packet);
      const auto& name = data.getName();
      if (!prefix.isPrefixOf(name))
        return false;
      if (m_timing) {
        reportRoot(at, name, outgoing ? "dataSent" : "dataReceived");
        recordExchange(name, prefix.size(), wireBytes, true, outgoing, at);
      }
      if (outgoing && name.get(-1) == ndn::name::Component("MANIFEST") &&
          m_roots.size() <= m_rootLimit) {
        m_roots.insert(name);
        const auto signature = data.getSignatureType();
        const bool expected = m_edgeMac ? signature == ndn::tlv::SignatureHmacWithSha256
          : signature == ndn::tlv::SignatureSha256WithRsa ||
            signature == ndn::tlv::SignatureSha256WithEcdsa;
        m_wrongRootSignature |= !expected;
      }
    }
    else if (packet.type() == ndn::tlv::Interest) {
      const ndn::Interest interest(packet);
      const auto& name = interest.getName();
      if (!prefix.isPrefixOf(name))
        return false;
      if (m_timing) {
        reportRoot(at, name, outgoing ? "interestSent" : "interestReceived");
        recordExchange(name, prefix.size(), wireBytes, false, outgoing, at);
      }
    }
    else {
      return false;
    }
    return true;
  }

  void
  reportRoot(std::chrono::steady_clock::time_point at, const ndn::Name& name, const char* kind)
  {
    if (name.get(-1) != ndn::name::Component("MANIFEST"))
      return;
    const auto limit = 4 * m_rootLimit;
    if (m_rootTraceCount >= limit) {
      if (m_rootTraceCount++ == limit)
        std::clog << "EP_ROOT_WIRE_LIMIT reached\n";
      return;
    }
    ++m_rootTraceCount;
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(at.time_since_epoch());
    std::clog << "EP_ROOT_WIRE kind=" << kind << " steady_us=" << us.count()
              << " name=" << name.toUri() << '\n';
  }

  std::unique_ptr<ndn::UnixTransport> m_fast;
  std::size_t m_fastFrames = 0;
  ndn::Name m_local;
  ndn::Name m_peer;
  const bool m_edgeMac;
  const std::size_t m_rootLimit;
  const bool m_timing;
  bool m_wrongRootSignature = false;
  bool m_exchangeWireTruncated = false;
  std::set<ndn::Name> m_roots;
  std::map<ndn::Name, ExchangeWire> m_exchangeWire;
  std::size_t m_packets = 0;
  std::size_t m_dataBytes = 0;
  std::size_t m_interests = 0;
  std::size_t m_interestBytes = 0;
  std::size_t m_rootTraceCount = 0;
};

bool
requiresConfidentiality(const RequestMessage& request)
{
  const std::string field = "RequestScopedConfidentialityV1";
  return request.hasRequestCapabilities() && request.getRequestCapabilities().hasField(field) &&
         request.getRequestCapabilities().getField(field) == "required";
}

struct Workload
{
  NativeExpertStream::Plan placement{40, 256, 8, 2048, {MAIN.toUri(), REMOTE.toUri()}};
  std::size_t inputs;
  std::size_t outputs;
  std::size_t blocks;
  std::size_t rounds;
  std::string profile;
  bool edgeMac;
  bool exactDecodeReturns;
  bool exactDecodeDispatches;
  bool directionMac;
  bool gather;

  explicit Workload(const NativeJson& config)
    : inputs(config.at("inputs").get<std::size_t>())
    , outputs(config.at("outputs").get<std::size_t>())
    , blocks(40 * ((inputs + 30) / 32 + outputs))
    , rounds(config.value("rounds", std::size_t{1}))
    , profile(config.at("profile").get<std::string>())
    , edgeMac(config.value("edgeMac", false))
    , exactDecodeReturns(config.value("exactDecodeReturns", false))
    , exactDecodeDispatches(config.value("exactDecodeDispatches", false))
    , directionMac(config.value("directionMac", false))
    , gather(config.value("dualTrunk", false))
  {
    if (!inputs || inputs > 4096 || !outputs || outputs > 512 || profile.size() != 71 ||
        !rounds || rounds > 2)
      throw std::invalid_argument("EP workload geometry");
    if (gather && !directionMac)
      throw std::invalid_argument("dual trunk requires exact direction MAC");
    if (exactDecodeReturns && !edgeMac)
      throw std::invalid_argument("EP exact decode returns require an admitted edge MAC");
    if (directionMac && !exactDecodeDispatches)
      throw std::invalid_argument("EP direction MAC requires exact decode dispatches");
    if (exactDecodeDispatches && !exactDecodeReturns)
      throw std::invalid_argument("EP exact decode dispatches require exact decode returns");
  }

  NativeExpertStream::DecodeTransfer
  decodeTransfer() const
  {
    using Transfer = NativeExpertStream::DecodeTransfer;
    if (gather)
      return Transfer::GATHER;
    if (directionMac)
      return Transfer::EXACT_BOTH_DIRECTION_MAC;
    if (exactDecodeDispatches)
      return Transfer::EXACT_BOTH;
    return exactDecodeReturns ? Transfer::EXACT_RETURNS : Transfer::MANIFESTS;
  }

  std::string
  digest(const std::string& request) const
  {
    NativeJson binding{
      {"profile", profile}, {"request", request}, {"promptSize", inputs}, {"maxNew", outputs},
      {"main", MAIN.toUri()}, {"remote", REMOTE.toUri()}, {"service", SERVICE.toUri()},
      {"edgeMac", edgeMac}, {"exactDecodeReturns", exactDecodeReturns}};
    if (exactDecodeDispatches)
      binding["exactDecodeDispatches"] = true;
    if (directionMac)
      binding["directionMac"] = "EP3";
    if (gather)
      binding["dualTrunk"] = true;
    return nativePlanningDigest(nativeCanonicalJson(binding));
  }

  ndn::Buffer
  promptContext(const ndn::Name& id, const std::string& digest) const
  {
    auto aad = recipientAssignmentAssociatedData(USER, MAIN, SERVICE, id, GROUP_ID, digest);
    if (gather) {
      const auto peer = recipientAssignmentAssociatedData(USER, REMOTE, SERVICE, id, GROUP_ID, digest);
      aad.insert(aad.end(), peer.begin(), peer.end());
    }
    return aad;
  }
};

ndn::security::Certificate
certificate(const ndn::KeyChain& keys, const ndn::Name& name)
{
  return keys.getPib().getIdentity(name).getDefaultKey().getDefaultCertificate();
}

template<typename Predicate>
void
pump(ndn::Face& face, std::chrono::milliseconds timeout, const Predicate& ready,
     const std::atomic<bool>* pollWhileActive = nullptr)
{
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (!ready()) {
    if (std::chrono::steady_clock::now() >= end)
      throw std::runtime_error("EP actor deadline");
    if (!pollWhileActive || !pollWhileActive->load()) {
      face.processEvents(ndn::time::milliseconds(20));
      continue;
    }

    // Keep the stop-file check at the normal cadence. Poll only after work
    // arrives, then sleep until another event or the end of this slice.
    auto& io = face.getIoContext();
    if (io.stopped())
      io.restart();
    const auto slice = std::chrono::steady_clock::now() + 20ms;
    auto until = std::chrono::steady_clock::time_point{};
    while (pollWhileActive->load()) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= slice)
        break;
      if (now < until ? io.poll_one() : io.run_one_until(slice))
        until = std::chrono::steady_clock::now() + 2ms;
      else if (io.stopped())
        throw std::runtime_error("EP Face stopped during active request");
    }
  }
}

std::int64_t
steadyMicros(std::chrono::steady_clock::time_point time = std::chrono::steady_clock::now())
{
  return std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
}

ndn::Buffer
answer(const std::vector<std::int64_t>& tokens)
{
  const auto wire = nativeCanonicalJson(NativeJson(tokens));
  return ndn::Buffer(wire.begin(), wire.end());
}

void
request(ndn::Face& face, ndn::KeyChain& keys, const std::string& schema,
        const Workload& job, const NativeJson& config, const std::string& shutdown)
{
  std::vector<std::int64_t> prompt, expected;
  readExpertReference(config, prompt, expected);
  if (prompt.size() != job.inputs || expected.size() != job.outputs)
    throw std::invalid_argument("EP oracle geometry");
  const auto userCert = certificate(keys, USER);
  CertificatePublisher publisher(face, keys, userCert.getName());
  ServiceUser user(face, GROUP, userCert, userCert, certificate(keys, CONTROLLER), schema, keys);
  user.init();
  user.fetchPermissionsFromController(CONTROLLER);
  const std::vector<ndn::Name> providers{MAIN, REMOTE};
  pump(face, 45s, [&] {
    if (std::filesystem::exists(shutdown))
      throw std::runtime_error("EP bootstrap cancelled");
    return user.isRequestBootstrapReady(SERVICE, providers);
  });
  std::cout << "EP_USER_READY" << std::endl;

  ndn::Buffer nonce(16);
  ndn::random::generateSecureBytes(nonce);
  const ndn::Name id("/ep/" + selectionGatedHex(nonce));
  const auto digest = job.digest(id.toUri());
  ProviderGroupCoordinatorOptions options;
  options.wrapEpochKey = [&](const std::string& recipient, const ProviderGroupBytes& key) {
    const auto cert = certificate(keys, ndn::Name(recipient));
    const auto wrapped = wrapSelectionGatedInputKey(ndn::Buffer(key.begin(), key.end()),
                                                    cert.getPublicKey());
    return ProviderGroupBytes(wrapped.begin(), wrapped.end());
  };
  ProviderGroupCoordinator sealer(std::move(options));
  std::vector<GroupMemberV1> members;
  for (const auto& provider : providers) {
    const auto uri = provider.toUri();
    members.push_back({uri, members.size(), nativePlanningDigest(job.profile + uri), uri,
                       job.edgeMac});
  }
  const auto cap = sealer.createCapabilityFromRuns(
    id.toUri(), "1", digest, GROUP_ID, 1, members,
    NativeExpertStream::operations(job.placement, job.blocks, 1, job.decodeTransfer()),
    3U << 20, 10000, TIMEOUT_MS);
  CollaborationPlan plan;
  plan.ackCollectionTimeMs = ACK_MS;
  plan.timeoutMs = TIMEOUT_MS;
  for (const auto& name : {"main", "remote"}) {
    CollaborationRoleSpec role;
    role.role = name;
    role.service = SERVICE;
    role.terminalResponseOwner = role.role == "main";
    plan.roles.push_back(role);
  }
  plan.participantSelector = std::make_shared<SparseExpertProjectionSelection>(
    std::map<std::string, ndn::Name>{{"main", MAIN}, {"remote", REMOTE}}, cap, 2);
  const auto aad = job.promptContext(id, digest);
  const auto router = certificate(keys, MAIN);
  const auto payload = job.gather ?
    sealExpertPrompt(prompt, router.getPublicKey(), aad, certificate(keys, REMOTE).getPublicKey()) :
    sealExpertPrompt(prompt, router.getPublicKey(), aad);
  std::atomic<int> result{0};
  RequestCapabilities capabilities;
  capabilities.setField("RequestScopedConfidentialityV1", "required");
  const auto start = std::chrono::steady_clock::now();
  user.BeginCollaboration(SERVICE, payload, ACK_MS, TIMEOUT_MS,
    [&](const CollaborationAckClosure& closure) {
      if (closure.requestId != id || closure.digest.empty() ||
          std::any_of(closure.candidates.begin(), closure.candidates.end(),
            [&](const auto& ack) { return ack.ack.getMessage() != job.profile; }) ||
          !user.CommitCollaborationPlan(id, closure.digest, plan)) {
        result = -1;
        return;
      }
      std::cout << "EP_SELECTED count=" << closure.candidates.size() << std::endl;
    },
    [&](const ResponseMessage& response) {
      if (!response.getStatus())
        std::cerr << "EP_RESPONSE_ERROR " << response.getErrorInfo() << std::endl;
      result = response.getStatus() && response.getPayload() == answer(expected) ? 1 : -2;
    },
    [&](const ndn::Name&) { result = -3; }, id,
    [](const std::vector<AckCandidate>& candidates) {
      std::set<ndn::Name> acks;
      for (const auto& ack : candidates) {
        if (ack.ack.getStatus() && ack.serviceName == SERVICE)
          acks.insert(ack.providerName);
      }
      return acks.count(MAIN) && acks.count(REMOTE);
    }, capabilities);
  pump(face, std::chrono::milliseconds(TIMEOUT_MS), [&] {
    return result.load() != 0 || std::filesystem::exists(shutdown);
  });
  if (result.load() == 0) {
    user.CancelCollaboration(id);
    throw std::runtime_error("EP request cancelled");
  }
  if (result.load() != 1)
    throw std::runtime_error("EP request failed at stage " + std::to_string(result.load()));
  const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start);
  std::cout << "EP_MATCH inputs=" << prompt.size() << " outputs=" << expected.size()
            << " request_s=" << elapsed.count() << " start_us=" << steadyMicros(start)
            << " request=" << id.toUri() << std::endl;
}

void
provide(ndn::Face& face, ndn::KeyChain& keys, const std::string& schema, const Workload& job,
        const NativeJson& config, const std::string& role, const std::string& shutdown)
{
  const bool router = role == "main";
  const auto* polling = std::getenv("NDNSF_EP_POLL");
  const bool poll = polling && std::string_view(polling) == "1";
  if (poll && (!job.gather || !std::getenv("NDNSF_EP_TENSOR_SOCKET")))
    throw std::invalid_argument("EP polling requires dual trunks and Fast");
  const auto& local = router ? MAIN : REMOTE;
  const auto cert = certificate(keys, local);
  const auto& settings = config.at("backend");
  if (nativePlanningDigest(nativeCanonicalJson(settings)) != job.profile)
    throw std::invalid_argument("EP local backend profile mismatch");
  auto backend = prepareSelectedExpertBackend(
    gpuExpertBackend(settings, job.inputs, job.outputs), router);
  CertificatePublisher publisher(face, keys, cert.getName());
  std::atomic<bool> active{false}, failed{false};
  std::atomic<std::size_t> completed{0};
  ServiceProvider provider(face, GROUP, cert, certificate(keys, CONTROLLER), schema);
  auto registration = provider.addScopedCollaborationHandler(
    SERVICE, {role},
    [&](const RequestMessage& request) {
      ServiceProvider::AckDecision ack;
      ack.status = !active.load() && !failed.load() && completed.load() < job.rounds &&
                   requiresConfidentiality(request);
      ack.pendingStateTtlMs = TIMEOUT_MS;
      ack.message = job.profile;
      return ack;
    },
    [&](ServiceProvider::CollaborationContext& ctx, const RequestMessage& request) {
      if (!requiresConfidentiality(request) || ctx.requesterName() != USER ||
          ctx.localProvider() != local || ctx.role() != role || !ctx.hasCurrentWorkAuthority() ||
          active.exchange(true)) {
        if (router && ctx.hasCurrentWorkAuthority())
          ctx.publishFinalFailureResponse({}, "unexpected EP assignment");
        return;
      }
      auto release = ndn::make_scope_exit([&] { active = false; });
      try {
        if (failed.load() || completed.load() >= job.rounds)
          throw std::invalid_argument("EP actor request limit");
        auto caps = NativeExpertStream::decodeSelection(ctx.assignment().assignmentPayload, 1);
        auto& cap = caps.at(0);
        const auto digest = job.digest(ctx.sessionId());
        const auto localSalt = cap.wrappedEdgeSaltByProvider.count(local.toUri());
        const auto& salts = cap.wrappedEdgeSaltDigestByProvider;
        const auto operations = NativeExpertStream::operations(
          job.placement, job.blocks, 1, job.decodeTransfer());
        const bool edgeKeysMatch = job.edgeMac ?
          localSalt == 1 && cap.wrappedEdgeSaltByProvider.size() == 1 && salts.size() == 2 &&
            salts.count(MAIN.toUri()) == 1 && salts.count(REMOTE.toUri()) == 1 :
          cap.wrappedEdgeSaltByProvider.empty() && salts.empty();
        if (cap.requestId != ctx.sessionId() || cap.planDigest != digest ||
            cap.groupId != GROUP_ID || cap.attemptId != "1" || cap.epoch != 1 ||
            cap.hardDeadlineMs > TIMEOUT_MS || cap.maxInflightBytes > (3U << 20) ||
            !edgeKeysMatch || std::any_of(cap.orderedMembers.begin(), cap.orderedMembers.end(),
              [&](const auto& member) { return member.supportsEdgeSalt != job.edgeMac; }) ||
            cap.operation(0).tensorLayoutDigest != operations[0].first.tensorLayoutDigest ||
            cap.operation(1).tensorLayoutDigest != operations[1].first.tensorLayoutDigest)
          throw std::invalid_argument("EP assignment outside frozen plan");
        ProviderGroupCoordinatorOptions options;
        options.localProvider = local.toUri();
        options.unwrapEpochKey = [&](const std::string& recipient, const ProviderGroupBytes& wire) {
          if (recipient != local.toUri())
            throw std::invalid_argument("unexpected EP key recipient");
          const auto key = unwrapSelectionGatedInputKey(ndn::Buffer(wire.begin(), wire.end()),
                                                         cert.getName(), keys);
          return ProviderGroupBytes(key.begin(), key.end());
        };
        auto group = std::make_shared<ProviderGroupCoordinator>(std::move(options));
        group->installCapability(std::move(cap), ProviderGroupBytes{}, true);
        NativeExpertStream stream(ctx, group, job.placement, job.blocks);
        if (poll)
          stream.enableGatherPolling();
        std::vector<std::int64_t> prompt;
        if (router || job.gather) {
          const auto aad = job.promptContext(ndn::Name(ctx.sessionId()), digest);
          prompt = openExpertPrompt(request.getPayload(), cert.getName(), keys, aad, !router);
          if (prompt.size() != job.inputs)
            throw std::invalid_argument("EP input geometry");
        }
        std::cout << "EP_ROLE_START role=" << role << std::endl;
        std::vector<std::int64_t> times;
        if (router)
          times.reserve(job.outputs);
        const auto tokens = stream.runStrata(backend, prompt, [&] {
          times.push_back(steadyMicros());
        });
        if (!ctx.hasCurrentWorkAuthority() || tokens.size() != (router ? job.outputs : 0))
          throw std::runtime_error("EP result geometry or authority");
        if (router)
          ctx.publishFinalResponse(answer(tokens));
        else if (!ctx.completeRole())
          throw std::runtime_error("EP terminal rejected");
        const auto round = ++completed;
        if (router)
          std::cout << "EP_TOKEN_TIMES round=" << round << " times_us="
                    << nativeCanonicalJson(NativeJson(times)) << std::endl;
        const auto instance = backend.instanceIdentity();
        const auto counts = stream.exchangeCounts();
        if (job.gather)
          std::cout << "EP_GATHER round=" << round << " decode=" << counts.decode
                    << " exchange_ns=" << counts.gatherDecodeTime.count() << std::endl;
        release.release();
        active = false;
        std::cout << "EP_ROLE_DONE role=" << role << " round=" << round
                  << " backend=" << instance << " request=" << ctx.sessionId()
                  << " prompt=" << counts.prompt << " decode=" << counts.decode << std::endl;
      }
      catch (const std::exception& error) {
        std::cerr << "EP_ROLE_ERROR " << error.what() << std::endl;
        failed = true;
        if (router && ctx.hasCurrentWorkAuthority())
          ctx.publishFinalFailureResponse({}, "EP execution failed");
      }
    });
  provider.init();
  provider.fetchPermissionsFromController(CONTROLLER);
  pump(face, 45s, [&] {
    return provider.hasProviderPermissionForService(SERVICE) && provider.isRequestDecryptionReady();
  });
  std::cout << "EP_PROVIDER_READY role=" << role << std::endl;
  pump(face, std::chrono::milliseconds(TIMEOUT_MS * job.rounds) + 120s, [&] {
    return std::filesystem::exists(shutdown);
  }, poll ? &active : nullptr);
  if (active.load() || completed.load() != job.rounds || failed.load())
    throw std::runtime_error("EP role incomplete");
  if (!backend.close())
    throw std::runtime_error("EP backend did not exit normally");
}

} // namespace

int
main(int argc, char** argv)
{
  try {
    if (argc != 5)
      throw std::invalid_argument("usage: di-expert-stream-actor user|main|remote SCHEMA JOB STOP");
    const std::string role = argv[1];
    const auto config = nativeParseJson(readExpertFile(argv[3]), 8);
    const Workload job(config);
    // Keep the logging thread off the workers used for dual-trunk exchange.
    if (job.gather)
      ndnsf::di::detail::configureSynchronousLogging(std::clog);
    ndn::KeyChain keys;
    if (role == "user") {
      ndn::Face face;
      request(face, keys, argv[2], job, config, argv[4]);
    }
    else if (role == "main" || role == "remote") {
      const auto* uri = std::getenv("NDN_CLIENT_TRANSPORT");
      if (!uri || std::string(uri).find("unix:///") != 0)
        throw std::invalid_argument("EP requires the private NFD socket");
      // The transport observer shares ownership with Face. Keep its Asio
      // socket and timers inside the lifetime of the external executor.
      boost::asio::io_context io;
      auto transport = std::make_shared<TensorTransport>(
        std::string(uri + 7), role == "main" ? MAIN : REMOTE, role == "main" ? REMOTE : MAIN,
        job.edgeMac, job.rounds, std::getenv("NDNSF_EP_TENSOR_SOCKET"));
      ndn::Face face(transport, io, keys);
      pump(face, 5s, [&] { return transport->startTensorReads(); });
      provide(face, keys, argv[2], job, config, role, argv[4]);
      transport->report(job.gather);
    }
    else
      throw std::invalid_argument("unsupported EP role");
    return 0;
  }
  catch (const std::exception& error) {
    std::cerr << "EP_ACTOR_ERROR " << error.what() << std::endl;
    return 1;
  }
}
