#include "tests/fixtures/expert-backend-child.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/expert-parallel.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-strata-session.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-expert-stream.hpp"

#include <boost/test/unit_test.hpp>

#include <limits>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace ndnsf::di::deepseek::tests {
namespace {

ExpertContributions
compute(const ExpertBatch& part)
{
  ExpertContributions result{part.expertIds, {}, part.rowCount};
  for (auto id : part.expertIds) {
    const auto first = part.isPrompt() ? (id >> 8) & 255 : 0;
    const auto count = part.isPrompt() ? 1 : part.rowCount;
    for (std::size_t i = 0; i < 2 * count; ++i)
      result.contributions.push_back(part.activations.at(2 * first + i) * (id & 255));
  }
  return result;
}

} // namespace

BOOST_AUTO_TEST_SUITE(ExpertParallel)

BOOST_AUTO_TEST_CASE(ThreeProvidersRestoreInterleavedPromptSlots)
{
  ExpertParallelPlan plan(3, 11, 4, 2, {"/a", "/b", "/c"});
  const auto tag = ExpertBatch::PROMPT | (2LL << 32) | (93LL << 16);
  ExpertBatch batch{{tag + 8, tag + 1, tag + 5, tag + 256 + 7, tag + 512 + 5,
                     tag + 768 + 10, tag + 768 + 2}, {1, 2, 3, 4, 5, 6, 7, 8}, 4};
  std::size_t calls = 0;
  auto result = plan.dispatch(batch, [&] (std::size_t rank, const ExpertBatch& part) {
    ++calls;
    plan.validateAssignment(rank, part);
    BOOST_CHECK_EQUAL(part.rowCount, 3U);
    if (rank == 1)
      BOOST_CHECK(part.activations == (std::vector<float>{1, 2, 3, 4, 7, 8}));
    else
      BOOST_CHECK(part.activations == (std::vector<float>{1, 2, 5, 6, 7, 8}));
    return [&] (const ExpertBatch& submitted) {
      BOOST_CHECK_EQUAL(calls, 2U);
      return compute(submitted);
    };
  });
  BOOST_CHECK_EQUAL(calls, 2U);
  BOOST_CHECK(result.expertIds == batch.expertIds);
  BOOST_CHECK(result.contributions ==
              (std::vector<float>{8, 16, 1, 2, 5, 10, 21, 28, 25, 30, 70, 80, 14, 16}));
}

BOOST_AUTO_TEST_CASE(FourProvidersSkipEmptyAndPreserveDenseOrder)
{
  ExpertParallelPlan plan(2, 15, 4, 2, {"/a", "/b", "/c", "/d"});
  std::vector<std::size_t> ranks;
  const auto call = [&] (std::size_t rank, const ExpertBatch& part) {
    ranks.push_back(rank);
    plan.validateAssignment(rank, part);
    return compute;
  };
  ExpertBatch batch{{11, 1, 3, 9}, {1, 2, 3, 4}, 2};
  auto result = plan.dispatch(batch, call);
  BOOST_CHECK(ranks == (std::vector<std::size_t>{1, 3}));
  BOOST_CHECK(result.contributions ==
              (std::vector<float>{11, 22, 33, 44, 1, 2, 3, 4, 3, 6, 9, 12, 9, 18, 27, 36}));
  ranks.clear();
  batch = {{13, 5, 9, 1}, {2, 1}, 1};
  BOOST_CHECK(plan.dispatch(batch, call).contributions ==
              (std::vector<float>{26, 13, 10, 5, 18, 9, 2, 1}));
  BOOST_CHECK(ranks == (std::vector<std::size_t>{1}));
}

