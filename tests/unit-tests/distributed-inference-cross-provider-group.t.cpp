#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollectiveControl.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderGroupCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/member-poll-wakeup.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"

#include <boost/test/unit_test.hpp>

#include <ndn-cxx/data.hpp>
#include <ndn-cxx/encoding/buffer.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/key-params.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/util/span.hpp>
#include <openssl/hmac.h>
#include <openssl/sha.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace ndnsf::di::tests {
namespace {

CollectiveSegmentDescriptor
makeDescriptor()
{
  CollectiveSegmentDescriptor descriptor;
  descriptor.requestId = "/request/one";
  descriptor.attemptId = "attempt-1";
  descriptor.planDigest = "sha256:plan";
  descriptor.groupId = "group-1";
  descriptor.epoch = 7;
  descriptor.operationIndex = 3;
  descriptor.operationKind = "ALL_GATHER";
  descriptor.producerRank = "P0/R0";
  descriptor.tensorDigest = "sha256:tensor";
  descriptor.manifestDigest = "sha256:manifest";
  descriptor.segmentNo = 0;
  descriptor.segmentCount = 2;
  descriptor.totalBytes = 6;
  descriptor.segmentSize = 3;
  descriptor.noProgressMs = 1000;
  descriptor.hardDeadlineMs = 5000;
  return descriptor;
}

std::vector<uint8_t>
makeKey()
{
  return std::vector<uint8_t>(32, 0x42);
}

ProviderGroupCoordinatorOptions
makeCoordinatorOptions()
{
  ProviderGroupCoordinatorOptions options;
  options.randomBytes = [] (std::size_t size) {
    return std::vector<uint8_t>(size, 0x5a);
  };
  options.wrapEpochKey = [] (const std::string& provider,
                             const std::vector<uint8_t>& key) {
    std::vector<uint8_t> wrapped(provider.begin(), provider.end());
    wrapped.push_back(':');
    wrapped.insert(wrapped.end(), key.begin(), key.end());
    return wrapped;
  };
  const auto signingKey = std::vector<uint8_t>(32, 0x37);
  auto sign = [signingKey] (const std::vector<uint8_t>& bytes) {
    std::vector<uint8_t> signedBytes = signingKey;
    signedBytes.insert(signedBytes.end(), bytes.begin(), bytes.end());
    std::vector<uint8_t> result(32, 0);
    for (std::size_t i = 0; i < signedBytes.size(); ++i) {
      result[i % result.size()] ^= signedBytes[i];
    }
    return result;
  };
  options.signCapability = sign;
  options.signManifest = sign;
  options.verifyCapability = [sign] (const std::vector<uint8_t>& bytes,
                                     const std::vector<uint8_t>& signature) {
    return sign(bytes) == signature;
  };
  options.verifyManifest = options.verifyCapability;
  return options;
}

GroupOperationV1
makeGroupOperation()
{
  GroupOperationV1 operation;
  operation.operationIndex = 4;
  operation.kind = "ALL_GATHER";
  operation.producerRanks = {"0"};
  operation.consumerRanks = {"1"};
  operation.tensorLayoutDigest = "layout-digest";
  operation.maxBytes = 16;
  operation.maxSegments = 4;
  return operation;
}

// Independent V1 reference writer. Do not call the production serializer or
// its compact-run iterator: this fixes the legacy field order and integer wire.
ProviderGroupBytes
legacyCapabilityBytes(const GroupCapabilityV1& value,
                      const std::vector<GroupOperationV1>& operations)
{
  ProviderGroupBytes bytes;
  const auto word = [&](std::uint64_t number) {
    for (int shift = 56; shift >= 0; shift -= 8)
      bytes.push_back(static_cast<std::uint8_t>(number >> shift));
  };
  const auto text = [&](const std::string& string) {
    word(string.size());
    bytes.insert(bytes.end(), string.begin(), string.end());
  };
  text("GroupCapabilityV1");
  text(value.requestId); text(value.attemptId); text(value.planDigest); text(value.groupId);
  word(value.epoch); word(value.orderedMembers.size());
  for (const auto& member : value.orderedMembers) {
    text(member.provider); word(member.rank); text(member.offerDigest); text(member.endpointPrefix);
  }
  word(operations.size());
  for (const auto& operation : operations) {
    word(operation.operationIndex); text(operation.kind);
    word(operation.producerRanks.size());
    for (const auto& rank : operation.producerRanks) text(rank);
    word(operation.consumerRanks.size());
    for (const auto& rank : operation.consumerRanks) text(rank);
    text(operation.tensorLayoutDigest); word(operation.maxBytes); word(operation.maxSegments);
  }
  word(value.maxInflightBytes); word(value.noProgressMs); word(value.hardDeadlineMs);
  text(value.epochKeyId); word(value.wrappedEpochKeyDigestByProvider.size());
  for (const auto& commitment : value.wrappedEpochKeyDigestByProvider) {
    text(commitment.first); text(commitment.second);
  }
  text(value.capabilityDigest);
  return bytes;
}

} // namespace


// These explicit names exercise the embedded crypto codec only. No Data is
// published here; the C04 publication oracle uses real native endpoints.
SealedCollectiveOperationV1
sealCryptoFixture(ProviderGroupCoordinator& owner, const GroupOperationV1& operation,
                  const std::string& rank, const std::string& sourceLayout,
                  const std::string& targetLayout, const std::string& tensor,
                  const std::vector<ProviderGroupBytes>& plaintext, std::uint64_t now,
                  std::vector<std::string> names = {})
{
  if (names.empty()) {
    const auto& members = owner.capability().orderedMembers;
    const auto member = std::find_if(members.begin(), members.end(),
      [&](const auto& value) { return std::to_string(value.rank) == rank; });
    if (member == members.end()) throw std::invalid_argument("fixture rank has no Producer");
    for (std::size_t index = 0; index < plaintext.size(); ++index) {
      ndn::Name name(member->provider);
      name.append("NDNSF-DI").append("crypto-fixture");
      name.append(owner.capability().capabilityDigest).append(std::to_string(now));
      name.append(ndn::name::Component(ndn::tlv::GenericNameComponent,
                                      tensor.begin(), tensor.end()));
      name.appendSegment(index);
      names.push_back(name.toUri(ndn::name::UriFormat::CANONICAL));
    }
  }
  return owner.sealOperation(operation, rank, sourceLayout, targetLayout, tensor,
                             plaintext, now, names);
}

BOOST_AUTO_TEST_SUITE(DistributedInferenceCrossProviderGroup)

BOOST_AUTO_TEST_CASE(MemberPollWakeupHandlesProgressAndTerminalRaces)
{
  using Clock = std::chrono::steady_clock;
  using Wakeup = detail::MemberPollWakeup;
  using namespace std::chrono_literals;

  Wakeup early;
  early.notify();
  early.notify();
  BOOST_CHECK(early.waitUntil(Clock::now()));

  // The Face may still own a progress callback after the reader falls back.
  auto late = std::make_shared<Wakeup>();
  std::weak_ptr<Wakeup> owner = late;
  std::function<void()> callback = [late] { late->notify(); };
  BOOST_CHECK(!late->waitUntil(Clock::now()));
  late.reset();
  callback();
  callback = {};
  BOOST_CHECK(owner.expired());

  Wakeup concurrent;
  std::promise<void> start;
  auto gate = start.get_future().share();
  auto progress = std::async(std::launch::async, [&] {
    if (gate.wait_for(5s) != std::future_status::ready)
      throw std::runtime_error("member notification start timeout");
    for (int i = 0; i < 8; ++i)
      concurrent.notify();
  });
  auto terminal = std::async(std::launch::async, [&] {
    start.set_value();
    concurrent.notify();
  });
  BOOST_CHECK(concurrent.waitUntil(Clock::now() + 5s));
  BOOST_CHECK_NO_THROW(progress.get());
  BOOST_CHECK_NO_THROW(terminal.get());
}

