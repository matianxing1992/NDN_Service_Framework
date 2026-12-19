#include "native-expert-stream.hpp"

#include "TensorBundleCodec.hpp"
#include "detail/NativePhaseTiming.hpp"
#include "detail/NativeSelectionJsonValues.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"

#include <ndn-cxx/util/span.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>
#include <stdexcept>

namespace ndnsf::di {
namespace {

constexpr std::uint32_t SEGMENT_BYTES = 7000;
constexpr std::size_t MAX_OPERATIONS = 1U << 20;

void
setExactGeometry(DependencyEdge& edge, std::size_t routes, std::size_t rows, std::size_t width,
                 NativeExpertStream::DecodeTransfer mode)
{
  const auto encodedBytes = tensorBundleEncodedSize({
    {edge.bundleTensorNames.at(0).size(), 1, routes * sizeof(std::int64_t)},
    {edge.bundleTensorNames.at(1).size(), 2, rows * width * sizeof(float)}});
  edge.expectedBytes = encodedBytes;
  const bool direction = mode == NativeExpertStream::DecodeTransfer::EXACT_BOTH_DIRECTION_MAC ||
                         mode == NativeExpertStream::DecodeTransfer::GATHER;
  std::size_t capacity = SEGMENT_BYTES;
  if (direction) {
    // Budget the longest segment Name, MetaInfo, Content TLV, HMAC signature,
    // outer TLV and local link framing. Never drop a Producer component to fit.
    // 4 outer + 4 Content + 6 MetaInfo (60s) + 5 SignatureInfo +
    // 34 SignatureValue, with 17 bytes reserved for link framing.
    constexpr std::size_t DATA_FRAMING_BYTES = 70;
    const auto& projected = edge.projectedTensorName;
    const auto last = edge.maxSegments - 1;
    const auto nameBytes = projected && projected->uri() == edge.plannedDataName
      ? projected->segmentWireSize(last)
      : makeTensorSegmentDataName(ndn::Name(edge.plannedDataName), last).wireEncode().size();
    const auto overhead = nameBytes + DATA_FRAMING_BYTES +
                          ProviderGroupCoordinator::EP_SEGMENT_OVERHEAD;
    if (overhead >= ndn::MAX_NDN_PACKET_SIZE)
      throw std::invalid_argument("DI_EP_NAME_TOO_LONG");
    capacity = ndn::MAX_NDN_PACKET_SIZE - overhead;
  }
  edge.expectedSegments = 1 + (encodedBytes - 1) / capacity;
  if ((!direction && edge.expectedSegments < 2) || edge.expectedSegments > edge.maxSegments ||
      !edge.segmentManifest || !edge.segmentManifest->discoverSourceSegments)
    throw std::invalid_argument("DI_EP_EXACT_GEOMETRY");
  edge.memberOnlyDataPlane = true;
}

template<typename Container>
ndn::span<const std::uint8_t>
bytes(const Container& values)
{
  return {reinterpret_cast<const std::uint8_t*>(values.data()),
          values.size() * sizeof(typename Container::value_type)};
}

TensorBundle
encode(const DependencyEdge& edge, ndn::span<const std::int64_t> ids,
       const std::vector<float>& values, std::size_t width)
{
  const auto& names = edge.bundleTensorNames;
  return makeEncodedTensorBundleViews(edge.tensors.front(), {
    {names[0], TensorElementType::Int64, {static_cast<std::int64_t>(ids.size())}, bytes(ids)},
    {names[1], TensorElementType::Float32,
     {static_cast<std::int64_t>(values.size() / width), static_cast<std::int64_t>(width)},
     bytes(values)}});
}

bool
isTerminal(const NativeExpertStream::Batch& batch)
{
  return batch.expertIds.size() == 1 && batch.expertIds.front() == -1 && batch.rowCount == 1 &&
    std::all_of(batch.activations.begin(), batch.activations.end(), [] (float x) { return x == 0; });
}

} // namespace

std::vector<GroupOperationRunV1>
NativeExpertStream::operations(const Plan& plan, std::size_t maxBlocks, std::size_t rank)
{
  return operations(plan, maxBlocks, rank, false);
}

std::vector<GroupOperationRunV1>
NativeExpertStream::operations(const Plan& plan, std::size_t maxBlocks, std::size_t rank,
                               bool exactDecodeReturns)
{
  return operations(plan, maxBlocks, rank, exactDecodeReturns ? DecodeTransfer::EXACT_RETURNS :
                                                               DecodeTransfer::MANIFESTS);
}

std::vector<GroupOperationRunV1>
NativeExpertStream::operations(const Plan& plan, std::size_t maxBlocks, std::size_t rank,
                               DecodeTransfer transfer)
{
  constexpr std::size_t stride = 2;
  if (!rank || rank >= plan.degree() || !maxBlocks || maxBlocks >= MAX_OPERATIONS / stride)
    throw std::invalid_argument("DI_EP_OPERATION_COUNT");
  const bool gather = transfer == DecodeTransfer::GATHER;
  if (gather && (plan.degree() != 2 || plan.topK() != 8 || plan.width() != 2048))
    throw std::invalid_argument("DI_EP_GATHER_PLAN");
  std::vector<GroupOperationRunV1> runs;
  for (const bool returned : {false, true}) {
    GroupOperationV1 op;
    op.operationIndex = runs.size();
    op.kind = returned ? "EXPERT_RETURN" : "EXPERT_DISPATCH";
    op.producerRanks = {std::to_string(returned ? rank : 0)};
    op.consumerRanks = {std::to_string(returned ? 0 : rank)};
    NativeJson layout{
      {"schema", "striped-ep-v1"}, {"kind", op.kind}, {"layers", plan.layers()},
      {"experts", plan.experts()}, {"top_k", plan.topK()}, {"width", plan.width()},
      {"degree", plan.degree()}, {"rank", rank}, {"blocks", maxBlocks}};
    if (gather)
      layout["schema"] = "striped-ep-gather-v1";
    else if (returned && transfer != DecodeTransfer::MANIFESTS)
      layout["exactDecodeReturnSegments"] = true;
    if (gather || transfer == DecodeTransfer::EXACT_BOTH_DIRECTION_MAC)
      layout["directionMac"] = "EP3";
    if (!returned && (transfer == DecodeTransfer::EXACT_BOTH ||
                      transfer == DecodeTransfer::EXACT_BOTH_DIRECTION_MAC))
      layout["exactDecodeDispatchAfterFirst"] = true;
    op.tensorLayoutDigest = nativePlanningDigest(nativeCanonicalJson(layout));
    const auto routes = Batch::MAX_ROWS * plan.topK();
    const auto rows = returned || gather ? routes : Batch::MAX_ROWS;
    op.maxBytes = rows * plan.width() * sizeof(float) + routes * sizeof(std::int64_t) + 1024;
    op.maxSegments = (op.maxBytes + SEGMENT_BYTES - 1) / SEGMENT_BYTES;
    runs.push_back({std::move(op), maxBlocks + 1, stride});
  }
  return runs;
}

ProviderGroupBytes
NativeExpertStream::encodeSelection(const std::vector<GroupCapabilityV1>& projections)
{
  if (projections.empty() || projections.size() > 255)
    throw std::invalid_argument("DI_EP_PROJECTION_COUNT");
  NativeJson entries = NativeJson::array();
  for (const auto& projection : projections) {
    if (projection.wrappedEpochKeyByProvider.size() != 1)
      throw std::invalid_argument("DI_EP_KEY_PROJECTION");
    const auto bytes = ProviderGroupCoordinator::encodeCapability(projection);
    if (projections.size() == 1)
      return bytes;
    entries.push_back(ndn_service_framework::selectionGatedHex(bytes));
  }
  const auto wire = nativeCanonicalJson(entries);
  return {wire.begin(), wire.end()};
}

std::vector<GroupCapabilityV1>
NativeExpertStream::decodeSelection(const ndn::Buffer& payload, std::size_t count)
{
  if (count == 1)
    return {ProviderGroupCoordinator::decodeCapability({payload.begin(), payload.end()})};
  if (!count || count > 255)
    throw std::invalid_argument("DI_EP_PROJECTION_COUNT");
  const auto entries = nativeParseJson(std::string(payload.begin(), payload.end()), 2);
  if (!entries.is_array() || entries.size() != count)
    throw std::invalid_argument("DI_EP_PROJECTION_COUNT");
  std::vector<GroupCapabilityV1> projections;
  for (const auto& entry : entries) {
    const auto wire = ndn_service_framework::selectionGatedUnhex(entry.get<std::string>());
    projections.push_back(ProviderGroupCoordinator::decodeCapability({wire.begin(), wire.end()}));
  }
  return projections;
}

NativeExpertStream::NativeExpertStream(Context& context,
                                       std::shared_ptr<ProviderGroupCoordinator> coordinator,
                                       Plan plan, std::size_t maxBlocks)
  : NativeExpertStream(context, std::vector{std::move(coordinator)}, std::move(plan), maxBlocks)
{
}

NativeExpertStream::NativeExpertStream(Context& context,
                                       std::vector<std::shared_ptr<ProviderGroupCoordinator>> groups,
                                       Plan plan, std::size_t maxBlocks)
  : m_context(context)
  , m_plan(std::move(plan))
  , m_limit(maxBlocks)
  , m_roles(m_plan.degree())
  , m_peers(m_plan.degree())
{
  const auto& assignment = m_context.assignment();
  const auto local = m_context.localProvider().toUri();
  if (assignment.selectionDigest.empty() || assignment.roleProviders.size() != m_plan.degree())
    throw std::invalid_argument("DI_EP_SELECTION");
  for (std::size_t rank = 0; rank < m_plan.degree(); ++rank) {
    for (const auto& [role, provider] : assignment.roleProviders) {
      if (provider.toUri() == m_plan.provider(rank))
        m_roles[rank] = role;
    }
    if (m_roles[rank].empty())
      throw std::invalid_argument("DI_EP_ROLE");
    if (m_plan.provider(rank) == local)
      m_rank = rank;
  }
  if (m_plan.provider(m_rank) != local || m_roles[m_rank] != context.role() ||
      groups.size() != (m_rank ? 1 : m_plan.degree() - 1))
    throw std::invalid_argument("DI_EP_LOCAL_ROLE");

  std::set<std::string> keyIds;
  std::set<std::string> groupIds;
  std::vector<GroupCapabilityV1> installed;
  for (std::size_t i = 0; i < groups.size(); ++i) {
    const auto rank = m_rank ? m_rank : i + 1;
    auto& channel = m_peers[rank];
    channel.group = std::move(groups[i]);
    if (!channel.group || !channel.group->hasCapability())
      throw std::invalid_argument("DI_EP_CAPABILITY");
    const auto& cap = channel.group->capability();
    const auto& members = cap.orderedMembers;
    if (cap.requestId != context.sessionId() || members.size() != 2 ||
        members[0].rank != 0 || members[0].provider != m_plan.provider(0) ||
        members[1].rank != rank || members[1].provider != m_plan.provider(rank) ||
        cap.wrappedEpochKeyByProvider.size() != 1 || !cap.wrappedEpochKeyByProvider.count(local) ||
        cap.operationCount() != 2 * (maxBlocks + 1) ||
        cap.hardDeadlineMs > std::numeric_limits<int>::max() ||
        !keyIds.insert(cap.epochKeyId).second || !groupIds.insert(cap.groupId).second)
      throw std::invalid_argument("DI_EP_PLACEMENT");
    if (i && (cap.planDigest != installed.front().planDigest ||
              cap.attemptId != installed.front().attemptId ||
              cap.epoch != installed.front().epoch ||
              cap.hardDeadlineMs != installed.front().hardDeadlineMs))
      throw std::invalid_argument("DI_EP_MIXED_ATTEMPTS");
    // Both directions must commit to the same mode before any Data is issued.
    const auto dispatch = cap.operation(0).tensorLayoutDigest;
    const auto returned = cap.operation(1).tensorLayoutDigest;
    for (auto mode : {DecodeTransfer::MANIFESTS, DecodeTransfer::EXACT_RETURNS,
                      DecodeTransfer::EXACT_BOTH, DecodeTransfer::EXACT_BOTH_DIRECTION_MAC,
                      DecodeTransfer::GATHER}) {
      if (mode == DecodeTransfer::GATHER &&
          (m_plan.degree() != 2 || m_plan.topK() != 8 || m_plan.width() != 2048))
        continue;
      auto runs = operations(m_plan, maxBlocks, rank, mode);
      if (dispatch == runs[0].first.tensorLayoutDigest &&
          returned == runs[1].first.tensorLayoutDigest) {
        channel.decodeTransfer = mode;
        channel.runs = std::move(runs);
        break;
      }
    }
    if (channel.runs.empty() ||
        (channel.decodeTransfer != DecodeTransfer::MANIFESTS &&
         (!cap.wrappedEdgeSaltByProvider.count(local) ||
          m_plan.width() * sizeof(float) < SEGMENT_BYTES)))
      throw std::invalid_argument("DI_EP_DECODE_PROTECTION");
    channel.digest = cap.capabilityDigest;
    m_timeout = std::chrono::milliseconds(cap.hardDeadlineMs);
    installed.push_back(cap);
  }
  requireActive();
  // Even valid credentials from another attempt cannot replace the signed
  // projection and local key envelope carried by the current Selection.
  const auto wire = encodeSelection(installed);
  const auto& selected = assignment.assignmentPayload;
  if (!std::equal(wire.begin(), wire.end(), selected.begin(), selected.end()))
    throw std::invalid_argument("DI_EP_SELECTION_CAPABILITY");
}

NativeExpertStream::~NativeExpertStream() = default;

void
NativeExpertStream::requireActive() const
{
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  if (m_done || !m_context.hasCurrentWorkAuthority())
    throw std::runtime_error("DI_EP_INACTIVE");
  for (const auto& peer : m_peers) {
    if (peer.group && (peer.group->terminal() || peer.group->deadlineExpired(now) ||
                       peer.digest != peer.group->capability().capabilityDigest))
      throw std::runtime_error("DI_EP_GROUP_INACTIVE");
  }
}

NativeExpertStream::Peer&
NativeExpertStream::peer(std::size_t rank)
{
  requireActive();
  if (!rank || (m_rank && rank != m_rank))
    throw std::invalid_argument("DI_EP_PEER");
  auto& channel = m_peers.at(rank);
  if (!channel.io) {
    const auto& cap = channel.group->capability();
    // This stream consumes tensor views directly and returns no stage observations.
    // Do not decode every bundle again for an unused observation. Keep wire timing.
    auto io = std::make_unique<NdnsfCollaborationDependencyIo>(
      m_context, static_cast<int>(cap.hardDeadlineMs), SEGMENT_BYTES, 60000, channel.group,
      nullptr, 1, nullptr, 0, nullptr, ProviderRoleWorker::DependencyReadySubmitter{},
      false);
    if (channel.decodeTransfer == DecodeTransfer::EXACT_BOTH_DIRECTION_MAC ||
        channel.decodeTransfer == DecodeTransfer::GATHER)
      io->enableExpertDirectionMac(channel.decodeTransfer == DecodeTransfer::GATHER);
    if (m_poll)
      io->enableSerialPolling();
    channel.group->enableSerialExpertInputs(m_rank == 0);
    channel.io = std::move(io);
  }
  return channel;
}

void
NativeExpertStream::Peer::acknowledge(std::uint64_t inputIndex)
{
  // Each peer alternates dispatch and return. Only a complete, in-order
  // input acknowledges its predecessor. The first dispatch has none.
  group->retireSerialExpertInput(inputIndex);
  if (inputIndex != 0)
    io->retireSerialMemberOutput(inputIndex - 1);
}

DependencyEdge
NativeExpertStream::edge(std::size_t rank, bool returned)
{
  auto& channel = m_peers.at(rank);
  const auto& cap = channel.group->capability();
  const std::size_t index = returned;
  const auto& expected = channel.runs.at(index).first;
  const auto op = channel.group->findOperation(index + channel.sequence * 2);
  if (op.kind != expected.kind || op.producerRanks != expected.producerRanks ||
      op.consumerRanks != expected.consumerRanks || op.maxBytes != expected.maxBytes ||
      op.maxSegments != expected.maxSegments || op.tensorLayoutDigest != expected.tensorLayoutDigest)
    throw std::invalid_argument("DI_EP_OPERATION");
  auto& series = channel.endpoints[index];
  if (!series) {
    NativeTensorEndpointV3 ep;
    ep.producerRank = returned ? rank : 0;
    ep.producerNamespace = m_plan.provider(ep.producerRank);
    ep.requester = m_context.requesterName().toUri(ndn::name::UriFormat::CANONICAL);
    ep.requestId = cap.requestId;
    const auto& attempt = cap.attemptId;
    const auto end = attempt.data() + attempt.size();
    const auto parse = std::from_chars(attempt.data(), end, ep.attempt);
    if (parse.ec != std::errc{} || parse.ptr != end || !ep.attempt ||
        std::to_string(ep.attempt) != attempt)
      throw std::invalid_argument("DI_EP_ATTEMPT");
    ep.planDigest = cap.planDigest;
    ep.groupId = cap.groupId;
    ep.groupEpoch = std::to_string(cap.epoch);
    ep.operation = op.kind;
    ep.sourceKind = "ROLE";
    ep.producerRole = m_roles[ep.producerRank];
    ep.consumerRole = m_roles[returned ? 0 : rank];
    ep.consumerRoles = {ep.consumerRole};
    ep.tensorId = returned ? "expert_return" : "expert_dispatch";
    if (channel.decodeTransfer == DecodeTransfer::GATHER)
      ep.bundleTensorNames = {"expert_route_ids", "expert_output_rows"};
    else if (returned)
      ep.bundleTensorNames = {"expert_output_ids", "expert_output_rows"};
    else
      ep.bundleTensorNames = {"selected_expert_ids", "shared_activation"};
    ep.layoutDigest = op.tensorLayoutDigest;
    ep.targetLayoutDigest = channel.runs[index ^ 1].first.tensorLayoutDigest;
    ep.tensorDigest = nativePlanningDigest(ep.tensorId + "/" + ep.layoutDigest);
    ep.segmentCount = op.maxSegments;
    ep.securityProfile = "NDNSF_DATA_V1";
    ep.noProgressDeadlineMs = cap.noProgressMs;
    ep.hardDeadlineMs = cap.hardDeadlineMs;
    // Even the terminal carries one full row. Only use the dynamic signed root
    // when every valid payload has at least two source segments.
    if (m_plan.width() * sizeof(float) >= SEGMENT_BYTES)
      ep.segmentManifest = TensorSegmentManifestGeometry{
        static_cast<std::uint32_t>(op.maxSegments), SEGMENT_BYTES, true};
    series = std::make_unique<detail::TensorEndpointSeries>(std::move(ep));
  }
  auto edge = series->project(op.operationIndex);
  if (!returned && channel.hasDecoded &&
      (channel.decodeTransfer == DecodeTransfer::EXACT_BOTH ||
       channel.decodeTransfer == DecodeTransfer::EXACT_BOTH_DIRECTION_MAC))
    setExactGeometry(edge, m_plan.topK(), 1, m_plan.width(), channel.decodeTransfer);
  return edge;
}

NativeExpertStream::Batch
NativeExpertStream::receive(Peer& channel, const DependencyEdge& input, bool returned,
                            const std::shared_future<TensorBundle>& pending,
                            const std::function<void()>& afterStart)
{
  TensorBundle local;
  if (pending.valid()) {
    if (afterStart)
      afterStart();
    while (pending.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready)
      requireActive();
  }
  else {
    local = channel.io->readSerialMemberInput(m_context.sessionId(), input,
                                              [this] { requireActive(); }, afterStart);
  }
  const auto& bundle = pending.valid() ? pending.get() : local;
  requireActive();
  const auto views = decodeTensorBundleViews(bundle);
  const bool gather = channel.decodeTransfer == DecodeTransfer::GATHER;
  const auto maxRows = Batch::MAX_ROWS * (returned || gather ? m_plan.topK() : 1);
  if (views.size() != 2 || views[0].name != input.bundleTensorNames[0] ||
      views[1].name != input.bundleTensorNames[1] ||
      views[0].elementType != TensorElementType::Int64 || views[0].shape.size() != 1 ||
      views[0].shape[0] <= 0 ||
      static_cast<std::size_t>(views[0].shape[0]) > Batch::MAX_ROWS * m_plan.topK() ||
      views[1].elementType != TensorElementType::Float32 || views[1].shape.size() != 2 ||
      views[1].shape[0] < (gather ? 0 : 1) || static_cast<std::size_t>(views[1].shape[0]) > maxRows ||
      views[1].shape[1] != static_cast<std::int64_t>(m_plan.width()))
    throw std::runtime_error("DI_EP_TENSOR_CONTRACT");
  Batch batch;
  batch.expertIds.resize(views[0].shape[0]);
  batch.rowCount = views[1].shape[0];
  batch.activations.resize(batch.rowCount * m_plan.width());
  if (views[0].payload.size() != bytes(batch.expertIds).size() ||
      views[1].payload.size() != bytes(batch.activations).size())
    throw std::runtime_error("DI_EP_TENSOR_SIZE");
  std::memcpy(batch.expertIds.data(), views[0].payload.data(), views[0].payload.size());
  if (!batch.activations.empty())
    std::memcpy(batch.activations.data(), views[1].payload.data(), views[1].payload.size());
  if (!gather && !returned && input.memberOnlyDataPlane) {
    // The first decode batch has already authenticated the phase change.
    // Strip only a suffix of padding. An all-padding block ends the stream.
    auto padding = std::find(batch.expertIds.begin(), batch.expertIds.end(), -1);
    if (batch.rowCount != 1 || batch.expertIds.size() != m_plan.topK() ||
        (padding != batch.expertIds.begin() && batch.isPrompt()) ||
        !std::all_of(padding, batch.expertIds.end(), [](auto id) { return id == -1; }))
      throw std::invalid_argument("DI_EP_FIXED_DISPATCH");
    if (padding == batch.expertIds.begin())
      ++padding;
    batch.expertIds.erase(padding, batch.expertIds.end());
  }
  return batch;
}

NativeExpertStream::StrataBackend::StrataBackend(
  deepseek::GgufPipelineMaterials::StrataExecution local, std::size_t hotSlots,
  std::vector<std::string> environment)
  : m_local(std::move(local))
  , m_hotSlots(hotSlots)
  , m_environment(std::move(environment))
{
}

std::uint64_t
NativeExpertStream::StrataBackend::instanceIdentity() const noexcept
{
  return m_session ? m_session->instanceIdentity() : 0;
}

bool
NativeExpertStream::StrataBackend::close() noexcept
{
  auto session = std::move(m_session);
  return session && session->close();
}

std::vector<std::int64_t>
NativeExpertStream::runStrata(const deepseek::GgufPipelineMaterials::StrataExecution& local,
                              std::size_t hotSlots, std::vector<std::string> environment,
                              const std::vector<std::int64_t>& prompt)
{
  StrataBackend backend(local, hotSlots, std::move(environment));
  return runStrata(backend, prompt);
}

void
NativeExpertStream::enableSerialPolling()
{
  requireActive();
  for (const auto& channel : m_peers) {
    if (channel.group && channel.decodeTransfer != DecodeTransfer::GATHER &&
        channel.decodeTransfer != DecodeTransfer::EXACT_BOTH_DIRECTION_MAC)
      throw std::invalid_argument("DI_EP_POLL_REQUIRES_DIRECTION_MAC");
  }
  m_poll = true;
}

std::vector<std::int64_t>
NativeExpertStream::runStrata(StrataBackend& backend, const std::vector<std::int64_t>& prompt,
                              const std::function<void()>& onToken)
{
  auto& session = backend.m_session;
  try {
    requireActive();
    const auto& local = backend.m_local;
    const bool dual = m_peers[1].decodeTransfer == DecodeTransfer::GATHER;
    if (local.totalLayers != m_plan.layers() || !local.maxNewTokens ||
        local.maxNewTokens >= local.contextTokens || prompt.empty() != (m_rank != 0 && !dual) ||
        prompt.size() > local.contextTokens - local.maxNewTokens)
      throw std::invalid_argument("DI_EP_LOCAL_GEOMETRY");
    if (session) {
      session->bindExpertExecution(role(backend.m_hotSlots), m_timeout);
    }
    else {
      session = std::make_unique<deepseek::GgufStrataSession>(
        local.arguments, local.contextTokens, local.vocabularySize, m_timeout,
        backend.m_environment, role(backend.m_hotSlots));
    }
    requireActive();
    std::vector<std::int64_t> tokens;
    if (dual && m_poll)
      session->enableGatherPolling();
    if (m_rank && !dual) {
      serve(*session);
      m_peers[m_rank].io->closeSerialMemberStream(true);
    }
    else {
      session->start(prompt, local.maxNewTokens);
      tokens.reserve(local.maxNewTokens);
      while (auto token = session->next([this] { requireActive(); })) {
        tokens.push_back(*token);
        if (!m_rank && onToken)
          onToken();
      }
      if (dual) {
        // Confirm the whole prompt and generated transcript, including the
        // last token for which there is no subsequent routing decision.
        const auto hash = nativePlanningDigest(nativeCanonicalJson(NativeJson{prompt, tokens}));
        Result end{{-1}, {}, 0};
        end.expertIds.insert(end.expertIds.end(), hash.begin(), hash.end());
        gather(end, true);
        if (m_rank)
          tokens.clear();
        m_done = true;
      }
      else {
        finish();
      }
    }
    session->releaseExpertExecution();
    return tokens;
  }
  catch (...) {
    session.reset();
    m_done = true;
    for (auto& channel : m_peers) {
      if (channel.io)
        channel.io->closeSerialMemberStream(false);
    }
    throw;
  }
}

deepseek::GgufStrataExpertRole
NativeExpertStream::role(std::size_t hotSlots)
{
  requireActive();
  if (m_peers[1].decodeTransfer == DecodeTransfer::GATHER) {
    return {m_plan, m_rank, hotSlots, {}, [this] { requireActive(); },
            [this] (const Result& local) { return gather(local, false); }};
  }
  Plan::Dispatch callback;
  if (!m_rank) {
    callback = [this] (std::size_t rank, const Batch& batch) {
      return dispatch(rank, batch, false);
    };
  }
  return {m_plan, m_rank, hotSlots, std::move(callback), [this] { requireActive(); }};
}

std::vector<float>
NativeExpertStream::gather(const Result& local, bool terminal)
{
  const auto start = std::chrono::steady_clock::now();
  auto& channel = peer(1);
  if (channel.decodeTransfer != DecodeTransfer::GATHER || (!terminal && channel.sequence >= m_limit))
    throw std::invalid_argument("DI_EP_GATHER_BOUNDS");
  const auto width = m_plan.width();
  const auto routes = local.expertIds.size();
  // The adapter checked all original IDs and sized the compact local rows
  // from their owners before reading any values from the backend.
  const auto owned = local.contributions.size() / width;
  const auto expected = terminal ? 0 : routes - owned;
  auto output = edge(1, m_rank != 0);
  auto input = edge(1, m_rank == 0);
  setExactGeometry(output, routes, owned, width, channel.decodeTransfer);
  setExactGeometry(input, routes, expected, width, channel.decodeTransfer);
  const auto publish = [&] {
    requireActive();
    channel.io->publishSerialExpertOutput(m_context.sessionId(), output,
      encode(output, local.expertIds, local.contributions, width));
  };

  // A serial echo at the end lets rank zero know that its peer agreed
  // before the requester is answered. Ordinary layers have no such barrier.
  if (!terminal || !m_rank)
    publish();
  auto remote = receive(channel, input, m_rank == 0, {}, [&] {
    if (!terminal) {
      const auto next = 2 * (channel.sequence + 1);
      channel.endpoints[0]->prepare(next);
      channel.endpoints[1]->prepare(next + 1);
    }
  });
  if (remote.expertIds != local.expertIds || remote.rowCount != expected ||
      !std::all_of(remote.activations.begin(), remote.activations.end(),
                   [] (float value) { return std::isfinite(value); }))
    throw std::runtime_error("DI_EP_GATHER_MISMATCH");
  channel.group->retireSerialExpertInput(input.collectiveOperationIndex);
  if (channel.sequence)
    channel.io->retireSerialMemberOutput(output.collectiveOperationIndex - 2);
  if (terminal) {
    if (m_rank)
      publish();
    else
      channel.io->retireSerialMemberOutput(output.collectiveOperationIndex);
    channel.io->closeSerialMemberStream(m_rank != 0);
  }
  else {
    ++channel.sequence;
    if (local.expertIds.front() & Batch::PROMPT) {
      ++m_counts.prompt;
    }
    else {
      ++m_counts.decode;
      m_counts.gatherDecodeTime += std::chrono::steady_clock::now() - start;
    }
  }
  return std::move(remote.activations);
}

NativeExpertStream::Plan::Receive
NativeExpertStream::dispatch(std::size_t rank, const Batch& batch, bool terminal)
{
  const auto prepare = detail::nativePhaseStarted();
  if (m_rank)
    throw std::logic_error("DI_EP_NOT_MAIN");
  auto& channel = peer(rank);
  if (!terminal) {
    // The only nonterminal caller is ExpertParallelPlan::dispatch. It has
    // validated the batch and partitioned every slot by its owner.
    if (channel.sequence >= m_limit || (!batch.isPrompt() && batch.rowCount != 1))
      throw std::invalid_argument("DI_EP_BOUNDS");
  }
  const auto output = edge(rank, false);
  auto input = edge(rank, true);
  if (output.memberOnlyDataPlane && !terminal && batch.isPrompt())
    throw std::invalid_argument("DI_EP_FIXED_DISPATCH");
  if (channel.decodeTransfer != DecodeTransfer::MANIFESTS && !terminal && !batch.isPrompt()) {
    const auto rows = batch.contributionRows();
    setExactGeometry(input, rows, rows, m_plan.width(), channel.decodeTransfer);
  }
  auto ids = ndn::span<const std::int64_t>(batch.expertIds);
  std::array<std::int64_t, Batch::MAX_TOP_K> paddedIds;
  if (output.memberOnlyDataPlane) {
    paddedIds.fill(-1);
    std::copy(ids.begin(), ids.end(), paddedIds.begin());
    ids = {paddedIds.data(), m_plan.topK()};
  }
  if (prepare.enabled && !terminal && !batch.isPrompt())
    detail::logNativeWorkPhase(output.requestId, "expert_dispatch_prepare", prepare,
                               output.producerRole);
  const auto publish = detail::nativePhaseStarted();
  channel.io->publishSerialExpertOutput(m_context.sessionId(), output,
    encode(output, ids, batch.activations, m_plan.width()));
  if (publish.enabled && !terminal && !batch.isPrompt())
    detail::logNativeWorkPhase(output.requestId, "expert_dispatch_publish", publish,
                               output.producerRole);
  // With one peer the plan calls receive immediately. With several peers,
  // start all their reads before waiting on the first one.
  std::shared_future<TensorBundle> pending;
  if (!input.memberOnlyDataPlane || m_plan.degree() > 2)
    pending = channel.io->prefetchInput(m_context.sessionId(), input).share();
  return [this, &channel, input = std::move(input),
          pending = std::move(pending), terminal] (const Batch& dispatched) {
    const auto prepareNext = [&] {
      if (terminal)
        return;
      // All active peers have been dispatched. Every peer still needs at least
      // its terminal exchange, even if the router never selects it again.
      // Only project names and digests here. The next dispatch checks the live
      // authority, signed operations, phase and actual row counts before I/O.
      const auto started = detail::nativePhaseStarted();
      const auto next = 2 * (channel.sequence + 1);
      channel.endpoints[0]->prepare(next);
      channel.endpoints[1]->prepare(next + 1);
      if (started.enabled && !dispatched.isPrompt())
        detail::logNativeWorkPhase(input.requestId, "expert_next_projection", started,
                                   input.consumerRole);
    };
    auto response = receive(channel, input, true, pending, prepareNext);
    const auto finish = detail::nativePhaseStarted();
    if (response.rowCount != dispatched.contributionRows() || (terminal && !isTerminal(response)))
      throw std::runtime_error("DI_EP_RESPONSE");
    Result result{std::move(response.expertIds), std::move(response.activations),
                  dispatched.rowCount};
    m_plan.validateReturn(dispatched, result);
    channel.acknowledge(input.collectiveOperationIndex);
    if (finish.enabled && !terminal && !dispatched.isPrompt())
      detail::logNativeWorkPhase(input.requestId, "expert_dispatch_retire", finish,
                                 input.consumerRole);
    ++channel.sequence;
    if (!terminal) {
      channel.hasDecoded |= !dispatched.isPrompt();
      ++(dispatched.isPrompt() ? m_counts.prompt : m_counts.decode);
    }
    return result;
  };
}

void
NativeExpertStream::finish()
{
  requireActive();
  try {
    const Batch end{{-1}, std::vector<float>(m_plan.width()), 1};
    for (std::size_t rank = 1; rank < m_plan.degree(); ++rank)
      dispatch(rank, end, true)(end);
  }
  catch (...) {
    m_done = true;
    throw;
  }
  m_done = true;
}

void
NativeExpertStream::serve(deepseek::GgufStrataSession& session)
{
  try {
    auto& channel = peer(m_rank);
    const auto guard = [this] { requireActive(); };
    for (;;) {
      const auto input = edge(m_rank, false);
      auto output = edge(m_rank, true);
      std::shared_future<TensorBundle> pending;
      if (!input.memberOnlyDataPlane)
        pending = channel.io->prefetchInput(m_context.sessionId(), input).share();
      auto batch = receive(channel, input, false, pending);
      const bool end = isTerminal(batch);
      if (!end) {
        m_plan.validateAssignment(m_rank, batch);
        if (channel.sequence >= m_limit || (!batch.isPrompt() && batch.rowCount != 1))
          throw std::invalid_argument("DI_EP_BOUNDS");
        if (channel.decodeTransfer != DecodeTransfer::MANIFESTS && !batch.isPrompt()) {
          const auto rows = batch.contributionRows();
          setExactGeometry(output, rows, rows, m_plan.width(), channel.decodeTransfer);
        }
      }
      const auto retire = detail::nativePhaseStarted();
      channel.acknowledge(input.collectiveOperationIndex);
      if (retire.enabled && !end && !batch.isPrompt())
        detail::logNativeWorkPhase(output.requestId, "expert_return_retire", retire,
                                   output.producerRole);
      requireActive();
      auto result = [&] {
        if (end)
          return Result{batch.expertIds, batch.activations, 1};
        const auto started = detail::nativePhaseStarted();
        // computeExperts validates size, ID order and finite values before
        // returning. The terminal echo was checked by isTerminal above.
        auto rows = session.computeExperts(batch, guard);
        if (!batch.isPrompt())
          detail::logNativeWorkPhase(m_context.sessionId(), "expert_backend_decode",
                                     started, m_context.role());
        return rows;
      }();
      requireActive();
      const auto publish = detail::nativePhaseStarted();
      channel.io->publishSerialExpertOutput(m_context.sessionId(), output,
        encode(output, result.expertIds, result.contributions, m_plan.width()));
      if (publish.enabled && !end && !batch.isPrompt())
        detail::logNativeWorkPhase(output.requestId, "expert_return_publish", publish,
                                   output.producerRole);
      if (end)
        break;
      ++channel.sequence;
      channel.hasDecoded |= !batch.isPrompt();
      ++(batch.isPrompt() ? m_counts.prompt : m_counts.decode);
    }
  }
  catch (...) {
    m_done = true;
    throw;
  }
  m_done = true;
}

} // namespace ndnsf::di