BOOST_AUTO_TEST_CASE(ThreeProvidersSealSeparateCredentialsPerPeer)
{
  const ExpertParallelPlan plan(2, 10, 4, 2048, {"/a", "/b", "/c"});
  std::vector<GroupCapabilityV1> router;
  for (std::size_t rank : {1U, 2U}) {
    ProviderGroupCoordinatorOptions options;
    options.wrapEpochKey = [] (const std::string&, const ProviderGroupBytes& key) { return key; };
    ProviderGroupCoordinator sealer(std::move(options));
    const auto& peer = plan.provider(rank);
    const auto cap = sealer.createCapabilityFromRuns("/request", "1", "plan",
      "peer-" + std::to_string(rank), 1,
      {{"/a", 0, "offer-a", "/a"}, {peer, rank, "offer-peer", peer}},
      NativeExpertStream::operations(plan, 2, rank), 3U << 20, 10000, 60000);
    BOOST_CHECK_EQUAL(cap.operation(5).producerRanks.at(0), std::to_string(rank));
    BOOST_CHECK_EQUAL(cap.operation(4).consumerRanks.at(0), std::to_string(rank));
    BOOST_CHECK_THROW(cap.operation(6), std::invalid_argument);
    BOOST_CHECK_THROW(cap.projectForProvider(plan.provider(3 - rank)), std::invalid_argument);
    BOOST_CHECK_THROW(NativeExpertStream::encodeSelection({cap}), std::invalid_argument);
    router.push_back(cap.projectForProvider("/a"));
  }
  BOOST_CHECK_NE(router.front().epochKeyId, router.back().epochKeyId);
  const auto bytes = NativeExpertStream::encodeSelection(router);
  const ndn::Buffer wire(bytes.begin(), bytes.end());
  const auto decoded = NativeExpertStream::decodeSelection(wire, 2);
  BOOST_REQUIRE_EQUAL(decoded.size(), 2U);
  for (std::size_t i = 0; i < decoded.size(); ++i) {
    BOOST_CHECK_EQUAL(decoded[i].capabilityDigest, router[i].capabilityDigest);
    BOOST_CHECK_EQUAL(decoded[i].wrappedEpochKeyByProvider.size(), 1U);
    BOOST_CHECK_EQUAL(decoded[i].wrappedEpochKeyByProvider.count("/a"), 1U);
  }
  BOOST_CHECK_THROW(NativeExpertStream::decodeSelection(wire, 3), std::invalid_argument);
  BOOST_CHECK_THROW(NativeExpertStream::operations(plan, 2, 3), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(RejectInvalidRoutesBeforeDispatchAndInvalidReturnsBeforeCombine)
{
  BOOST_CHECK_THROW(ExpertParallelPlan(2, 10, 4, 2, {"/a", "/a"}), std::invalid_argument);
  ExpertParallelPlan plan(2, 10, 4, 2, {"/a", "/b"});
  ExpertBatch batch{{1, 5}, {1, 2}, 1};
  BOOST_CHECK_THROW(plan.validateAssignment(0, batch), std::invalid_argument);
  std::size_t calls = 0;
  const auto call = [&] (std::size_t, const ExpertBatch&) {
    ++calls;
    return compute;
  };
  for (auto bad : {1LL, 2LL, 11LL, 257LL, (2LL << 32) + 1}) {
    auto invalid = batch;
    invalid.expertIds.back() = bad;
    BOOST_CHECK_THROW(plan.dispatch(invalid, call), std::invalid_argument);
  }
  BOOST_CHECK_EQUAL(calls, 0U);
  for (int fault = 0; fault < 4; ++fault) {
    const auto broken = [fault] (std::size_t, const ExpertBatch&) {
      return [fault] (const ExpertBatch& part) {
        auto result = compute(part);
        if (fault == 0) result.contributions.pop_back();
        if (fault == 1) std::swap(result.expertIds.front(), result.expertIds.back());
        if (fault == 2) result.contributions.back() = std::numeric_limits<float>::infinity();
        if (fault == 3) ++result.rowCount;
        return result;
      };
    };
    BOOST_CHECK_THROW(plan.dispatch(batch, broken), std::invalid_argument);
  }
  BOOST_CHECK(plan.dispatch(batch, call).contributions == (std::vector<float>{1, 2, 5, 10}));
}

BOOST_AUTO_TEST_CASE(OwnedBackendChannelsAndOriginalSlots)
{
  ExpertParallelPlan plan(2, 10, 4, 2048, {"/a", "/b"});
  ExpertParallelPlan mismatch(2, 10, 4, 2, {"/a", "/b"});
  BOOST_CHECK_THROW(GgufStrataSession(expertChildArguments(), 16, 8, std::chrono::seconds(5),
                                     expertChildEnvironment("ok"), {mismatch, 1, 4, {}}),
                    std::invalid_argument);
  GgufStrataSession peer(expertChildArguments(), 16, 8, std::chrono::seconds(5),
                         expertChildEnvironment("ok"), {plan, 1, 4, {}});
  BOOST_CHECK_THROW(peer.start({1}, 1), std::logic_error);
  ExpertBatch local{{4}, std::vector<float>(2048), 1};
  BOOST_CHECK_THROW(peer.computeExperts(local, [] {}), std::invalid_argument);
  std::size_t calls = 0;
  const auto exchange = [&] (std::size_t rank, const ExpertBatch&) {
    ++calls;
    BOOST_REQUIRE_EQUAL(rank, 1U);
    return [&peer] (const ExpertBatch& batch) { return peer.computeExperts(batch, [] {}); };
  };
  GgufStrataSession main(expertChildArguments(), 16, 8, std::chrono::seconds(5),
                         expertChildEnvironment("ok"), {plan, 0, 4, exchange});
  main.start({1, 2, 3}, 1);
  BOOST_CHECK_EQUAL(main.next().value(), 7);
  BOOST_CHECK(!main.next());
  BOOST_CHECK_EQUAL(calls, 1U);
  peer.releaseExpertExecution();
  ExpertBatch remote{{5}, std::vector<float>(2048), 1};
  BOOST_CHECK_THROW(peer.computeExperts(remote, [] {}), std::logic_error);
  BOOST_CHECK(peer.isAlive());
}

BOOST_AUTO_TEST_CASE(FragmentedPromptPreservesRouteAndValueBoundaries)
{
  ExpertParallelPlan plan(2, 10, 4, 2048, {"/a", "/b"});
  GgufStrataSession peer(expertChildArguments(), 16, 8, std::chrono::seconds(5),
                         expertChildEnvironment("fragmented"), {plan, 1, 4, {}});
  ExpertBatch batch;
  batch.rowCount = ExpertBatch::MAX_ROWS;
  for (std::size_t row = 0; row < batch.rowCount; ++row)
    batch.expertIds.push_back(ExpertBatch::PROMPT + (row << 8) + 1);
  batch.activations.resize(batch.rowCount * plan.width());
  for (std::size_t i = 0; i < batch.activations.size(); ++i)
    batch.activations[i] = static_cast<float>(i + 1);
  const auto result = peer.computeExperts(batch, [] {});
  BOOST_CHECK(result.expertIds == batch.expertIds);
  BOOST_CHECK(result.contributions == batch.activations);
  BOOST_CHECK(peer.close());
}

BOOST_AUTO_TEST_CASE(ExpertBackendReuseDropsCompletedRequestCallbacks)
{
  ExpertParallelPlan plan(2, 10, 4, 2048, {"/a", "/b"});
  ExpertParallelPlan differentGroup(2, 10, 4, 2048, {"/a", "/c"});
  const auto timeout = std::chrono::seconds(5);
  auto current = std::make_shared<int>(0);
  const std::weak_ptr<int> firstRequest = current;
  const auto exchange = [](std::size_t, const ExpertBatch&) -> ExpertParallelPlan::Receive {
    throw std::logic_error("unexpected relay");
  };
  GgufStrataSession session({"/bin/sh", "-c", R"SH(
printf 'READY 16 stop\n'
while IFS= read -r command; do
  case "$command" in
    'GEN 1 1,2,3') printf 'T 7\nDONE 1 3 1 1 length 0 0 0\n' ;;
    'GEN 1 2,3,4') printf 'T 6\nDONE 1 3 1 1 length 0 0 0\n' ;;
    *) exit 1 ;;
  esac
done
)SH", "--expert-cache", "4"}, 16, 8, timeout, {},
    {plan, 0, 4, exchange, [current] { ++*current; }});

  const auto instance = session.instanceIdentity();
  current.reset();
  session.start({1, 2, 3}, 1);
  BOOST_CHECK_THROW(session.releaseExpertExecution(), std::logic_error);
  BOOST_CHECK_THROW(session.bindExpertExecution({plan, 0, 4, exchange, [] {}}, timeout),
                    std::invalid_argument);
  BOOST_CHECK_EQUAL(session.next().value(), 7);
  BOOST_CHECK(!session.next());
  BOOST_CHECK(!firstRequest.expired());

  session.releaseExpertExecution();
  BOOST_CHECK(firstRequest.expired());
  BOOST_CHECK_THROW(session.start({2, 3, 4}, 1), std::logic_error);
  BOOST_CHECK_THROW(session.bindExpertExecution({differentGroup, 0, 4, exchange, [] {}}, timeout),
                    std::invalid_argument);

  BOOST_CHECK_THROW(session.bindExpertExecution({plan, 0, 4, exchange, [] {}},
                                                std::chrono::hours(25)),
                    std::invalid_argument);
  const auto revoked = [] { throw std::runtime_error("authority revoked"); };
  BOOST_CHECK_THROW(session.bindExpertExecution({plan, 0, 4, exchange, revoked}, timeout),
                    std::runtime_error);
  session.bindExpertExecution({plan, 0, 4, exchange, [] {}}, timeout);
  session.start({2, 3, 4}, 1);
  BOOST_CHECK_EQUAL(session.next().value(), 6);
  BOOST_CHECK(!session.next());
  session.releaseExpertExecution();
  BOOST_CHECK(session.isAlive());
  BOOST_CHECK_EQUAL(session.instanceIdentity(), instance);
}