BOOST_AUTO_TEST_CASE(CapabilityWorkObserversExcludeCallbacksAndReleaseOwner)
{
  NativeWorkClock now{0, 0};
  auto statistics = std::make_shared<NativeWorkStatistics>([&] { return now; });
  const auto advance = [&] (std::int64_t wall) {
    now.wallNs += wall;
    now.threadCpuNs += wall / 10;
  };
  auto options = makeCoordinatorOptions();
  const auto random = options.randomBytes;
  const auto wrap = options.wrapEpochKey;
  const auto sign = options.signCapability;
  options.randomBytes = [&, random] (std::size_t size) {
    advance(100);
    return random(size);
  };
  options.wrapEpochKey = [&, wrap] (const auto& provider, const auto& key) {
    advance(200);
    return wrap(provider, key);
  };
  options.signCapability = [&, sign] (const auto& bytes) {
    advance(300);
    return sign(bytes);
  };
  const auto create = [] (ProviderGroupCoordinator& owner) {
    return owner.createCapabilityFromRuns(
      "/request/observed", "attempt-1", "sha256:plan", "group-1", 9,
      {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
       {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
      {{makeGroupOperation(), 2, 8}}, 32, 100, 500);
  };
  ProviderGroupCoordinator plain(options);
  const auto expected = create(plain);
  options.workStatistics = statistics;
  ProviderGroupCoordinator producer(options);
  const auto actual = create(producer);
  BOOST_CHECK(ProviderGroupCoordinator::encodeCapability(actual) ==
              ProviderGroupCoordinator::encodeCapability(expected));

  auto consumerOptions = makeCoordinatorOptions();
  consumerOptions.workStatistics = statistics;
  consumerOptions.localProvider = "/provider/P1";
  consumerOptions.unwrapEpochKey = [&] (const auto&, const auto& wrapped) {
    advance(400);
    return ProviderGroupBytes(wrapped.end() - 32, wrapped.end());
  };
  const auto verify = consumerOptions.verifyCapability;
  consumerOptions.verifyCapability = [&, verify] (const auto& bytes, const auto& signature) {
    advance(500);
    return verify(bytes, signature);
  };
  ProviderGroupCoordinator consumer(consumerOptions);
  consumer.installCapability(actual.projectForProvider("/provider/P1"), {}, true);
  const auto operation = actual.operation(12);
  const auto sealed = sealCryptoFixture(producer, operation, "0", "source", "target",
                                        "tensor", {{1, 2, 3}}, 1000);
  BOOST_REQUIRE_EQUAL(sealed.segments.size(), 1U);
  BOOST_CHECK(consumer.openSegment(sealed.manifest, sealed.segments.front(),
                                  sealed.segments.front().dataName) == ProviderGroupBytes({1, 2, 3}));
  const auto observed = statistics->snapshot();
  BOOST_CHECK(observed.complete);
  BOOST_CHECK_EQUAL(observed.activeSpans, 0U);
  BOOST_CHECK_EQUAL(observed.phases.at("group-key-random").exclusiveWallNs, 100U);
  BOOST_CHECK_EQUAL(observed.phases.at("group-key-wrap").exclusiveWallNs, 400U);
  BOOST_CHECK_EQUAL(observed.phases.at("group-capability-sign").exclusiveWallNs, 300U);
  BOOST_CHECK_EQUAL(observed.phases.at("group-key-unwrap").exclusiveWallNs, 400U);
  BOOST_CHECK_EQUAL(observed.phases.at("group-capability-verify").exclusiveWallNs, 500U);
  BOOST_CHECK_EQUAL(observed.phases.at("group-capability-build").exclusiveWallNs, 0U);
  BOOST_CHECK_EQUAL(observed.phases.at("group-capability-install").exclusiveWallNs, 0U);
  BOOST_CHECK(observed.phases.at("group-key-lock").kind == NativeWorkKind::WAIT);
  BOOST_CHECK_GT(observed.phases.at("group-operation-lookup").calls, 0U);
  for (const auto& phase : observed.phases) {
    if (phase.second.kind == NativeWorkKind::LOCAL) {
      BOOST_CHECK_EQUAL(phase.second.exclusiveWallNs, 0U);
      BOOST_REQUIRE(phase.second.exclusiveThreadCpuNs);
      BOOST_CHECK_EQUAL(*phase.second.exclusiveThreadCpuNs, 0U);
    }
  }
  const std::weak_ptr<NativeWorkStatistics> weak = statistics;
  statistics.reset();
  BOOST_CHECK(weak.expired());
  const auto later = sealCryptoFixture(producer, actual.operation(4), "0", "source", "target",
                                       "after-collector", {{4, 5, 6}}, 1001);
  BOOST_REQUIRE_EQUAL(later.segments.size(), 1U);
  BOOST_CHECK(consumer.openSegment(later.manifest, later.segments.front(),
                                  later.segments.front().dataName) == ProviderGroupBytes({4, 5, 6}));

  auto failedStatistics = std::make_shared<NativeWorkStatistics>([&] { return now; });
  auto rejecting = options;
  rejecting.workStatistics = failedStatistics;
  rejecting.wrapEpochKey = [&] (const auto&, const auto&) -> ProviderGroupBytes {
    advance(700);
    throw std::runtime_error("intentional wrap failure");
  };
  ProviderGroupCoordinator failure(rejecting);
  BOOST_CHECK_EXCEPTION(create(failure), std::runtime_error, [] (const auto& error) {
    return std::string(error.what()) == "intentional wrap failure";
  });
  const auto failed = failedStatistics->snapshot();
  BOOST_CHECK(failed.complete);
  BOOST_CHECK_EQUAL(failed.activeSpans, 0U);
  BOOST_CHECK_EQUAL(failed.phases.at("group-key-wrap").exclusiveWallNs, 700U);
  BOOST_CHECK_EQUAL(failed.phases.at("group-capability-build").exclusiveWallNs, 0U);
}

BOOST_AUTO_TEST_CASE(SegmentRoundTripAuthenticatesAndDecrypts)
{
  const auto descriptor = makeDescriptor();
  const auto key = makeKey();
  const std::vector<uint8_t> plaintext{'a', 'b', 'c'};
  const auto segment = NdnsfCollectiveControl::seal(
    descriptor, "/provider/P0/NDNSF-DI/COLLECTIVE/v1/segment/0", key, plaintext);

  BOOST_CHECK_EQUAL(segment.magic, NDNSF_DATA_V1);
  BOOST_REQUIRE(!segment.nonce.empty());
  BOOST_REQUIRE(!segment.ciphertext.empty());
  BOOST_REQUIRE(!segment.authTag.empty());
  BOOST_REQUIRE(!segment.hmac.empty());

  const auto encoded = segment.wireEncode();
  const auto decoded = NdnsfDataV1Segment::wireDecode(encoded);
  BOOST_CHECK_EQUAL(decoded.dataName, segment.dataName);
  BOOST_CHECK_EQUAL(decoded.descriptor.segmentNo, 0);
  BOOST_CHECK_EQUAL_COLLECTIONS(decoded.ciphertext.begin(), decoded.ciphertext.end(),
                                segment.ciphertext.begin(), segment.ciphertext.end());

  const auto recovered = NdnsfCollectiveControl::open(
    decoded, key, segment.dataName);
  BOOST_CHECK_EQUAL_COLLECTIONS(recovered.begin(), recovered.end(),
                                plaintext.begin(), plaintext.end());
}

BOOST_AUTO_TEST_CASE(SegmentMacMatchesContiguousV1Input)
{
  const auto key = makeKey();
  const std::string label = "NDNSF_DATA_V1/HMAC";
  std::vector<uint8_t> material(label.begin(), label.end());
  material.insert(material.end(), key.begin(), key.end());
  uint8_t macKey[SHA256_DIGEST_LENGTH];
  BOOST_REQUIRE(SHA256(material.data(), material.size(), macKey));

  std::vector<uint8_t> nonce(12, 0);
  for (const auto size : {1, 255, 256, 7168, 7169}) {
    auto descriptor = makeDescriptor();
    descriptor.segmentSize = 7168;
    descriptor.segmentCount = size > 7168 ? 2 : 1;
    descriptor.totalBytes = size;
    descriptor.segmentNo = descriptor.segmentCount - 1;
    const auto name = "/provider/P0/NDNSF-DI/COLLECTIVE/v1/segment/" +
                      std::to_string(descriptor.segmentNo);
    const std::vector<uint8_t> plain(size - descriptor.segmentNo * 7168, 0xa5);
    const auto check = [&] (const NdnsfDataV1Segment& segment) {
      auto input = descriptor.associatedData(name);
      for (const auto* field : {&segment.nonce, &segment.ciphertext, &segment.authTag}) {
        for (int shift = 24; shift >= 0; shift -= 8)
          input.push_back(static_cast<uint8_t>(field->size() >> shift));
        input.insert(input.end(), field->begin(), field->end());
      }
      uint8_t expected[SHA256_DIGEST_LENGTH];
      unsigned int length = 0;
      BOOST_REQUIRE(HMAC(EVP_sha256(), macKey, sizeof(macKey), input.data(), input.size(),
                         expected, &length));
      BOOST_REQUIRE_EQUAL(length, sizeof(expected));
      BOOST_CHECK_EQUAL_COLLECTIONS(segment.hmac.begin(), segment.hmac.end(),
                                    expected, expected + length);
      BOOST_CHECK(NdnsfCollectiveControl::open(segment, key, name) == plain);
    };
    check(NdnsfCollectiveControl::seal(descriptor, name, key, plain));
    ++nonce.back();
    check(NdnsfCollectiveControl::sealWithNonce(descriptor, name, key, nonce, plain));
  }
}

BOOST_AUTO_TEST_CASE(TamperingAndEpochChangeFailClosed)
{
  const auto descriptor = makeDescriptor();
  const auto key = makeKey();
  auto segment = NdnsfCollectiveControl::seal(
    descriptor, "/provider/P0/NDNSF-DI/COLLECTIVE/v1/segment/0", key,
    std::vector<uint8_t>{'a', 'b', 'c'});

  segment.ciphertext.front() ^= 0x01;
  BOOST_CHECK_THROW(NdnsfCollectiveControl::open(segment, key, segment.dataName),
                    std::runtime_error);

  segment = NdnsfCollectiveControl::seal(
    descriptor, "/provider/P0/NDNSF-DI/COLLECTIVE/v1/segment/0", key,
    std::vector<uint8_t>{'a', 'b', 'c'});
  segment.descriptor.epoch++;
  BOOST_CHECK_THROW(NdnsfCollectiveControl::open(segment, key, segment.dataName),
                    std::runtime_error);
}

BOOST_AUTO_TEST_CASE(ReplayWindowMakesIdenticalDuplicateIdempotent)
{
  const auto descriptor = makeDescriptor();
  const auto key = makeKey();
  const auto dataName = std::string("/provider/P0/NDNSF-DI/COLLECTIVE/v1/segment/0");
  const auto segment = NdnsfCollectiveControl::seal(
    descriptor, dataName, key, std::vector<uint8_t>{'a', 'b', 'c'});
  auto alteredDescriptor = descriptor;
  alteredDescriptor.segmentNo = 1;
  const auto second = NdnsfCollectiveControl::seal(
    alteredDescriptor, "/provider/P0/NDNSF-DI/COLLECTIVE/v1/segment/1", key,
    std::vector<uint8_t>{'d', 'e', 'f'});

  DataSegmentReplayWindow window(2, 6);
  BOOST_CHECK(window.accept(segment, key, dataName) ==
              DataSegmentReplayWindow::Result::Accepted);
  auto forged = segment;
  forged.ciphertext.front() ^= 1; // Reusing the accepted HMAC must not satisfy a retry.
  BOOST_CHECK_THROW(window.accept(forged, key, dataName), std::runtime_error);
  BOOST_CHECK_EQUAL(window.acceptedSegments(), 1U);
  BOOST_CHECK_EQUAL(window.acceptedBytes(), 3U);
  BOOST_CHECK(window.accept(segment, key, dataName) ==
              DataSegmentReplayWindow::Result::Duplicate);
  BOOST_CHECK(window.accept(second, key, second.dataName) ==
              DataSegmentReplayWindow::Result::Accepted);
  BOOST_CHECK(window.complete());
  BOOST_CHECK_EQUAL(window.acceptedSegments(), 2);

  auto conflicting = NdnsfCollectiveControl::seal(
    descriptor, dataName, key, std::vector<uint8_t>{'x', 'y', 'z'});
  BOOST_CHECK_THROW(window.accept(conflicting, key, dataName), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(BoundsAreValidatedBeforeAllocation)
{
  auto descriptor = makeDescriptor();
  descriptor.segmentCount = (1U << 20) + 1;
  BOOST_CHECK_THROW(
    NdnsfCollectiveControl::seal(descriptor, "/data/0", makeKey(),
                                  std::vector<uint8_t>{'a', 'b', 'c'}),
    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(RepeatedEpochCapabilityRetainsCanonicalAuthorityInCompactWire)
{
  for (const std::size_t epochs : {33U, 129U, 257U}) {
    std::vector<GroupOperationV1> operations;
    for (std::uint64_t direction = 0; direction < 2; ++direction) {
      for (std::uint64_t epoch = 0; epoch < epochs; ++epoch) {
        auto operation = makeGroupOperation();
        operation.operationIndex = direction + epoch * 4;
        if (direction != 0) {
          operation.kind = "TOKEN_FEEDBACK";
          operation.producerRanks = {"1"};
          operation.consumerRanks = {"0"};
        }
        operations.push_back(std::move(operation));
      }
    }
    ProviderGroupCoordinator producer(makeCoordinatorOptions());
    const auto capability = producer.createCapability(
      "/request/compact", "attempt-1", "sha256:plan", "group-1", 9,
      {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
       {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
      std::move(operations), 32, 100, 500).projectForProvider("/provider/P0");
    const auto wire = ProviderGroupCoordinator::encodeCapability(capability);
    const std::string marker = "GroupCapabilityV2";
    BOOST_REQUIRE_GT(wire.size(), 8 + marker.size());
    BOOST_CHECK_EQUAL(std::string(wire.begin() + 8, wire.begin() + 8 + marker.size()), marker);
    BOOST_CHECK_LT(wire.size() * 4, capability.canonicalBytes(true).size());
    const auto decoded = ProviderGroupCoordinator::decodeCapability(wire);
    BOOST_CHECK(decoded.canonicalBytes(true) == capability.canonicalBytes(true));
    BOOST_CHECK(decoded.sealerSignature == capability.sealerSignature);
    BOOST_CHECK_EQUAL(decoded.operationCount(), epochs * 2);
    BOOST_CHECK(decoded.permittedOperations.empty());
    BOOST_REQUIRE_EQUAL(decoded.operationRuns.size(), 2U);
    ProviderGroupCoordinator runProducer(makeCoordinatorOptions());
    const auto runCapability = runProducer.createCapabilityFromRuns(
      capability.requestId, capability.attemptId, capability.planDigest, capability.groupId,
      capability.epoch, capability.orderedMembers, decoded.operationRuns,
      capability.maxInflightBytes, capability.noProgressMs, capability.hardDeadlineMs)
        .projectForProvider("/provider/P0");
    BOOST_CHECK(runCapability.canonicalBytes(true) == capability.canonicalBytes(true));
    BOOST_CHECK(ProviderGroupCoordinator::encodeCapability(runCapability) == wire);
    ProviderGroupCoordinator runConsumer(makeCoordinatorOptions());
    runConsumer.installCapability(decoded, std::vector<uint8_t>(32, 0x5a), true);
    for (const auto epoch : {0U, static_cast<unsigned>(epochs / 2),
                             static_cast<unsigned>(epochs - 1)}) {
      for (unsigned direction = 0; direction != 2; ++direction) {
        const auto index = direction + epoch * 4;
        BOOST_CHECK_EQUAL(decoded.operation(index).operationIndex, index);
        BOOST_CHECK_EQUAL(decoded.operation(index).kind,
                          direction ? "TOKEN_FEEDBACK" : "ALL_GATHER");
        const auto operation = decoded.operation(index);
        const auto sealed = sealCryptoFixture(runProducer, operation,
          direction ? "1" : "0", "src-layout", "dst-layout",
          "tensor-" + std::to_string(index), {{1, 2, 3}}, 1000);
        BOOST_REQUIRE_EQUAL(sealed.segments.size(), 1U);
        const auto expectedName = ndn::Name(direction ? "/provider/P1" : "/provider/P0")
          .append("NDNSF-DI").append("crypto-fixture").append(runCapability.capabilityDigest)
          .append("1000").append("tensor-" + std::to_string(index)).appendSegment(0);
        BOOST_CHECK(ndn::Name(sealed.segments.front().dataName) == expectedName);
        BOOST_CHECK(runConsumer.openSegment(sealed.manifest, sealed.segments.front(),
                      expectedName.toUri(ndn::name::UriFormat::CANONICAL)) ==
                    ProviderGroupBytes({1, 2, 3}));
      }
    }
    BOOST_CHECK_THROW(decoded.operation(2), std::invalid_argument);
    std::size_t cursor = 0;
    const auto readWord = [&] {
      BOOST_REQUIRE_LE(cursor + 8, wire.size());
      std::uint64_t value = 0;
      for (unsigned byte = 0; byte < 8; ++byte) value = (value << 8) | wire[cursor++];
      return value;
    };
    const auto skipString = [&] {
      const auto size = readWord();
      BOOST_REQUIRE_LE(size, wire.size() - cursor);
      cursor += size;
    };
    for (unsigned field = 0; field < 5; ++field) skipString();
    readWord(); // epoch
    const auto members = readWord();
    for (std::uint64_t member = 0; member < members; ++member) {
      skipString();
      readWord();
      skipString();
      skipString();
    }
    const auto countOffset = cursor;
    readWord(); // expanded operation count
    readWord(); // run count
    const auto firstRun = cursor;
    const auto replaceWord = [](auto& bytes, std::size_t offset, std::uint64_t value) {
      for (unsigned byte = 0; byte < 8; ++byte)
        bytes.at(offset + byte) = static_cast<std::uint8_t>(value >> (56 - byte * 8));
    };
    for (const auto count : {std::uint64_t{0}, std::uint64_t{1} << 40}) {
      auto malformed = wire;
      replaceWord(malformed, firstRun, count);
      BOOST_CHECK_THROW(ProviderGroupCoordinator::decodeCapability(malformed), std::invalid_argument);
    }
    auto malformed = wire;
    replaceWord(malformed, firstRun + 8, 0);
    BOOST_CHECK_THROW(ProviderGroupCoordinator::decodeCapability(malformed), std::invalid_argument);
    malformed = wire;
    replaceWord(malformed, firstRun + 16, UINT64_MAX);
    BOOST_CHECK_THROW(ProviderGroupCoordinator::decodeCapability(malformed), std::invalid_argument);
    malformed = wire;
    replaceWord(malformed, countOffset, 1U << 20);
    replaceWord(malformed, firstRun, 1U << 20);
    BOOST_CHECK_THROW(ProviderGroupCoordinator::decodeCapability(malformed), std::invalid_argument);
    ProviderGroupCoordinator consumer(makeCoordinatorOptions());
    BOOST_CHECK_NO_THROW(consumer.installCapability(decoded, std::vector<uint8_t>(32, 0x5a), true));
    auto tampered = decoded;
    tampered.sealerSignature[0] ^= 1;
    BOOST_CHECK_THROW(consumer.installCapability(tampered, std::vector<uint8_t>(32, 0x5a), true),
                      std::runtime_error);
    tampered = decoded;
    tampered.requestId = "/request/replayed";
    BOOST_CHECK_THROW(consumer.installCapability(tampered, std::vector<uint8_t>(32, 0x5a), true),
                      std::runtime_error);
    auto truncated = wire;
    truncated.resize(truncated.size() / 2);
    BOOST_CHECK_THROW(ProviderGroupCoordinator::decodeCapability(truncated), std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(LazyCapabilityRejectsAmbiguousRunsAndPreservesIrregularOrder)
{
  auto first = makeGroupOperation();
  first.operationIndex = 40;
  auto second = first;
  second.operationIndex = 4;
  std::vector<GroupOperationV1> expanded{first};
  for (unsigned offset = 0; offset != 3; ++offset) {
    auto operation = second;
    operation.operationIndex += 12 * offset;
    expanded.push_back(operation);
  }
  const std::vector<GroupMemberV1> members{
    {"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
    {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}};
  ProviderGroupCoordinator explicitOwner(makeCoordinatorOptions());
  const auto explicitCapability = explicitOwner.createCapability("/request/irregular",
    "attempt-1", "sha256:plan", "group-1", 9, members, expanded, 32, 100, 500);
  ProviderGroupCoordinator runOwner(makeCoordinatorOptions());
  const auto capability = runOwner.createCapabilityFromRuns("/request/irregular",
    "attempt-1", "sha256:plan", "group-1", 9, members,
    {{first, 1, 0}, {second, 3, 12}}, 32, 100, 500);
  BOOST_CHECK(capability.canonicalBytes(true) == explicitCapability.canonicalBytes(true));
  const auto independent = legacyCapabilityBytes(explicitCapability, expanded);
  BOOST_CHECK(explicitCapability.canonicalBytes(true) == independent);
  BOOST_CHECK(capability.canonicalBytes(true) == independent);
  for (const auto& operation : expanded) {
    const auto actual = capability.operation(operation.operationIndex);
    BOOST_CHECK_EQUAL(actual.operationIndex, operation.operationIndex);
    BOOST_CHECK_EQUAL(actual.tensorLayoutDigest, operation.tensorLayoutDigest);
  }
  BOOST_CHECK_THROW(capability.operation(5), std::invalid_argument);
  for (unsigned invalid = 0; invalid != 7; ++invalid) {
    auto malformed = capability;
    auto& run = malformed.operationRuns.back();
    switch (invalid) {
      case 0: run.count = 0; break;
      case 1: run.stride = 0; break;
      case 2: run.first.operationIndex = UINT64_MAX; break;
      case 3: run.count = (1U << 20) + 1ULL; break;
      case 4: malformed.permittedOperations = expanded; break;
      case 5: run.first.operationIndex = 40; break;
      case 6: run.first.producerRanks = {"foreign-rank"}; break;
    }
    BOOST_CHECK_THROW(malformed.validate(), std::invalid_argument);
  }
  auto singletonStride = capability;
  singletonStride.operationRuns.front().stride = 1;
  BOOST_CHECK_THROW(singletonStride.validate(), std::invalid_argument);
  auto oversized = capability;
  oversized.operationRuns = {{second, 1U << 20, 1}};
  BOOST_CHECK_THROW(oversized.canonicalBytes(), std::invalid_argument);
  auto oversizedHeader = capability;
  oversizedHeader.requestId.assign((16U << 20) + 1, 'x');
  BOOST_CHECK_THROW(oversizedHeader.canonicalBytes(), std::invalid_argument);
  const auto headerBytes = legacyCapabilityBytes(capability, {}).size();
  const auto operationBytes = legacyCapabilityBytes(capability, {second}).size() - headerBytes;
  auto boundary = capability;
  const auto count = ((16U << 20) - headerBytes) / operationBytes;
  boundary.operationRuns = {{second, count, 1}};
  BOOST_CHECK_EQUAL(boundary.canonicalBytes(true).size(), headerBytes + count * operationBytes);
  ++boundary.operationRuns.front().count;
  BOOST_CHECK_THROW(boundary.canonicalBytes(true), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(CapabilityLookupIndexTracksCreatedInstalledAndReplacedRoutes)
{
  const std::vector<GroupMemberV1> members{
    {"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
    {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}};
  const auto epochKey = std::vector<std::uint8_t>(32, 0x5a);
  const auto expectKind = [] (const ProviderGroupCoordinator& owner,
                              std::uint64_t index, const std::string& kind) {
    const auto operation = owner.findOperation(index);
    BOOST_CHECK_EQUAL(operation.operationIndex, index);
    BOOST_CHECK_EQUAL(operation.kind, kind);
  };

  std::vector<GroupOperationV1> explicitOperations;
  for (const auto index : {21U, 4U, 34U, 9U}) {
    auto operation = makeGroupOperation();
    operation.operationIndex = index;
    if (index == 34U) operation.kind = "TOKEN_FEEDBACK";
    explicitOperations.push_back(std::move(operation));
  }

  ProviderGroupCoordinator createdExplicit(makeCoordinatorOptions());
  createdExplicit.createCapability("/request/lookup-explicit", "attempt-1",
    "sha256:plan", "group-1", 9, members, explicitOperations, 64, 100, 500);
  expectKind(createdExplicit, 4, "ALL_GATHER");
  expectKind(createdExplicit, 34, "TOKEN_FEEDBACK");
  BOOST_CHECK_THROW(createdExplicit.findOperation(5), std::invalid_argument);
  BOOST_CHECK_THROW(createdExplicit.findOperation(1000), std::invalid_argument);

  ProviderGroupCoordinator installedExplicit(makeCoordinatorOptions());
  installedExplicit.installCapability(createdExplicit.capability(), epochKey, true);
  expectKind(installedExplicit, 9, "ALL_GATHER");
  expectKind(installedExplicit, 21, "ALL_GATHER");
  BOOST_CHECK_THROW(installedExplicit.findOperation(5), std::invalid_argument);

  auto sameStrideFirst = makeGroupOperation();
  sameStrideFirst.operationIndex = 3;
  auto sameStrideSecond = sameStrideFirst;
  sameStrideSecond.operationIndex = 5;
  sameStrideSecond.kind = "REDUCE_SCATTER";
  auto irregular = makeGroupOperation();
  irregular.operationIndex = 40;
  irregular.kind = "TOKEN_FEEDBACK";
  auto singleton = makeGroupOperation();
  singleton.operationIndex = 77;
  singleton.kind = "REDUCE_SCATTER";
  auto otherStride = makeGroupOperation();
  otherStride.operationIndex = 44;

  const std::vector<GroupOperationRunV1> compactRuns{
    {sameStrideFirst, 4, 8},   // 3, 11, 19, 27
    {sameStrideSecond, 2, 8},  // 5, 13
    {irregular, 1, 0},         // 40
    {singleton, 1, 0},         // 77
    {otherStride, 3, 12}};     // 44, 56, 68
  ProviderGroupCoordinator createdCompact(makeCoordinatorOptions());
  createdCompact.createCapabilityFromRuns("/request/lookup-compact", "attempt-1",
    "sha256:plan", "group-1", 9, members, compactRuns, 64, 100, 500);
  for (const std::uint64_t index : {3U, 11U, 19U, 27U})
    expectKind(createdCompact, index, "ALL_GATHER");
  for (const std::uint64_t index : {5U, 13U})
    expectKind(createdCompact, index, "REDUCE_SCATTER");
  expectKind(createdCompact, 40, "TOKEN_FEEDBACK");
  expectKind(createdCompact, 77, "REDUCE_SCATTER");
  for (const std::uint64_t index : {44U, 56U, 68U})
    expectKind(createdCompact, index, "ALL_GATHER");
  for (const std::uint64_t index : {4U, 6U, 14U, 28U, 41U, 78U})
    BOOST_CHECK_THROW(createdCompact.findOperation(index), std::invalid_argument);

  // The public raw-capability accessor keeps its original linear behavior for
  // callers that do not own a validated coordinator.
  const auto& rawCompact = createdCompact.capability();
  BOOST_CHECK_EQUAL(rawCompact.operation(13).operationIndex, 13);
  BOOST_CHECK_THROW(rawCompact.operation(4), std::invalid_argument);

  ProviderGroupCoordinator installedCompact(makeCoordinatorOptions());
  installedCompact.installCapability(createdCompact.capability(), epochKey, true);
  expectKind(installedCompact, 13, "REDUCE_SCATTER");
  expectKind(installedCompact, 68, "ALL_GATHER");
  BOOST_CHECK_THROW(installedCompact.findOperation(4), std::invalid_argument);

  ProviderGroupCoordinator replaced(makeCoordinatorOptions());
  replaced.installCapability(createdExplicit.capability(), epochKey, true);
  expectKind(replaced, 4, "ALL_GATHER");
  replaced.installCapability(createdCompact.capability(), epochKey, true);
  expectKind(replaced, 3, "ALL_GATHER");
  BOOST_CHECK_THROW(replaced.findOperation(4), std::invalid_argument);
  replaced.installCapability(createdExplicit.capability(), epochKey, true);
  expectKind(replaced, 4, "ALL_GATHER");
  BOOST_CHECK_THROW(replaced.findOperation(3), std::invalid_argument);

  createdExplicit.cancel("lookup-index-replacement");
  createdExplicit.createCapability("/request/lookup-recreated", "attempt-2",
    "sha256:plan", "group-2", 10, members, {makeGroupOperation()}, 64, 100, 500);
  expectKind(createdExplicit, 4, "ALL_GATHER");
  BOOST_CHECK_THROW(createdExplicit.findOperation(21), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(GroupMacBindsAllReadersAndProjectsOnlyLocalSalt)
{
  auto options = makeCoordinatorOptions();
  options.groupMac = true;
  options.randomBytes = [value = 0] (std::size_t n) mutable {
    return ProviderGroupBytes(n, ++value);
  };
  ProviderGroupCoordinator issuer(options);
  auto op = makeGroupOperation();
  op.consumerRanks = {"1", "2"};
  const auto full = issuer.createCapabilityFromRuns("/request/mac", "attempt-1", "plan", "g", 1,
    {{"/P0", 0, "a", "/P0/t", true}, {"/P1", 1, "b", "/P1/t", true},
     {"/P2", 2, "c", "/P2/t", true}}, {{op, 8, 4}}, 32, 100, 500);
  BOOST_REQUIRE(full.groupMac);
  BOOST_REQUIRE_EQUAL(full.wrappedEdgeSaltByProvider.size(), 3U);
  for (const auto& member : full.orderedMembers) {
    auto wire = ProviderGroupCoordinator::encodeCapability(full.projectForProvider(member.provider));
    auto local = ProviderGroupCoordinator::decodeCapability(wire);
    BOOST_REQUIRE(local.groupMac);
    BOOST_CHECK_EQUAL(local.capabilityDigest, full.capabilityDigest);
    BOOST_REQUIRE_EQUAL(local.wrappedEdgeSaltByProvider.size(), 1U);
    BOOST_CHECK_EQUAL(local.wrappedEdgeSaltByProvider.count(member.provider), 1U);
    options.localProvider = member.provider;
    options.unwrapEpochKey = [] (const std::string& provider, const ProviderGroupBytes& wrapped) {
      return ProviderGroupBytes(wrapped.begin() + provider.size() + 1, wrapped.end());
    };
    ProviderGroupCoordinator receiver(options);
    receiver.installCapability(local, {}, true);
    BOOST_CHECK(receiver.unwrapEdgeSalt(32) == ProviderGroupBytes(32, 2));
    BOOST_CHECK_THROW(receiver.unwrapEdgeSalt(33), std::invalid_argument);
    local.wrappedEdgeSaltByProvider.at(member.provider).back() ^= 1;
    BOOST_CHECK_THROW(local.validate(), std::invalid_argument);
  }
  auto bad = full;
  bad.orderedMembers.back().supportsEdgeSalt = false;
  BOOST_CHECK_THROW(bad.validate(), std::invalid_argument);
  bad = full;
  bad.wrappedEdgeSaltByProvider.clear();
  bad.wrappedEdgeSaltDigestByProvider.clear();
  BOOST_CHECK_THROW(bad.validate(), std::invalid_argument);
  bad = full;
  bad.groupMac = false;
  BOOST_CHECK_THROW(bad.validate(), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(EdgeSaltFollowsTheInstalledCapability)
{
  const std::string local = "/provider/P0";
  const auto issue = [&] (std::uint8_t value) {
    auto options = makeCoordinatorOptions();
    options.randomBytes = [value] (std::size_t size) { return ProviderGroupBytes(size, value); };
    ProviderGroupCoordinator issuer(options);
    return issuer.createCapability("/request/salt", "attempt-" + std::to_string(value),
      "sha256:plan", "pair", value,
      {{local, 0, "offer-0", "/provider/P0/NDNSF-DI", true},
       {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI", true}},
      {makeGroupOperation()}, 32, 100, 500);
  };
  const auto full = issue(1);
  const auto first = full.projectForProvider(local);
  const auto second = issue(2).projectForProvider(local);
  auto wire = ProviderGroupCoordinator::encodeCapability(first);
  const std::string marker = "GroupCapabilityV3";
  BOOST_REQUIRE_GT(wire.size(), 8 + marker.size());
  BOOST_CHECK_EQUAL(std::string(wire.begin() + 8, wire.begin() + 8 + marker.size()), marker);
  const auto decoded = ProviderGroupCoordinator::decodeCapability(wire);
  BOOST_CHECK(decoded.canonicalBytes(true) == first.canonicalBytes(true));
  wire.at(8 + marker.size() - 1) = '1';
  BOOST_CHECK_THROW(ProviderGroupCoordinator::decodeCapability(wire), std::exception);
  auto bad = first;
  bad.wrappedEdgeSaltByProvider.clear();
  BOOST_CHECK_THROW(bad.validate(), std::invalid_argument);
  bad = first;
  bad.wrappedEdgeSaltByProvider = full.wrappedEdgeSaltByProvider;
  BOOST_CHECK_THROW(bad.validate(), std::invalid_argument);
  bad = first;
  bad.orderedMembers.back().supportsEdgeSalt = false;
  BOOST_CHECK_THROW(bad.validate(), std::invalid_argument);
  bad = first;
  bad.permittedOperations.front().consumerRanks = {"0"};
  BOOST_CHECK_THROW(bad.validate(), std::invalid_argument);

  auto options = makeCoordinatorOptions();
  options.localProvider = local;
  int unwraps = 0;
  bool truncate = false;
  ProviderGroupCoordinator* cancelOnUnwrap = nullptr;
  options.unwrapEpochKey = [&] (const auto& provider, const auto& wrapped) {
    ++unwraps;
    if (cancelOnUnwrap)
      cancelOnUnwrap->cancel("cancel during unwrap");
    return ProviderGroupBytes(wrapped.begin() + provider.size() + 1, wrapped.end() - truncate);
  };
  ProviderGroupCoordinator receiver(options);
  receiver.installCapability(decoded, ProviderGroupBytes(32, 1), true);
  BOOST_REQUIRE(receiver.unwrapEdgeSalt(4) == ProviderGroupBytes(32, 1));
  BOOST_CHECK(receiver.unwrapEdgeSalt(4) == ProviderGroupBytes(32, 1));
  BOOST_CHECK_EQUAL(unwraps, 1);
  BOOST_CHECK_THROW(receiver.unwrapEdgeSalt(5), std::invalid_argument);
  receiver.installCapability(second, ProviderGroupBytes(32, 2), true);
  truncate = true;
  BOOST_CHECK_THROW(receiver.unwrapEdgeSalt(4), std::runtime_error);
  truncate = false;
  BOOST_CHECK(receiver.unwrapEdgeSalt(4) == ProviderGroupBytes(32, 2));
  receiver.cancel("cancel cached");
  BOOST_CHECK_THROW(receiver.unwrapEdgeSalt(4), std::runtime_error);
  receiver.installCapability(first, ProviderGroupBytes(32, 1), true);
  cancelOnUnwrap = &receiver;
  BOOST_CHECK_THROW(receiver.unwrapEdgeSalt(4), std::runtime_error);
  BOOST_CHECK(receiver.terminal());
}

BOOST_AUTO_TEST_CASE(TrainingDeltaRequiresItsWriterAndCoordinatorScopeKey)
{
  const GroupOperationV1 delta{1, "DELTA", {"1"}, {"0"}, "layout", 16, 4};
  const GroupOperationV1 otherDelta{2, "DELTA", {"2"}, {"0"}, "layout", 16, 4};
  const GroupOperationV1 candidate{3, "CANDIDATE", {"0"}, {"1", "2"}, "layout", 16, 4};
  ProviderGroupCoordinator issuer(makeCoordinatorOptions());
  const auto capability = issuer.createCapabilityFromRuns(
    "/request/fedavg", "attempt-1", "sha256:plan", "group-1", 1,
    {{"/P0", 0, "a", "/P0/t"}, {"/P1", 1, "b", "/P1/t"}, {"/P2", 2, "c", "/P2/t"}},
    {{delta}, {otherDelta}, {candidate}}, 32, 100, 500);
  // Every member really has the same epoch key. Only /P0 and /P1 share the
  // Selection-delivered key for the first DELTA operation.
  const ProviderGroupBytes epochKey(32, 0x5a);
  const auto optionsFor = [] (const std::string& provider) {
    auto options = makeCoordinatorOptions();
    options.localProvider = provider;
    return options;
  };
  ProviderGroupCoordinator writer(optionsFor("/P1"));
  ProviderGroupCoordinator coordinator(optionsFor("/P0"));
  ProviderGroupCoordinator peer(optionsFor("/P2"));
  ndn::Buffer key(32);
  std::fill(key.begin(), key.end(), 0x31);
  auto otherKey = key;
  otherKey.front() ^= 1;
  BOOST_CHECK_THROW(writer.installTrainingDeltaKey(1, key), std::invalid_argument);
  BOOST_CHECK_THROW(issuer.installTrainingDeltaKey(1, key), std::invalid_argument);
  writer.installCapability(capability.projectForProvider("/P1"), epochKey);
  coordinator.installCapability(capability.projectForProvider("/P0"), epochKey);
  peer.installCapability(capability.projectForProvider("/P2"), epochKey);
  const ProviderGroupBytes plaintext{'a', 'b', 'c'};
  const auto publish = [&] {
    return sealCryptoFixture(writer, delta, "1", "src", "dst", "delta", {plaintext}, 10);
  };
  BOOST_CHECK_THROW(publish(), std::runtime_error);
  BOOST_CHECK_THROW(writer.installTrainingDeltaKey(1, ndn::Buffer(31)), std::invalid_argument);
  BOOST_CHECK_THROW(peer.installTrainingDeltaKey(1, key), std::invalid_argument);
  BOOST_CHECK_THROW(coordinator.installTrainingDeltaKey(3, key), std::invalid_argument);
  BOOST_CHECK_THROW(coordinator.installTrainingDeltaKey(4, key), std::invalid_argument);
  writer.installTrainingDeltaKey(1, key);
  BOOST_CHECK_THROW(writer.installTrainingDeltaKey(1, otherKey), std::invalid_argument);
  peer.installTrainingDeltaKey(2, otherKey);
  coordinator.installTrainingDeltaKey(2, otherKey);
  const auto sealed = publish();
  const auto& segment = sealed.segments.at(0);
  const auto open = [&] (ProviderGroupCoordinator& group) {
    return group.openSegment(sealed.manifest, segment, segment.dataName);
  };
  BOOST_CHECK_THROW(open(peer), std::runtime_error);
  BOOST_CHECK_THROW(open(coordinator), std::runtime_error);
  BOOST_CHECK_THROW(peer.acceptSegment(sealed.manifest, segment, segment.dataName),
                    std::runtime_error);
  coordinator.installTrainingDeltaKey(1, key);
  BOOST_CHECK(open(coordinator) == plaintext);
  const auto accepted =
    coordinator.acceptAndOpenSegment(sealed.manifest, segment, segment.dataName);
  BOOST_CHECK(accepted.first == DataSegmentReplayWindow::Result::Accepted);
  BOOST_CHECK(accepted.second == plaintext);

  // Ordinary broadcasts still work for both readers without a per-operation key.
  const auto broadcast = sealCryptoFixture(coordinator, candidate, "0", "src", "dst",
                                           "candidate", {plaintext}, 11);
  const auto& data = broadcast.segments.at(0);
  BOOST_CHECK(peer.openSegment(broadcast.manifest, data, data.dataName) == plaintext);
  BOOST_CHECK(writer.openSegment(broadcast.manifest, data, data.dataName) == plaintext);

  // A fresh installation drops the previous scope keys. A wrong scope key
  // must fail authentication even for the designated reader with the epoch key.
  coordinator.installCapability(capability.projectForProvider("/P0"), epochKey);
  BOOST_CHECK_THROW(open(coordinator), std::runtime_error);
  coordinator.installTrainingDeltaKey(1, otherKey);
  BOOST_CHECK_THROW(open(coordinator), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(TrainingGradientKeysRestrictBothDirectionsToTheSealedPair)
{
  const std::vector<GroupOperationV1> edges{
    {0, "GRADIENT_UP", {"1"}, {"0"}, "layout", 16, 4},
    {1, "GRADIENT_GROUP", {"0"}, {"2"}, "layout", 16, 4},
    {2, "GRADIENT_DOWN", {"2"}, {"3"}, "layout", 16, 4},
    {3, "DELTA", {"3"}, {"2"}, "layout", 16, 4},
    {4, "DELTA_GROUP", {"2"}, {"0"}, "layout", 16, 4}};
  ProviderGroupCoordinator issuer(makeCoordinatorOptions());
  const auto capability = issuer.createCapability(
    "/request/pairs", "attempt-1", "sha256:plan", "group-1", 1,
    {{"/P0", 0, "a", "/P0/t"}, {"/P1", 1, "b", "/P1/t"},
     {"/P2", 2, "c", "/P2/t"}, {"/P3", 3, "d", "/P3/t"}}, edges, 32, 100, 500);
  const ProviderGroupBytes epochKey(32, 0x5a);
  const ProviderGroupBytes plaintext{'a', 'b', 'c'};
  const auto optionsFor = [] (const std::string& rank) {
    auto options = makeCoordinatorOptions();
    options.localProvider = "/P" + rank;
    return options;
  };
  for (const auto& edge : edges) {
    const auto& src = edge.producerRanks.front();
    const auto& dst = edge.consumerRanks.front();
    ProviderGroupCoordinator writer(optionsFor(src));
    writer.installCapability(capability.projectForProvider("/P" + src), epochKey);
    const auto seal = [&] {
      return sealCryptoFixture(writer, edge, src, "src", "dst", "gradient", {plaintext}, 10);
    };
    BOOST_CHECK_THROW(seal(), std::runtime_error);
    ndn::Buffer key(32);
    std::fill(key.begin(), key.end(), 0x31 + edge.operationIndex);
    writer.installTrainingEdgeKey(edge.operationIndex, key);
    const auto sealed = seal();
    const auto& segment = sealed.segments.at(0);
    for (const auto& member : capability.orderedMembers) {
      const auto rank = std::to_string(member.rank);
      if (rank == src)
        continue;
      ProviderGroupCoordinator reader(optionsFor(rank));
      reader.installCapability(capability.projectForProvider(member.provider), epochKey);
      const auto open = [&] {
        return reader.openSegment(sealed.manifest, segment, segment.dataName);
      };
      BOOST_CHECK_THROW(open(), std::runtime_error);
      if (rank == dst) {
        reader.installTrainingEdgeKey(edge.operationIndex, key);
        BOOST_CHECK(open() == plaintext);
      }
      else {
        BOOST_CHECK_THROW(reader.installTrainingEdgeKey(edge.operationIndex, key),
                          std::invalid_argument);
      }
    }
  }
}

BOOST_AUTO_TEST_CASE(TrainingDeltaKeyRejectsAmbiguousEndpointsAndGroupMac)
{
  auto options = makeCoordinatorOptions();
  options.localProvider = "/P0";
  const std::vector<GroupMemberV1> members{
    {"/P0", 0, "a", "/P0/t", true}, {"/P1", 1, "b", "/P1/t", true},
    {"/P2", 2, "c", "/P2/t", true}};
  const ndn::Buffer key(32);
  ProviderGroupCoordinator group(options);
  group.createCapability("/request/fedavg", "attempt-1", "plan", "group-1", 1, members,
    {{1, "DELTA", {"1", "2"}, {"0"}, "layout", 16, 4},
     {2, "DELTA", {"1"}, {"0", "2"}, "layout", 16, 4},
     {3, "DELTA", {"0"}, {"0"}, "layout", 16, 4},
     {4, "DELTA_GROUP", {"2"}, {"0", "1"}, "layout", 16, 4}}, 32, 100, 500);
  BOOST_CHECK_THROW(group.installTrainingDeltaKey(1, key), std::invalid_argument);
  BOOST_CHECK_THROW(group.installTrainingDeltaKey(2, key), std::invalid_argument);
  BOOST_CHECK_THROW(group.installTrainingDeltaKey(3, key), std::invalid_argument);
  BOOST_CHECK_THROW(group.installTrainingEdgeKey(4, key), std::invalid_argument);
  options.groupMac = true;
  ProviderGroupCoordinator macGroup(options);
  macGroup.createCapability("/request/fedavg", "attempt-2", "plan", "group-2", 2, members,
    {{1, "DELTA", {"1"}, {"0"}, "layout", 16, 4}}, 32, 100, 500);
  BOOST_CHECK_THROW(macGroup.installTrainingDeltaKey(1, key), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(CoordinatorSealsAndVerifiesBoundedOperation)
{
  auto options = makeCoordinatorOptions();
  ProviderGroupCoordinator producer(options);
  const auto capability = producer.createCapability(
    "/request/one", "attempt-1", "sha256:plan", "group-1", 9,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
    {makeGroupOperation()}, 32, 100, 500);
  BOOST_CHECK_EQUAL(capability.wrappedEpochKeyByProvider.size(), 2);
  BOOST_CHECK(!capability.capabilityDigest.empty());
  BOOST_CHECK(!capability.sealerSignature.empty());

  auto consumerOptions = makeCoordinatorOptions();
  ProviderGroupCoordinator consumer(consumerOptions);
  BOOST_CHECK_THROW(consumer.installCapability(capability, makeKey(), false),
                    std::runtime_error);
  // The deterministic test CSPRNG creates a known producer key. Install the
  // same key in the receiver to model successful Provider certificate unwrap.
  consumer.installCapability(capability, std::vector<uint8_t>(32, 0x5a), true);

  const auto sealed = sealCryptoFixture(producer,
    makeGroupOperation(), "0", "src-layout", "dst-layout", "tensor-digest",
    {{'a', 'b', 'c'}, {'d', 'e'}}, 1000);
  BOOST_REQUIRE_EQUAL(sealed.segments.size(), 2);
  BOOST_CHECK_EQUAL(sealed.manifest.segmentCount, 2);
  BOOST_CHECK(!sealed.manifest.producerSignature.empty());
  BOOST_CHECK_EQUAL(sealed.segments[0].nonce.size(), 12);
  BOOST_CHECK(sealed.segments[0].nonce != sealed.segments[1].nonce);
  // Frozen pre-extension V1 fixture.
  const auto compact = ProviderGroupCoordinator::encodeSegmentsCompact(sealed);
  BOOST_REQUIRE_EQUAL(compact.size(), 2U);
  BOOST_CHECK_EQUAL(sha256TensorBytes(compact[0]),
    "sha256:3348108b4c621a33c5e54ae446e19672f8ec04ebfcf9796154f429b5d4042677");
  BOOST_CHECK_EQUAL(sha256TensorBytes(compact[1]),
    "sha256:c172963ed18975d69f9e3146228b19666d8e7288a6688fc820d402ee93a5530f");
  const auto expectedName = ndn::Name("/provider/P0/NDNSF-DI/crypto-fixture")
    .append(capability.capabilityDigest).append("1000").append("tensor-digest").appendSegment(0);
  BOOST_CHECK(ndn::Name(sealed.segments[0].dataName) == expectedName);

  auto obsoleteWire = compact[0];
  constexpr std::string_view compactMarker = "NDNSF_DATA_V1_SEGMENT_BUNDLE_COMPACT";
  constexpr std::string_view cleartextSuffix = "_CLEARTEXT";
  constexpr std::size_t headerBytes = sizeof(std::uint64_t);
  BOOST_REQUIRE_GE(obsoleteWire.size(), headerBytes + compactMarker.size());
  BOOST_REQUIRE_EQUAL(obsoleteWire[headerBytes - 1], compactMarker.size());
  obsoleteWire[headerBytes - 1] += cleartextSuffix.size();
  obsoleteWire.insert(obsoleteWire.begin() + headerBytes + compactMarker.size(),
                      cleartextSuffix.begin(), cleartextSuffix.end());
  BOOST_CHECK_EXCEPTION(
    ProviderGroupCoordinator::decodeSegment(obsoleteWire, sealed.segments[0].dataName),
    std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string_view(error.what()) == "invalid NDNSF_DATA_V1 segment bundle marker";
    });

  BOOST_CHECK(consumer.acceptSegment(sealed.manifest, sealed.segments[1], sealed.segments[1].dataName) ==
              DataSegmentReplayWindow::Result::Accepted);
  BOOST_CHECK(consumer.acceptSegment(sealed.manifest, sealed.segments[0], sealed.segments[0].dataName) ==
              DataSegmentReplayWindow::Result::Accepted);
  BOOST_CHECK(consumer.acceptSegment(sealed.manifest, sealed.segments[0], sealed.segments[0].dataName) ==
              DataSegmentReplayWindow::Result::Duplicate);
  BOOST_CHECK(sealed.segments[0].dataName.find("//") == std::string::npos);
}

BOOST_AUTO_TEST_CASE(ExplicitMemberReferencesRejectMissingForeignAndRankAliasesBeforeAdmission)
{
  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  const auto operation = makeGroupOperation();
  const auto capability = producer.createCapability(
    "/request/exact-owner", "attempt-1", "sha256:plan", "group-1", 9,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/transport"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/transport"}},
    {operation}, 32, 100, 500);
  const std::vector<ProviderGroupBytes> plaintext{{'x'}};
  const std::vector<std::string> names{"/provider/P0/crypto-fixture/seg=0"};
  BOOST_CHECK_THROW(producer.sealOperation(operation, "0", "src", "dst", "tensor", plaintext, 100),
                    std::invalid_argument);
  BOOST_CHECK_THROW(producer.sealOperation(operation, "0", "src", "dst", "tensor", plaintext, 100,
                    {"/foreign/crypto-fixture/seg=0"}), std::invalid_argument);
  BOOST_CHECK_THROW(producer.sealOperation(operation, "/provider/P0", "src", "dst", "tensor", plaintext, 100,
                    names), std::invalid_argument);
  const auto alias = ndn::Name(names.front()).toUri(ndn::name::UriFormat::CANONICAL);
  BOOST_CHECK_NE(alias, names.front());
  BOOST_CHECK_EXCEPTION(producer.sealOperation(operation, "0", "src", "dst", "tensor",
                    {{'x'}, {'y'}}, 100, {names.front(), alias}), std::invalid_argument,
    [](const auto& error) {
      return std::string(error.what()).find("repeat a segment") != std::string::npos;
    });
  const std::vector<ndn::Name> typedNames{
    ndn::Name("/provider/P0/crypto-fixture/seg=0"),
    ndn::Name("/provider/P0/crypto-fixture/seg=1")};
  const std::vector<std::string> typedUris{
    typedNames[0].toUri(ndn::name::UriFormat::CANONICAL),
    typedNames[1].toUri(ndn::name::UriFormat::CANONICAL)};
  const std::vector<ProviderGroupBytes> typedSegments{{'x'}, {'y'}};
  const auto typed = producer.sealOperationWithNames(operation, "0", "src", "dst", "tensor",
                                                     typedSegments, 100, typedNames);
  const auto stringNamed = producer.sealOperation(operation, "0", "src", "dst", "tensor",
                                                  typedSegments, 100, typedUris);
  BOOST_CHECK(ProviderGroupCoordinator::encodeSegmentsCompact(typed) ==
              ProviderGroupCoordinator::encodeSegmentsCompact(stringNamed));
  BOOST_REQUIRE_EQUAL(typed.segments.size(), typedNames.size());
  for (std::size_t index = 0; index < typedNames.size(); ++index) {
    BOOST_CHECK_EQUAL(typed.segments[index].dataName, typedUris[index]);
    BOOST_CHECK_EQUAL(stringNamed.segments[index].dataName, typedUris[index]);
  }
  const std::vector<ndn::Name> foreignTyped{ndn::Name("/foreign/crypto-fixture/seg=0")};
  BOOST_CHECK_THROW(producer.sealOperationWithNames(operation, "0", "src", "dst", "tensor",
                                                    plaintext, 100, foreignTyped),
                    std::invalid_argument);
  const std::vector<ndn::Name> duplicateTyped{typedNames.front(), ndn::Name(typedUris.front())};
  BOOST_CHECK_THROW(producer.sealOperationWithNames(operation, "0", "src", "dst", "tensor",
                                                    typedSegments, 100, duplicateTyped),
                    std::invalid_argument);
  const std::vector<ndn::Name> ownPrefixOnly{ndn::Name("/provider/P0")};
  BOOST_CHECK_THROW(producer.sealOperationWithNames(operation, "0", "src", "dst", "tensor",
                                                    plaintext, 100, ownPrefixOnly),
                    std::invalid_argument);
  ndn::Name oversized("/provider/P0");
  const std::vector<std::uint8_t> oversizedComponent(1024, 'a');
  oversized.append(ndn::name::Component(ndn::tlv::GenericNameComponent,
                                        oversizedComponent.begin(),
                                        oversizedComponent.end()));
  BOOST_CHECK_GT(oversized.wireEncode().size(), 1024U);
  const std::vector<ndn::Name> oversizedTyped{oversized};
  BOOST_CHECK_THROW(producer.sealOperationWithNames(operation, "0", "src", "dst", "tensor",
                                                    plaintext, 100, oversizedTyped),
                    std::invalid_argument);
  BOOST_CHECK_THROW(ProviderGroupCoordinator::makeDataName(capability, CollectiveOperationManifestV1{}, 0),
                    std::invalid_argument);
  const auto sealed = producer.sealOperation(operation, "0", "src", "dst", "tensor", plaintext, 100, names);
  ProviderGroupCoordinator consumer(makeCoordinatorOptions());
  consumer.installCapability(capability, std::vector<std::uint8_t>(32, 0x5a), true);
  BOOST_CHECK_THROW(consumer.openSegment(sealed.manifest, sealed.segments.front()), std::invalid_argument);
  BOOST_CHECK_THROW(consumer.acceptSegment(sealed.manifest, sealed.segments.front()), std::invalid_argument);
  BOOST_CHECK_THROW(consumer.acceptAndOpenSegment(sealed.manifest, sealed.segments.front(),
                    "/foreign/crypto-fixture/seg=0"), std::invalid_argument);
  BOOST_CHECK(!consumer.terminal());
  BOOST_CHECK(consumer.acceptSegment(sealed.manifest, sealed.segments.front(), names.front()) ==
              DataSegmentReplayWindow::Result::Accepted);
  BOOST_CHECK(consumer.acceptSegment(sealed.manifest, sealed.segments.front(), alias) ==
              DataSegmentReplayWindow::Result::Duplicate);
}

BOOST_AUTO_TEST_CASE(SerialExpertInputsRetainOnlyTheCurrentOperation)
{
  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  auto dispatch = makeGroupOperation();
  dispatch.operationIndex = 0;
  dispatch.kind = "EXPERT_DISPATCH";
  auto response = dispatch;
  response.operationIndex = 1;
  response.kind = "EXPERT_RETURN";
  response.producerRanks = {"1"};
  response.consumerRanks = {"0"};
  const auto capability = producer.createCapabilityFromRuns(
    "/request/serial", "attempt-1", "sha256:plan", "group-1", 9,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
    {{dispatch, 2, 2}, {response, 2, 2}}, 32, 100, 500);
  ProviderGroupCoordinator consumer(makeCoordinatorOptions());
  const ProviderGroupBytes key(32, 0x5a);
  consumer.installCapability(capability, key, true);
  consumer.enableSerialExpertInputs(false);
  const auto seal = [&](std::uint64_t index, const std::string& tensor) {
    return sealCryptoFixture(producer, capability.operation(index), "0", "src", "dst",
                             tensor, {{0, 1, 0}, {3, 0}}, 1000 + index);
  };
  const auto first = seal(0, "first");
  const auto conflict = seal(0, "conflict");
  const auto next = seal(2, "next");
  const auto accept = [&](const auto& sealed, std::size_t index) {
    const auto& segment = sealed.segments.at(index);
    return consumer.acceptSegment(sealed.manifest, segment, segment.dataName);
  };
  using Result = DataSegmentReplayWindow::Result;
  BOOST_CHECK_THROW(consumer.enableSerialExpertInputs(false), std::logic_error);
  BOOST_CHECK_THROW(accept(next, 0), std::runtime_error);
  BOOST_CHECK(accept(first, 1) == Result::Accepted);
  BOOST_CHECK(accept(first, 1) == Result::Duplicate);
  BOOST_CHECK_THROW(consumer.retireSerialExpertInput(0), std::logic_error);
  BOOST_CHECK_THROW(accept(conflict, 0), std::runtime_error);
  auto damaged = first;
  damaged.segments[0].ciphertext.front() ^= 1;
  BOOST_CHECK_THROW(accept(damaged, 0), std::runtime_error);
  BOOST_CHECK(accept(first, 0) == Result::Accepted);
  BOOST_CHECK_THROW(consumer.retireSerialExpertInput(2), std::logic_error);
  consumer.retireSerialExpertInput(0);
  BOOST_CHECK_THROW(accept(first, 0), std::runtime_error);
  BOOST_CHECK_THROW(consumer.retireSerialExpertInput(0), std::logic_error);
  BOOST_CHECK(accept(next, 0) == Result::Accepted);
  BOOST_CHECK_THROW(accept(first, 1), std::runtime_error);
  BOOST_CHECK(accept(next, 1) == Result::Accepted);
  consumer.retireSerialExpertInput(2);
  consumer.cancel("complete");
  BOOST_CHECK_THROW(accept(next, 1), std::runtime_error);

  // A new installation has independent replay state and no serial restriction.
  consumer.installCapability(capability, key, true);
  BOOST_CHECK(accept(next, 0) == Result::Accepted);
  BOOST_CHECK(accept(first, 0) == Result::Accepted);
  BOOST_CHECK(accept(next, 0) == Result::Duplicate);
}

BOOST_AUTO_TEST_CASE(TensorSegmentWireMatchesTypedAppend)
{
  std::vector<ndn::Name> prefixes{
    ndn::Name(),
    ndn::Name("/provider/P0/%2F%25%00/8=%00%FF/50=%01%02/DATA")};
  for (const std::size_t length : {240U, 241U, 242U, 243U})
    prefixes.push_back(ndn::Name().append(std::string(length, 'x')));
  const std::vector<std::uint64_t> indices{
    0, 255, 256, 65535, 65536, UINT64_MAX};

  for (const auto& original : prefixes) {
    for (const bool encodeFirst : {false, true}) {
      auto prefix = original;
      if (encodeFirst)
        prefix.wireEncode();
      const bool encoded = prefix.hasWire();
      const ProjectedTensorName projection{ndn::Name(prefix)};
      for (const auto index : indices) {
        const auto expected = ndn::Name(prefix).append("DATA").appendSegment(index);
        const auto actual = makeTensorSegmentDataName(prefix, index);
        BOOST_CHECK(actual == expected);
        const auto& a = actual.wireEncode();
        const auto& b = expected.wireEncode();
        BOOST_CHECK_EQUAL_COLLECTIONS(a.begin(), a.end(), b.begin(), b.end());
        BOOST_CHECK_EQUAL(projection.segmentWireSize(index), b.size());
      }
      BOOST_CHECK_EQUAL(prefix.hasWire(), encoded);
      BOOST_CHECK(prefix == original);
    }
  }

  // A long-form type or length decodes successfully. Appending a component
  // must still produce the same canonical wire as a typed append.
  const std::uint8_t longType[] = {7, 5, 253, 0, 8, 1, 'a'};
  const std::uint8_t longLength[] = {7, 5, 8, 253, 0, 1, 'a'};
  for (const auto& wire : {ndn::span<const std::uint8_t>(longType, sizeof(longType)),
                           ndn::span<const std::uint8_t>(longLength, sizeof(longLength))}) {
    const ndn::Name prefix{ndn::Block(wire)};
    const auto expected = ndn::Name("/a/DATA").appendSegment(0);
    const auto actual = makeTensorSegmentDataName(prefix, 0);
    const auto& a = actual.wireEncode();
    const auto& b = expected.wireEncode();
    BOOST_CHECK_EQUAL_COLLECTIONS(a.begin(), a.end(), b.begin(), b.end());
  }

  // Subtract the two TLV headers (4 each), DATA (6) and segment zero (3).
  constexpr auto limit = ndn_service_framework::MAX_NAMING_WIRE_BYTES;
  ndn::Name exactPrefix;
  ndn::Name overPrefix;
  exactPrefix.append(std::string(limit - 17, 'x'));
  overPrefix.append(std::string(limit - 16, 'x'));
  exactPrefix.wireEncode();
  overPrefix.wireEncode();
  const auto expectedExact = ndn::Name(exactPrefix).append("DATA").appendSegment(0);
  const auto exactName = makeTensorSegmentDataName(exactPrefix, 0);
  BOOST_CHECK(exactName == expectedExact);
  BOOST_CHECK(exactName.wireEncode() == expectedExact.wireEncode());
  BOOST_CHECK_EQUAL(exactName.wireEncode().size(), limit);
  BOOST_CHECK_THROW(makeTensorSegmentDataName(overPrefix, 0), std::length_error);
  BOOST_CHECK_THROW(ProjectedTensorName(overPrefix).segmentWireSize(0), std::length_error);
}

BOOST_AUTO_TEST_CASE(BatchedExactNamesMatchIndependentCanonicalUris)
{
  using ExactName = ProviderGroupCoordinator::ExactSegmentName;
  constexpr auto format = ndn::name::UriFormat::CANONICAL;
  const ndn::Name prefix("/provider/P0/%2F%25%00/..../DATA");
  const ExactName first(ndn::Name(prefix).append("%/"));
  for (const auto& name : std::vector<ndn::Name>{
         ndn::Name(prefix).appendSegment(0), ndn::Name(prefix).appendSegment(255),
         ndn::Name(prefix).appendSegment(256), ndn::Name(prefix).append("..."),
         ndn::Name(prefix).append("/%"), prefix, ndn::Name(), ndn::Name("/single")}) {
    const ExactName member(name, &first);
    BOOST_CHECK_EQUAL(member.name(), name);
    BOOST_CHECK_EQUAL(member.uri(), name.toUri(format));
  }

  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  const auto operation = makeGroupOperation();
  const auto capability = producer.createCapability(
    "/request/batch-names", "attempt-1", "sha256:plan", "group-1", 9,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
    {operation}, 32, 100, 500);
  // The third name differs from the first only in one component's type.
  std::vector<ndn::Name> names{
    ndn::Name("/provider/P0/8=%00/DATA/seg=0"), ndn::Name("/provider/P0/8=%00/DATA/seg=1"),
    ndn::Name("/provider/P0/50=%00/DATA/seg=0")};
  const std::vector<ProviderGroupBytes> plaintext{{'a'}, {'b'}, {'c'}};
  const auto seal = [&] {
    return producer.sealOperationWithNames(operation, "0", "src", "dst", "tensor",
                                            plaintext, 1000, names);
  };
  const auto sealed = seal();
  BOOST_REQUIRE_EQUAL(sealed.segments.size(), names.size());
  ProviderGroupCoordinator consumer(makeCoordinatorOptions());
  consumer.installCapability(capability, std::vector<uint8_t>(32, 0x5a), true);
  const auto operationKey = ProviderGroupCoordinator::deriveOperationKey(
    ProviderGroupBytes(32, 0x5a), capability, sealed.manifest);
  const ExactName initial(names.front());
  for (std::size_t i = 0; i < names.size(); ++i) {
    const auto uri = names[i].toUri(format);
    const auto expectedNonce =
      ProviderGroupCoordinator::deriveNonce(capability, sealed.manifest, uri, i);
    const auto reference = NdnsfCollectiveControl::sealWithNonce(
      sealed.segments[i].descriptor, uri, operationKey, expectedNonce, plaintext[i]);
    BOOST_CHECK(reference.wireEncode() == sealed.segments[i].wireEncode());
    BOOST_CHECK_EQUAL(sealed.segments[i].descriptor.segmentNo, i);
    BOOST_CHECK_EQUAL(sealed.segments[i].dataName, uri);
    BOOST_CHECK_EQUAL(ExactName(names[i], &initial).uri(), uri);
    BOOST_CHECK(consumer.openSegment(sealed.manifest, sealed.segments[i], uri) == plaintext[i]);
  }
  names.back() = names.front();
  BOOST_CHECK_THROW(seal(), std::invalid_argument);
  names.back() = ndn::Name("/provider/P1/8=%00/DATA/seg=2");
  BOOST_CHECK_THROW(seal(), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(TypedExactNameAdmissionSharesReplayAndRejectsForeignMember)
{
  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  const auto operation = makeGroupOperation();
  const auto capability = producer.createCapability(
    "/request/typed-exact", "attempt-1", "sha256:plan", "group-1", 9,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
    {operation}, 32, 100, 500);
  const std::vector<std::string> aliases{
    "/provider/P0/crypto-fixture/seg=0",
    "/provider/P0/crypto-fixture/seg=1"};
  const auto sealed = sealCryptoFixture(producer, operation, "0", "src", "dst",
    "tensor-typed", {{'a', 'b', 'c'}, {'d', 'e'}}, 1000, aliases);
  BOOST_REQUIRE_EQUAL(sealed.segments.size(), 2U);
  BOOST_CHECK_NE(aliases[0], sealed.segments[0].dataName);
  BOOST_CHECK_NE(aliases[1], sealed.segments[1].dataName);

  ProviderGroupCoordinator consumer(makeCoordinatorOptions());
  consumer.installCapability(capability, std::vector<std::uint8_t>(32, 0x5a), true);

  ndn::Name callerName(sealed.segments[0].dataName);
  ProviderGroupCoordinator::ExactSegmentName owned(callerName);
  callerName.append("caller-mutation");
  BOOST_CHECK_NE(owned.name(), callerName);
  BOOST_CHECK_EQUAL(owned.uri(), sealed.segments[0].dataName);

  auto opened = consumer.acceptAndOpenSegmentWithName(
    sealed.manifest, sealed.segments[0], owned);
  BOOST_CHECK(opened.first == DataSegmentReplayWindow::Result::Accepted);
  BOOST_CHECK(opened.second == ProviderGroupBytes({'a', 'b', 'c'}));
  opened = consumer.acceptAndOpenSegmentWithName(
    sealed.manifest, sealed.segments[0], owned);
  BOOST_CHECK(opened.first == DataSegmentReplayWindow::Result::Duplicate);
  BOOST_CHECK(opened.second == ProviderGroupBytes({'a', 'b', 'c'}));
  BOOST_CHECK(consumer.acceptAndOpenSegment(
    sealed.manifest, sealed.segments[0], aliases[0]).first ==
    DataSegmentReplayWindow::Result::Duplicate);
  BOOST_CHECK(consumer.acceptAndOpenSegmentWithName(
    sealed.manifest, sealed.segments[0],
    ProviderGroupCoordinator::ExactSegmentName(ndn::Name(aliases[0]))).first ==
    DataSegmentReplayWindow::Result::Duplicate);

  // A nonempty name outside the complete admitted Producer, and a name under a
  // different admitted Producer, both fail before replay state is consumed.
  const ProviderGroupCoordinator::ExactSegmentName segmentOne(
    ndn::Name(sealed.segments[1].dataName));
  const ProviderGroupCoordinator::ExactSegmentName empty{ndn::Name()};
  BOOST_CHECK_THROW(consumer.acceptAndOpenSegmentWithName(
    sealed.manifest, sealed.segments[1], empty), std::invalid_argument);
  const ProviderGroupCoordinator::ExactSegmentName foreign(
    ndn::Name("/foreign/crypto-fixture/seg=1"));
  BOOST_CHECK_THROW(consumer.acceptAndOpenSegmentWithName(
    sealed.manifest, sealed.segments[1], foreign), std::invalid_argument);
  const ProviderGroupCoordinator::ExactSegmentName otherProducer(
    ndn::Name("/provider/P1/crypto-fixture/seg=1"));
  BOOST_CHECK_THROW(consumer.acceptAndOpenSegmentWithName(
    sealed.manifest, sealed.segments[1], otherProducer), std::invalid_argument);
  auto mismatched = sealed.manifest;
  mismatched.producerRank = "1";
  BOOST_CHECK_THROW(consumer.acceptAndOpenSegmentWithName(
    mismatched, sealed.segments[1], segmentOne), std::invalid_argument);
  // A valid same-Producer name for a different segment is not the independent
  // expected name once the segment's own binding is checked.
  BOOST_CHECK_THROW(consumer.acceptAndOpenSegmentWithName(
    sealed.manifest, sealed.segments[1], owned), std::runtime_error);

  // Rejected typed references left the replay window untouched.
  BOOST_CHECK(consumer.acceptAndOpenSegmentWithName(
    sealed.manifest, sealed.segments[1], segmentOne).first ==
    DataSegmentReplayWindow::Result::Accepted);
  BOOST_CHECK(consumer.acceptSegment(
    sealed.manifest, sealed.segments[1], aliases[1]) ==
    DataSegmentReplayWindow::Result::Duplicate);
}

BOOST_AUTO_TEST_CASE(PreparedMemberBindingsResolveTypedNameAndExactRank)
{
  auto operation = makeGroupOperation();
  operation.producerRanks = {"0"};
  operation.consumerRanks = {"5"};
  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  const auto capability = producer.createCapability(
    "/request/member-bindings", "attempt-1", "sha256:plan", "group-1", 9,
    {{"/provider/%50%30", 0, "offer-0", "/provider/alice/NDNSF-DI"},
     {"/provider/P0", 5, "offer-5", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 7, "offer-7", "/provider/P1/NDNSF-DI"}},
    {operation}, 32, 100, 500);

  const auto first = producer.findMemberBinding(std::string_view("0"));
  BOOST_REQUIRE(first.has_value());
  // The signed original spelling is retained while the prepared Name is typed.
  BOOST_CHECK_EQUAL(first->member.provider, "/provider/%50%30");
  BOOST_CHECK(first->name == ndn::Name("/provider/P0"));
  BOOST_CHECK_EQUAL(std::string(first->rank), "0");

  // ndn::Name equality preserves URI aliases and keeps the first match among
  // members whose spellings prepare to the same typed Name.
  const auto aliased = producer.findMemberBindingByProviderUri("/provider/%50%30");
  BOOST_REQUIRE(aliased.has_value());
  BOOST_CHECK_EQUAL(std::string(aliased->rank), "0");
  const auto canonical = producer.findMemberBindingByProviderUri("/provider/P0");
  BOOST_REQUIRE(canonical.has_value());
  BOOST_CHECK_EQUAL(std::string(canonical->rank), "0");
  BOOST_CHECK_EQUAL(canonical->member.provider, "/provider/%50%30");

  const auto alternate = producer.findMemberBindingByProviderUri("ndn:/provider/%50%30");
  BOOST_REQUIRE(alternate.has_value());
  BOOST_CHECK_EQUAL(alternate->rank, "0");

  // Rank lookup uses the prepared canonical decimal string, never an alias.
  const auto second = producer.findMemberBinding(std::string_view("5"));
  BOOST_REQUIRE(second.has_value());
  BOOST_CHECK_EQUAL(second->member.provider, "/provider/P0");
  BOOST_CHECK_EQUAL(std::string(second->rank), "5");
  BOOST_CHECK(!producer.findMemberBinding(std::string_view("05")).has_value());
  BOOST_CHECK(!producer.findMemberBinding(std::string_view("00")).has_value());
  BOOST_CHECK(!producer.findMemberBinding(std::string_view("007")).has_value());
  BOOST_CHECK(!producer.findMemberBinding(std::string_view("9")).has_value());
  BOOST_CHECK(!producer.findMemberBindingByProviderUri("/provider/P2").has_value());
  BOOST_CHECK(!producer.findMemberBindingByProviderUri("").has_value());

  // Installing over an active capability replaces the prepared binding owner.
  ProviderGroupCoordinator installed(makeCoordinatorOptions());
  BOOST_CHECK(!installed.findMemberBindingByProviderUri("/provider/P1"));
  BOOST_CHECK(!installed.findMemberBinding("0"));
  installed.installCapability(capability, std::vector<std::uint8_t>(32, 0x5a), true);
  const auto installedMember = installed.findMemberBindingByProviderUri("/provider/P1");
  BOOST_REQUIRE(installedMember.has_value());
  BOOST_CHECK_EQUAL(installedMember->rank, "7");

  auto replacementOperation = makeGroupOperation();
  replacementOperation.producerRanks = {"3"};
  replacementOperation.consumerRanks = {"4"};
  ProviderGroupCoordinator replacementOwner(makeCoordinatorOptions());
  const auto replacement = replacementOwner.createCapability(
    "/request/member-bindings-replaced", "attempt-1", "sha256:plan", "group-2", 10,
    {{"/provider/P2", 3, "offer-3", "/provider/P2/NDNSF-DI"},
     {"/provider/P3", 4, "offer-4", "/provider/P3/NDNSF-DI"}},
    {replacementOperation}, 32, 100, 500);
  installed.installCapability(replacement, std::vector<std::uint8_t>(32, 0x5a), true);
  BOOST_CHECK(!installed.findMemberBinding(std::string_view("0")).has_value());
  BOOST_CHECK(!installed.findMemberBindingByProviderUri("/provider/P0").has_value());
  const auto rebound = installed.findMemberBindingByProviderUri("/provider/P3");
  BOOST_REQUIRE(rebound.has_value());
  BOOST_CHECK_EQUAL(rebound->member.provider, "/provider/P3");
  BOOST_CHECK_EQUAL(std::string(rebound->rank), "4");
  BOOST_CHECK_EQUAL(rebound->member.endpointPrefix, "/provider/P3/NDNSF-DI");
  BOOST_CHECK(!installed.findMemberBinding(std::string_view("04")).has_value());

  ProviderGroupCoordinator malformed(makeCoordinatorOptions());
  malformed.createCapability(
    "/request/member-bindings-malformed", "attempt-1", "sha256:plan", "group-3", 11,
    {{"/provider/.", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P5", 5, "offer-5", "/provider/P5/NDNSF-DI"}},
    {operation}, 32, 100, 500);
  BOOST_REQUIRE(malformed.findMemberBinding("5"));
  BOOST_CHECK_THROW(malformed.findMemberBinding("0"), ndn::tlv::Error);
  BOOST_CHECK_THROW(malformed.findMemberBindingByProviderUri("/provider/P5"), ndn::tlv::Error);
}

BOOST_AUTO_TEST_CASE(CapabilityProjectionDisclosesOnlyLocalWrappedKey)
{
  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  const auto capability = producer.createCapability(
    "/request/projected", "attempt-1", "sha256:plan", "group-1", 9,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
    {makeGroupOperation()}, 32, 100, 500);

  const auto p0 = capability.projectForProvider("/provider/P0");
  const auto p1 = capability.projectForProvider("/provider/P1");
  BOOST_REQUIRE_EQUAL(p0.wrappedEpochKeyByProvider.size(), 1U);
  BOOST_REQUIRE_EQUAL(p1.wrappedEpochKeyByProvider.size(), 1U);
  BOOST_CHECK(p0.wrappedEpochKeyByProvider.count("/provider/P0") == 1U);
  BOOST_CHECK(p1.wrappedEpochKeyByProvider.count("/provider/P1") == 1U);
  BOOST_CHECK(p0.wrappedEpochKeyDigestByProvider ==
              p1.wrappedEpochKeyDigestByProvider);
  BOOST_CHECK_EQUAL(p0.capabilityDigest, p1.capabilityDigest);
  BOOST_CHECK_EQUAL_COLLECTIONS(
    p0.sealerSignature.begin(), p0.sealerSignature.end(),
    p1.sealerSignature.begin(), p1.sealerSignature.end());
  const auto p0Canonical = p0.canonicalBytes(true);
  const auto p1Canonical = p1.canonicalBytes(true);
  BOOST_CHECK_EQUAL_COLLECTIONS(
    p0Canonical.begin(), p0Canonical.end(),
    p1Canonical.begin(), p1Canonical.end());

  const auto decoded = ProviderGroupCoordinator::decodeCapability(
    ProviderGroupCoordinator::encodeCapability(p0));
  BOOST_CHECK(decoded.wrappedEpochKeyByProvider.count("/provider/P0") == 1U);
  BOOST_CHECK(decoded.wrappedEpochKeyByProvider.count("/provider/P1") == 0U);
  BOOST_CHECK(decoded.wrappedEpochKeyDigestByProvider ==
              capability.wrappedEpochKeyDigestByProvider);
}

BOOST_AUTO_TEST_CASE(CompactExpertReturnPreservesOperationKeyTranscript)
{
  GroupCapabilityV1 capability;
  capability.capabilityDigest.assign(64, 'a');
  capability.epoch = 0x0102030405060708ULL;
  CollectiveOperationManifestV1 manifest;
  manifest.externalSegmentDigests = true;
  manifest.transportManifestDigest.assign(64, 'b');
  manifest.operationIndex = 513;
  manifest.operationKind = "EXPERT_RETURN";
  manifest.producerRank = "2";
  manifest.sourceLayoutDigest = "src";
  manifest.targetLayoutDigest = "dst";
  manifest.tensorDigest = "tensor";
  // Independent HKDF-SHA256 vector with big-endian 64-bit lengths and integers.
  const ProviderGroupBytes expected{
    0xcf, 0x40, 0x56, 0x44, 0x04, 0xe8, 0xa6, 0x8d, 0xfa, 0x28, 0x9e, 0x2d, 0x5e, 0x2c, 0x26, 0x3e,
    0x22, 0xf6, 0x50, 0x83, 0x2e, 0x91, 0xea, 0x22, 0xb9, 0x3c, 0x85, 0x67, 0xf3, 0xfd, 0x1d, 0x3d
  };
  const auto actual = ProviderGroupCoordinator::deriveOperationKey(
    ProviderGroupBytes(32, 0x5a), capability, manifest);
  BOOST_CHECK(actual == expected);
  // Independent SHA-256 vector: the first 12 bytes of the nonce digest.
  const ProviderGroupBytes expectedNonce{
    0x2d, 0xd5, 0x84, 0x18, 0x80, 0xe3, 0x73, 0xf6, 0x10, 0xe0, 0x2f, 0x5e
  };
  BOOST_CHECK(ProviderGroupCoordinator::deriveNonce(
    capability, manifest, "/provider/P2/return/seg=257", 257) == expectedNonce);
}

BOOST_AUTO_TEST_CASE(OperationKeyAndNonceBindExactTensorAndDataName)
{
  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  const auto capability = producer.createCapability(
    "/request/crypto-domain", "attempt-1", "sha256:plan", "group-1", 9,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
    {makeGroupOperation()}, 32, 100, 500);
  const auto first = sealCryptoFixture(producer,
    makeGroupOperation(), "0", "src", "dst", "tensor-a",
    {{'a', 'b'}}, 1000, {"/provider/P0/tensor-a/seg=0"});
  const auto second = sealCryptoFixture(producer,
    makeGroupOperation(), "0", "src", "dst", "tensor-b",
    {{'c', 'd'}}, 1001, {"/provider/P0/tensor-b/seg=0"});
  const auto epochKey = std::vector<std::uint8_t>(32, 0x5a);

  BOOST_CHECK(
    ProviderGroupCoordinator::deriveOperationKey(
      epochKey, capability, first.manifest) !=
    ProviderGroupCoordinator::deriveOperationKey(
      epochKey, capability, second.manifest));
  BOOST_CHECK(
    ProviderGroupCoordinator::deriveNonce(
      capability, first.manifest, first.segments[0].dataName, 0) !=
    ProviderGroupCoordinator::deriveNonce(
      capability, second.manifest, second.segments[0].dataName, 0));
  BOOST_CHECK(
    ProviderGroupCoordinator::deriveNonce(
      capability, first.manifest, "/provider/P0/other-name/seg=0", 0) !=
    ProviderGroupCoordinator::deriveNonce(
      capability, first.manifest, first.segments[0].dataName, 0));
}

BOOST_AUTO_TEST_CASE(UndeclaredProducerRankNeverProducesTensorData)
{
  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  producer.createCapability(
    "/request/wrong-rank", "attempt-1", "sha256:plan", "group-1", 9,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
    {makeGroupOperation()}, 32, 100, 500);

  BOOST_CHECK_THROW(
    sealCryptoFixture(producer,
      makeGroupOperation(), "1", "src", "dst", "tensor-a",
      {{'a', 'b'}}, 1000),
    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(CoordinatorBindsPlanDeclaredExactNamesAndManifestAuthenticator)
{
  auto options = makeCoordinatorOptions();
  ProviderGroupCoordinator producer(options);
  const auto capability = producer.createCapability(
    "/request/one", "attempt-1", "sha256:plan", "group-1", 9,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
    {makeGroupOperation()}, 32, 100, 500);
  const std::vector<std::string> names{
    "/provider/P0/NDNSF-DI/TENSOR/v1/object/SEG/seg=0",
    "/provider/P0/NDNSF-DI/TENSOR/v1/object/SEG/seg=1",
  };
  const auto sealed = sealCryptoFixture(producer,
    makeGroupOperation(), "0", "src-layout", "dst-layout", "tensor-digest",
    {{'a', 'b', 'c'}, {'d', 'e'}}, 1000, names);
  BOOST_REQUIRE_EQUAL(sealed.segments.size(), names.size());
  BOOST_CHECK(ndn::Name(sealed.segments[0].dataName) == ndn::Name(names[0]));
  BOOST_CHECK(ndn::Name(sealed.segments[1].dataName) == ndn::Name(names[1]));

  const std::vector<std::uint8_t> manifestBytes{'m', 'a', 'n', 'i', 'f', 'e', 's', 't'};
  const auto signature = producer.signTensorObjectManifest(manifestBytes);
  BOOST_CHECK(producer.verifyTensorObjectManifest(manifestBytes, signature));
  auto changed = manifestBytes;
  changed.front() ^= 1;
  BOOST_CHECK(!producer.verifyTensorObjectManifest(changed, signature));

  auto consumerOptions = makeCoordinatorOptions();
  ProviderGroupCoordinator consumer(consumerOptions);
  consumer.installCapability(capability, std::vector<uint8_t>(32, 0x5a), true);
  BOOST_CHECK_NO_THROW(consumer.openSegment(
    sealed.manifest, sealed.segments[0], names[0]));
  BOOST_CHECK_THROW(consumer.openSegment(
    sealed.manifest, sealed.segments[0], names[1]), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(ManifestReceiptMustBelongToTheDeclaredProducer)
{
  ndn::security::KeyChain keys("pib-memory:manifest", "tpm-memory:manifest");
  const auto certificate = [&] (const char* provider) {
    return keys.createIdentity(ndn::Name(provider), ndn::EcKeyParams(256))
      .getDefaultKey().getDefaultCertificate();
  };
  const auto writer = certificate("/provider/P0");
  const auto peer = certificate("/provider/P1");
  const auto sign = [&] (const auto& signer, const ProviderGroupBytes& bytes) {
    ndn::Data receipt(ndn::Name(signer.getIdentity()).append("DI-TRAINING-MANIFEST")
                      .append(sha256TensorBytes(bytes)));
    receipt.setContent(ndn::span<const std::uint8_t>(bytes.data(), bytes.size()));
    keys.sign(receipt, ndn::security::signingByCertificate(signer));
    const auto& wire = receipt.wireEncode();
    return ProviderGroupBytes(wire.begin(), wire.end());
  };
  auto options = makeCoordinatorOptions();
  options.signManifest = [&] (const auto& bytes) { return sign(writer, bytes); };
  ProviderGroupCoordinator producer(options);
  const auto capability = producer.createCapability(
    "/request/manifest", "attempt-1", "plan", "group-1", 1,
    {{"/provider/P0", 0, "a", "/provider/P0/t"}, {"/provider/P1", 1, "b", "/provider/P1/t"}},
    {makeGroupOperation()}, 32, 100, 500);
  const auto sealed = sealCryptoFixture(producer, makeGroupOperation(), "0", "src", "dst",
                                        "tensor", {{'a', 'b'}}, 10);
  // The weaker group-wide callback must never override a producer-specific rejection.
  options.verifyManifest = [] (const auto&, const auto&) { return true; };
  options.verifyProducerManifest = [&] (const std::string& provider,
                                        const ProviderGroupBytes& bytes,
                                        const ProviderGroupBytes& signature) {
    const ndn::Data receipt{
      ndn::Block(ndn::span<const std::uint8_t>(signature.data(), signature.size()))};
    const auto& content = receipt.getContent();
    const auto& expected = provider == writer.getIdentity().toUri() ? writer : peer;
    return provider == expected.getIdentity().toUri() &&
           std::equal(bytes.begin(), bytes.end(), content.value_begin(), content.value_end()) &&
           ndn::security::verifySignature(receipt, expected);
  };
  ProviderGroupCoordinator reader(options);
  reader.installCapability(capability, ProviderGroupBytes(32, 0x5a));
  auto foreign = sealed.manifest;
  const auto bytes = foreign.canonicalBytes(false);
  foreign.producerSignature = sign(peer, bytes);
  BOOST_REQUIRE(reader.verifyTensorObjectManifest(bytes, foreign.producerSignature, "1"));
  BOOST_CHECK(!reader.verifyTensorObjectManifest(bytes, foreign.producerSignature, "0"));
  BOOST_CHECK(!reader.verifyTensorObjectManifest(bytes, foreign.producerSignature));
  BOOST_CHECK(!reader.verifyTensorObjectManifest(bytes, foreign.producerSignature, "9"));
  const auto& segment = sealed.segments.at(0);
  BOOST_CHECK_THROW(reader.openSegment(foreign, segment, segment.dataName), std::runtime_error);
  BOOST_CHECK(reader.openSegment(sealed.manifest, segment, segment.dataName) ==
              ProviderGroupBytes({'a', 'b'}));
}

BOOST_AUTO_TEST_CASE(CoordinatorUsesRsaWrappedEpochKeyAndWireBundle)
{
  ndn::security::KeyChain keyChain("pib-memory:provider-group-rsa",
                                   "tpm-memory:provider-group-rsa");
  const auto p0 = keyChain.createIdentity(ndn::Name("/provider/P0"),
                                          ndn::RsaKeyParams(2048))
                    .getDefaultKey().getDefaultCertificate();
  const auto p1 = keyChain.createIdentity(ndn::Name("/provider/P1"),
                                          ndn::RsaKeyParams(2048))
                    .getDefaultKey().getDefaultCertificate();
  const std::map<std::string, ndn::security::Certificate> certificates{
    {"/provider/P0", p0}, {"/provider/P1", p1}};

  auto options = makeCoordinatorOptions();
  options.localProvider = "/provider/P1";
  options.wrapEpochKey = [certificates] (const std::string& provider,
                                         const std::vector<uint8_t>& key) {
    const auto publicKey = certificates.at(provider).getPublicKey();
    const auto wrapped = ndn_service_framework::wrapSelectionGatedInputKey(
      ndn::Buffer(key.data(), key.size()),
      ndn::span<const uint8_t>(publicKey.data(), publicKey.size()));
    return std::vector<uint8_t>(wrapped.begin(), wrapped.end());
  };
  options.unwrapEpochKey = [&keyChain, certificates] (
                             const std::string& provider,
                             const std::vector<uint8_t>& wrapped) {
    const auto plain = ndn_service_framework::unwrapSelectionGatedInputKey(
      ndn::Buffer(wrapped.data(), wrapped.size()),
      certificates.at(provider).getName(), keyChain);
    return std::vector<uint8_t>(plain.begin(), plain.end());
  };

  ProviderGroupCoordinator producer(options);
  const auto capability = producer.createCapability(
    "/request/one", "attempt-1", "sha256:plan", "group-1", 11,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
    {makeGroupOperation()}, 32, 100, 500);
  BOOST_REQUIRE_EQUAL(capability.wrappedEpochKeyByProvider.at("/provider/P0").size(),
                      256U);
  BOOST_REQUIRE_EQUAL(capability.wrappedEpochKeyByProvider.at("/provider/P1").size(),
                      256U);

  const auto capabilityWire =
    ProviderGroupCoordinator::encodeCapability(capability);
  const auto decodedCapability =
    ProviderGroupCoordinator::decodeCapability(capabilityWire);
  BOOST_CHECK_EQUAL(decodedCapability.capabilityDigest,
                    capability.capabilityDigest);
  BOOST_CHECK_EQUAL(decodedCapability.requestId, capability.requestId);
  BOOST_CHECK_EQUAL(decodedCapability.orderedMembers.size(), 2U);
  BOOST_CHECK_EQUAL(decodedCapability.permittedOperations.size(), 1U);
  BOOST_CHECK_EQUAL_COLLECTIONS(
    decodedCapability.sealerSignature.begin(),
    decodedCapability.sealerSignature.end(),
    capability.sealerSignature.begin(),
    capability.sealerSignature.end());
  auto trailingCapabilityWire = capabilityWire;
  trailingCapabilityWire.push_back(0xff);
  BOOST_CHECK_THROW(
    ProviderGroupCoordinator::decodeCapability(trailingCapabilityWire),
    std::invalid_argument);

  ProviderGroupCoordinator consumer(options);
  // An empty local key forces the Provider-specific RSA unwrap callback.
  consumer.installCapability(
    capability.projectForProvider("/provider/P1"), {}, true);
  ProviderGroupCoordinator compactConsumer(options);
  compactConsumer.installCapability(
    capability.projectForProvider("/provider/P1"), {}, true);
  const auto unwrapped = consumer.epochKeyForProvider("/provider/P1");
  BOOST_REQUIRE_EQUAL(unwrapped.size(), 32U);
  BOOST_CHECK_THROW(consumer.epochKeyForProvider("/provider/P0"),
                    std::runtime_error);

  const auto sealed = sealCryptoFixture(producer,
    makeGroupOperation(), "0", "src", "dst", "tensor",
    {{'a', 'b', 'c'}, {'d', 'e'}}, 1000);
  const auto wire = ProviderGroupCoordinator::encodeOperation(sealed);
  const auto decoded = ProviderGroupCoordinator::decodeOperation(wire);
  BOOST_REQUIRE_EQUAL(decoded.segments.size(), 2U);
  BOOST_CHECK_EQUAL(decoded.manifest.digest(), sealed.manifest.digest());
  const auto compactBatch = ProviderGroupCoordinator::encodeSegmentsCompact(sealed);
  BOOST_REQUIRE_EQUAL(compactBatch.size(), sealed.segments.size());
  auto incompleteBatch = sealed;
  incompleteBatch.segments.pop_back();
  BOOST_CHECK_THROW(ProviderGroupCoordinator::encodeSegmentsCompact(incompleteBatch),
                    std::invalid_argument);
  auto unorderedBatch = sealed;
  std::swap(unorderedBatch.segments[0], unorderedBatch.segments[1]);
  BOOST_CHECK_THROW(ProviderGroupCoordinator::encodeSegmentsCompact(unorderedBatch),
                    std::invalid_argument);
  for (size_t index = 0; index < sealed.segments.size(); ++index) {
    const auto segmentWire = ProviderGroupCoordinator::encodeSegment(
      sealed.manifest, sealed.segments[index]);
    const auto decodedSegment = ProviderGroupCoordinator::decodeSegment(segmentWire);
    BOOST_REQUIRE_EQUAL(decodedSegment.segments.size(), 1U);
    BOOST_CHECK_EQUAL(decodedSegment.manifest.digest(), sealed.manifest.digest());
    BOOST_CHECK_EQUAL(decodedSegment.segments.front().dataName,
                      sealed.segments[index].dataName);

    const auto compactWire = ProviderGroupCoordinator::encodeSegmentCompact(
      sealed.manifest, sealed.segments[index]);
    BOOST_CHECK(compactBatch[index] == compactWire);
    BOOST_CHECK_LT(compactWire.size(), ndn::MAX_NDN_PACKET_SIZE);
    const auto compactDecoded = ProviderGroupCoordinator::decodeSegment(
      compactWire, sealed.segments[index].dataName);
    BOOST_REQUIRE_EQUAL(compactDecoded.segments.size(), 1U);
    BOOST_CHECK(compactDecoded.manifest.externalSegmentDigests);
    BOOST_CHECK_EQUAL(compactDecoded.manifest.transportManifestDigest,
                      sealed.manifest.digest());
    BOOST_CHECK_EQUAL(compactDecoded.segments.front().dataName,
                      sealed.segments[index].dataName);
    BOOST_CHECK_EQUAL(compactDecoded.segments.front().descriptor.segmentNo,
                      sealed.segments[index].descriptor.segmentNo);

    auto external = compactDecoded;
    external.manifest.capabilityDigest = sealed.manifest.capabilityDigest;
    external.manifest.epochKeyId = sealed.manifest.epochKeyId;
    external.manifest.requestId = sealed.manifest.requestId;
    external.manifest.attemptId = sealed.manifest.attemptId;
    external.manifest.planDigest = sealed.manifest.planDigest;
    external.manifest.groupId = sealed.manifest.groupId;
    external.manifest.epoch = sealed.manifest.epoch;
    external.manifest.operationIndex = sealed.manifest.operationIndex;
    external.manifest.producerRank = sealed.manifest.producerRank;
    external.manifest.operationKind = sealed.manifest.operationKind;
    external.manifest.segmentCount = sealed.manifest.segmentCount;
    external.manifest.totalBytes = sealed.manifest.totalBytes;
    external.manifest.segmentSize = sealed.manifest.segmentSize;
    external.manifest.sourceLayoutDigest = sealed.manifest.sourceLayoutDigest;
    external.manifest.targetLayoutDigest = sealed.manifest.targetLayoutDigest;
    external.manifest.tensorDigest = sealed.manifest.tensorDigest;
    external.manifest.createdAtMs = sealed.manifest.createdAtMs;
    external.manifest.noProgressMs = sealed.manifest.noProgressMs;
    external.manifest.hardDeadlineMs = sealed.manifest.hardDeadlineMs;
    auto& externalSegment = external.segments.front();
    externalSegment.descriptor.requestId = sealed.segments[index].descriptor.requestId;
    externalSegment.descriptor.attemptId = sealed.segments[index].descriptor.attemptId;
    externalSegment.descriptor.planDigest = sealed.segments[index].descriptor.planDigest;
    externalSegment.descriptor.groupId = sealed.segments[index].descriptor.groupId;
    externalSegment.descriptor.epoch = sealed.segments[index].descriptor.epoch;
    externalSegment.descriptor.operationKind = sealed.segments[index].descriptor.operationKind;
    externalSegment.descriptor.tensorDigest = sealed.segments[index].descriptor.tensorDigest;
    externalSegment.descriptor.operationIndex = sealed.segments[index].descriptor.operationIndex;
    externalSegment.descriptor.producerRank = sealed.segments[index].descriptor.producerRank;
    externalSegment.descriptor.segmentCount = sealed.segments[index].descriptor.segmentCount;
    externalSegment.descriptor.totalBytes = sealed.segments[index].descriptor.totalBytes;
    externalSegment.descriptor.segmentSize = sealed.segments[index].descriptor.segmentSize;
    externalSegment.descriptor.noProgressMs = sealed.segments[index].descriptor.noProgressMs;
    externalSegment.descriptor.hardDeadlineMs = sealed.segments[index].descriptor.hardDeadlineMs;
    BOOST_CHECK(compactConsumer.acceptSegment(
      external.manifest, externalSegment, externalSegment.dataName) ==
      DataSegmentReplayWindow::Result::Accepted);
  }
  BOOST_CHECK(consumer.acceptSegment(decoded.manifest, decoded.segments[1], decoded.segments[1].dataName) ==
              DataSegmentReplayWindow::Result::Accepted);
  BOOST_CHECK(consumer.acceptSegment(decoded.manifest, decoded.segments[0], decoded.segments[0].dataName) ==
              DataSegmentReplayWindow::Result::Accepted);

  auto tampered = decoded;
  tampered.segments.front().ciphertext.front() ^= 0x01;
  BOOST_CHECK_THROW(consumer.openSegment(tampered.manifest,
                                         tampered.segments.front(), tampered.segments.front().dataName),
                    std::exception);

  // Production default: RSA delivers the request-scoped epoch key to each
  // selected Provider; the inner capability/manifest authenticators use that
  // key when no application-specific public-key signer is configured.
  auto hmacOptions = options;
  hmacOptions.signCapability = {};
  hmacOptions.verifyCapability = {};
  hmacOptions.signManifest = {};
  hmacOptions.verifyManifest = {};
  ProviderGroupCoordinator hmacProducer(hmacOptions);
  const auto hmacCapability = hmacProducer.createCapability(
    "/request/hmac", "attempt-1", "sha256:plan", "group-hmac", 12,
    {{"/provider/P0", 0, "offer-0", "/provider/P0/NDNSF-DI"},
     {"/provider/P1", 1, "offer-1", "/provider/P1/NDNSF-DI"}},
    {makeGroupOperation()}, 32, 100, 500);
  ProviderGroupCoordinator hmacConsumer(hmacOptions);
  hmacConsumer.installCapability(
    hmacCapability.projectForProvider("/provider/P1"), {}, true);
  const auto hmacSealed = sealCryptoFixture(hmacProducer,
    makeGroupOperation(), "0", "src", "dst", "tensor",
    {{'h', 'm'}, {'a', 'c'}}, 1000);
  BOOST_CHECK(hmacConsumer.acceptSegment(
                hmacSealed.manifest, hmacSealed.segments.front(), hmacSealed.segments.front().dataName) ==
              DataSegmentReplayWindow::Result::Accepted);
  auto badCapability = hmacCapability.projectForProvider("/provider/P1");
  badCapability.sealerSignature.front() ^= 0x01;
  ProviderGroupCoordinator rejectingConsumer(hmacOptions);
  BOOST_CHECK_THROW(rejectingConsumer.installCapability(
                      std::move(badCapability), {}, true),
                    std::runtime_error);
}

BOOST_AUTO_TEST_CASE(CoordinatorRejectsManifestMutationAndTerminalReuse)
{
  auto operation = makeGroupOperation();
  operation.consumerRanks = {"0"};
  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  const auto capability = producer.createCapability(
    "request", "attempt", "plan", "group", 1,
    {{"/provider/P0", 0, "offer", "/p0"}},
    {operation}, 32, 10, 20);
  const auto sealed = sealCryptoFixture(producer,
    operation, "0", "src", "dst", "tensor", {{'x', 'y'}}, 100);
  auto consumerOptions = makeCoordinatorOptions();
  ProviderGroupCoordinator consumer(consumerOptions);
  consumer.installCapability(capability, std::vector<uint8_t>(32, 0x5a), true);

  auto altered = sealed.manifest;
  altered.operationKind = "REDUCE_SCATTER";
  BOOST_CHECK_THROW(consumer.openSegment(altered, sealed.segments.front(), sealed.segments.front().dataName),
                    std::runtime_error);

  // Exercise admission, not just the stateless opening operation. The supplied
  // producer name is valid, but this manifest describes a different operation.
  const auto& segment = sealed.segments.front();
  BOOST_CHECK_THROW(consumer.acceptSegment(altered, segment, segment.dataName), std::runtime_error);
  BOOST_CHECK(!consumer.deadlineExpired(120));
  BOOST_REQUIRE(consumer.acceptSegment(sealed.manifest, segment, segment.dataName) ==
                DataSegmentReplayWindow::Result::Accepted);
  BOOST_CHECK(!consumer.deadlineExpired(119));
  BOOST_CHECK(consumer.acceptSegment(sealed.manifest, segment, segment.dataName) ==
              DataSegmentReplayWindow::Result::Duplicate);
  BOOST_CHECK(consumer.deadlineExpired(120));

  // A later authenticated segment must not move the first-acceptance anchor.
  const auto later = sealCryptoFixture(producer, operation, "0", "src", "dst",
                                       "tensor-later", {{'z', 'z'}}, 110);
  BOOST_REQUIRE(consumer.acceptSegment(
                  later.manifest, later.segments.front(), later.segments.front().dataName) ==
                DataSegmentReplayWindow::Result::Accepted);
  BOOST_CHECK(consumer.deadlineExpired(120));

  consumer.cancel("test-cancel");
  BOOST_CHECK(consumer.cancelled());
  BOOST_CHECK(consumer.terminal());
  BOOST_CHECK_THROW(consumer.acceptSegment(sealed.manifest, segment, segment.dataName),
                    std::runtime_error);
  BOOST_CHECK_THROW(consumer.epochKeyForProvider("/provider/P0"),
                    std::runtime_error);
  BOOST_CHECK_THROW(consumer.openSegment(sealed.manifest, sealed.segments.front(), sealed.segments.front().dataName),
                    std::runtime_error);

  ProviderGroupCoordinator failedConsumer(consumerOptions);
  failedConsumer.installCapability(capability, std::vector<uint8_t>(32, 0x5a), true);
  failedConsumer.fail("test-fail");
  BOOST_CHECK(failedConsumer.failed());
  BOOST_CHECK_THROW(failedConsumer.epochKeyForProvider("/provider/P0"),
                    std::runtime_error);
}

BOOST_AUTO_TEST_CASE(CoordinatorEnforcesProgressAndHardDeadline)
{
  const auto prepare = [] (ProviderGroupCoordinator& consumer,
                           std::uint64_t noProgressMs,
                           std::uint64_t hardDeadlineMs) {
    auto operation = makeGroupOperation();
    operation.consumerRanks = {"0"};
    ProviderGroupCoordinator producer(makeCoordinatorOptions());
    const auto capability = producer.createCapability(
      "request", "attempt", "plan", "group", 1,
      {{"/provider/P0", 0, "offer", "/p0"}},
      {operation}, 32, noProgressMs, hardDeadlineMs);
    const auto sealed = sealCryptoFixture(producer,
      operation, "0", "src", "dst", "tensor", {{'x', 'y'}}, 100);

    consumer.installCapability(capability, std::vector<std::uint8_t>(32, 0x5a), true);
    BOOST_REQUIRE(consumer.acceptSegment(
                    sealed.manifest, sealed.segments.front(), sealed.segments.front().dataName) ==
                  DataSegmentReplayWindow::Result::Accepted);
    return sealed;
  };

  ProviderGroupCoordinator noProgress(makeCoordinatorOptions());
  prepare(noProgress, 10, 100);
  BOOST_CHECK(!noProgress.recordProgress(111));
  BOOST_CHECK(noProgress.failed());
  BOOST_CHECK_EQUAL(noProgress.terminalReason(),
                    "NDNSF_DATA_V1_NO_PROGRESS");

  ProviderGroupCoordinator hardDeadline(makeCoordinatorOptions());
  prepare(hardDeadline, 100, 200);
  BOOST_CHECK(!hardDeadline.recordProgress(300));
  BOOST_CHECK(hardDeadline.failed());
  BOOST_CHECK_EQUAL(hardDeadline.terminalReason(),
                    "NDNSF_DATA_V1_HARD_DEADLINE");
}

BOOST_AUTO_TEST_CASE(CoordinatorScopesNoProgressToEachOperation)
{
  auto operation = makeGroupOperation();
  operation.consumerRanks = {"0"};
  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  const auto capability = producer.createCapability(
    "request", "attempt", "plan", "group", 1,
    {{"/provider/P0", 0, "offer", "/p0"}},
    {operation}, 32, 10, 1000);
  const auto sealed = sealCryptoFixture(producer,
    operation, "0", "src", "dst", "tensor", {{'x', 'y'}}, 100);

  ProviderGroupCoordinator consumer(makeCoordinatorOptions());
  consumer.installCapability(capability, std::vector<uint8_t>(32, 0x5a), true);
  BOOST_REQUIRE(consumer.acceptSegment(
                  sealed.manifest, sealed.segments.front(), sealed.segments.front().dataName) ==
                DataSegmentReplayWindow::Result::Accepted);

  // A long runner-preparation/idle interval starts a new transport operation
  // but does not extend the authenticated hard deadline.
  BOOST_CHECK(consumer.beginOperation(500));
  BOOST_CHECK(!consumer.terminal());
  BOOST_CHECK(consumer.recordProgress(509));

  // Once the operation is active, the existing no-progress failure remains.
  BOOST_CHECK(!consumer.recordProgress(520));
  BOOST_CHECK(consumer.failed());
  BOOST_CHECK_EQUAL(consumer.terminalReason(),
                    "NDNSF_DATA_V1_NO_PROGRESS");
}

BOOST_AUTO_TEST_CASE(CoordinatorAllowsInitialProducerReadinessWait)
{
  auto operation = makeGroupOperation();
  operation.consumerRanks = {"0"};
  ProviderGroupCoordinator producer(makeCoordinatorOptions());
  const auto capability = producer.createCapability(
    "request", "attempt", "plan", "group", 1,
    {{"/provider/P0", 0, "offer", "/p0"}},
    {operation}, 32, 10, 1000);

  ProviderGroupCoordinator consumer(makeCoordinatorOptions());
  consumer.installCapability(capability, std::vector<uint8_t>(32, 0x5a), true);

  // The first manifest may become available after the normal no-progress
  // window while the producer is still preparing its runner.  Re-baselining
  // at manifest availability must keep the group live without extending the
  // authenticated hard deadline.
  BOOST_CHECK(consumer.beginOperation(100));
  BOOST_CHECK(consumer.beginOperation(500));
  BOOST_CHECK(!consumer.terminal());
  BOOST_CHECK(consumer.recordProgress(509));
  BOOST_CHECK(!consumer.terminal());
}

BOOST_AUTO_TEST_CASE(FixedFiftySeedDataV1FaultMatrix)
{
  for (std::uint64_t seed = 0; seed < 50; ++seed) {
    auto operation = makeGroupOperation();
    operation.consumerRanks = {"0"};
    operation.maxBytes = 64;
    operation.maxSegments = 3;

    ProviderGroupCoordinator producer(makeCoordinatorOptions());
    const auto capability = producer.createCapability(
      "/request/fault-matrix/" + std::to_string(seed),
      "attempt-1", "plan-fault-matrix", "group-fault-matrix", seed + 1,
      {{"/provider/P0", 0, "offer", "/p0"}}, {operation}, 128, 10, 1000);
    ProviderGroupCoordinator consumer(makeCoordinatorOptions());
    consumer.installCapability(capability, std::vector<std::uint8_t>(32, 0x5a), true);

    const std::vector<ProviderGroupBytes> plaintextSegments{
      {'p', 'l', 'a', 'i', 'n', 't', 'e', 'x', 't', '-', '0', '0'},
      {'p', 'l', 'a', 'i', 'n', 't', 'e', 'x', 't', '-', '1', '1'},
      {'p', 'l', 'a', 'i', 'n', 't', 'e', 'x', 't', '-', '2', '2'}};
    const auto sealed = sealCryptoFixture(producer,
      operation, "0", "src", "dst", "tensor-fault-matrix-" +
      std::to_string(seed),
      plaintextSegments, 100);
    BOOST_REQUIRE_EQUAL(sealed.segments.size(), 3U);
    BOOST_CHECK(sealed.segments[0].nonce != sealed.segments[1].nonce);
    BOOST_CHECK(sealed.segments[0].nonce != sealed.segments[2].nonce);
    BOOST_CHECK(sealed.segments[1].nonce != sealed.segments[2].nonce);

    std::vector<std::size_t> order{0, 1, 2};
    std::rotate(order.begin(), order.begin() + (seed % order.size()), order.end());
    if ((seed & 1U) != 0) {
      std::swap(order[0], order[1]);
    }

    const auto dropped = static_cast<std::size_t>(seed % sealed.segments.size());
    const bool shouldDrop = (seed % 4U) == 0;
    std::size_t accepted = 0;
    for (const auto index : order) {
      const auto wire = ProviderGroupCoordinator::encodeSegment(
        sealed.manifest, sealed.segments[index]);
      BOOST_CHECK(std::search(wire.begin(), wire.end(),
                              plaintextSegments[index].begin(),
                              plaintextSegments[index].end()) == wire.end());

      if (shouldDrop && index == dropped) {
        continue;
      }

      auto candidate = sealed.segments[index];
      if ((seed % 5U) == 0 && index == order.front()) {
        candidate.ciphertext.front() ^= 0x01;
        BOOST_CHECK_THROW(consumer.acceptSegment(sealed.manifest, candidate, candidate.dataName),
                          std::exception);
        candidate = sealed.segments[index];
      }
      BOOST_CHECK(consumer.acceptSegment(sealed.manifest, candidate, candidate.dataName) ==
                  DataSegmentReplayWindow::Result::Accepted);
      ++accepted;
    }

    if (shouldDrop) {
      BOOST_CHECK_EQUAL(accepted, 2U);
      BOOST_CHECK(!consumer.recordProgress(111));
      BOOST_CHECK(consumer.failed());
      BOOST_CHECK_EQUAL(consumer.terminalReason(),
                        "NDNSF_DATA_V1_NO_PROGRESS");
    }
    else {
      BOOST_CHECK_EQUAL(accepted, 3U);
      BOOST_CHECK(consumer.acceptSegment(
                    sealed.manifest, sealed.segments[order.front()], sealed.segments[order.front()].dataName) ==
                  DataSegmentReplayWindow::Result::Duplicate);
      BOOST_CHECK(!consumer.terminal());
    }
  }
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::tests