BOOST_AUTO_TEST_CASE(ExpertBackendReuseRejectsUnsolicitedOutput)
{
  ExpertParallelPlan plan(2, 10, 4, 2048, {"/a", "/b"});
  const auto timeout = std::chrono::seconds(5);
  const auto exchange = [](std::size_t, const ExpertBatch&) -> ExpertParallelPlan::Receive {
    throw std::logic_error("unexpected relay");
  };
  const GgufStrataExpertRole role{plan, 0, 4, exchange, [] {}};
  GgufStrataSession session({"/bin/sh", "-c", R"SH(
printf 'READY 16 stop\n'
IFS= read -r command
printf 'T 7\nDONE 1 3 1 1 length 0 0 0\nT 6\nDONE 1 3 1 1 length 0 0 0\n'
IFS= read -r command
)SH", "--expert-cache", "4"}, 16, 8, timeout, {}, role);
  session.start({1, 2, 3}, 1);
  BOOST_CHECK_EQUAL(session.next().value(), 7);
  BOOST_CHECK(!session.next());
  session.releaseExpertExecution();
  BOOST_CHECK_THROW(session.bindExpertExecution(role, timeout), std::runtime_error);
  BOOST_CHECK(!session.isUsable());
}

BOOST_AUTO_TEST_CASE(AuthorityLostDuringReadyStopsChild)
{
  ExpertParallelPlan plan(2, 10, 4, 2048, {"/a", "/b"});
  std::size_t checks = 0;
  const auto guard = [&] {
    if (++checks == 2)
      throw std::runtime_error("cancelled");
  };
  BOOST_CHECK_THROW(GgufStrataSession(expertChildArguments(), 16, 8, std::chrono::seconds(5),
                    expertChildEnvironment("stall"), {plan, 1, 4, {}, guard}), std::runtime_error);
  BOOST_CHECK_EQUAL(checks, 2U);
}

BOOST_AUTO_TEST_CASE(BackendCloseChecksObservedExitStatus)
{
  for (const int code : {0, 3}) {
    const auto script = std::string("printf 'READY 16 stop\\n'\nIFS= read -r line\nexit ") +
                        std::to_string(code);
    GgufStrataSession session({"/bin/sh", "-c", script}, 16, 8, std::chrono::seconds(5));
    BOOST_CHECK_EQUAL(session.close(), code == 0);
    BOOST_CHECK(!session.isUsable());
  }
}

BOOST_AUTO_TEST_CASE(InterruptedBackendCannotReusePartialAssignment)
{
  ExpertParallelPlan plan(2, 10, 4, 2048, {"/a", "/b"});
  const auto tag = ExpertBatch::PROMPT;
  ExpertBatch batch{{tag + 5, tag + 1, tag + 257}, {1, 2, 3, 4}, 2};
  batch.activations.resize(4096);
  batch.activations[2] = batch.activations[3] = 0;
  batch.activations[2048] = 3;
  batch.activations[2049] = 4;
  for (const std::string mode : {"closed", "truncated", "corrupt", "badRoutes", "badRows",
                                 "stall", "cancel"}) {
    GgufStrataSession peer(expertChildArguments(), 16, 8, std::chrono::seconds(5),
                           expertChildEnvironment(mode), {plan, 1, 4, {}});
    const auto guard = [&] {
      if (mode == "cancel")
        throw std::runtime_error("cancelled");
    };
    if (mode == "stall") {
      // Sanitized child startup has a separate budget from the stalled exchange.
      peer.releaseExpertExecution();
      peer.bindExpertExecution({plan, 1, 4, {}, [] {}}, std::chrono::milliseconds(750));
      BOOST_CHECK_EXCEPTION(peer.computeExperts(batch, guard), std::runtime_error,
        [](const auto& error) { return std::string_view(error.what()) == "GGUF_STRATA_EP_TIMEOUT"; });
    }
    else if (mode == "badRoutes" || mode == "badRows") {
      BOOST_CHECK_EXCEPTION(peer.computeExperts(batch, guard), std::runtime_error,
        [](const auto& error) {
          return std::string_view(error.what()) == "GGUF_STRATA_EP_RETURN_SHAPE";
        });
    }
    else if (mode == "corrupt") {
      BOOST_CHECK_EXCEPTION(peer.computeExperts(batch, guard), std::invalid_argument,
        [](const auto& error) { return std::string_view(error.what()) == "DI_EP_RETURN"; });
    }
    else {
      BOOST_CHECK_THROW(peer.computeExperts(batch, guard), std::exception);
    }
    BOOST_CHECK(!peer.isUsable());
    BOOST_CHECK_THROW(peer.computeExperts(batch, [] {}), std::logic_error);
  }
}

BOOST_AUTO_TEST_CASE(GatherRowsSelectsOwnedSlotsAndValidatesLayouts)
{
  const ExpertParallelPlan plan(2, 16, 8, 2048, {"/a", "/b"});
  const auto tag = ExpertBatch::PROMPT | (5LL << 16);
  const auto id = [tag] (std::size_t row, std::int64_t expert) {
    return tag | (static_cast<std::int64_t>(row) << 8) | expert;
  };
  std::vector<std::int64_t> prompt{
    id(0, 2), id(0, 0), id(0, 4), id(0, 6), id(0, 8), id(0, 1), id(0, 3), id(0, 5),
    id(1, 14), id(1, 1), id(1, 3), id(1, 5), id(1, 7), id(1, 9), id(1, 11), id(1, 13)};
  BOOST_CHECK_EQUAL(plan.gatherRows(0, prompt, 2), 6U);
  BOOST_CHECK_EQUAL(plan.gatherRows(1, prompt, 2), 10U);

  const std::vector<std::int64_t> local{0, 2, 4, 6, 8, 10, 12, 14};
  const std::vector<std::int64_t> peer{1, 3, 5, 7, 9, 11, 13, 15};
  BOOST_CHECK_EQUAL(plan.gatherRows(0, local, 1), 8U);
  BOOST_CHECK_EQUAL(plan.gatherRows(1, local, 1), 0U);
  BOOST_CHECK_EQUAL(plan.gatherRows(0, peer, 1), 0U);
  BOOST_CHECK_EQUAL(plan.gatherRows(1, peer, 1), 8U);

  BOOST_CHECK_THROW(plan.gatherRows(0, {}, 0), std::invalid_argument);
  BOOST_CHECK_THROW(plan.gatherRows(0, {}, 1), std::invalid_argument);
  auto missing = prompt;
  missing.pop_back();
  BOOST_CHECK_THROW(plan.gatherRows(0, missing, 2), std::invalid_argument);
  auto duplicate = prompt;
  duplicate[1] = duplicate[0];
  BOOST_CHECK_THROW(plan.gatherRows(0, duplicate, 2), std::invalid_argument);
  auto swapped = prompt;
  std::swap(swapped[0], swapped[8]);
  BOOST_CHECK_THROW(plan.gatherRows(0, swapped, 2), std::invalid_argument);
  auto wrongPrefix = prompt;
  wrongPrefix.back() ^= 1LL << 32;
  BOOST_CHECK_THROW(plan.gatherRows(0, wrongPrefix, 2), std::invalid_argument);
  std::vector<std::int64_t> badLayer;
  const auto badTag = ExpertBatch::PROMPT | (2LL << 32);
  for (std::int64_t expert = 0; expert < 8; ++expert)
    badLayer.push_back(badTag | expert);
  BOOST_CHECK_THROW(plan.gatherRows(0, badLayer, 1), std::invalid_argument);
  std::vector<std::int64_t> multiDecode;
  for (std::size_t row = 0; row < 2; ++row)
    for (std::int64_t expert = 0; expert < 8; ++expert)
      multiDecode.push_back((static_cast<std::int64_t>(row) << 8) | expert);
  BOOST_CHECK_THROW(plan.gatherRows(0, multiDecode, 2), std::invalid_argument);
  std::vector<std::int64_t> tooMany;
  for (std::size_t row = 0; row <= ExpertBatch::MAX_ROWS; ++row)
    for (std::int64_t expert = 0; expert < 8; ++expert)
      tooMany.push_back(ExpertBatch::PROMPT | (static_cast<std::int64_t>(row) << 8) | expert);
  BOOST_CHECK_THROW(plan.gatherRows(0, tooMany, ExpertBatch::MAX_ROWS + 1),
                    std::invalid_argument);
  BOOST_CHECK_THROW(plan.gatherRows(2, local, 1), std::invalid_argument);
  const ExpertParallelPlan three(2, 16, 8, 2048, {"/a", "/b", "/c"});
  BOOST_CHECK_THROW(three.gatherRows(0, prompt, 2), std::invalid_argument);

  const auto gather = NativeExpertStream::operations(
    plan, 3, 1, NativeExpertStream::DecodeTransfer::GATHER);
  const auto mac = NativeExpertStream::operations(
    plan, 3, 1, NativeExpertStream::DecodeTransfer::EXACT_BOTH_DIRECTION_MAC);
  BOOST_REQUIRE_EQUAL(gather.size(), 2U);
  BOOST_REQUIRE_EQUAL(mac.size(), 2U);
  BOOST_CHECK_EQUAL(gather[0].first.maxBytes, gather[1].first.maxBytes);
  BOOST_CHECK_GE(gather[0].first.maxBytes, 32U * 8U * 2048U * 4U);
  for (std::size_t i = 0; i < gather.size(); ++i)
    BOOST_CHECK_NE(gather[i].first.tensorLayoutDigest, mac[i].first.tensorLayoutDigest);
  BOOST_CHECK_THROW(NativeExpertStream::operations(
    three, 3, 1, NativeExpertStream::DecodeTransfer::GATHER), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::deepseek::tests
