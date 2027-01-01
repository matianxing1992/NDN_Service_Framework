#include "tests/boost-test.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/tensor-read-transport.hpp"
#include "tests/fixtures/expert-backend-child.hpp"
#include "tests/fixtures/service-provider-test-access.hpp"
#include "exact-publication-oracle.hpp"
#include "isolated-test-trust.hpp"
#include "ndnsf-integration-fixture.hpp"
#include "sparse-expert-relay.hpp"
#include "Experiments/qwen4-ep/selected-expert.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-expert-stream.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanProjectionBuilder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-cancellation.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"
#include "ndn-service-framework/ProtectedBlobManifest.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include <ndn-cxx/lp/fields.hpp>
#include <ndn-cxx/lp/packet.hpp>
#include <ndn-cxx/lp/tags.hpp>
#include <ndn-cxx/mgmt/nfd/control-parameters.hpp>
#include <ndn-cxx/mgmt/nfd/control-response.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/key-params.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/transport/unix-transport.hpp>
#include <ndn-cxx/util/random.hpp>
#include <ndn-cxx/util/scheduler.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>

#include <openssl/crypto.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <ndn-cxx/util/signal/scoped-connection.hpp>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <zlib.h>

namespace ndnsf::di {
struct PrefetchWorkerOracle
{
  static void
  setMemberSessionMacKey(NdnsfCollaborationDependencyIo& io,
                         std::shared_ptr<const std::vector<std::uint8_t>> key)
  {
    io.m_sessionMacKey = std::move(key);
  }

  static void
  enableMemberOnly(NdnsfCollaborationDependencyIo& io)
  {
    io.m_memberOnly = true;
  }

  static bool
  hasDecodedSizing(NdnsfCollaborationDependencyIo& io)
  {
    std::lock_guard<std::mutex> lock(io.m_decodedSizingMutex);
    return io.m_decodedSizing.has_value();
  }

  static bool
  post(NdnsfCollaborationDependencyIo& io, std::function<void()> task)
  {
    return io.m_prefetchQueue && io.m_prefetchQueue->ready->post(std::move(task));
  }

  static bool
  hasCompatibilityWorkers(NdnsfCollaborationDependencyIo& io)
  {
    std::lock_guard<std::mutex> lock(io.m_prefetchQueue->mutex);
    return io.m_prefetchQueue->blocking != nullptr;
  }
};
} // namespace ndnsf::di

namespace ndn_service_framework::test {
class ScopedPendingImsLimit
{
public:
  explicit ScopedPendingImsLimit(const char* value)
  {
    if (const char* previous = std::getenv("NDNSF_PENDING_IMS_INTEREST_MAX"))
      m_previous = previous;
    if (::setenv("NDNSF_PENDING_IMS_INTEREST_MAX", value, 1) != 0)
      throw std::runtime_error("cannot set pending IMS limit");
  }

  ~ScopedPendingImsLimit()
  {
    if (m_previous)
      ::setenv("NDNSF_PENDING_IMS_INTEREST_MAX", m_previous->c_str(), 1);
    else
      ::unsetenv("NDNSF_PENDING_IMS_INTEREST_MAX");
  }

  ScopedPendingImsLimit(const ScopedPendingImsLimit&) = delete;
  ScopedPendingImsLimit& operator=(const ScopedPendingImsLimit&) = delete;

private:
  std::optional<std::string> m_previous;
};

struct TensorOriginalOracle
{
  static std::size_t
  startedFetchWorkers(const ServiceProvider& provider)
  {
    return provider.m_fetchPool.getStartedThreadCount();
  }

  static std::function<bool()>
  executionFence(ServiceProvider& provider, const ndn::Name& requester, const ndn::Name& request,
                 const ndn::Name& service, ControllerVersion version)
  {
    {
      std::lock_guard<std::mutex> lock(provider.m_collaborationMutex);
      provider.m_collaborationServiceNamesByRequest[request] = service;
    }
    return provider.makeCollaborationWorkFence(requester, request, service, version).current;
  }

  static bool
  installStatus(ServiceProvider& provider, const PolicyStatusData& status, uint64_t now)
  {
    std::lock_guard<std::mutex> lock(provider.m_controllerVersionMutex);
    const auto& service = status.getServiceName();
    auto entry = provider.m_revocationStates.try_emplace(service.toUri(), service);
    return entry.first->second.acceptStatus(status, now);
  }

  static void remember(ServiceProvider& provider, const ndn::Interest& interest)
  {
    provider.rememberPendingImsInterest(interest);
  }

  static bool replyFromIms(ServiceProvider& provider,
                           const ndn::Interest& interest)
  {
    return provider.replyFromIMS(interest);
  }

  static ndn::Interest pendingInterest(
    const ndn::Name& name, bool canBePrefix = false, bool mustBeFresh = true,
    const ndn::time::milliseconds& lifetime = ndn::time::seconds(60))
  {
    ndn::Interest interest(name);
    interest.setCanBePrefix(canBePrefix);
    interest.setMustBeFresh(mustBeFresh);
    interest.setInterestLifetime(lifetime);
    return interest;
  }

  static bool satisfy(ServiceProvider& provider, const ndn::Name& dataName)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    ndn::Data data(dataName);
    data.setFreshnessPeriod(ndn::time::seconds(10));
    std::vector<std::shared_ptr<const ndn::Data>> toSend;
    provider.collectPendingImsInterestsLocked(data, false, false, toSend);
    return !toSend.empty();
  }

  static std::size_t pendingExactSize(ServiceProvider& provider)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    return provider.m_pendingExactImsInterests.size();
  }

  static std::size_t pendingPrefixSize(ServiceProvider& provider)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    return provider.m_pendingPrefixImsInterests.size();
  }

  static std::vector<ndn::Name> pendingExactNames(ServiceProvider& provider)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    std::vector<ndn::Name> names;
    names.reserve(provider.m_pendingExactImsInterests.size());
    for (const auto& item : provider.m_pendingExactImsInterests)
      names.push_back(item.interest.getName());
    return names;
  }

  static std::vector<bool> pendingExactFreshness(ServiceProvider& provider)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    std::vector<bool> freshness;
    freshness.reserve(provider.m_pendingExactImsInterests.size());
    for (const auto& item : provider.m_pendingExactImsInterests)
      freshness.push_back(item.interest.getMustBeFresh());
    return freshness;
  }

  static std::vector<ndn::Name> pendingPrefixNames(ServiceProvider& provider)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    std::vector<ndn::Name> names;
    names.reserve(provider.m_pendingPrefixImsInterests.size());
    for (const auto& item : provider.m_pendingPrefixImsInterests)
      names.push_back(item.interest.getName());
    return names;
  }

  static bool pendingExactContains(ServiceProvider& provider,
                                   const ndn::Name& name, bool mustBeFresh)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    const auto bucket = provider.m_pendingImsInterestsByName.find(name);
    if (bucket == provider.m_pendingImsInterestsByName.end())
      return false;
    for (const auto& item : bucket->second) {
      if (item->interest.getMustBeFresh() == mustBeFresh)
        return true;
    }
    return false;
  }

  static ndn::time::steady_clock::time_point
  pendingExactExpiry(ServiceProvider& provider, const ndn::Name& name,
                     bool mustBeFresh)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    const auto bucket = provider.m_pendingImsInterestsByName.find(name);
    if (bucket == provider.m_pendingImsInterestsByName.end())
      return {};
    for (const auto& item : bucket->second) {
      if (item->interest.getMustBeFresh() == mustBeFresh)
        return item->expiresAt;
    }
    return {};
  }

  static bool pendingExactConsistent(ServiceProvider& provider)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    std::size_t bucketEntries = 0;
    for (const auto& entry : provider.m_pendingImsInterestsByName) {
      if (entry.second.empty() || entry.second.size() > 2)
        return false;
      bucketEntries += entry.second.size();
      for (const auto& item : entry.second) {
        if (item == provider.m_pendingExactImsInterests.end() ||
            item->interest.getName() != entry.first)
          return false;
      }
    }
    if (bucketEntries != provider.m_pendingExactImsInterests.size())
      return false;
    for (auto item = provider.m_pendingExactImsInterests.begin();
         item != provider.m_pendingExactImsInterests.end(); ++item) {
      const auto bucket = provider.m_pendingImsInterestsByName.find(
        item->interest.getName());
      if (bucket == provider.m_pendingImsInterestsByName.end())
        return false;
      if (std::count(bucket->second.begin(), bucket->second.end(), item) != 1)
        return false;
    }
    return true;
  }

  static std::size_t fillUnrelated(ServiceProvider& provider, ndn::KeyChain& keys,
                                   std::size_t count)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    auto& ims = provider.indexedImsLocked();
    if (ims.getLimit() < count + 64) {
      throw std::logic_error("publication probe exceeds the existing IMS limit");
    }
    while (ims.size() < count) {
      auto name = ndn::Name(provider.getName()).append("SPEC216").append("UNRELATED")
                    .appendNumber(ims.size());
      auto data = std::make_shared<ndn::Data>(name);
      data->setContent(ndn::Buffer{0x42});
      keys.sign(*data, ndn::security::signingWithSha256());
      ims.insert(*data);
    }
    return ims.size();
  }

  static bool publish(ServiceProvider& provider, const ndn::Name& name,
                      const ndn::Buffer& payload,
                      std::vector<std::shared_ptr<const ndn::Data>>& originals,
                      CollaborationTransferMetrics* metrics = nullptr)
  {
    return provider.publishCollaborationOwnedExactData(
      ndn::Name("/spec216/publication-probe"), "publication-probe",
      {{name, payload}}, 60000, metrics, &originals, 64U * 1024U * 1024U);
  }

  static auto
  fetchContent(ServiceProvider& consumer, const std::vector<ndn::Name>& names,
               const ndn::Name& producer,
               const CollaborationTransferMetrics& metrics, std::size_t limit,
               std::size_t window = 1,
               CollaborationLocalWorkObserver observer = {})
  {
    return consumer.startCollaborationSignedExactDataBatch(
      ndn::Name("/spec216/publication-probe"), "publication-probe", names, producer,
      2000, {}, {}, ServiceProvider::ExactDataFetchPhase::AwaitPublication, {}, observer,
      window, false, limit, {}, {}, {}, {}, false, {}, {}, std::nullopt, &metrics);
  }

  static bool replay(ServiceProvider& provider,
                     const std::vector<std::shared_ptr<const ndn::Data>>& originals,
                     CollaborationTransferMetrics* metrics)
  {
    return provider.replayCollaborationOwnedExactData(originals, metrics, {}, {}, {});
  }

  static void poison(ServiceProvider& provider, const ndn::Data& packet)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    provider.indexedImsLocked().insert(packet);
  }

  static void poisonStale(ServiceProvider& provider, const ndn::Data& packet)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    provider.indexedImsLocked().insert(packet, ndn::time::milliseconds(0));
  }

  static bool contains(ServiceProvider& provider, const ndn::Name& name, bool fresh = false)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    ndn::Interest interest(name);
    interest.setCanBePrefix(false);
    interest.setMustBeFresh(fresh);
    return static_cast<bool>(provider.indexedImsLocked().find(interest));
  }

  static std::size_t unindexedCount(ServiceProvider& provider)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    return provider.m_unindexedMembers.size();
  }

  static std::shared_ptr<const ndn::Data>
  lookup(ServiceProvider& provider, const ndn::Interest& interest)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    return provider.findImsLocked(interest);
  }

  static bool publishBatch(ServiceProvider& provider,
                           const std::vector<std::pair<ndn::Name, ndn::Buffer>>& objects,
                           std::vector<std::shared_ptr<const ndn::Data>>& originals,
                           CollaborationTransferMetrics* metrics = nullptr,
                           std::size_t budget = 64U * 1024U * 1024U)
  {
    return provider.publishCollaborationOwnedExactData(
      ndn::Name("/spec216/publication-probe"), "publication-probe",
      objects, 60000, metrics, &originals, budget);
  }
};
}

namespace ndnsf::di::tests {
using namespace ndn_service_framework;
using namespace ndnsf::di::ep;
using namespace std::chrono_literals;

// Construct historical wire independently of the disabled production encoder.
static std::vector<std::uint8_t>
makeLegacyPackedTensorBundle(const std::vector<std::uint8_t>& raw)
{
  std::vector<std::uint8_t> packed{'N', 'D', 'I', 'T', 'B', 'Z', '0', '1'};
  for (unsigned int byte = 0; byte < 8; ++byte) {
    packed.push_back((static_cast<std::uint64_t>(raw.size()) >> (8 * byte)) & 0xff);
  }
  uLongf size = compressBound(raw.size());
  packed.resize(16 + size);
  const auto result = compress2(packed.data() + 16, &size, raw.data(), raw.size(), Z_BEST_SPEED);
  BOOST_REQUIRE_EQUAL(result, Z_OK);
  packed.resize(16 + size);
  return packed;
}

BOOST_AUTO_TEST_SUITE(Spec181ExactTensorTransport)

BOOST_AUTO_TEST_CASE(ExecutionFenceRechecksControllerStatusOnEveryUse)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& provider = environment.provider(0);
  const ndn::Name service("/ep/execution-fence");
  const ndn::Name request("/ep/execution-fence/request");
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  PolicyStatusData status;
  status.setControllerVersion({6300, 1});
  status.setValidity(now - 1000, now + 60000);
  status.setPolicyDigest("sha256:" + std::string(64, 'a'));
  status.setServiceName(service);
  status.setControllerCertificate(ndn::Name("/controller/KEY/signing/v=1"));
  status.setSignature(ndn::Buffer{1, 2, 3});
  BOOST_REQUIRE(Oracle::installStatus(provider, status, now));
  const auto first = Oracle::executionFence(provider, profile.userIdentity, request,
                                             service, {6300, 1});
  BOOST_REQUIRE(first());
  BOOST_CHECK(first());
  status.setControllerVersion({6300, 2});
  BOOST_REQUIRE(Oracle::installStatus(provider, status, now));
  BOOST_CHECK(!first());
  const auto second = Oracle::executionFence(provider, profile.userIdentity, request,
                                              service, {6300, 2});
  BOOST_REQUIRE(second());
  RevocationTarget target;
  target.kind = RevocationKind::SERVICE_AUTHORIZATION;
  target.targetIdentity = ndn::Name(provider.getName());
  target.serviceName = service;
  target.authorizationAttribute = ndn::Name("/SERVICE").append(service);
  status.addRevocation(target);
  status.setControllerVersion({6300, 3});
  BOOST_REQUIRE(Oracle::installStatus(provider, status, now));
  BOOST_CHECK(!second());
  const auto withdrawn = Oracle::executionFence(provider, profile.userIdentity, request,
                                                 service, {6300, 3});
  BOOST_CHECK(!withdrawn());
}

BOOST_AUTO_TEST_CASE(WorkerPublicationReturnsBeforeFacePumpAndPreservesOriginal)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& provider = environment.provider(0);
  auto& face = environment.providerFace(0);
  const auto name = ndn::Name(provider.getName()).append("SPEC217").append("WORKER");
  ndn::Interest interest(name);
  interest.setCanBePrefix(false);
  interest.setInterestLifetime(ndn::time::seconds(10));
  ndn_service_framework::test::TensorOriginalOracle::remember(provider, interest);
  std::vector<ndn::Data> sent;
  ndn::signal::ScopedConnection connection = face.onSendData.connect([&] (const ndn::Data& data) {
    if (data.getName() == name) sent.push_back(data);
  });
  auto published = std::async(std::launch::async, [&] {
    const ndn::Buffer payload(5000, 0x52);
    std::vector<std::shared_ptr<const ndn::Data>> originals;
    if (!ndn_service_framework::test::TensorOriginalOracle::publish(
          provider, name, payload, originals) || originals.size() != 1) {
      throw std::runtime_error("worker publication failed");
    }
    const auto& wire = originals.front()->wireEncode();
    return ndn::Buffer(wire.begin(), wire.end());
  });
  // No event-loop pump while the worker publishes and drops its input buffers.
  const bool returnedWithoutPump = published.wait_for(1s) == std::future_status::ready;
  BOOST_CHECK(returnedWithoutPump);
  if (!returnedWithoutPump) {
    environment.pumpUntil([&] { return published.wait_for(0ms) == std::future_status::ready; });
  }
  const auto expected = published.get();
  BOOST_CHECK(sent.empty());
  environment.pumpUntil([&] { return !sent.empty(); });
  BOOST_REQUIRE_EQUAL(sent.size(), 1U);
  const auto& actual = sent.front().wireEncode();
  BOOST_CHECK_EQUAL_COLLECTIONS(actual.begin(), actual.end(), expected.begin(), expected.end());
  BOOST_CHECK_EQUAL(sent.front().getContent().value_size(), 5000U);
}

BOOST_AUTO_TEST_CASE(ExactImsHitDuringPendingRegistrationReplaysOriginalWire)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& provider = environment.provider(0);
  auto& face = environment.providerFace(0);
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  const auto name = ndn::Name(provider.getName()).append("SPEC217").append("IMS-RECHECK");

  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 0U);
  BOOST_REQUIRE_EQUAL(Oracle::pendingPrefixSize(provider), 0U);
  // The first lookup must miss, as replyFromIMS() did before the race.
  const auto interest = Oracle::pendingInterest(name);
  BOOST_REQUIRE(!Oracle::replyFromIms(provider, interest));
  BOOST_REQUIRE(!Oracle::contains(provider, name, true));

  std::vector<ndn::Data> sent;
  std::size_t matchingInterests = 0;
  ndn::signal::ScopedConnection dataConnection =
    face.onSendData.connect([&] (const ndn::Data& data) {
      if (data.getName() == name) sent.push_back(data);
    });
  ndn::signal::ScopedConnection interestConnection =
    face.onSendInterest.connect([&] (const ndn::Interest& interest) {
      if (interest.getName() == name) ++matchingInterests;
    });

  // Normal publication retains a valid signed original but finds no waiter,
  // so it must not send Data on the Face.
  const ndn::Buffer payload{0x53, 0x50, 0x45, 0x43, 0x32, 0x31, 0x37};
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  BOOST_REQUIRE(Oracle::publish(provider, name, payload, originals));
  BOOST_REQUIRE_EQUAL(originals.size(), 1U);
  BOOST_REQUIRE_GT(originals.front()->getSignatureValue().value_size(), 0U);
  BOOST_REQUIRE(Oracle::contains(provider, name, true));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 0U);
  BOOST_REQUIRE_EQUAL(Oracle::pendingPrefixSize(provider), 0U);
  const auto& expected = originals.front()->wireEncode();
  BOOST_CHECK(sent.empty());
  // Drain any queued Face sends before registration: publication found no
  // waiter and must not have prepared Data for this exact Interest.
  environment.pumpUntil([] { return false; });
  BOOST_REQUIRE(sent.empty());

  // The original Interest now reaches rememberPendingImsInterest() after the
  // separate replyFromIMS() miss. The exact IMS entry must be replayed without
  // parking a waiter that publication can no longer satisfy.
  Oracle::remember(provider, interest);
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(provider), 0U);
  BOOST_CHECK(!Oracle::pendingExactContains(provider, name, true));
  BOOST_CHECK(Oracle::pendingExactConsistent(provider));
  BOOST_CHECK(sent.empty());

  environment.pumpUntil([&] { return !sent.empty(); });
  BOOST_REQUIRE_EQUAL(sent.size(), 1U);
  const auto& actual = sent.front().wireEncode();
  BOOST_CHECK_EQUAL_COLLECTIONS(actual.begin(), actual.end(),
                                expected.begin(), expected.end());
  BOOST_CHECK_EQUAL(sent.front().getContent().value_size(), payload.size());
  BOOST_CHECK_EQUAL(matchingInterests, 0U);
}

BOOST_AUTO_TEST_CASE(OwnedExactPublicationCacheOccupancyProbe)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& provider = environment.provider(0);
  const ndn::Buffer payload(5000, 0x52);
  std::size_t sequence = 0;
  for (const std::size_t target : {0U, 256U, 4096U, 16384U}) {
    const auto before = ndn_service_framework::test::TensorOriginalOracle::fillUnrelated(
      provider, environment.keyChain(), target);
    for (std::size_t sample = 0; sample < 16; ++sample) {
      auto name = ndn::Name(provider.getName()).append("SPEC216").append("TENSOR")
                    .appendNumber(sequence++);
      std::vector<std::shared_ptr<const ndn::Data>> originals;
      const auto started = std::chrono::steady_clock::now();
      const bool published = ndn_service_framework::test::TensorOriginalOracle::publish(
        provider, name, payload, originals);
      const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started).count();
      BOOST_REQUIRE(published);
      BOOST_REQUIRE_EQUAL(originals.size(), 1U);
      BOOST_CHECK(originals.front()->getName() == name);
      const auto& content = originals.front()->getContent();
      BOOST_REQUIRE_EQUAL(content.value_size(), payload.size());
      BOOST_CHECK(std::equal(content.value_begin(), content.value_end(), payload.begin()));
      BOOST_TEST_MESSAGE("SPEC216_OWNED_PUBLICATION_CACHE_SAMPLE entriesBefore="
                         << before + sample << " sample=" << sample << " duration_ns=" << ns);
    }
  }
}

BOOST_AUTO_TEST_CASE(OwnedExactPublicationPreservesStaleAndMixedBatchConflicts)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& provider = environment.provider(0);
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  const auto prefix = ndn::Name(provider.getName()).append("SPEC216");
  const auto existing = ndn::Name(prefix).append("EXISTING");
  const auto fresh = ndn::Name(prefix).append("FRESH");
  const auto staleName = ndn::Name(prefix).append("STALE");
  const ndn::Buffer payload{0x51, 0x52};
  std::vector<std::shared_ptr<const ndn::Data>> originals, retry;
  BOOST_REQUIRE(Oracle::publish(provider, existing, payload, originals));
  BOOST_REQUIRE_EQUAL(originals.size(), 1U);
  BOOST_REQUIRE(Oracle::publish(provider, existing, payload, retry));
  BOOST_REQUIRE_EQUAL(retry.size(), 1U);
  BOOST_CHECK(retry.front()->wireEncode() == originals.front()->wireEncode());

  auto conflicting = std::make_shared<ndn::Data>(*originals.front());
  conflicting->setContent(ndn::Buffer{0x42});
  environment.keyChain().sign(*conflicting, ndn::security::signingByCertificate(
    provider.getSigningCertificateName()));
  Oracle::poison(provider, *conflicting);
  retry.clear();
  BOOST_CHECK_THROW(Oracle::publishBatch(provider, {{fresh, payload}, {existing, payload}},
                                        retry), std::invalid_argument);
  BOOST_CHECK(retry.empty());
  BOOST_CHECK(!Oracle::contains(provider, fresh));

  auto stale = std::make_shared<ndn::Data>(staleName);
  stale->setFreshnessPeriod(ndn::time::milliseconds(0));
  stale->setContent(payload);
  environment.keyChain().sign(*stale, ndn::security::signingByCertificate(
    provider.getSigningCertificateName()));
  Oracle::poisonStale(provider, *stale);
  environment.pumpUntil([&] { return !Oracle::contains(provider, staleName, true); });
  BOOST_REQUIRE(Oracle::contains(provider, staleName));
  BOOST_REQUIRE(!Oracle::contains(provider, staleName, true));
  BOOST_CHECK_THROW(Oracle::publish(provider, staleName, payload, retry), std::invalid_argument);
  BOOST_CHECK(!Oracle::contains(provider, staleName, true));
}

BOOST_AUTO_TEST_CASE(PendingExactInterestChurnKeepsOnlyLiveFifoOwners)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& provider = environment.provider(0);
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  ndn_service_framework::test::ScopedPendingImsLimit limit("8");
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 0U);
  BOOST_REQUIRE_EQUAL(Oracle::pendingPrefixSize(provider), 0U);
  const auto root = ndn::Name(provider.getName()).append("SPEC218").append("PENDING");
  const auto anchor = ndn::Name(root).append("ANCHOR");
  Oracle::remember(provider, Oracle::pendingInterest(anchor));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 1U);
  for (std::size_t round = 0; round < 128; ++round) {
    const auto transient = ndn::Name(root).append("CHURN").appendNumber(round);
    Oracle::remember(provider, Oracle::pendingInterest(transient));
    BOOST_REQUIRE(Oracle::satisfy(provider, transient));
    BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 1U);
    BOOST_REQUIRE(Oracle::pendingExactConsistent(provider));
    BOOST_CHECK(Oracle::pendingExactContains(provider, anchor, true));
    // A renewal keeps the anchor's single FIFO slot.
    Oracle::remember(provider, Oracle::pendingInterest(anchor));
    BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 1U);
  }
  const auto expired = ndn::Name(root).append("EXPIRED");
  Oracle::remember(provider, Oracle::pendingInterest(
    expired, false, true, ndn::time::milliseconds(0)));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 2U);
  // The next remember prunes the expired waiter from list and bucket.
  Oracle::remember(provider, Oracle::pendingInterest(anchor));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 1U);
  BOOST_CHECK(!Oracle::pendingExactContains(provider, expired, true));
  BOOST_CHECK(Oracle::pendingExactConsistent(provider));
  BOOST_CHECK_EQUAL(Oracle::pendingPrefixSize(provider), 0U);
  const auto names = Oracle::pendingExactNames(provider);
  BOOST_REQUIRE_EQUAL(names.size(), 1U);
  BOOST_CHECK(names.front() == anchor);
}

BOOST_AUTO_TEST_CASE(PendingExactInterestCapacityEvictsOldestLiveFifoOwner)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& provider = environment.provider(0);
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  ndn_service_framework::test::ScopedPendingImsLimit limit("3");
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 0U);
  BOOST_REQUIRE_EQUAL(Oracle::pendingPrefixSize(provider), 0U);
  const auto root = ndn::Name(provider.getName()).append("SPEC218").append("CAP");
  const auto anchor = ndn::Name(root).append("ANCHOR");
  const auto a = ndn::Name(root).append("A");
  const auto b = ndn::Name(root).append("B");
  const auto c = ndn::Name(root).append("C");
  const auto d = ndn::Name(root).append("D");
  Oracle::remember(provider, Oracle::pendingInterest(anchor));
  Oracle::remember(provider, Oracle::pendingInterest(a));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 2U);
  BOOST_REQUIRE(Oracle::satisfy(provider, a));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 1U);
  Oracle::remember(provider, Oracle::pendingInterest(b));
  Oracle::remember(provider, Oracle::pendingInterest(a));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 3U);
  Oracle::remember(provider, Oracle::pendingInterest(c));
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(provider), 3U);
  BOOST_CHECK(!Oracle::pendingExactContains(provider, anchor, true));
  BOOST_CHECK(Oracle::pendingExactContains(provider, b, true));
  BOOST_CHECK(Oracle::pendingExactContains(provider, a, true));
  BOOST_CHECK(Oracle::pendingExactContains(provider, c, true));
  Oracle::remember(provider, Oracle::pendingInterest(d));
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(provider), 3U);
  // The oldest live waiter B is evicted. The earlier satisfied A must not
  // leave a stale FIFO entry that removes the reinserted A instead.
  BOOST_CHECK(!Oracle::pendingExactContains(provider, b, true));
  BOOST_CHECK(Oracle::pendingExactContains(provider, a, true));
  BOOST_CHECK(Oracle::pendingExactContains(provider, c, true));
  BOOST_CHECK(Oracle::pendingExactContains(provider, d, true));
  const auto names = Oracle::pendingExactNames(provider);
  BOOST_REQUIRE_EQUAL(names.size(), 3U);
  BOOST_CHECK(names[0] == a);
  BOOST_CHECK(names[1] == c);
  BOOST_CHECK(names[2] == d);
  BOOST_CHECK(Oracle::pendingExactConsistent(provider));
}

BOOST_AUTO_TEST_CASE(PendingImsRenewalAndPrefixFifoPreserveLiveOwners)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& provider = environment.provider(0);
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  ndn_service_framework::test::ScopedPendingImsLimit limit("8");
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 0U);
  BOOST_REQUIRE_EQUAL(Oracle::pendingPrefixSize(provider), 0U);
  const auto root = ndn::Name(provider.getName()).append("SPEC218").append("RENEW");
  const auto exact = ndn::Name(root).append("EXACT");
  const auto prefix1 = ndn::Name(root).append("PREFIX1");
  const auto prefix2 = ndn::Name(root).append("PREFIX2");
  Oracle::remember(provider, Oracle::pendingInterest(exact, false, true));
  Oracle::remember(provider, Oracle::pendingInterest(exact, false, false));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 2U);
  BOOST_CHECK(Oracle::pendingExactContains(provider, exact, true));
  BOOST_CHECK(Oracle::pendingExactContains(provider, exact, false));
  const auto expiryBefore = Oracle::pendingExactExpiry(provider, exact, true);
  Oracle::remember(provider, Oracle::pendingInterest(
    exact, false, true, ndn::time::seconds(120)));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 2U);
  BOOST_CHECK(Oracle::pendingExactExpiry(provider, exact, true) > expiryBefore);
  const auto freshness = Oracle::pendingExactFreshness(provider);
  BOOST_REQUIRE_EQUAL(freshness.size(), 2U);
  BOOST_CHECK(freshness[0]);
  BOOST_CHECK(!freshness[1]);

  Oracle::remember(provider, Oracle::pendingInterest(prefix1, true, true));
  Oracle::remember(provider, Oracle::pendingInterest(prefix2, true, true));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(provider), 2U);
  BOOST_REQUIRE_EQUAL(Oracle::pendingPrefixSize(provider), 2U);
  BOOST_REQUIRE(Oracle::satisfy(provider, exact));
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(provider), 0U);
  BOOST_CHECK_EQUAL(Oracle::pendingPrefixSize(provider), 2U);
  BOOST_REQUIRE(Oracle::satisfy(provider, ndn::Name(prefix1).append("CHILD")));
  const auto prefixes = Oracle::pendingPrefixNames(provider);
  BOOST_REQUIRE_EQUAL(prefixes.size(), 1U);
  BOOST_CHECK(prefixes.front() == prefix2);
  BOOST_REQUIRE(Oracle::satisfy(provider, ndn::Name(prefix2).append("CHILD")));
  BOOST_CHECK_EQUAL(Oracle::pendingPrefixSize(provider), 0U);
  BOOST_CHECK(Oracle::pendingExactConsistent(provider));
}

void
probeCancelledSourcePending(ndn::DummyClientFace& face, ndn::KeyChain& keyChain,
                            const ndn::Name& producer,
                            const std::map<ndn::Name, ndn::Interest>& issued)
{
  // A matching synchronous receive detects any surviving source Interest.
  // No Face is pumped and these packets never enter IMS or a transport.
  // Unlike a global pending count, this excludes unrelated protocol reads.
  for (const auto& [name, interest] : issued) {
    ndn::Data probe(name);
    probe.setFreshnessPeriod(ndn::time::seconds(1));
    keyChain.sign(probe, ndn::security::signingByIdentity(producer));
    const bool observable = interest.matchesData(probe);
    BOOST_CHECK_MESSAGE(observable, "pending source probe cannot match " << name);
    if (!observable) continue;
    const auto before = face.getNPendingInterests();
    face.receive(probe);
    const auto after = face.getNPendingInterests();
    BOOST_TEST_MESSAGE("SOURCE_PENDING_PROBE name=" << name
      << " canBePrefix=" << interest.getCanBePrefix()
      << " mustBeFresh=" << interest.getMustBeFresh()
      << " before=" << before << " after=" << after);
    BOOST_CHECK_MESSAGE(before == after, "cancelled source still pending: " << name);
  }
}

enum class ReadyExecutor { DEFAULT, APPLICATION, CORE_FETCH, CORE_HANDLER };

void
runTransfer(const std::string& mode, bool enableSpeculation = true,
            std::size_t repeatedFetches = 0, std::size_t prefetchWorkerCount = 0,
            bool checkpointFinalize = false, ReadyExecutor readyExecutor = ReadyExecutor::DEFAULT,
            bool groupMac = false)
{
  const bool collectTransferObservations = mode != "inline-quiet";
  const bool shareApplicationWorker = readyExecutor == ReadyExecutor::APPLICATION;
  const bool shareCoreHandler = readyExecutor == ReadyExecutor::CORE_HANDLER;
  const bool holdQueuedReadyTask = mode == "inline-pool-cancel-queued";
  // Compiled interval inline-root setup is moved to the independent ready
  // executor; the barrier case proves the first-read path does not use it.
  const bool deferredInlineRoot = mode == "inline-deferred" ||
    mode == "inline-deferred-cancel";
  const bool deferredBarrier = mode == "inline-deferred-barrier";
  const bool cancelManifestMembers = mode == "manifest-authenticated-cancel";
  const bool failPreparation = mode == "serial-member-prepare-failure";
  const bool serialMember = failPreparation || mode == "serial-member-cancel" ||
                            mode == "serial-member-poll-cancel" ||
                            mode == "serial-member-publish";
  const bool fullLarge = mode == "tp-pair-large";
  const bool pairWindow = mode == "tp-pair-window" || fullLarge;
  const bool pair = mode == "pp-pair" || mode == "tp-pair" || pairWindow;
  const bool manifestMac = mode == "manifest-authenticated-mac";
  const bool corruptRefill = mode == "manifest-overlap-corrupt-refill";
  const bool overlap = corruptRefill || mode == "manifest-overlap" ||
    mode == "manifest-overlap-flat" ||
                       mode == "manifest-overlap-corrupt";
  bool holdRoot = overlap;
  const bool manifestAuthenticated =
    mode == "manifest-authenticated" || cancelManifestMembers || manifestMac || overlap ||
    mode == "manifest-no-credit";
  const bool cancelInlineOverflow = mode == "inline-oversize-cancel";
  const bool inlineOversize = mode == "inline-oversize" || cancelInlineOverflow;
  const bool cancelRollingMembers = mode == "inline-multi-window-cancel";
  const bool rollingMembers = mode == "inline-multi-window" || cancelRollingMembers;
  const bool inlineWithMembers = mode == "inline-members" || rollingMembers;
  bool holdManifestMember = (manifestAuthenticated || inlineOversize || inlineWithMembers) &&
    prefetchWorkerCount != 0;
  std::optional<ndn::Data> heldManifestMember;
  std::optional<ndn::Data> heldRefill;
  const uint32_t manifestSourceSegments = mode == "manifest-overlap-flat" ? 8 : 129;
  const bool largerDiskSegments = mode == "large-disk-publication-7600";
  const bool largeDiskPublication = mode == "large-disk-publication" || largerDiskSegments;
  const bool sharedCancellation = mode == "shared-tp-cancel";
  const bool sharedPending = mode == "shared-tp-pending";
  const bool sharedTimeout = mode == "shared-tp-late-timeout";
  const bool sharedLate = sharedTimeout || mode == "shared-tp-late" ||
                          mode == "shared-tp-late-cancel";
  const bool sharedReady = sharedPending || sharedLate || mode == "shared-tp-ready";
  const bool sharedWindow = sharedReady || mode == "shared-tp-window";
  const bool sharedExact = mode == "shared-tp-exact";
  const bool sharedFanout = mode == "shared-tp-partial" || sharedCancellation ||
                            sharedWindow || sharedExact;
  const bool manifestLate = mode == "manifest-late";
  const bool manifestTimeout = mode == "manifest-timeout";
  const bool segmentTimeout = mode == "segment-timeout";
  const bool shortDeadline = manifestLate || manifestTimeout || segmentTimeout;
  const bool inlineDelivery = mode.rfind("inline", 0) == 0;
  const bool observedSizing = mode.rfind("inline-observed", 0) == 0;
  const bool windowCancellation = mode == "inline-window-cancel";
  const bool windowRefill = mode == "inline-window-refill";
  const bool windowGrowth = mode == "inline-window-growth";
  const bool windowMark = mode == "inline-window-mark";
  const bool windowLoss = mode == "inline-window-loss";
  const bool adaptiveWindow = windowGrowth || windowMark || windowLoss;
  const bool boundedWindow = mode == "inline-window" || windowCancellation || windowRefill ||
    adaptiveWindow || mode == "prefetch" || mode == "inline-prefetch";
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = sharedFanout ? 3 : 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  environment.enableProductionIngressForTest();
  environment.disconnectProviderPeerTransportForTest();

  auto& producerFace = environment.providerFace(0);
  auto& consumerFace = environment.providerFace(1);
  auto& producer = environment.provider(0);
  auto& consumer = environment.provider(1);
  if (shareCoreHandler) {
    consumer.setHandlerThreads(1);
    consumer.enableHandlerForCollaborationCompletions();
  }
  ndn::Scheduler deliveryScheduler(consumerFace.getIoContext());
  std::set<ndn::Name> unansweredSegments;
  std::size_t maximumUnansweredSegments = 0;
  std::function<void()> cancelWindowFetch;
  bool windowCancellationRequested = false;
  std::optional<ndn::Data> heldWindowSegment;
  bool heldWindowSegmentReleased = false;
  bool refilledBeforeHeldReply = false;
  std::size_t windowLossTargetInterests = 0;
  std::size_t windowLossDroppedReplies = 0;
  const auto releaseWindowSegment = [&] {
    heldWindowSegmentReleased = true;
    if (heldWindowSegment) {
      unansweredSegments.erase(heldWindowSegment->getName());
      consumerFace.receive(*heldWindowSegment);
      heldWindowSegment.reset();
    }
  };
  std::size_t mutations = 0;
  std::size_t segmentInterests = 0;
  std::set<ndn::Name> requestedSegments;
  std::map<ndn::Name, ndn::Interest> earlyInterests;
  std::atomic<std::size_t> manifestInterests{0};
  std::size_t segmentNamesBeforeManifest = 0;
  std::optional<ndn::Data> heldManifest;
  bool holdObservedManifest = false;
  std::mutex manifestNameMutex;
  std::condition_variable manifestSent;
  std::string expectedManifestUri;
  std::map<ndn::Name, ndn::Interest> issuedSourceInterests;
  std::size_t sourceInterestTransmissions = 0;
  bool holdManifestInterests = false;
  std::vector<ndn::Interest> heldManifestInterests;
  ndn::signal::ScopedConnection forwardInterest = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        bool isExpectedManifest = false;
        {
          std::lock_guard<std::mutex> lock(manifestNameMutex);
          isExpectedManifest = !expectedManifestUri.empty() &&
            interest.getName() == ndn::Name(expectedManifestUri);
          if (!expectedManifestUri.empty() &&
              ndn::Name(expectedManifestUri).getPrefix(-1).isPrefixOf(interest.getName())) {
            issuedSourceInterests.insert_or_assign(interest.getName(), interest);
            ++sourceInterestTransmissions;
          }
          if (isExpectedManifest) ++manifestInterests;
        }
        if (isExpectedManifest) {
          manifestSent.notify_all();
          if (holdManifestInterests) {
            heldManifestInterests.push_back(interest);
            return;
          }
        }
        if (mode == "prefetch-renewals" &&
            (isExpectedManifest || (interest.getName().size() >= 2 && interest.getName().get(-2) == ndn::name::Component("DATA") && interest.getName().get(-1).isSegment()))) {
          earlyInterests.emplace(interest.getName(), interest);
        }
        const auto sourceName = manifestAuthenticated && !interest.getName().empty() &&
            interest.getName().at(-1).isImplicitSha256Digest()
          ? interest.getName().getPrefix(-1) : interest.getName();
        if (sourceName.size() >= 2 && sourceName.get(-2) == ndn::name::Component("DATA") &&
            sourceName.get(-1).isSegment()) {
          if (manifestAuthenticated && !overlap) {
            BOOST_CHECK(interest.getName().at(-1).isImplicitSha256Digest());
          }
          ++segmentInterests;
          if (windowLoss && sourceName.at(-1).toSegment() == 1)
            ++windowLossTargetInterests;
          requestedSegments.insert(sourceName);
          if (segmentTimeout) return;
          if (observedSizing && holdObservedManifest) {
            if (mode == "inline-observed-cancel") {
              cancelWindowFetch();
              return;
            }
            if (heldManifest) {
              segmentNamesBeforeManifest = requestedSegments.size();
              consumerFace.receive(*heldManifest);
              heldManifest.reset();
            }
          }
          if (boundedWindow) {
            unansweredSegments.insert(interest.getName());
            maximumUnansweredSegments = std::max(
              maximumUnansweredSegments, unansweredSegments.size());
            if (windowRefill && interest.getName().get(-1).toSegment() == 17) {
              refilledBeforeHeldReply = !heldWindowSegmentReleased &&
                heldWindowSegment.has_value();
              releaseWindowSegment();
            }
          }
          if ((mode == "prefetch" || mode == "prefetch-bytes" ||
               mode == "prefetch-chunk") && requestedSegments.size() == 13 && heldManifest) {
            segmentNamesBeforeManifest = requestedSegments.size();
            consumerFace.receive(*heldManifest);
            heldManifest.reset();
          }
          if (mode == "inline-prefetch" && requestedSegments.size() == 12 && heldManifest) {
            segmentNamesBeforeManifest = requestedSegments.size();
            consumerFace.receive(*heldManifest);
            heldManifest.reset();
          }
        }
        producerFace.receive(interest);
      });
  ndn::signal::ScopedConnection forwardData = producerFace.onSendData.connect(
    [&] (const ndn::Data& data) {
    const bool root = data.getName().get(-1) == ndn::name::Component("MANIFEST");
    if (root && holdRoot) {
      heldManifest = data;
      return;
    }
    if (observedSizing && root && holdObservedManifest && requestedSegments.empty()) {
      heldManifest = data;
      return;
    }
    if ((mode == "prefetch" || mode == "prefetch-bytes" ||
         mode == "prefetch-chunk") && root && requestedSegments.size() < 13) {
      // Deterministic barrier: a manifest-dependent implementation cannot
      // satisfy this oracle by issuing the remaining names after its reply.
      heldManifest = data;
      return;
    }
    if (mode == "inline-prefetch" && root && requestedSegments.size() < 12) {
      heldManifest = data;
      return;
    }
    if (root && segmentNamesBeforeManifest == 0)
      segmentNamesBeforeManifest = requestedSegments.size();
    const bool segment = (data.getName().size() >= 2 && data.getName().get(-2) == ndn::name::Component("DATA") && data.getName().get(-1).isSegment());
    if (corruptRefill && segment &&
        data.getName().at(-1).toSegment() == manifestSourceSegments - 1) {
      heldRefill = data;
      return;
    }
    const auto heldIndex = rollingMembers ? 3U : inlineWithMembers ? 1U : 0U;
    if (holdManifestMember && segment &&
        data.getName().at(-1).toSegment() == heldIndex) {
      heldManifestMember = data;
      return;
    }
    if (mutations == 0 && ((root && (mode == "signature" || mode == "bounds" ||
                                   mode == "inline-corrupt" || mode == "inline-observed-corrupt" ||
                                   mode == "inline-compressed-binding")) ||
                          (segment && mode == "ciphertext"))) {
      ++mutations;
      auto modified = data;
      ndn::Buffer content(data.getContent().value(),
                          data.getContent().value() + data.getContent().value_size());
      if (mode == "bounds") {
        // The contract places three little-endian u64 bounds after the marker
        // and content digest. Claim a consistent size just above maxBytes.
        const std::size_t offset =
          4 + std::string("TensorObjectManifestV1ContextCompact").size() + 32;
        const std::uint64_t total = (2U << 20) + 1;
        const std::uint64_t values[] = {total, 7000, 1 + (total - 1) / 7000};
        BOOST_REQUIRE_GE(content.size(), offset + sizeof(values));
        for (std::size_t field = 0; field < 3; ++field) {
          for (std::size_t byte = 0; byte < 8; ++byte) {
            content[offset + 8 * field + byte] = (values[field] >> (8 * byte)) & 0xff;
          }
        }
      }
      else if (mode == "inline-compressed-binding") {
        const std::vector<std::uint8_t> wire(content.begin(), content.end());
        auto framed = decodeTensorManifestWithFirstSegment(
          wire, ndn::MAX_NDN_PACKET_SIZE);
        BOOST_REQUIRE_GE(framed.first.size(), 8U);
        // Mutate the inner manifest while retaining its original Producer
        // signature, then re-sign only the outer Data.
        framed.first[framed.first.size() - 8] ^= 1;
        const auto changed = encodeTensorManifestWithFirstSegment(
          framed.first, framed.second, ndn::MAX_NDN_PACKET_SIZE);
        content.assign(changed.begin(), changed.end());
      }
      else {
        content.back() ^= 1;
      }
      modified.setContent(content);
      // Preserve the expected outer producer identity, so rejection must come
      // from the real tensor verifier, not the NDN signer-name check.
      environment.keyChain().sign(modified, ndn::security::signingByCertificate(
        producer.getSigningCertificateName()));
      consumerFace.receive(modified);
    }
    else {
      if (boundedWindow && segment) {
        if (windowRefill && data.getName().get(-1).toSegment() == 1 &&
            !heldWindowSegmentReleased) {
          if (!heldWindowSegment) {
            heldWindowSegment = data;
            // Let the fixed-batch implementation finish, but fail the refill
            // property independently of a transport timeout or payload check.
            deliveryScheduler.schedule(ndn::time::milliseconds(1500), releaseWindowSegment);
          }
          return;
        }
        auto packet = std::make_shared<ndn::Data>(data);
        // Suppress every reply to the initial segment Interest. An identical
        // second reply to that Interest must not satisfy the simulated loss.
        if (windowLoss && data.getName().get(-1).toSegment() == 1 &&
            windowLossTargetInterests == 1) {
          ++windowLossDroppedReplies;
          return;
        }
        if (windowMark) packet->setTag(std::make_shared<ndn::lp::CongestionMarkTag>(1));
        deliveryScheduler.schedule(ndn::time::milliseconds(2), [&, packet] {
          unansweredSegments.erase(packet->getName());
          if (windowCancellation && !windowCancellationRequested) {
            windowCancellationRequested = true;
            cancelWindowFetch();
          }
          consumerFace.receive(*packet);
        });
      }
      else {
        consumerFace.receive(data);
      }
    }
  });

  ProviderGroupCoordinatorOptions options;
  options.wrapEpochKey = [&] (const std::string& provider, const ProviderGroupBytes& key) {
    const auto keyName = provider == producer.getName().toUri() ? producer.getSigningKeyName() :
      sharedFanout && provider == environment.provider(2).getName().toUri()
        ? environment.provider(2).getSigningKeyName() : consumer.getSigningKeyName();
    const auto publicKey = environment.keyChain().getPib()
      .getIdentity(keyName.getPrefix(-2)).getKey(keyName).getPublicKey();
    const auto wrapped = wrapSelectionGatedInputKey(
      ndn::Buffer(key.begin(), key.end()), publicKey);
    return ProviderGroupBytes(wrapped.begin(), wrapped.end());
  };
  options.groupMac = groupMac;
  if (pair || groupMac) {
    options.localProvider = producer.getName().toUri();
    options.unwrapEpochKey = [&](const std::string& recipient, const ProviderGroupBytes& wrapped) {
      const auto certificate = recipient == producer.getName().toUri()
        ? producer.getSigningCertificateName()
        : sharedFanout && recipient == environment.provider(2).getName().toUri()
          ? environment.provider(2).getSigningCertificateName()
          : consumer.getSigningCertificateName();
      const auto key = unwrapSelectionGatedInputKey(
        ndn::Buffer(wrapped.begin(), wrapped.end()), certificate, environment.keyChain());
      return ProviderGroupBytes(key.begin(), key.end());
    };
  }
  std::size_t packets = 0;
  std::map<ndn::Name, ndn::Buffer> uniquePackets;
  std::map<ndn::Name, ndn::Buffer> replayedWires;
  bool captureReplayedWires = false;
  std::size_t largestPacket = 0;
  ndn::signal::ScopedConnection observe = producerFace.onSendData.connect([&] (const ndn::Data& data) {
    bool tensorPacket = false;
    {
      std::lock_guard<std::mutex> lock(manifestNameMutex);
      tensorPacket = !expectedManifestUri.empty() &&
        ndn::Name(expectedManifestUri).getPrefix(-1).isPrefixOf(data.getName());
    }
    if (tensorPacket) {
      if (groupMac)
        BOOST_CHECK_EQUAL(data.getSignatureType(), ndn::tlv::SignatureHmacWithSha256);
      ++packets;
      const auto& wire = data.wireEncode();
      const ndn::Buffer bytes(wire.begin(), wire.end());
      if (captureReplayedWires) replayedWires.insert_or_assign(data.getName(), bytes);
      const auto inserted = uniquePackets.emplace(data.getName(), bytes);
      BOOST_CHECK(inserted.second || inserted.first->second == bytes);
      largestPacket = std::max(largestPacket, data.wireEncode().size());
      BOOST_CHECK_LE(data.wireEncode().size(), ndn::MAX_NDN_PACKET_SIZE);
    }
  });

  const auto sha = [] (char value) {
    return std::string("sha256:") + std::string(64, value);
  };
  const ndn::Name requestId("/request/v3-exact-dependency");
  const std::string planDigest = sha('1');
  const std::string groupId = "group-v3-exact";
  const std::string sourceLayout = sha('2');
  const std::string targetLayout = sha('3');
  const std::string tensorDigest = sha('4');

  GroupOperationV1 operation;
  const bool semanticFeedback = mode == "feedback-semantic";
  const bool feedback = mode == "feedback" || mode == "feedback-next" || semanticFeedback;
  operation.operationIndex = feedback ? (mode == "feedback" ? 2 : 5) : 7;
  if (observedSizing && mode != "inline-observed-prefill") operation.operationIndex = 15;
  operation.kind = pair ? (mode == "pp-pair" ? "PIPELINE" : "TENSOR_PARTIAL") :
    serialMember ? "EXPERT_DISPATCH" : feedback ? "TOKEN_FEEDBACK" :
    (sharedFanout || deferredInlineRoot || deferredBarrier) ? "TENSOR_PARTIAL" :
    "PIPELINE_TRANSFER";
  operation.producerRanks = {"0"};
  operation.consumerRanks = {"1"};
  if (sharedFanout) operation.consumerRanks.push_back("2");
  operation.tensorLayoutDigest = sourceLayout;
  operation.maxBytes = largeDiskPublication ? 64U << 20 : 2U << 20;
  operation.maxSegments = largeDiskPublication ? 16384 : 300;

  auto producerCoordinator =
      std::make_shared<ProviderGroupCoordinator>(options);
  const auto inflightBudget =
    fullLarge ? 3U << 20 :
    mode == "manifest-no-credit" ? ndn::MAX_NDN_PACKET_SIZE - 1 :
    mode == "manifest-overlap-flat" ? 18 * ndn::MAX_NDN_PACKET_SIZE :
    largeDiskPublication ? operation.maxBytes :
    (mode == "packed-operation-bounds" || mode == "inline-packed-publish-bounds") ?
      4U << 20 : mode == "prefetch-budget" ? 100000 :
      rollingMembers ? 29000 :
      enableSpeculation ? 2U << 20 : ndn::MAX_NDN_PACKET_SIZE;
  std::vector<GroupOperationV1> permittedOperations{operation};
  if (observedSizing) {
    for (const auto index : {7U, 15U, 23U, 31U}) {
      if (index == operation.operationIndex) continue;
      auto next = operation;
      next.operationIndex = index;
      permittedOperations.push_back(std::move(next));
    }
    std::sort(permittedOperations.begin(), permittedOperations.end(),
      [] (const auto& left, const auto& right) {
        return left.operationIndex < right.operationIndex;
      });
  }
  std::vector<GroupMemberV1> members{
    {producer.getName().toUri(), 0, "offer-producer", producer.getName().toUri(), serialMember || pair},
    {consumer.getName().toUri(), 1, "offer-consumer", consumer.getName().toUri(), serialMember || pair}};
  if (sharedFanout) {
    const auto name = environment.provider(2).getName().toUri();
    members.push_back({name, 2, "offer-second-consumer", name});
  }
  if (groupMac) {
    for (auto& member : members)
      member.supportsEdgeSalt = true;
  }
  const auto capability = producerCoordinator->createCapability(
      requestId.toUri(), "attempt-1", planDigest, groupId, 3, std::move(members),
      permittedOperations, inflightBudget,
      pair || sharedTimeout ? 200 : shortDeadline ? 700 : 5000, shortDeadline ? 1800 : 30000);
  const auto consumerWork = (sharedReady || mode == "prefetch" || mode == "prefetch-renewals" || adaptiveWindow ||
                             manifestAuthenticated || shareApplicationWorker ||
                             holdManifestMember)
    ? makeNativeWorkStatistics() : nullptr;
  if (mode == "prefetch") options.workStatistics = consumerWork;
  if (pair || groupMac) options.localProvider = consumer.getName().toUri();
  auto consumerCoordinator = std::make_shared<ProviderGroupCoordinator>(options);
  if (pair || groupMac) {
    consumerCoordinator->installCapability(capability.projectForProvider(options.localProvider),
                                            {}, true);
  }
  else {
    consumerCoordinator->installCapability(
      capability, producerCoordinator->epochKeyForProvider(producer.getName().toUri()), true);
  }

  NativeTensorEndpointV3 endpoint;
  endpoint.producerNamespace = producer.getName().toUri();
  endpoint.requester = profile.userIdentity.toUri();
  endpoint.requestId = requestId.toUri();
  endpoint.attempt = 1;
  endpoint.planDigest = planDigest;
  endpoint.groupId = groupId;
  endpoint.groupEpoch = "3";
  endpoint.operation = operation.kind;
  endpoint.round = operation.operationIndex;
  endpoint.namingOperationStride = feedback ? 3 : 0;
  if (observedSizing || sharedWindow || sharedExact) endpoint.namingOperationStride = 8;
  endpoint.sourceKind = "ROLE";
  endpoint.producerRole = feedback ? "S1R0" : "S0R0";
  endpoint.producerRank = 0;
  endpoint.consumerRole = feedback ? "S0R0" : "S1R0";
  endpoint.consumerRoles = (mode == "reuse" || sharedFanout) ?
    std::vector<std::string>{"S1R0", "S1R1"} : std::vector<std::string>{endpoint.consumerRole};
  endpoint.tensorId = feedback ? "input_ids" :
    sharedFanout ? "partial" : std::string(160, 't');
  endpoint.tensorDigest = tensorDigest;
  endpoint.layoutDigest = sourceLayout;
  endpoint.targetLayoutDigest = targetLayout;
  endpoint.microbatch = 0;
  endpoint.segmentCount = operation.maxSegments;
  endpoint.manifestDigest = sha('5');
  endpoint.securityProfile = "NDNSF_DATA_V1";
  endpoint.noProgressDeadlineMs = capability.noProgressMs;
  endpoint.hardDeadlineMs = capability.hardDeadlineMs;
  endpoint.inlineFirstSegment = inlineDelivery;
  if (manifestAuthenticated) {
    endpoint.segmentManifest = TensorSegmentManifestGeometry{manifestSourceSegments, 7000, !overlap};
  }
  if (sharedWindow)
    endpoint.segmentManifest = TensorSegmentManifestGeometry{sharedReady ? 3U : 21U, 7000, false};
  if (serialMember) {
    endpoint.segmentManifest = TensorSegmentManifestGeometry{
      static_cast<std::uint32_t>(operation.maxSegments), 7000, true};
  }
  if (semanticFeedback) {
    endpoint.namingStepId = "token-feedback";
    endpoint.namingPortId = "input_ids";
    endpoint.namingCapabilityDigest = "sha256:" + capability.capabilityDigest;
    endpoint.publicRequestId = "logical-123";
  }
  {
    auto identity = nativeEndpointJson(endpoint);
    identity.erase("endpoint_digest"); identity.erase("consumer_role");
    endpoint.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));
  }

  DependencyEdge edge;
  edge.scope = groupId;
  edge.producerRole = endpoint.producerRole;
  edge.consumerRole = endpoint.consumerRole;
  edge.consumerRoles = endpoint.consumerRoles;
  edge.plannedDataName = tensorObjectNamePrefix(endpoint);
  if (mode != "legacy") {
    // Exercise compact projections alongside callers using the URI-only edge.
    const auto objectName = makeTensorObjectName(endpoint);
    BOOST_REQUIRE_EQUAL(objectName.toUri(ndn::name::UriFormat::CANONICAL),
                        edge.plannedDataName);
    edge.projectedTensorName =
      std::make_shared<const ProjectedTensorName>(objectName);
    BOOST_REQUIRE_EQUAL(edge.projectedTensorName->uri(), edge.plannedDataName);
    BOOST_REQUIRE(edge.projectedTensorName->wire() == objectName.wireEncode());
  }
  edge.tensors = {endpoint.tensorId};
  edge.requestId = endpoint.requestId;
  edge.attemptEpoch = endpoint.attempt;
  edge.useNdnsfDataV1 = true;
  edge.collectiveOperationIndex = operation.operationIndex;
  edge.collectiveProducerRank = "0";
  edge.collectiveSourceLayoutDigest = sourceLayout;
  edge.collectiveTargetLayoutDigest = targetLayout;
  edge.collectiveTensorDigest = tensorDigest;
  edge.transportScope = groupId;
  edge.producerProvider = producer.getName().toUri();
  edge.declaredByV3 = true;
  edge.manifestDataName = tensorObjectManifestName(endpoint);
  edge.maxSegments = endpoint.segmentCount;
  edge.endpointDigest = endpoint.endpointDigest;
  edge.executionObjectDigest = computeTensorExecutionObjectDigest(endpoint);
  edge.namingOperationStride = endpoint.namingOperationStride;
  edge.namingStepId = endpoint.namingStepId;
  edge.namingPortId = endpoint.namingPortId;
  edge.namingCapabilityDigest = endpoint.namingCapabilityDigest;
  edge.publicRequestId = endpoint.publicRequestId;
  edge.planDigest = planDigest;
  edge.manifestContractDigest = endpoint.manifestDigest;
  edge.tensorDigest = tensorDigest;
  edge.layoutDigest = sourceLayout;
  edge.securityProfile = endpoint.securityProfile;
  edge.operationKind = operation.kind;
  edge.round = operation.operationIndex;
  edge.microbatch = 0;
  edge.noProgressDeadlineMs = capability.noProgressMs;
  edge.hardDeadlineMs = capability.hardDeadlineMs;
  edge.inlineFirstSegment = inlineDelivery;
  edge.segmentManifest = endpoint.segmentManifest;
  {
    std::lock_guard<std::mutex> lock(manifestNameMutex);
    expectedManifestUri = edge.manifestDataName;
  }

  ServiceProvider::CollaborationAssignment producerAssignment;
  producerAssignment.role = endpoint.producerRole;
  producerAssignment.service = profile.serviceName;
  // This transport fixture owns bounded authority; it does not test Core dispatch.
  producerAssignment.workDeadline = std::chrono::steady_clock::now() + 90s;
  producerAssignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationAssignment consumerAssignment;
  consumerAssignment.role = endpoint.consumerRole;
  consumerAssignment.service = profile.serviceName;
  consumerAssignment.workDeadline = producerAssignment.workDeadline;
  consumerAssignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationContext producerContext(
      producer, profile.userIdentity, requestId, RequestMessage(),
      producerAssignment);
  ServiceProvider::CollaborationContext consumerContext(
      consumer, profile.userIdentity, requestId, RequestMessage(),
      consumerAssignment);

  const bool legacy = mode == "legacy" || mode == "legacy-binding";
  const bool prefetch = mode.rfind("prefetch", 0) == 0 || mode == "inline-prefetch" || mode == "inline-cancel";
  const bool cancellation = mode == "cancel" || mode == "prefetch-cancel" || mode == "inline-cancel";
  const bool manual = legacy || mode == "hmac" || mode == "index" || mode == "packed-bounds" ||
    mode == "packed-operation-bounds" || mode == "packed-inflight-bounds";
  const bool compressed = mode.rfind("inline-compressed", 0) == 0;
  // Both URI profiles measured 7750 as 8577 standalone/8766 inline wire bytes.
  // Adding 100 leaves 123 bytes standalone headroom and crosses the signed
  // inline limit by 66; the actual wire assertions below verify the boundary.
  std::size_t chunkSize = 7000;
  if (legacy) chunkSize = 7;
  if (inlineOversize) chunkSize = 7850;
  if (rollingMembers) chunkSize = 3000;
  if (largerDiskSegments) chunkSize = 7600;
  TensorBundle original;
  original.name = endpoint.tensorId;
  original.payload.resize(inlineOversize ? chunkSize + 17 :
    sharedExact ? 32 * chunkSize + 17 :
    sharedReady ? 2 * chunkSize + 17 :
    sharedWindow ? 20 * chunkSize + 17 :
    rollingMembers ? 6 * chunkSize + 17 :
    (mode == "inline-single" || deferredInlineRoot || deferredBarrier) ? 5994 :
    manifestAuthenticated ? (manifestSourceSegments - 1) * chunkSize + 17 :
    fullLarge ? 256 * chunkSize + 17 : pairWindow ? 655360 :
    adaptiveWindow ? 64 * 7000 + 17 :
    (windowCancellation || windowRefill || mode == "inline-window") ? 20 * 7000 + 17 :
    (prefetch || boundedWindow) ? 12 * 7000 + 17 :
    mode.empty() ? 200 * 7000 + 17 : legacy ? 19 : 7017);
  for (std::size_t index = 0; index < original.payload.size(); ++index) {
    original.payload[index] = static_cast<std::uint8_t>(index * 31 + 7);
  }
  if (mode == "serial-member-publish" || pair || sharedExact) {
    // Unlike cancellation before delivery, a completed exact transfer
    // admits an encoded tensor bundle after opening all of its members.
    const auto count = static_cast<std::int64_t>(original.payload.size());
    original = makeEncodedTensorBundle(endpoint.tensorId, {
      NamedTensor{endpoint.tensorId, TensorElementType::UInt8, {count}, std::move(original.payload)}});
    BOOST_REQUIRE_GT(original.payload.size(), chunkSize);
    BOOST_REQUIRE_LE(original.payload.size(), inflightBudget);
  }
  if (largeDiskPublication) {
    std::vector<std::uint8_t> data((56U << 20) - 256);
    std::mt19937 bytes(271);
    std::generate(data.begin(), data.end(), [&] { return static_cast<std::uint8_t>(bytes()); });
    const auto count = static_cast<std::int64_t>(data.size());
    original = makeEncodedTensorBundle(endpoint.tensorId, {
      NamedTensor{endpoint.tensorId, TensorElementType::UInt8, {count}, std::move(data)}});
    BOOST_REQUIRE_LE(original.payload.size(), 56U << 20);
    BOOST_REQUIRE_GT(original.payload.size(), (56U << 20) - 256);
  }
  if (feedback) {
    NamedTensor token;
    token.name = "input_ids";
    token.elementType = TensorElementType::Int64;
    token.shape = {1, 1};
    const std::int64_t value = 7;
    token.payload.resize(sizeof(value));
    std::memcpy(token.payload.data(), &value, sizeof(value));
    original = makeEncodedTensorBundle(endpoint.tensorId, {std::move(token)});
  }
  if (compressed) {
    original = makeEncodedTensorBundle(endpoint.tensorId, {
      NamedTensor{"hidden", TensorElementType::Float32, {1, 4096},
                  std::vector<std::uint8_t>(4096 * sizeof(float), 0)}});
    BOOST_REQUIRE_GT(original.payload.size(), 2 * chunkSize);
  }
  if (mode == "packed-bounds" || mode == "inline-packed-opaque" ||
      mode == "packed-operation-bounds" || mode == "packed-inflight-bounds") {
    // The same bytes exercise explicit packed/opaque manifest semantics.
    // The packed header claims 64 MiB + 1, beyond its signed 8192-byte bound.
    original.payload = {'N', 'D', 'I', 'T', 'B', 'Z', '0', '1',
                        1, 0, 0, 4, 0, 0, 0, 0, 0x78};
  }
  if (pair || sharedExact) {
    const auto size = original.payload.size();
    const auto segments = static_cast<std::uint32_t>(1 + (size - 1) / chunkSize);
    endpoint.segmentManifest = TensorSegmentManifestGeometry{
      segments, static_cast<std::uint32_t>(chunkSize), false, size};
    auto identity = nativeEndpointJson(endpoint);
    identity.erase("endpoint_digest");
    identity.erase("consumer_role");
    endpoint.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));
    auto projected = projectTensorEndpoint(endpoint, groupId, endpoint.producerNamespace);
    BOOST_CHECK(projected.memberOnlyDataPlane);
    BOOST_CHECK_EQUAL(projected.expectedBytes, size);
    BOOST_CHECK_EQUAL(projected.expectedSegments, segments);
    BOOST_CHECK_NE(projected.plannedDataName, edge.plannedDataName);
    edge = std::move(projected);
    expectedManifestUri = edge.manifestDataName;
  }
  const auto producerWork = (mode == "prefetch" || sharedFanout || largeDiskPublication)
    ? makeNativeWorkStatistics() : nullptr;
  NdnsfCollaborationDependencyIo producerIo(
      producerContext, 5000, chunkSize, 60000, producerCoordinator, nullptr, 0, producerWork,
      largeDiskPublication ? 64U << 20 : mode == "disk" ? 1U << 20 : 0U,
      nullptr, {}, collectTransferObservations);
  const auto manifestKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x5a);
  if (manifestMac)
    ndnsf::di::PrefetchWorkerOracle::setMemberSessionMacKey(producerIo, manifestKey);
  std::shared_ptr<BoundedWorkerPool> sharedReadyWorkers;
  if (mode == "inline-pool-multi") {
    sharedReadyWorkers = std::make_shared<BoundedWorkerPool>("fixture shared DI readiness", 2);
    sharedReadyWorkers->setThreadCount(1);
    BOOST_CHECK_EQUAL(sharedReadyWorkers->getThreadCount(), 1U);
    BOOST_CHECK_EQUAL(sharedReadyWorkers->getStartedThreadCount(), 0U);
  }
  auto applicationWorker = shareApplicationWorker ? std::make_unique<ProviderRoleWorker>(1)
                                                 : nullptr;
  if (mode == "shared-tp-partial") {
    // A pending completion must not serialize the other independent SUM inputs.
    const auto submit = consumerContext.makeDependencyCompletionSubmitter(false, true);
    std::promise<void> gate;
    const auto release = gate.get_future().share();
    auto started = std::make_shared<std::promise<void>>();
    auto other = std::make_shared<std::promise<void>>();
    BOOST_REQUIRE(submit([started, release] {
      started->set_value();
      release.wait_for(3s);
    }));
    BOOST_REQUIRE(started->get_future().wait_for(1s) == std::future_status::ready);
    BOOST_REQUIRE(submit([other] { other->set_value(); }));
    BOOST_CHECK(other->get_future().wait_for(1s) == std::future_status::ready);
    gate.set_value();
    BOOST_CHECK_EQUAL(ndn_service_framework::test::TensorOriginalOracle::startedFetchWorkers(
                        consumer), 2U);
  }
  const auto submitCore = shareCoreHandler || readyExecutor == ReadyExecutor::CORE_FETCH
    ? consumerContext.makeDependencyCompletionSubmitter(shareCoreHandler)
    : std::function<bool(std::function<void()>)>{};
  if (submitCore && !cancelManifestMembers) {
    std::promise<void> releaseWorker;
    auto release = releaseWorker.get_future().share();
    auto started = std::make_shared<std::promise<void>>();
    auto startedFuture = started->get_future();
    BOOST_REQUIRE(submitCore([release, started] {
      started->set_value();
      release.wait();
    }));
    BOOST_REQUIRE(startedFuture.wait_for(1s) == std::future_status::ready);

    constexpr std::size_t MAX_SUBMISSIONS = 4096;
    auto completed = std::make_shared<std::atomic_size_t>(0);
    std::size_t accepted = 0;
    while (accepted < MAX_SUBMISSIONS && submitCore([completed] { ++*completed; })) {
      ++accepted;
    }
    BOOST_CHECK_NE(accepted, 0U);
    BOOST_CHECK_LT(accepted, MAX_SUBMISSIONS);
    BOOST_CHECK_EQUAL(ndn_service_framework::test::TensorOriginalOracle::startedFetchWorkers(
                        consumer), shareCoreHandler ? 0U : 1U);
    BOOST_CHECK_EQUAL(completed->load(), 0U);
    releaseWorker.set_value();
    environment.pumpUntil([&] { return completed->load() == accepted; });
    BOOST_CHECK_EQUAL(completed->load(), accepted);
  }
  auto submitReady = applicationWorker ? applicationWorker->dependencyReadySubmitter()
                                       : ProviderRoleWorker::DependencyReadySubmitter{};
  std::promise<std::function<void()>> queuedReadyTask;
  if (holdQueuedReadyTask) {
    submitReady = [&queuedReadyTask](auto task) {
      queuedReadyTask.set_value(std::move(task.run));
      return true;
    };
  }
  std::promise<std::function<void()>> deferredArmTask;
  auto deferredArmFuture = deferredArmTask.get_future();
  auto captureFirstReadyTask = std::make_shared<std::atomic_bool>(deferredInlineRoot);
  auto holdReadyTasks = std::make_shared<std::atomic_bool>(deferredBarrier);
  auto heldReadyMutex = std::make_shared<std::mutex>();
  auto heldReadyTasks = std::make_shared<std::vector<std::function<void()>>>();
  if (submitCore) {
    submitReady = [submitCore, captureFirstReadyTask, &deferredArmTask,
                   holdReadyTasks, heldReadyMutex, heldReadyTasks](auto task) {
      if (captureFirstReadyTask->exchange(false, std::memory_order_acq_rel)) {
        deferredArmTask.set_value(std::move(task.run));
        return true;
      }
      if (holdReadyTasks->load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(*heldReadyMutex);
        if (holdReadyTasks->load(std::memory_order_acquire)) {
          heldReadyTasks->push_back(std::move(task.run));
          return true;
        }
      }
      return submitCore(std::move(task.run));
    };
  }
  NdnsfCollaborationDependencyIo consumerIo(
      consumerContext, shortDeadline && !segmentTimeout ? 250 : 5000,
      chunkSize, 60000, consumerCoordinator,
      nullptr, prefetchWorkerCount, consumerWork, 0, sharedReadyWorkers,
      std::move(submitReady), collectTransferObservations,
      deferredInlineRoot || deferredBarrier);
  if (manifestMac)
    ndnsf::di::PrefetchWorkerOracle::setMemberSessionMacKey(consumerIo, manifestKey);
  cancelWindowFetch = [&consumerIo] { consumerIo.cancelPendingPrefetches(); };
  if (mode == "inline-packed-publish-bounds" || mode == "inline-packed-publish-inflight") {
    const auto rawBudget = mode == "inline-packed-publish-bounds" ?
      operation.maxBytes : capability.maxInflightBytes;
    const auto oversized = makeEncodedTensorBundle("raw-budget", {
      NamedTensor{"mask", TensorElementType::UInt8, {static_cast<std::int64_t>(rawBudget)},
                  std::vector<std::uint8_t>(rawBudget, 0)}});
    BOOST_REQUIRE_GT(oversized.payload.size(), rawBudget);
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", edge, oversized), std::length_error);
    BOOST_CHECK_EQUAL(packets, 0U);
    BOOST_CHECK(uniquePackets.empty());
    // The ordinary publication below must still reuse this endpoint safely.
  }
  if (semanticFeedback) {
    for (const auto& digest : {std::string{}, sha('e')}) {
      auto wrongProtection = edge;
      wrongProtection.namingCapabilityDigest = digest;
      const auto isWrongProtection = [](const std::invalid_argument& error) {
        return std::string(error.what()) == "C04 tensor reference protection capability mismatch";
      };
      BOOST_CHECK_EXCEPTION(producerIo.publishOutput("session-v3", wrongProtection, original),
                            std::invalid_argument, isWrongProtection);
      BOOST_CHECK_EXCEPTION(consumerIo.prefetchInput("session-v3", wrongProtection).get(),
                            std::invalid_argument, isWrongProtection);
      BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
      BOOST_CHECK_EQUAL(segmentInterests, 0U);
      BOOST_CHECK(uniquePackets.empty());
    }
    const auto attemptIndex = producer.getName().size() + 2 + 3;
    const ndn::Name plannedName(edge.plannedDataName);
    const auto& attempt = plannedName.get(attemptIndex);
    const auto attemptText = std::string(attempt.value_begin(), attempt.value_end());
    for (const auto& invalidAttempt : {
           ndn::name::Component("0" + attemptText),
           ndn::name::Component(ndn::tlv::KeywordNameComponent,
                                attempt.value_begin(), attempt.value_end())}) {
      auto wrongName = plannedName;
      wrongName.set(attemptIndex, invalidAttempt);
      auto rejected = edge;
      rejected.plannedDataName = wrongName.toUri(ndn::name::UriFormat::CANONICAL);
      rejected.manifestDataName = wrongName.append("MANIFEST").toUri(
        ndn::name::UriFormat::CANONICAL);
      const auto isWrongAttempt = [](const std::invalid_argument& error) {
        return std::string_view(error.what()) == "C04 N5 tensor reference readable fields mismatch";
      };
      BOOST_CHECK_EXCEPTION(producerIo.publishOutput("session-v3", rejected, original),
                            std::invalid_argument, isWrongAttempt);
      BOOST_CHECK_EXCEPTION(consumerIo.prefetchInput("session-v3", rejected).get(),
                            std::invalid_argument, isWrongAttempt);
      BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
      BOOST_CHECK_EQUAL(segmentInterests, 0U);
      BOOST_CHECK(uniquePackets.empty());
    }
  }
  if (mode == "admission") {
    std::vector<DependencyEdge> invalid;
    auto bad = edge; bad.declaredByV3 = false; invalid.push_back(bad);
    bad = edge; bad.producerProvider += "/transport"; invalid.push_back(bad);
    bad = edge; bad.operationKind = "TOKEN_FEEDBACK"; invalid.push_back(bad);
    bad = edge; bad.producerRole.clear(); invalid.push_back(bad);
    bad = edge; bad.namingOperationStride = 3; invalid.push_back(bad);
    bad = edge;
    // An unchanged typed name cannot authorize a different ordered bundle.
    auto serial = endpoint;
    serial.manifestDigest.clear();
    serial.endpointDigest.clear();
    serial.bundleTensorNames = {"first", "second"};
    ndnsf::di::detail::TensorEndpointSeries sequence(std::move(serial));
    auto projected = sequence.project(endpoint.round);
    std::swap(projected.bundleTensorNames[0], projected.bundleTensorNames[1]);
    const auto wrongBundle = [](const std::invalid_argument& error) {
      return std::string_view(error.what()) == "C04 tensor readable fields or commitment mismatch";
    };
    BOOST_CHECK_EXCEPTION(producerIo.publishOutput("session-v3", projected, original),
                          std::invalid_argument, wrongBundle);
    BOOST_CHECK_EXCEPTION(consumerIo.prefetchInput("session-v3", projected).get(),
                          std::invalid_argument, wrongBundle);
    // The copy keeps the original compact sidecar, so these stale public
    // planned/manifest names must fall back to the ordinary URI path and fail.
    auto foreignCategory = producer.getName(); foreignCategory.append("NDNSF-DI").append("blob");
    bad.plannedDataName = foreignCategory.toUri(ndn::name::UriFormat::CANONICAL);
    bad.manifestDataName = foreignCategory.append("MANIFEST").toUri(ndn::name::UriFormat::CANONICAL);
    invalid.push_back(bad);
    bad = edge;
    auto foreignKey = ndn::Name(edge.plannedDataName).getPrefix(-1);
    foreignKey.append(makeNamingDigestComponent(std::string(64, '9')));
    bad.plannedDataName = foreignKey.toUri(ndn::name::UriFormat::CANONICAL);
    bad.manifestDataName = foreignKey.append("MANIFEST").toUri(ndn::name::UriFormat::CANONICAL);
    invalid.push_back(bad);
    bad = edge;
    // The compact sidecar still matches plannedDataName, so a wrong public
    // manifest name must be rejected by the ordinary manifest check.
    bad.manifestDataName = edge.manifestDataName;
    bad.manifestDataName.back() = 'X';
    invalid.push_back(bad);
    for (const auto& rejected : invalid) {
      BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", rejected, original), std::exception);
      BOOST_CHECK_THROW(consumerIo.prefetchInput("session-v3", rejected).get(), std::exception);
      BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
      BOOST_CHECK_EQUAL(segmentInterests, 0U);
      BOOST_CHECK_EQUAL(packets, 0U);
      BOOST_CHECK(uniquePackets.empty());
    }
  }
  if (mode == "manifest-no-credit") {
    auto rejected = consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge);
    BOOST_REQUIRE(rejected.result.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK_THROW(rejected.result.get(), std::length_error);
    BOOST_CHECK_THROW(rejected.firstReadStarted.get(), std::length_error);
    BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
    BOOST_CHECK_EQUAL(segmentInterests, 0U);
    return;
  }
  if (mode == "quota") {
    TensorBundle oversized;
    oversized.name = original.name;
    oversized.payload.resize(64U * 1024U * 1024U + 1);
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", edge, oversized), std::length_error);
    BOOST_CHECK_EQUAL(packets, 0U);
    BOOST_CHECK(uniquePackets.empty());
    // The failed reservation must leave this same endpoint publishable.
  }
  const auto expectedSegments = 1 + (original.payload.size() - 1) / chunkSize;
  if (pair) {
    producerIo.setSignaturePathOnly(true);
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", edge, original), std::invalid_argument);
    producerIo.setSignaturePathOnly(false);
    auto altered = edge;
    ++altered.expectedBytes;
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", altered, original), std::invalid_argument);
    altered = edge;
    altered.consumerRoles.push_back("extra");
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", altered, original), std::invalid_argument);
    altered = edge;
    altered.collectiveProducerRank = "1";
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", altered, original), std::exception);
    auto pending = consumerIo.prefetchInput("session-v3", edge);
    environment.pumpUntil([&] { return segmentInterests > 0; });
    // Simulate a cold producer while continuing to pump the receiver Face.
    const auto readyAt = std::chrono::steady_clock::now() + 350ms;
    environment.pumpUntil([&] { return std::chrono::steady_clock::now() >= readyAt; });
    if (pairWindow) {
      BOOST_REQUIRE_GT(expectedSegments, 8U);
      BOOST_CHECK_EQUAL(requestedSegments.size(), expectedSegments);
      BOOST_CHECK(uniquePackets.empty());
    }
    BOOST_REQUIRE(pending.wait_for(0ms) != std::future_status::ready);
    producerIo.publishOutput("session-v3", edge, original);
    environment.pumpUntil([&] { return pending.wait_for(0ms) == std::future_status::ready; });
    BOOST_REQUIRE(pending.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK(pending.get().payload == original.payload);
    BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
    BOOST_CHECK_EQUAL(uniquePackets.size(), expectedSegments);
    for (const auto& [name, wire] : uniquePackets) {
      const ndn::Data packet(ndn::Block(std::make_shared<const ndn::Buffer>(wire)));
      BOOST_CHECK_EQUAL(packet.getSignatureType(), ndn::tlv::SignatureHmacWithSha256);
    }
    return;
  }
  if (serialMember) {
    ndnsf::di::PrefetchWorkerOracle::setMemberSessionMacKey(consumerIo, manifestKey);
    BOOST_CHECK_THROW(consumerIo.readSerialMemberInput("session-v3", edge, [] {}),
                      std::invalid_argument);
    edge.memberOnlyDataPlane = true;
    edge.expectedSegments = expectedSegments;
    edge.expectedBytes = original.payload.size();
    if (mode == "serial-member-publish") {
      ndnsf::di::PrefetchWorkerOracle::setMemberSessionMacKey(producerIo, manifestKey);
      auto publish = [&](const TensorBundle& value) {
        producerIo.publishSerialExpertOutput("session-v3", edge, value);
      };
      auto fetch = [&] {
        auto pending = consumerIo.prefetchInput("session-v3", edge);
        environment.pumpUntil([&] { return pending.wait_for(0ms) == std::future_status::ready; });
        BOOST_REQUIRE(pending.wait_for(0ms) == std::future_status::ready);
        BOOST_CHECK(pending.get().payload == original.payload);
      };
      auto changed = original;
      changed.payload.back() ^= 1;
      auto misbound = edge;
      misbound.consumerRoles.push_back("extra");
      BOOST_CHECK_THROW(producerIo.publishSerialExpertOutput("session-v3", misbound, original),
                        std::invalid_argument);
      BOOST_REQUIRE_NO_THROW(publish(original));
      fetch();
      BOOST_REQUIRE_EQUAL(uniquePackets.size(), expectedSegments);
      const auto first = uniquePackets;
      BOOST_CHECK_THROW(publish(original), std::logic_error);
      BOOST_CHECK_THROW(publish(changed), std::logic_error);
      BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", edge, original), std::logic_error);
      BOOST_CHECK_THROW(producerIo.retireSerialMemberOutput(edge.collectiveOperationIndex + 1),
                        std::logic_error);
      captureReplayedWires = true;
      fetch();
      BOOST_CHECK(replayedWires == first);
      BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
      producerIo.retireSerialMemberOutput(edge.collectiveOperationIndex);
      BOOST_CHECK_THROW(publish(original), std::logic_error);
      BOOST_CHECK_THROW(publish(changed), std::logic_error);
      return;
    }
    if (mode == "serial-member-poll-cancel")
      consumerIo.enableSerialPolling();
    // Leave the Data unpublished and interrupt the actual read after the
    // Face has expressed an Interest. Both callbacks belong to the consumer.
    std::promise<void> issued;
    auto interrupt = issued.get_future();
    bool signalled = false;
    std::thread::id reader, armed, checked;
    auto read = std::async(std::launch::async, [&] {
      reader = std::this_thread::get_id();
      return consumerIo.readSerialMemberInput("session-v3", edge, [&] {
        checked = std::this_thread::get_id();
        if (interrupt.wait_for(0ms) == std::future_status::ready)
          throw std::runtime_error("serial consumer stopped");
      }, [&] {
        armed = std::this_thread::get_id();
        if (failPreparation) {
          if (interrupt.wait_for(5s) != std::future_status::ready)
            throw std::runtime_error("no Interest during preparation");
          throw std::runtime_error("reply preparation failed");
        }
      });
    });
    environment.pumpUntil([&] {
      if (segmentInterests != 0 && !signalled) {
        issued.set_value();
        signalled = true;
      }
      return read.wait_for(0ms) == std::future_status::ready;
    });
    BOOST_REQUIRE(read.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK_EXCEPTION(read.get(), std::runtime_error, [&] (const auto& error) {
      return std::string(error.what()) ==
        (failPreparation ? "reply preparation failed" : "serial consumer stopped");
    });
    BOOST_CHECK(reader == armed);
    BOOST_CHECK(checked == (failPreparation ? std::thread::id{} : reader));
    BOOST_CHECK(!PrefetchWorkerOracle::hasCompatibilityWorkers(consumerIo));
    BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
    BOOST_REQUIRE(!issuedSourceInterests.empty());
    bool drained = false;
    boost::asio::post(consumerFace.getIoContext(), [&] { drained = true; });
    environment.pumpUntil([&] { return drained; });
    probeCancelledSourcePending(consumerFace, environment.keyChain(),
                                producer.getName(), issuedSourceInterests);
    return;
  }
  if (prefetch) {
    edge.prefetchBundleBytes = original.payload.size();
    edge.prefetchSegmentBytes = chunkSize;
    if (mode == "prefetch-count") edge.prefetchBundleBytes += chunkSize;
    if (mode == "prefetch-bytes") --edge.prefetchBundleBytes;
    if (mode == "prefetch-chunk") --edge.prefetchSegmentBytes;
  }
  if (cancellation || manifestLate || manifestTimeout) {
    // Leave the authorized exact manifest absent so cancellation must stop a
    // real production adapter fetch rather than a completed/local fast path.
  }
  else if (manual) {
    // Produce the old representation with the maintained legacy encoders.
    // Consumer verification and restoration still use the real DependencyIo.
    std::vector<ProviderGroupBytes> chunks;
    std::vector<std::string> names;
    for (std::size_t offset = 0; offset < original.payload.size(); offset += chunkSize) {
      const auto end = std::min(original.payload.size(), offset + chunkSize);
      chunks.emplace_back(original.payload.begin() + offset, original.payload.begin() + end);
      auto name = ndn::Name(edge.manifestDataName).getPrefix(-1);
      names.push_back(name.append("DATA").appendSegment(names.size()).toUri(ndn::name::UriFormat::CANONICAL));
    }
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
    const auto sealed = producerCoordinator->sealOperation(
      operation, "0", sourceLayout, targetLayout, tensorDigest, chunks, nowMs, names);
    TensorObjectManifestV1 manifest;
    manifest.capabilityDigest = "sha256:" + capability.capabilityDigest;
    manifest.epochKeyId = capability.epochKeyId;
    manifest.requester = profile.userIdentity.toUri();
    manifest.requestId = requestId.toUri();
    manifest.attemptId = "1";
    manifest.planDigest = planDigest;
    manifest.groupId = groupId;
    manifest.epoch = "3";
    manifest.operationIndex = operation.operationIndex;
    manifest.round = edge.round;
    manifest.operationKind = operation.kind;
    manifest.producerRole = edge.producerRole;
    manifest.producerRank = 0;
    manifest.consumerRoles = edge.consumerRoles;
    manifest.sourceLayoutDigest = sourceLayout;
    manifest.targetLayoutDigest = targetLayout;
    manifest.tensorId = endpoint.tensorId;
    manifest.tensorDigest = tensorDigest;
    manifest.contentDigest = sha256TensorBytes(original.payload);
    manifest.totalBytes = original.payload.size();
    manifest.segmentSize = std::min(chunkSize, original.payload.size());
    manifest.segmentCount = chunks.size();
    if (mode == "packed-bounds") manifest.unpackedBytes = 8192;
    if (mode == "packed-operation-bounds") manifest.unpackedBytes = operation.maxBytes + 1;
    if (mode == "packed-inflight-bounds") manifest.unpackedBytes = capability.maxInflightBytes + 1;
    manifest.createdAtMs = nowMs;
    manifest.noProgressMs = capability.noProgressMs;
    manifest.hardDeadlineMs = capability.hardDeadlineMs;
    manifest.endpointDigest = edge.endpointDigest;
    manifest.manifestContractDigest = edge.manifestContractDigest;
    std::vector<std::pair<ndn::Name, ndn::Buffer>> publications;
    for (std::size_t index = 0; index < chunks.size(); ++index) {
      auto innerManifest = sealed.manifest;
      auto segment = sealed.segments[index];
      if (index == 0 && mode == "hmac") {
        segment.hmac.back() ^= 1;
      }
      if (index == 0 && mode == "index") {
        segment.descriptor.segmentNo = 1;
      }
      if (index == 0 && mode == "legacy-binding") {
        innerManifest.requestId = "/different-request";
        segment.descriptor.requestId = innerManifest.requestId;
        segment.descriptor.manifestDigest = innerManifest.digest();
      }
      const auto wire = legacy
        ? ProviderGroupCoordinator::encodeSegment(innerManifest, segment)
        : ProviderGroupCoordinator::encodeSegmentCompact(innerManifest, segment);
      manifest.orderedSegmentDigests.push_back(sha256TensorBytes(wire));
      publications.emplace_back(ndn::Name(names[index]), ndn::Buffer(wire.begin(), wire.end()));
    }
    manifest.producerSignature = producerCoordinator->signTensorObjectManifest(
      manifest.signingBytes());
    manifest.objectManifestDigest = manifest.digest();
    const auto wire = encodeTensorObjectManifest(manifest);
    publications.emplace_back(ndn::Name(edge.manifestDataName),
                              ndn::Buffer(wire.begin(), wire.end()));
    BOOST_REQUIRE(producerContext.publishSignedExactData(groupId, publications, 60000));
  }
  else if (mode != "prefetch-renewals" && !sharedPending) {
    if (mode == "inline-fallback") {
      auto wrongFraming = edge;
      wrongFraming.inlineFirstSegment = false;
      BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", wrongFraming, original),
                        std::invalid_argument);
      BOOST_CHECK(uniquePackets.empty());
    }
    if (largeDiskPublication) {
      try {
        producerIo.publishOutput("session-v3", edge, original);
      }
      catch (...) {
        for (const auto& [phase, measurement] : producerWork->snapshot().phases) {
          BOOST_TEST_MESSAGE(phase << " wall_ns=" << measurement.exclusiveWallNs);
        }
        if (original.transferObservation && original.transferObservation->wireBytes) {
          BOOST_TEST_MESSAGE("Exact publication signed wire before deadline rejection="
                             << *original.transferObservation->wireBytes);
        }
        throw;
      }
    }
    else {
      producerIo.publishOutput("session-v3", edge, original);
    }
  }
  if (largeDiskPublication) {
    const auto& observation = original.transferObservation;
    BOOST_REQUIRE(observation && observation->wireBytes);
    BOOST_CHECK_GT(*observation->wireBytes, original.payload.size());
    BOOST_CHECK_LT(*observation->wireBytes, 64U << 20);
    BOOST_CHECK_EQUAL(producer.evictImsPrefixForTest(ndn::Name(edge.manifestDataName)), 0U);
    auto fetch = std::async(std::launch::async, [&] {
      return consumerContext.fetchSignedExactData(
        groupId, ndn::Name(edge.manifestDataName), producer.getName(), 5000);
    });
    environment.pumpUntil([&] { return fetch.wait_for(0ms) == std::future_status::ready; });
    BOOST_REQUIRE(fetch.wait_for(0ms) == std::future_status::ready);
    const auto content = fetch.get();
    BOOST_REQUIRE(content);
    const auto manifest = decodeTensorObjectManifest({content->begin(), content->end()});
    BOOST_CHECK_EQUAL(manifest.segmentCount, expectedSegments);
    BOOST_CHECK_EQUAL(manifest.segmentSize, chunkSize);
    BOOST_CHECK_EQUAL(manifest.totalBytes, original.payload.size());
    BOOST_CHECK_EQUAL(manifest.unpackedBytes, 0U);
    BOOST_TEST_MESSAGE("Exact publication plaintext=" << original.payload.size()
                       << " signed wire=" << *observation->wireBytes
                       << " data segments=" << manifest.segmentCount);
    return;
  }
  if (mode == "context") edge.tensorDigest = sha('9');

  if (cancellation) {
    const auto roleName = endpoint.consumerRole;
    NativeProviderRuntime runtime(1);
    auto runner = makeNativeModelRunner(
      [] (const RoleExecutionContext&) {
        NamedTensor logits;
        logits.name = "logits";
        logits.elementType = TensorElementType::Float32;
        logits.shape = {1, 2};
        const float values[] = {0.0F, 5.0F};
        logits.payload.resize(sizeof(values));
        std::memcpy(logits.payload.data(), values, sizeof(values));
        return std::map<std::string, TensorBundle>{
          {"onnx-output-bundle",
           makeEncodedTensorBundle("onnx-output-bundle", {std::move(logits)})}};
      });
    runtime.registerRunner(roleName, runner);

    NativeExecutionPlan plan;
    plan.roles = {roleName};
    NativeProviderAssignment assignment;
    assignment.providerByRole[roleName] = consumerContext.localProvider().toUri();
    // Pre-event exact reads require a request-owned pool so cancellation can
    // drain them without blocking on a compatibility std::async future.
    auto coordinatorIo = std::make_shared<NdnsfCollaborationDependencyIo>(
      consumerContext, 5000, chunkSize, 60000, consumerCoordinator,
      nullptr, std::max<std::size_t>(1, prefetchWorkerCount));
    NativeEpochCoordinatorConfig config{
      runtime, plan, assignment, coordinatorIo};
    config.sessionId = "session-v3-coordinator";
    config.requestId = requestId.toUri();
    config.lineagePlanDigest = planDigest;
    config.localProvider = consumerContext.localProvider().toUri();
    config.role = roleName;
    DecodeStateIdentityV1 stateIdentity;
    stateIdentity.modelDigest = sha('1');
    stateIdentity.graphSemanticDigest = sha('2');
    stateIdentity.artifactDigest = sha('3');
    stateIdentity.adapterDigest = sha('4');
    stateIdentity.tokenizerDigest = sha('5');
    stateIdentity.runnerDigest = sha('6');
    stateIdentity.roleName = roleName;
    stateIdentity.roleSplitDigest = sha('7');
    stateIdentity.layerBegin = 0;
    stateIdentity.layerEnd = 1;
    stateIdentity.prefixDigest = sha('8');
    stateIdentity.prefixTokenCount = 1;
    stateIdentity.positionDigest = sha('9');
    stateIdentity.precision = "fp32";
    stateIdentity.layoutDigest = sha('a');
    stateIdentity.stateSchemaDigest = sha('b');
    stateIdentity.stateComponentDigests = {sha('c')};
    stateIdentity.runtimeAbiDigest = sha('d');
    stateIdentity.securityDomainDigest = sha('e');
    stateIdentity.providerIdentity = consumerContext.localProvider().toUri();
    stateIdentity.providerBootId = "fixture-boot";
    stateIdentity.requestId = requestId.toUri();
    stateIdentity.generationId = "fixture-generation";
    stateIdentity.validate();
    config.positionPolicyDigest = stateIdentity.positionDigest;
    config.stateIdentityTemplate = std::move(stateIdentity);
    config.roleSpecFactory = [edge, roleName] (std::size_t epoch) {
      RoleSpec role;
      role.role = roleName;
      if (epoch > 0) {
        role.inputs = {edge};
      }
      DependencyEdge feedback;
      feedback.scope = "token-feedback";
      feedback.producerRole = roleName;
      feedback.consumerRole = roleName;
      feedback.operationKind = "TOKEN_FEEDBACK";
      feedback.tensors = {"token-feedback"};
      role.outputs = {feedback};
      return role;
    };
    config.terminalRole = true;
    config.maxEpochs = checkpointFinalize ? 1 : 2;
    config.checkpointFinalize = checkpointFinalize;
    NamedTensor tokenIds;
    tokenIds.name = "input_ids";
    tokenIds.elementType = TensorElementType::Int64;
    tokenIds.shape = {1, 1};
    const std::int64_t initialToken = 1;
    tokenIds.payload.resize(sizeof(initialToken));
    std::memcpy(tokenIds.payload.data(), &initialToken, sizeof(initialToken));
    config.initialInputs.emplace(
      "input_ids", makeEncodedTensorBundle("prompt", {std::move(tokenIds)}));
    std::atomic<std::size_t> interestCountAtEvent{0};
    config.eventSink = [&] (const std::vector<std::uint8_t>&) {
      // The coordinator can queue the read before the Face sends its Interest.
      // Reject the event only once this fixture has an actual in-flight fetch.
      std::unique_lock lock(manifestNameMutex);
      if (!manifestSent.wait_for(lock, 2s, [&] { return manifestInterests.load() != 0; })) {
        throw std::runtime_error("cancellation fixture did not observe a manifest Interest");
      }
      interestCountAtEvent.store(
        manifestInterests.load(std::memory_order_acquire),
        std::memory_order_release);
      return false;
    };
    auto pending = std::async(std::launch::async, [&config] {
      return runNativeEpochCoordinator(std::move(config));
    });
    environment.pumpUntil([&] {
      return pending.wait_for(0ms) == std::future_status::ready;
    });
    std::string error;
    try {
      (void)pending.get();
    }
    catch (const std::exception& caught) {
      error = caught.what();
    }
    BOOST_CHECK_EQUAL(error,
                      "native epoch token event admission was rejected");
    BOOST_CHECK(!ndnsf::di::PrefetchWorkerOracle::post(*coordinatorIo, [] {}));
    BOOST_CHECK_GE(manifestInterests.load(std::memory_order_acquire), 1U);
    BOOST_CHECK_GE(interestCountAtEvent.load(std::memory_order_acquire), 1U);
    BOOST_REQUIRE(!issuedSourceInterests.empty());
    const auto sourceTransmissionsAtCompletion = sourceInterestTransmissions;
    const auto cancelDeadline = std::chrono::steady_clock::now() +
                                std::chrono::milliseconds(100);
    // SVS/control reads can change the Face-wide pending count. Drain the
    // original budget, then check only this fetch's source Interests.
    environment.pumpUntil([&] {
      return std::chrono::steady_clock::now() >= cancelDeadline;
    });
    probeCancelledSourcePending(consumerFace, environment.keyChain(),
                                profile.providerIdentity, issuedSourceInterests);
    BOOST_CHECK_EQUAL(sourceInterestTransmissions, sourceTransmissionsAtCompletion);
    return;
  }

  if (mode == "inline-pool-drain" || mode == "inline-pool-destroy") {
    auto work = makeNativeWorkStatistics();
    BOOST_REQUIRE(work);
    const std::weak_ptr<NativeWorkStatistics> workOwner = work;
    auto owner = std::make_unique<NdnsfCollaborationDependencyIo>(
      consumerContext, 5000, chunkSize, 60000, consumerCoordinator, nullptr, 1, work);
    work.reset();
    BOOST_CHECK(!workOwner.expired());
    // The release promise must die before the joining future on exceptions.
    std::future<void> draining;
    std::promise<void> release;
    auto gate = release.get_future().share();
    auto result = std::make_shared<std::promise<void>>();
    auto ready = result->get_future();
    BOOST_REQUIRE(ndnsf::di::PrefetchWorkerOracle::post(*owner, [gate, result] {
      result->set_value();
      gate.wait();
    }));
    ready.get();
    auto entering = std::make_shared<std::promise<void>>();
    auto entered = entering->get_future();
    if (mode == "inline-pool-destroy") {
      draining = std::async(std::launch::async,
        [&owner, entering] {
          entering->set_value();
          owner.reset();
        });
    }
    else {
      draining = std::async(std::launch::async, [&owner, entering] {
        entering->set_value();
        owner->drainPendingPrefetches();
      });
    }
    entered.get();
    const auto beforeRelease = draining.wait_for(50ms);
    release.set_value();
    draining.get();
    BOOST_CHECK(beforeRelease == std::future_status::timeout);
    owner.reset();
    BOOST_CHECK(workOwner.expired());
    return;
  }

  if (mode == "inline-pool-validation") {
    auto rejectedEdge = edge;
    rejectedEdge.tensorDigest = sha('9');
    auto operation = consumerIo.prefetchInputWithFirstReadBarrier("session-v3", rejectedEdge);
    unsigned notifications = 0;
    BOOST_REQUIRE(operation.notifyWhenReady);
    operation.notifyWhenReady([&] { ++notifications; });
    BOOST_CHECK_EQUAL(notifications, 1U);
    BOOST_CHECK_THROW(operation.notifyWhenReady([] {}), std::logic_error);
    unsigned firstReads = 0;
    BOOST_REQUIRE(operation.notifyWhenFirstReadSettles);
    operation.notifyWhenFirstReadSettles([&] { ++firstReads; });
    BOOST_CHECK_EQUAL(firstReads, 1U);
    environment.pumpUntil([&] {
      return operation.result.wait_for(0ms) == std::future_status::ready &&
        operation.firstReadStarted.wait_for(0ms) == std::future_status::ready;
    });
    BOOST_CHECK_THROW(operation.result.get(), std::invalid_argument);
    BOOST_CHECK_THROW(operation.firstReadStarted.get(), std::invalid_argument);
    BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
    BOOST_CHECK_EQUAL(segmentInterests, 0U);
    return;
  }

  if (mode == "inline-pool-multi" || mode == "inline-pool-cancel") {
    holdManifestInterests = true;
    std::unique_ptr<NdnsfCollaborationDependencyIo> peerIo;
    if (sharedReadyWorkers) {
      peerIo = std::make_unique<NdnsfCollaborationDependencyIo>(consumerContext,
        5000, chunkSize, 60000, consumerCoordinator, nullptr, prefetchWorkerCount,
        consumerWork, 0, sharedReadyWorkers);
    }
    std::vector<PromptCancellableDependencyIo::PrefetchOperation> pending;
    auto notifications = std::make_shared<std::atomic<unsigned>>(0);
    const auto allReady = [&] {
      return std::all_of(pending.begin(), pending.end(), [] (const auto& operation) {
        return operation.result.wait_for(0ms) == std::future_status::ready;
      });
    };
    try {
      // Both blocked reads must register before any producer reply is released.
      pending.push_back(consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge));
      auto& secondReader = peerIo ? *peerIo : consumerIo;
      pending.push_back(secondReader.prefetchInputWithFirstReadBarrier("session-v3", edge));
      BOOST_REQUIRE(pending[0].notifyWhenReady);
      pending[0].notifyWhenReady([notifications] { ++*notifications; });
      environment.pumpUntil([&] {
        return !heldManifestInterests.empty() &&
          pending[0].firstReadStarted.wait_for(0ms) == std::future_status::ready &&
          pending[1].firstReadStarted.wait_for(0ms) == std::future_status::ready;
      });
      pending[0].firstReadStarted.get();
      pending[1].firstReadStarted.get();
      BOOST_REQUIRE(pending[0].result.wait_for(0ms) != std::future_status::ready);
      BOOST_REQUIRE(pending[1].result.wait_for(0ms) != std::future_status::ready);
      BOOST_CHECK_EQUAL(notifications->load(), 0U);
      if (mode == "inline-pool-cancel") {
        // The two unsettled root reads already occupy this invocation's budget.
        pending.push_back(consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge));
        pending.push_back(consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge));
        auto rejected = consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge);
        BOOST_REQUIRE(rejected.result.wait_for(0ms) == std::future_status::ready);
        BOOST_REQUIRE(rejected.firstReadStarted.wait_for(0ms) == std::future_status::ready);
        BOOST_CHECK_THROW(rejected.result.get(), std::runtime_error);
        BOOST_CHECK_THROW(rejected.firstReadStarted.get(), std::runtime_error);
        consumerIo.cancelPendingPrefetches();
        environment.pumpUntil(allReady);
        consumerIo.drainPendingPrefetches();
        BOOST_CHECK_EQUAL(notifications->load(), 1U);
        for (auto& operation : pending) {
          BOOST_CHECK_THROW(operation.result.get(), std::runtime_error);
        }
        BOOST_CHECK_THROW(pending[2].firstReadStarted.get(), std::runtime_error);
        BOOST_CHECK_THROW(pending[3].firstReadStarted.get(), std::runtime_error);
        auto stopped = consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge);
        BOOST_CHECK_THROW(stopped.result.get(), std::runtime_error);
        BOOST_CHECK_THROW(stopped.firstReadStarted.get(), std::runtime_error);
        // Worker drain precedes Face-dispatched cancellation, whose handle
        // posts PIT removal. Observe both executor turns before injecting Data.
        const auto executor = consumerFace.getIoContext().get_executor();
        auto fence = std::make_shared<std::promise<void>>();
        auto ready = fence->get_future();
        boost::asio::post(executor, [executor, fence] {
          boost::asio::post(executor, [fence] { fence->set_value(); });
        });
        environment.pumpUntil([&] {
          return ready.wait_for(0ms) == std::future_status::ready;
        });
        BOOST_REQUIRE(ready.wait_for(0ms) == std::future_status::ready);
        probeCancelledSourcePending(consumerFace, environment.keyChain(),
                                    producer.getName(), issuedSourceInterests);
      }
      else {
        holdManifestInterests = false;
        for (const auto& interest : heldManifestInterests) {
          producerFace.receive(interest);
        }
        heldManifestInterests.clear();
        environment.pumpUntil([&] { return allReady() && notifications->load() == 1; });
        BOOST_REQUIRE(pending[1].notifyWhenReady);
        pending[1].notifyWhenReady([notifications] { ++*notifications; });
        environment.pumpUntil([&] { return notifications->load() == 2; });
        BOOST_CHECK_EQUAL(notifications->load(), 2U);
        for (auto& operation : pending) {
          BOOST_REQUIRE(operation.result.get().payload == original.payload);
        }
        consumerIo.cancelPendingPrefetches();
        consumerIo.drainPendingPrefetches();
        BOOST_REQUIRE_EQUAL(sharedReadyWorkers->getThreadCount(), 1U);
        BOOST_REQUIRE_EQUAL(sharedReadyWorkers->getStartedThreadCount(), 1U);
        auto remainingReader = peerIo->prefetchInput("session-v3", edge);
        environment.pumpUntil([&] {
          return remainingReader.wait_for(0ms) == std::future_status::ready;
        });
        BOOST_REQUIRE(remainingReader.get().payload == original.payload);
      }
    }
    catch (...) {
      consumerIo.cancelPendingPrefetches();
      environment.pumpUntil([&] {
        return std::all_of(pending.begin(), pending.end(), [] (const auto& operation) {
          return !operation.result.valid() ||
            operation.result.wait_for(0ms) == std::future_status::ready;
        });
      });
      consumerIo.drainPendingPrefetches();
      throw;
    }
    return;
  }

  if (repeatedFetches != 0) {
    const auto taskIds = [] {
      std::set<std::string> result;
      for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task")) {
        result.insert(entry.path().filename().string());
      }
      return result;
    };
    auto warmup = consumerIo.prefetchInput("session-v3", edge);
    environment.pumpUntil([&] { return warmup.wait_for(0ms) == std::future_status::ready; });
    BOOST_REQUIRE(warmup.get().payload == original.payload);
    std::vector<std::size_t> newTaskCounts;
    std::set<std::string> newTasks;
    const auto cpuBegin = std::clock();
    const auto wallBegin = std::chrono::steady_clock::now();
    for (std::size_t iteration = 0; iteration < repeatedFetches; ++iteration) {
      const auto before = taskIds();
      holdManifestInterests = true;
      auto operation = consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge);
      try {
        environment.pumpUntil([&] {
          return !heldManifestInterests.empty() &&
            operation.firstReadStarted.wait_for(0ms) == std::future_status::ready;
        });
        operation.firstReadStarted.get();
        BOOST_REQUIRE_EQUAL(heldManifestInterests.size(), 1U);
        std::size_t added = 0;
        for (const auto& task : taskIds()) {
          if (before.count(task) == 0) {
            ++added;
            newTasks.insert(task);
          }
        }
        newTaskCounts.push_back(added);
        if (prefetchWorkerCount != 0) {
          BOOST_CHECK_EQUAL(added, 0U);
        }
        holdManifestInterests = false;
        for (const auto& interest : heldManifestInterests) {
          producerFace.receive(interest);
        }
        heldManifestInterests.clear();
        environment.pumpUntil([&] {
          return operation.result.wait_for(0ms) == std::future_status::ready;
        });
        BOOST_REQUIRE(operation.result.get().payload == original.payload);
      }
      catch (...) {
        holdManifestInterests = false;
        consumerIo.cancelPendingPrefetches();
        environment.pumpUntil([&] {
          return !operation.result.valid() ||
            operation.result.wait_for(0ms) == std::future_status::ready;
        });
        throw;
      }
    }
    const auto cpuEnd = std::clock();
    const auto wallNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - wallBegin).count();
    BOOST_REQUIRE(cpuBegin != static_cast<std::clock_t>(-1));
    BOOST_REQUIRE(cpuEnd >= cpuBegin);
    BOOST_REQUIRE_EQUAL(newTaskCounts.size(), repeatedFetches);
    std::cout << "NDNSF_DI_PREFETCH_REUSE_PROBE {\"fetches\":" << repeatedFetches
              << ",\"new_task_ids\":" << newTasks.size()
              << ",\"wall_ns\":" << wallNs
              << ",\"process_cpu_ticks\":" << (cpuEnd - cpuBegin)
              << ",\"clocks_per_second\":" << CLOCKS_PER_SEC
              << ",\"new_tasks_per_fetch\":[";
    for (std::size_t index = 0; index < newTaskCounts.size(); ++index) {
      if (index != 0) std::cout << ',';
      std::cout << newTaskCounts[index];
    }
    std::cout << "]}" << std::endl;
    return;
  }

  if (sharedFanout) {
    auto& other = environment.provider(2);
    auto& otherFace = environment.providerFace(2);
    const auto otherProvider = other.getName().toUri();
    if (groupMac) options.localProvider = otherProvider;
    auto otherCoordinator = std::make_shared<ProviderGroupCoordinator>(options);
    if (groupMac)
      otherCoordinator->installCapability(capability.projectForProvider(otherProvider), {}, true);
    else
      otherCoordinator->installCapability(capability,
        producerCoordinator->epochKeyForProvider(otherProvider), true);
    auto otherEdge = edge;
    otherEdge.consumerRole = "S1R1";
    auto otherAssignment = consumerAssignment;
    otherAssignment.role = otherEdge.consumerRole;
    ServiceProvider::CollaborationContext otherContext(
      other, profile.userIdentity, requestId, RequestMessage(), otherAssignment);
    NdnsfCollaborationDependencyIo otherIo(
      otherContext, 5000, chunkSize, 60000, otherCoordinator);
    std::set<ndn::Name> otherNames;
    std::map<ndn::Name, ndn::Buffer> otherWires;
    ndn::signal::ScopedConnection otherInterests = otherFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        otherNames.insert(interest.getName());
        producerFace.receive(interest);
      });
    ndn::signal::ScopedConnection otherData = producerFace.onSendData.connect(
      [&] (const ndn::Data& data) {
        if (otherNames.count(data.getName()) == 0) return;
        const auto& wire = data.wireEncode();
        otherWires.emplace(data.getName(), ndn::Buffer(wire.begin(), wire.end()));
        otherFace.receive(data);
      });
    holdManifestInterests = sharedCancellation || (sharedWindow && !sharedPending && !sharedLate);
    if (sharedLate)
      holdManifestMember = true;
    auto first = consumerIo.prefetchInput("session-v3", edge);
    if (sharedLate) {
      environment.pumpUntil([&] { return heldManifestMember && uniquePackets.size() == 4; });
      BOOST_REQUIRE(heldManifestMember);
      BOOST_REQUIRE_EQUAL(uniquePackets.size(), 4U);
      BOOST_CHECK(first.wait_for(0ms) == std::future_status::timeout);
      if (sharedTimeout) {
        // The signed root is present. Missing the first member must trigger
        // the 200 ms inactivity limit well before the 5 s transport deadline.
        const auto until = std::chrono::steady_clock::now() + 2s;
        environment.pumpUntil([&] {
          return first.wait_for(0ms) == std::future_status::ready ||
                 std::chrono::steady_clock::now() >= until;
        });
        BOOST_REQUIRE(first.wait_for(0ms) == std::future_status::ready);
        BOOST_CHECK_THROW(first.get(), std::runtime_error);
        consumerIo.drainPendingPrefetches();
        return;
      }
      holdManifestMember = false;
      if (mode == "shared-tp-late-cancel") {
        consumerIo.cancelPendingPrefetches();
        consumerFace.receive(*heldManifestMember);
        environment.pumpUntil([&] { return first.wait_for(0ms) == std::future_status::ready; });
        BOOST_REQUIRE(first.wait_for(0ms) == std::future_status::ready);
        BOOST_CHECK_THROW(first.get(), std::runtime_error);
        consumerIo.drainPendingPrefetches();
        return;
      }
      consumerFace.receive(*heldManifestMember);
      environment.pumpUntil([&] { return first.wait_for(0ms) == std::future_status::ready; });
    }
    else if (sharedPending) {
      using Oracle = ndn_service_framework::test::TensorOriginalOracle;
      environment.pumpUntil([&] { return Oracle::pendingExactSize(producer) == 4; });
      BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(producer), 4U);
      // Deliver the members to the first reader but withhold the signed root.
      // This exercises live PIT satisfaction, including on a late publication.
      holdRoot = true;
      producerIo.publishOutput("session-v3", edge, original);
      environment.pumpUntil([&] { return heldManifest && uniquePackets.size() == 4; });
      BOOST_REQUIRE(heldManifest);
      BOOST_CHECK_EQUAL(uniquePackets.size(), 4U);
      BOOST_CHECK(first.wait_for(0ms) == std::future_status::timeout);
      holdRoot = false;
      consumerFace.receive(*heldManifest);
      environment.pumpUntil([&] { return first.wait_for(0ms) == std::future_status::ready; });
    }
    else if (sharedWindow) {
      const auto early = sharedReady ? 3U : 21U;
      environment.pumpUntil([&] {
        return !heldManifestInterests.empty() && requestedSegments.size() >= early;
      });
      BOOST_REQUIRE_EQUAL(heldManifestInterests.size(), 1U);
      BOOST_REQUIRE_EQUAL(requestedSegments.size(), early);
      BOOST_CHECK(first.wait_for(0ms) == std::future_status::timeout);
      holdManifestInterests = false;
      producerFace.receive(heldManifestInterests.front());
    }
    if (sharedCancellation) {
      environment.pumpUntil([&] { return !heldManifestInterests.empty(); });
      BOOST_REQUIRE(!heldManifestInterests.empty());
      BOOST_CHECK(first.wait_for(0ms) != std::future_status::ready);
      consumerIo.cancelPendingPrefetches();
      environment.pumpUntil([&] { return first.wait_for(0ms) == std::future_status::ready; });
      BOOST_REQUIRE(first.wait_for(0ms) == std::future_status::ready);
      BOOST_CHECK_THROW(first.get(), std::runtime_error);
      consumerIo.drainPendingPrefetches();
    }
    auto second = otherIo.prefetchInput("session-v3", otherEdge);
    environment.pumpUntil([&] {
      return (sharedCancellation || first.wait_for(0ms) == std::future_status::ready) &&
             second.wait_for(0ms) == std::future_status::ready;
    });
    if (!sharedCancellation) {
      BOOST_REQUIRE(first.wait_for(0ms) == std::future_status::ready);
      BOOST_CHECK(first.get().payload == original.payload);
    }
    BOOST_REQUIRE(second.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK(second.get().payload == original.payload);
    if (sharedReady) {
      const auto counts = consumerWork->snapshot().counts;
      BOOST_CHECK_EQUAL(counts.at("tensor.ready.root.tasks"), 1U);
      // Delivery can race the root worker. Either the worker consumes a
      // complete batch, or a single notification resumes the parked read.
      if (sharedLate && counts.count("tensor.ready.members.tasks")) {
        BOOST_CHECK_EQUAL(counts.at("tensor.ready.members.tasks"), 1U);
        BOOST_CHECK_EQUAL(counts.at("tensor.manifestMemberSuspensions"), 1U);
        BOOST_CHECK_EQUAL(counts.count("tensor.membersAlreadyReady"), 0U);
      }
      else {
        BOOST_CHECK_EQUAL(counts.at("tensor.membersAlreadyReady"), 1U);
        BOOST_CHECK_EQUAL(counts.count("tensor.ready.members.tasks"), 0U);
      }
    }
    BOOST_CHECK(otherWires == uniquePackets);
    BOOST_CHECK_EQUAL(otherWires.size(), expectedSegments + (sharedExact ? 0 : 1));
    const auto publications = producerWork->snapshot().counts;
    if (sharedExact) {
      BOOST_CHECK_EQUAL(publications.count("tensor.objectManifestCalls"), 0U);
      auto invalid = otherEdge;
      invalid.manifestDataName += "/extra";
      BOOST_CHECK_THROW(otherIo.prefetchInput("session-v3", invalid).get(), std::invalid_argument);
      invalid = otherEdge;
      ++invalid.expectedBytes;
      BOOST_CHECK_THROW(otherIo.prefetchInput("session-v3", invalid).get(), std::invalid_argument);
      invalid = otherEdge;
      invalid.consumerRoles = {invalid.consumerRole};
      BOOST_CHECK_THROW(otherIo.prefetchInput("session-v3", invalid).get(), std::invalid_argument);
    }
    else {
      BOOST_CHECK_EQUAL(publications.at("tensor.objectManifestCalls"), 1U);
    }
    auto foreign = otherEdge;
    foreign.consumerRole = edge.consumerRole;
    BOOST_CHECK_THROW(otherIo.prefetchInput("session-v3", foreign).get(), std::invalid_argument);
    foreign.consumerRole = "foreign";
    BOOST_CHECK_THROW(otherIo.prefetchInput("session-v3", foreign).get(), std::invalid_argument);
    BOOST_CHECK_THROW(producerIo.prefetchInput("session-v3", otherEdge).get(), std::invalid_argument);
    return;
  }

  if (deferredInlineRoot) {
    BOOST_REQUIRE(static_cast<bool>(submitCore));
    // The held arm and fetch phases must retain their own request snapshot:
    // release the caller's lvalue after submission while the producer edge
    // stays intact.
    std::optional<DependencyEdge> submittedEdge = edge;
    auto operation = consumerIo.prefetchInputWithCompletion("session-v3", *submittedEdge);
    submittedEdge.reset();
    BOOST_REQUIRE(operation.notifyWhenReady);
    auto completions = std::make_shared<std::atomic<unsigned>>(0);
    operation.notifyWhenReady([completions] { ++*completions; });
    // The arm phase is submitted synchronously but intentionally not run.
    BOOST_REQUIRE(deferredArmFuture.wait_for(0ms) == std::future_status::ready);
    auto armTask = deferredArmFuture.get();
    BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
    BOOST_CHECK_EQUAL(segmentInterests, 0U);
    BOOST_CHECK(operation.result.wait_for(0ms) == std::future_status::timeout);
    if (mode == "inline-deferred-cancel") {
      std::promise<void> enteredDrain;
      auto startedDrain = enteredDrain.get_future();
      auto drained = std::async(std::launch::async, [&] {
        consumerIo.cancelPendingPrefetches();
        enteredDrain.set_value();
        consumerIo.drainPendingPrefetches();
      });
      startedDrain.wait();
      // Queued initialization is owned by pendingRoots, not by drain's fence.
      BOOST_CHECK(drained.wait_for(250ms) == std::future_status::ready);
      drained.get();
      BOOST_REQUIRE(operation.result.wait_for(0ms) == std::future_status::ready);
      BOOST_CHECK_THROW(operation.result.get(), std::runtime_error);
      BOOST_CHECK_EQUAL(completions->load(), 1U);
      // A retired arm task must neither start an Interest nor settle again.
      auto finished = std::make_shared<std::promise<void>>();
      auto finishedFuture = finished->get_future();
      BOOST_REQUIRE(submitCore(std::move(armTask)));
      BOOST_REQUIRE(submitCore([finished] { finished->set_value(); }));
      environment.pumpUntil([&] {
        return finishedFuture.wait_for(0ms) == std::future_status::ready;
      });
      BOOST_REQUIRE(finishedFuture.wait_for(0ms) == std::future_status::ready);
      BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
      BOOST_CHECK_EQUAL(segmentInterests, 0U);
      BOOST_CHECK_EQUAL(completions->load(), 1U);
      return;
    }
    BOOST_REQUIRE(submitCore(std::move(armTask)));
    environment.pumpUntil([&] {
      return operation.result.wait_for(0ms) == std::future_status::ready &&
             completions->load() != 0;
    });
    BOOST_REQUIRE(operation.result.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK(operation.result.get().payload == original.payload);
    BOOST_CHECK_GE(manifestInterests.load(), 1U);
    BOOST_CHECK_EQUAL(segmentInterests, 0U);
    environment.pumpUntil([&] { return completions->load() != 0; });
    BOOST_CHECK_EQUAL(completions->load(), 1U);
    return;
  }
  if (deferredBarrier) {
    // The first-read barrier must still arm its root on the caller, so the
    // signed root Interest appears while the ready executor is fully held.
    holdManifestInterests = true;
    auto operation = consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge);
    BOOST_REQUIRE(operation.firstReadStarted.valid());
    BOOST_REQUIRE(operation.notifyWhenFirstReadSettles);
    environment.pumpUntil([&] { return !heldManifestInterests.empty(); });
    BOOST_REQUIRE(!heldManifestInterests.empty());
    {
      std::lock_guard<std::mutex> lock(*heldReadyMutex);
      BOOST_CHECK(heldReadyTasks->empty());
      holdReadyTasks->store(false, std::memory_order_release);
    }
    std::vector<std::function<void()>> releasedReadyTasks;
    {
      std::lock_guard<std::mutex> lock(*heldReadyMutex);
      releasedReadyTasks.swap(*heldReadyTasks);
    }
    for (auto& task : releasedReadyTasks) BOOST_REQUIRE(submitCore(std::move(task)));
    auto held = std::move(heldManifestInterests);
    heldManifestInterests.clear();
    for (const auto& interest : held) producerFace.receive(interest);
    environment.pumpUntil([&] {
      return operation.result.wait_for(0ms) == std::future_status::ready;
    });
    BOOST_REQUIRE(operation.result.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK(operation.result.get().payload == original.payload);
    BOOST_REQUIRE(operation.firstReadStarted.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK_NO_THROW(operation.firstReadStarted.get());
    return;
  }
  const auto fetchStarted = std::chrono::steady_clock::now();
  auto fetchOperation = collectTransferObservations
    ? consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge)
    : consumerIo.prefetchInputWithCompletion("session-v3", edge);
  std::shared_ptr<std::atomic<unsigned>> quietCompletions;
  if (!collectTransferObservations) {
    BOOST_CHECK(!fetchOperation.firstReadStarted.valid());
    BOOST_CHECK(!fetchOperation.notifyWhenFirstReadSettles);
    BOOST_REQUIRE(fetchOperation.notifyWhenReady);
    quietCompletions = std::make_shared<std::atomic<unsigned>>(0);
    fetchOperation.notifyWhenReady([quietCompletions] { ++*quietCompletions; });
  }
  auto fetched = std::move(fetchOperation.result);
  if (holdQueuedReadyTask) {
    auto pending = queuedReadyTask.get_future();
    environment.pumpUntil([&] { return pending.wait_for(0ms) == std::future_status::ready; });
    BOOST_REQUIRE(pending.wait_for(0ms) == std::future_status::ready);
    auto ready = pending.get();
    BOOST_CHECK(fetched.wait_for(0ms) == std::future_status::timeout);
    std::promise<void> enteredDrain;
    auto startedDrain = enteredDrain.get_future();
    auto drained = std::async(std::launch::async, [&] {
      consumerIo.cancelPendingPrefetches();
      enteredDrain.set_value();
      consumerIo.drainPendingPrefetches();
    });
    startedDrain.wait();
    const auto drainedWhileHeld = drained.wait_for(250ms) == std::future_status::ready;
    const auto settledWhileHeld = fetched.wait_for(0ms) == std::future_status::ready;
    ready();
    drained.get();
    BOOST_CHECK(drainedWhileHeld);
    BOOST_CHECK(settledWhileHeld);
    BOOST_REQUIRE(fetched.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK_THROW(fetched.get(), std::runtime_error);
    return;
  }
  if (holdManifestMember) {
    auto completions = std::make_shared<std::atomic<unsigned>>(0);
    auto firstReads = std::make_shared<std::atomic<unsigned>>(0);
    BOOST_REQUIRE(fetchOperation.notifyWhenReady);
    auto joined = std::make_shared<std::future<TensorBundle>>();
    auto siblingReady = std::make_shared<std::atomic<bool>>(false);
    fetchOperation.notifyWhenReady([completions, joined, siblingReady] {
      if (joined->valid()) *siblingReady = joined->wait_for(0ms) == std::future_status::ready;
      ++*completions;
    });
    BOOST_REQUIRE(fetchOperation.notifyWhenFirstReadSettles);
    fetchOperation.notifyWhenFirstReadSettles([firstReads] { ++*firstReads; });
    if (manifestAuthenticated) {
      BOOST_REQUIRE(fetchOperation.neededByStep);
      fetchOperation.neededByStep->store(true, std::memory_order_relaxed);
    }
    if (overlap) {
      environment.pumpUntil([&] {
        return heldManifest && heldManifestMember && requestedSegments.size() >= 2;
      });
      BOOST_REQUIRE(heldManifest);
      BOOST_REQUIRE(heldManifestMember);
      BOOST_REQUIRE_GE(requestedSegments.size(), 2U);
      BOOST_CHECK_EQUAL(completions->load(), 0U);
      BOOST_CHECK(fetched.wait_for(0ms) == std::future_status::timeout);
      segmentNamesBeforeManifest = requestedSegments.size();
      holdRoot = false;
      if (mode == "manifest-overlap-corrupt") {
        auto altered = *heldManifestMember;
        altered.setContent(ndn::Buffer{1, 2, 3});
        altered.setSignatureValue(ndn::Buffer(32, 0));
        consumerFace.receive(altered);
      }
      consumerFace.receive(*heldManifest);
      heldManifest.reset();
      environment.pumpUntil([&] {
        return consumerWork->snapshot().counts.count("tensor.ready.root.tasks") != 0;
      });
      if (mode == "manifest-overlap-corrupt") {
        environment.pumpUntil([&] { return fetched.wait_for(0ms) == std::future_status::ready; });
        BOOST_REQUIRE(fetched.wait_for(0ms) == std::future_status::ready);
        BOOST_CHECK_THROW(fetched.get(), std::exception);
        consumerIo.drainPendingPrefetches();
        BOOST_CHECK_EQUAL(completions->load(), 1U);
        return;
      }
    }
    environment.pumpUntil([&] { return heldManifestMember.has_value(); });
    BOOST_REQUIRE(heldManifestMember);
    if (rollingMembers) {
      BOOST_REQUIRE(consumerWork);
      BOOST_CHECK_EQUAL(consumerWork->snapshot().counts.at("tensor.ready.members.tasks"), 1U);
      BOOST_CHECK_EQUAL(requestedSegments.size(), 4U);
      BOOST_CHECK(!ndnsf::di::PrefetchWorkerOracle::hasCompatibilityWorkers(consumerIo));
    }
    BOOST_CHECK_EQUAL(firstReads->load(), 1U);
    BOOST_REQUIRE(fetchOperation.firstReadStarted.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK_NO_THROW(fetchOperation.firstReadStarted.get());
    // The solo worker must complete other work while this member is held.
    if (applicationWorker) {
      auto independent = applicationWorker->prepareRunnerAsync([] {
        return makeNativeModelRunner([] (const RoleExecutionContext&) {
          return std::map<std::string, TensorBundle>{};
        });
      });
      const auto completed = independent.wait_for(500ms) == std::future_status::ready;
      BOOST_CHECK(completed);
      if (completed) BOOST_CHECK(independent.get().runner != nullptr);
      BOOST_CHECK_GE(consumerWork->snapshot().counts.at("tensor.applicationReadyTasks"), 1U);
    }
    else {
      auto sentinel = std::make_shared<std::promise<void>>();
      auto sentinelReady = sentinel->get_future();
      auto notify = [sentinel] { sentinel->set_value(); };
      BOOST_REQUIRE(submitCore ? submitCore(notify)
                                : ndnsf::di::PrefetchWorkerOracle::post(consumerIo, notify));
      BOOST_CHECK(sentinelReady.wait_for(500ms) == std::future_status::ready);
    }
    BOOST_CHECK(fetched.wait_for(0ms) != std::future_status::ready);
    BOOST_CHECK_EQUAL(completions->load(), 0U);
    if (mode == "manifest-overlap-flat") {
      auto conflict = edge;
      conflict.collectiveSourceLayoutDigest = sha('9');
      auto invalid = consumerIo.prefetchInput("session-v3", conflict);
      BOOST_REQUIRE(invalid.wait_for(0ms) == std::future_status::ready);
      BOOST_CHECK_THROW(invalid.get(), std::invalid_argument);
      auto duplicate = consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge);
      BOOST_REQUIRE(duplicate.neededByStep == fetchOperation.neededByStep);
      unsigned starts = 0;
      duplicate.notifyWhenFirstReadSettles([&] { ++starts; });
      BOOST_REQUIRE_EQUAL(starts, 1U);
      BOOST_CHECK_NO_THROW(duplicate.firstReadStarted.get());
      *joined = std::move(duplicate.result);
      BOOST_CHECK(joined->wait_for(0ms) == std::future_status::timeout);
    }
    auto overflow = consumerIo.prefetchInputWithFirstReadBarrier("session-v3", edge);
    BOOST_REQUIRE(overflow.result.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK_EXCEPTION(overflow.result.get(), std::runtime_error,
      [] (const std::runtime_error& error) {
        return std::string_view(error.what()) == "dependency root prefetch limit reached or stopped";
      });
    holdManifestMember = false;
    if (cancelManifestMembers || cancelInlineOverflow || cancelRollingMembers) {
      consumerIo.cancelPendingPrefetches();
      consumerIo.drainPendingPrefetches();
      BOOST_REQUIRE(fetched.wait_for(0ms) == std::future_status::ready);
      BOOST_CHECK_THROW(fetched.get(), std::runtime_error);
      BOOST_CHECK(!ndnsf::di::PrefetchWorkerOracle::hasCompatibilityWorkers(consumerIo));
      consumerFace.receive(*heldManifestMember);
      const auto executor = consumerFace.getIoContext().get_executor();
      auto fence = std::make_shared<std::promise<void>>();
      auto fenced = fence->get_future();
      boost::asio::post(executor, [executor, fence] {
        boost::asio::post(executor, [fence] { fence->set_value(); });
      });
      environment.pumpUntil([&] { return fenced.wait_for(0ms) == std::future_status::ready; });
      BOOST_REQUIRE(fenced.wait_for(0ms) == std::future_status::ready);
      BOOST_CHECK_EQUAL(completions->load(), 1U);
      return;
    }
    consumerFace.receive(*heldManifestMember);
    if (corruptRefill) {
      environment.pumpUntil([&] { return heldRefill.has_value(); });
      BOOST_REQUIRE(heldRefill);
      BOOST_REQUIRE(issuedSourceInterests.count(heldRefill->getName()));
      BOOST_REQUIRE_LT(segmentNamesBeforeManifest, manifestSourceSegments);
      auto content = ndn::Buffer(heldRefill->getContent().value_begin(),
                                 heldRefill->getContent().value_end());
      BOOST_REQUIRE(!content.empty());
      content.back() ^= 1;
      heldRefill->setContent(content);
      heldRefill->setSignatureValue(ndn::Buffer(32, 0));
      consumerFace.receive(*heldRefill);
      environment.pumpUntil([&] { return completions->load() != 0; });
      BOOST_REQUIRE(fetched.wait_for(0ms) == std::future_status::ready);
      BOOST_CHECK_THROW(fetched.get(), std::exception);
      consumerIo.drainPendingPrefetches();
      BOOST_CHECK_EQUAL(completions->load(), 1U);
      return;
    }
    environment.pumpUntil([&] { return completions->load() != 0; });
    BOOST_CHECK_EQUAL(completions->load(), 1U);
    if (joined->valid()) {
      BOOST_CHECK(siblingReady->load());
      BOOST_CHECK_THROW(consumerIo.prefetchInputWithCompletion("next-session", edge),
                        PromptCancellableDependencyIo::ReadCreditExhausted);
      auto exhausted = consumerIo.prefetchInput("next-session", edge);
      BOOST_REQUIRE(exhausted.wait_for(0ms) == std::future_status::ready);
      BOOST_CHECK_EXCEPTION(exhausted.get(), std::length_error, [](const auto& error) {
        return std::string_view(error.what()) == "DI_TENSOR_READ_CREDIT";
      });
      BOOST_REQUIRE(joined->wait_for(1s) == std::future_status::ready);
      BOOST_CHECK(joined->get().payload == original.payload);
      BOOST_CHECK_EQUAL(manifestInterests.load(), 1U);
    }
    if (manifestAuthenticated || inlineOversize || inlineWithMembers) {
      BOOST_REQUIRE(consumerWork);
      const auto counts = consumerWork->snapshot().counts;
      for (const auto* phase : {"tensor.ready.root", "tensor.ready.members"}) {
        const std::string key = phase;
        const bool multiple = rollingMembers && key == "tensor.ready.members";
        if (multiple) BOOST_CHECK_GT(counts.at(key + ".tasks"), 1U);
        else BOOST_CHECK_EQUAL(counts.at(key + ".tasks"), 1U);
        BOOST_CHECK_EQUAL(counts.count(key + ".dispatchNs"), 1U);
        BOOST_CHECK_GE(counts.at(key + ".queueNs"), counts.at(key + ".queueMaxNs"));
      }
      if (manifestAuthenticated) {
        BOOST_CHECK_EQUAL(counts.at("tensor.ready.members.neededTasks"), 1U);
      }
      BOOST_CHECK(!ndnsf::di::PrefetchWorkerOracle::hasCompatibilityWorkers(consumerIo));
    }
    if (inlineOversize) BOOST_CHECK_EQUAL(manifestInterests.load(), 1U);
  }
  if (manifestLate) {
    environment.pumpUntil([&] { return manifestInterests.load() != 0; });
    BOOST_REQUIRE_NE(manifestInterests.load(), 0U);
    const auto publishAfter = std::chrono::steady_clock::now() + 450ms;
    environment.pumpUntil([&] { return std::chrono::steady_clock::now() >= publishAfter; });
    BOOST_CHECK(fetched.wait_for(0ms) != std::future_status::ready);
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", edge, original));
  }
  if (shortDeadline) {
    environment.pumpUntil([&] { return fetched.wait_for(0ms) == std::future_status::ready; });
    BOOST_REQUIRE(fetched.wait_for(0ms) == std::future_status::ready);
    const auto elapsed = std::chrono::steady_clock::now() - fetchStarted;
    BOOST_CHECK_GT(manifestInterests.load(), 0U);
    if (manifestLate) {
      BOOST_CHECK(fetched.get().payload == original.payload);
    }
    else {
      BOOST_CHECK_THROW(fetched.get(), std::runtime_error);
      if (manifestTimeout) {
        BOOST_CHECK(elapsed >= 1500ms);
        BOOST_CHECK_EQUAL(segmentInterests, 0U);
      }
      else {
        BOOST_CHECK(elapsed < 1600ms);
        BOOST_CHECK_GT(segmentInterests, 0U);
      }
    }
    return;
  }
  if (mode == "prefetch-renewals") {
    // Only the initial window is issued before any Data exists. Later slots
    // receive credit as validated replies arrive, even before the manifest.
    const auto initialInterests = std::min<std::size_t>(expectedSegments, 16) + 1;
    environment.pumpUntil([&] { return earlyInterests.size() == initialInterests; });
    BOOST_REQUIRE_EQUAL(earlyInterests.size(), initialInterests);
    // Model repeated readiness renewals without a wall-clock sleep. Nonce
    // changes do not alter the Data name or its content authority.
    for (const auto& entry : earlyInterests) {
      for (unsigned renewal = 0; renewal < 32; ++renewal) {
        auto interest = entry.second;
        interest.refreshNonce();
        producerFace.receive(interest);
      }
    }
    bool drained = false;
    boost::asio::post(producerFace.getIoContext(), [&] { drained = true; });
    environment.pumpUntil([&] { return drained; });
    // Exercise an actual pre-publication RTO renewal. Readiness wait is not
    // transport congestion and must not become an RTT sample after publication.
    bool publicationReady = false;
    deliveryScheduler.schedule(ndn::time::milliseconds(600), [&] { publicationReady = true; });
    environment.pumpUntil([&] { return publicationReady; });
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", edge, original));
  }
  environment.pumpUntil([&] {
    return fetched.wait_for(0ms) == std::future_status::ready;
  });
  if (mode == "inline-observed-corrupt") {
    BOOST_CHECK_THROW(fetched.get(), std::runtime_error);
    BOOST_CHECK(!PrefetchWorkerOracle::hasDecodedSizing(consumerIo));
    return;
  }
  if (windowCancellation) {
    BOOST_CHECK_THROW(fetched.get(), std::runtime_error);
    deliveryScheduler.cancelAllEvents();
    bool drained = false;
    boost::asio::post(consumerFace.getIoContext(), [&] { drained = true; });
    environment.pumpUntil([&] { return drained; });
    BOOST_CHECK(windowCancellationRequested);
    BOOST_CHECK_EQUAL(segmentInterests, 16U);
    BOOST_CHECK_LE(maximumUnansweredSegments, 16U);
    probeCancelledSourcePending(consumerFace, environment.keyChain(),
                                producer.getName(), issuedSourceInterests);
    return;
  }
  if (mode == "packed-operation-bounds" || mode == "packed-inflight-bounds") {
    BOOST_CHECK_EXCEPTION(fetched.get(), std::runtime_error, [] (const std::runtime_error& error) {
      return std::string(error.what()).find("does not match mustFetch authority") != std::string::npos;
    });
    if (mode == "packed-inflight-bounds") {
      BOOST_CHECK_EQUAL(segmentInterests, 0U);
    }
    else {
      // A capability budget large enough to isolate operation.maxBytes also
      // permits the existing bounded speculative first read. It must not
      // expand to another name after the invalid manifest arrives.
      BOOST_CHECK_LE(requestedSegments.size(), 1U);
      for (const auto& name : requestedSegments)
        BOOST_CHECK(name == ndn::Name(tensorObjectSegmentName(endpoint, 0)));
    }
    return;
  }
  if (!mode.empty() && !manifestAuthenticated && !feedback &&
      mode != "admission" && mode != "reuse" && mode != "disk" &&
      mode != "quota" && mode != "legacy" && mode != "packed-bounds" &&
      !prefetch && (!inlineDelivery || mode == "inline-corrupt")) {
    const auto expected = (mode == "ciphertext" || mode == "inline-corrupt") ? "ciphertext commitment mismatch" :
                          mode == "bounds" ? "does not match mustFetch authority" :
                          mode == "hmac" ? "HMAC verification failed" :
                          mode == "index" ? "index/rank/size mismatch" :
                          mode == "legacy-binding" ? "inner manifest mismatch" :
                                             "producer signature mismatch";
    if (mode == "context") {
      BOOST_CHECK_EXCEPTION(fetched.get(), std::invalid_argument,
        [](const std::invalid_argument& error) {
          return std::string(error.what()) ==
            "C04 tensor readable fields or commitment mismatch";
        });
      BOOST_CHECK_EQUAL(manifestInterests.load(), 0U);
      BOOST_CHECK_EQUAL(segmentInterests, 0U);
    }
    else {
    BOOST_CHECK_EXCEPTION(fetched.get(), std::runtime_error,
      [&] (const std::runtime_error& error) {
        BOOST_TEST_MESSAGE("Actual rejection: " << error.what());
        return std::string(error.what()).find(expected) != std::string::npos;
      });
    }
    if (mode != "context" && !manual) BOOST_CHECK_EQUAL(mutations, 1U);
    if (mode == "bounds") {
      if (!enableSpeculation) {
        BOOST_CHECK_EQUAL(segmentInterests, 0U);
      }
      else {
        // The sealed deterministic first packet may overlap manifest fetch.
        // Invalid manifest bounds must prevent expansion to any other name;
        // the future still rejects instead of returning reconstructed bytes.
        BOOST_CHECK_LE(requestedSegments.size(), 1U);
        for (const auto& name : requestedSegments)
          BOOST_CHECK(name == ndn::Name(tensorObjectSegmentName(endpoint, 0)));
        BOOST_CHECK_LE(largestPacket, ndn::MAX_NDN_PACKET_SIZE);
      }
    }
    return;
  }
  if (mode == "inline-compressed-binding") {
    BOOST_CHECK_EXCEPTION(fetched.get(), std::runtime_error, [] (const std::runtime_error& error) {
      return std::string(error.what()).find("producer signature mismatch") != std::string::npos;
    });
    BOOST_CHECK_EQUAL(mutations, 1U);
    // Raw multi-segment publication may already have issued bounded speculative
    // reads. A bad Producer signature must still reject the complete object.
    BOOST_CHECK_LE(segmentInterests, expectedSegments - 1);
    for (const auto& name : requestedSegments) {
      BOOST_CHECK(name == ndn::Name(tensorObjectSegmentName(endpoint, 1)) ||
                  name == ndn::Name(tensorObjectSegmentName(endpoint, 2)));
    }
    return;
  }
  if (mode == "packed-bounds") {
    try {
      fetched.get();
      BOOST_FAIL("authenticated packed expansion was not rejected");
    }
    catch (const std::invalid_argument& error) {
      BOOST_CHECK_EQUAL(error.what(), "packed tensor bundle size exceeds bounds");
    }
    BOOST_CHECK_EQUAL(uniquePackets.size(), 2U);
    BOOST_CHECK_EQUAL(segmentInterests, 1U);
    return;
  }
  std::optional<TensorBundle> reconstructed;
  try {
    reconstructed = fetched.get();
  }
  catch (const std::exception& error) {
    BOOST_FAIL("dependency transfer failed before reconstruction: " << error.what()
      << " manifest_interests=" << manifestInterests.load()
      << " segment_interests=" << segmentInterests
      << " source_interest_transmissions=" << sourceInterestTransmissions
      << " source_interest_names=" << issuedSourceInterests.size()
      << " unique_packets=" << uniquePackets.size()
      << " requested_segments=" << requestedSegments.size()
      << " largest_wire=" << largestPacket);
  }
  BOOST_REQUIRE(reconstructed);
  if (!collectTransferObservations) {
    environment.pumpUntil([&] { return quietCompletions->load() != 0; });
    BOOST_CHECK_EQUAL(quietCompletions->load(), 1U);
    BOOST_CHECK(!original.transferObservation);
    BOOST_CHECK(!reconstructed->transferObservation);
  }
  if (mode == "prefetch") {
    BOOST_REQUIRE(reconstructed->transferObservation);
    BOOST_CHECK(reconstructed->transferObservation->readySteadyNs.has_value());
    const auto received = consumerWork->snapshot().networkTransfers;
    const auto published = producerWork->snapshot().networkTransfers;
    BOOST_REQUIRE_EQUAL(received.size(), 1U);
    BOOST_REQUIRE_EQUAL(published.size(), 1U);
    const auto& [receiveKey, receiveTotal] = *received.begin();
    const auto& [publishKey, publishTotal] = *published.begin();
    BOOST_CHECK(std::get<1>(receiveKey) == NativeNetworkTransferKind::RECEIVE);
    BOOST_CHECK(std::get<1>(publishKey) == NativeNetworkTransferKind::PUBLICATION);
    BOOST_CHECK_EQUAL(receiveTotal.objects, 1U);
    BOOST_CHECK_EQUAL(publishTotal.objects, 1U);
    BOOST_CHECK_EQUAL(receiveTotal.tensorBytes.total, publishTotal.tensorBytes.total);
    BOOST_CHECK_GT(receiveTotal.dataWireBytes.total, 0U);
    BOOST_CHECK_GT(publishTotal.dataWireBytes.total, 0U);
  }
  if (observedSizing) {
    BOOST_CHECK(reconstructed->payload == original.payload);
    BOOST_CHECK_EQUAL(segmentNamesBeforeManifest, 0U);
    BOOST_CHECK_EQUAL(PrefetchWorkerOracle::hasDecodedSizing(consumerIo),
                      mode != "inline-observed-prefill");

    // Advance to another authenticated operation in the same invocation.
    endpoint.round += mode == "inline-observed-skip" ? 16 : 8;
    if (mode == "inline-observed-batch") ++endpoint.microbatch;
    NativePlanProjectionBuilder::certifyEndpoint(endpoint);
    edge.round = endpoint.round;
    edge.microbatch = endpoint.microbatch;
    edge.collectiveOperationIndex = endpoint.round;
    edge.endpointDigest = endpoint.endpointDigest;
    edge.manifestContractDigest = endpoint.manifestDigest;
    edge.executionObjectDigest = computeTensorExecutionObjectDigest(endpoint);
    edge.plannedDataName = tensorObjectNamePrefix(endpoint);
    edge.manifestDataName = tensorObjectManifestName(endpoint);
    edge.projectedTensorName = std::make_shared<const ProjectedTensorName>(
      makeTensorObjectName(endpoint));
    {
      std::lock_guard<std::mutex> lock(manifestNameMutex);
      expectedManifestUri = edge.manifestDataName;
    }
    requestedSegments.clear();
    segmentInterests = 0;
    segmentNamesBeforeManifest = 0;
    if (mode == "inline-observed-bytes") original.payload.resize(7117, 0x19);
    if (mode == "inline-observed-count") original.payload.resize(14017, 0x23);
    if (mode == "inline-observed-shrink") original.payload.resize(5994);
    const bool expectedHint = mode != "inline-observed-prefill" &&
      mode != "inline-observed-skip" && mode != "inline-observed-batch";
    holdObservedManifest = expectedHint;
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", edge, original));
    auto next = consumerIo.prefetchInput("session-v3", edge);
    environment.pumpUntil([&] { return next.wait_for(0ms) == std::future_status::ready; });
    if (mode == "inline-observed-cancel") {
      BOOST_CHECK_THROW(next.get(), std::runtime_error);
      BOOST_CHECK(!PrefetchWorkerOracle::hasDecodedSizing(consumerIo));
      BOOST_CHECK_EQUAL(segmentInterests, 1U);
      consumerIo.drainPendingPrefetches();
      return;
    }
    const auto result = next.get();
    BOOST_CHECK(result.payload == original.payload);
    BOOST_CHECK_EQUAL(result.expectedSegments, 1 + (original.payload.size() - 1) / chunkSize);
    BOOST_CHECK_EQUAL(segmentNamesBeforeManifest, expectedHint ? 1U : 0U);
    BOOST_CHECK(!heldManifest);
    return;
  }
  if (mode == "prefetch") {
    for (const auto& statistics : {producerWork, consumerWork}) {
      BOOST_REQUIRE(statistics);
      const auto snapshot = statistics->snapshot();
      BOOST_REQUIRE(snapshot.complete);
      BOOST_CHECK_EQUAL(snapshot.activeSpans, 0U);
      BOOST_REQUIRE(snapshot.phases.count("group-operation-lookup"));
      const auto& lookup = snapshot.phases.at("group-operation-lookup");
      BOOST_CHECK(lookup.kind == NativeWorkKind::LOCAL);
      BOOST_CHECK_GT(lookup.calls, 0U);
    }
    const auto snapshot = consumerWork->snapshot();
    BOOST_CHECK_EQUAL(snapshot.phases.at("tensor-operation-key-derive").calls, 1U);
    BOOST_CHECK_EQUAL(snapshot.phases.at("tensor-segment-open").calls, 13U);
    BOOST_REQUIRE(snapshot.phases.count("dependency-prefetch-worker"));
    const auto& prefetchWorker = snapshot.phases.at("dependency-prefetch-worker");
    BOOST_CHECK(prefetchWorker.kind == NativeWorkKind::LOCAL);
    BOOST_CHECK_GT(prefetchWorker.calls, 0U);
    BOOST_REQUIRE(snapshot.phases.count("tensor-manifest-readiness-wait"));
    const auto& exactFetchWait =
      snapshot.phases.at("tensor-manifest-readiness-wait");
    BOOST_CHECK(exactFetchWait.kind == NativeWorkKind::WAIT);
    BOOST_CHECK_GT(exactFetchWait.calls, 0U);
    BOOST_REQUIRE(snapshot.phases.count("dependency-speculative-batch-wait"));
    const auto& batchWait = snapshot.phases.at("dependency-speculative-batch-wait");
    BOOST_CHECK(batchWait.kind == NativeWorkKind::WAIT);
    BOOST_CHECK_GT(batchWait.calls, 0U);
  }
  BOOST_CHECK_EQUAL_COLLECTIONS(
      reconstructed->payload.begin(), reconstructed->payload.end(),
      original.payload.begin(), original.payload.end());
  BOOST_CHECK_EQUAL(reconstructed->expectedSegments, expectedSegments);
  BOOST_CHECK_EQUAL(reconstructed->expectedBytes, original.payload.size());
  // End this consumer's ownership before requesting the immutable object again.
  reconstructed.reset();
  if (mode == "disk") {
    const auto firstWires = uniquePackets;
    BOOST_REQUIRE_GT(firstWires.size(), 1U);
    for (const auto& item : firstWires)
      BOOST_CHECK_EQUAL(producer.evictImsPrefixForTest(item.first), 0U);
    // Evict the current packet batch before replay. The original request
    // must remain readable by name from the private file.
    std::vector<std::shared_ptr<const ndn::Data>> later;
    const auto next = ndn::Name(producer.getName()).append("next-publication");
    BOOST_REQUIRE(ndn_service_framework::test::ExactPublicationOracle::publish(
      producerContext, next, ndn::Buffer{1}, nullptr, later, 60000, 1U << 20));
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", edge, original));
    auto reread = consumerIo.prefetchInput("session-v3", edge);
    environment.pumpUntil([&] { return reread.wait_for(0ms) == std::future_status::ready; });
    BOOST_REQUIRE(reread.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK(reread.get().payload == original.payload);
    BOOST_CHECK(uniquePackets == firstWires);
    auto changed = original;
    changed.payload.back() ^= 1;
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", edge, changed),
                      std::invalid_argument);
  }
  if (boundedWindow) {
    const bool largerWindow = windowCancellation || windowRefill || mode == "inline-window";
    BOOST_CHECK_EQUAL(expectedSegments, adaptiveWindow ? 65U : largerWindow ? 21U : 13U);
    const auto expectedRequests = adaptiveWindow ? 64U : largerWindow ? 20U :
      mode == "prefetch" ? 13U : 12U;
    BOOST_CHECK_EQUAL(requestedSegments.size(), expectedRequests);
    if (windowRefill) {
      BOOST_CHECK_MESSAGE(refilledBeforeHeldReply,
                          "segment17 waited for the slow first window to finish");
      deliveryScheduler.cancelAllEvents();
    }
    else {
      BOOST_CHECK_EQUAL(segmentInterests, expectedRequests + (windowLoss ? 1U : 0U));
    }
    if (windowLoss) {
      BOOST_CHECK_EQUAL(windowLossTargetInterests, 2U);
      BOOST_CHECK_GT(windowLossDroppedReplies, 0U);
    }
    BOOST_CHECK_GT(maximumUnansweredSegments, 0U);
    BOOST_TEST_MESSAGE("SPEC216_TENSOR_WINDOW max_unanswered=" << maximumUnansweredSegments);
    BOOST_CHECK_LE(maximumUnansweredSegments, expectedRequests);
    if (adaptiveWindow) {
      const auto counts = consumerWork->snapshot().counts;
      if (windowGrowth) BOOST_CHECK_GT(maximumUnansweredSegments, 16U);
      const auto counter = windowMark ? "core.exact-data.congestion.marks" :
        "core.exact-data.congestion.losses";
      BOOST_REQUIRE(counts.count(counter));
      if (windowMark || windowLoss) {
        BOOST_CHECK_GT(counts.at(counter), 0U);
        BOOST_REQUIRE(counts.count("core.exact-data.congestion.decreases"));
        BOOST_CHECK_GT(counts.at("core.exact-data.congestion.decreases"), 0U);
      }
      else BOOST_CHECK_EQUAL(counts.at(counter), 0U);
    }
    BOOST_CHECK(unansweredSegments.empty());
  }
  if (mode == "inline-compressed") {
    const auto firstWires = uniquePackets;
    const ndn::Data root(ndn::Block(std::make_shared<const ndn::Buffer>(
      firstWires.at(ndn::Name(edge.manifestDataName)))));
    const auto& content = root.getContent();
    const auto framed = decodeTensorManifestWithFirstSegment(
      {content.value_begin(), content.value_end()}, ndn::MAX_NDN_PACKET_SIZE);
    const auto manifest = decodeTensorObjectManifest(framed.first);
    BOOST_CHECK_EQUAL(manifest.unpackedBytes, 0U);
    BOOST_CHECK_EQUAL(manifest.totalBytes, original.payload.size());
    BOOST_CHECK_EQUAL(manifest.segmentCount, expectedSegments);
    BOOST_CHECK_EQUAL(firstWires.size(), expectedSegments);
    BOOST_CHECK_GT(segmentInterests, 0U);
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", edge, original));
    auto changed = original;
    changed.payload.back() ^= 1;
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", edge, changed), std::invalid_argument);
    BOOST_CHECK(uniquePackets == firstWires);
  }
  if (mode == "reuse") {
    const auto firstWires = uniquePackets;
    const auto readOriginals = [&] {
      std::weak_ptr<int> callbackOwner;
      auto reads = std::async(std::launch::async, [&] {
        for (const auto& item : firstWires) {
          auto owner = std::make_shared<int>(0);
          callbackOwner = owner;
          const auto content = consumerContext.fetchSignedExactData(
            groupId, item.first, producer.getName(), 5000, [owner] { return false; });
          if (!content) throw std::runtime_error("exact tensor retry original is absent");
        }
      });
      environment.pumpUntil([&] { return reads.wait_for(0ms) == std::future_status::ready; });
      BOOST_REQUIRE_NO_THROW(reads.get());
      environment.pumpUntil([&] { return callbackOwner.expired(); });
      BOOST_CHECK_MESSAGE(callbackOwner.expired(), "completed batch retained its callback");
    };
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", edge, original));
    BOOST_CHECK_THROW(producerIo.retireSerialMemberOutput(edge.collectiveOperationIndex),
                      std::logic_error);
    auto anotherProjection = edge;
    anotherProjection.consumerRole = "S1R1";
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", anotherProjection, original));
    auto changed = original;
    changed.payload.back() ^= 1;
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", edge, changed), std::invalid_argument);
    auto changedProtection = edge;
    changedProtection.transportScope += "-changed";
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", changedProtection, original), std::invalid_argument);
    auto changedMetadata = edge;
    changedMetadata.consumerRoles.push_back("foreign-consumer");
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", changedMetadata, original), std::invalid_argument);
    readOriginals();
    BOOST_CHECK(uniquePackets == firstWires);
    BOOST_CHECK_GT(packets, firstWires.size());

    // Re-enter the same retained publication through alternate Name spellings.
    // The canonical projected sidecar stays in place so the planned-name
    // lookup takes the URI-parse fallback, while the alternate manifest prefix
    // makes its fast string check fall through to parsed Name equality. Both
    // spellings must address exactly the original publication.
    const ndn::Name canonicalPlanned(edge.plannedDataName);
    const ndn::Name canonicalManifest(edge.manifestDataName);
    const auto alternatePlanned = canonicalPlanned.toUri(ndn::name::UriFormat::ALTERNATE);
    const auto alternateManifest = canonicalManifest.toUri(ndn::name::UriFormat::ALTERNATE);
    BOOST_REQUIRE(alternatePlanned != edge.plannedDataName);
    BOOST_REQUIRE(alternateManifest != edge.manifestDataName);
    BOOST_REQUIRE(ndn::Name(alternatePlanned) == canonicalPlanned);
    BOOST_REQUIRE(ndn::Name(alternateManifest) == canonicalManifest);
    BOOST_REQUIRE(ndn::Name(alternatePlanned).wireEncode() == canonicalPlanned.wireEncode());
    BOOST_REQUIRE(ndn::Name(alternateManifest).wireEncode() == canonicalManifest.wireEncode());

    auto alternatePlannedEdge = edge;
    alternatePlannedEdge.plannedDataName = alternatePlanned;
    BOOST_REQUIRE(alternatePlannedEdge.projectedTensorName &&
                  alternatePlannedEdge.projectedTensorName->uri() != alternatePlanned);
    auto alternateManifestEdge = edge;
    alternateManifestEdge.manifestDataName = alternateManifest;

    // The installed decoder accepts different encodings of the outer Name
    // header. Name comparison and the original-packet cache use the components.
    const auto& canonicalWire = canonicalPlanned.wireEncode();
    BOOST_REQUIRE_EQUAL(*canonicalWire.begin(), ndn::tlv::Name);
    ndn::Buffer alternateWrapper{253, 0, ndn::tlv::Name};
    alternateWrapper.insert(alternateWrapper.end(), canonicalWire.begin() + 1,
                            canonicalWire.end());
    const ndn::Block alternateBlock(
      ndn::span<const std::uint8_t>(alternateWrapper.data(), alternateWrapper.size()));
    const ndn::Name wrappedName(alternateBlock);
    BOOST_REQUIRE_EQUAL(wrappedName.compare(canonicalPlanned), 0);
    BOOST_REQUIRE_NE(wrappedName.wireEncode().size(), canonicalWire.size());
    auto alternateWrapperEdge = edge;
    alternateWrapperEdge.projectedTensorName = std::make_shared<const ProjectedTensorName>(
      wrappedName);
    BOOST_REQUIRE_EQUAL(alternateWrapperEdge.projectedTensorName->uri(), edge.plannedDataName);
    BOOST_REQUIRE_NE(alternateWrapperEdge.projectedTensorName->wire().size(),
                     canonicalWire.size());

    // Force the replay to reinsert the retained originals rather than relying
    // on a previous IMS copy, then capture every wire sent during the reads.
    for (const auto& item : firstWires)
      BOOST_REQUIRE_EQUAL(producer.evictImsPrefixForTest(item.first), 1U);
    const auto beforeAliasReplay = packets;
    captureReplayedWires = true;
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", alternateWrapperEdge, original));
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", alternatePlannedEdge, original));
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", alternateManifestEdge, original));
    readOriginals();
    captureReplayedWires = false;
    BOOST_CHECK_GT(packets, beforeAliasReplay);
    BOOST_CHECK(uniquePackets == firstWires);
    BOOST_CHECK(replayedWires == firstWires);

    auto aliasConflict = alternatePlannedEdge;
    aliasConflict.manifestDataName = alternateManifest;
    auto changedAlias = original;
    changedAlias.payload.back() ^= 1;
    const auto beforeAliasConflict = packets;
    BOOST_CHECK_EXCEPTION(producerIo.publishOutput("session-v3", aliasConflict, changedAlias),
                          std::invalid_argument, [] (const std::invalid_argument& error) {
                            return std::string(error.what()) ==
                              "immutable tensor publication conflict";
                          });
    BOOST_CHECK_EQUAL(packets, beforeAliasConflict);
    BOOST_CHECK(uniquePackets == firstWires);

    const auto& first = firstWires.rbegin()->second;
    auto conflicting = std::make_shared<ndn::Data>(ndn::Block(
      ndn::span<const std::uint8_t>(first.data(), first.size())));
    conflicting->setContent(ndn::Buffer{0x42});
    environment.keyChain().sign(*conflicting, ndn::security::signingByCertificate(
      producer.getSigningCertificateName()));
    ndn::nacabe::SPtrVector<ndn::Data> injected{conflicting}, noKeys;
    // Explicit local fault injection keeps both same-Name/different-digest
    // IMS entries. Arbitrary find(Name) cannot qualify immutable admission.
    BOOST_CHECK_THROW(producer.serveDataWithIMS(injected, noKeys), std::invalid_argument);
    ndn_service_framework::test::TensorOriginalOracle::poison(producer, *conflicting);
    const auto beforeRejectedReplay = packets;
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", edge, original), std::invalid_argument);
    BOOST_CHECK_EQUAL(packets, beforeRejectedReplay);
    std::vector<std::pair<ndn::Name, ndn::Buffer>> originalObjects;
    for (const auto& item : firstWires) {
      const ndn::Data packet(ndn::Block(ndn::span<const std::uint8_t>(item.second.data(), item.second.size())));
      originalObjects.emplace_back(packet.getName(), ndn::Buffer(
        packet.getContent().value_begin(), packet.getContent().value_end()));
    }
    BOOST_CHECK_THROW(producerContext.publishSignedExactData(groupId, originalObjects, 60000), std::invalid_argument);
    BOOST_CHECK_EQUAL(packets, beforeRejectedReplay);
  }
  const bool expectInline = inlineDelivery && !inlineOversize;
  const auto indexPages = manifestAuthenticated
    ? SegmentManifestVerifier::pageCountFor(manifestSourceSegments) : 0;
  BOOST_CHECK_EQUAL(uniquePackets.size(), expectedSegments + indexPages + (expectInline ? 0U : 1U));
  if (manifestAuthenticated) {
    BOOST_CHECK_EQUAL(expectedSegments, manifestSourceSegments);
    if (overlap) BOOST_CHECK_GE(segmentNamesBeforeManifest, 2U);
    else BOOST_CHECK_EQUAL(segmentNamesBeforeManifest, 0U);
    BOOST_CHECK_EQUAL(requestedSegments.size(), manifestSourceSegments);
    for (const auto& [name, wire] : uniquePackets) {
      const ndn::Data packet(ndn::Block(std::make_shared<const ndn::Buffer>(wire)));
      if (manifestMac) {
        BOOST_CHECK_EQUAL(packet.getSignatureType(), ndn::tlv::SignatureHmacWithSha256);
      }
      else if (name == ndn::Name(edge.manifestDataName)) {
        BOOST_CHECK(packet.getSignatureInfo().hasKeyLocator());
      }
      else {
        BOOST_CHECK_EQUAL(packet.getSignatureType(), ndn::tlv::DigestSha256);
        // Both pages in the 129-member fixture fit in the early window.
        // Later DATA Interests must use the same names as the initial ones.
        BOOST_CHECK(issuedSourceInterests.count(overlap ? name : packet.getFullName()));
      }
    }
    const auto originals = uniquePackets;
    const auto before = packets;
    ndnsf::di::PrefetchWorkerOracle::setMemberSessionMacKey(producerIo, manifestMac
      ? std::make_shared<const std::vector<std::uint8_t>>(32, 0xa5) : manifestKey);
    BOOST_CHECK_THROW(producerIo.publishOutput("session-v3", edge, original), std::invalid_argument);
    ndnsf::di::PrefetchWorkerOracle::setMemberSessionMacKey(
      producerIo, manifestMac ? manifestKey : nullptr);
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", edge, original));
    auto reread = consumerIo.prefetchInput("session-v3", edge);
    environment.pumpUntil([&] { return reread.wait_for(0ms) == std::future_status::ready; });
    BOOST_REQUIRE(reread.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK(reread.get().payload == original.payload);
    BOOST_CHECK(uniquePackets == originals);
    BOOST_CHECK_GT(packets, before);
  }
  if (inlineOversize) {
    BOOST_CHECK_EQUAL(requestedSegments.count(ndn::Name(tensorObjectSegmentName(endpoint, 0))), 1U);
    const ndn::Data rawManifest(ndn::Block(std::make_shared<const ndn::Buffer>(
      uniquePackets.at(ndn::Name(edge.manifestDataName)))));
    const ndn::Data rawFirst(ndn::Block(std::make_shared<const ndn::Buffer>(
      uniquePackets.at(ndn::Name(tensorObjectSegmentName(endpoint, 0))))));
    BOOST_CHECK_LE(rawFirst.wireEncode().size(), ndn::MAX_NDN_PACKET_SIZE);
    const auto& header = rawManifest.getContent();
    const auto& first = rawFirst.getContent();
    const std::vector<std::uint8_t> headerWire{header.value_begin(), header.value_end()};
    const auto plainManifest = decodeTensorManifestWithFirstSegment(headerWire, ndn::MAX_NDN_PACKET_SIZE);
    BOOST_CHECK(plainManifest.second.empty());
    BOOST_CHECK(plainManifest.first == headerWire);
    const auto candidate = encodeTensorManifestWithFirstSegment(
      {header.value(), header.value() + header.value_size()},
      {first.value(), first.value() + first.value_size()}, ndn::MAX_NDN_PACKET_SIZE);
    BOOST_REQUIRE_LE(candidate.size(), ndn::MAX_NDN_PACKET_SIZE);
    ndn::Data oversized(ndn::Name(edge.manifestDataName));
    oversized.setFreshnessPeriod(ndn::time::milliseconds(60000));
    oversized.setContent(ndn::Buffer(candidate.begin(), candidate.end()));
    environment.keyChain().sign(oversized, ndn::security::signingByCertificate(
      producer.getSigningCertificateName()));
    BOOST_TEST_MESSAGE("Actual inline boundary chunk=" << chunkSize
      << " wrapper=" << candidate.size()
      << " standalone_wire=" << rawFirst.wireEncode().size()
      << " candidate_wire=" << oversized.wireEncode().size());
    BOOST_CHECK_GT(oversized.wireEncode().size(), ndn::MAX_NDN_PACKET_SIZE);
  }
  if (expectInline) {
    BOOST_CHECK_EQUAL(requestedSegments.count(
      ndn::Name(tensorObjectSegmentName(endpoint, 0))), 0U);
    if (mode == "inline-single")
      BOOST_CHECK_EQUAL(segmentInterests, 0U);
    if (mode == "inline-prefetch") {
      BOOST_CHECK_EQUAL(expectedSegments, 13U);
      BOOST_CHECK_EQUAL(segmentNamesBeforeManifest, 12U);
      BOOST_CHECK_EQUAL(segmentInterests, 12U);
    }
  }
  if (feedback) {
    BOOST_CHECK_GT(manifestInterests.load(), 0U);
    BOOST_CHECK_GT(segmentInterests, 0U);
    BOOST_CHECK_EQUAL(requestedSegments.count(ndn::Name(tensorObjectSegmentName(endpoint, 0))), 1U);
    const auto binding = parseProducerDataName(ndn::Name(edge.plannedDataName), producer.getName());
    BOOST_REQUIRE(binding);
    BOOST_CHECK(binding->suffix.get(5) == makeNamingDecimalComponent(mode == "feedback-next" ? 1 : 0));
    if (semanticFeedback) {
      BOOST_CHECK(binding->suffix.get(1) == ndn::name::Component("logical-123"));
      BOOST_CHECK(binding->suffix.get(7) == ndn::name::Component("prefill"));
      BOOST_CHECK(binding->suffix.get(9) == ndn::name::Component("S1R0"));
      BOOST_CHECK(binding->suffix.get(11) == ndn::name::Component("token-feedback"));
    }
    else {
      BOOST_CHECK(binding->suffix.get(11) == makeNamingDecimalComponent(2));
      BOOST_CHECK(binding->suffix.get(7) == makeNamingLabelComponent("S1R0"));
    }
  }
  BOOST_CHECK_GE(packets, uniquePackets.size());
  if (mode == "prefetch-renewals") {
    BOOST_CHECK_EQUAL(packets, expectedSegments + 1);
    BOOST_CHECK_GT(segmentInterests, expectedSegments);
    const auto counts = consumerWork->snapshot().counts;
    BOOST_REQUIRE(counts.count("core.exact-data.congestion.decreases"));
    BOOST_CHECK_EQUAL(counts.at("core.exact-data.congestion.decreases"), 0U);
    BOOST_CHECK_EQUAL(counts.at("core.exact-data.rtt.samples"), 0U);
  }
  BOOST_CHECK_LE(largestPacket, ndn::MAX_NDN_PACKET_SIZE);
  if (mode == "prefetch" || mode == "prefetch-bytes" || mode == "prefetch-chunk") {
    BOOST_CHECK_EQUAL(expectedSegments, 13U);
    BOOST_CHECK_EQUAL(segmentNamesBeforeManifest, expectedSegments);
    BOOST_CHECK_EQUAL(segmentInterests, expectedSegments);
  }
  if (mode == "prefetch-budget")
    BOOST_CHECK_LE(segmentNamesBeforeManifest, 1U);
  BOOST_TEST_MESSAGE("Actual signed packets: " << packets << ", largest bytes: " << largestPacket);
}

BOOST_AUTO_TEST_CASE(LargeTensorUsesBoundedSignedPackets) { runTransfer(""); }
BOOST_AUTO_TEST_CASE(TransfersVerifiedTensorWithoutDiagnosticReceipts)
{
  runTransfer("inline-quiet", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(ExactRetentionWaitHonorsCancellationAndDeadline)
{
  using Clock = std::chrono::steady_clock;
  unsigned attempts = 0;
  const auto held = [&] { ++attempts; return false; };
  using ndnsf::di::detail::awaitExactReaders;
  BOOST_CHECK_THROW(awaitExactReaders(Clock::now() + 1s, [&] { return attempts == 0; }, held),
                    std::runtime_error);
  BOOST_CHECK_EQUAL(attempts, 1U);
  BOOST_CHECK_THROW(awaitExactReaders(Clock::now(), [] { return true; }, held), std::runtime_error);
  BOOST_CHECK_EQUAL(attempts, 1U);
  BOOST_CHECK_THROW(awaitExactReaders(Clock::now() + 2ms, [] { return true; }, held),
                    std::runtime_error);
  BOOST_CHECK_GT(attempts, 1U);
  BOOST_CHECK_NO_THROW(awaitExactReaders(Clock::now() + 1s, [] { return true; },
                                         [] { return true; }));
}

BOOST_AUTO_TEST_CASE(PairMemberTransferRequiresExactPpOrTpDirection)
{
  runTransfer("pp-pair", true, 0, 1);
  runTransfer("tp-pair", true, 0, 1);
  runTransfer("tp-pair-window", true, 0, 1);
  runTransfer("tp-pair-large", true, 0, 1);
}

BOOST_AUTO_TEST_CASE(ExactManifestWindowParksMembersUntilRootAndPagesValidate)
{
  runTransfer("manifest-overlap", true, 0, 1);
  runTransfer("manifest-overlap-flat", true, 0, 2);
}

BOOST_AUTO_TEST_CASE(ExactManifestWindowRejectsCorruptRefillAfterRootAdmission)
{
  runTransfer("manifest-overlap-corrupt-refill", true, 0, 1);
}

BOOST_AUTO_TEST_CASE(ExactManifestWindowRejectsEarlyCorruptMember)
{
  runTransfer("manifest-overlap-corrupt", true, 0, 1);
  runTransfer("manifest-no-credit", true, 0, 1);
}

BOOST_AUTO_TEST_CASE(ManifestTensorUsesProvenDigestNamesAndReplaysOriginals)
{
  runTransfer("manifest-authenticated", true, 0, 1);
}

BOOST_AUTO_TEST_CASE(MacManifestTensorRejectsKeyChangeAndReplaysOriginals)
{
  runTransfer("manifest-authenticated-mac", true, 0, 1);
}

BOOST_AUTO_TEST_CASE(SerialExpertPublicationRejectsResubmitAndServesOriginalWire)
{
  runTransfer("serial-member-publish", true, 0, 1);
}

BOOST_AUTO_TEST_CASE(SerialMemberGuardCancelsOutstandingInterestsOnReader)
{
  runTransfer("serial-member-cancel", true, 0, 1);
  runTransfer("serial-member-poll-cancel", true, 0, 1);
}

BOOST_AUTO_TEST_CASE(SerialReplyPreparationFailureCancelsOutstandingInterests)
{
  runTransfer("serial-member-prepare-failure", true, 0, 1);
}

BOOST_AUTO_TEST_CASE(ExactBatchPinsCertificateAlgorithmOnReadAndReplay)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  environment.disconnectProviderPeerTransportForTest();
  auto& producer = environment.provider(0);
  auto& consumer = environment.provider(1);
  auto& face = environment.providerFace(1);
  const auto name = ndn::Name(producer.getName()).append("pinned-signature");
  CollaborationTransferMetrics auth;
  auth.signatureKeyType = ndn::KeyType::RSA;
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  BOOST_REQUIRE(Oracle::publish(producer, name, ndn::Buffer{1}, originals, &auth));
  BOOST_REQUIRE_EQUAL(originals.size(), 1U);
  BOOST_CHECK_EQUAL(originals[0]->getSignatureType(), ndn::tlv::SignatureSha256WithRsa);
  auth.signatureKeyType = ndn::KeyType::EC;
  BOOST_CHECK_THROW(Oracle::replay(producer, originals, &auth), std::invalid_argument);
  bool issued = false;
  ndn::signal::ScopedConnection connection =
    face.onSendInterest.connect([&] (const ndn::Interest& interest) {
      if (interest.getName() == name) issued = true;
    });
  for (auto key : {ndn::KeyType::EC, ndn::KeyType::RSA}) {
    issued = false;
    auth.signatureKeyType = key;
    auto fetch = Oracle::fetchContent(consumer, {name}, producer.getName(), auth, 0);
    environment.pumpUntil([&] { return issued; });
    BOOST_REQUIRE(issued);
    face.receive(*originals.front());
    environment.pumpUntil([&] { return fetch.wait_for(0ms) == std::future_status::ready; });
    BOOST_CHECK_EQUAL(fetch.get().has_value(), key == ndn::KeyType::RSA);
  }
}

BOOST_AUTO_TEST_CASE(AuthenticatedMemberContentChargesFullWire)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  environment.disconnectProviderPeerTransportForTest();
  auto& producer = environment.provider(0);
  auto& consumer = environment.provider(1);
  auto& face = environment.providerFace(1);
  const auto name = ndn::Name(producer.getName()).append("member-content");
  const ndn::Buffer payload{1, 2, 3};
  CollaborationTransferMetrics metrics;
  metrics.memberAuthMode = CollaborationTransferMetrics::MemberAuthMode::DirectionMac;
  metrics.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x5a);
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  BOOST_REQUIRE(Oracle::publish(producer, name, payload, originals, &metrics));
  BOOST_REQUIRE_EQUAL(originals.size(), 1U);
  const auto& data = *originals.front();
  const auto bytes = data.wireEncode().size();
  bool issued = false;
  ndn::signal::ScopedConnection connection =
    face.onSendInterest.connect([&] (const ndn::Interest& interest) {
      if (interest.getName() == name)
        issued = true;
    });
  const auto checkRead = [&] (std::size_t limit, bool cancel) {
    // Use a distinct owner so the producer's key cannot mask a stale read.
    std::weak_ptr<const std::vector<std::uint8_t>> readKey;
    {
      auto auth = metrics;
      auth.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(*metrics.sessionMacKey);
      readKey = auth.sessionMacKey;
      issued = false;
      auto fetch = Oracle::fetchContent(consumer, {name}, producer.getName(), auth, limit);
      auth.sessionMacKey.reset();
      environment.pumpUntil([&] { return issued; });
      BOOST_REQUIRE(issued);
      BOOST_REQUIRE(!readKey.expired());
      if (cancel)
        fetch.cancel();
      else
        face.receive(data);
      environment.pumpUntil([&] { return fetch.wait_for(0ms) == std::future_status::ready; });
      const auto result = fetch.get();
      BOOST_REQUIRE_EQUAL(static_cast<bool>(result), !cancel && limit == bytes);
      if (result) {
        BOOST_REQUIRE_EQUAL(result->contents.size(), 1U);
        const auto& actual = result->contents.front();
        BOOST_CHECK_EQUAL_COLLECTIONS(actual.begin(), actual.end(), payload.begin(), payload.end());
      }
    }
    // Drain already queued Face cleanup without waiting for a readiness renewal.
    face.processEvents(ndn::time::milliseconds(-1));
    BOOST_CHECK(readKey.expired());
  };
  checkRead(bytes - 1, false);
  checkRead(bytes, false);
  checkRead(bytes, true);
}

BOOST_AUTO_TEST_CASE(CollaborationReadStreamPreservesPartialPacketAcrossIdle)
{
  using Stream = boost::asio::local::stream_protocol;
  boost::asio::io_context io;
  const auto path = std::filesystem::temp_directory_path() /
    ("di-reader-" + std::to_string(ndn::random::generateWord64()) + ".sock");
  Stream::acceptor server(io, Stream::endpoint(path.string()));
  const auto cleanup = ndn::make_scope_exit([&] { ::unlink(path.c_str()); });
  Stream::socket peer(io);
  bool connected = false;
  server.async_accept(peer, [&](const auto& ec) { connected = !ec; });
  std::vector<ndn::Block> received;
  ndnsf::di::detail::TensorReadTransport reader(path.string());
  reader.connect(io, [&](const auto& wire) { received.push_back(wire); });
  const auto close = ndn::make_scope_exit([&] { reader.close(); });
  io.run_for(1s);
  BOOST_REQUIRE(connected);
  io.restart();
  reader.resume();

  // One socket read can include the last matching Data and the beginning of
  // a late duplicate. The next Interest resumes the Face at that byte offset.
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto packet = [&](const char* name) {
    ndn::Data data{ndn::Name(name)};
    keys.sign(data, ndn::signingWithSha256());
    return data.wireEncode();
  };
  const auto data = packet("/tensor/previous");
  const auto next = packet("/tensor/next");
  boost::asio::write(peer, boost::asio::buffer(data.data(), data.size()));
  boost::asio::write(peer, boost::asio::buffer(data.data(), 1));
  io.run_for(30ms);
  BOOST_REQUIRE_EQUAL(received.size(), 1U);
  reader.pause();
  reader.resume();
  boost::asio::write(peer, boost::asio::buffer(data.data() + 1, data.size() - 1));
  boost::asio::write(peer, boost::asio::buffer(next.data(), next.size()));
  io.run_for(30ms);
  BOOST_REQUIRE_EQUAL(received.size(), 3U);
  BOOST_CHECK(received[1] == data);
  BOOST_CHECK(received[2] == next);

  reader.pause();
  reader.pause();
  boost::asio::write(peer, boost::asio::buffer(data.data(), data.size()));
  io.run_for(30ms);
  BOOST_CHECK_EQUAL(received.size(), 3U);
  reader.resume();
  reader.resume();
  boost::asio::write(peer, boost::asio::buffer(next.data(), next.size()));
  io.run_for(30ms);
  BOOST_REQUIRE_EQUAL(received.size(), 4U);
  BOOST_CHECK(received.back() == next);
}

BOOST_AUTO_TEST_CASE(ExactBatchReadFacesPreserveOrderValidationAndCancellation)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  using Faces = ndn_service_framework::ServiceProvider::CollaborationReadFaces;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  environment.disconnectProviderPeerTransportForTest();
  auto& producer = environment.provider(0);
  auto& consumer = environment.provider(1);
  auto& face = environment.providerFace(1);
  Faces readers;
  std::vector<ndn::signal::ScopedConnection> links;
  std::map<ndn::Name, std::size_t> issued;
  for (std::size_t i = 0; i < readers.size(); ++i) {
    auto reader = std::make_shared<ndn::DummyClientFace>(
      face.getIoContext(), environment.keyChain(), ndn::DummyClientFace::Options(false, false));
    links.emplace_back(reader->onSendInterest.connect([&, i] (const ndn::Interest& interest) {
      issued.emplace(interest.getName(), i);
    }));
    readers[i] = reader;
  }
  auto invalid = readers;
  invalid.back() = invalid.front();
  BOOST_CHECK_THROW(consumer.setCollaborationReadFaces(invalid), std::invalid_argument);
  boost::asio::io_context other;
  invalid.back() = std::make_shared<ndn::DummyClientFace>(other, environment.keyChain());
  BOOST_CHECK_THROW(consumer.setCollaborationReadFaces(invalid), std::invalid_argument);
  invalid.back().reset();
  consumer.setCollaborationReadFaces(readers);
  BOOST_CHECK_THROW(consumer.setCollaborationReadFaces(readers), std::logic_error);

  CollaborationTransferMetrics auth;
  auth.memberAuthMode = CollaborationMemberAuthMode::DirectionMac;
  auth.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x5a);
  auth.prefetchWhole = true;
  std::vector<ndn::Name> names;
  std::vector<ndn::Buffer> expected;
  std::vector<std::pair<ndn::Name, ndn::Buffer>> batch;
  for (std::uint8_t i = 0; i < 37; ++i) {
    names.push_back(ndn::Name(producer.getName()).append("large-read").appendSegment(i));
    expected.push_back(ndn::Buffer{i});
    batch.emplace_back(names.back(), expected.back());
  }
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &auth));
  BOOST_REQUIRE_EQUAL(originals.size(), names.size());
  for (int pass = 0; pass < 3; ++pass) {
    issued.clear();
    auto check = auth;
    if (pass == 1)
      check.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x33);
    auto read = Oracle::fetchContent(consumer, names, producer.getName(), check,
                                     names.size() * ndn::MAX_NDN_PACKET_SIZE, names.size());
    environment.pumpUntil([&] { return issued.size() == names.size(); });
    if (pass == 2) {
      read.cancel();
      face.processEvents(ndn::time::milliseconds(-1));
      for (auto& reader : readers)
        BOOST_CHECK_EQUAL(reader->getNPendingInterests(), 0U);
    }
    for (std::size_t i = names.size(); i-- > 0;) {
      BOOST_REQUIRE_EQUAL(issued.at(names[i]), i % readers.size());
      static_cast<ndn::DummyClientFace&>(*readers[i % readers.size()]).receive(*originals[i]);
    }
    environment.pumpUntil([&] { return read.wait_for(0ms) == std::future_status::ready; });
    auto value = read.get();
    BOOST_REQUIRE_EQUAL(value.has_value(), pass == 0);
    if (value)
      BOOST_CHECK(value->contents == expected);
    face.processEvents(ndn::time::milliseconds(-1));
    for (auto& reader : readers)
      BOOST_CHECK_EQUAL(reader->getNPendingInterests(), 0U);
  }
}

BOOST_AUTO_TEST_CASE(WholeBatchTailLossProbeRecoversDroppedSiblingFast)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  environment.disconnectProviderPeerTransportForTest();
  auto& producer = environment.provider(0);
  auto& consumer = environment.provider(1);
  auto& face = environment.providerFace(1);

  CollaborationTransferMetrics auth;
  auth.memberAuthMode = CollaborationMemberAuthMode::DirectionMac;
  auth.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x42);
  auth.prefetchWhole = true;

  constexpr std::size_t BATCH = 12;
  std::vector<ndn::Name> names;
  std::vector<ndn::Buffer> expected;
  std::vector<std::pair<ndn::Name, ndn::Buffer>> batch;
  for (std::size_t i = 0; i < BATCH; ++i) {
    names.push_back(ndn::Name(producer.getName()).append("tlp-drop").appendSegment(i));
    expected.push_back(ndn::Buffer{static_cast<std::uint8_t>(i)});
    batch.emplace_back(names.back(), expected.back());
  }
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &auth));

  struct Counters
  {
    std::atomic<std::uint64_t> tailProbes{0};
    std::atomic<std::uint64_t> renewals{0};
  };
  auto counters = std::make_shared<Counters>();
  const CollaborationLocalWorkObserver observer{counters, nullptr,
    [] (const std::shared_ptr<void>& owner, std::string_view name, std::uint64_t count) {
      auto ptr = std::static_pointer_cast<Counters>(owner);
      if (name == "core.exact-data.tail-loss-probes") {
        ptr->tailProbes.fetch_add(count);
      }
      else if (name == "core.exact-data.readiness-renewals") {
        ptr->renewals.fetch_add(count);
      }
    }};

  std::array<std::size_t, BATCH> attempts{};
  ndn::signal::ScopedConnection onInterest = face.onSendInterest.connect(
    [&] (const ndn::Interest& interest) {
      for (std::size_t i = 0; i < BATCH; ++i) {
        if (interest.getName() == names[i]) {
          const auto seen = ++attempts[i];
          // Drop the first Interest for the last sibling; answer every other
          // Interest (and the TLP retry) immediately.
          if (i == BATCH - 1 && seen == 1) {
            return;
          }
          face.receive(*originals[i]);
          return;
        }
      }
    });

  const auto pendingBefore = face.getNPendingInterests();
  const auto started = std::chrono::steady_clock::now();
  auto read = Oracle::fetchContent(
    consumer, names, producer.getName(), auth,
    BATCH * ndn::MAX_NDN_PACKET_SIZE, BATCH, observer);
  environment.pumpUntil([&] { return read.wait_for(0ms) == std::future_status::ready; });
  const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - started).count();
  BOOST_REQUIRE(read.wait_for(0ms) == std::future_status::ready);
  const auto value = read.get();
  BOOST_REQUIRE(value);
  BOOST_CHECK(value->contents == expected);
  BOOST_CHECK_LT(elapsedMs, 150);
  BOOST_CHECK_GE(attempts[BATCH - 1], 2U);
  BOOST_CHECK_GE(counters->tailProbes.load(), 1U);
  BOOST_CHECK_GE(counters->renewals.load(), 1U);
  face.processEvents(ndn::time::milliseconds(-1));
  BOOST_CHECK_EQUAL(face.getNPendingInterests(), pendingBefore);
}

BOOST_AUTO_TEST_CASE(WholeBatchTailLossProbeDoesNotFireBeforeFirstArrival)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  environment.disconnectProviderPeerTransportForTest();
  auto& producer = environment.provider(0);
  auto& consumer = environment.provider(1);
  auto& face = environment.providerFace(1);

  CollaborationTransferMetrics auth;
  auth.memberAuthMode = CollaborationMemberAuthMode::DirectionMac;
  auth.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x43);
  auth.prefetchWhole = true;

  constexpr std::size_t BATCH = 12;
  std::vector<ndn::Name> names;
  std::vector<ndn::Buffer> expected;
  std::vector<std::pair<ndn::Name, ndn::Buffer>> batch;
  for (std::size_t i = 0; i < BATCH; ++i) {
    names.push_back(ndn::Name(producer.getName()).append("tlp-delayed").appendSegment(i));
    expected.push_back(ndn::Buffer{static_cast<std::uint8_t>(i)});
    batch.emplace_back(names.back(), expected.back());
  }
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &auth));

  auto tailProbes = std::make_shared<std::atomic<std::uint64_t>>(0);
  const CollaborationLocalWorkObserver observer{tailProbes, nullptr,
    [] (const std::shared_ptr<void>& owner, std::string_view name, std::uint64_t count) {
      if (name == "core.exact-data.tail-loss-probes") {
        std::static_pointer_cast<std::atomic<std::uint64_t>>(owner)->fetch_add(count);
      }
    }};

  std::atomic<std::size_t> totalInterests{0};
  ndn::signal::ScopedConnection onInterest = face.onSendInterest.connect(
    [&] (const ndn::Interest&) {
      totalInterests.fetch_add(1);
    });

  auto read = Oracle::fetchContent(
    consumer, names, producer.getName(), auth,
    BATCH * ndn::MAX_NDN_PACKET_SIZE, BATCH, observer);
  environment.pumpUntil([&] { return totalInterests.load() == BATCH; });
  const auto releaseAt = std::chrono::steady_clock::now() + 80ms;
  environment.pumpUntil([&] { return std::chrono::steady_clock::now() >= releaseAt; });
  BOOST_CHECK_EQUAL(totalInterests.load(), BATCH);
  for (std::size_t i = 0; i < BATCH; ++i) {
    face.receive(*originals[i]);
  }
  environment.pumpUntil([&] { return read.wait_for(0ms) == std::future_status::ready; });
  const auto value = read.get();
  BOOST_REQUIRE(value);
  BOOST_CHECK(value->contents == expected);
  BOOST_CHECK_EQUAL(tailProbes->load(), 0U);
  BOOST_CHECK_EQUAL(totalInterests.load(), BATCH);
}

BOOST_AUTO_TEST_CASE(WholeBatchTailLossProbeRecoversAfterSixReadinessRenewals)
{
  struct EnvGuard
  {
    const char* name;
    std::optional<std::string> previous;
    explicit EnvGuard(const char* key, const char* value) : name(key)
    {
      if (const char* old = std::getenv(key)) previous.emplace(old);
      ::setenv(key, value, 1);
    }
    ~EnvGuard()
    {
      if (previous) ::setenv(name, previous->c_str(), 1);
      else ::unsetenv(name);
    }
  } guard("NDNSF_DI_EXACT_INTEREST_LIFETIME_MS", "50");

  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  environment.disconnectProviderPeerTransportForTest();
  auto& producer = environment.provider(0);
  auto& consumer = environment.provider(1);
  auto& face = environment.providerFace(1);

  CollaborationTransferMetrics auth;
  auth.memberAuthMode = CollaborationMemberAuthMode::DirectionMac;
  auth.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x44);
  auth.prefetchWhole = true;

  constexpr std::size_t BATCH = 12;
  std::vector<ndn::Name> names;
  std::vector<ndn::Buffer> expected;
  std::vector<std::pair<ndn::Name, ndn::Buffer>> batch;
  for (std::size_t i = 0; i < BATCH; ++i) {
    names.push_back(ndn::Name(producer.getName()).append("tlp-after-6").appendSegment(i));
    expected.push_back(ndn::Buffer{static_cast<std::uint8_t>(i)});
    batch.emplace_back(names.back(), expected.back());
  }
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &auth));

  struct Counters
  {
    std::atomic<std::uint64_t> tailProbes{0};
    std::atomic<std::uint64_t> renewals{0};
  };
  auto counters = std::make_shared<Counters>();
  const CollaborationLocalWorkObserver observer{counters, nullptr,
    [] (const std::shared_ptr<void>& owner, std::string_view name, std::uint64_t count) {
      auto ptr = std::static_pointer_cast<Counters>(owner);
      if (name == "core.exact-data.tail-loss-probes") {
        ptr->tailProbes.fetch_add(count);
      }
      else if (name == "core.exact-data.readiness-renewals") {
        ptr->renewals.fetch_add(count);
      }
    }};

  std::array<std::size_t, BATCH> attempts{};
  std::atomic<bool> released{false};
  std::atomic<bool> droppedLastOnRelease{false};
  ndn::signal::ScopedConnection onInterest = face.onSendInterest.connect(
    [&] (const ndn::Interest& interest) {
      for (std::size_t i = 0; i < BATCH; ++i) {
        if (interest.getName() == names[i]) {
          ++attempts[i];
          if (!released.load()) {
            return;
          }
          if (i == BATCH - 1 && !droppedLastOnRelease.exchange(true)) {
            return;
          }
          face.receive(*originals[i]);
          return;
        }
      }
    });

  auto read = Oracle::fetchContent(
    consumer, names, producer.getName(), auth,
    BATCH * ndn::MAX_NDN_PACKET_SIZE, BATCH, observer);
  environment.pumpUntil([&] {
    return attempts[0] >= 6 || read.wait_for(0ms) == std::future_status::ready;
  });
  BOOST_REQUIRE_GE(attempts[0], 6U);
  released.store(true);
  const auto releaseAt = std::chrono::steady_clock::now();
  for (std::size_t i = 0; i < BATCH - 1; ++i) {
    face.receive(*originals[i]);
  }
  environment.pumpUntil([&] { return read.wait_for(0ms) == std::future_status::ready; });
  const auto afterReleaseMs = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - releaseAt).count();
  BOOST_REQUIRE(read.wait_for(0ms) == std::future_status::ready);
  const auto value = read.get();
  BOOST_REQUIRE(value);
  BOOST_CHECK(value->contents == expected);
  BOOST_CHECK_LT(afterReleaseMs, 200);
  BOOST_CHECK_GE(attempts[BATCH - 1], 7U);
  BOOST_CHECK_GE(counters->tailProbes.load(), 1U);
  BOOST_CHECK_GE(counters->renewals.load(), 1U);
}

BOOST_AUTO_TEST_CASE(ExactBatchNamesRemainOwnedAndOrdered)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  environment.disconnectProviderPeerTransportForTest();
  auto& producer = environment.provider(0);
  auto& consumer = environment.provider(1);
  auto& face = environment.providerFace(1);
  const auto base = ndn::Name(producer.getName()).append("exact-order");
  const auto high = ndn::Name(base).appendSegment(256);
  const auto low = ndn::Name(base).appendSegment(1);
  const auto middle = ndn::Name(base).appendSegment(2);
  const auto last = ndn::Name(base).appendSegment(257);
  CollaborationTransferMetrics auth;
  auth.memberAuthMode = CollaborationMemberAuthMode::DirectionMac;
  auth.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x5a);
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  BOOST_REQUIRE(Oracle::publishBatch(producer, {{high, ndn::Buffer{7}}, {low, ndn::Buffer{9}}},
                                     originals, &auth));
  BOOST_REQUIRE_EQUAL(originals.size(), 2U);
  BOOST_CHECK(originals[0]->getName() == high);
  BOOST_CHECK(originals[1]->getName() == low);

  std::vector<ndn::Name> issued;
  ndn::signal::ScopedConnection connection =
    face.onSendInterest.connect([&] (const ndn::Interest& interest) {
      if (base.isPrefixOf(interest.getName()))
        issued.push_back(interest.getName());
    });
  auto duplicate = Oracle::fetchContent(consumer, {high, low, high}, producer.getName(),
                                        auth, 4096);
  BOOST_REQUIRE(duplicate.wait_for(0ms) == std::future_status::ready);
  BOOST_CHECK(!duplicate.get());
  // Check both endpoints of overlapping runs, and repeats after the split
  // even when the last name is strictly below the first.
  for (const auto& names : std::vector<std::vector<ndn::Name>>{
         {low, high, high}, {low, high, low}, {low, ndn::Name(), high},
         {middle, high, low, middle}, {middle, high, low, high},
         {high, last, low, low}, {high, last, middle, low, middle},
         {high, last, ndn::Name(), low}}) {
    auto rejected = Oracle::fetchContent(consumer, names, producer.getName(), auth, 4096);
    BOOST_REQUIRE(rejected.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK(!rejected.get());
  }
  face.processEvents(ndn::time::milliseconds(-1));
  BOOST_CHECK(issued.empty());

  // The temporary name vector dies before the first reply unlocks the second Interest.
  auto fetch = Oracle::fetchContent(consumer, {high, low}, producer.getName(), auth, 4096);
  environment.pumpUntil([&] { return !issued.empty(); });
  BOOST_REQUIRE_EQUAL(issued.size(), 1U);
  BOOST_CHECK(issued.front() == high);
  face.receive(*originals.front());
  environment.pumpUntil([&] { return issued.size() >= 2; });
  BOOST_REQUIRE_EQUAL(issued.size(), 2U);
  BOOST_CHECK(issued.back() == low);
  face.receive(*originals.back());
  environment.pumpUntil([&] { return fetch.wait_for(0ms) == std::future_status::ready; });
  const auto result = fetch.get();
  BOOST_REQUIRE(result.has_value());
  BOOST_REQUIRE_EQUAL(result->contents.size(), 2U);
  BOOST_CHECK(result->contents[0] == ndn::Buffer{7});
  BOOST_CHECK(result->contents[1] == ndn::Buffer{9});

  // Disjoint and interleaved runs must both preserve the requested order.
  std::vector<std::shared_ptr<const ndn::Data>> extra;
  BOOST_REQUIRE(Oracle::publishBatch(producer, {{middle, ndn::Buffer{3}}, {last, ndn::Buffer{5}}},
                                     extra, &auth));
  BOOST_REQUIRE_EQUAL(extra.size(), 2U);
  const std::array names{low, middle, high, last};
  const std::array packets{originals[1], extra[0], originals[0], extra[1]};
  const std::array<std::uint8_t, 4> values{9, 3, 7, 5};
  for (const auto& order : {std::array{2, 3, 0, 1}, std::array{1, 3, 0, 2}}) {
    issued.clear();
    std::vector<ndn::Name> requested;
    std::vector<ndn::Buffer> expected;
    for (auto index : order) {
      requested.push_back(names[index]);
      expected.push_back(ndn::Buffer{values[index]});
    }
    auto read = Oracle::fetchContent(consumer, requested, producer.getName(), auth, 4096);
    for (std::size_t i = 0; i < order.size(); ++i) {
      environment.pumpUntil([&] { return issued.size() > i; });
      BOOST_REQUIRE_EQUAL(issued.size(), i + 1);
      BOOST_REQUIRE(issued.back() == requested[i]);
      face.receive(*packets[order[i]]);
    }
    environment.pumpUntil([&] { return read.wait_for(0ms) == std::future_status::ready; });
    const auto ordered = read.get();
    BOOST_REQUIRE(ordered.has_value());
    BOOST_CHECK(ordered->contents == expected);
  }

  // Drive the same Face from its owner while the reader assists verification.
  // A rejected packet cannot satisfy a later read with the correct key.
  for (const bool correctKey : {false, true}) {
    issued.clear();
    auto readAuth = auth;
    if (!correctKey)
      readAuth.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x3c);
    auto read = Oracle::fetchContent(consumer, {high}, producer.getName(), readAuth, 4096);
    auto waiter = std::async(std::launch::async, [&] {
      read.pollMemberDataUntil(std::chrono::steady_clock::now() + 1s);
    });
    environment.pumpUntil([&] { return !issued.empty(); });
    BOOST_REQUIRE(issued.size() == 1 && issued.front() == high);
    face.receive(*originals.front());
    environment.pumpUntil([&] { return waiter.wait_for(0ms) == std::future_status::ready; });
    waiter.get();
    BOOST_REQUIRE(read.wait_for(0ms) == std::future_status::ready);
    const auto checked = read.get();
    BOOST_REQUIRE_EQUAL(checked.has_value(), correctKey);
    if (correctKey) {
      BOOST_REQUIRE_EQUAL(checked->contents.size(), 1U);
      BOOST_CHECK(checked->contents.front() == ndn::Buffer{7});
    }
  }

  // Cancel a partially satisfied batch after the second Interest is renewed.
  // Synchronous late replies must find neither the original nor its replacement.
  issued.clear();
  auto partial = Oracle::fetchContent(consumer, {high, low}, producer.getName(), auth, 4096);
  environment.pumpUntil([&] { return !issued.empty(); });
  BOOST_REQUIRE(issued.front() == high);
  face.receive(*originals.front());
  environment.pumpUntil([&] { return std::count(issued.begin(), issued.end(), low) >= 2; });
  BOOST_REQUIRE_GE(std::count(issued.begin(), issued.end(), low), 2);
  partial.cancel();
  face.processEvents(ndn::time::milliseconds(-1));
  BOOST_REQUIRE(partial.wait_for(0ms) == std::future_status::ready);
  BOOST_CHECK(!partial.get());
  const auto before = face.getNPendingInterests();
  for (const auto& original : originals) {
    face.receive(*original);
    BOOST_CHECK_EQUAL(face.getNPendingInterests(), before);
  }
}

BOOST_AUTO_TEST_CASE(DirectionManifestDispatchRequiresLiveExactDemand)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  using Context = ndn_service_framework::test::ExactPublicationOracle;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& producer = environment.provider(0);
  ServiceProvider::CollaborationAssignment assignment;
  assignment.role = "manifest-authority";
  assignment.service = profile.serviceName;
  assignment.workDeadline = std::chrono::steady_clock::now() + 60s;
  assignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationContext context(
    producer, profile.userIdentity, ndn::Name("/request/burst"), RequestMessage(), assignment);
  const auto scope = [&] (const char* id) {
    return SegmentManifestScope{producer.getName(),
                                ndn::Name(producer.getName()).append("batch").append(id)};
  };
  const auto shortBatch = scope("short");
  const auto large = scope("large");
  const auto quiet = scope("quiet");
  std::vector<ndn::Name> sent;
  ndn::signal::ScopedConnection connection =
    environment.providerFace(0).onSendData.connect([&] (const ndn::Data& data) {
      sent.push_back(data.getName());
    });
  const auto remember = [&] (const ndn::Name& name) {
    Oracle::remember(producer, Oracle::pendingInterest(name));
  };
  const auto drain = [&] {
    const auto until = std::chrono::steady_clock::now() + 30ms;
    environment.pumpUntil([&] { return std::chrono::steady_clock::now() >= until; });
  };
  const auto publish = [&] (const SegmentManifestScope& object, uint32_t n) {
    return Context::publishManifest(context, object, n, {}, 0, n, nullptr, true);
  };
  const auto unrelated = scope("unrelated");
  Oracle::remember(producer, Oracle::pendingInterest(unrelated.objectPrefix, true));
  remember(shortBatch.sourceName(2));
  const std::array<uint8_t, 32> wrong{};
  const auto wrongName = quiet.sourceName(1).appendImplicitSha256Digest(wrong);
  remember(wrongName);
  remember(quiet.sourceName(3));
  Oracle::remember(producer, Oracle::pendingInterest(quiet.rootName(), false, true,
                                                    ndn::time::milliseconds(1)));
  drain();
  BOOST_REQUIRE(publish(quiet, 3));
  drain();
  BOOST_CHECK(sent.empty());
  BOOST_CHECK(Oracle::pendingExactContains(producer, wrongName, true));
  BOOST_CHECK(Oracle::pendingExactContains(producer, quiet.sourceName(3), true));
  BOOST_CHECK(Oracle::pendingExactContains(producer, shortBatch.sourceName(2), true));
  BOOST_CHECK(!Oracle::pendingExactContains(producer, quiet.rootName(), true));

  // One live request for the last member is enough. Preserve wire order.
  remember(shortBatch.sourceName(2));
  auto original = publish(shortBatch, 3);
  BOOST_REQUIRE(original);
  drain();
  BOOST_REQUIRE_EQUAL(sent.size(), 4U);
  BOOST_CHECK_EQUAL(sent.front(), shortBatch.rootName());
  for (uint32_t i = 0; i < 3; ++i)
    BOOST_CHECK_EQUAL(sent[1 + i], shortBatch.sourceName(i));
  BOOST_CHECK(!Oracle::pendingExactContains(producer, shortBatch.sourceName(2), true));
  BOOST_REQUIRE(Context::replayManifest(context, *original));
  drain();
  BOOST_CHECK_EQUAL(sent.size(), 4U);
  BOOST_REQUIRE(Oracle::replyFromIms(producer, Oracle::pendingInterest(shortBatch.sourceName(0))));
  drain();
  BOOST_REQUIRE_EQUAL(sent.size(), 5U);
  BOOST_CHECK_EQUAL(sent.back(), shortBatch.sourceName(0));

  // Sparse, out-of-order demand must not trigger an unbounded burst.
  remember(large.sourceName(6));
  remember(large.sourceName(1));
  BOOST_REQUIRE(publish(large, 8));
  drain();
  BOOST_REQUIRE_EQUAL(sent.size(), 7U);
  BOOST_CHECK_EQUAL(sent[5], large.sourceName(1));
  BOOST_CHECK_EQUAL(sent[6], large.sourceName(6));

  const auto prefix = scope("prefix");
  Oracle::remember(producer, Oracle::pendingInterest(prefix.objectPrefix, true));
  BOOST_REQUIRE(publish(prefix, 3));
  drain();
  BOOST_REQUIRE_EQUAL(sent.size(), 8U);
  BOOST_CHECK_EQUAL(sent.back(), prefix.rootName());
  const auto remaining = Oracle::pendingPrefixNames(producer);
  BOOST_REQUIRE_EQUAL(remaining.size(), 1U);
  BOOST_CHECK_EQUAL(remaining.front(), unrelated.objectPrefix);

  // A member-only tensor has no root slot. The granted window still bounds
  // speculative sends and a digest waiter is not a plain member request.
  CollaborationTransferMetrics metrics;
  metrics.memberAuthMode = CollaborationMemberAuthMode::DirectionMac;
  metrics.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x59);
  for (const auto window : {3U, 2U}) {
    const auto members = scope(window == 3 ? "members" : "narrow");
    std::vector<std::pair<ndn::Name, ndn::Buffer>> objects;
    for (uint32_t i = 0; i < 3; ++i)
      objects.emplace_back(members.sourceName(i), ndn::Buffer{1, 2, 3});
    std::vector<std::shared_ptr<const ndn::Data>> originals;
    const auto digestName = members.sourceName(0).appendImplicitSha256Digest(wrong);
    remember(digestName);
    remember(members.sourceName(2));
    sent.clear();
    BOOST_REQUIRE(Context::publishMembers(context, objects, metrics, window, originals));
    drain();
    BOOST_REQUIRE_EQUAL(originals.size(), 3U);
    BOOST_REQUIRE_EQUAL(sent.size(), window == 3 ? 3U : 1U);
    for (std::size_t i = 0; i < sent.size(); ++i)
      BOOST_CHECK_EQUAL(sent[i], originals[window == 3 ? i : 2]->getName());
    BOOST_CHECK(Oracle::pendingExactContains(producer, digestName, true));
    BOOST_CHECK(!Oracle::pendingExactContains(producer, members.sourceName(2), true));
    Context::retireMembers(context, originals);
  }
  BOOST_CHECK(Oracle::pendingExactConsistent(producer));
}

BOOST_AUTO_TEST_CASE(DirectionManifestFifoPreservesImplicitDigests)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  using Context = ndn_service_framework::test::ExactPublicationOracle;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& producer = environment.provider(0);
  ServiceProvider::CollaborationAssignment assignment;
  assignment.role = "manifest-authority";
  assignment.service = profile.serviceName;
  assignment.workDeadline = std::chrono::steady_clock::now() + 60s;
  assignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationContext context(
    producer, profile.userIdentity, ndn::Name("/request/pages"), RequestMessage(), assignment);
  CollaborationTransferMetrics metrics;
  metrics.memberAuthMode = CollaborationMemberAuthMode::DirectionMac;
  metrics.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x59);
  metrics.rootUsesMemberMac = true;
  const SegmentManifestScope scope{producer.getName(),
                                   ndn::Name(producer.getName()).append("pages")};
  const auto publish = [&] (uint32_t count) {
    return Context::publishManifest(context, scope, count, {}, 0, count, &metrics);
  };
  const auto lookup = [&] (const ndn::Name& name) {
    return Oracle::lookup(producer, Oracle::pendingInterest(name));
  };
  constexpr uint32_t count = SegmentManifestVerifier::SOURCE_PACKETS_PER_PAGE + 1;
  // Compare a paged, direction-authenticated batch against the serial public API.
  // The last partial batch also exercises the short-tail path.
  const SegmentManifestScope large{producer.getName(),
                                   ndn::Name(producer.getName()).append("large-pages")};
  std::vector<ndn::ConstBufferPtr> sources;
  for (uint32_t i = 0; i < count; ++i) {
    auto payload = std::make_shared<ndn::Buffer>(i + 1 == count ? 10 : 7100);
    payload->front() = static_cast<uint8_t>(i);
    sources.push_back(std::move(payload));
  }
  const auto serial = ManifestPublication::prepare(
    environment.keyChain(), ndn::security::SigningInfo(), large, {count, 1U << 20, count},
    sources, {}, ndn::time::milliseconds(60000), [&] (ndn::Data& packet) {
      ServiceProvider::signCollaborationDataWithMac(packet, *metrics.sessionMacKey,
                                                    metrics.memberAuthMode);
    });
  uint64_t budget = 0;
  for (const auto& packet : serial.packets())
    budget += packet.wireEncode().size();
  Oracle::remember(producer, Oracle::pendingInterest(large.rootName()));
  BOOST_CHECK_EXCEPTION(Context::publishManifestSources(context, large, sources, budget - 1,
                                                         metrics),
                        std::invalid_argument, [] (const auto& e) {
    return std::string(e.what()) == "segment-manifest-wire-budget";
  });
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 1U);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  BOOST_CHECK(!lookup(large.rootName()));
  BOOST_CHECK(!lookup(large.sourceName(0)));
  auto result = std::async(std::launch::async, [&] {
    return Context::publishManifestSources(context, large, sources, budget, metrics);
  });
  environment.pumpUntil([&] { return result.wait_for(0ms) == std::future_status::ready; });
  auto pages = result.get();
  BOOST_REQUIRE(pages);
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(producer), 0U);
  for (const auto& expected : serial.packets()) {
    const auto original = lookup(expected.getName());
    BOOST_REQUIRE(original);
    BOOST_CHECK(original->wireEncode() == expected.wireEncode());
  }
  Context::retireManifest(context, *pages);
  BOOST_CHECK(!lookup(large.rootName()));

  // A certificate-signed root still commits exactly the public KeyChain
  // DigestSha256 wire for every member and page, including the short tail.
  const auto checkSignedBatch = [&](const char* label, uint32_t size) {
    sources.resize(size);
    const SegmentManifestScope shared{producer.getName(),
                                      ndn::Name(producer.getName()).append(label)};
    const auto reference = ManifestPublication::prepare(
      environment.keyChain(), ndn::security::signingByIdentity(producer.getName()),
      shared, {size, 2U << 20, size},
      sources, {}, ndn::time::milliseconds(60000));
    CollaborationTransferMetrics signedMetrics;
    auto publishing = std::async(std::launch::async, [&] {
      return Context::publishManifestSources(context, shared, sources, 2U << 20, signedMetrics);
    });
    environment.pumpUntil([&] { return publishing.wait_for(0ms) == std::future_status::ready; });
    auto signedBatch = publishing.get();
    BOOST_REQUIRE(signedBatch);
    BOOST_CHECK_EQUAL(signedMetrics.manifestCertificateSignatures, 1U);
    for (const auto& expected : reference.packets()) {
      if (expected.getName() == shared.rootName())
        continue;
      const auto original = lookup(expected.getName());
      BOOST_REQUIRE(original);
      BOOST_CHECK(original->wireEncode() == expected.wireEncode());
    }
    Context::retireManifest(context, *signedBatch);
  };
  checkSignedBatch("shared-pages", count);
  checkSignedBatch("shared-three", 3);

  ndn::Data first(scope.sourceName(0));
  first.setFinalBlock(ndn::name::Component::fromSegment(count - 1));
  first.setFreshnessPeriod(ndn::time::milliseconds(60000)).setContent(ndn::Buffer{1, 2});
  ServiceProvider::signCollaborationDataWithMac(first, *metrics.sessionMacKey,
                                                metrics.memberAuthMode);
  std::vector<ndn::Block> sent;
  ndn::signal::ScopedConnection connection =
    environment.providerFace(0).onSendData.connect([&] (const ndn::Data& data) {
      if (data.getName() == first.getName())
        sent.push_back(data.wireEncode());
    });
  Oracle::remember(producer, Oracle::pendingInterest(first.getFullName()));
  auto receipt = publish(count);
  BOOST_REQUIRE(receipt);
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(producer), 0U);
  BOOST_REQUIRE_EQUAL(Oracle::unindexedCount(producer), count + 3);
  for (const auto& name : {scope.rootName(), scope.pageName(1), scope.pageName(0),
                           scope.sourceName(count - 1), scope.sourceName(1), first.getName()}) {
    const auto packet = lookup(name);
    BOOST_REQUIRE(packet);
    BOOST_CHECK(packet->getName() == name);
    const auto retried = lookup(packet->getFullName());
    BOOST_REQUIRE(retried);
    BOOST_CHECK(retried->wireEncode() == packet->wireEncode());
  }
  // A pipelined consumer can ask for the next root before acknowledging this one.
  const SegmentManifestScope next{producer.getName(),
                                  ndn::Name(producer.getName()).appendSegment(1), {}, true};
  BOOST_CHECK(!lookup(next.rootName()));
  Oracle::remember(producer, Oracle::pendingInterest(next.rootName()));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(producer), 1U);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), count + 3);
  Context::retireManifest(context, *receipt);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 1U);
  BOOST_CHECK(!lookup(first.getFullName()));
  environment.pumpUntil([&] { return !sent.empty(); });
  BOOST_REQUIRE_EQUAL(sent.size(), 1U);
  BOOST_CHECK(sent.front() == first.wireEncode());

  receipt = publish(count);
  BOOST_REQUIRE(receipt);
  const auto other = lookup(scope.sourceName(1));
  BOOST_REQUIRE(other);
  auto wrong = first.getName();
  wrong.append(other->getFullName().get(-1));
  BOOST_CHECK(!lookup(wrong));
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), count + 3);
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 1U);
  BOOST_REQUIRE(lookup(first.getFullName()));
  BOOST_CHECK_THROW(publish(2), std::invalid_argument);
  Context::retireManifest(context, *receipt);
  BOOST_CHECK(!lookup(first.getName()));

  receipt = Context::publishManifest(context, next, 2, {}, 0, 2, &metrics);
  BOOST_REQUIRE(receipt);
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 0U);
  BOOST_REQUIRE(lookup(next.rootName()));
  Context::retireManifest(context, *receipt);
  BOOST_CHECK(!lookup(next.rootName()));

  receipt = publish(2);
  BOOST_REQUIRE(receipt);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 3U);
  BOOST_REQUIRE(Oracle::lookup(producer, Oracle::pendingInterest(scope.objectPrefix, true)));
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  Context::retireManifest(context, *receipt);
  BOOST_CHECK(!lookup(scope.rootName()));

  // The pages and root also consume slots. 254 sources need 257 entries.
  receipt = publish(254);
  BOOST_REQUIRE(receipt);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  BOOST_REQUIRE(lookup(scope.sourceName(253)));
  Context::retireManifest(context, *receipt);
  BOOST_CHECK(!lookup(scope.sourceName(253)));
}

BOOST_AUTO_TEST_CASE(DirectionMembersDeferOnlyUnusedFullNames)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  using ContextOracle = ndn_service_framework::test::ExactPublicationOracle;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& producer = environment.provider(0);
  ServiceProvider::CollaborationAssignment assignment;
  assignment.role = "ep-member";
  assignment.service = profile.serviceName;
  assignment.workDeadline = std::chrono::steady_clock::now() + 60s;
  assignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationContext context(
    producer, profile.userIdentity, ndn::Name("/request/defer"), RequestMessage(), assignment);
  const auto base = ndn::Name(producer.getName()).append("defer");
  const auto first = ndn::Name(base).appendSegment(0);
  const auto second = ndn::Name(base).appendSegment(1);
  const std::vector<std::pair<ndn::Name, ndn::Buffer>> batch{
    {first, ndn::Buffer(512)}, {second, ndn::Buffer(512)}};
  CollaborationTransferMetrics metrics;
  metrics.memberAuthMode = CollaborationMemberAuthMode::DirectionMac;
  metrics.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x5a);
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  std::vector<ndn::Block> sent;
  ndn::signal::ScopedConnection connection =
    environment.providerFace(0).onSendData.connect([&] (const ndn::Data& data) {
      if (base.isPrefixOf(data.getName()))
        sent.emplace_back(data.wireEncode());
    });
  Oracle::remember(producer, Oracle::pendingInterest(first));
  Oracle::remember(producer, Oracle::pendingInterest(second));
  BOOST_CHECK(!Oracle::publishBatch(producer, {batch[0], batch[1], batch[0]},
                                    originals, &metrics));
  BOOST_CHECK(!Oracle::publishBatch(producer, {batch[0], batch[1], batch[1]},
                                    originals, &metrics));
  BOOST_CHECK(originals.empty());
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 2U);
  BOOST_CHECK(Oracle::pendingExactContains(producer, first, true));
  BOOST_CHECK(Oracle::pendingExactContains(producer, second, true));
  // Failure on a later member must not expose a signed earlier member.
  BOOST_CHECK(!Oracle::publishBatch(producer,
    {batch.front(), {second, ndn::Buffer(ndn::MAX_NDN_PACKET_SIZE)}}, originals, &metrics));
  BOOST_CHECK(originals.empty());
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 2U);
  environment.providerFace(0).processEvents(ndn::time::milliseconds(-1));
  BOOST_CHECK(sent.empty());
  BOOST_CHECK_THROW(Oracle::publishBatch(producer, batch, originals, &metrics, 1024),
                    std::length_error);
  BOOST_CHECK(originals.empty());
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 2U);
  BOOST_CHECK(!Oracle::contains(producer, first));
  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &metrics));
  BOOST_REQUIRE_EQUAL(originals.size(), 2U);
  BOOST_REQUIRE_EQUAL(Oracle::unindexedCount(producer), 2U);
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 0U);
  for (std::size_t i = 0; i < batch.size(); ++i) {
    ndn::Data expected(batch[i].first);
    expected.setFreshnessPeriod(ndn::time::milliseconds(60000));
    expected.setContent(batch[i].second);
    ServiceProvider::signCollaborationDataWithMac(expected, *metrics.sessionMacKey,
                                                   metrics.memberAuthMode);
    BOOST_CHECK(originals[i]->wireEncode() == expected.wireEncode());
  }
  // Acknowledge before the Face runs. Both queued replies must survive.
  ContextOracle::retireMembers(context, originals);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  BOOST_CHECK(!Oracle::contains(producer, first));
  BOOST_CHECK(!Oracle::contains(producer, second));
  environment.pumpUntil([&] { return sent.size() >= 2; });
  BOOST_REQUIRE_EQUAL(sent.size(), 2U);
  BOOST_CHECK(sent[0] == originals[0]->wireEncode());
  BOOST_CHECK(sent[1] == originals[1]->wireEncode());

  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &metrics));
  BOOST_REQUIRE_EQUAL(Oracle::unindexedCount(producer), 2U);
  const auto full = ndn::Data(sent[1]).getFullName();
  BOOST_REQUIRE(Oracle::replyFromIms(producer, Oracle::pendingInterest(full)));
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  environment.pumpUntil([&] { return sent.size() >= 3; });
  BOOST_REQUIRE_EQUAL(sent.size(), 3U);
  BOOST_CHECK(sent[2] == sent[1]);
  ContextOracle::retireMembers(context, originals);

  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &metrics));
  ContextOracle::retireMembers(context, {originals.front()});
  BOOST_CHECK(!Oracle::contains(producer, first));
  BOOST_CHECK(Oracle::contains(producer, full));
  ContextOracle::retireMembers(context, {originals.back()});
  BOOST_CHECK(!Oracle::contains(producer, full));

  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &metrics));
  std::vector<std::shared_ptr<const ndn::Data>> rejected;
  BOOST_CHECK_THROW(Oracle::publish(producer, second, ndn::Buffer{3}, rejected, &metrics),
                    std::invalid_argument);
  BOOST_CHECK(rejected.empty());
  BOOST_CHECK(Oracle::contains(producer, full));
  ContextOracle::retireMembers(context, originals);

  // In the stream, a new Interest frequently beats the preceding acknowledgement.
  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &metrics));
  const auto next = ndn::Name(base).appendSegment(2);
  BOOST_CHECK(!Oracle::replyFromIms(producer, Oracle::pendingInterest(next)));
  Oracle::remember(producer, Oracle::pendingInterest(next));
  Oracle::remember(producer, Oracle::pendingInterest(first));
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 1U);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 2U);
  ContextOracle::retireMembers(context, originals);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  BOOST_CHECK(Oracle::pendingExactContains(producer, next, true));
  BOOST_CHECK(Oracle::satisfy(producer, next));
  environment.pumpUntil([&] { return sent.size() >= 4; });
  BOOST_REQUIRE_EQUAL(sent.size(), 4U);
  BOOST_CHECK(sent.back() == sent.front());

  // A full-name waiter that predates publication still requires exact cleanup.
  Oracle::remember(producer, Oracle::pendingInterest(full));
  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &metrics));
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  ContextOracle::retireMembers(context, originals);
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 0U);
  BOOST_CHECK(!Oracle::contains(producer, full));

  // A prefix of a deferred packet must hit the same conflict path as in IMS.
  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &metrics));
  BOOST_CHECK_THROW(Oracle::publish(producer, base, ndn::Buffer{3}, rejected, &metrics),
                    std::invalid_argument);
  BOOST_CHECK(rejected.empty());
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  ContextOracle::retireMembers(context, originals);

  // The conflict is not at the front of the ordered batch. Reversing an
  // otherwise identical batch must enforce the same immutable-name check.
  for (bool reverse : {false, true}) {
    originals.clear();
    BOOST_REQUIRE(Oracle::publishBatch(producer, {batch[1]}, originals, &metrics));
    auto conflict = batch;
    conflict.back().second.front() ^= 1;
    if (reverse)
      std::reverse(conflict.begin(), conflict.end());
    BOOST_CHECK_THROW(Oracle::publishBatch(producer, conflict, rejected, &metrics),
                      std::invalid_argument);
    BOOST_CHECK(rejected.empty());
    BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
    BOOST_CHECK(!Oracle::contains(producer, first));
    ContextOracle::retireMembers(context, originals);
  }

  // A late Face handler must not borrow the input after the publisher returns.
  // Use distinct, out-of-order members to catch a slot or payload mix-up.
  originals.clear();
  std::vector<ndn::Block> expectedWire;
  {
    std::vector<std::pair<ndn::Name, ndn::Buffer>> members;
    for (auto index : {7, 0, 6, 1, 5, 2, 4, 3}) {
      auto name = ndn::Name(base).append("owned").appendSegment(index);
      ndn::Buffer content(8192 - index);
      content.front() = static_cast<std::uint8_t>(index);
      ndn::Data expected(name);
      expected.setFreshnessPeriod(ndn::time::milliseconds(60000));
      expected.setContent(content);
      ServiceProvider::signCollaborationDataWithMac(expected, *metrics.sessionMacKey,
                                                     metrics.memberAuthMode);
      expectedWire.push_back(expected.wireEncode());
      members.emplace_back(std::move(name), std::move(content));
    }
    BOOST_REQUIRE(Oracle::publishBatch(producer, members, originals, &metrics));
  }
  environment.providerFace(0).processEvents(ndn::time::milliseconds(-1));
  BOOST_REQUIRE_EQUAL(originals.size(), expectedWire.size());
  for (std::size_t i = 0; i < originals.size(); ++i) {
    BOOST_REQUIRE(originals[i]);
    BOOST_CHECK(originals[i]->wireEncode() == expectedWire[i]);
  }
  ContextOracle::retireMembers(context, originals);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);

  // Adjacent publications overlap until the peer confirms the preceding layer.
  for (bool inOrder : {true, false}) {
    originals.clear();
    std::vector<std::shared_ptr<const ndn::Data>> later;
    BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &metrics));
    BOOST_REQUIRE_EQUAL(originals.size(), 2U);
    const std::vector<std::pair<ndn::Name, ndn::Buffer>> following{{next, ndn::Buffer(512)}};
    BOOST_CHECK_THROW(Oracle::publishBatch(producer, following, later, &metrics, 1),
                      std::length_error);
    BOOST_CHECK(later.empty());
    BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 2U);
    BOOST_REQUIRE(Oracle::publishBatch(producer, following, later, &metrics));
    BOOST_REQUIRE_EQUAL(later.size(), 1U);
    BOOST_REQUIRE_EQUAL(Oracle::unindexedCount(producer), 3U);
    if (inOrder) {
      const auto previous = sent.size();
      BOOST_REQUIRE(Oracle::replyFromIms(producer, Oracle::pendingInterest(next)));
      BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 3U);
      ContextOracle::retireMembers(context, originals);
      BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 1U);
      BOOST_CHECK(!Oracle::replyFromIms(producer, Oracle::pendingInterest(first)));
      Oracle::remember(producer, Oracle::pendingInterest(next));
      environment.pumpUntil([&] { return sent.size() >= previous + 2; });
      BOOST_REQUIRE_EQUAL(sent.size(), previous + 2);
      BOOST_CHECK(sent[previous] == later.front()->wireEncode());
      BOOST_CHECK(sent.back() == later.front()->wireEncode());
      BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 1U);
      ContextOracle::retireMembers(context, later);
    }
    else {
      ContextOracle::retireMembers(context, later);
      BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
      BOOST_CHECK(Oracle::contains(producer, first));
      BOOST_CHECK(Oracle::contains(producer, second));
      BOOST_CHECK(!Oracle::contains(producer, next));
      ContextOracle::retireMembers(context, originals);
    }
    BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  }

  // The bound applies to all deferred packets together. Crossing it must
  // preserve both the previous packets and the newly admitted one.
  std::vector<std::pair<ndn::Name, ndn::Buffer>> many;
  for (std::size_t i = 10; i < 264; ++i)
    many.emplace_back(ndn::Name(base).appendSegment(i), ndn::Buffer(1));
  std::vector<std::shared_ptr<const ndn::Data>> large, overflow;
  BOOST_REQUIRE(Oracle::publishBatch(producer, many, large, &metrics));
  BOOST_REQUIRE_EQUAL(large.size(), 254U);
  originals.clear();
  BOOST_REQUIRE(Oracle::publishBatch(producer, batch, originals, &metrics));
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 256U);
  BOOST_REQUIRE(Oracle::publishBatch(producer, {{next, ndn::Buffer(1)}}, overflow, &metrics));
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  BOOST_CHECK(Oracle::contains(producer, large.front()->getFullName()));
  BOOST_CHECK(Oracle::contains(producer, full));
  BOOST_CHECK(Oracle::contains(producer, next));

  // Returning to small batches after overflow must restore deferred retirement.
  const auto last = ndn::Name(base).appendSegment(3);
  std::vector<std::shared_ptr<const ndn::Data>> successor;
  BOOST_REQUIRE(Oracle::publish(producer, last, ndn::Buffer{4}, successor, &metrics));
  BOOST_REQUIRE_EQUAL(Oracle::unindexedCount(producer), 1U);
  ContextOracle::retireMembers(context, large);
  ContextOracle::retireMembers(context, originals);
  ContextOracle::retireMembers(context, overflow);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 1U);
  BOOST_CHECK(!Oracle::replyFromIms(producer, Oracle::pendingInterest(next)));
  BOOST_CHECK(Oracle::replyFromIms(producer, Oracle::pendingInterest(last)));
  ContextOracle::retireMembers(context, successor);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
  BOOST_CHECK(!Oracle::contains(producer, last));

  // A queued reply from the preceding retirement can still reach the Face.
  const auto expectOriginal =
    [&] (const ndn::Name& name, const std::shared_ptr<const ndn::Data>& expected) {
      const auto before = sent.size();
      BOOST_REQUIRE(Oracle::replyFromIms(producer, Oracle::pendingInterest(name)));
      const auto& wire = expected->wireEncode();
      const auto delivered = [&] {
        const auto start = sent.begin() + static_cast<std::ptrdiff_t>(before);
        return std::find(start, sent.end(), wire) != sent.end();
      };
      environment.pumpUntil(delivered);
      BOOST_CHECK(delivered());
    };

  // The same segment number under another prefix must never satisfy a lookup.
  const auto older = ndn::Name(base).append("old").appendSegment(7);
  const auto newer = ndn::Name(base).append("new").appendSegment(7);
  const auto wrongPrefix = ndn::Name(base).append("bad").appendSegment(7);
  std::vector<std::shared_ptr<const ndn::Data>> olderBatch, newerBatch;
  BOOST_REQUIRE(Oracle::publish(producer, older, ndn::Buffer{1}, olderBatch, &metrics));
  BOOST_REQUIRE(Oracle::publish(producer, newer, ndn::Buffer{2}, newerBatch, &metrics));
  BOOST_REQUIRE_EQUAL(olderBatch.size(), 1U);
  BOOST_REQUIRE_EQUAL(newerBatch.size(), 1U);
  BOOST_REQUIRE_EQUAL(Oracle::unindexedCount(producer), 2U);
  expectOriginal(older, olderBatch.front());
  BOOST_CHECK(!Oracle::replyFromIms(producer, Oracle::pendingInterest(wrongPrefix)));
  expectOriginal(newer, newerBatch.front());
  ContextOracle::retireMembers(context, olderBatch);
  BOOST_REQUIRE_EQUAL(Oracle::unindexedCount(producer), 1U);
  BOOST_CHECK(!Oracle::replyFromIms(producer, Oracle::pendingInterest(older)));
  expectOriginal(newer, newerBatch.front());
  ContextOracle::retireMembers(context, newerBatch);
  BOOST_REQUIRE_EQUAL(Oracle::unindexedCount(producer), 0U);

  const auto sparse301 = ndn::Name(base).appendSegment(301);
  const auto sparse303 = ndn::Name(base).appendSegment(303);
  const auto sparse304 = ndn::Name(base).appendSegment(304);
  const auto sparse305 = ndn::Name(base).appendSegment(305);
  const auto sparse307 = ndn::Name(base).appendSegment(307);
  const auto explicitName = ndn::Name(base).append("explicit");
  std::vector<std::shared_ptr<const ndn::Data>> outOfOrder;
  BOOST_REQUIRE(Oracle::publishBatch(producer,
    {{sparse305, ndn::Buffer{5}}, {sparse301, ndn::Buffer{1}},
     {explicitName, ndn::Buffer{9}}, {sparse303, ndn::Buffer{3}},
     {sparse307, ndn::Buffer{7}}}, outOfOrder, &metrics));
  BOOST_REQUIRE_EQUAL(outOfOrder.size(), 5U);
  BOOST_REQUIRE_EQUAL(Oracle::unindexedCount(producer), 5U);
  // The tail-relative hint indexes the wrong segment for 303 and 304.
  expectOriginal(sparse303, outOfOrder[3]);
  expectOriginal(sparse301, outOfOrder[1]);
  BOOST_CHECK(!Oracle::replyFromIms(producer, Oracle::pendingInterest(sparse304)));
  expectOriginal(explicitName, outOfOrder[2]);
  ContextOracle::retireMembers(context, {outOfOrder.back()});
  outOfOrder.pop_back();
  BOOST_REQUIRE_EQUAL(Oracle::unindexedCount(producer), 0U);
  expectOriginal(sparse303, outOfOrder[3]);
  ContextOracle::retireMembers(context, outOfOrder);
  BOOST_CHECK_EQUAL(Oracle::unindexedCount(producer), 0U);
}

BOOST_AUTO_TEST_CASE(RetireMemberDropsOnlyAcknowledgedPacketAndExactWaiters)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  using ContextOracle = ndn_service_framework::test::ExactPublicationOracle;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& producer = environment.provider(0);
  ServiceProvider::CollaborationAssignment assignment;
  assignment.role = "ep-member";
  assignment.service = profile.serviceName;
  assignment.workDeadline = std::chrono::steady_clock::now() + 60s;
  assignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationContext context(
    producer, profile.userIdentity, ndn::Name("/request/ep-member"), RequestMessage(), assignment);
  const auto base = ndn::Name(producer.getName()).append("ep-member");
  const auto previous = ndn::Name(base).append("peer1").appendNumber(1);
  const auto next = ndn::Name(base).append("peer1").appendNumber(2);
  const auto other = ndn::Name(base).append("peer2").appendNumber(1);
  const auto live = ndn::Name(base).append("other-request");
  CollaborationTransferMetrics metrics;
  metrics.memberAuthMode = CollaborationTransferMetrics::MemberAuthMode::SessionMac;
  metrics.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0x5a);
  std::vector<std::shared_ptr<const ndn::Data>> originals, unrelated;
  BOOST_REQUIRE(Oracle::publish(producer, previous, ndn::Buffer{1}, originals, &metrics));
  BOOST_REQUIRE(Oracle::publish(producer, live, ndn::Buffer{2}, unrelated, &metrics));
  BOOST_REQUIRE_EQUAL(originals.size(), 1U);
  const auto fullName = originals.front()->getFullName();

  // An evicted original can have outstanding renewals before its acknowledgement.
  BOOST_REQUIRE_EQUAL(producer.evictImsPrefixForTest(previous), 1U);
  Oracle::remember(producer, Oracle::pendingInterest(next));
  Oracle::remember(producer, Oracle::pendingInterest(previous));
  Oracle::remember(producer, Oracle::pendingInterest(previous, false, false));
  Oracle::remember(producer, Oracle::pendingInterest(other));
  Oracle::remember(producer, Oracle::pendingInterest(fullName));
  Oracle::remember(producer, Oracle::pendingInterest(base, true));
  BOOST_REQUIRE_EQUAL(Oracle::pendingExactSize(producer), 5U);
  ContextOracle::retireMembers(context, originals);
  BOOST_CHECK(!Oracle::pendingExactContains(producer, previous, true));
  BOOST_CHECK(!Oracle::pendingExactContains(producer, previous, false));
  BOOST_CHECK(!Oracle::pendingExactContains(producer, fullName, true));
  BOOST_CHECK(Oracle::pendingExactConsistent(producer));
  const auto names = Oracle::pendingExactNames(producer);
  BOOST_REQUIRE_EQUAL(names.size(), 2U);
  BOOST_CHECK(names.front() == next);
  BOOST_CHECK(names.back() == other);
  BOOST_CHECK_EQUAL(Oracle::pendingPrefixSize(producer), 1U);
  BOOST_CHECK(Oracle::contains(producer, live));
  ContextOracle::retireMembers(context, unrelated);
  BOOST_CHECK(!Oracle::contains(producer, live));
  BOOST_CHECK(Oracle::satisfy(producer, next));
  BOOST_CHECK_EQUAL(Oracle::pendingPrefixSize(producer), 0U);
  BOOST_CHECK_EQUAL(Oracle::pendingExactSize(producer), 1U);
  BOOST_CHECK(Oracle::pendingExactContains(producer, other, true));
  BOOST_CHECK(Oracle::pendingExactConsistent(producer));
}

BOOST_AUTO_TEST_CASE(ExactPublicationKeepsAuthenticationAndExpiresFinalMembers)
{
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  using Context = ndn_service_framework::test::ExactPublicationOracle;
  using Mode = CollaborationMemberAuthMode;
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& producer = environment.provider(0);
  const auto base = ndn::Name(producer.getName()).append("mode-conflict");
  const ndn::Buffer bytes{1, 2, 3};
  const auto key = std::make_shared<const std::vector<std::uint8_t>>(32, 0x5a);
  CollaborationTransferMetrics auth;
  auth.sessionMacKey = key;
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  std::vector<std::shared_ptr<const ndn::Data>> retry;
  BOOST_REQUIRE(Oracle::publish(producer, base, bytes, originals));
  const auto signedName = originals.at(0)->getFullName();
  for (const auto mode : {Mode::SessionMac, Mode::DirectionMac}) {
    auth.memberAuthMode = mode;
    auth.sessionMacKey = key;
    BOOST_CHECK_THROW(Oracle::publish(producer, base, bytes, retry, &auth), std::invalid_argument);
    const auto name = ndn::Name(base).appendSegment(mode == Mode::SessionMac ? 1 : 2);
    BOOST_REQUIRE(Oracle::publish(producer, name, bytes, originals, &auth));
    BOOST_CHECK_THROW(Oracle::publish(producer, name, bytes, retry), std::invalid_argument);
    auth.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0xa5);
    BOOST_CHECK_THROW(Oracle::publish(producer, name, bytes, retry, &auth), std::invalid_argument);
    auth.sessionMacKey = key;
    BOOST_REQUIRE(Oracle::publish(producer, name, bytes, retry, &auth));
    BOOST_CHECK(retry.at(0)->wireEncode() == originals.at(0)->wireEncode());
  }
  ServiceProvider::CollaborationAssignment assignment;
  assignment.role = "ep-member";
  assignment.service = profile.serviceName;
  assignment.workDeadline = std::chrono::steady_clock::now() + 60s;
  assignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationContext context(
    producer, profile.userIdentity, ndn::Name("/request/final"), RequestMessage(), assignment);
  const auto last = ndn::Name(base).append("final");
  BOOST_REQUIRE(Context::publish(context, last, bytes, &auth, originals, 50));
  const auto finalName = originals.at(0)->getFullName();
  Context::retireMembers(context, originals, true);
  BOOST_CHECK(Oracle::contains(producer, finalName));
  environment.pumpUntil([&] { return !Oracle::contains(producer, finalName); });
  BOOST_CHECK(!Oracle::contains(producer, finalName));
  BOOST_CHECK(Oracle::contains(producer, signedName));
}

BOOST_AUTO_TEST_CASE(MacMemberReplayRequiresOriginalKey)
{
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(
    ndn_service_framework::test::BootstrapProfile{});
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& producer = environment.provider(0);
  const auto name = ndn::Name(producer.getName()).append("ep-member-replay");
  const auto key = std::make_shared<const std::vector<std::uint8_t>>(32, 0x5a);
  CollaborationTransferMetrics metrics;
  metrics.memberAuthMode = CollaborationTransferMetrics::MemberAuthMode::SessionMac;
  metrics.sessionMacKey = key;
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  using Oracle = ndn_service_framework::test::TensorOriginalOracle;
  BOOST_REQUIRE(Oracle::publish(producer, name, ndn::Buffer{1, 2, 3}, originals, &metrics));
  BOOST_REQUIRE_EQUAL(originals.size(), 1U);
  const auto fullName = originals[0]->getFullName();
  BOOST_REQUIRE_EQUAL(producer.evictImsPrefixForTest(name), 1U);
  BOOST_CHECK_THROW(Oracle::replay(producer, originals, nullptr), std::invalid_argument);
  metrics.sessionMacKey = std::make_shared<const std::vector<std::uint8_t>>(32, 0xa5);
  BOOST_CHECK_THROW(Oracle::replay(producer, originals, &metrics), std::invalid_argument);
  BOOST_CHECK(!Oracle::contains(producer, fullName));
  metrics.sessionMacKey = key;
  BOOST_CHECK(Oracle::replay(producer, originals, &metrics));
  BOOST_CHECK(Oracle::contains(producer, fullName));
}

BOOST_AUTO_TEST_CASE(CancellingParkedManifestMembersCompletesOnce)
{
  runTransfer("manifest-authenticated-cancel", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(ManifestMembersReleaseTheSharedApplicationWorker)
{
  runTransfer("manifest-authenticated", true, 0, 1, false, ReadyExecutor::APPLICATION);
}

BOOST_AUTO_TEST_CASE(ManifestMembersReleaseTheCoreFetchWorker)
{
  runTransfer("manifest-authenticated", true, 0, 1, false, ReadyExecutor::CORE_FETCH);
  runTransfer("manifest-authenticated-cancel", true, 0, 1, false, ReadyExecutor::CORE_FETCH);
}

BOOST_AUTO_TEST_CASE(ManifestMembersReleaseTheCoreHandlerWorker)
{
  runTransfer("manifest-authenticated", true, 0, 1, false, ReadyExecutor::CORE_HANDLER);
  runTransfer("manifest-authenticated-cancel", true, 0, 1, false, ReadyExecutor::CORE_HANDLER);
}

BOOST_AUTO_TEST_CASE(FileBackedTensorRereadsTheSameAuthenticatedPackets) { runTransfer("disk"); }

BOOST_AUTO_TEST_CASE(FileBackedExactPublicationFitsWanTileBudget)
{
  if (std::getenv("NDNSF_DI_WAN_EXACT_STRESS") == nullptr) return;
  runTransfer("large-disk-publication");
}

BOOST_AUTO_TEST_CASE(FileBackedExactPublicationFitsWanTileBudgetWith7600ByteSegments)
{
  if (std::getenv("NDNSF_DI_WAN_EXACT_STRESS") == nullptr) return;
  runTransfer("large-disk-publication-7600");
}
BOOST_AUTO_TEST_CASE(RepeatedExactPrefetchThreadAndCpuProbe)
{
  // Selected only by the explicit qualification profile: a missing opt-in is a named failure.
  if (std::getenv("NDNSF_DI_PREFETCH_REUSE_PROBE") == nullptr) {
    BOOST_FAIL("PREFETCH_REUSE_PROBE_INPUT_MISSING: set NDNSF_DI_PREFETCH_REUSE_PROBE");
  }
  runTransfer("inline-single", true, 129);
}
BOOST_AUTO_TEST_CASE(RepeatedPooledExactPrefetchThreadAndCpuProbe)
{
  // Selected only by the explicit qualification profile: a missing opt-in is a named failure.
  if (std::getenv("NDNSF_DI_PREFETCH_REUSE_PROBE") == nullptr) {
    BOOST_FAIL("PREFETCH_REUSE_PROBE_INPUT_MISSING: set NDNSF_DI_PREFETCH_REUSE_PROBE");
  }
  runTransfer("inline-single", true, 129, 1);
}
BOOST_AUTO_TEST_CASE(PooledInputsRegisterBothReadsBeforeProducerReply)
{
  runTransfer("inline-pool-multi", true, 0, 2);
}
BOOST_AUTO_TEST_CASE(PooledActiveAndQueuedCancellationRejectsFurtherPosts)
{
  runTransfer("inline-pool-cancel", true, 0, 2);
}
BOOST_AUTO_TEST_CASE(PooledFetchPreservesValidationException)
{
  runTransfer("inline-pool-validation", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(PooledDrainWaitsForTaskExitAfterResultReady)
{
  runTransfer("inline-pool-drain", true, 0, 1);
}

BOOST_AUTO_TEST_CASE(PooledDrainCancelsQueuedReadyWorkWithoutRunningIt)
{
  runTransfer("inline-pool-cancel-queued", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(PooledDestructionWaitsForTaskExitAfterResultReady)
{
  runTransfer("inline-pool-destroy", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(PooledCoordinatorAbandonmentCancelsAndDrains)
{
  runTransfer("cancel", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(PooledFinalizePrefetchAbandonmentCancelsAndDrains)
{
  runTransfer("cancel", true, 0, 1, true);
}
BOOST_AUTO_TEST_CASE(ExactTensorRetryReusesOriginalSignedPacketsAndRejectsConflicts) { runTransfer("reuse"); }
BOOST_AUTO_TEST_CASE(SharedTpPartialCompletesOnceWithALateMember)
{
  runTransfer("shared-tp-late", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(SharedTpPartialTimesOutWithAMissingMember)
{
  runTransfer("shared-tp-late-timeout", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(SharedTpPartialCanCancelWithALateMember)
{
  runTransfer("shared-tp-late-cancel", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(SharedTpPartialWaitsForRootAfterSatisfyingPendingInterests)
{
  runTransfer("shared-tp-pending", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(SharedTpPartialAdmitsParkedBatchOnRootWorker)
{
  runTransfer("shared-tp-ready", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(SharedTpPartialRequestsEverySegmentBeforeRoot)
{
  runTransfer("shared-tp-window", true);
}
BOOST_AUTO_TEST_CASE(GroupMacCoversManifestExactInlineAndFeedbackData)
{
  for (const auto* mode : {"shared-tp-window", "shared-tp-partial", "prefetch",
                           "inline-members", "feedback-semantic"}) {
    BOOST_TEST_CONTEXT(mode) {
      const bool inlineRoot = std::string_view(mode) == "inline-members";
      runTransfer(mode, true, 0, inlineRoot ? 1 : 0, false,
                  inlineRoot ? ReadyExecutor::CORE_FETCH : ReadyExecutor::DEFAULT, true);
    }
  }
}

BOOST_AUTO_TEST_CASE(GroupMacSharedTpPartialNeedsNoRootForSealedMembers)
{
  runTransfer("shared-tp-exact", true, 0, 0, false, ReadyExecutor::DEFAULT, true);
}

BOOST_AUTO_TEST_CASE(SharedTpPartialReachesTwoProvidersAsOneOriginal)
{
  runTransfer("shared-tp-partial", false);
}
BOOST_AUTO_TEST_CASE(CancellingOneSharedTpPartialReaderKeepsTheOriginalAvailable)
{
  runTransfer("shared-tp-cancel", false);
}
BOOST_AUTO_TEST_CASE(TensorOriginalQuotaRejectsBeforePacketsAndLeavesEndpointReusable) { runTransfer("quota"); }
BOOST_AUTO_TEST_CASE(InlineManifestDeliversSingleSegmentWithoutSegmentInterest)
{
  runTransfer("inline-single", true, 0, 1);
}
BOOST_AUTO_TEST_CASE(CompressibleTensorUsesRawSegmentsAndPreservesOriginalSignedPackets)
{
  runTransfer("inline-compressed");
}

BOOST_AUTO_TEST_CASE(AuthenticatedPackedPayloadRejectsOversizedExpansion)
{
  runTransfer("packed-bounds");
}

BOOST_AUTO_TEST_CASE(RawTensorManifestIsBoundByProducerSignature)
{
  runTransfer("inline-compressed-binding");
}

BOOST_AUTO_TEST_CASE(PackedExpansionCannotExceedSignedOperationBudget)
{
  runTransfer("packed-operation-bounds");
}

BOOST_AUTO_TEST_CASE(PackedExpansionCannotExceedSignedInflightBudget)
{
  runTransfer("packed-inflight-bounds", false);
}

BOOST_AUTO_TEST_CASE(PackingCannotBypassProducerRawOperationBudgetAndEndpointRecovers)
{
  runTransfer("inline-packed-publish-bounds");
}

BOOST_AUTO_TEST_CASE(PackingCannotBypassProducerRawInflightBudgetAndEndpointRecovers)
{
  runTransfer("inline-packed-publish-inflight", false);
}

BOOST_AUTO_TEST_CASE(OpaquePayloadWithPackedMagicRetainsRawManifestSemantics)
{
  runTransfer("inline-packed-opaque");
}

BOOST_AUTO_TEST_CASE(PackedTensorCodecPreservesBitsAndRawCompatibility)
{
  std::vector<std::uint8_t> floatBits{
    0, 0, 0, 0, 0, 0, 0, 0x80, 1, 0, 0xc0, 0x7f, 0, 0, 0x80, 0x7f};
  const std::vector<NamedTensor> tensors{
    {"mask", TensorElementType::Bool, {1, 8192}, std::vector<std::uint8_t>(8192, 0)},
    {"hidden", TensorElementType::Float32, {1, 4}, floatBits}};
  const auto raw = encodeTensorBundle(tensors);
  BOOST_CHECK(!tryPackTensorBundleForTransport(raw).has_value());
  const auto alternative = std::make_optional(makeLegacyPackedTensorBundle(raw));
  BOOST_REQUIRE(alternative.has_value());
  const auto& packed = *alternative;
  BOOST_REQUIRE_LE(packed.size() + 256, raw.size());
  BOOST_CHECK(!isEncodedTensorBundle(packed));
  BOOST_CHECK(unpackTensorBundleFromTransport(packed) == raw);
  BOOST_CHECK(!tryPackTensorBundleForTransport(packed).has_value());
  const auto decoded = decodeTensorBundle(unpackTensorBundleFromTransport(packed));
  BOOST_REQUIRE_EQUAL(decoded.size(), tensors.size());
  for (std::size_t index = 0; index < tensors.size(); ++index) {
    BOOST_CHECK_EQUAL(decoded[index].name, tensors[index].name);
    BOOST_CHECK(decoded[index].elementType == tensors[index].elementType);
    BOOST_CHECK(decoded[index].shape == tensors[index].shape);
    BOOST_CHECK(decoded[index].payload == tensors[index].payload);
  }
  const auto small = encodeTensorBundle({
    {"input_ids", TensorElementType::Int64, {1, 1}, std::vector<std::uint8_t>(8, 0)}});
  BOOST_CHECK(!tryPackTensorBundleForTransport(small).has_value());
  const auto smallCompressible = encodeTensorBundle({
    {"feedback", TensorElementType::UInt8, {512}, std::vector<std::uint8_t>(512, 0)}});
  BOOST_REQUIRE_LT(smallCompressible.size(), 1024U);
  BOOST_CHECK(!tryPackTensorBundleForTransport(smallCompressible).has_value());
  const auto smallPacked = std::make_optional(makeLegacyPackedTensorBundle(smallCompressible));
  BOOST_REQUIRE(smallPacked.has_value());
  BOOST_CHECK(unpackTensorBundleFromTransport(*smallPacked) == smallCompressible);
  std::mt19937 random(216);
  std::vector<std::uint8_t> randomBytes(8192);
  for (auto& byte : randomBytes) byte = static_cast<std::uint8_t>(random());
  const auto incompressible = encodeTensorBundle({
    {"hidden", TensorElementType::UInt8, {8192}, randomBytes}});
  BOOST_CHECK(!tryPackTensorBundleForTransport(incompressible).has_value());
  BOOST_CHECK(unpackTensorBundleFromTransport(incompressible) == incompressible);
  const std::vector<std::uint8_t> opaque(2048, 0x42);
  BOOST_CHECK(!tryPackTensorBundleForTransport(opaque).has_value());
  BOOST_CHECK(unpackTensorBundleFromTransport(opaque) == opaque);

  GenerationEpochLineageV1 lineage;
  lineage.requestId = "request-packed";
  lineage.attemptEpoch = 1;
  lineage.planDigest = "sha256:" + std::string(64, '1');
  lineage.generationId = "generation-packed";
  lineage.streamEpoch = 1;
  lineage.inferenceEpoch = 2;
  lineage.logicalPrefixDigest = "sha256:" + std::string(64, '2');
  lineage.logicalPrefixTokenCount = 5;
  lineage.positionDigest = "sha256:" + std::string(64, '3');
  lineage.producerRole = "/Stage/0";
  lineage.consumerRole = "/Stage/1";
  lineage.operationIndex = 9;
  const auto original = makeEncodedTensorBundle("activation", tensors);
  auto withLineage = attachGenerationEpochLineage(original, lineage);
  const auto originalWire = withLineage.payload;
  BOOST_CHECK(!tryPackTensorBundleForTransport(originalWire).has_value());
  const auto packedLineage = std::make_optional(makeLegacyPackedTensorBundle(originalWire));
  BOOST_REQUIRE(packedLineage.has_value());
  withLineage.payload = unpackTensorBundleFromTransport(*packedLineage);
  BOOST_CHECK(withLineage.payload == originalWire);
  const auto restoredLineage = extractGenerationEpochLineage(withLineage);
  BOOST_REQUIRE(restoredLineage.has_value());
  BOOST_CHECK(*restoredLineage == lineage);
}

BOOST_AUTO_TEST_CASE(PackedTensorCodecRejectsCorruptionExpansionAndNestedFrames)
{
  const auto raw = encodeTensorBundle({
    {"mask", TensorElementType::Bool, {8192}, std::vector<std::uint8_t>(8192, 0)}});
  const auto alternative = std::make_optional(makeLegacyPackedTensorBundle(raw));
  BOOST_REQUIRE(alternative.has_value());
  const auto& packed = *alternative;
  BOOST_REQUIRE_LT(packed.size(), raw.size());
  BOOST_CHECK_THROW(unpackTensorBundleFromTransport(packed, raw.size() - 1),
                    std::invalid_argument);
  for (const auto size : {std::size_t(8), std::size_t(15), packed.size() - 1}) {
    const std::vector<std::uint8_t> truncated(packed.begin(), packed.begin() + size);
    BOOST_CHECK_THROW(unpackTensorBundleFromTransport(truncated), std::invalid_argument);
  }
  auto damaged = packed;
  damaged.back() ^= 1;
  BOOST_CHECK_THROW(unpackTensorBundleFromTransport(damaged), std::invalid_argument);
  auto trailing = packed;
  trailing.push_back(0);
  BOOST_CHECK_THROW(unpackTensorBundleFromTransport(trailing), std::invalid_argument);
  auto wrongSize = packed;
  wrongSize[8] ^= 1;
  BOOST_CHECK_THROW(unpackTensorBundleFromTransport(wrongSize), std::invalid_argument);
  auto oversized = packed;
  oversized[15] = 0x80;
  BOOST_CHECK_THROW(unpackTensorBundleFromTransport(oversized), std::invalid_argument);
  auto empty = packed;
  std::fill(empty.begin() + 8, empty.begin() + 16, 0);
  BOOST_CHECK_THROW(unpackTensorBundleFromTransport(empty), std::invalid_argument);
  // Independent zlib stream expands to NDITBZ01 and four zero bytes. It is
  // valid deflate but cannot be accepted as the required original NDITB001.
  const std::vector<std::uint8_t> nested{
    'N', 'D', 'I', 'T', 'B', 'Z', '0', '1', 12, 0, 0, 0, 0, 0, 0, 0,
    120, 1, 243, 115, 241, 12, 113, 138, 50, 48, 100, 0, 2, 0, 19, 9, 2, 45};
  BOOST_CHECK_THROW(unpackTensorBundleFromTransport(nested), std::invalid_argument);
}
BOOST_AUTO_TEST_CASE(InlineManifestRetainsRemainingSegmentPrefetch) { runTransfer("inline-prefetch"); }
BOOST_AUTO_TEST_CASE(PublishedSegmentBatchesBoundUnansweredInterests)
{
  runTransfer("inline-window");
}
BOOST_AUTO_TEST_CASE(PublishedSegmentWindowCancellationStopsLaterBatches)
{
  runTransfer("inline-window-cancel");
}
BOOST_AUTO_TEST_CASE(PublishedSegmentWindowRefillsBeforeSlowReply)
{
  runTransfer("inline-window-refill");
}
BOOST_AUTO_TEST_CASE(PublishedSegmentWindowGrowsBeyondInitialSixteen)
{
  runTransfer("inline-window-growth");
}
BOOST_AUTO_TEST_CASE(PublishedSegmentWindowRespondsToValidatedCongestionMarks)
{
  runTransfer("inline-window-mark");
}
BOOST_AUTO_TEST_CASE(PublishedSegmentWindowRecoversDroppedData)
{
  runTransfer("inline-window-loss");
}
BOOST_AUTO_TEST_CASE(InlineManifestRejectsMismatchedFraming) { runTransfer("inline-fallback"); }
BOOST_AUTO_TEST_CASE(InlineManifestFallsBackOnActualSignedPacketBound) { runTransfer("inline-oversize"); }
BOOST_AUTO_TEST_CASE(InlineManifestFallbackDoesNotOccupyReadyWorker)
{
  runTransfer("inline-oversize", true, 0, 1, false, ReadyExecutor::CORE_FETCH);
}
BOOST_AUTO_TEST_CASE(InlineManifestWithEmbeddedFirstMemberReleasesReadyWorker)
{
  runTransfer("inline-members", true, 0, 1, false, ReadyExecutor::CORE_FETCH);
}
BOOST_AUTO_TEST_CASE(DeferredInlineRootIsArmedOnReadyExecutor)
{
  runTransfer("inline-deferred", true, 0, 1, false, ReadyExecutor::CORE_FETCH);
}
BOOST_AUTO_TEST_CASE(CancelledDeferredInlineRootNeverStartsTheQueuedRead)
{
  runTransfer("inline-deferred-cancel", true, 0, 1, false, ReadyExecutor::CORE_FETCH);
}
BOOST_AUTO_TEST_CASE(DeferredInlineRootConstructionKeepsFirstReadBarrierSynchronous)
{
  runTransfer("inline-deferred-barrier", true, 0, 1, false, ReadyExecutor::CORE_FETCH);
}
BOOST_AUTO_TEST_CASE(InlineManifestRollsAcrossByteBoundedBatchesOnOneReadyWorker)
{
  runTransfer("inline-multi-window", true, 0, 1, false, ReadyExecutor::CORE_FETCH);
  runTransfer("inline-multi-window-cancel", true, 0, 1, false, ReadyExecutor::CORE_FETCH);
}
BOOST_AUTO_TEST_CASE(CancellingInlineManifestFallbackCompletesOnce)
{
  runTransfer("inline-oversize-cancel", true, 0, 1, false, ReadyExecutor::APPLICATION);
}
BOOST_AUTO_TEST_CASE(InlineManifestCancellationStopsRemainingPrefetch) { runTransfer("inline-cancel"); }
BOOST_AUTO_TEST_CASE(InlineManifestRejectsResignedEmbeddedCiphertextChange) { runTransfer("inline-corrupt"); }
BOOST_AUTO_TEST_CASE(InlineManifestFramingRejectsTruncationAndBounds)
{
  const std::vector<std::uint8_t> manifest{1, 2, 3}, segment{4, 5, 6};
  auto wire = encodeTensorManifestWithFirstSegment(manifest, segment, 64);
  auto decoded = decodeTensorManifestWithFirstSegment(wire, 64);
  BOOST_CHECK(decoded.first == manifest);
  BOOST_CHECK(decoded.second == segment);
  BOOST_CHECK_THROW(encodeTensorManifestWithFirstSegment(manifest, segment, 21), std::invalid_argument);
  for (std::size_t count = 8; count < wire.size(); ++count) {
    const std::vector<std::uint8_t> truncated(wire.begin(), wire.begin() + count);
    BOOST_CHECK_THROW(decodeTensorManifestWithFirstSegment(truncated, 64), std::invalid_argument);
  }
  wire.push_back(0);
  BOOST_CHECK_THROW(decodeTensorManifestWithFirstSegment(wire, 64), std::invalid_argument);
  BOOST_CHECK_THROW(decodeTensorManifestWithFirstSegment(wire, 8), std::invalid_argument);
}
BOOST_AUTO_TEST_CASE(AllThirteenSegmentsAreRequestedBeforeManifest) { runTransfer("prefetch"); }
BOOST_AUTO_TEST_CASE(ReadinessRenewalsSendOneDataPerObject) { runTransfer("prefetch-renewals"); }
BOOST_AUTO_TEST_CASE(ManifestCanArriveAfterOrdinaryFetchBudget)
{
  runTransfer("manifest-late", false);
}
BOOST_AUTO_TEST_CASE(MissingManifestReachesHardDeadline)
{
  runTransfer("manifest-timeout", false);
}
BOOST_AUTO_TEST_CASE(MissingSegmentRetainsNoProgressDeadline)
{
  runTransfer("segment-timeout", false);
}
BOOST_AUTO_TEST_CASE(WrongPrefetchCountFallsBackToAuthenticatedManifest) { runTransfer("prefetch-count"); }
BOOST_AUTO_TEST_CASE(AdvisoryByteVariationReusesAuthenticatedPrefetch) { runTransfer("prefetch-bytes"); }
BOOST_AUTO_TEST_CASE(AdvisoryChunkVariationReusesAuthenticatedPrefetch) { runTransfer("prefetch-chunk"); }
BOOST_AUTO_TEST_CASE(PrefetchRespectsActualInflightBudget) { runTransfer("prefetch-budget"); }
BOOST_AUTO_TEST_CASE(CancellationStopsWholePrefetch) { runTransfer("prefetch-cancel"); }
BOOST_AUTO_TEST_CASE(ValidatedDecodeSizingPrefetchesBeforeNextManifest)
{ runTransfer("inline-observed"); }
BOOST_AUTO_TEST_CASE(ObservedDecodeSizingAllowsSameCountByteVariation)
{ runTransfer("inline-observed-bytes"); }
BOOST_AUTO_TEST_CASE(ObservedDecodeSizingFallsBackForNewSegmentCount)
{ runTransfer("inline-observed-count"); }
BOOST_AUTO_TEST_CASE(ObservedDecodeSizingCancelsExtraReadWhenObjectShrinks)
{ runTransfer("inline-observed-shrink"); }
BOOST_AUTO_TEST_CASE(PrefillDoesNotSeedObservedDecodeSizing)
{ runTransfer("inline-observed-prefill"); }
BOOST_AUTO_TEST_CASE(SkippedDecodeEpochDoesNotReuseObservedSizing)
{ runTransfer("inline-observed-skip"); }
BOOST_AUTO_TEST_CASE(DifferentMicrobatchDoesNotReuseObservedSizing)
{ runTransfer("inline-observed-batch"); }
BOOST_AUTO_TEST_CASE(CorruptedDecodeDoesNotSeedObservedSizing)
{ runTransfer("inline-observed-corrupt"); }
BOOST_AUTO_TEST_CASE(CancellationClearsObservedSizingAndStopsPrefetch)
{ runTransfer("inline-observed-cancel"); }
BOOST_AUTO_TEST_CASE(LegacyRepresentationStillReconstructs) { runTransfer("legacy"); }
BOOST_AUTO_TEST_CASE(RejectsChangedProducerSignature) { runTransfer("signature"); }
BOOST_AUTO_TEST_CASE(RejectsChangedCiphertextCommitment) { runTransfer("ciphertext"); }
BOOST_AUTO_TEST_CASE(RejectsChangedAuthenticatedContext) { runTransfer("context"); }
BOOST_AUTO_TEST_CASE(RejectsBoundsBeforeFetchingSegments) { runTransfer("bounds", false); }
BOOST_AUTO_TEST_CASE(RejectsBoundsWithoutExpandingSpeculativeFetch) { runTransfer("bounds"); }

BOOST_AUTO_TEST_CASE(RejectsInnerHmacWithValidOuterManifest) { runTransfer("hmac"); }
BOOST_AUTO_TEST_CASE(RejectsSegmentIndexWithValidOuterManifest) { runTransfer("index"); }
BOOST_AUTO_TEST_CASE(LegacyFieldsAreCheckedBeforeRestoration) { runTransfer("legacy-binding"); }
BOOST_AUTO_TEST_CASE(PromptCancellationStopsExactManifestFetch) { runTransfer("cancel"); }

BOOST_AUTO_TEST_CASE(CrossRoleFeedbackUsesActualC04ManifestAndSegmentInterests) { runTransfer("feedback"); }
BOOST_AUTO_TEST_CASE(NextEpochFeedbackUsesSignedStrideAndActualC04Interests)
{
  runTransfer("feedback-next");
  runTransfer("feedback-semantic");
}
BOOST_AUTO_TEST_CASE(CollectiveReferencesRejectInvalidOwnerKindKeyAndStrideBeforeIo) { runTransfer("admission"); }

BOOST_AUTO_TEST_CASE(SynchronousAuthorityChecksBorrowTheLiveDispatchFence)
{
  ndn_service_framework::test::BootstrapProfile profile;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  ServiceProvider::CollaborationAssignment assignment;
  assignment.role = "fixed-assignment";
  assignment.service = profile.serviceName;
  assignment.workDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  const auto owner = std::make_shared<bool>(true);
  long ownersDuringCheck = 0;
  int calls = 0;
  assignment.workCurrent = [owner, &ownersDuringCheck, &calls] {
    ownersDuringCheck = owner.use_count();
    if (++calls == 3)
      throw std::runtime_error("authority unavailable");
    return *owner;
  };
  ServiceProvider::CollaborationContext context(environment.provider(0), profile.userIdentity,
    ndn::Name("/request/live-fence"), RequestMessage(), std::move(assignment));
  const auto owners = owner.use_count();
  BOOST_REQUIRE(context.hasCurrentWorkAuthority());
  BOOST_CHECK_EQUAL(ownersDuringCheck, owners);
  *owner = false;
  BOOST_CHECK(!context.hasCurrentWorkAuthority());
  *owner = true;
  BOOST_CHECK(!context.hasCurrentWorkAuthority());
  BOOST_CHECK(context.hasCurrentWorkAuthority());
  BOOST_REQUIRE(context.revokeCurrentWorkAuthority());
  BOOST_CHECK(!context.hasCurrentWorkAuthority());
  BOOST_CHECK_EQUAL(calls, 4);
}

BOOST_AUTO_TEST_CASE(CurrentLargeFetchRejectsMissingExpiredOrCancelledFenceBeforeIo)
{
  ndn_service_framework::test::BootstrapProfile profile;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  auto& provider = environment.provider(0);
  PublishedContentName sourceIdentity;
  sourceIdentity.label = "fixed-assignment";
  const auto source = sourceIdentity.contentPrefix(profile.userIdentity, std::string(64, '1'))
    .append("PROTECTED").append(makeNamingDigestComponent(std::string(64, '2'))).append("DATA");
  BOOST_REQUIRE(ProtectedBlobManifest::inferDataProducer(source) == profile.userIdentity);
  std::size_t interests = 0;
  std::map<ndn::Name, ndn::Interest> issuedSourceInterests;
  ndn::signal::ScopedConnection connection = environment.providerFace(0).onSendInterest.connect(
    [&](const ndn::Interest& interest) {
      if (source.isPrefixOf(interest.getName())) {
        ++interests;
        issuedSourceInterests.insert_or_assign(interest.getName(), interest);
      }
    });
  ServiceProvider::CollaborationAssignment assignment;
  assignment.role = "fixed-assignment";
  assignment.service = profile.serviceName;
  const ndn::Name requestId("/request/fixed-assignment-fence");
  const auto future = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  ServiceProvider::CollaborationContext missing(
    provider, profile.userIdentity, requestId, RequestMessage(), assignment);
  BOOST_CHECK(!missing.hasCurrentWorkAuthority());
  BOOST_CHECK(!missing.fetchEncryptedLargeDataCurrent(source, future));
  assignment.workDeadline = future;
  assignment.workCurrent = [] { return false; };
  ServiceProvider::CollaborationContext cancelled(
    provider, profile.userIdentity, requestId, RequestMessage(), assignment);
  BOOST_CHECK(!cancelled.fetchEncryptedLargeDataCurrent(source, future));
  assignment.workCurrent = [] { return true; };
  assignment.workDeadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
  ServiceProvider::CollaborationContext expired(
    provider, profile.userIdentity, requestId, RequestMessage(), assignment);
  BOOST_CHECK(!expired.hasCurrentWorkAuthority());
  BOOST_CHECK(!expired.fetchEncryptedLargeDataCurrent(source, future));
  assignment.workDeadline = future;
  ServiceProvider::CollaborationContext callerExpired(
    provider, profile.userIdentity, requestId, RequestMessage(), assignment);
  BOOST_CHECK(!callerExpired.fetchEncryptedLargeDataCurrent(
    source, std::chrono::steady_clock::now() - std::chrono::milliseconds(1)));
  bool drained = false;
  boost::asio::post(environment.providerFace(0).getIoContext(), [&] { drained = true; });
  environment.pumpUntil([&] { return drained; });
  BOOST_REQUIRE(drained);
  BOOST_CHECK_EQUAL(interests, 0U);

  // A non-publisher collaboration role receives the same streamed Request,
  // but has no User-facing stream lifecycle. Its current dispatch still may
  // fetch a fixed source; the missing source below bounds the network probe.
  StreamRequestOptions options;
  options.generationId.fill(1);
  options.streamEpoch = 1;
  options.eventKeyCommitment.fill(2);
  options.deadlineEpochMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()) + 60000;
  RequestMessage streamedRequest;
  streamedRequest.setStreamRequestOptions(options);
  assignment.workDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
  ServiceProvider::CollaborationContext nonPublisher(
    provider, profile.userIdentity, requestId, streamedRequest, assignment);
  auto fetch = std::async(std::launch::async, [&] {
    return nonPublisher.fetchEncryptedLargeDataCurrent(source, assignment.workDeadline);
  });
  environment.pumpUntil([&] {
    return fetch.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
  });
  BOOST_CHECK(!fetch.get());
  BOOST_CHECK_GT(interests, 0U);

  const auto lateRevoked = std::make_shared<std::atomic<bool>>(false);
  const auto faceThread = std::this_thread::get_id();
  assignment.workCurrent = [lateRevoked, faceThread] {
    // Admit the worker and revoke at the queued Face read's authority check.
    if (std::this_thread::get_id() == faceThread)
      lateRevoked->store(true);
    return !lateRevoked->load();
  };
  assignment.workDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  ServiceProvider::CollaborationContext lateStart(
    provider, profile.userIdentity, requestId, streamedRequest, assignment);
  const auto beforeLate = interests;
  auto lateFetch = std::async(std::launch::async, [&] {
    return lateStart.fetchEncryptedLargeDataCurrent(source, assignment.workDeadline);
  });
  environment.pumpUntil([&] {
    return lateFetch.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
  });
  BOOST_CHECK(!lateFetch.get());
  BOOST_REQUIRE(lateRevoked->load());
  BOOST_CHECK_EQUAL(interests, beforeLate);
  probeCancelledSourcePending(environment.providerFace(0), environment.keyChain(),
                              profile.userIdentity, issuedSourceInterests);

  // Shared Faces also carry SVS/bootstrap reads. Keep an independent read
  // pending to prove source cancellation neither counts nor cancels it.
  const auto unrelatedName = ndn::Name(requestId).append("unrelated-background");
  bool unrelatedIssued = false;
  bool unrelatedReceived = false;
  ndn::signal::ScopedConnection observeUnrelated =
    environment.providerFace(0).onSendInterest.connect([&](const ndn::Interest& interest) {
      if (interest.getName() == unrelatedName) unrelatedIssued = true;
    });
  ndn::Interest unrelatedInterest(unrelatedName);
  unrelatedInterest.setInterestLifetime(ndn::time::seconds(5));
  auto unrelated = environment.providerFace(0).expressInterest(
    unrelatedInterest,
    [&](const ndn::Interest&, const ndn::Data&) { unrelatedReceived = true; },
    [](const ndn::Interest&, const ndn::lp::Nack&) {},
    [](const ndn::Interest&) {});
  environment.pumpUntil([&] { return unrelatedIssued; });
  BOOST_REQUIRE(unrelatedIssued);

  const auto current = std::make_shared<std::atomic<bool>>(true);
  assignment.workCurrent = [current] { return current->load(); };
  assignment.workDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
  ServiceProvider::CollaborationContext startedCancel(
    provider, profile.userIdentity, requestId, streamedRequest, assignment);
  ndn::signal::ScopedConnection cancelAfterStart = environment.providerFace(0).onSendInterest.connect(
    [current, source](const ndn::Interest& interest) {
      if (source.isPrefixOf(interest.getName())) current->store(false);
    });
  const auto beforeCancel = interests;
  auto cancelledFetch = std::async(std::launch::async, [&] {
    return startedCancel.fetchEncryptedLargeDataCurrent(source, assignment.workDeadline);
  });
  environment.pumpUntil([&] {
    return cancelledFetch.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
  });
  BOOST_CHECK(!cancelledFetch.get());
  BOOST_CHECK_GT(interests, beforeCancel);
  BOOST_CHECK(!current->load());
  probeCancelledSourcePending(environment.providerFace(0), environment.keyChain(),
                              profile.userIdentity, issuedSourceInterests);
  ndn::Data unrelatedData(unrelatedName);
  environment.keyChain().sign(unrelatedData,
    ndn::security::signingByIdentity(profile.userIdentity));
  environment.providerFace(0).receive(unrelatedData);
  BOOST_CHECK(unrelatedReceived);
  unrelated.cancel();
}

BOOST_AUTO_TEST_SUITE_END()

namespace {

class ObservingUnixTransport final : public ndn::UnixTransport
{
public:
  using WireHook = std::function<void(const ndn::Block&)>;
  using LocalResponder = std::function<std::optional<ndn::Block>(const ndn::Block&)>;

  ObservingUnixTransport(const std::string& unixSocket,
                         WireHook onSend,
                         WireHook onReceive)
    : ndn::UnixTransport(unixSocket)
    , m_onSend(std::move(onSend))
    , m_onReceive(std::move(onReceive))
  {
  }

  void
  setLocalResponder(LocalResponder responder)
  {
    m_localResponder = std::move(responder);
  }

  void
  connect(boost::asio::io_context& ioCtx, ReceiveCallback receiveCallback) override
  {
    m_localIo = &ioCtx;
    m_localReceiveCb = receiveCallback;
    ndn::UnixTransport::connect(
      ioCtx,
      [this, cb = std::move(receiveCallback)](const ndn::Block& wire) {
        if (m_onReceive) {
          m_onReceive(wire);
        }
        cb(wire);
      });
  }

  void
  send(const ndn::Block& wire) override
  {
    if (m_localResponder) {
      if (auto reply = m_localResponder(wire)) {
        if (m_localIo != nullptr && m_localReceiveCb) {
          boost::asio::post(
            *m_localIo,
            [cb = m_localReceiveCb, block = std::move(*reply)]() mutable {
              cb(block);
            });
        }
        return;
      }
    }
    if (m_onSend) {
      m_onSend(wire);
    }
    ndn::UnixTransport::send(wire);
  }

private:
  WireHook m_onSend;
  WireHook m_onReceive;
  LocalResponder m_localResponder;
  boost::asio::io_context* m_localIo = nullptr;
  ReceiveCallback m_localReceiveCb;
};

// A direct peer transport for the two collaboration roles: the two ends of an
// AF_UNIX socketpair carry the same NDN wire packets that would otherwise go
// through NFD.  Messages are length-prefixed on the stream.
class DirectUnixTransport final : public ndn::Transport
{
public:
  using WireHook = std::function<void(const ndn::Block&)>;
  using LocalResponder = std::function<std::optional<ndn::Block>(const ndn::Block&)>;

  DirectUnixTransport(int fd, WireHook onSend, WireHook onReceive)
    : m_fd(fd)
    , m_onSend(std::move(onSend))
    , m_onReceive(std::move(onReceive))
  {
  }

  ~DirectUnixTransport() override
  {
    close();
  }

  void
  setLocalResponder(LocalResponder responder)
  {
    m_localResponder = std::move(responder);
  }

  void
  connect(boost::asio::io_context& ioCtx, ReceiveCallback receiveCallback) override
  {
    m_ioCtx = &ioCtx;
    m_receiveCallback = std::move(receiveCallback);
    m_socket = std::make_unique<boost::asio::local::stream_protocol::socket>(ioCtx);
    m_socket->assign(boost::asio::local::stream_protocol(), m_fd);
    m_fd = -1;
    setState(State::RUNNING);
    startRead();
  }

  void
  close() override
  {
    if (m_socket) {
      boost::system::error_code ignored;
      m_socket->close(ignored);
    }
    setState(State::CLOSED);
  }

  void
  pause() override
  {
    if (getState() != State::RUNNING) {
      return;
    }
    setState(State::PAUSED);
    if (m_socket) {
      boost::system::error_code ignored;
      m_socket->cancel(ignored);
    }
  }

  void
  resume() override
  {
    if (getState() != State::PAUSED || !m_socket) {
      return;
    }
    setState(State::RUNNING);
    startRead();
  }

  void
  send(const ndn::Block& wire) override
  {
    if (m_localResponder) {
      if (auto reply = m_localResponder(wire)) {
        if (m_ioCtx != nullptr && m_receiveCallback) {
          boost::asio::post(*m_ioCtx,
                            [callback = m_receiveCallback,
                             block = std::move(*reply)]() mutable {
                              callback(block);
                            });
        }
        return;
      }
    }
    if (m_onSend) {
      m_onSend(wire);
    }
    if (!m_socket || getState() != State::RUNNING) {
      return;
    }
    std::vector<std::uint8_t> frame(4 + wire.size());
    const auto length = static_cast<std::uint32_t>(wire.size());
    frame[0] = static_cast<std::uint8_t>(length >> 24);
    frame[1] = static_cast<std::uint8_t>(length >> 16);
    frame[2] = static_cast<std::uint8_t>(length >> 8);
    frame[3] = static_cast<std::uint8_t>(length);
    std::copy(wire.begin(), wire.end(), frame.begin() + 4);
    m_writeQueue.push_back(std::move(frame));
    startWrite();
  }

private:
  void
  startRead()
  {
    if (!m_socket || getState() != State::RUNNING) {
      return;
    }
    m_socket->async_read_some(
      boost::asio::buffer(m_readChunk),
      [this](const boost::system::error_code& error, std::size_t count) {
        handleRead(error, count);
      });
  }

  void
  handleRead(const boost::system::error_code& error, std::size_t count)
  {
    if (error) {
      if (error != boost::asio::error::operation_aborted) {
        setState(State::CLOSED);
      }
      return;
    }
    m_pendingRead.insert(m_pendingRead.end(), m_readChunk.begin(),
                         m_readChunk.begin() + static_cast<std::ptrdiff_t>(count));
    while (m_pendingRead.size() >= 4) {
      const auto length = (static_cast<std::uint32_t>(m_pendingRead[0]) << 24) |
                          (static_cast<std::uint32_t>(m_pendingRead[1]) << 16) |
                          (static_cast<std::uint32_t>(m_pendingRead[2]) << 8) |
                          static_cast<std::uint32_t>(m_pendingRead[3]);
      if (m_pendingRead.size() < 4 + length) {
        break;
      }
      auto parsed = ndn::Block::fromBuffer(
        ndn::span<const std::uint8_t>(m_pendingRead.data() + 4, length));
      m_pendingRead.erase(
        m_pendingRead.begin(),
        m_pendingRead.begin() + 4 + static_cast<std::ptrdiff_t>(length));
      if (!std::get<0>(parsed)) {
        continue;
      }
      if (m_onReceive) {
        m_onReceive(std::get<1>(parsed));
      }
      if (m_receiveCallback) {
        m_receiveCallback(std::get<1>(parsed));
      }
    }
    startRead();
  }

  void
  startWrite()
  {
    if (m_writing || m_writeQueue.empty() || !m_socket ||
        getState() != State::RUNNING) {
      return;
    }
    m_currentWrite.swap(m_writeQueue.front());
    m_writeQueue.pop_front();
    m_writing = true;
    boost::asio::async_write(
      *m_socket, boost::asio::buffer(m_currentWrite),
      [this](const boost::system::error_code& error, std::size_t) {
        m_writing = false;
        m_currentWrite.clear();
        if (error) {
          if (error != boost::asio::error::operation_aborted) {
            setState(State::CLOSED);
          }
          return;
        }
        startWrite();
      });
  }

  int m_fd = -1;
  std::unique_ptr<boost::asio::local::stream_protocol::socket> m_socket;
  std::array<std::uint8_t, 65536> m_readChunk{};
  std::vector<std::uint8_t> m_pendingRead;
  std::deque<std::vector<std::uint8_t>> m_writeQueue;
  std::vector<std::uint8_t> m_currentWrite;
  bool m_writing = false;
  WireHook m_onSend;
  WireHook m_onReceive;
  LocalResponder m_localResponder;
};

struct RelayWireObserver
{
  bool isReturn = false;
  std::vector<ndn::Block>* sentInterests = nullptr;
  std::vector<ndn::Block>* sentData = nullptr;
  std::vector<ndn::Block>* receivedData = nullptr;

  void
  setActive(bool activeIsReturn,
            std::vector<ndn::Block>* outSentInterests,
            std::vector<ndn::Block>* outSentData,
            std::vector<ndn::Block>* outReceivedData)
  {
    isReturn = activeIsReturn;
    sentInterests = outSentInterests;
    sentData = outSentData;
    receivedData = outReceivedData;
  }

  void
  clear()
  {
    setActive(false, nullptr, nullptr, nullptr);
  }

  void
  recordMainSend(const ndn::Block& wire)
  {
    if (isReturn && sentInterests != nullptr) {
      sentInterests->push_back(wire);
    }
    else if (!isReturn && sentData != nullptr) {
      sentData->push_back(wire);
    }
  }

  void
  recordMainReceive(const ndn::Block& wire)
  {
    if (isReturn && receivedData != nullptr) {
      receivedData->push_back(wire);
    }
  }

  void
  recordRemoteSend(const ndn::Block& wire)
  {
    if (!isReturn && sentInterests != nullptr) {
      sentInterests->push_back(wire);
    }
    else if (isReturn && sentData != nullptr) {
      sentData->push_back(wire);
    }
  }

  void
  recordRemoteReceive(const ndn::Block& wire)
  {
    if (!isReturn && receivedData != nullptr) {
      receivedData->push_back(wire);
    }
  }
};

std::optional<ndn::Block>
unwrapNetworkBlock(const ndn::Block& wire)
{
  if (wire.type() == ndn::tlv::Interest || wire.type() == ndn::tlv::Data) {
    return wire;
  }
  if (wire.type() == ndn::lp::tlv::LpPacket) {
    ndn::lp::Packet lpPacket(wire);
    if (!lpPacket.has<ndn::lp::FragmentField>()) {
      return std::nullopt;
    }
    const auto frag = lpPacket.get<ndn::lp::FragmentField>();
    return ndn::Block(ndn::span<const uint8_t>(frag.first, frag.second));
  }
  return std::nullopt;
}

struct MoeNDNProbe
{
  struct DataObservation
  {
    ndn::Name name;
    ndn::Name fullName;
    int32_t signatureType = 0;
    bool hasKeyLocator = false;
    uint32_t keyLocatorType = 0;
    ndn::Name keyLocatorName;
  };

  struct Snapshot
  {
    std::vector<ndn::Name> interests;
    std::vector<ndn::Name> data;
    std::vector<DataObservation> observations;
    std::size_t dataWireBytes = 0;
    std::size_t largestDataWireBytes = 0;
  };

  void
  noteInterest(const ndn::Interest& interest)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_interests.push_back(interest.getName());
  }

  void
  noteData(const ndn::Data& data)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_data.push_back(data.getName());
    DataObservation observation;
    observation.name = data.getName();
    observation.fullName = data.getFullName();
    observation.signatureType = data.getSignatureType();
    const auto& signature = data.getSignatureInfo();
    observation.hasKeyLocator = signature.hasKeyLocator();
    if (observation.hasKeyLocator) {
      observation.keyLocatorType = signature.getKeyLocator().getType();
      if (observation.keyLocatorType == ndn::tlv::Name)
        observation.keyLocatorName = signature.getKeyLocator().getName();
    }
    m_observations.push_back(std::move(observation));
    const auto wireBytes = data.wireEncode().size();
    m_dataWireBytes += wireBytes;
    m_largestDataWireBytes = std::max(m_largestDataWireBytes, wireBytes);
  }

  Snapshot
  snapshot() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return {m_interests, m_data, m_observations, m_dataWireBytes,
            m_largestDataWireBytes};
  }

  Snapshot
  takeSnapshot()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    Snapshot out;
    out.interests.swap(m_interests);
    out.data.swap(m_data);
    out.observations.swap(m_observations);
    out.dataWireBytes = std::exchange(m_dataWireBytes, 0);
    out.largestDataWireBytes = std::exchange(m_largestDataWireBytes, 0);
    return out;
  }

  void
  reset()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_interests.clear();
    m_data.clear();
    m_observations.clear();
    m_dataWireBytes = 0;
    m_largestDataWireBytes = 0;
  }

private:
  mutable std::mutex m_mutex;
  std::vector<ndn::Name> m_interests;
  std::vector<ndn::Name> m_data;
  std::vector<DataObservation> m_observations;
  std::size_t m_dataWireBytes = 0;
  std::size_t m_largestDataWireBytes = 0;
};

struct MoeTransportDirection
{
  NativeTensorEndpointV3 endpoint;
  DependencyEdge edge;
};

MoeTransportDirection
makeMoeTransportDirection(const ndn::Name& producer, const ndn::Name& requester,
                          const std::string& requestId, const std::string& planDigest,
                          const std::string& groupId, std::uint64_t epoch,
                          const GroupOperationV1& operation,
                          const std::string& producerRole, std::uint64_t producerRank,
                          const std::string& consumerRole, const std::string& tensorId,
                          const std::string& tensorDigest,
                          const std::string& sourceLayout,
                          const std::string& targetLayout,
                          const std::string& manifestDigest,
                          const std::vector<std::string>& bundleTensorNames,
                          const GroupCapabilityV1& capability,
                          const std::optional<TensorSegmentManifestGeometry>&
                            segmentManifest)
{
  MoeTransportDirection result;
  auto& endpoint = result.endpoint;
  endpoint.producerNamespace = producer.toUri();
  endpoint.requester = requester.toUri(ndn::name::UriFormat::CANONICAL);
  endpoint.requestId = requestId;
  endpoint.attempt = 1;
  endpoint.planDigest = planDigest;
  endpoint.groupId = groupId;
  endpoint.groupEpoch = std::to_string(epoch);
  endpoint.operation = operation.kind;
  endpoint.round = operation.operationIndex;
  endpoint.sourceKind = "ROLE";
  endpoint.producerRole = producerRole;
  endpoint.producerRank = producerRank;
  endpoint.consumerRole = consumerRole;
  endpoint.consumerRoles = {consumerRole};
  endpoint.tensorId = tensorId;
  endpoint.bundleTensorNames = bundleTensorNames;
  endpoint.tensorDigest = tensorDigest;
  endpoint.layoutDigest = sourceLayout;
  endpoint.targetLayoutDigest = targetLayout;
  endpoint.microbatch = 0;
  endpoint.segmentCount = operation.maxSegments;
  endpoint.manifestDigest = manifestDigest;
  endpoint.securityProfile = "NDNSF_DATA_V1";
  endpoint.noProgressDeadlineMs = capability.noProgressMs;
  endpoint.hardDeadlineMs = capability.hardDeadlineMs;
  endpoint.inlineFirstSegment = false;
  endpoint.segmentManifest = segmentManifest;

  auto identity = nativeEndpointJson(endpoint);
  identity.erase("endpoint_digest");
  identity.erase("consumer_role");
  endpoint.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));

  auto& edge = result.edge;
  edge.scope = groupId;
  edge.producerRole = producerRole;
  edge.consumerRole = consumerRole;
  edge.consumerRoles = endpoint.consumerRoles;
  edge.plannedDataName = tensorObjectNamePrefix(endpoint);
  const auto objectName = makeTensorObjectName(endpoint);
  edge.projectedTensorName = std::make_shared<const ProjectedTensorName>(objectName);
  edge.manifestDataName = tensorObjectManifestName(endpoint);
  edge.tensors = {tensorId};
  edge.bundleTensorNames = bundleTensorNames;
  edge.requestId = requestId;
  edge.attemptEpoch = 1;
  edge.useNdnsfDataV1 = true;
  edge.collectiveOperationIndex = operation.operationIndex;
  edge.collectiveProducerRank = std::to_string(producerRank);
  edge.collectiveSourceLayoutDigest = sourceLayout;
  edge.collectiveTargetLayoutDigest = targetLayout;
  edge.collectiveTensorDigest = tensorDigest;
  edge.transportScope = groupId;
  edge.producerProvider = producer.toUri();
  edge.declaredByV3 = true;
  edge.endpointDigest = endpoint.endpointDigest;
  edge.executionObjectDigest = computeTensorExecutionObjectDigest(endpoint);
  edge.planDigest = planDigest;
  edge.manifestContractDigest = manifestDigest;
  edge.tensorDigest = tensorDigest;
  edge.layoutDigest = sourceLayout;
  edge.securityProfile = endpoint.securityProfile;
  edge.operationKind = operation.kind;
  edge.round = operation.operationIndex;
  edge.microbatch = 0;
  edge.maxSegments = endpoint.segmentCount;
  edge.namingOperationStride = 0;
  edge.noProgressDeadlineMs = capability.noProgressMs;
  edge.hardDeadlineMs = capability.hardDeadlineMs;
  edge.inlineFirstSegment = false;
  edge.segmentManifest = endpoint.segmentManifest;
  return result;
}

std::vector<std::uint8_t>
encodeInt64Values(const std::vector<std::int64_t>& values)
{
  std::vector<std::uint8_t> bytes(values.size() * sizeof(std::int64_t));
  if (!bytes.empty())
    std::memcpy(bytes.data(), values.data(), bytes.size());
  return bytes;
}

std::vector<std::int64_t>
decodeInt64Tensor(const NamedTensor& tensor)
{
  BOOST_REQUIRE(tensor.elementType == TensorElementType::Int64);
  BOOST_REQUIRE_EQUAL(tensor.payload.size() % sizeof(std::int64_t), 0U);
  std::vector<std::int64_t> values(tensor.payload.size() / sizeof(std::int64_t));
  if (!values.empty())
    std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
  return values;
}

std::vector<float>
decodeFloat32Tensor(const NamedTensor& tensor)
{
  BOOST_REQUIRE(tensor.elementType == TensorElementType::Float32);
  BOOST_REQUIRE_EQUAL(tensor.payload.size() % sizeof(float), 0U);
  std::vector<float> values(tensor.payload.size() / sizeof(float));
  if (!values.empty())
    std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
  return values;
}

void
appendFloat32(std::vector<std::uint8_t>& bytes, const std::vector<float>& values)
{
  const auto offset = bytes.size();
  bytes.resize(offset + values.size() * sizeof(float));
  if (!values.empty()) {
    std::memcpy(bytes.data() + offset, values.data(),
                values.size() * sizeof(float));
  }
}

std::vector<float>
toyExpertOutput(std::int64_t expertId, const std::vector<float>& activation)
{
  std::vector<float> output(activation.size());
  for (std::size_t index = 0; index < activation.size(); ++index) {
    output[index] = static_cast<float>(expertId + 1) * activation[index] +
                    static_cast<float>(expertId);
  }
  return output;
}

constexpr double MOE_KERNEL_RELATIVE_RMS_LIMIT = 0.01;

bool
allFinite(const std::vector<float>& values)
{
  return std::all_of(values.begin(), values.end(),
                     [](float value) { return std::isfinite(value); });
}

double
relativeRootMeanSquareError(const std::vector<float>& actual,
                            const std::vector<float>& reference,
                            std::size_t offset, std::size_t count)
{
  BOOST_REQUIRE_LE(offset + count, actual.size());
  BOOST_REQUIRE_LE(offset + count, reference.size());
  double squaredDifference = 0.0;
  double squaredReference = 0.0;
  for (std::size_t index = 0; index < count; ++index) {
    const double difference =
      static_cast<double>(actual[offset + index]) -
      static_cast<double>(reference[offset + index]);
    const double expected = static_cast<double>(reference[offset + index]);
    squaredDifference += difference * difference;
    squaredReference += expected * expected;
  }
  if (squaredReference > 0.0)
    return std::sqrt(squaredDifference / squaredReference);
  return squaredDifference > 0.0
           ? std::numeric_limits<double>::infinity()
           : 0.0;
}

// Owns the optional scratch experiment library and its opaque context. The
// default toy case never constructs this owner, so the shared library is loaded
// only when NDNSF_MOE_PROBE_KERNEL explicitly selects the local experiment.
class MoeProbeKernel
{
public:
  using OpenFunction = void* (*)();
  using CloseFunction = void (*)(void*);
  using RunFunction = int (*)(void*, const std::int64_t*, std::size_t,
                              const float*, std::size_t, std::size_t, float*);

  explicit MoeProbeKernel(const std::string& path)
  {
    m_handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (m_handle == nullptr)
      throw std::runtime_error("NDNSF_MOE_PROBE_KERNEL cannot load '" + path +
                               "': " + dlopenError());
    try {
      const auto open = loadSymbol<OpenFunction>("ndnsf_moe_probe_open");
      m_close = loadSymbol<CloseFunction>("ndnsf_moe_probe_close");
      m_cuda = loadSymbol<RunFunction>("ndnsf_moe_probe_cuda");
      m_cpu = loadSymbol<RunFunction>("ndnsf_moe_probe_cpu");
      m_context = open();
      if (m_context == nullptr) {
        throw std::runtime_error(
          "NDNSF_MOE_PROBE_KERNEL ndnsf_moe_probe_open returned null for '" +
          path + "'");
      }
    }
    catch (...) {
      close();
      throw;
    }
  }

  ~MoeProbeKernel()
  {
    close();
  }

  MoeProbeKernel(const MoeProbeKernel&) = delete;
  MoeProbeKernel& operator=(const MoeProbeKernel&) = delete;

  int
  runCuda(const std::int64_t* ids, std::size_t expertsPerRow,
          const float* activations, std::size_t rows, std::size_t width,
          float* outputs) const
  {
    return m_cuda(m_context, ids, expertsPerRow, activations, rows, width,
                  outputs);
  }

  int
  runCpu(const std::int64_t* ids, std::size_t expertsPerRow,
         const float* activations, std::size_t rows, std::size_t width,
         float* outputs) const
  {
    return m_cpu(m_context, ids, expertsPerRow, activations, rows, width,
                 outputs);
  }

private:
  template <typename Function>
  Function
  loadSymbol(const char* name)
  {
    ::dlerror();
    void* const symbol = ::dlsym(m_handle, name);
    if (const char* const error = ::dlerror(); error != nullptr) {
      throw std::runtime_error("NDNSF_MOE_PROBE_KERNEL missing symbol '" +
                               std::string(name) + "': " + error);
    }
    if (symbol == nullptr) {
      throw std::runtime_error("NDNSF_MOE_PROBE_KERNEL null symbol '" +
                               std::string(name) + "'");
    }
    return reinterpret_cast<Function>(symbol);
  }

  static std::string
  dlopenError()
  {
    const char* const error = ::dlerror();
    return error == nullptr ? std::string("unknown dlopen error")
                            : std::string(error);
  }

  void
  close() noexcept
  {
    if (m_context != nullptr && m_close != nullptr)
      m_close(m_context);
    m_context = nullptr;
    if (m_handle != nullptr)
      ::dlclose(m_handle);
    m_handle = nullptr;
    m_close = nullptr;
    m_cuda = nullptr;
    m_cpu = nullptr;
  }

  void* m_handle = nullptr;
  void* m_context = nullptr;
  CloseFunction m_close = nullptr;
  RunFunction m_cuda = nullptr;
  RunFunction m_cpu = nullptr;
};

} // namespace

BOOST_AUTO_TEST_SUITE(Spec282SparseExpertTransport)

// Fixture scope: two in-process fixture Providers share the bootstrap-issued
// test KeyChain and trust anchors. Their DummyClientFaces are bridged
// synchronously, but every tensor object still traverses the production
// collaboration exact-data API: producer signing, signed manifest and segment
// admission, and the request work authority are all exercised. The epoch key
// is wrapped to each Provider's fixture certificate and unwrapped by that
// Provider; the capability authenticator is verified before use. Core
// Request/ACK/Selection dispatch is deliberately outside this transport probe:
// the assignment and sealed capability are fixture-issued directly, as in the
// adjacent exact-transport cases. The toy expert computation below is
// test-only and is not a runtime or production expert implementation. No
// Python, ValidatorNull, trust-any or other security bypass is used.
//
// NDNSF_MOE_PROBE_MAIN_SOCKET and NDNSF_MOE_PROBE_REMOTE_SOCKET opt into an
// experimental real-NFD path for the two exact-data directions. Both paths use
// the same fixture-owned authorization, KeyChain, signing and
// NdnsfCollaborationDependencyIo; the sockets only replace the in-process
// DummyClientFace forwarding with ndn::Face over ndn::UnixTransport. NFD
// configuration and the inter-NDN routes are owned externally, so the default
// no-environment case remains the self-contained synthetic probe.
// NDNSF_MOE_PROBE_ROUNDS (default 1; 2..32 with the real sockets) repeats the
// dispatch/return pair over the same capability and production IO instances.
// Each round has distinct operation indexes 2*i and 2*i+1, hence fresh exact
// object names, while the Producer tensor namespace is registered only once.
// NDNSF_MOE_PROBE_ROWS (default 1; 2..32 only with the real sockets) batches
// one Qwen-width activation row per token with two expert IDs and two returned
// rows per activation. A single row preserves the original tensors and the
// original 64 KiB / 8 segment operation geometry.
// NDNSF_MOE_PROBE_MANIFEST=1 selects the authenticated segment-manifest
// geometry for both directions, 'bounded' discovers counts from the signed root,
// and both require real sockets. With the
// variable unset (or 0) the probe uses the individually signed object path.
// NDNSF_MOE_PROBE_KERNEL=<absolute shared-library path> opts into a bounded
// local CUDA experiment. It requires the real sockets and width 2048. Both
// authenticated object paths use the same kernel; without it the toy expert and
// exact toy merge checks remain the default. The scratch library's CPU path
// supplies the local/remote numeric oracle, and each admitted return is
// checked bitwise against the CUDA output and then against the CPU rows by
// relative RMS. NDNSF_MOE_PROBE_CUDA_WALL_MS is printed only around the CUDA
// call itself, including the scratch library's staging and synchronization.
//
// NDNSF_MOE_PROBE_EP_MAIN_FD and NDNSF_MOE_PROBE_EP_REMOTE_FD opt into a
// host-side backend relay. Each names one inherited full-duplex stream to a
// Provider-private backend; the streams never connect the two Providers.
// For every request the relay reads one fixed little-endian frame on the main
// stream, sends the admitted dispatch through the real exact-data path, writes
// that same frame to the remote backend, reads the remote result, sends the
// admitted return through the exact-data path, and writes the result to the
// main stream. The frame is [int64 ids[2], float x[2048]] on input and
// [int64 ids[2], float ys[2][2048]] on output. The relay rejects duplicate or
// out-of-range IDs, non-finite values, mismatched output IDs, truncation and a
// 513th dispatch. A clean main EOF stops the loop after at least one completed
// dispatch and the relay owner closes both streams. This opt-in mode requires
// real sockets, the bounded manifest and the single-row width-2048 geometry,
// and is exclusive with the local CUDA kernel. The capability is fixture
// installed directly rather than selected by production Selection, so the
// experiment covers transport and handoff, not participant selection.
BOOST_AUTO_TEST_CASE(SparseMoeDispatchAndReturnReuseProtectedExactTransport)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  environment.enableProductionIngressForTest();
  environment.disconnectProviderPeerTransportForTest();

  auto& mainProvider = environment.provider(0);
  auto& remoteProvider = environment.provider(1);
  auto& mainFace = environment.providerFace(0);
  auto& remoteFace = environment.providerFace(1);

  const char* const mainSocketValue =
    std::getenv("NDNSF_MOE_PROBE_MAIN_SOCKET");
  const char* const remoteSocketValue =
    std::getenv("NDNSF_MOE_PROBE_REMOTE_SOCKET");
  const bool mainSocketConfigured =
    mainSocketValue != nullptr && *mainSocketValue != '\0';
  const bool remoteSocketConfigured =
    remoteSocketValue != nullptr && *remoteSocketValue != '\0';
  BOOST_REQUIRE_MESSAGE(
    mainSocketConfigured == remoteSocketConfigured,
    "NDNSF_MOE_PROBE_MAIN_SOCKET and NDNSF_MOE_PROBE_REMOTE_SOCKET must be "
    "supplied together");
  const bool directUnixConfigured =
    std::getenv("NDNSF_MOE_PROBE_DIRECT_UNIX") != nullptr;
  const bool realTransport = mainSocketConfigured || directUnixConfigured;
  BOOST_TEST_MESSAGE("T012 sparse-expert transport mode="
                     << (directUnixConfigured ? "direct-unix" :
                         realTransport ? "real-nfd" : "synthetic"));

  const char* const epMainFdValue =
    std::getenv("NDNSF_MOE_PROBE_EP_MAIN_FD");
  const char* const epRemoteFdValue =
    std::getenv("NDNSF_MOE_PROBE_EP_REMOTE_FD");
  const bool epMainFdConfigured =
    epMainFdValue != nullptr && *epMainFdValue != '\0';
  const bool epRemoteFdConfigured =
    epRemoteFdValue != nullptr && *epRemoteFdValue != '\0';
  BOOST_REQUIRE_MESSAGE(
    epMainFdConfigured == epRemoteFdConfigured,
    "NDNSF_MOE_PROBE_EP_MAIN_FD and NDNSF_MOE_PROBE_EP_REMOTE_FD must be "
    "supplied together");
  const bool relayMode = epMainFdConfigured;
  int relayMainFd = -1;
  int relayRemoteFd = -1;
  int peerMainFd = -1;
  int peerRemoteFd = -1;
  bool peerRelayMode = false;
  if (relayMode) {
    // Opt-in host experiment: the two inherited streams replace only local
    // synthetic expert execution. Cross-Provider frames still use DI/NDN.
    const auto parseDescriptor = [](const char* value, const char* name) {
      const std::string text(value);
      std::size_t parsed = 0;
      bool valid = !text.empty() && text.size() <= 10;
      for (const char digit : text) {
        if (!valid || digit < '0' || digit > '9') {
          valid = false;
          break;
        }
        parsed = parsed * 10 + static_cast<std::size_t>(digit - '0');
      }
      BOOST_REQUIRE_MESSAGE(
        valid && parsed <= static_cast<std::size_t>(
                             std::numeric_limits<int>::max()),
        name << " must be a non-negative decimal local stream descriptor");
      return static_cast<int>(parsed);
    };
    relayMainFd = parseDescriptor(epMainFdValue,
                                  "NDNSF_MOE_PROBE_EP_MAIN_FD");
    relayRemoteFd = parseDescriptor(epRemoteFdValue,
                                    "NDNSF_MOE_PROBE_EP_REMOTE_FD");
    BOOST_REQUIRE_MESSAGE(relayMainFd != relayRemoteFd,
                          "backend relay descriptors must be distinct");
    BOOST_TEST_MESSAGE("T012 sparse-expert backend relay=real-ndn");
    const char* const epPeerMainFdValue =
      std::getenv("NDNSF_MOE_PROBE_EP_PEER_MAIN_FD");
    const char* const epPeerRemoteFdValue =
      std::getenv("NDNSF_MOE_PROBE_EP_PEER_REMOTE_FD");
    const bool peerMainConfigured =
      epPeerMainFdValue != nullptr && *epPeerMainFdValue != '\0';
    const bool peerRemoteConfigured =
      epPeerRemoteFdValue != nullptr && *epPeerRemoteFdValue != '\0';
    BOOST_REQUIRE_MESSAGE(
      peerMainConfigured == peerRemoteConfigured,
      "NDNSF_MOE_PROBE_EP_PEER_MAIN_FD and "
      "NDNSF_MOE_PROBE_EP_PEER_REMOTE_FD must be supplied together");
    if (peerMainConfigured) {
      peerMainFd = parseDescriptor(
        epPeerMainFdValue, "NDNSF_MOE_PROBE_EP_PEER_MAIN_FD");
      peerRemoteFd = parseDescriptor(
        epPeerRemoteFdValue, "NDNSF_MOE_PROBE_EP_PEER_REMOTE_FD");
      BOOST_REQUIRE_MESSAGE(
        peerMainFd != peerRemoteFd &&
        peerMainFd != relayMainFd && peerMainFd != relayRemoteFd &&
        peerRemoteFd != relayMainFd && peerRemoteFd != relayRemoteFd,
        "peer relay descriptors must all differ from the main relay descriptors");
      peerRelayMode = true;
      BOOST_TEST_MESSAGE("T012 sparse-expert backend relay=peer-computes");
    }
  }

  bool probeManifest = false;
  bool boundedManifest = false;
  if (const char* const manifestValue =
        std::getenv("NDNSF_MOE_PROBE_MANIFEST");
      manifestValue != nullptr && *manifestValue != '\0') {
    const std::string text(manifestValue);
    BOOST_REQUIRE_MESSAGE(text == "0" || text == "1" || text == "bounded",
                          "NDNSF_MOE_PROBE_MANIFEST must be 0, 1 or bounded");
    boundedManifest = text == "bounded" || (peerRelayMode && text == "1");
    probeManifest = text == "1" || boundedManifest;
  }
  BOOST_REQUIRE_MESSAGE(
    !probeManifest || realTransport,
    "NDNSF_MOE_PROBE_MANIFEST requires the real-NFD Unix Face mode");
  BOOST_TEST_MESSAGE("T012 sparse-expert manifest="
                     << (boundedManifest ? "bounded" : probeManifest ? "authenticated" : "legacy"));

  const char* const kernelValue = std::getenv("NDNSF_MOE_PROBE_KERNEL");
  const bool kernelRequested =
    kernelValue != nullptr && *kernelValue != '\0';
  std::optional<std::string> kernelPath;
  if (kernelRequested) {
    kernelPath = std::string(kernelValue);
    BOOST_REQUIRE_MESSAGE(
      realTransport,
      "NDNSF_MOE_PROBE_KERNEL requires the real-NFD Unix Face mode");
    BOOST_REQUIRE_MESSAGE(
      std::filesystem::path(*kernelPath).is_absolute(),
      "NDNSF_MOE_PROBE_KERNEL must be an absolute local shared-library path");
    BOOST_TEST_MESSAGE("T012 sparse-expert kernel=" << *kernelPath);
  }

  constexpr std::size_t MAX_MOE_PROBE_ROUNDS = 32;
  std::size_t roundCount = 1;
  if (const char* const roundsValue = std::getenv("NDNSF_MOE_PROBE_ROUNDS");
      roundsValue != nullptr && *roundsValue != '\0') {
    const std::string text(roundsValue);
    std::size_t parsed = 0;
    bool valid = text.size() <= 2;
    for (const char digit : text) {
      if (!valid || digit < '0' || digit > '9') {
        valid = false;
        break;
      }
      parsed = parsed * 10 + static_cast<std::size_t>(digit - '0');
    }
    valid = valid && parsed >= 1 && parsed <= MAX_MOE_PROBE_ROUNDS;
    BOOST_REQUIRE_MESSAGE(
      valid, "NDNSF_MOE_PROBE_ROUNDS must be an integer in 1.."
               << MAX_MOE_PROBE_ROUNDS);
    BOOST_REQUIRE_MESSAGE(
      parsed == 1 || realTransport,
      "NDNSF_MOE_PROBE_ROUNDS above 1 requires the real-NFD Unix Face mode");
    roundCount = parsed;
  }
  BOOST_TEST_MESSAGE("T012 sparse-expert rounds=" << roundCount);

  constexpr std::size_t MAX_MOE_PROBE_ROWS = 32;
  std::size_t rowCount = 1;
  if (const char* const rowsValue = std::getenv("NDNSF_MOE_PROBE_ROWS");
      rowsValue != nullptr && *rowsValue != '\0') {
    const std::string text(rowsValue);
    std::size_t parsed = 0;
    bool valid = text.size() <= 2;
    for (const char digit : text) {
      if (!valid || digit < '0' || digit > '9') {
        valid = false;
        break;
      }
      parsed = parsed * 10 + static_cast<std::size_t>(digit - '0');
    }
    valid = valid && parsed >= 1 && parsed <= MAX_MOE_PROBE_ROWS;
    BOOST_REQUIRE_MESSAGE(
      valid, "NDNSF_MOE_PROBE_ROWS must be an integer in 1.."
               << MAX_MOE_PROBE_ROWS);
    BOOST_REQUIRE_MESSAGE(
      parsed == 1 || realTransport,
      "NDNSF_MOE_PROBE_ROWS above 1 requires the real-NFD Unix Face mode");
    rowCount = parsed;
  }
  const bool batchRows = rowCount > 1;
  if (batchRows)
    BOOST_TEST_MESSAGE("T012 sparse-expert batch rows=" << rowCount);

  // Diagnostic knob: NDNSF_MOE_PROBE_SEGMENT_BYTES overrides the 7000-byte
  // segment geometry so one run can measure how the object count per exchange
  // (signatures plus validations) moves the cost. Unset keeps 7000.
  std::size_t MOE_SEGMENT_BYTES = 7000;
  const bool segmentOverride = std::getenv("NDNSF_MOE_PROBE_SEGMENT_BYTES") != nullptr;
  if (const char* const segmentValue = std::getenv("NDNSF_MOE_PROBE_SEGMENT_BYTES")) {
    const unsigned long parsed = std::strtoul(segmentValue, nullptr, 10);
    if (parsed >= 1000 && parsed <= 65536) {
      MOE_SEGMENT_BYTES = static_cast<std::size_t>(parsed);
    }
  }
  const std::uint64_t MOE_GROUP_BYTES = (peerRelayMode ? 3U : 1U) << 20;
  const std::int64_t width = realTransport ? 2048 : 4;
  BOOST_REQUIRE_MESSAGE(
    !kernelRequested || width == 2048,
    "NDNSF_MOE_PROBE_KERNEL requires the real-NFD width 2048");
  BOOST_REQUIRE_MESSAGE(
    !relayMode || realTransport,
    "NDNSF_MOE_PROBE_EP_MAIN_FD/REMOTE_FD require the real-NFD Unix Face mode");
  BOOST_REQUIRE_MESSAGE(
    !directUnixConfigured || relayMode,
    "NDNSF_MOE_PROBE_DIRECT_UNIX requires NDNSF_MOE_PROBE_EP_MAIN_FD/REMOTE_FD");
  BOOST_REQUIRE_MESSAGE(
    !directUnixConfigured || !mainSocketConfigured,
    "NDNSF_MOE_PROBE_DIRECT_UNIX and NDNSF_MOE_PROBE_MAIN_SOCKET are exclusive");
  // The relay's decode geometry is fixed (one row, two experts), so the
  // authenticated fixed-count manifest is also admissible. Spec 285 measures
  // both geometries; the bounded discovery round trip is not required by the
  // transport itself.
  // Member-only data plane authenticates every segment with the session
  // salt+MAC; the relay does not require a signed segment manifest.
  BOOST_REQUIRE_MESSAGE(
    !relayMode || !kernelRequested,
    "backend relay is exclusive with NDNSF_MOE_PROBE_KERNEL");
  // Optional self-driven block exchange: the case plays the backend itself, so
  // one block frame and its single multi-row NDN exchange can be verified
  // without the engine. The block must use the sealed row count.
  std::size_t selfBlockRows = 0;
  if (const char* const blockValue = std::getenv("NDNSF_MOE_PROBE_EP_SELF_BLOCK");
      blockValue != nullptr && *blockValue != '\0') {
    const std::string text(blockValue);
    std::size_t parsed = 0;
    bool valid = text.size() <= 2;
    for (const char digit : text) {
      if (!valid || digit < '0' || digit > '9') {
        valid = false;
        break;
      }
      parsed = parsed * 10 + static_cast<std::size_t>(digit - '0');
    }
    valid = valid && parsed >= 1 && parsed <= MAX_MOE_PROBE_ROWS;
    BOOST_REQUIRE_MESSAGE(valid,
                          "NDNSF_MOE_PROBE_EP_SELF_BLOCK must be an integer in 1.."
                            << MAX_MOE_PROBE_ROWS);
    BOOST_REQUIRE_MESSAGE(relayMode,
                          "NDNSF_MOE_PROBE_EP_SELF_BLOCK requires the backend relay mode");
    BOOST_REQUIRE_MESSAGE(parsed == rowCount,
                          "NDNSF_MOE_PROBE_EP_SELF_BLOCK must equal NDNSF_MOE_PROBE_ROWS");
    selfBlockRows = parsed;
  }
  BOOST_REQUIRE_MESSAGE(
    !relayMode || (width == 2048 && (rowCount == 1 || selfBlockRows == rowCount)),
    "backend relay requires the fixed width-2048 geometry");
  BOOST_REQUIRE_MESSAGE(
    !relayMode || roundCount == 1,
    "backend relay does not accept NDNSF_MOE_PROBE_ROUNDS above 1");
  const auto segmentCountForBytes = [&](std::uint64_t bytes) {
    return bytes == 0 ? std::uint64_t(0)
                      : 1 + (bytes - 1) / MOE_SEGMENT_BYTES;
  };
  const std::vector<std::int64_t> idShape = batchRows
    ? std::vector<std::int64_t>{static_cast<std::int64_t>(rowCount), 2}
    : std::vector<std::int64_t>{2};
  const std::vector<std::int64_t> activationShape = batchRows
    ? std::vector<std::int64_t>{static_cast<std::int64_t>(rowCount), width}
    : std::vector<std::int64_t>{1, width};
  const std::vector<std::int64_t> outputRowShape = batchRows
    ? std::vector<std::int64_t>{
        static_cast<std::int64_t>(rowCount), 2, width}
    : std::vector<std::int64_t>{2, width};

  const auto sha = [](char value) {
    return std::string("sha256:") + std::string(64, value);
  };
  const ndn::Name requestId("/spec282/moe/request");
  const std::string planDigest = sha('1');
  const std::string groupId = "spec282-moe-probe";
  const std::uint64_t epoch = 7;
  const std::string dispatchLayout = sha('2');
  const std::string returnLayout = sha('3');
  const std::string dispatchTensorDigest = sha('4');
  const std::string returnTensorDigest = sha('5');
  const std::string dispatchManifestDigest = sha('6');
  const std::string returnManifestDigest = sha('7');

  // Raw bundle bytes are known before naming because the manifest geometry is
  // sealed into both the endpoint digest and the tensor object name. The rank
  // comes from the actual shape: rows=1 uses 1-D IDs and 2-D rows.
  const auto dispatchRawBytes = tensorBundleEncodedSize({
    {std::string("selected_expert_ids").size(), idShape.size(),
     static_cast<std::uint64_t>(rowCount) * 2U * sizeof(std::int64_t)},
    {std::string("shared_activation").size(), activationShape.size(),
     static_cast<std::uint64_t>(rowCount) *
       static_cast<std::uint64_t>(width) * sizeof(float)}});
  const auto returnRawBytes = tensorBundleEncodedSize({
    {std::string("expert_output_ids").size(), idShape.size(),
     static_cast<std::uint64_t>(rowCount) * 2U * sizeof(std::int64_t)},
    {std::string("expert_output_rows").size(), outputRowShape.size(),
     static_cast<std::uint64_t>(rowCount) * 2U *
       static_cast<std::uint64_t>(width) * sizeof(float)}});
  const auto dispatchSourceCount = static_cast<std::uint32_t>(
    segmentCountForBytes(dispatchRawBytes));
  const auto returnSourceCount = static_cast<std::uint32_t>(
    segmentCountForBytes(returnRawBytes));

  // A single row retains the original 64 KiB / 8 segment operation geometry.
  // Batched rows are bounded by their exact codec bytes and native 7000-byte
  // segment count, without raising the group capability byte ceiling.
  std::uint64_t dispatchMaxBytes = 64U * 1024U;
  std::uint64_t returnMaxBytes = 64U * 1024U;
  std::uint64_t dispatchMaxSegments = 8;
  std::uint64_t returnMaxSegments = 8;
  if (batchRows) {
    dispatchMaxBytes = dispatchRawBytes;
    returnMaxBytes = returnRawBytes;
    dispatchMaxSegments = dispatchSourceCount;
    returnMaxSegments = returnSourceCount;
    BOOST_REQUIRE_LE(dispatchMaxBytes, MOE_GROUP_BYTES);
    BOOST_REQUIRE_LE(returnMaxBytes, MOE_GROUP_BYTES);
    BOOST_REQUIRE_LE(dispatchMaxBytes + returnMaxBytes, MOE_GROUP_BYTES);
  }

  using ExpertRelay = ndn_service_framework::test::SparseExpertRelay;
  if (boundedManifest || peerRelayMode) {
    const auto maxRows = relayMode && !peerRelayMode ? rowCount : MAX_MOE_PROBE_ROWS;
    const auto maxRelayExperts = relayMode && !selfBlockRows
      ? ExpertRelay::MAX_BATCH_EXPERTS : ExpertRelay::EXPERT_COUNT;
    const auto rowBytes = static_cast<std::uint64_t>(width) * sizeof(float);
    const auto idsBytes =
      std::uint64_t{maxRows} * maxRelayExperts * sizeof(std::int64_t);
    dispatchMaxBytes = tensorBundleEncodedSize({
      {std::string("selected_expert_ids").size(), idShape.size(), idsBytes},
      {std::string("shared_activation").size(), activationShape.size(),
       maxRows * rowBytes}});
    returnMaxBytes = tensorBundleEncodedSize({
      {std::string("expert_output_ids").size(), idShape.size(), idsBytes},
      {std::string("expert_output_rows").size(), outputRowShape.size(),
       maxRows * maxRelayExperts * rowBytes}});
    dispatchMaxSegments = segmentCountForBytes(dispatchMaxBytes);
    returnMaxSegments = segmentCountForBytes(returnMaxBytes);
    BOOST_REQUIRE_LE(dispatchMaxBytes + returnMaxBytes, MOE_GROUP_BYTES);
  }

  std::optional<TensorSegmentManifestGeometry> dispatchManifestGeometry;
  std::optional<TensorSegmentManifestGeometry> returnManifestGeometry;
  if (probeManifest) {
    // The default 7000-byte geometry keeps two or more sources per direction.
    // An explicit segment override may legitimately produce one source.
    if (!segmentOverride) {
      BOOST_REQUIRE_GE(dispatchSourceCount, 2U);
      BOOST_REQUIRE_GE(returnSourceCount, 2U);
    }
    BOOST_REQUIRE_GE(dispatchSourceCount, 1U);
    BOOST_REQUIRE_GE(returnSourceCount, 1U);
    BOOST_REQUIRE_LE(dispatchSourceCount, dispatchMaxSegments);
    BOOST_REQUIRE_LE(returnSourceCount, returnMaxSegments);
    BOOST_REQUIRE_LE(dispatchSourceCount,
                     SegmentManifestVerifier::MAX_SOURCE_PACKETS);
    BOOST_REQUIRE_LE(returnSourceCount,
                     SegmentManifestVerifier::MAX_SOURCE_PACKETS);
    dispatchManifestGeometry = TensorSegmentManifestGeometry{
      boundedManifest ? static_cast<std::uint32_t>(dispatchMaxSegments) : dispatchSourceCount,
      static_cast<std::uint32_t>(MOE_SEGMENT_BYTES), boundedManifest};
    returnManifestGeometry = TensorSegmentManifestGeometry{
      boundedManifest ? static_cast<std::uint32_t>(returnMaxSegments) : returnSourceCount,
      static_cast<std::uint32_t>(MOE_SEGMENT_BYTES), boundedManifest};
  }

  constexpr std::uint64_t MOE_RELAY_NO_PROGRESS_MS = 60U * 1000U;
  // A full prompt carries up to 4096 * 40 * 8 independent FP32 contributions.
  const std::uint64_t MOE_RELAY_HARD_DEADLINE_MS = (peerRelayMode ? 3600U : 600U) * 1000U;
  const std::size_t plannedRoundCount = peerRelayMode ? ExpertRelay::MAX_PEER_DISPATCHES :
    relayMode ? ExpertRelay::MAX_DISPATCHES : roundCount;
  const std::uint64_t stride = plannedRoundCount == 1 ? 0 : 2;
  const GroupOperationV1 dispatchOp{0, "EXPERT_DISPATCH", {"0"}, {"1"}, dispatchLayout,
                                    dispatchMaxBytes, dispatchMaxSegments};
  const GroupOperationV1 returnOp{1, "EXPERT_RETURN", {"1"}, {"0"}, returnLayout,
                                  returnMaxBytes, returnMaxSegments};

  const auto makeCoordinatorOptions = [&](ServiceProvider& local) {
    ProviderGroupCoordinatorOptions options;
    options.localProvider = local.getName().toUri();
    options.wrapEpochKey = [&](const std::string& recipient,
                               const ProviderGroupBytes& epochKey) {
      ndn::Name keyName;
      if (recipient == mainProvider.getName().toUri())
        keyName = mainProvider.getSigningKeyName();
      else if (recipient == remoteProvider.getName().toUri())
        keyName = remoteProvider.getSigningKeyName();
      else
        throw std::invalid_argument("epoch key recipient is not a fixture Provider");
      const auto publicKey = environment.keyChain().getPib()
        .getIdentity(keyName.getPrefix(-2)).getKey(keyName).getPublicKey();
      const auto wrapped = ndn_service_framework::wrapSelectionGatedInputKey(
        ndn::Buffer(epochKey.begin(), epochKey.end()), publicKey);
      return ProviderGroupBytes(wrapped.begin(), wrapped.end());
    };
    options.unwrapEpochKey = [&](const std::string& recipient,
                                 const ProviderGroupBytes& wrapped) {
      ndn::Name certificateName;
      if (recipient == mainProvider.getName().toUri())
        certificateName = mainProvider.getSigningCertificateName();
      else if (recipient == remoteProvider.getName().toUri())
        certificateName = remoteProvider.getSigningCertificateName();
      else
        throw std::invalid_argument("epoch key recipient is not a fixture Provider");
      const auto epochKey = ndn_service_framework::unwrapSelectionGatedInputKey(
        ndn::Buffer(wrapped.begin(), wrapped.end()), certificateName,
        environment.keyChain());
      return ProviderGroupBytes(epochKey.begin(), epochKey.end());
    };
    return options;
  };

  auto mainOptions = makeCoordinatorOptions(mainProvider);
  auto mainCoordinator =
    std::make_shared<ProviderGroupCoordinator>(std::move(mainOptions));
  const auto capability = mainCoordinator->createCapabilityFromRuns(
    requestId.toUri(), "attempt-1", planDigest, groupId, epoch,
    {{mainProvider.getName().toUri(), 0, "offer-main",
      mainProvider.getName().toUri(), std::getenv("NDNSF_MOE_PROBE_NO_EDGE_SALT") == nullptr},
     {remoteProvider.getName().toUri(), 1, "offer-remote",
      remoteProvider.getName().toUri(), std::getenv("NDNSF_MOE_PROBE_NO_EDGE_SALT") == nullptr}},
    {{dispatchOp, plannedRoundCount, stride}, {returnOp, plannedRoundCount, stride}},
    MOE_GROUP_BYTES,
    relayMode ? MOE_RELAY_NO_PROGRESS_MS : 5000,
    relayMode ? MOE_RELAY_HARD_DEADLINE_MS : 30000);
  BOOST_REQUIRE_EQUAL(capability.operationCount(), 2U * plannedRoundCount);
  // Spec 285 S2: the capability carries one edge salt wrapped to its two
  // endpoints, and the projection keeps only the receiving Provider's envelope.
  if (capability.wrappedEdgeSaltByProvider.empty()) {
    // Only the explicit control run opts out of the capability edge salt.
    BOOST_CHECK(std::getenv("NDNSF_MOE_PROBE_NO_EDGE_SALT") != nullptr);
  }
  else {
    BOOST_CHECK_EQUAL(capability.wrappedEdgeSaltByProvider.size(), 2U);
    BOOST_CHECK_EQUAL(capability.wrappedEdgeSaltDigestByProvider.size(), 2U);
    for (const auto& [provider, wrapped] : capability.wrappedEdgeSaltByProvider) {
      BOOST_CHECK(provider == mainProvider.getName().toUri() ||
                  provider == remoteProvider.getName().toUri());
      BOOST_CHECK(!wrapped.empty());
      const auto digest = capability.wrappedEdgeSaltDigestByProvider.find(provider);
      BOOST_REQUIRE(digest != capability.wrappedEdgeSaltDigestByProvider.end());
      BOOST_CHECK(!digest->second.empty());
    }
    const auto projected = capability.projectForProvider(mainProvider.getName().toUri());
    BOOST_CHECK_EQUAL(projected.wrappedEdgeSaltByProvider.size(), 1U);
    BOOST_CHECK(projected.wrappedEdgeSaltByProvider.count(mainProvider.getName().toUri()) == 1);
    BOOST_CHECK_EQUAL(projected.wrappedEdgeSaltDigestByProvider.size(), 2U);
  }
  for (std::size_t roundIndex = 0; roundIndex < plannedRoundCount; ++roundIndex) {
    const auto dispatch = capability.operation(2 * roundIndex);
    const auto returned = capability.operation(2 * roundIndex + 1);
    BOOST_CHECK_EQUAL(dispatch.operationIndex, 2 * roundIndex);
    BOOST_CHECK_EQUAL(returned.operationIndex, 2 * roundIndex + 1);
    BOOST_CHECK(dispatch.kind == "EXPERT_DISPATCH");
    BOOST_CHECK(returned.kind == "EXPERT_RETURN");
    BOOST_CHECK(dispatch.producerRanks ==
                (std::vector<std::string>{"0"}));
    BOOST_CHECK(dispatch.consumerRanks ==
                (std::vector<std::string>{"1"}));
    BOOST_CHECK(returned.producerRanks ==
                (std::vector<std::string>{"1"}));
    BOOST_CHECK(returned.consumerRanks ==
                (std::vector<std::string>{"0"}));
  }

  auto remoteOptions = makeCoordinatorOptions(remoteProvider);
  auto remoteCoordinator =
    std::make_shared<ProviderGroupCoordinator>(std::move(remoteOptions));
  mainCoordinator->installCapability(
    capability.projectForProvider(mainProvider.getName().toUri()),
    ProviderGroupBytes{}, true);
  remoteCoordinator->installCapability(
    capability.projectForProvider(remoteProvider.getName().toUri()),
    ProviderGroupBytes{}, true);
  BOOST_REQUIRE_EQUAL(
    mainCoordinator->capability().wrappedEpochKeyByProvider.size(), 1U);
  BOOST_REQUIRE_EQUAL(
    remoteCoordinator->capability().wrappedEpochKeyByProvider.size(), 1U);
  BOOST_CHECK_EQUAL(mainCoordinator->capability().capabilityDigest,
                    remoteCoordinator->capability().capabilityDigest);

  struct MoeRoundDirections
  {
    MoeTransportDirection dispatch;
    MoeTransportDirection returned;
  };
  const auto mainProducerPrefix = ndn_service_framework::makeProducerDataPrefix(
    mainProvider.getName(), "NDNSF-DI", "tensor");
  const auto remoteProducerPrefix = ndn_service_framework::makeProducerDataPrefix(
    remoteProvider.getName(), "NDNSF-DI", "tensor");
  BOOST_CHECK(mainProvider.getName().isPrefixOf(mainProducerPrefix));
  BOOST_CHECK(remoteProvider.getName().isPrefixOf(remoteProducerPrefix));
  BOOST_CHECK(!mainProducerPrefix.isPrefixOf(remoteProducerPrefix));
  BOOST_CHECK(!remoteProducerPrefix.isPrefixOf(mainProducerPrefix));
  std::set<ndn::Name> dispatchPrefixes;
  std::set<ndn::Name> returnPrefixes;
  const auto makeRound = [&](std::size_t roundIndex) {
    auto dispatchDirection = makeMoeTransportDirection(
      mainProvider.getName(), profile.userIdentity, requestId.toUri(), planDigest,
      groupId, epoch, capability.operation(2 * roundIndex), "main", 0, "remote",
      "expert_dispatch", dispatchTensorDigest, dispatchLayout, returnLayout,
      dispatchManifestDigest, {"selected_expert_ids", "shared_activation"},
      capability, dispatchManifestGeometry);
    auto returnDirection = makeMoeTransportDirection(
      remoteProvider.getName(), profile.userIdentity, requestId.toUri(),
      planDigest, groupId, epoch, capability.operation(2 * roundIndex + 1),
      "remote", 1, "main", "expert_return", returnTensorDigest, returnLayout,
      dispatchLayout, returnManifestDigest,
      {"expert_output_ids", "expert_output_rows"}, capability,
      returnManifestGeometry);
    const ndn::Name dispatchName(dispatchDirection.edge.plannedDataName);
    const ndn::Name returnName(returnDirection.edge.plannedDataName);
    BOOST_REQUIRE(mainProducerPrefix.isPrefixOf(dispatchName));
    BOOST_REQUIRE(remoteProducerPrefix.isPrefixOf(returnName));
    BOOST_REQUIRE(!dispatchName.isPrefixOf(returnName));
    BOOST_REQUIRE(!returnName.isPrefixOf(dispatchName));
    const bool newDispatch = dispatchPrefixes.insert(dispatchName).second;
    const bool newReturn = returnPrefixes.insert(returnName).second;
    BOOST_REQUIRE(newDispatch);
    BOOST_REQUIRE(newReturn);
    return MoeRoundDirections{std::move(dispatchDirection), std::move(returnDirection)};
  };
  // The peer stream has one block in flight. Construct large direction
  // descriptors only when that block is received, keeping exact name uniqueness.
  std::vector<MoeRoundDirections> roundDirections;
  if (!peerRelayMode) {
    roundDirections.reserve(plannedRoundCount);
    for (std::size_t index = 0; index < plannedRoundCount; ++index)
      roundDirections.push_back(makeRound(index));
  }
  std::optional<MoeRoundDirections> peerRound;
  const auto matchesAuthorizedPrefix =
    [](const ndn::Name& name, const std::set<ndn::Name>& prefixes) {
      const auto it = prefixes.upper_bound(name);
      return it != prefixes.begin() && std::prev(it)->isPrefixOf(name);
    };

  // These objects are declared before the real faces so that the faces and
  // their callbacks are destroyed first. The real mode shares one io_context
  // and pumps it only from this test thread.
  std::unique_ptr<ndn_service_framework::test::IsolatedTestTrust> relayTrust;
  std::unique_ptr<boost::asio::io_context> probeIo;
  RelayWireObserver relayWireObserver;
  bool mainRegistered = false;
  bool remoteRegistered = false;
  std::string mainRegistrationError;
  std::string remoteRegistrationError;
  std::size_t dispatchDataFromNfd = 0;
  std::size_t returnDataFromNfd = 0;
  std::unique_ptr<ndn::Face> mainRealFace;
  std::unique_ptr<ndn::Face> remoteRealFace;
  std::unique_ptr<ServiceProvider> directMainProvider;
  std::unique_ptr<ServiceProvider> directRemoteProvider;
  ndn::ScopedRegisteredPrefixHandle mainRegistration;
  ndn::ScopedRegisteredPrefixHandle remoteRegistration;

  MoeNDNProbe dispatchProbe;
  MoeNDNProbe returnProbe;
  ndn::signal::ScopedConnection dispatchInterest;
  ndn::signal::ScopedConnection dispatchData;
  ndn::signal::ScopedConnection returnInterest;
  ndn::signal::ScopedConnection returnData;

  const auto pumpProbeOnce = [&] {
    if (!probeIo)
      return;
    if (probeIo->stopped())
      probeIo->restart();
    probeIo->run_for(std::chrono::milliseconds(5));
  };

  if (!realTransport) {
    dispatchInterest = remoteFace.onSendInterest.connect(
      [&](const ndn::Interest& interest) {
        if (!matchesAuthorizedPrefix(interest.getName(), dispatchPrefixes))
          return;
        dispatchProbe.noteInterest(interest);
        mainFace.receive(interest);
      });
    dispatchData = mainFace.onSendData.connect(
      [&](const ndn::Data& data) {
        if (!matchesAuthorizedPrefix(data.getName(), dispatchPrefixes))
          return;
        dispatchProbe.noteData(data);
        remoteFace.receive(data);
      });
    returnInterest = mainFace.onSendInterest.connect(
      [&](const ndn::Interest& interest) {
        if (!matchesAuthorizedPrefix(interest.getName(), returnPrefixes))
          return;
        returnProbe.noteInterest(interest);
        remoteFace.receive(interest);
      });
    returnData = remoteFace.onSendData.connect(
      [&](const ndn::Data& data) {
        if (!matchesAuthorizedPrefix(data.getName(), returnPrefixes))
          return;
        returnProbe.noteData(data);
        mainFace.receive(data);
      });
  }
  else if (relayMode) {
    probeIo = std::make_unique<boost::asio::io_context>();
    const auto socketPath = [](const char* value) {
      std::string path(value);
      const std::string uriPrefix = "unix://";
      if (path.compare(0, uriPrefix.size(), uriPrefix) == 0)
        path.erase(0, uriPrefix.size());
      return path;
    };

    auto& keyChain = environment.keyChain();
    const auto& pib = keyChain.getPib();
    const auto aaCert =
      pib.getIdentity(profile.attributeAuthority).getDefaultKey().getDefaultCertificate();
    const auto mainRsaCert =
      pib.getIdentity(mainProvider.getName())
         .getKey(mainProvider.getSigningKeyName())
         .getCertificate(mainProvider.getSigningCertificateName());
    const auto remoteRsaCert =
      pib.getIdentity(remoteProvider.getName())
         .getKey(remoteProvider.getSigningKeyName())
         .getCertificate(remoteProvider.getSigningCertificateName());
    const auto mainEcCert = keyChain
      .createKey(pib.getIdentity(mainProvider.getName()), ndn::EcKeyParams())
      .getDefaultCertificate();
    const auto remoteEcCert = keyChain
      .createKey(pib.getIdentity(remoteProvider.getName()), ndn::EcKeyParams())
      .getDefaultCertificate();

    const std::string relayTrustRules =
      "rule\n"
      "{\n"
      "  id \"spec282 relay main producer data\"\n"
      "  for data\n"
      "  filter { type name name \"" + mainProvider.getName().toUri() +
      "\" relation is-prefix-of }\n"
      "  checker\n"
      "  {\n"
      "    type customized\n"
      "    sig-type ecdsa-sha256\n"
      "    key-locator\n"
      "    {\n"
      "      type name\n"
      "      hyper-relation\n"
      "      {\n"
      "        k-regex \"^(<>*)<KEY|8=KEY><>{1,3}$\"\n"
      "        k-expand \"\\\\1\"\n"
      "        h-relation is-prefix-of\n"
      "        p-regex \"^(<>*)$\"\n"
      "        p-expand \"\\\\1\"\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "}\n"
      "rule\n"
      "{\n"
      "  id \"spec282 relay remote producer data\"\n"
      "  for data\n"
      "  filter { type name name \"" + remoteProvider.getName().toUri() +
      "\" relation is-prefix-of }\n"
      "  checker\n"
      "  {\n"
      "    type customized\n"
      "    sig-type ecdsa-sha256\n"
      "    key-locator\n"
      "    {\n"
      "      type name\n"
      "      hyper-relation\n"
      "      {\n"
      "        k-regex \"^(<>*)<KEY|8=KEY><>{1,3}$\"\n"
      "        k-expand \"\\\\1\"\n"
      "        h-relation is-prefix-of\n"
      "        p-regex \"^(<>*)$\"\n"
      "        p-expand \"\\\\1\"\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "}\n"
      "rule\n"
      "{\n"
      "  id \"spec282 relay aa data\"\n"
      "  for data\n"
      "  filter { type name name \"" + profile.attributeAuthority.toUri() +
      "\" relation is-prefix-of }\n"
      "  checker\n"
      "  {\n"
      "    type customized\n"
      "    sig-type rsa-sha256\n"
      "    key-locator\n"
      "    {\n"
      "      type name\n"
      "      hyper-relation\n"
      "      {\n"
      "        k-regex \"^(<>*)<KEY|8=KEY><>{1,3}$\"\n"
      "        k-expand \"\\\\1\"\n"
      "        h-relation is-prefix-of\n"
      "        p-regex \"^(<>*)$\"\n"
      "        p-expand \"\\\\1\"\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "}\n"
      "rule\n"
      "{\n"
      "  id \"spec282 relay command interests\"\n"
      "  for interest\n"
      "  filter { type name regex ^<>*$ }\n"
      "  checker\n"
      "  {\n"
      "    type customized\n"
      "    sig-type ecdsa-sha256\n"
      "    key-locator { type name regex ^<>*$ }\n"
      "  }\n"
      "}\n";
    relayTrust = std::make_unique<ndn_service_framework::test::IsolatedTestTrust>(
      std::initializer_list<ndn::security::Certificate>{mainEcCert, remoteEcCert, aaCert},
      relayTrustRules);

    const auto aaResponder = [&](const ndn::Block& wire) -> std::optional<ndn::Block> {
      const auto netBlock = unwrapNetworkBlock(wire);
      if (!netBlock || netBlock->type() != ndn::tlv::Interest) {
        return std::nullopt;
      }
      ndn::Interest interest(*netBlock);
      if (!profile.attributeAuthority.isPrefixOf(interest.getName())) {
        return std::nullopt;
      }
      if (const auto reply = environment.answerAttributeAuthorityInterestForTest(interest)) {
        return reply->wireEncode();
      }
      return std::nullopt;
    };

    // Without NFD, nobody answers the Prefix registration commands the two
    // faces send.  Answer them locally with an OK ControlResponse, in the same
    // shape the unit fixtures use for a fake RIB.
    const auto managementResponder = [&](const ndn::Block& wire) -> std::optional<ndn::Block> {
      if (auto reply = aaResponder(wire)) {
        return reply;
      }
      const auto netBlock = unwrapNetworkBlock(wire);
      if (!netBlock || netBlock->type() != ndn::tlv::Interest) {
        return std::nullopt;
      }
      ndn::Interest interest(*netBlock);
      if (!ndn::Name("/localhost/nfd").isPrefixOf(interest.getName())) {
        return std::nullopt;
      }
      ndn::nfd::ControlParameters parameters;
      if (interest.getName().size() > 4) {
        try {
          parameters = ndn::nfd::ControlParameters(interest.getName()[4].blockFromValue());
        }
        catch (const std::exception&) {
          parameters = ndn::nfd::ControlParameters();
        }
      }
      parameters.setFaceId(100).setOrigin(ndn::nfd::ROUTE_ORIGIN_APP);
      if (interest.getName().size() > 3 &&
          interest.getName()[3] == ndn::name::Component("register")) {
        parameters.setCost(0);
      }
      ndn::nfd::ControlResponse response(200, "OK");
      response.setBody(parameters.wireEncode());
      auto data = std::make_shared<ndn::Data>(interest.getName());
      data->setContent(response.wireEncode());
      keyChain.sign(*data, ndn::security::signingWithSha256());
      return data->wireEncode();
    };

    using LocalBlockResponder =
      std::function<std::optional<ndn::Block>(const ndn::Block&)>;
    std::shared_ptr<ndn::Transport> mainTransport;
    std::shared_ptr<ndn::Transport> remoteTransport;
    std::function<void(LocalBlockResponder)> setMainResponder;
    std::function<void(LocalBlockResponder)> setRemoteResponder;
    if (directUnixConfigured) {
      int roleSockets[2] = {-1, -1};
      BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, roleSockets), 0);
      auto mainDirect = std::make_shared<DirectUnixTransport>(
        roleSockets[0],
        [&](const ndn::Block& wire) { relayWireObserver.recordMainSend(wire); },
        [&](const ndn::Block& wire) { relayWireObserver.recordMainReceive(wire); });
      auto remoteDirect = std::make_shared<DirectUnixTransport>(
        roleSockets[1],
        [&](const ndn::Block& wire) { relayWireObserver.recordRemoteSend(wire); },
        [&](const ndn::Block& wire) { relayWireObserver.recordRemoteReceive(wire); });
      setMainResponder = [mainDirect](LocalBlockResponder responder) {
        mainDirect->setLocalResponder(std::move(responder));
      };
      setRemoteResponder = [remoteDirect](LocalBlockResponder responder) {
        remoteDirect->setLocalResponder(std::move(responder));
      };
      mainTransport = mainDirect;
      remoteTransport = remoteDirect;
    }
    else {
      auto mainUnix = std::make_shared<ObservingUnixTransport>(
        socketPath(mainSocketValue),
        [&](const ndn::Block& wire) { relayWireObserver.recordMainSend(wire); },
        [&](const ndn::Block& wire) { relayWireObserver.recordMainReceive(wire); });
      auto remoteUnix = std::make_shared<ObservingUnixTransport>(
        socketPath(remoteSocketValue),
        [&](const ndn::Block& wire) { relayWireObserver.recordRemoteSend(wire); },
        [&](const ndn::Block& wire) { relayWireObserver.recordRemoteReceive(wire); });
      setMainResponder = [mainUnix](LocalBlockResponder responder) {
        mainUnix->setLocalResponder(std::move(responder));
      };
      setRemoteResponder = [remoteUnix](LocalBlockResponder responder) {
        remoteUnix->setLocalResponder(std::move(responder));
      };
      mainTransport = mainUnix;
      remoteTransport = remoteUnix;
    }
    const LocalBlockResponder baseResponder =
      directUnixConfigured ? LocalBlockResponder(managementResponder)
                           : LocalBlockResponder(aaResponder);
    setMainResponder(baseResponder);
    setRemoteResponder(baseResponder);

    mainRealFace = std::make_unique<ndn::Face>(mainTransport, *probeIo, keyChain);
    remoteRealFace = std::make_unique<ndn::Face>(remoteTransport, *probeIo, keyChain);

    directMainProvider = std::make_unique<ServiceProvider>(
      ServiceProvider::LocalMockTag{}, *mainRealFace, profile.groupPrefix,
      mainRsaCert, mainEcCert, aaCert, relayTrust->schemaPath());
    directMainProvider->useSigningKeyChainForTest(keyChain);
    directMainProvider->installLocalMockDataIngressForTest();

    directRemoteProvider = std::make_unique<ServiceProvider>(
      ServiceProvider::LocalMockTag{}, *remoteRealFace, profile.groupPrefix,
      remoteRsaCert, remoteEcCert, aaCert, relayTrust->schemaPath());
    directRemoteProvider->useSigningKeyChainForTest(keyChain);
    directRemoteProvider->installLocalMockDataIngressForTest();

    mainRegistration = ndn::ScopedRegisteredPrefixHandle(
      mainRealFace->registerPrefix(
        mainProducerPrefix,
        [&](const ndn::Name&) { mainRegistered = true; },
        [&](const ndn::Name&, const std::string& reason) {
          mainRegistrationError = reason;
        },
        ndn::security::signingByCertificate(mainEcCert),
        ndn::nfd::ROUTE_FLAG_CHILD_INHERIT));
    remoteRegistration = ndn::ScopedRegisteredPrefixHandle(
      remoteRealFace->registerPrefix(
        remoteProducerPrefix,
        [&](const ndn::Name&) { remoteRegistered = true; },
        [&](const ndn::Name&, const std::string& reason) {
          remoteRegistrationError = reason;
        },
        ndn::security::signingByCertificate(remoteEcCert),
        ndn::nfd::ROUTE_FLAG_CHILD_INHERIT));

    const auto registrationDeadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
    const auto relayBootstrapReady = [&] {
      return mainRegistered && remoteRegistered &&
             directMainProvider->isNacProducerReadyForTest() &&
             directMainProvider->isNacConsumerReadyForTest() &&
             directRemoteProvider->isNacProducerReadyForTest() &&
             directRemoteProvider->isNacConsumerReadyForTest();
    };
    while (!relayBootstrapReady() &&
           std::chrono::steady_clock::now() < registrationDeadline) {
      pumpProbeOnce();
    }
    setMainResponder({});
    setRemoteResponder({});
    BOOST_REQUIRE_MESSAGE(
      mainRegistered,
      "main NFD endpoint registration did not succeed within 10s: "
        << mainRegistrationError);
    BOOST_REQUIRE_MESSAGE(
      remoteRegistered,
      "remote NFD endpoint registration did not succeed within 10s: "
        << remoteRegistrationError);
    BOOST_REQUIRE_MESSAGE(
      relayBootstrapReady(),
      "direct NFD relay provider NAC-ABE bootstrap did not complete within 10s");
  }
  else {
    probeIo = std::make_unique<boost::asio::io_context>();
    const auto socketPath = [](const char* value) {
      std::string path(value);
      const std::string uriPrefix = "unix://";
      if (path.compare(0, uriPrefix.size(), uriPrefix) == 0)
        path.erase(0, uriPrefix.size());
      return path;
    };
    mainRealFace = std::make_unique<ndn::Face>(
      std::make_shared<ndn::UnixTransport>(
        socketPath(mainSocketValue)),
      *probeIo, environment.keyChain());
    remoteRealFace = std::make_unique<ndn::Face>(
      std::make_shared<ndn::UnixTransport>(
        socketPath(remoteSocketValue)),
      *probeIo, environment.keyChain());

    // Each Producer registers its tensor namespace once on its local NFD.
    // The filter admits only exact authorized per-round object prefixes, so a
    // wider registration cannot route unrelated Data into the Provider face.
    // Registration commands are signed by the fixture-owned Producer
    // certificate; no external credential or trust-any path is introduced.
    mainRegistration = ndn::ScopedRegisteredPrefixHandle(
      mainRealFace->setInterestFilter(
        mainProducerPrefix,
        [&](const ndn::InterestFilter&, const ndn::Interest& interest) {
          if (!matchesAuthorizedPrefix(interest.getName(), dispatchPrefixes))
            return;
          mainFace.receive(interest);
        },
        [&](const ndn::Name&) { mainRegistered = true; },
        [&](const ndn::Name&, const std::string& reason) {
          mainRegistrationError = reason;
        },
        ndn::security::signingByCertificate(
          mainProvider.getSigningCertificateName()),
        ndn::nfd::ROUTE_FLAG_CHILD_INHERIT));
    remoteRegistration = ndn::ScopedRegisteredPrefixHandle(
      remoteRealFace->setInterestFilter(
        remoteProducerPrefix,
        [&](const ndn::InterestFilter&, const ndn::Interest& interest) {
          if (!matchesAuthorizedPrefix(interest.getName(), returnPrefixes))
            return;
          remoteFace.receive(interest);
        },
        [&](const ndn::Name&) { remoteRegistered = true; },
        [&](const ndn::Name&, const std::string& reason) {
          remoteRegistrationError = reason;
        },
        ndn::security::signingByCertificate(
          remoteProvider.getSigningCertificateName()),
        ndn::nfd::ROUTE_FLAG_CHILD_INHERIT));

    const auto registrationDeadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((!mainRegistered || !remoteRegistered) &&
           std::chrono::steady_clock::now() < registrationDeadline) {
      pumpProbeOnce();
    }
    BOOST_REQUIRE_MESSAGE(
      mainRegistered,
      "main NFD endpoint registration did not succeed within 10s: "
        << mainRegistrationError);
    BOOST_REQUIRE_MESSAGE(
      remoteRegistered,
      "remote NFD endpoint registration did not succeed within 10s: "
        << remoteRegistrationError);

    dispatchInterest = remoteFace.onSendInterest.connect(
      [&](const ndn::Interest& interest) {
        if (!matchesAuthorizedPrefix(interest.getName(), dispatchPrefixes))
          return;
        dispatchProbe.noteInterest(interest);
        remoteRealFace->expressInterest(
          interest,
          [&](const ndn::Interest&, const ndn::Data& data) {
            ++dispatchDataFromNfd;
            remoteFace.receive(data);
          },
          [&](const ndn::Interest&, const ndn::lp::Nack& nack) {
            remoteFace.receive(nack);
          },
          [&](const ndn::Interest&) {
            // The production prefetch owns the bounded fetch deadline.
          });
      });
    dispatchData = mainFace.onSendData.connect(
      [&](const ndn::Data& data) {
        if (!matchesAuthorizedPrefix(data.getName(), dispatchPrefixes))
          return;
        dispatchProbe.noteData(data);
        mainRealFace->put(data);
      });
    returnInterest = mainFace.onSendInterest.connect(
      [&](const ndn::Interest& interest) {
        if (!matchesAuthorizedPrefix(interest.getName(), returnPrefixes))
          return;
        returnProbe.noteInterest(interest);
        mainRealFace->expressInterest(
          interest,
          [&](const ndn::Interest&, const ndn::Data& data) {
            ++returnDataFromNfd;
            mainFace.receive(data);
          },
          [&](const ndn::Interest&, const ndn::lp::Nack& nack) {
            mainFace.receive(nack);
          },
          [&](const ndn::Interest&) {
            // The production prefetch owns the bounded fetch deadline.
          });
      });
    returnData = remoteFace.onSendData.connect(
      [&](const ndn::Data& data) {
        if (!matchesAuthorizedPrefix(data.getName(), returnPrefixes))
          return;
        returnProbe.noteData(data);
        remoteRealFace->put(data);
      });
  }

  auto& activeMainProvider =
    (realTransport && relayMode) ? *directMainProvider : mainProvider;
  auto& activeRemoteProvider =
    (realTransport && relayMode) ? *directRemoteProvider : remoteProvider;

  ServiceProvider::CollaborationAssignment mainAssignment;
  mainAssignment.role = "main";
  mainAssignment.service = profile.serviceName;
  // Use the same finite lifetime for both selected roles and the capability.
  const auto workDeadline = std::chrono::steady_clock::now() +
    std::chrono::milliseconds(relayMode ? MOE_RELAY_HARD_DEADLINE_MS : 90000);
  mainAssignment.workDeadline = workDeadline;
  mainAssignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationContext mainContext(
    activeMainProvider, profile.userIdentity, requestId, RequestMessage(),
    mainAssignment);
  ServiceProvider::CollaborationAssignment remoteAssignment;
  remoteAssignment.role = "remote";
  remoteAssignment.service = profile.serviceName;
  remoteAssignment.workDeadline = workDeadline;
  remoteAssignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationContext remoteContext(
    activeRemoteProvider, profile.userIdentity, requestId, RequestMessage(),
    remoteAssignment);

  ProviderRoleWorker::DependencyReadySubmitter relayReadySubmitter;
  if (realTransport && relayMode) {
    relayReadySubmitter = [&](ProviderRoleWorker::DependencyReadyTask task) {
      if (!probeIo || !task.run) {
        return false;
      }
      boost::asio::post(*probeIo, std::move(task.run));
      return true;
    };
  }
  // Diagnostic only: NDNSF_MOE_PROBE_STATISTICS_DUMP attaches request-work
  // statistics (and transfer observations) to both roles so one run can
  // decompose an exchange into framework phases. Unset keeps the probe's
  // default behaviour byte for byte.
  const bool dumpWork = std::getenv("NDNSF_MOE_PROBE_STATISTICS_DUMP") != nullptr;
  std::shared_ptr<NativeWorkStatistics> mainWork;
  std::shared_ptr<NativeWorkStatistics> remoteWork;
  if (dumpWork) {
    mainWork = std::make_shared<NativeWorkStatistics>();
    remoteWork = std::make_shared<NativeWorkStatistics>();
  }
  NdnsfCollaborationDependencyIo mainIo(
    mainContext, 5000, MOE_SEGMENT_BYTES, 60000, mainCoordinator, nullptr,
    1, mainWork, 0, nullptr, relayReadySubmitter,
    dumpWork || !(realTransport && relayMode));
  NdnsfCollaborationDependencyIo remoteIo(
    remoteContext, 5000, MOE_SEGMENT_BYTES, 60000, remoteCoordinator, nullptr,
    1, remoteWork, 0, nullptr, relayReadySubmitter,
    dumpWork || !(realTransport && relayMode));

  const auto dumpWorkStatistics = [&] {
    if (!dumpWork) {
      return;
    }
    for (const auto& entry : {std::pair<const char*,
                                        std::shared_ptr<NativeWorkStatistics>>{
                                "main", mainWork},
                              std::pair<const char*,
                                        std::shared_ptr<NativeWorkStatistics>>{
                                "remote", remoteWork}}) {
      if (!entry.second) {
        continue;
      }
      const auto snapshot = entry.second->snapshot();
      for (const auto& [name, phase] : snapshot.phases) {
        std::cout << "NDNSF_MOE_PROBE_WORK_PHASE role=" << entry.first
                  << " name=" << name
                  << " kind=" << static_cast<int>(phase.kind)
                  << " calls=" << phase.calls
                  << " exclusiveWallMs=" << phase.exclusiveWallNs / 1e6
                  << " exclusiveThreadCpuMs="
                  << (phase.exclusiveThreadCpuNs
                          ? static_cast<double>(*phase.exclusiveThreadCpuNs) / 1e6
                          : -1.0)
                  << std::endl;
      }
      for (const auto& [epoch, phases] : snapshot.epochPhases) {
        for (const auto& [name, phase] : phases) {
          std::cout << "NDNSF_MOE_PROBE_WORK_EPOCH_PHASE role=" << entry.first
                    << " epoch=" << epoch << " name=" << name
                    << " calls=" << phase.calls
                    << " exclusiveWallMs=" << phase.exclusiveWallNs / 1e6
                    << std::endl;
        }
      }
      for (const auto& [name, count] : snapshot.counts) {
        std::cout << "NDNSF_MOE_PROBE_WORK_COUNT role=" << entry.first
                  << " name=" << name << " value=" << count << std::endl;
      }
      for (const auto& transfer : snapshot.transfers) {
        std::cout << "NDNSF_MOE_PROBE_WORK_TRANSFER role=" << entry.first
                  << " direction=" << transfer.direction
                  << " phase=" << transfer.phase
                  << " tensorBytes=" << transfer.tensorBytes
                  << " encodedBytes=" << transfer.encodedPayloadBytes
                  << " wireBytes=" << (transfer.wireBytes ? *transfer.wireBytes : 0)
                  << " interests="
                  << (transfer.interestCount ? *transfer.interestCount : 0)
                  << " retries=" << (transfer.retryCount ? *transfer.retryCount : 0)
                  << " startToAdmitMs="
                  << (transfer.admittedSteadyNs - transfer.startedSteadyNs) / 1e6
                  << " admitToReadyMs="
                  << (transfer.readySteadyNs
                          ? (*transfer.readySteadyNs - transfer.admittedSteadyNs) / 1e6
                          : -1.0)
                  << " startToFinishMs="
                  << (transfer.finishedSteadyNs - transfer.startedSteadyNs) / 1e6
                  << std::endl;
      }
    }
    std::cout << std::flush;
  };

  // Spec 285 exception, end to end: NDNSF_MOE_PROBE_MEMBER_MAC=1 gives both
  // roles the same session key (members travel with a per-object MAC);
  // =mismatch gives the consumer a different key, which must be rejected.
  const bool probeSaltMode = std::getenv("NDNSF_MOE_PROBE_MEMBER_MAC") != nullptr &&
    std::string(std::getenv("NDNSF_MOE_PROBE_MEMBER_MAC")) != "mismatch";
  if (const char* const macMode = std::getenv("NDNSF_MOE_PROBE_MEMBER_MAC")) {
    const auto key = std::make_shared<const std::vector<std::uint8_t>>(32, 0x5A);
    const auto other = std::make_shared<const std::vector<std::uint8_t>>(32, 0x3C);
    const bool mismatch = std::string(macMode) == "mismatch";
    const bool edgeSalt = std::string(macMode) == "edge";
    const bool memberOnly = std::string(macMode) == "memberonly";
    if (!memberOnly) {
      ndnsf::di::PrefetchWorkerOracle::setMemberSessionMacKey(mainIo, key);
      ndnsf::di::PrefetchWorkerOracle::setMemberSessionMacKey(remoteIo, mismatch ? other : key);
    }
    if (edgeSalt || memberOnly) {
      // Approved Spec 285 edge-salt exception: the manifest root is
      // authenticated with the per-object MAC too.
      mainIo.setSignaturePathOnly(false);
      remoteIo.setSignaturePathOnly(false);
      if (memberOnly) {
        ndnsf::di::PrefetchWorkerOracle::enableMemberOnly(mainIo);
        ndnsf::di::PrefetchWorkerOracle::enableMemberOnly(remoteIo);
      }
    }
  }

  const auto awaitFetch = [&](std::future<TensorBundle>& fetch,
                              const std::string& phase) {
    const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
    const auto ready = [&] {
      return fetch.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    };
    if (realTransport) {
      // The fixture's normal pump waits on each Face in turn. Poll the owned
      // contexts here so those fixed waits do not enter the link measurement.
      const auto poll = [](boost::asio::io_context& io) {
        if (io.stopped())
          io.restart();
        return io.poll();
      };
      if (relayMode) {
        auto spinUntil =
          std::chrono::steady_clock::now() + std::chrono::microseconds(200);
        while (!ready() && std::chrono::steady_clock::now() < deadline) {
          if (poll(*probeIo) != 0) {
            spinUntil =
              std::chrono::steady_clock::now() + std::chrono::microseconds(200);
          }
          else if (std::chrono::steady_clock::now() < spinUntil) {
            std::this_thread::yield();
          }
          else {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
          }
        }
      }
      else {
        auto spinUntil =
          std::chrono::steady_clock::now() + std::chrono::microseconds(200);
        while (!ready() && std::chrono::steady_clock::now() < deadline) {
          const auto net1 = poll(*probeIo);
          const auto providers =
            poll(mainFace.getIoContext()) + poll(remoteFace.getIoContext());
          const auto net2 = providers != 0 ? poll(*probeIo) : 0;
          if (net1 != 0 || providers != 0 || net2 != 0) {
            spinUntil =
              std::chrono::steady_clock::now() + std::chrono::microseconds(200);
          }
          else if (std::chrono::steady_clock::now() < spinUntil) {
            std::this_thread::yield();
          }
          else {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
          }
        }
      }
    }
    else {
      while (!ready() && std::chrono::steady_clock::now() < deadline)
        environment.pumpUntil(ready);
    }
    BOOST_REQUIRE_MESSAGE(
      fetch.wait_for(std::chrono::milliseconds(0)) ==
        std::future_status::ready,
      phase << " fetch did not complete within the bounded wait");
    return fetch.get();
  };

  // Real mode exercises Qwen4 hidden width. One row retains the original
  // tensors and operation geometry; batched rows send one activation row per
  // token, two expert IDs per row and two returned rows per activation.
  const auto repeatedRow = [width](const std::vector<float>& pattern) {
    std::vector<float> row;
    row.reserve(width);
    for (std::int64_t i = 0; i < width; ++i)
      row.push_back(pattern[i % pattern.size()]);
    return row;
  };

  std::vector<std::int64_t> selectedExpertIds;
  std::vector<float> activation;
  selectedExpertIds.reserve(rowCount * 2);
  activation.reserve(rowCount * static_cast<std::size_t>(width));
  for (std::size_t rowIndex = 0; rowIndex < rowCount; ++rowIndex) {
    // Alternate the expert order and vary each token's activation.
    const bool expertTwoFirst = rowIndex % 2 == 0;
    selectedExpertIds.push_back(expertTwoFirst ? 2 : 1);
    selectedExpertIds.push_back(expertTwoFirst ? 1 : 2);
    const float base = static_cast<float>(rowIndex + 1);
    const auto row = repeatedRow({base, base + 1.0F, base + 2.0F, base + 3.0F});
    activation.insert(activation.end(), row.begin(), row.end());
  }

  // The scratch experiment is optional and its CPU path is the independent
  // numeric oracle. Both references use the fixed IDs/activations created
  // above, so they are computed once before any timed transport round.
  std::unique_ptr<MoeProbeKernel> kernel;
  std::vector<float> kernelLocalRows;
  std::vector<float> kernelCpuRows;
  if (kernelRequested) {
    kernel = std::make_unique<MoeProbeKernel>(*kernelPath);
    const std::vector<std::int64_t> localExpertIds(rowCount, 0);
    kernelLocalRows.assign(rowCount * static_cast<std::size_t>(width), 0.0F);
    const auto localStatus = kernel->runCpu(
      localExpertIds.data(), 1, activation.data(), rowCount,
      static_cast<std::size_t>(width), kernelLocalRows.data());
    BOOST_REQUIRE_MESSAGE(
      localStatus == 0,
      "ndnsf_moe_probe_cpu (local expert 0) failed with status " << localStatus);
    BOOST_REQUIRE_MESSAGE(allFinite(kernelLocalRows),
                          "local expert 0 CPU reference is not finite");
    kernelCpuRows.assign(
      rowCount * 2 * static_cast<std::size_t>(width), 0.0F);
    const auto cpuStatus = kernel->runCpu(
      selectedExpertIds.data(), 2, activation.data(), rowCount,
      static_cast<std::size_t>(width), kernelCpuRows.data());
    BOOST_REQUIRE_MESSAGE(
      cpuStatus == 0,
      "ndnsf_moe_probe_cpu (remote experts) failed with status " << cpuStatus);
    BOOST_REQUIRE_MESSAGE(allFinite(kernelCpuRows),
                          "remote expert CPU reference is not finite");
  }

  const auto transportBytesForPayload = [](const std::vector<std::uint8_t>& payload) {
    const auto packed = tryPackTensorBundleForTransport(payload);
    return packed ? packed->size() : payload.size();
  };
  const auto expectedSegmentCountForPayload = [&](const std::vector<std::uint8_t>& payload) {
    return static_cast<std::size_t>(
      segmentCountForBytes(transportBytesForPayload(payload)));
  };
  const auto expectedSegmentCount = [&](const TensorBundle& bundle) {
    return expectedSegmentCountForPayload(bundle.payload);
  };
  const auto checkWireSnapshot = [&](const MoeNDNProbe::Snapshot& snapshot,
                                     const NativeTensorEndpointV3& endpoint,
                                     std::size_t expectedSegments,
                                     const ndn::Name& producerCertificate,
                                     const std::string& direction) {
    // Counts follow the exact wire payload and the native 7000-byte segment
    // geometry, never the intercepted Data vector. Manifest mode seals the
    // raw source count rather than the packed transport size.
    const auto manifest = endpoint.segmentManifest;
    const bool memberOnly =
      std::getenv("NDNSF_MOE_PROBE_MEMBER_MAC") != nullptr &&
      std::string(std::getenv("NDNSF_MOE_PROBE_MEMBER_MAC")) == "memberonly";
    const auto expectedPages = (manifest && !memberOnly)
      ? SegmentManifestVerifier::pageCountFor(static_cast<std::uint32_t>(expectedSegments)) : 0U;
    const auto expectedData = (memberOnly ? 0 : 1 + expectedPages) + expectedSegments;
    const ndn::Name objectPrefix(tensorObjectNamePrefix(endpoint));
    const ndn_service_framework::SegmentManifestScope manifestScope{
      ndn::Name(endpoint.producerNamespace), objectPrefix};
    BOOST_TEST_MESSAGE(direction << " exact Interests="
                       << snapshot.interests.size() << ", exact Data="
                       << snapshot.data.size() << ", exact Data wire bytes="
                       << snapshot.dataWireBytes);
    std::set<ndn::Name> expectedNames;
    if (!memberOnly) {
      expectedNames.emplace(manifestScope.rootName());
      for (std::uint32_t page = 0; page < expectedPages; ++page)
        expectedNames.emplace(manifestScope.pageName(page));
    }
    for (std::size_t index = 0; index < expectedSegments; ++index) {
      expectedNames.emplace(
        manifestScope.sourceName(static_cast<std::uint32_t>(index)));
    }
    const std::set<ndn::Name> observedData(snapshot.data.begin(),
                                           snapshot.data.end());
    BOOST_CHECK_MESSAGE(observedData == expectedNames,
                        direction << " observed unexpected exact Data names");
    BOOST_CHECK_EQUAL(observedData.size(), expectedData);
    // The same Data may be observed more than once (for example a re-fetch on
    // the edge-salt path), so the unique set above is the acceptance check.
    BOOST_CHECK_GE(snapshot.data.size(), expectedData);
    BOOST_CHECK_GT(snapshot.dataWireBytes, 0U);
    BOOST_CHECK_LE(snapshot.largestDataWireBytes, ndn::MAX_NDN_PACKET_SIZE);
    for (const auto& name : snapshot.data) {
      BOOST_CHECK_MESSAGE(objectPrefix.isPrefixOf(name),
                          direction << " Data is outside its producer prefix");
    }

    const std::set<ndn::Name> observedInterests(snapshot.interests.begin(),
                                                snapshot.interests.end());
    auto expectedInterests = expectedNames;
    if (memberOnly) {
      // Without a signed root the consumer does not know a member's full
      // digest before requesting it; member Interests carry the bare exact
      // Data name, and each Data is admitted by its per-object MAC.
      expectedInterests = expectedNames;
      for (const auto& packet : snapshot.observations) {
        BOOST_CHECK_EQUAL(packet.signatureType, ndn::tlv::SignatureHmacWithSha256);
        BOOST_CHECK_EQUAL(packet.fullName.getPrefix(-1), packet.name);
        BOOST_CHECK(packet.fullName.at(-1).isImplicitSha256Digest());
      }
    }
    else if (manifest) {
      expectedInterests = {manifestScope.rootName()};
      for (const auto& packet : snapshot.observations) {
        // All Data have an implicit full-name digest. Only the root Interest
        // uses the bare Data name because its digest is not known yet.
        BOOST_CHECK_EQUAL(packet.fullName.getPrefix(-1), packet.name);
        BOOST_CHECK(packet.fullName.at(-1).isImplicitSha256Digest());
        // The edge salt may come from the environment or from the capability,
        // so the expected shape follows the packets actually observed.
        const bool saltShape =
          probeSaltMode || packet.signatureType == ndn::tlv::SignatureHmacWithSha256;
        if (saltShape) {
          // Edge salt: every packet, root included, carries its per-object MAC.
          BOOST_CHECK_EQUAL(packet.signatureType, ndn::tlv::SignatureHmacWithSha256);
        }
        else if (packet.name == manifestScope.rootName()) {
          BOOST_CHECK_NE(packet.signatureType, ndn::tlv::DigestSha256);
          BOOST_CHECK(packet.hasKeyLocator);
          BOOST_CHECK_EQUAL(packet.keyLocatorType, ndn::tlv::Name);
          BOOST_CHECK_EQUAL(packet.keyLocatorName, producerCertificate);
        }
        else {
          BOOST_CHECK_EQUAL(packet.signatureType, ndn::tlv::DigestSha256);
          BOOST_CHECK(!packet.hasKeyLocator);
        }
        if (packet.name != manifestScope.rootName()) {
          expectedInterests.emplace(packet.fullName);
        }
      }
    }
    BOOST_CHECK_MESSAGE(observedInterests == expectedInterests,
                        direction << " observed unexpected exact Interest names");
    BOOST_CHECK_GE(snapshot.interests.size(), expectedData);
    BOOST_CHECK_LE(snapshot.interests.size(), 2 * expectedData);
    for (const auto& name : snapshot.interests) {
      BOOST_CHECK_MESSAGE(objectPrefix.isPrefixOf(name),
                          direction << " Interest is outside its object prefix");
    }
    return expectedData;
  };
  const auto checkWire = [&](const MoeNDNProbe& probe,
                             const NativeTensorEndpointV3& endpoint,
                             const TensorBundle& bundle,
                             const ndn::Name& producerCertificate,
                             const std::string& direction) {
    return checkWireSnapshot(
      probe.snapshot(), endpoint, expectedSegmentCount(bundle),
      producerCertificate, direction);
  };

  const std::string sessionId = "session-spec282-moe";
  std::size_t overallDispatchData = 0;
  std::size_t overallReturnData = 0;
  std::size_t overallDispatchInterests = 0;
  std::size_t overallReturnInterests = 0;
  std::size_t overallDispatchDataFromNfd = 0;
  std::size_t overallReturnDataFromNfd = 0;
  std::size_t expectedDispatchData = 0;
  std::size_t expectedReturnData = 0;
  std::size_t relayCompleted = 0;

  if (relayMode) {
    using Relay = ndn_service_framework::test::SparseExpertRelay;
    // One blocking frame in flight per logical Provider. The relay owns both
    // private backend streams; dispatch and return still use the production
    // bounded signed-root dependency IO created above. Fixture admission is a
    // directly installed capability, not production Selection, so this proves
    // the transport and handoff rather than participant selection policy.
    std::unique_ptr<Relay> relayStorage;
    if (peerRelayMode) {
      relayStorage = std::make_unique<Relay>(
        relayMainFd, relayRemoteFd, peerMainFd, peerRemoteFd,
        std::chrono::seconds(180));
    }
    else {
      relayStorage = std::make_unique<Relay>(
        relayMainFd, relayRemoteFd, std::chrono::seconds(180));
    }
    Relay& relay = *relayStorage;

    struct RelayWireRecord
    {
      bool isReturn = false;
      std::size_t roundIndex = 0;
      double wallMs = 0.0;
      std::vector<std::uint8_t> bundlePayload;
      std::vector<ndn::Block> sentInterests;
      std::vector<ndn::Block> sentData;
      std::vector<ndn::Block> receivedData;
    };
    std::vector<RelayWireRecord> relayWireRecords;
    if (!peerRelayMode)
      relayWireRecords.reserve(2 * plannedRoundCount);

    const auto verifyRelayWire = [&](const RelayWireRecord& record,
                                      const MoeRoundDirections& directions) {
      const auto expectedSegments = probeManifest
        ? segmentCountForBytes(record.bundlePayload.size())
        : expectedSegmentCountForPayload(record.bundlePayload);
      const auto& authorizedPrefixes =
        record.isReturn ? returnPrefixes : dispatchPrefixes;
      MoeNDNProbe probe;
      for (const auto& rawWire : record.sentInterests) {
        const auto netBlock = unwrapNetworkBlock(rawWire);
        if (netBlock && netBlock->type() == ndn::tlv::Interest) {
          ndn::Interest interest(*netBlock);
          if (matchesAuthorizedPrefix(interest.getName(), authorizedPrefixes)) {
            probe.noteInterest(interest);
          }
        }
      }
      for (const auto& rawWire : record.sentData) {
        const auto netBlock = unwrapNetworkBlock(rawWire);
        if (netBlock && netBlock->type() == ndn::tlv::Data) {
          ndn::Data data(*netBlock);
          if (matchesAuthorizedPrefix(data.getName(), authorizedPrefixes)) {
            probe.noteData(data);
          }
        }
      }
      std::size_t observedFromNfd = 0;
      for (const auto& rawWire : record.receivedData) {
        const auto netBlock = unwrapNetworkBlock(rawWire);
        if (netBlock && netBlock->type() == ndn::tlv::Data) {
          ndn::Data data(*netBlock);
          if (matchesAuthorizedPrefix(data.getName(), authorizedPrefixes)) {
            ++observedFromNfd;
          }
        }
      }
      const auto snapshot = probe.takeSnapshot();
      if (!record.isReturn) {
        BOOST_REQUIRE_LE(expectedSegments, dispatchMaxSegments);
        if (!peerRelayMode)
          std::cout << "NDNSF_MOE_PROBE_DISPATCH_WALL_MS " << record.wallMs
                  << " mode=relay round=" << record.roundIndex << '\n';
        const auto& direction = directions.dispatch;
        const auto expectedData = checkWireSnapshot(
          snapshot, direction.endpoint, expectedSegments,
          activeMainProvider.getSigningCertificateName(),
          "relay dispatch " + std::to_string(record.roundIndex));
        expectedDispatchData += expectedData;
        overallDispatchData += snapshot.data.size();
        overallDispatchInterests += snapshot.interests.size();
        if (realTransport) {
          BOOST_CHECK_EQUAL(observedFromNfd, snapshot.data.size());
          overallDispatchDataFromNfd += observedFromNfd;
        }
      }
      else {
        BOOST_REQUIRE_LE(expectedSegments, returnMaxSegments);
        if (!peerRelayMode)
          std::cout << "NDNSF_MOE_PROBE_RETURN_WALL_MS " << record.wallMs
                  << " mode=relay round=" << record.roundIndex << '\n';
        const auto& direction = directions.returned;
        const auto expectedData = checkWireSnapshot(
          snapshot, direction.endpoint, expectedSegments,
          activeRemoteProvider.getSigningCertificateName(),
          "relay return " + std::to_string(record.roundIndex));
        expectedReturnData += expectedData;
        overallReturnData += snapshot.data.size();
        overallReturnInterests += snapshot.interests.size();
        if (realTransport) {
          BOOST_CHECK_EQUAL(observedFromNfd, snapshot.data.size());
          overallReturnDataFromNfd += observedFromNfd;
        }
      }
    };

    const auto copyFloat32Bytes = [](const float* values, std::size_t count) {
      std::vector<std::uint8_t> bytes(count * sizeof(float));
      if (count != 0)
        std::memcpy(bytes.data(), values, bytes.size());
      return bytes;
    };

    const auto dispatchRelayFrame =
      [&](std::size_t roundIndex, const Relay::Input& frame) {
        const auto& direction = roundDirections[roundIndex].dispatch;
        std::vector<ndn::Block> sentInterests;
        std::vector<ndn::Block> sentData;
        std::vector<ndn::Block> receivedData;
        sentInterests.reserve(8);
        sentData.reserve(8);
        receivedData.reserve(8);
        relayWireObserver.setActive(
          false, &sentInterests, &sentData, &receivedData);
        const auto clearObserver = ndn::make_scope_exit([&] {
          relayWireObserver.clear();
        });

        const std::vector<std::int64_t> ids(frame.expertIds.begin(),
                                            frame.expertIds.end());
        TensorBundle dispatchBundle = makeEncodedTensorBundle(
          direction.endpoint.tensorId,
          {NamedTensor{"selected_expert_ids", TensorElementType::Int64,
                       idShape, encodeInt64Values(ids)},
           NamedTensor{"shared_activation", TensorElementType::Float32,
                       activationShape,
                       copyFloat32Bytes(frame.activation.data(),
                                        frame.activation.size())}});
        BOOST_REQUIRE_LE(
          static_cast<std::uint64_t>(dispatchBundle.payload.size()),
          dispatchMaxBytes);

        const auto started = std::chrono::steady_clock::now();
        mainIo.publishOutput(sessionId, direction.edge, dispatchBundle);
        auto fetch = remoteIo.prefetchInput(sessionId, direction.edge);
        const auto admitted = awaitFetch(
          fetch, "relay expert dispatch " + std::to_string(roundIndex));
        const auto wallMs = std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - started).count();
        relayWireObserver.clear();

        const auto tensors = decodeTensorBundle(admitted.payload);
        BOOST_REQUIRE_EQUAL(tensors.size(), 2U);
        const auto& admittedIdsTensor =
          findTensor(tensors, "selected_expert_ids");
        const auto& admittedActivationTensor =
          findTensor(tensors, "shared_activation");
        BOOST_REQUIRE(admittedIdsTensor.shape == idShape);
        BOOST_REQUIRE(admittedActivationTensor.shape == activationShape);
        const auto admittedIds = decodeInt64Tensor(admittedIdsTensor);
        BOOST_REQUIRE(admittedIds == ids);
        BOOST_REQUIRE_EQUAL(admittedActivationTensor.payload.size(),
                            frame.activation.size() * sizeof(float));
        BOOST_REQUIRE(std::memcmp(admittedActivationTensor.payload.data(),
                                  frame.activation.data(),
                                  admittedActivationTensor.payload.size()) == 0);

        relayWireRecords.push_back(RelayWireRecord{
          false, roundIndex, wallMs, std::move(dispatchBundle.payload),
          std::move(sentInterests), std::move(sentData),
          std::move(receivedData)});

        Relay::Input admittedFrame;
        std::copy(admittedIds.begin(), admittedIds.end(),
                  admittedFrame.expertIds.begin());
        std::memcpy(admittedFrame.activation.data(),
                    admittedActivationTensor.payload.data(),
                    admittedActivationTensor.payload.size());
        return admittedFrame;
      };

    const auto returnRelayFrame =
      [&](std::size_t roundIndex, const Relay::Output& frame) {
        const auto& direction = roundDirections[roundIndex].returned;
        std::vector<ndn::Block> sentInterests;
        std::vector<ndn::Block> sentData;
        std::vector<ndn::Block> receivedData;
        sentInterests.reserve(8);
        sentData.reserve(8);
        receivedData.reserve(8);
        relayWireObserver.setActive(
          true, &sentInterests, &sentData, &receivedData);
        const auto clearObserver = ndn::make_scope_exit([&] {
          relayWireObserver.clear();
        });
        const std::vector<std::int64_t> ids(frame.expertIds.begin(),
                                            frame.expertIds.end());
        TensorBundle returnBundle = makeEncodedTensorBundle(
          direction.endpoint.tensorId,
          {NamedTensor{"expert_output_ids", TensorElementType::Int64,
                       idShape, encodeInt64Values(ids)},
           NamedTensor{"expert_output_rows", TensorElementType::Float32,
                       outputRowShape,
                       copyFloat32Bytes(frame.expertRows.data(),
                                        frame.expertRows.size())}});
        BOOST_REQUIRE_EQUAL(
          static_cast<std::uint64_t>(returnBundle.payload.size()),
          returnRawBytes);
        BOOST_REQUIRE_LE(
          static_cast<std::uint64_t>(returnBundle.payload.size()),
          returnMaxBytes);

        const auto started = std::chrono::steady_clock::now();
        remoteIo.publishOutput(sessionId, direction.edge, returnBundle);
        auto fetch = mainIo.prefetchInput(sessionId, direction.edge);
        const auto admitted = awaitFetch(
          fetch, "relay expert return " + std::to_string(roundIndex));
        const auto wallMs = std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - started).count();
        relayWireObserver.clear();

        const auto tensors = decodeTensorBundle(admitted.payload);
        BOOST_REQUIRE_EQUAL(tensors.size(), 2U);
        const auto& admittedIdsTensor =
          findTensor(tensors, "expert_output_ids");
        const auto& admittedRowsTensor =
          findTensor(tensors, "expert_output_rows");
        BOOST_REQUIRE(admittedIdsTensor.shape == idShape);
        BOOST_REQUIRE(admittedRowsTensor.shape == outputRowShape);
        const auto admittedIds = decodeInt64Tensor(admittedIdsTensor);
        BOOST_REQUIRE(admittedIds == ids);
        BOOST_REQUIRE_EQUAL(admittedRowsTensor.payload.size(),
                            frame.expertRows.size() * sizeof(float));
        BOOST_REQUIRE(std::memcmp(admittedRowsTensor.payload.data(),
                                  frame.expertRows.data(),
                                  admittedRowsTensor.payload.size()) == 0);

        relayWireRecords.push_back(RelayWireRecord{
          true, roundIndex, wallMs, std::move(returnBundle.payload),
          std::move(sentInterests), std::move(sentData),
          std::move(receivedData)});

        Relay::Output admittedFrame;
        std::copy(admittedIds.begin(), admittedIds.end(),
                  admittedFrame.expertIds.begin());
        std::memcpy(admittedFrame.expertRows.data(),
                    admittedRowsTensor.payload.data(),
                    admittedRowsTensor.payload.size());
        return admittedFrame;
      };

    // Block handlers: one block frame becomes one multi-row NDN exchange. The wire
    // bundles keep the sealed row-major layout, so the block's [expert][row]
    // contributions are transposed for the wire and back.
    const bool retirePeerOutputs = peerRelayMode && std::getenv("NDNSF_MOE_PROBE_MEMBER_MAC") &&
      std::string(std::getenv("NDNSF_MOE_PROBE_MEMBER_MAC")) == "memberonly";
    const auto dispatchRelayBlock =
      [&](std::size_t roundIndex, const Relay::BatchRequest& request) {
        if (peerRelayMode)
          peerRound = makeRound(roundIndex);
        auto& direction = peerRelayMode ? peerRound->dispatch : roundDirections.at(roundIndex).dispatch;
        const std::size_t relayCount = request.expertIds.size();
        const std::size_t relayRows = request.rowCount;
        const std::vector<std::int64_t> relayIdShape =
          batchRows ? std::vector<std::int64_t>{static_cast<std::int64_t>(relayRows),
                                                 static_cast<std::int64_t>(relayCount)}
                    : std::vector<std::int64_t>{static_cast<std::int64_t>(relayCount)};
        const std::vector<std::int64_t> relayActivationShape =
          {static_cast<std::int64_t>(relayRows), width};
        std::vector<std::int64_t> ids;
        ids.reserve(request.contributionRows());
        for (std::size_t row = 0; row < (request.isPrompt() ? 1 : relayRows); ++row)
          ids.insert(ids.end(), request.expertIds.begin(), request.expertIds.end());
        TensorBundle dispatchBundle = makeEncodedTensorBundle(
          direction.endpoint.tensorId,
          {NamedTensor{"selected_expert_ids", TensorElementType::Int64,
                       relayIdShape, encodeInt64Values(ids)},
           NamedTensor{"shared_activation", TensorElementType::Float32,
                       relayActivationShape,
                       copyFloat32Bytes(request.activations.data(),
                                        request.activations.size())}});
        direction.edge.expectedSegments =
          static_cast<std::size_t>(segmentCountForBytes(dispatchBundle.payload.size()));
        direction.edge.expectedBytes = dispatchBundle.payload.size();
        RelayWireRecord trace{};
        trace.isReturn = false;
        trace.roundIndex = roundIndex;
        if (peerRelayMode) {
          relayWireObserver.setActive(trace.isReturn, &trace.sentInterests,
                                      &trace.sentData, &trace.receivedData);
        }
        const auto clearObserver = ndn::make_scope_exit([&] { relayWireObserver.clear(); });
        mainIo.publishOutput(sessionId, direction.edge, dispatchBundle);
        auto fetch = remoteIo.prefetchInput(sessionId, direction.edge);
        const auto admitted = awaitFetch(fetch, "relay expert dispatch block");
        const auto tensors = decodeTensorBundle(admitted.payload);
        BOOST_REQUIRE_EQUAL(tensors.size(), 2U);
        const auto& admittedIdsTensor = findTensor(tensors, "selected_expert_ids");
        const auto& admittedActivationTensor =
          findTensor(tensors, "shared_activation");
        BOOST_REQUIRE(admittedIdsTensor.shape == relayIdShape);
        BOOST_REQUIRE(admittedActivationTensor.shape == relayActivationShape);
        BOOST_REQUIRE(decodeInt64Tensor(admittedIdsTensor) == ids);
        BOOST_REQUIRE_EQUAL(admittedActivationTensor.payload.size(),
                            request.activations.size() * sizeof(float));
        BOOST_REQUIRE(std::memcmp(admittedActivationTensor.payload.data(),
                                  request.activations.data(),
                                  admittedActivationTensor.payload.size()) == 0);
        Relay::BatchRequest admittedRequest;
        admittedRequest.rowCount = request.rowCount;
        admittedRequest.expertIds = request.expertIds;
        admittedRequest.activations.resize(request.activations.size());
        std::memcpy(admittedRequest.activations.data(),
                    admittedActivationTensor.payload.data(),
                    admittedActivationTensor.payload.size());
        if (peerRelayMode) {
          trace.bundlePayload.swap(dispatchBundle.payload);
          verifyRelayWire(trace, *peerRound);
          trace.bundlePayload.swap(dispatchBundle.payload);
        }
        if (retirePeerOutputs) {
          mainIo.retireSerialMemberOutput(direction.edge.collectiveOperationIndex);
          if (roundIndex == 0) {
            BOOST_CHECK_THROW(mainIo.publishOutput(sessionId, direction.edge, dispatchBundle),
                              std::logic_error);
          }
        }
        return admittedRequest;
      };

    const auto returnRelayBlock =
      [&](std::size_t roundIndex, const Relay::BatchResult& result,
          const Relay::BatchRequest& request) {
        auto& direction = peerRelayMode ? peerRound->returned : roundDirections.at(roundIndex).returned;
        const std::size_t experts = result.expertIds.size();
        const std::size_t rows = request.isPrompt() ? 1 : request.rowCount;
        const std::vector<std::int64_t> relayIdShape =
          batchRows ? std::vector<std::int64_t>{static_cast<std::int64_t>(rows),
                                                 static_cast<std::int64_t>(experts)}
                    : std::vector<std::int64_t>{static_cast<std::int64_t>(experts)};
        const std::vector<std::int64_t> relayOutputShape =
          batchRows ? std::vector<std::int64_t>{static_cast<std::int64_t>(rows),
                                                static_cast<std::int64_t>(experts), width}
                    : std::vector<std::int64_t>{static_cast<std::int64_t>(experts), width};
        std::vector<std::int64_t> ids;
        ids.reserve(rows * experts);
        for (std::size_t row = 0; row < rows; ++row)
          ids.insert(ids.end(), result.expertIds.begin(), result.expertIds.end());
        std::vector<float> wire(experts * rows * static_cast<std::size_t>(width));
        for (std::size_t expert = 0; expert < experts; ++expert)
          for (std::size_t row = 0; row < rows; ++row)
            std::memcpy(&wire[(row * experts + expert) * width],
                        &result.contributions[(expert * rows + row) * width],
                        static_cast<std::size_t>(width) * sizeof(float));
        TensorBundle returnBundle = makeEncodedTensorBundle(
          direction.endpoint.tensorId,
          {NamedTensor{"expert_output_ids", TensorElementType::Int64,
                       relayIdShape, encodeInt64Values(ids)},
           NamedTensor{"expert_output_rows", TensorElementType::Float32,
                       relayOutputShape, copyFloat32Bytes(wire.data(), wire.size())}});
        direction.edge.expectedSegments =
          static_cast<std::size_t>(segmentCountForBytes(returnBundle.payload.size()));
        direction.edge.expectedBytes = returnBundle.payload.size();
        RelayWireRecord trace{};
        trace.isReturn = true;
        trace.roundIndex = roundIndex;
        if (peerRelayMode) {
          relayWireObserver.setActive(trace.isReturn, &trace.sentInterests,
                                      &trace.sentData, &trace.receivedData);
        }
        const auto clearObserver = ndn::make_scope_exit([&] { relayWireObserver.clear(); });
        remoteIo.publishOutput(sessionId, direction.edge, returnBundle);
        auto fetch = mainIo.prefetchInput(sessionId, direction.edge);
        const auto admitted = awaitFetch(fetch, "relay expert return block");
        const auto tensors = decodeTensorBundle(admitted.payload);
        BOOST_REQUIRE_EQUAL(tensors.size(), 2U);
        const auto& admittedIdsTensor = findTensor(tensors, "expert_output_ids");
        const auto& admittedRowsTensor = findTensor(tensors, "expert_output_rows");
        BOOST_REQUIRE(admittedIdsTensor.shape == relayIdShape);
        BOOST_REQUIRE(admittedRowsTensor.shape == relayOutputShape);
        BOOST_REQUIRE(decodeInt64Tensor(admittedIdsTensor) == ids);
        BOOST_REQUIRE_EQUAL(admittedRowsTensor.payload.size(),
                            wire.size() * sizeof(float));
        BOOST_REQUIRE(std::memcmp(admittedRowsTensor.payload.data(), wire.data(),
                                  admittedRowsTensor.payload.size()) == 0);
        Relay::BatchResult admittedResult;
        admittedResult.rowCount = request.rowCount;
        admittedResult.expertIds = result.expertIds;
        admittedResult.contributions.resize(experts * rows * static_cast<std::size_t>(width));
        const auto* admittedWire =
          reinterpret_cast<const float*>(admittedRowsTensor.payload.data());
        for (std::size_t expert = 0; expert < experts; ++expert)
          for (std::size_t row = 0; row < rows; ++row)
            std::memcpy(&admittedResult.contributions[(expert * rows + row) * width],
                        &admittedWire[(row * experts + expert) * width],
                        static_cast<std::size_t>(width) * sizeof(float));
        if (peerRelayMode) {
          trace.bundlePayload = std::move(returnBundle.payload);
          verifyRelayWire(trace, *peerRound);
        }
        if (retirePeerOutputs)
          remoteIo.retireSerialMemberOutput(direction.edge.collectiveOperationIndex);
        return admittedResult;
      };

    const bool blockProtocol = std::getenv("NDNSF_MOE_PROBE_EP_BLOCK") != nullptr;
    BOOST_REQUIRE_MESSAGE(
      !peerRelayMode || blockProtocol,
      "NDNSF_MOE_PROBE_EP_PEER_MAIN_FD/REMOTE_FD require "
      "NDNSF_MOE_PROBE_EP_BLOCK");
    if (peerRelayMode) {
      relayCompleted = relay.runPeerBatched(dispatchRelayBlock, returnRelayBlock);
    }
    else if (blockProtocol) {
      relayCompleted = relay.runBatched(dispatchRelayBlock, returnRelayBlock);
    }
    else if (selfBlockRows == 0) {
      relayCompleted = relay.run(dispatchRelayFrame, returnRelayFrame);
    }

    // Self-driven block exchange: one block frame becomes one multi-row NDN
    // exchange. The wire bundles keep the sealed row-major layout, so the block
    // frame's [expert][row] contributions are transposed for the wire and back.
    std::size_t blockCompleted = 0;
    if (selfBlockRows > 0) {
      int blockMainPair[2] = {-1, -1};
      int blockRemotePair[2] = {-1, -1};
      BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, blockMainPair), 0);
      BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, blockRemotePair), 0);

      const std::vector<std::int64_t> blockIds{5, 9};
      std::vector<float> blockActivations(selfBlockRows * static_cast<std::size_t>(width));
      for (std::size_t index = 0; index < blockActivations.size(); ++index)
        blockActivations[index] = 1.0F + static_cast<float>(index % 17) * 0.25F;
      std::vector<float> blockContributions(
        blockIds.size() * selfBlockRows * static_cast<std::size_t>(width));
      for (std::size_t index = 0; index < blockContributions.size(); ++index)
        blockContributions[index] = -0.5F + static_cast<float>(index % 13) * 0.125F;

      std::string blockBackendError;
      std::thread blockBackend([&] {
        try {
          const auto writeAll = [](int fd, const void* data, std::size_t size) {
            std::size_t offset = 0;
            while (offset < size) {
              const auto written = ::write(fd, static_cast<const char*>(data) + offset,
                                           size - offset);
              if (written <= 0) return false;
              offset += static_cast<std::size_t>(written);
            }
            return true;
          };
          const auto readAll = [](int fd, void* data, std::size_t size) {
            std::size_t offset = 0;
            while (offset < size) {
              const auto got = ::read(fd, static_cast<char*>(data) + offset, size - offset);
              if (got <= 0) return false;
              offset += static_cast<std::size_t>(got);
            }
            return true;
          };
          const std::uint64_t header[2] = {static_cast<std::uint64_t>(blockIds.size()),
                                           static_cast<std::uint64_t>(selfBlockRows)};
          BOOST_REQUIRE(writeAll(blockMainPair[0], header, sizeof(header)));
          BOOST_REQUIRE(writeAll(blockMainPair[0], blockIds.data(),
                                 blockIds.size() * sizeof(std::int64_t)));
          BOOST_REQUIRE(writeAll(blockMainPair[0], blockActivations.data(),
                                 blockActivations.size() * sizeof(float)));
          std::uint64_t admittedHeader[2] = {0, 0};
          BOOST_REQUIRE(readAll(blockRemotePair[0], admittedHeader, sizeof(admittedHeader)));
          BOOST_REQUIRE(admittedHeader[0] == header[0] && admittedHeader[1] == header[1]);
          std::vector<std::int64_t> admittedIds(blockIds.size());
          BOOST_REQUIRE(readAll(blockRemotePair[0], admittedIds.data(),
                                admittedIds.size() * sizeof(std::int64_t)));
          BOOST_REQUIRE(admittedIds == blockIds);
          std::vector<float> admittedActivations(blockActivations.size());
          BOOST_REQUIRE(readAll(blockRemotePair[0], admittedActivations.data(),
                                admittedActivations.size() * sizeof(float)));
          BOOST_REQUIRE(std::memcmp(admittedActivations.data(), blockActivations.data(),
                                    blockActivations.size() * sizeof(float)) == 0);
          BOOST_REQUIRE(writeAll(blockRemotePair[0], header, sizeof(header)));
          BOOST_REQUIRE(writeAll(blockRemotePair[0], blockIds.data(),
                                 blockIds.size() * sizeof(std::int64_t)));
          BOOST_REQUIRE(writeAll(blockRemotePair[0], blockContributions.data(),
                                 blockContributions.size() * sizeof(float)));
          BOOST_REQUIRE(readAll(blockMainPair[0], admittedHeader, sizeof(admittedHeader)));
          BOOST_REQUIRE(admittedHeader[0] == header[0] && admittedHeader[1] == header[1]);
          BOOST_REQUIRE(readAll(blockMainPair[0], admittedIds.data(),
                                admittedIds.size() * sizeof(std::int64_t)));
          std::vector<float> admittedContributions(blockContributions.size());
          BOOST_REQUIRE(readAll(blockMainPair[0], admittedContributions.data(),
                                admittedContributions.size() * sizeof(float)));
          BOOST_REQUIRE(std::memcmp(admittedContributions.data(), blockContributions.data(),
                                    blockContributions.size() * sizeof(float)) == 0);
          ::close(blockMainPair[0]);
          ::close(blockRemotePair[0]);
        }
        catch (const std::exception& error) {
          blockBackendError = error.what();
        }
      });

      Relay blockRelay(blockMainPair[1], blockRemotePair[1], std::chrono::seconds(60));
      blockCompleted = blockRelay.runBatched(dispatchRelayBlock, returnRelayBlock);
      blockBackend.join();
      BOOST_CHECK_EQUAL(blockCompleted, 1U);
      BOOST_CHECK(blockBackendError.empty());
      ::close(blockMainPair[1]);
      ::close(blockRemotePair[1]);
      relayCompleted = blockCompleted;
      BOOST_TEST_MESSAGE("T012 self-driven block exchange rows=" << selfBlockRows);
    }
    for (const auto& record : relayWireRecords)
      verifyRelayWire(record, roundDirections.at(record.roundIndex));
    std::cout << std::flush;
    BOOST_REQUIRE_GE(relayCompleted, 1U);
    BOOST_TEST_MESSAGE("T012 sparse-expert relay dispatched="
                       << relayCompleted);
  }

  for (std::size_t roundIndex = 0;
       !relayMode && roundIndex < roundCount; ++roundIndex) {
    const auto& dispatchDirection = roundDirections[roundIndex].dispatch;
    const auto& returnDirection = roundDirections[roundIndex].returned;
    // Reuse one fixture, capability, provider contexts, production IO and
    // callbacks for every round. Only per-round observations are reset.
    dispatchProbe.reset();
    returnProbe.reset();
    dispatchDataFromNfd = 0;
    returnDataFromNfd = 0;

    const auto idPayload = encodeInt64Values(selectedExpertIds);
    std::vector<std::uint8_t> activationPayload;
    appendFloat32(activationPayload, activation);
    const TensorBundle dispatchBundle = makeEncodedTensorBundle(
      dispatchDirection.endpoint.tensorId,
      {NamedTensor{"selected_expert_ids", TensorElementType::Int64, idShape,
                   idPayload},
       NamedTensor{"shared_activation", TensorElementType::Float32,
                   activationShape, std::move(activationPayload)}});
    if (probeManifest) {
      BOOST_REQUIRE_EQUAL(
        static_cast<std::uint64_t>(dispatchBundle.payload.size()),
        dispatchRawBytes);
    }
    BOOST_REQUIRE_LE(
      static_cast<std::uint64_t>(dispatchBundle.payload.size()),
      dispatchMaxBytes);
    BOOST_REQUIRE_LE(expectedSegmentCount(dispatchBundle), dispatchMaxSegments);

    const auto dispatchStarted = std::chrono::steady_clock::now();
    mainIo.publishOutput(sessionId, dispatchDirection.edge, dispatchBundle);
    auto dispatchFetch = remoteIo.prefetchInput(sessionId,
                                                dispatchDirection.edge);
    const auto admittedDispatch = awaitFetch(
      dispatchFetch, "expert dispatch round " + std::to_string(roundIndex));
    const auto dispatchWallMs =
      std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - dispatchStarted).count();
    std::cout << "NDNSF_MOE_PROBE_DISPATCH_WALL_MS " << dispatchWallMs
              << " mode=" << (realTransport ? "real-nfd" : "synthetic")
              << " round=" << roundIndex;
    if (batchRows)
      std::cout << " rows=" << rowCount;
    std::cout << std::endl;

    const auto dispatchTensors = decodeTensorBundle(admittedDispatch.payload);
    BOOST_REQUIRE_EQUAL(dispatchTensors.size(), 2U);
    const auto& admittedIdsTensor =
      findTensor(dispatchTensors, "selected_expert_ids");
    const auto& admittedActivationTensor =
      findTensor(dispatchTensors, "shared_activation");
    BOOST_REQUIRE(admittedIdsTensor.shape == idShape);
    BOOST_REQUIRE(admittedActivationTensor.shape == activationShape);
    const auto admittedIds = decodeInt64Tensor(admittedIdsTensor);
    const auto admittedActivation = decodeFloat32Tensor(admittedActivationTensor);
    BOOST_REQUIRE(admittedIds == selectedExpertIds);
    BOOST_REQUIRE(admittedActivation == activation);

    // The CUDA callback runs only after the admitted dispatch shape, IDs and
    // activations above match the fixed experiment input.
    std::vector<float> kernelCudaRows;
    if (kernel) {
      kernelCudaRows.assign(
        rowCount * 2 * static_cast<std::size_t>(width), 0.0F);
      const auto cudaStarted = std::chrono::steady_clock::now();
      const auto cudaStatus = kernel->runCuda(
        admittedIds.data(), 2, admittedActivation.data(), rowCount,
        static_cast<std::size_t>(width), kernelCudaRows.data());
      const auto cudaWallMs =
        std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - cudaStarted).count();
      std::cout << "NDNSF_MOE_PROBE_CUDA_WALL_MS " << cudaWallMs
                << " mode=real-nfd round=" << roundIndex
                << " rows=" << rowCount << std::endl;
      BOOST_REQUIRE_MESSAGE(
        cudaStatus == 0,
        "ndnsf_moe_probe_cuda failed with status " << cudaStatus
        << " in round " << roundIndex);
      BOOST_REQUIRE_MESSAGE(
        allFinite(kernelCudaRows),
        "CUDA output is not finite in round " << roundIndex);
    }

    std::vector<std::uint8_t> remoteRowsPayload;
    if (kernel) {
      appendFloat32(remoteRowsPayload, kernelCudaRows);
    }
    else {
      for (std::size_t rowIndex = 0; rowIndex < rowCount; ++rowIndex) {
        const auto rowOffset = rowIndex * static_cast<std::size_t>(width);
        const std::vector<float> rowActivation(
          admittedActivation.begin() + rowOffset,
          admittedActivation.begin() + rowOffset + width);
        for (std::size_t expertIndex = 0; expertIndex < 2; ++expertIndex) {
          const auto id = admittedIds[rowIndex * 2 + expertIndex];
          appendFloat32(remoteRowsPayload, toyExpertOutput(id, rowActivation));
        }
      }
    }
    const TensorBundle returnBundle = makeEncodedTensorBundle(
      returnDirection.endpoint.tensorId,
      {NamedTensor{"expert_output_ids", TensorElementType::Int64, idShape,
                   encodeInt64Values(admittedIds)},
       NamedTensor{"expert_output_rows", TensorElementType::Float32,
                   outputRowShape, std::move(remoteRowsPayload)}});
    if (probeManifest) {
      BOOST_REQUIRE_EQUAL(
        static_cast<std::uint64_t>(returnBundle.payload.size()),
        returnRawBytes);
    }
    BOOST_REQUIRE_LE(
      static_cast<std::uint64_t>(returnBundle.payload.size()),
      returnMaxBytes);
    BOOST_REQUIRE_LE(expectedSegmentCount(returnBundle), returnMaxSegments);

    const auto returnStarted = std::chrono::steady_clock::now();
    remoteIo.publishOutput(sessionId, returnDirection.edge, returnBundle);
    auto returnFetch = mainIo.prefetchInput(sessionId, returnDirection.edge);
    const auto admittedReturn = awaitFetch(
      returnFetch, "expert return round " + std::to_string(roundIndex));
    const auto completedAt = std::chrono::steady_clock::now();
    const auto returnWallMs =
      std::chrono::duration<double, std::milli>(completedAt - returnStarted).count();
    if (kernel) {
      const auto handoffWallMs =
        std::chrono::duration<double, std::milli>(completedAt - dispatchStarted).count();
      std::cout << "NDNSF_MOE_PROBE_HANDOFF_WALL_MS " << handoffWallMs
                << " mode=real-nfd round=" << roundIndex
                << " rows=" << rowCount << std::endl;
    }
    std::cout << "NDNSF_MOE_PROBE_RETURN_WALL_MS " << returnWallMs
              << " mode=" << (realTransport ? "real-nfd" : "synthetic")
              << " round=" << roundIndex;
    if (batchRows)
      std::cout << " rows=" << rowCount;
    std::cout << std::endl;

    const auto returnTensors = decodeTensorBundle(admittedReturn.payload);
    BOOST_REQUIRE_EQUAL(returnTensors.size(), 2U);
    const auto& returnedIdsTensor =
      findTensor(returnTensors, "expert_output_ids");
    const auto& returnedRowsTensor =
      findTensor(returnTensors, "expert_output_rows");
    BOOST_REQUIRE(returnedIdsTensor.shape == idShape);
    BOOST_REQUIRE(returnedRowsTensor.shape == outputRowShape);
    const auto returnedIds = decodeInt64Tensor(returnedIdsTensor);
    const auto returnedRows = decodeFloat32Tensor(returnedRowsTensor);
    BOOST_REQUIRE(returnedIds == selectedExpertIds);

    if (kernel) {
      // The admitted return must preserve the exact CUDA result before any
      // approximate numeric comparison.
      BOOST_REQUIRE_MESSAGE(
        returnedRows.size() == kernelCudaRows.size(),
        "admitted return row count differs from the CUDA output size");
      BOOST_REQUIRE_MESSAGE(allFinite(returnedRows),
                            "admitted return rows are not finite");
      BOOST_REQUIRE_MESSAGE(
        std::memcmp(returnedRows.data(), kernelCudaRows.data(),
                    returnedRows.size() * sizeof(float)) == 0,
        "admitted return rows differ bitwise from the CUDA output");
      for (std::size_t expertRow = 0; expertRow < rowCount * 2; ++expertRow) {
        const auto offset = expertRow * static_cast<std::size_t>(width);
        const auto relativeError = relativeRootMeanSquareError(
          returnedRows, kernelCpuRows, offset,
          static_cast<std::size_t>(width));
        BOOST_REQUIRE_MESSAGE(
          relativeError <= MOE_KERNEL_RELATIVE_RMS_LIMIT,
          "remote expert row " << expertRow << " relative RMS "
          << relativeError << " exceeds " << MOE_KERNEL_RELATIVE_RMS_LIMIT
          << " in round " << roundIndex);
      }
    }
    else {
      // Literal outputs for the two toy experts at the first activation row.
      // Each later input row adds its index, with the expected slopes below.
      const std::vector<float> expertTwo{5, 8, 11, 14};
      const std::vector<float> expertOne{3, 5, 7, 9};
      std::vector<float> expectedRemoteRows;
      expectedRemoteRows.reserve(rowCount * 2 * static_cast<std::size_t>(width));
      for (std::size_t rowIndex = 0; rowIndex < rowCount; ++rowIndex) {
        for (std::size_t expertIndex = 0; expertIndex < 2; ++expertIndex) {
          const bool expertTwoFirst = rowIndex % 2 == 0;
          const bool isExpertTwo = expertTwoFirst == (expertIndex == 0);
          const auto& expected = isExpertTwo ? expertTwo : expertOne;
          const float shift =
            (isExpertTwo ? 3.0F : 2.0F) * static_cast<float>(rowIndex);
          for (std::int64_t i = 0; i < width; ++i)
            expectedRemoteRows.push_back(expected[i % expected.size()] + shift);
        }
      }
      BOOST_REQUIRE(returnedRows == expectedRemoteRows);
    }

    // Keep the original reduction order while looking each remote expert row
    // up by its per-row ID. Alternating rows therefore exercise both remote
    // orders and expose any permutation or repeated row.
    const std::vector<std::int64_t> routeOrder{2, 0, 1};
    const std::vector<float> routeWeights{0.5F, 0.25F, 0.25F};
    std::vector<float> admittedMix(activation.size(), 0.0F);
    for (std::size_t rowIndex = 0; rowIndex < rowCount; ++rowIndex) {
      const auto rowOffset = rowIndex * static_cast<std::size_t>(width);
      const auto idOffset = rowIndex * 2;
      const std::vector<float> rowActivation(
        admittedActivation.begin() + rowOffset,
        admittedActivation.begin() + rowOffset + width);
      for (std::size_t position = 0; position < routeOrder.size(); ++position) {
        const auto expertId = routeOrder[position];
        std::vector<float> admittedRow;
        if (expertId == 0) {
          // Fixed local expert: the main Provider retains it beside attention/KV.
          if (kernel) {
            admittedRow.assign(
              kernelLocalRows.begin() + rowOffset,
              kernelLocalRows.begin() + rowOffset + width);
          }
          else {
            admittedRow = toyExpertOutput(0, rowActivation);
          }
        }
        else {
          const auto rowIdsBegin = returnedIds.begin() + idOffset;
          const auto rowIdsEnd = rowIdsBegin + 2;
          const auto found = std::find(rowIdsBegin, rowIdsEnd, expertId);
          BOOST_REQUIRE(found != rowIdsEnd);
          const auto outputRow =
            static_cast<std::size_t>(found - returnedIds.begin());
          admittedRow.assign(
            returnedRows.begin() + outputRow * static_cast<std::size_t>(width),
            returnedRows.begin() +
              (outputRow + 1) * static_cast<std::size_t>(width));
        }
        for (std::size_t index = 0; index < static_cast<std::size_t>(width);
             ++index) {
          admittedMix[rowOffset + index] +=
            routeWeights[position] * admittedRow[index];
        }
      }
    }
    if (kernel) {
      // Recompute the same weighted merge from the independent CPU rows.
      std::vector<float> independentMix(activation.size(), 0.0F);
      for (std::size_t rowIndex = 0; rowIndex < rowCount; ++rowIndex) {
        const auto rowOffset = rowIndex * static_cast<std::size_t>(width);
        const auto idOffset = rowIndex * 2;
        for (std::size_t position = 0; position < routeOrder.size();
             ++position) {
          const auto expertId = routeOrder[position];
          const float* cpuRow = nullptr;
          if (expertId == 0) {
            cpuRow = kernelLocalRows.data() + rowOffset;
          }
          else {
            const auto rowIdsBegin = selectedExpertIds.begin() + idOffset;
            const auto rowIdsEnd = rowIdsBegin + 2;
            const auto found = std::find(rowIdsBegin, rowIdsEnd, expertId);
            BOOST_REQUIRE(found != rowIdsEnd);
            const auto cpuRowIndex = static_cast<std::size_t>(
              found - selectedExpertIds.begin());
            cpuRow = kernelCpuRows.data() +
              cpuRowIndex * static_cast<std::size_t>(width);
          }
          for (std::size_t index = 0;
               index < static_cast<std::size_t>(width); ++index) {
            independentMix[rowOffset + index] +=
              routeWeights[position] * cpuRow[index];
          }
        }
      }
      for (std::size_t rowIndex = 0; rowIndex < rowCount; ++rowIndex) {
        const auto rowOffset = rowIndex * static_cast<std::size_t>(width);
        const auto relativeError = relativeRootMeanSquareError(
          admittedMix, independentMix, rowOffset,
          static_cast<std::size_t>(width));
        BOOST_REQUIRE_MESSAGE(
          relativeError <= MOE_KERNEL_RELATIVE_RMS_LIMIT,
          "weighted merge row " << rowIndex << " relative RMS "
          << relativeError << " exceeds " << MOE_KERNEL_RELATIVE_RMS_LIMIT
          << " in round " << roundIndex);
      }
    }
    else {
      const std::vector<float> firstExpectedMix{3.5F, 5.75F, 8.0F, 10.25F};
      std::vector<float> expectedMix;
      expectedMix.reserve(activation.size());
      for (std::size_t rowIndex = 0; rowIndex < rowCount; ++rowIndex) {
        const float shift = 2.25F * static_cast<float>(rowIndex);
        for (std::int64_t i = 0; i < width; ++i) {
          expectedMix.push_back(
            firstExpectedMix[i % firstExpectedMix.size()] + shift);
        }
      }
      BOOST_CHECK(admittedMix == expectedMix);
    }

    const auto expectedRoundDispatchData =
      checkWire(dispatchProbe, dispatchDirection.endpoint, dispatchBundle,
                mainProvider.getSigningCertificateName(),
                "dispatch round " + std::to_string(roundIndex));
    const auto expectedRoundReturnData =
      checkWire(returnProbe, returnDirection.endpoint, returnBundle,
                remoteProvider.getSigningCertificateName(),
                "return round " + std::to_string(roundIndex));
    expectedDispatchData += expectedRoundDispatchData;
    expectedReturnData += expectedRoundReturnData;

    const auto dispatchSnapshot = dispatchProbe.snapshot();
    const auto returnSnapshot = returnProbe.snapshot();
    overallDispatchData += dispatchSnapshot.data.size();
    overallReturnData += returnSnapshot.data.size();
    overallDispatchInterests += dispatchSnapshot.interests.size();
    overallReturnInterests += returnSnapshot.interests.size();
    if (realTransport) {
      // The synthetic direct bridge is not installed in this mode. Every exact
      // Data admitted by the consumer must therefore have come back through its
      // real NFD face, and both Producer registrations must have succeeded.
      BOOST_CHECK_EQUAL(dispatchDataFromNfd, expectedRoundDispatchData);
      BOOST_CHECK_EQUAL(returnDataFromNfd, expectedRoundReturnData);
      overallDispatchDataFromNfd += dispatchDataFromNfd;
      overallReturnDataFromNfd += returnDataFromNfd;
    }
  }

  if (kernel) {
    BOOST_TEST_MESSAGE(
      "T012 sparse-expert cuda correctness rounds="
        << roundCount << " rows=" << rowCount
        << " expert-rows=" << rowCount * 2 << " bitwise=verified"
        << " oracle-rms<=" << MOE_KERNEL_RELATIVE_RMS_LIMIT
        << " merge-rms<=" << MOE_KERNEL_RELATIVE_RMS_LIMIT);
  }

  // The per-round unique-name assertion is the acceptance check; the same Data
  // may be observed twice on the edge-salt path, so the totals are lower bounds.
  BOOST_CHECK_GE(overallDispatchData, expectedDispatchData);
  BOOST_CHECK_GE(overallReturnData, expectedReturnData);
  // The edge-salt path may fetch the same Data twice (inline first segment
  // plus the regular fetch), so the upper bound allows one extra Interest per
  // expected Data.
  BOOST_CHECK_GE(overallDispatchInterests, expectedDispatchData);
  BOOST_CHECK_LE(overallDispatchInterests, 3 * expectedDispatchData);
  BOOST_CHECK_GE(overallReturnInterests, expectedReturnData);
  BOOST_CHECK_LE(overallReturnInterests, 3 * expectedReturnData);
  if (realTransport) {
    BOOST_CHECK_EQUAL(overallDispatchDataFromNfd, overallDispatchData);
    BOOST_CHECK_EQUAL(overallReturnDataFromNfd, overallReturnData);
  }
  BOOST_TEST_MESSAGE("T012 sparse-expert overall "
                     << (relayMode ? "relay dispatches=" : "rounds=")
                     << (relayMode ? relayCompleted : roundCount)
                     << " dispatch Data=" << overallDispatchData
                     << " return Data=" << overallReturnData
                     << (batchRows
                           ? std::string(" rows=") + std::to_string(rowCount)
                           : std::string()));
  dumpWorkStatistics();
}

// The selection policy receives all authenticated ACK candidates and emits
// only the two planner-chosen roles. Each opaque assignment is the exact
// single-Provider GroupCapabilityV1 projection, never the sealer's full map.
std::string
sparseExpertDigest(char value)
{
  return std::string("sha256:") + std::string(64, value);
}

struct SparseExpertDirections
{
  MoeTransportDirection dispatch;
  MoeTransportDirection returned;
};

SparseExpertDirections
makeSparseExpertDirections(const GroupCapabilityV1& capability,
                           const ndn::Name& mainProvider,
                           const ndn::Name& remoteProvider,
                           const ndn::Name& requester,
                           const ndn::Name& requestId,
                           const std::string& planDigest,
                           const std::string& groupId,
                           std::uint64_t epoch,
                           const GroupOperationV1& dispatchOperation,
                           const GroupOperationV1& returnOperation)
{
  SparseExpertDirections directions;
  directions.dispatch = makeMoeTransportDirection(
    mainProvider, requester, requestId.toUri(), planDigest, groupId, epoch,
    dispatchOperation, "main", 0, "remote", "expert_dispatch",
    sparseExpertDigest('4'), sparseExpertDigest('2'), sparseExpertDigest('3'),
    sparseExpertDigest('6'), {"selected_expert_ids", "shared_activation"},
    capability, std::nullopt);
  directions.returned = makeMoeTransportDirection(
    remoteProvider, requester, requestId.toUri(), planDigest, groupId, epoch,
    returnOperation, "remote", 1, "main", "expert_return",
    sparseExpertDigest('5'), sparseExpertDigest('3'), sparseExpertDigest('2'),
    sparseExpertDigest('7'), {"expert_output_ids", "expert_output_rows"},
    capability, std::nullopt);
  return directions;
}

struct SparseExpertDispatchState
{
  std::mutex mutex;
  ServiceProvider::CollaborationContext* activeRemote = nullptr; // guarded by mutex
  std::mutex keyChainMutex;
  std::atomic<size_t> ackCalls[3]{};
  std::atomic<size_t> handlerCalls[3]{};
  std::atomic<size_t> dispatchPublishes{0};
  std::atomic<size_t> returnPublishes{0};
  std::atomic<size_t> ackCandidates{0};
  std::atomic<size_t> positiveAcks{0};
  std::atomic<bool> ackClosed{false};
  std::atomic<bool> planCommitted{false};
  std::atomic<bool> responseReceived{false};
  std::atomic<bool> responseStatus{false};
  std::atomic<bool> timedOut{false};
  std::atomic<bool> failed{false};
  std::atomic<bool> mainFinished{false};
  std::atomic<bool> remoteFinished{false};
  std::atomic<std::int64_t> mainFailureMs{0};
  std::string error;
  std::vector<ndn::Name> ackProviders;
  ndn::Buffer responsePayload;
  std::vector<std::int64_t> dispatchIdShape;
  std::vector<std::int64_t> dispatchActivationShape;
  std::vector<std::int64_t> returnIdShape;
  std::vector<std::int64_t> returnRowsShape;
  TensorElementType dispatchIdType = TensorElementType::UInt8;
  TensorElementType dispatchActivationType = TensorElementType::UInt8;
  TensorElementType returnIdType = TensorElementType::UInt8;
  TensorElementType returnRowsType = TensorElementType::UInt8;
  std::vector<std::int64_t> dispatchIds;
  std::vector<float> dispatchActivation;
  std::vector<std::int64_t> returnIds;
  std::vector<float> returnRows;
  std::size_t mainProjectionEnvelopes = 0;
  std::size_t remoteProjectionEnvelopes = 0;
  std::string mainCapabilityDigest;
  std::string remoteCapabilityDigest;
};

// T012 production-ingress case: three real Provider SVS handlers return
// authorized ACKs; CommitCollaborationPlan selects main and remote; each
// opaque assignment carries only that Provider's capability projection. The
// selected handlers then publish/prefetch the toy expert dispatch/return over
// the default DummyFaces link, and the requester receives the merged payload.
// Spec 285 exception: the opted-in member MAC. These cases pin the primitive
// itself (per-object key derivation, tamper, wrong key, renamed replay) so a
// later transport change cannot silently weaken it.
BOOST_AUTO_TEST_CASE(SessionMacMemberAuthenticationPrimitive)
{
  const std::vector<std::uint8_t> sessionKey(32, 0x5A);
  const std::vector<std::uint8_t> otherKey(32, 0x3C);
  const ndn::Name memberName("/ndnsf/spec285/member/req-1/attempt-1/round-7/segment-0");

  ndn::Data data(memberName);
  data.setContentType(ndn::tlv::ContentType_Blob);
  data.setFreshnessPeriod(ndn::time::milliseconds(1000));
  data.setContent(ndn::encoding::makeBinaryBlock(ndn::tlv::Content,
      std::vector<std::uint8_t>(64, 0x11)));
  ServiceProvider::signCollaborationDataWithSessionMac(data, sessionKey);
  BOOST_CHECK_EQUAL(data.getSignatureType(), ndn::tlv::SignatureHmacWithSha256);
  BOOST_CHECK(ServiceProvider::verifyCollaborationDataSessionMac(data, sessionKey));

  // A different session key must not verify.
  BOOST_CHECK(!ServiceProvider::verifyCollaborationDataSessionMac(data, otherKey));

  // Tampered content must not verify.
  {
    ndn::Data tampered = data;
    tampered.setContent(ndn::encoding::makeBinaryBlock(ndn::tlv::Content,
        std::vector<std::uint8_t>(64, 0x22)));
    BOOST_CHECK(!ServiceProvider::verifyCollaborationDataSessionMac(tampered, sessionKey));
  }

  // The key is per object: the same tag under another name must not verify.
  {
    ndn::Data renamed = data;
    renamed.setName(ndn::Name("/ndnsf/spec285/member/req-1/attempt-1/round-8/segment-0"));
    BOOST_CHECK(!ServiceProvider::verifyCollaborationDataSessionMac(renamed, sessionKey));
  }

  // A Producer-signed object must not pass the MAC check.
  {
    ndn::Data plain(memberName);
    plain.setContent(ndn::encoding::makeBinaryBlock(ndn::tlv::Content,
        std::vector<std::uint8_t>(8, 0x01)));
    ndn::SignatureInfo plainInfo;
    plainInfo.setSignatureType(ndn::tlv::SignatureSha256WithEcdsa);
    plain.setSignatureInfo(plainInfo);
    plain.setSignatureValue(ndn::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>("x"), 1));
    BOOST_CHECK(!ServiceProvider::verifyCollaborationDataSessionMac(plain, sessionKey));
  }
}

// Independent wire oracle: remove only the final SignatureValue TLV from
// the Data value and apply the supplied key directly, with no per-name KDF.
static bool
matchesDirectionTag(const ndn::Data& data, const std::vector<std::uint8_t>& key)
{
  const auto& wire = data.wireEncode();
  const auto& signature = data.getSignatureValue();
  std::array<unsigned char, 32> expected;
  unsigned int size = 0;
  return data.getSignatureType() == ndn::tlv::SignatureHmacWithSha256 &&
         signature.value_size() == expected.size() && wire.value_size() > signature.size() &&
         HMAC(EVP_sha256(), key.data(), key.size(), wire.value(),
              wire.value_size() - signature.size(), expected.data(), &size) &&
         size == expected.size() && std::equal(expected.begin(), expected.end(), signature.value());
}

BOOST_AUTO_TEST_CASE(DirectionMacAuthenticatesOriginalSignedBytes)
{
  using Mode = CollaborationMemberAuthMode;
  const auto mode = Mode::DirectionMac;
  const std::vector<std::uint8_t> key(32, 0x5a);
  const std::vector<std::uint8_t> shortKey(31, 0x5a);
  ndn::Data packet(ndn::Name("/spec285/return").appendSegment(0));
  packet.setFreshnessPeriod(ndn::time::milliseconds(1000));
  packet.setContent(ndn::encoding::makeBinaryBlock(ndn::tlv::Content,
    std::vector<std::uint8_t>(7000, 0x41)));
  BOOST_CHECK_THROW(ServiceProvider::signCollaborationDataWithMac(packet, shortKey, mode),
                    std::runtime_error);
  ServiceProvider::signCollaborationDataWithMac(packet, key, mode);
  const ndn::Data received(packet.wireEncode());
  BOOST_CHECK(matchesDirectionTag(received, key));
  BOOST_CHECK(ServiceProvider::verifyCollaborationDataMac(received, key, mode));
  BOOST_CHECK(!ServiceProvider::verifyCollaborationDataMac(received, shortKey, mode));
  BOOST_CHECK(!ServiceProvider::verifyCollaborationDataMac(received, {}, mode));
  BOOST_CHECK(!ServiceProvider::verifyCollaborationDataSessionMac(received, key));
  ndn::Data changed(received);
  changed.setName(ndn::Name("/spec285/return").appendSegment(1));
  BOOST_CHECK(!ServiceProvider::verifyCollaborationDataMac(changed, key, mode));
  changed = received;
  changed.setFreshnessPeriod(ndn::time::milliseconds(10));
  BOOST_CHECK(!ServiceProvider::verifyCollaborationDataMac(changed, key, mode));
  changed = received;
  changed.setContent(ndn::encoding::makeBinaryBlock(ndn::tlv::Content,
    std::vector<std::uint8_t>(7000, 0x42)));
  BOOST_CHECK(!ServiceProvider::verifyCollaborationDataMac(changed, key, mode));
  changed = received;
  changed.setSignatureValue(shortKey);
  BOOST_CHECK(!ServiceProvider::verifyCollaborationDataMac(changed, key, mode));
  ServiceProvider::signCollaborationDataWithSessionMac(changed, key);
  BOOST_CHECK(!ServiceProvider::verifyCollaborationDataMac(changed, key, mode));

  // Both Content and Data already use the same TLV length widths at 7000
  // bytes as at the packet limit. Fill exactly the remaining wire budget.
  const auto& wire = received.wireEncode();
  BOOST_REQUIRE_LT(wire.size(), ndn::MAX_NDN_PACKET_SIZE);
  const auto capacity = received.getContent().value_size() + ndn::MAX_NDN_PACKET_SIZE - wire.size();
  ndn::Data full(received);
  full.setContent(std::vector<std::uint8_t>(capacity, 0x41));
  ServiceProvider::signCollaborationDataWithMac(full, key, mode);
  const auto& encoded = full.wireEncode();
  BOOST_REQUIRE_EQUAL(encoded.size(), ndn::MAX_NDN_PACKET_SIZE);
  BOOST_CHECK_LE(encoded.getBuffer()->size(), ndn::MAX_NDN_PACKET_SIZE);
  const ndn::Data decoded(encoded);
  BOOST_CHECK_EQUAL(decoded.getContent().value_size(), capacity);
  BOOST_CHECK(matchesDirectionTag(decoded, key));
  BOOST_CHECK(ServiceProvider::verifyCollaborationDataMac(decoded, key, mode));
}

BOOST_AUTO_TEST_CASE(SelectedExpertBackendUsesProfileBudgets)
{
  NativeJson settings = {
    {"arguments", {"/strata", "--gpu", "0", "--expert-cache", "3200", "--max-context", "4608"}},
    {"environment", NativeJson::object()}};
  const auto backend = gpuExpertBackend(settings, 4096, 512);
  BOOST_CHECK_EQUAL(backend.hotSlots, 3200);
  BOOST_CHECK_EQUAL(backend.launch.contextTokens, 4608);
  BOOST_CHECK_THROW(gpuExpertBackend(settings, 4096, 513), std::invalid_argument);

  auto& args = settings.at("arguments");
  args.at(6) = "4607";
  BOOST_CHECK_THROW(gpuExpertBackend(settings, 4096, 512), std::invalid_argument);
  args.at(6) = "8192";
  args.at(4) = "4800";
  const auto original = gpuExpertBackend(settings, 4096, 512);
  BOOST_CHECK_EQUAL(original.hotSlots, 4800);
  BOOST_CHECK_EQUAL(original.launch.contextTokens, 8192);

  for (const auto index : {4, 6}) {
    const auto saved = args.at(index);
    for (const auto* invalid : {"", "-1", "0", "1x", "2147483648", "auto"}) {
      args.at(index) = invalid;
      BOOST_CHECK_THROW(gpuExpertBackend(settings, 97, 16), std::invalid_argument);
    }
    args.at(index) = saved;
    const auto option = args.at(index - 1);
    args.at(index - 1) = "--other";
    BOOST_CHECK_THROW(gpuExpertBackend(settings, 97, 16), std::invalid_argument);
    args.at(index - 1) = option;
    auto duplicate = settings;
    duplicate.at("arguments").push_back(option);
    duplicate.at("arguments").push_back(saved);
    BOOST_CHECK_THROW(gpuExpertBackend(duplicate, 97, 16), std::invalid_argument);
  }
  args.erase(args.end() - 1);
  BOOST_CHECK_THROW(gpuExpertBackend(settings, 97, 16), std::invalid_argument);
}

static SelectedExpertBackend
selectedExpertBackend(const char* config, std::vector<std::int64_t>& prompt,
                      std::vector<std::int64_t>& expected)
{
  SelectedExpertBackend backend;
  auto& launch = backend.launch;
  if (!config) {
    launch.arguments = ndnsf::di::deepseek::tests::expertChildArguments();
    launch.contextTokens = 16;
    launch.vocabularySize = 8;
    launch.maxNewTokens = 1;
    launch.totalLayers = 2;
    backend.environment = ndnsf::di::deepseek::tests::expertChildEnvironment("twoPhases");
    prompt = {1, 2, 3};
    expected = {7};
    return backend;
  }
  // Optional GPU fixture. Only the requester reads the independent reference.
  // The provider handlers capture local launch facts and no expected output.
  const auto settings = nativeParseJson(readExpertFile(config), 8);
  readExpertReference(settings, prompt, expected);
  return gpuExpertBackend(settings, prompt.size(), expected.size());
}

static ndn::Buffer
testExpertProfile()
{
  const auto digest = sparseExpertDigest('d');
  return {digest.begin(), digest.end()};
}

BOOST_AUTO_TEST_CASE(ExpertProfileRequiresPositiveMatchingMetadata)
{
  RequestAckMessage ack;
  ack.setStatus(true);
  ack.setMessage(sparseExpertDigest('d'));
  BOOST_CHECK(!matchesExpertProfile(ack, testExpertProfile()));
  auto wrong = testExpertProfile();
  wrong.back() ^= 1;
  ack.setAckMetaData(wrong);
  BOOST_CHECK(!matchesExpertProfile(ack, testExpertProfile()));
  ack.setAckMetaData(testExpertProfile());
  BOOST_CHECK(matchesExpertProfile(ack, testExpertProfile()));
  ack.setStatus(false);
  BOOST_CHECK(!matchesExpertProfile(ack, testExpertProfile()));
}

static void
installSparseExpertPolicy(ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
                          const ndn_service_framework::test::BootstrapProfile& profile,
                          int timeoutMs)
{
  // The fixture's trusted controller status binds the service to its NAC
  // public parameters before the validated production ingress is initialized.
  PolicyStatusData policy;
  const auto nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count());
  policy.setServiceName(profile.serviceName);
  policy.setControllerVersion(ControllerVersion{nowMs, 1});
  policy.setValidity(nowMs - 1000, nowMs + timeoutMs + 120000);
  policy.setPolicyDigest(sparseExpertDigest('a'));
  const auto controller = environment.createTestIdentityCertificate(
    ndn::Name(profile.groupPrefix).append("controller"));
  policy.setControllerCertificate(controller.getName());
  policy.setAbePublicParametersName(environment.attributeAuthorityPublicParametersName());
  policy.setAbePublicParametersDigest(environment.attributeAuthorityPublicParametersDigest());
  BOOST_REQUIRE(environment.user().installControllerStatus(policy));
  for (std::size_t index = 0; index < environment.providerCount(); ++index)
    BOOST_REQUIRE(environment.provider(index).installControllerStatus(policy));
}

static void
runSelectedExpertProviders(bool native, NativeExpertStream::DecodeTransfer transfer =
                             NativeExpertStream::DecodeTransfer::MANIFESTS,
                           bool dropDecodeReturn = false, const std::string& fault = {},
                           bool poll = false)
{
  const bool exactDecodeReturns = transfer != NativeExpertStream::DecodeTransfer::MANIFESTS;
  const bool gather = transfer == NativeExpertStream::DecodeTransfer::GATHER;
  const bool fixed = transfer == NativeExpertStream::DecodeTransfer::EXACT_BOTH_DIRECTION_MAC;
  const auto* config = native && !exactDecodeReturns ?
    std::getenv("NDNSF_EP_STRATA_TEST_CONFIG") : nullptr;
  std::vector<std::int64_t> prompt, expected;
  auto backend = selectedExpertBackend(config, prompt, expected);
  if (gather) {
    backend.environment = ndnsf::di::deepseek::tests::expertChildEnvironment(
      fault.empty() ? "gather" : fault);
    backend.blocks = 4;
  }
  if (fixed) {
    backend.environment = ndnsf::di::deepseek::tests::expertChildEnvironment("serialDecode");
    backend.blocks = 3;
  }
  const int timeoutMs = config ? 3600000 : 30000;
  auto state = std::make_shared<SparseExpertDispatchState>();
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 3;
  profile.serviceName = ndn::Name("/Inference/Spec282SparseExpert");
  profile.enablePacketLogging = !native;
  profile.providerRoles = {"main", "remote"};
  profile.validateSvsPackets = true;
  profile.useProductionSvsTransportOptions = true;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  installSparseExpertPolicy(environment, profile, timeoutMs);

  const auto serviceName = profile.serviceName;
  const auto requester = profile.userIdentity;
  const auto mainProviderName = environment.provider(0).getName();
  const auto remoteProviderName = environment.provider(1).getName();
  const auto unselectedProviderName = environment.provider(2).getName();
  const ndn::Name requestId("/spec282/sparse-expert-dispatch");
  const std::string requestIdUri = requestId.toUri();
  const std::string groupId = "spec282-sparse-expert";
  const std::string sessionId = requestIdUri;
  const auto planDigest = native ? nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"requestId", requestIdUri}, {"tokens", prompt}, {"maxNew", backend.launch.maxNewTokens},
    {"layers", backend.launch.totalLayers}, {"experts", config ? 256 : (gather ? 16 : 10)},
    {"main", mainProviderName.toUri()}, {"remote", remoteProviderName.toUri()}}))
    : sparseExpertDigest('1');
  const std::uint64_t epoch = 11;

  const std::vector<std::int64_t> selectedExpertIds{2, 1};
  const std::vector<float> activation{1.0F, 2.0F, 3.0F, 4.0F};
  const std::vector<std::int64_t> idShape{2};
  const std::vector<std::int64_t> activationShape{1, 4};
  const std::vector<std::int64_t> outputRowsShape{2, 4};

  GroupOperationV1 dispatchOperation;
  dispatchOperation.operationIndex = 0;
  dispatchOperation.kind = "EXPERT_DISPATCH";
  dispatchOperation.producerRanks = {"0"};
  dispatchOperation.consumerRanks = {"1"};
  dispatchOperation.tensorLayoutDigest = sparseExpertDigest('2');
  dispatchOperation.maxBytes = 64U * 1024U;
  dispatchOperation.maxSegments = 8;

  GroupOperationV1 returnOperation;
  returnOperation.operationIndex = 1;
  returnOperation.kind = "EXPERT_RETURN";
  returnOperation.producerRanks = {"1"};
  returnOperation.consumerRanks = {"0"};
  returnOperation.tensorLayoutDigest = sparseExpertDigest('3');
  returnOperation.maxBytes = 64U * 1024U;
  returnOperation.maxSegments = 8;

  // The sealer owns both Provider envelopes only long enough to create and
  // sign the capability. Providers never receive this full object.
  ProviderGroupCoordinatorOptions sealerOptions;
  sealerOptions.wrapEpochKey = [&] (const std::string& provider,
                                    const ProviderGroupBytes& epochKey) {
    ndn::Name keyName;
    if (provider == mainProviderName.toUri())
      keyName = environment.provider(0).getSigningKeyName();
    else if (provider == remoteProviderName.toUri())
      keyName = environment.provider(1).getSigningKeyName();
    else
      throw std::invalid_argument("unexpected capability member Provider");
    const auto publicKey = environment.keyChain().getPib()
      .getIdentity(keyName.getPrefix(-2)).getKey(keyName).getPublicKey();
    const auto wrapped = ndn_service_framework::wrapSelectionGatedInputKey(
      ndn::Buffer(epochKey.begin(), epochKey.end()), publicKey);
    return ProviderGroupBytes(wrapped.begin(), wrapped.end());
  };
  ProviderGroupCoordinator sealer(std::move(sealerOptions));
  const NativeExpertStream::Plan placement(backend.launch.totalLayers, config ? 256 : (gather ? 16 : 10),
    config || gather ? 8 : 4, 2048,
    {mainProviderName.toUri(), remoteProviderName.toUri()});
  const std::vector<GroupMemberV1> members{
    {mainProviderName.toUri(), 0, sparseExpertDigest('8'), mainProviderName.toUri(),
     exactDecodeReturns},
    {remoteProviderName.toUri(), 1, sparseExpertDigest('9'), remoteProviderName.toUri(),
     exactDecodeReturns}};
  const auto capability = native ? sealer.createCapabilityFromRuns(
    requestIdUri, "1", planDigest, groupId, epoch, members,
    NativeExpertStream::operations(placement, backend.blocks, 1, transfer),
    3U << 20, dropDecodeReturn ? 1000 : 10000, timeoutMs) :
    sealer.createCapability(requestIdUri, "1", planDigest, groupId, epoch, members,
      {dispatchOperation, returnOperation}, 1U << 20, 10000, 60000);
  BOOST_REQUIRE_EQUAL(capability.operationCount(), native ? 2 * (backend.blocks + 1) : 2U);
  BOOST_REQUIRE_EQUAL(capability.wrappedEpochKeyByProvider.size(), 2U);
  const auto mainProjection =
    capability.projectForProvider(mainProviderName.toUri());
  const auto remoteProjection =
    capability.projectForProvider(remoteProviderName.toUri());
  BOOST_CHECK_EQUAL(mainProjection.wrappedEpochKeyByProvider.size(), 1U);
  BOOST_CHECK_EQUAL(remoteProjection.wrappedEpochKeyByProvider.size(), 1U);
  BOOST_CHECK_EQUAL(mainProjection.capabilityDigest,
                    remoteProjection.capabilityDigest);

  const auto expectedDirections = makeSparseExpertDirections(
    capability, mainProviderName, remoteProviderName, requester, requestId,
    planDigest, groupId, epoch, dispatchOperation, returnOperation);
  const auto dispatchPrefix = native
    ? makeProducerDataPrefix(mainProviderName, "NDNSF-DI", "tensor")
    : ndn::Name(expectedDirections.dispatch.edge.plannedDataName);
  const auto returnPrefix = native
    ? makeProducerDataPrefix(remoteProviderName, "NDNSF-DI", "tensor")
    : ndn::Name(expectedDirections.returned.edge.plannedDataName);
  std::atomic<std::size_t> dispatchInterests{0}, returnInterests{0};
  struct StreamTraffic
  {
    std::set<ndn::Name> roots;
    std::size_t packets = 0;
    std::size_t wireBytes = 0;
    bool wrongProducer = false;
  } traffic[3];
  std::vector<ndn::signal::ScopedConnection> dataObservers;
  const auto otherPrefix = makeProducerDataPrefix(unselectedProviderName, "NDNSF-DI", "tensor");
  for (std::size_t i = 0; i < 3; ++i) {
    dataObservers.emplace_back(environment.providerFace(i).onSendData.connect(
      [&, i](const ndn::Data& data) {
        const auto& name = data.getName();
        const bool dispatch = dispatchPrefix.isPrefixOf(name);
        const bool returned = returnPrefix.isPrefixOf(name);
        if (!dispatch && !returned && !otherPrefix.isPrefixOf(name))
          return;
        auto& counts = traffic[i];
        counts.wrongProducer |= !((i == 0 && dispatch) || (i == 1 && returned));
        ++counts.packets;
        counts.wireBytes += data.wireEncode().size();
        if (name.get(-1) == ndn::name::Component("MANIFEST") &&
            counts.roots.size() <= capability.operationCount() / 2)
          counts.roots.insert(name);
      }));
  }
  ndn::signal::ScopedConnection observeDispatch(environment.providerFace(1).onSendInterest.connect(
    [&](const ndn::Interest& interest) {
      if (dispatchPrefix.isPrefixOf(interest.getName()))
        ++dispatchInterests;
    }));
  ndn::signal::ScopedConnection observeReturn(environment.providerFace(0).onSendInterest.connect(
    [&](const ndn::Interest& interest) {
      if (returnPrefix.isPrefixOf(interest.getName()))
        ++returnInterests;
    }));

  std::map<std::string, ndn::Name> certificateByProvider;
  certificateByProvider.emplace(mainProviderName.toUri(),
    environment.provider(0).getSigningCertificateName());
  certificateByProvider.emplace(remoteProviderName.toUri(),
    environment.provider(1).getSigningCertificateName());

  const auto recordError = [state] (std::string message) {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->error.empty())
      state->error = std::move(message);
    state->failed.store(true);
  };

  const auto decodeInt64 = [] (const NamedTensor& tensor) {
    if (tensor.elementType != TensorElementType::Int64 ||
        tensor.payload.size() % sizeof(std::int64_t) != 0)
      throw std::runtime_error("invalid Int64 tensor");
    std::vector<std::int64_t> values(
      tensor.payload.size() / sizeof(std::int64_t));
    if (!values.empty())
      std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
    return values;
  };
  const auto decodeFloat32 = [] (const NamedTensor& tensor) {
    if (tensor.elementType != TensorElementType::Float32 ||
        tensor.payload.size() % sizeof(float) != 0)
      throw std::runtime_error("invalid Float32 tensor");
    std::vector<float> values(tensor.payload.size() / sizeof(float));
    if (!values.empty())
      std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
    return values;
  };

  ndn::KeyChain* const keyChain = &environment.keyChain();
  const auto installProjection =
    [state, keyChain, requestIdUri, expectedService = serviceName,
     expectedRequester = requester, planDigest, groupId, epoch,
     certificateByProvider, mainProviderName, remoteProviderName] (
      ServiceProvider::CollaborationContext& context,
      const std::string& expectedRole,
      const ndn::Name& expectedProvider,
      std::uint64_t expectedRank) {
    if (context.sessionId() != requestIdUri)
      throw std::runtime_error("collaboration session differs from request");
    if (context.requesterName() != expectedRequester)
      throw std::runtime_error("collaboration requester differs from User");
    if (context.assignment().service != expectedService)
      throw std::runtime_error("collaboration service differs from plan");
    if (context.assignment().role != expectedRole)
      throw std::runtime_error("collaboration role differs from selected role");
    if (context.localProvider() != expectedProvider)
      throw std::runtime_error("collaboration handler ran on the wrong Provider");
    if (context.assignment().selectionDigest.empty())
      throw std::runtime_error("collaboration selection digest is empty");
    if (!context.hasCurrentWorkAuthority())
      throw std::runtime_error("collaboration context lost current work authority");
    const auto& assignments = context.assignment().roleProviders;
    const auto main = assignments.find("main");
    const auto remote = assignments.find("remote");
    if (assignments.size() != 2 ||
        main == assignments.end() || main->second != mainProviderName ||
        remote == assignments.end() || remote->second != remoteProviderName)
      throw std::runtime_error("selected collaboration has the wrong role mapping");

    const auto& payload = context.assignment().assignmentPayload;
    if (payload.empty())
      throw std::runtime_error("selected participant carried no capability bytes");
    const ProviderGroupBytes encoded(payload.begin(), payload.end());
    auto projection = ProviderGroupCoordinator::decodeCapability(encoded);
    if (projection.requestId != requestIdUri ||
        projection.planDigest != planDigest ||
        projection.groupId != groupId || projection.epoch != epoch)
      throw std::runtime_error("capability binding differs from the request");
    const auto localUri = context.localProvider().toUri();
    if (projection.wrappedEpochKeyByProvider.size() != 1 ||
        projection.wrappedEpochKeyByProvider.count(localUri) != 1)
      throw std::runtime_error("assignment is not this Provider's projection");

    const auto certificate = certificateByProvider.find(localUri);
    if (certificate == certificateByProvider.end())
      throw std::runtime_error("no fixture certificate for local Provider");
    ProviderGroupCoordinatorOptions options;
    options.localProvider = localUri;
    options.unwrapEpochKey = [state, keyChain, localUri,
                              certificate = certificate->second] (
      const std::string& recipient, const ProviderGroupBytes& wrapped) {
      if (recipient != localUri)
        throw std::runtime_error("epoch-key unwrap targets another Provider");
      std::lock_guard<std::mutex> lock(state->keyChainMutex);
      const auto key = ndn_service_framework::unwrapSelectionGatedInputKey(
        ndn::Buffer(wrapped.begin(), wrapped.end()), certificate, *keyChain);
      return ProviderGroupBytes(key.begin(), key.end());
    };
    auto coordinator =
      std::make_shared<ProviderGroupCoordinator>(std::move(options));
    coordinator->installCapability(std::move(projection), ProviderGroupBytes{},
                                   true);
    const auto member =
      coordinator->findMemberBindingByProviderUri(localUri);
    if (!member || std::string(member->rank) != std::to_string(expectedRank))
      throw std::runtime_error("Provider rank differs from the selected role");
    const auto& installed = coordinator->capability();
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (expectedRole == "main") {
        state->mainProjectionEnvelopes =
          installed.wrappedEpochKeyByProvider.size();
        state->mainCapabilityDigest = installed.capabilityDigest;
      }
      else {
        state->remoteProjectionEnvelopes =
          installed.wrappedEpochKeyByProvider.size();
        state->remoteCapabilityDigest = installed.capabilityDigest;
      }
    }
    return coordinator;
  };

  const auto mainCertificate = certificateByProvider.at(mainProviderName.toUri());
  auto inputAad = recipientAssignmentAssociatedData(
    requester, mainProviderName, serviceName, requestId, groupId, planDigest);
  const auto remoteCertificate = certificateByProvider.at(remoteProviderName.toUri());
  if (gather) {
    const auto peer = recipientAssignmentAssociatedData(
      requester, remoteProviderName, serviceName, requestId, groupId, planDigest);
    inputAad.insert(inputAad.end(), peer.begin(), peer.end());
  }
  auto mainHandler =
    [state, recordError, installProjection, native, placement, backend, poll,
     keyChain, mainCertificate, inputAad, selectedExpertIds, activation,
     expectedMain = mainProviderName, expectedRemote = remoteProviderName,
     sessionId, requester, requestId, planDigest, groupId, epoch,
     dispatchOperation, returnOperation, idShape, activationShape,
     outputRowsShape, decodeInt64, decodeFloat32] (
      ServiceProvider::CollaborationContext& context,
      const RequestMessage& request) {
    state->handlerCalls[0].fetch_add(1);
    try {
      auto coordinator =
        installProjection(context, "main", expectedMain, 0);
      if (native) {
        NativeExpertStream stream(context, coordinator, placement, backend.blocks);
        if (poll)
          stream.enableSerialPolling();
        const auto input = [&] {
          std::lock_guard<std::mutex> lock(state->keyChainMutex);
          return openExpertPrompt(request.getPayload(), mainCertificate, *keyChain, inputAad);
        }();
        const auto tokens = runSelectedExpertBackend(stream, backend, input);
        const auto answer = encodeInt64Values(tokens);
        if (!context.hasCurrentWorkAuthority())
          throw std::runtime_error("native final response lost authority");
        context.publishFinalResponse(ndn::Buffer(answer.begin(), answer.end()));
        state->mainFinished.store(true);
        return;
      }
      const auto directions = makeSparseExpertDirections(
        coordinator->capability(), expectedMain, expectedRemote, requester,
        requestId, planDigest, groupId, epoch, dispatchOperation,
        returnOperation);
      NdnsfCollaborationDependencyIo io(
        context, 10000, 7000, 60000, coordinator, nullptr, 1);

      std::vector<std::uint8_t> activationPayload;
      appendFloat32(activationPayload, activation);
      const TensorBundle dispatchBundle = makeEncodedTensorBundle(
        directions.dispatch.endpoint.tensorId,
        {NamedTensor{"selected_expert_ids", TensorElementType::Int64,
                     idShape, encodeInt64Values(selectedExpertIds)},
         NamedTensor{"shared_activation", TensorElementType::Float32,
                     activationShape, std::move(activationPayload)}});
      io.publishOutput(sessionId, directions.dispatch.edge, dispatchBundle);
      state->dispatchPublishes.fetch_add(1);

      auto returnFuture =
        io.prefetchInput(sessionId, directions.returned.edge);
      if (returnFuture.wait_for(std::chrono::seconds(15)) !=
          std::future_status::ready)
        throw std::runtime_error("expert return fetch did not complete");
      const auto returnedBundle = returnFuture.get();
      const auto returnedTensors = decodeTensorBundle(returnedBundle.payload);
      if (returnedTensors.size() != 2U)
        throw std::runtime_error("expert return tensor count mismatch");
      const auto& returnedIdsTensor =
        findTensor(returnedTensors, "expert_output_ids");
      const auto& returnedRowsTensor =
        findTensor(returnedTensors, "expert_output_rows");
      if (returnedIdsTensor.elementType != TensorElementType::Int64 ||
          returnedIdsTensor.shape != idShape ||
          returnedRowsTensor.elementType != TensorElementType::Float32 ||
          returnedRowsTensor.shape != outputRowsShape)
        throw std::runtime_error("expert return tensor shape or class mismatch");
      const auto returnedIds = decodeInt64(returnedIdsTensor);
      const auto returnedRows = decodeFloat32(returnedRowsTensor);
      if (returnedIds != selectedExpertIds)
        throw std::runtime_error("expert return IDs differ from dispatch IDs");
      if (returnedRows.size() !=
          selectedExpertIds.size() * activation.size())
        throw std::runtime_error("expert return row width differs from input");
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->returnIdShape = returnedIdsTensor.shape;
        state->returnRowsShape = returnedRowsTensor.shape;
        state->returnIdType = returnedIdsTensor.elementType;
        state->returnRowsType = returnedRowsTensor.elementType;
        state->returnIds = returnedIds;
        state->returnRows = returnedRows;
      }

      const auto expectLogicError = [] (const char* message, const auto& action) {
        try {
          action();
        }
        catch (const std::logic_error&) {
          return;
        }
        throw std::runtime_error(std::string(message) + " was accepted");
      };
      const auto dispatchIndex = directions.dispatch.edge.collectiveOperationIndex;
      expectLogicError("incorrect retirement index", [&] {
        io.retireSerialMemberOutput(dispatchIndex + 1);
      });
      io.retireSerialMemberOutput(dispatchIndex);
      expectLogicError("duplicate retirement", [&] {
        io.retireSerialMemberOutput(dispatchIndex);
      });
      expectLogicError("dispatch republish after retirement", [&] {
        io.publishOutput(sessionId, directions.dispatch.edge, dispatchBundle);
      });

      const auto localRow = toyExpertOutput(0, activation);
      const std::vector<std::int64_t> routeOrder{2, 0, 1};
      const std::vector<float> routeWeights{0.5F, 0.25F, 0.25F};
      std::vector<float> merged(activation.size(), 0.0F);
      for (std::size_t position = 0; position < routeOrder.size();
           ++position) {
        const auto expertId = routeOrder[position];
        std::vector<float> row;
        if (expertId == 0)
          row = localRow;
        else {
          const auto found = std::find(returnedIds.begin(),
                                       returnedIds.end(), expertId);
          if (found == returnedIds.end())
            throw std::runtime_error("merged expert row is absent");
          const auto rowIndex =
            static_cast<std::size_t>(found - returnedIds.begin());
          row.assign(returnedRows.begin() + rowIndex * activation.size(),
                     returnedRows.begin() +
                       (rowIndex + 1) * activation.size());
        }
        for (std::size_t index = 0; index < merged.size(); ++index)
          merged[index] += routeWeights[position] * row[index];
      }
      if (!context.hasCurrentWorkAuthority())
        throw std::runtime_error("main context lost authority before response");
      std::vector<std::uint8_t> mergedPayload;
      appendFloat32(mergedPayload, merged);
      context.publishFinalResponse(
        ndn::Buffer(mergedPayload.begin(), mergedPayload.end()));
    }
    catch (const std::exception& error) {
      state->mainFailureMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
      recordError(std::string("main handler failed: ") + error.what());
    }
    catch (...) {
      recordError("main handler failed");
    }
    state->mainFinished.store(true);
  };

  auto remoteHandler =
    [state, recordError, installProjection, native, placement, backend, poll,
     gather, remoteCertificate, keyChain, inputAad, selectedExpertIds, activation,
     expectedMain = mainProviderName, expectedRemote = remoteProviderName,
     sessionId, requester, requestId, planDigest, groupId, epoch,
     dispatchOperation, returnOperation, idShape, activationShape,
     outputRowsShape, decodeInt64, decodeFloat32] (
      ServiceProvider::CollaborationContext& context,
      const RequestMessage& request) {
    state->handlerCalls[1].fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->activeRemote = &context;
    }
    const auto clearActive = ndn::make_scope_exit([state] {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->activeRemote = nullptr;
    });
    try {
      auto coordinator =
        installProjection(context, "remote", expectedRemote, 1);
      if (native) {
        NativeExpertStream stream(context, coordinator, placement, backend.blocks);
        if (poll)
          stream.enableSerialPolling();
        std::vector<std::int64_t> prompt;
        if (gather) {
          std::lock_guard<std::mutex> lock(state->keyChainMutex);
          prompt = openExpertPrompt(request.getPayload(), remoteCertificate, *keyChain, inputAad, true);
        }
        auto local = prepareSelectedExpertBackend(backend, false);
        if (!stream.runStrata(local, prompt).empty())
          throw std::runtime_error("expert peer generated tokens");
        if (!context.completeRole())
          throw std::runtime_error("native expert terminal rejected");
        state->remoteFinished.store(true);
        return;
      }
      const auto directions = makeSparseExpertDirections(
        coordinator->capability(), expectedMain, expectedRemote, requester,
        requestId, planDigest, groupId, epoch, dispatchOperation,
        returnOperation);
      NdnsfCollaborationDependencyIo io(
        context, 10000, 7000, 60000, coordinator, nullptr, 1);

      auto dispatchFuture =
        io.prefetchInput(sessionId, directions.dispatch.edge);
      if (dispatchFuture.wait_for(std::chrono::seconds(15)) !=
          std::future_status::ready)
        throw std::runtime_error("expert dispatch fetch did not complete");
      const auto dispatchBundle = dispatchFuture.get();
      const auto dispatchTensors = decodeTensorBundle(dispatchBundle.payload);
      if (dispatchTensors.size() != 2U)
        throw std::runtime_error("expert dispatch tensor count mismatch");
      const auto& idsTensor =
        findTensor(dispatchTensors, "selected_expert_ids");
      const auto& activationTensor =
        findTensor(dispatchTensors, "shared_activation");
      if (idsTensor.elementType != TensorElementType::Int64 ||
          idsTensor.shape != idShape ||
          activationTensor.elementType != TensorElementType::Float32 ||
          activationTensor.shape != activationShape)
        throw std::runtime_error(
          "expert dispatch tensor shape or class mismatch");
      const auto admittedIds = decodeInt64(idsTensor);
      const auto admittedActivation = decodeFloat32(activationTensor);
      if (admittedIds != selectedExpertIds || admittedActivation != activation)
        throw std::runtime_error("expert dispatch payload changed in transit");
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->dispatchIdShape = idsTensor.shape;
        state->dispatchActivationShape = activationTensor.shape;
        state->dispatchIdType = idsTensor.elementType;
        state->dispatchActivationType = activationTensor.elementType;
        state->dispatchIds = admittedIds;
        state->dispatchActivation = admittedActivation;
      }

      std::vector<std::uint8_t> rowsPayload;
      for (const auto expertId : admittedIds)
        appendFloat32(rowsPayload,
                      toyExpertOutput(expertId, admittedActivation));
      const TensorBundle returnBundle = makeEncodedTensorBundle(
        directions.returned.endpoint.tensorId,
        {NamedTensor{"expert_output_ids", TensorElementType::Int64,
                     idShape, encodeInt64Values(admittedIds)},
         NamedTensor{"expert_output_rows", TensorElementType::Float32,
                     outputRowsShape, std::move(rowsPayload)}});
      if (!context.hasCurrentWorkAuthority())
        throw std::runtime_error("remote context lost authority before return");
      io.publishOutput(sessionId, directions.returned.edge, returnBundle);
      state->returnPublishes.fetch_add(1);
      if (!context.completeRole())
        throw std::runtime_error("remote role completion was rejected");
    }
    catch (const std::exception& error) {
      recordError(std::string("remote handler failed: ") + error.what());
    }
    catch (...) {
      recordError("remote handler failed");
    }
    state->remoteFinished.store(true);
  };

  auto unselectedHandler =
    [state, recordError] (ServiceProvider::CollaborationContext&,
                          const RequestMessage&) {
    state->handlerCalls[2].fetch_add(1);
    recordError("unselected Provider collaboration handler was invoked");
  };

  std::vector<ServiceProvider::ServiceRegistration> registrations;
  registrations.reserve(3);
  for (std::size_t index = 0; index < 3; ++index) {
    auto& provider = environment.provider(index);
    provider.setUseTokens(true);
    auto ackHandler = [state, index, timeoutMs] (const RequestMessage& request) {
      state->ackCalls[index].fetch_add(1);
      ServiceProvider::AckDecision decision;
      decision.status = matchesExpertProfile(request, testExpertProfile());
      decision.pendingStateTtlMs = timeoutMs;
      decision.payload = testExpertProfile();
      return decision;
    };
    if (index == 0) {
      registrations.push_back(provider.addScopedCollaborationHandler(
        serviceName, {"main", "remote"}, ackHandler, mainHandler));
    }
    else if (index == 1) {
      registrations.push_back(provider.addScopedCollaborationHandler(
        serviceName, {"main", "remote"}, ackHandler, remoteHandler));
    }
    else {
      registrations.push_back(provider.addScopedCollaborationHandler(
        serviceName, {"main", "remote"}, ackHandler, unselectedHandler));
    }
  }
  environment.user().setUseTokens(true);
  environment.enableProductionIngressForTest();

  CollaborationPlan plan;
  const int ackCollectionMs = 1500;
  plan.ackCollectionTimeMs = ackCollectionMs;
  plan.timeoutMs = timeoutMs;
  CollaborationRoleSpec mainRole;
  mainRole.role = "main";
  mainRole.service = serviceName;
  mainRole.terminalResponseOwner = true;
  CollaborationRoleSpec remoteRole;
  remoteRole.role = "remote";
  remoteRole.service = serviceName;
  plan.roles = {std::move(mainRole), std::move(remoteRole)};
  plan.participantSelector =
    std::make_shared<SparseExpertProjectionSelection>(
      std::map<std::string, ndn::Name>{{"main", mainProviderName},
                                       {"remote", remoteProviderName}},
      capability);

  const std::string requestText = "sparse-expert-request";
  ndn::Buffer requestPayload(
    reinterpret_cast<const std::uint8_t*>(requestText.data()),
    requestText.size());
  if (native) {
    // Both recipients must use their own wrap and the same bound ciphertext.
    const auto mainKey = environment.provider(0).getSigningKeyName();
    const auto publicKey = environment.keyChain().getPib()
      .getIdentity(mainKey.getPrefix(-2)).getKey(mainKey).getPublicKey();
    if (gather) {
      const auto key = environment.provider(1).getSigningKeyName();
      const auto peerKey = environment.keyChain().getPib()
        .getIdentity(key.getPrefix(-2)).getKey(key).getPublicKey();
      requestPayload = sealExpertPrompt(prompt, publicKey, inputAad, peerKey);
      BOOST_CHECK_THROW(openExpertPrompt(requestPayload, remoteCertificate,
        environment.keyChain(), ndn::Buffer{}, true), std::exception);
    }
    else {
      requestPayload = sealExpertPrompt(prompt, publicKey, inputAad);
      BOOST_CHECK_THROW(openExpertPrompt(requestPayload, remoteCertificate,
        environment.keyChain(), inputAad, true), std::exception);
    }
    const auto envelope = nativeParseJson(std::string(requestPayload.begin(), requestPayload.end()), 2);
    const auto wrapped = selectionGatedUnhex(envelope.at("key").get<std::string>());
    BOOST_CHECK_THROW(unwrapSelectionGatedInputKey(wrapped,
      certificateByProvider.at(remoteProviderName.toUri()), environment.keyChain()),
      std::exception);
  }
  const auto ackCoverage = [] (const std::vector<AckCandidate>& candidates) {
    std::set<std::string> providers;
    for (const auto& candidate : candidates) {
      if (candidate.ack.getStatus())
        providers.insert(candidate.providerName.toUri());
    }
    return providers.size() >= 3;
  };
  using ndn_service_framework::test::FaultProfile;
  using ndn_service_framework::test::RequestScope;
  std::optional<RequestScope> lossScope;
  const auto firstDroppedReturnMs = std::make_shared<std::atomic<std::int64_t>>(0);
  if (dropDecodeReturn) {
    FaultProfile faults;
    faults.dropDataPredicate = [firstDroppedReturnMs, returnPrefix, fixed]
                               (const ndn::Data& packet) {
      const auto& name = packet.getName();
      // Leave the first row available on the two-segment fixed return.
      const bool drop = returnPrefix.isPrefixOf(name) && name.get(-1).isSegment() &&
        (!fixed || name.get(-1).toSegment() == 1) &&
        name.toUri(ndn::name::UriFormat::CANONICAL).find(
          fixed ? "/8=OP/8=EXPERT_RETURN/8=INDEX/8=5/" :
                  "/8=OP/8=EXPERT_RETURN/8=INDEX/8=3/") != std::string::npos;
      if (drop) {
        auto expected = std::int64_t{0};
        firstDroppedReturnMs->compare_exchange_strong(expected,
          std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
      }
      return drop;
    };
    lossScope.emplace(environment.beginRequest(requestIdUri, std::move(faults)));
  }
  bool staleClosureRejected = false;
  const auto returnedRequestId = environment.user().BeginCollaborationWithProviders(
    serviceName, requestPayload, ackCollectionMs, timeoutMs,
    [&, state, plan, recordError] (const CollaborationAckClosure& closure) {
      state->ackClosed.store(true);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->ackProviders.clear();
        std::size_t positive = 0;
        for (const auto& candidate : closure.candidates) {
          state->ackProviders.push_back(candidate.providerName);
          if (matchesExpertProfile(candidate.ack, testExpertProfile()))
            ++positive;
        }
        state->ackCandidates.store(closure.candidates.size());
        state->positiveAcks.store(positive);
      }
      try {
        if (closure.digest.empty())
          throw std::runtime_error("ACK closure has no digest");
        auto stale = closure.digest;
        stale.back() = stale.back() == '0' ? '1' : '0';
        try {
          (void)environment.user().CommitCollaborationPlan(
            closure.requestId, stale, plan);
        }
        catch (const std::invalid_argument& error) {
          staleClosureRejected =
            std::string(error.what()) == "collaboration ACK_CLOSED digest mismatch";
        }
        if (!staleClosureRejected ||
            std::any_of(std::begin(state->handlerCalls), std::end(state->handlerCalls),
                        [](const auto& calls) { return calls.load() != 0; }))
          throw std::runtime_error("stale ACK closure admitted Provider work");
        const bool committed = environment.user().CommitCollaborationPlan(
          closure.requestId, closure.digest, plan);
        state->planCommitted.store(committed);
        if (!committed)
          recordError("collaboration plan commit returned false");
      }
      catch (const std::exception& error) {
        recordError(std::string("collaboration plan commit failed: ") +
                    error.what());
      }
      catch (...) {
        recordError("collaboration plan commit failed");
      }
    },
    [state] (const ResponseMessage& response) {
      const auto payload = response.getPayload();
      std::lock_guard<std::mutex> lock(state->mutex);
      state->responsePayload.assign(payload.begin(), payload.end());
      state->responseStatus.store(response.getStatus());
      if (!response.getStatus()) {
        state->error = "Provider final response failed: " +
                       response.getErrorInfo();
        state->failed.store(true);
      }
      state->responseReceived.store(true);
    },
    [state] (const ndn::Name&) { state->timedOut.store(true); },
    requestId, ackCoverage, {}, std::nullopt, {}, {}, {}, {}, nullptr, testExpertProfile());
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);
  if (lossScope) environment.markRequestPublished(*lossScope);

  const auto terminal = [state] {
    return state->responseReceived.load() || state->timedOut.load() ||
           state->failed.load();
  };
  const auto deadline =
    std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (!terminal() && std::chrono::steady_clock::now() < deadline)
    environment.pumpUntil(terminal);
  const bool reachedTerminal = terminal();
  if (dropDecodeReturn) {
    BOOST_REQUIRE(reachedTerminal);
    BOOST_REQUIRE_GT(firstDroppedReturnMs->load(), 0);
    BOOST_CHECK(!state->timedOut.load());
    BOOST_CHECK(state->failed.load());
    BOOST_CHECK(!state->responseStatus.load());
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->activeRemote)
        state->activeRemote->revokeCurrentWorkAuthority();
      BOOST_CHECK_EQUAL(state->error,
        "main handler failed: exact expert return exceeded its no-progress deadline");
    }
    const auto elapsed = state->mainFailureMs.load() - firstDroppedReturnMs->load();
    BOOST_CHECK_GE(elapsed, 750);
    BOOST_CHECK_LT(elapsed, 5000);
    environment.pumpUntil([state] {
      return state->mainFinished.load() && state->remoteFinished.load();
    });
    BOOST_CHECK(state->mainFinished.load());
    BOOST_CHECK(state->remoteFinished.load());
    BOOST_CHECK_EQUAL(environment.provider(0).evictImsPrefixForTest(dispatchPrefix), 0U);
    BOOST_CHECK_EQUAL(environment.provider(1).evictImsPrefixForTest(returnPrefix), 0U);
    return;
  }
  const auto drainDeadline =
    std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while ((!state->mainFinished.load() || !state->remoteFinished.load()) &&
         std::chrono::steady_clock::now() < drainDeadline) {
    environment.pumpUntil([state] {
      return state->mainFinished.load() && state->remoteFinished.load();
    });
  }
  BOOST_REQUIRE_MESSAGE(reachedTerminal,
    "sparse expert collaboration did not reach a terminal state");
  if (!fault.empty()) {
    // A rejected terminal has no echo. Drive both Faces through the same
    // bounded drain above so the other role can observe its progress deadline.
    BOOST_REQUIRE(state->mainFinished.load() && state->remoteFinished.load());
    BOOST_CHECK(state->failed.load());
    BOOST_CHECK(!state->responseStatus.load());
    BOOST_CHECK(!state->timedOut.load());
    BOOST_CHECK_NE(state->error.find("DI_EP_GATHER_MISMATCH"), std::string::npos);
    BOOST_CHECK_EQUAL(environment.provider(0).evictImsPrefixForTest(dispatchPrefix), 0U);
    BOOST_CHECK_EQUAL(environment.provider(1).evictImsPrefixForTest(returnPrefix), 0U);
    return;
  }
  BOOST_REQUIRE_MESSAGE(state->error.empty(), state->error);
  BOOST_REQUIRE(state->mainFinished.load());
  BOOST_REQUIRE(state->remoteFinished.load());

  BOOST_CHECK(!state->timedOut.load());
  BOOST_REQUIRE(state->ackClosed.load());
  BOOST_CHECK_EQUAL(state->ackCandidates.load(), 3U);
  BOOST_CHECK_EQUAL(state->positiveAcks.load(), 3U);
  std::set<ndn::Name> acknowledgedProviders(state->ackProviders.begin(),
                                            state->ackProviders.end());
  BOOST_CHECK_EQUAL(acknowledgedProviders.size(), 3U);
  BOOST_CHECK(acknowledgedProviders.count(mainProviderName) == 1);
  BOOST_CHECK(acknowledgedProviders.count(remoteProviderName) == 1);
  BOOST_CHECK(acknowledgedProviders.count(unselectedProviderName) == 1);
  BOOST_CHECK(state->planCommitted.load());
  BOOST_CHECK(staleClosureRejected);

  for (std::size_t index = 0; index < 3; ++index)
    BOOST_CHECK_GE(state->ackCalls[index].load(), 1U);
  BOOST_CHECK_EQUAL(state->handlerCalls[0].load(), 1U);
  BOOST_CHECK_EQUAL(state->handlerCalls[1].load(), 1U);
  BOOST_CHECK_EQUAL(state->handlerCalls[2].load(), 0U);
  if (!native) {
    BOOST_CHECK_EQUAL(state->dispatchPublishes.load(), 1U);
    BOOST_CHECK_EQUAL(state->returnPublishes.load(), 1U);
  }
  BOOST_CHECK_GT(dispatchInterests.load(), 0U);
  BOOST_CHECK_GT(returnInterests.load(), 0U);
  BOOST_CHECK_EQUAL(state->mainProjectionEnvelopes, 1U);
  BOOST_CHECK_EQUAL(state->remoteProjectionEnvelopes, 1U);
  BOOST_CHECK_EQUAL(state->mainCapabilityDigest,
                    state->remoteCapabilityDigest);
  BOOST_CHECK(!state->mainCapabilityDigest.empty());

  if (native) {
    BOOST_REQUIRE(state->responseReceived.load());
    BOOST_CHECK(state->responseStatus.load());
    const auto answer = encodeInt64Values(expected);
    BOOST_CHECK(state->responsePayload == ndn::Buffer(answer.begin(), answer.end()));
    for (const auto& counts : traffic)
      BOOST_CHECK(!counts.wrongProducer);
    BOOST_CHECK_EQUAL(traffic[2].packets, 0U);
    using Oracle = ndn_service_framework::test::TensorOriginalOracle;
    const auto hasPending = [&](std::size_t rank, const ndn::Name& prefix) {
      const auto names = Oracle::pendingExactNames(environment.provider(rank));
      return std::any_of(names.begin(), names.end(),
                         [&](const auto& name) { return prefix.isPrefixOf(name); });
    };
    BOOST_CHECK(!hasPending(0, dispatchPrefix));
    BOOST_CHECK(!hasPending(1, returnPrefix));
    // Every dispatch was acknowledged by a validated return. The last
    // return is still needed for terminal retransmission (root + 2 segments).
    BOOST_CHECK_EQUAL(environment.provider(0).evictImsPrefixForTest(dispatchPrefix), 0U);
    const auto returnPackets = environment.provider(1).evictImsPrefixForTest(returnPrefix);
    if (gather) {
      BOOST_CHECK_EQUAL(returnPackets, 1U);
      for (int i = 0; i < 2; ++i) {
        BOOST_CHECK(traffic[i].roots.empty());
        BOOST_CHECK_GE(traffic[i].packets, 5U);
      }
      return;
    }
    BOOST_CHECK_EQUAL(returnPackets, 3U);
    if (exactDecodeReturns) {
      // The acknowledged decode members are gone. Only the prompt
      // response and the terminal confirmation have roots.
      BOOST_CHECK_EQUAL(traffic[1].roots.size(), 2U);
    }
    else {
      BOOST_CHECK_EQUAL(traffic[0].roots.size(), traffic[1].roots.size());
    }
    BOOST_CHECK_LE(traffic[0].roots.size(), backend.blocks + 1);
    if (config)
      BOOST_CHECK_GT(traffic[0].roots.size(), backend.launch.totalLayers);
    else
      BOOST_CHECK_EQUAL(traffic[0].roots.size(), fixed ? 2U : 3U);
    BOOST_TEST_MESSAGE("Selected EP prompt=" << prompt.size() << " generated=" << expected.size()
      << " dispatchInterests=" << dispatchInterests << " returnInterests=" << returnInterests
      << " pairs=" << traffic[0].roots.size()
      << " dispatchPackets=" << traffic[0].packets << " returnPackets=" << traffic[1].packets
      << " dispatchBytes=" << traffic[0].wireBytes << " returnBytes=" << traffic[1].wireBytes);
    return;
  }
  BOOST_CHECK(state->dispatchIdType == TensorElementType::Int64);
  BOOST_CHECK(state->dispatchIdShape == idShape);
  BOOST_CHECK(state->dispatchActivationType == TensorElementType::Float32);
  BOOST_CHECK(state->dispatchActivationShape == activationShape);
  BOOST_CHECK(state->returnIdType == TensorElementType::Int64);
  BOOST_CHECK(state->returnIdShape == idShape);
  BOOST_CHECK(state->returnRowsType == TensorElementType::Float32);
  BOOST_CHECK(state->returnRowsShape == outputRowsShape);
  BOOST_CHECK(state->dispatchIds == selectedExpertIds);
  BOOST_CHECK(state->dispatchActivation == activation);
  BOOST_CHECK(state->returnIds == selectedExpertIds);

  const std::vector<float> expectedRows{5, 8, 11, 14, 3, 5, 7, 9};
  BOOST_CHECK(state->returnRows == expectedRows);

  const std::vector<float> expectedMerged{3.5F, 5.75F, 8.0F, 10.25F};
  std::vector<std::uint8_t> expectedPayload;
  appendFloat32(expectedPayload, expectedMerged);

  BOOST_REQUIRE(state->responseReceived.load());
  BOOST_CHECK(state->responseStatus.load());
  BOOST_CHECK(state->responsePayload ==
              ndn::Buffer(expectedPayload.begin(), expectedPayload.end()));
  BOOST_TEST_MESSAGE(
    "T012 selected sparse expert ACKs=" << state->ackCandidates.load()
      << " dispatch=" << state->dispatchPublishes.load()
      << " return=" << state->returnPublishes.load()
      << " handlers=" << state->handlerCalls[0].load() << "/"
      << state->handlerCalls[1].load() << "/"
      << state->handlerCalls[2].load());
}

BOOST_AUTO_TEST_CASE(SelectedProvidersExecuteSparseExpertDispatch)
{
  runSelectedExpertProviders(false);
}

BOOST_AUTO_TEST_CASE(SelectedProvidersExecuteNativeExpertStream)
{
  runSelectedExpertProviders(true);
}

BOOST_AUTO_TEST_CASE(SelectedProvidersDeriveExactDecodeReturnGeometry)
{
  runSelectedExpertProviders(true, NativeExpertStream::DecodeTransfer::EXACT_RETURNS);
}

BOOST_AUTO_TEST_CASE(SelectedProvidersEndExactDecodeReadOnMissingProgress)
{
  runSelectedExpertProviders(true, NativeExpertStream::DecodeTransfer::EXACT_RETURNS, true);
}

BOOST_AUTO_TEST_CASE(DualTrunksExchangeOrderedRowsAndRetirePreviousRound)
{
  runSelectedExpertProviders(true, NativeExpertStream::DecodeTransfer::GATHER);
}

BOOST_AUTO_TEST_CASE(DualTrunksPollForOrderedRows)
{
  runSelectedExpertProviders(true, NativeExpertStream::DecodeTransfer::GATHER, false, {}, true);
}

BOOST_AUTO_TEST_CASE(DualTrunksRejectDifferentSlotOrder)
{
  runSelectedExpertProviders(true, NativeExpertStream::DecodeTransfer::GATHER, false, "gatherOrder");
}

BOOST_AUTO_TEST_CASE(DualTrunksRejectDifferentLastToken)
{
  runSelectedExpertProviders(true, NativeExpertStream::DecodeTransfer::GATHER, false, "gatherToken");
}

BOOST_AUTO_TEST_CASE(SerialFixedDecodePreservesBothContributionRows)
{
  runSelectedExpertProviders(true, NativeExpertStream::DecodeTransfer::EXACT_BOTH_DIRECTION_MAC);
}

BOOST_AUTO_TEST_CASE(SerialFixedDecodeFailsOnMissingSecondReturnSegment)
{
  runSelectedExpertProviders(true, NativeExpertStream::DecodeTransfer::EXACT_BOTH_DIRECTION_MAC,
                             true);
}

BOOST_AUTO_TEST_CASE(SerialFixedDecodePollsForOrderedRows)
{
  runSelectedExpertProviders(true, NativeExpertStream::DecodeTransfer::EXACT_BOTH_DIRECTION_MAC,
                             false, {}, true);
}

BOOST_AUTO_TEST_CASE(SerialFixedDecodePollingFailsOnMissingSecondReturnSegment)
{
  runSelectedExpertProviders(true, NativeExpertStream::DecodeTransfer::EXACT_BOTH_DIRECTION_MAC,
                             true, {}, true);
}

BOOST_AUTO_TEST_CASE(SerialEndpointMatchesCertifiedProjectionAtEveryIndex)
{
  NativeTensorEndpointV3 ep;
  ep.producerNamespace = "/test/compute";
  ep.requester = "/test/requester";
  ep.requestId = "/ep/independent";
  ep.attempt = 2;
  ep.planDigest = nativePlanningDigest("plan");
  ep.groupId = "peer-1";
  ep.groupEpoch = "3";
  ep.operation = "EXPERT_DISPATCH";
  ep.sourceKind = "ROLE";
  ep.producerRole = "main";
  ep.consumerRole = "expert-one";
  ep.consumerRoles = {ep.consumerRole};
  ep.tensorId = "expert_dispatch";
  ep.bundleTensorNames = {"selected_expert_ids", "shared_activation"};
  ep.layoutDigest = nativePlanningDigest("input");
  ep.targetLayoutDigest = nativePlanningDigest("output");
  ep.tensorDigest = nativePlanningDigest("tensor");
  ep.segmentCount = 32;
  ep.segmentManifest = TensorSegmentManifestGeometry{32, 7000, true};
  ep.securityProfile = "NDNSF_DATA_V1";
  ep.noProgressDeadlineMs = 500;
  ep.hardDeadlineMs = 30000;

  ndnsf::di::detail::TensorEndpointSeries series(ep);
  const auto first = series.project(0);
  const auto checkBundle = [](const DependencyEdge& edge) {
    const auto json = nativeCanonicalJson(NativeJson(edge.bundleTensorNames));
    const auto digest = computeNamingDigest("ndnsf-naming/tensor-bundle",
      {{1, 5, std::vector<std::uint8_t>(json.begin(), json.end())}});
    BOOST_CHECK_EQUAL(computeTensorBundleNamesDigest(edge), digest);
  };
  checkBundle(first);
  auto changed = first;
  std::swap(changed.bundleTensorNames[0], changed.bundleTensorNames[1]);
  checkBundle(changed);
  BOOST_CHECK_NE(computeTensorBundleNamesDigest(changed), computeTensorBundleNamesDigest(first));
  for (const auto& names : std::vector<std::vector<std::string>>{
         {}, {""}, {"single"}, {"quoted\""}, {"a\\b", "中文", std::string("a\0b", 3)}}) {
    changed = first;
    changed.bundleTensorNames = names;
    checkBundle(changed);
    changed.projectedTensorName.reset();
    checkBundle(changed);
  }
  // Pin the bounded manifest transcript independently of the shared projection helpers.
  BOOST_CHECK_EQUAL(first.endpointDigest,
    "sha256:09ec52641b4d12455b541ea58fbfb1c63cc5090bbf343925ef20208f162a76c6");
  BOOST_CHECK_EQUAL(first.executionObjectDigest,
    "31fcb995a5577e6191d6e98d55947f10fe90601a0608f1843dcee1849398c38c");
  for (const auto index : {0, 2, 100, 10000, 51036, 2}) {
    auto reference = ep;
    reference.round = index;
    NativePlanProjectionBuilder::certifyEndpoint(reference);
    const auto edge = series.project(index);
    series.prepare(index);
    BOOST_CHECK_THROW(series.prepare(index + 2), std::logic_error);
    BOOST_CHECK_THROW(series.project(index + 2), std::logic_error);
    const auto ready = series.project(index);
    BOOST_CHECK_EQUAL(ready.collectiveOperationIndex, index);
    BOOST_CHECK_EQUAL(ready.endpointDigest, edge.endpointDigest);
    BOOST_CHECK_EQUAL(ready.manifestContractDigest, edge.manifestContractDigest);
    BOOST_CHECK_EQUAL(ready.executionObjectDigest, edge.executionObjectDigest);
    BOOST_CHECK_EQUAL(ready.plannedDataName, edge.plannedDataName);
    BOOST_CHECK_EQUAL(ready.manifestDataName, edge.manifestDataName);
    BOOST_CHECK_EQUAL(edge.endpointDigest, reference.endpointDigest);
    BOOST_CHECK_EQUAL(edge.manifestContractDigest, reference.manifestDigest);
    BOOST_CHECK_EQUAL(edge.executionObjectDigest, computeTensorExecutionObjectDigest(reference));
    BOOST_CHECK_EQUAL(edge.plannedDataName, tensorObjectNamePrefix(reference));
    BOOST_CHECK_EQUAL(edge.manifestDataName, tensorObjectManifestName(reference));
    BOOST_CHECK_EQUAL(edge.collectiveOperationIndex, index);
    BOOST_CHECK_EQUAL(edge.endpointDigest == first.endpointDigest, index == 0);
    ++reference.round;
    BOOST_CHECK_THROW(makeTensorObjectName(reference), std::invalid_argument);
    BOOST_CHECK_THROW(computeTensorExecutionObjectDigest(reference), std::invalid_argument);
    BOOST_CHECK_THROW(projectTensorEndpoint(reference, ep.groupId, ep.producerNamespace),
                      std::invalid_argument);
  }
  ep.consumerRoles.clear();
  ndnsf::di::detail::TensorEndpointSeries malformed(ep);
  BOOST_CHECK_THROW(malformed.prepare(0), std::invalid_argument);
  BOOST_CHECK_THROW(malformed.project(0), std::invalid_argument);
  ep.endpointDigest = first.endpointDigest;
  BOOST_CHECK_THROW(ndnsf::di::detail::TensorEndpointSeries{ep}, std::invalid_argument);
}

static void
runThreeSelectedProviders(NativeExpertStream::DecodeTransfer mode)
{
  constexpr std::size_t rankCount = 3;
  constexpr int timeoutMs = 30000;
  const std::array<std::string, rankCount> roles{"main", "expert-one", "expert-two"};
  struct State
  {
    std::mutex keyChainMutex;
    std::mutex receiptMutex;
    std::array<std::set<ndn::Name>, rankCount> roots;
    std::array<std::atomic_bool, rankCount> completed{};
    std::atomic_bool failed{false};
    std::atomic_bool matched{false};
    bool firstPeerReturnReleased = false;
    std::set<std::size_t> observedKeys;
    bool invalidTag = false;
    ProviderGroupBytes firstSegment;
    std::array<std::set<ndn::Name>, rankCount> exactSegments;
    std::string error;
  };
  auto state = std::make_shared<State>();
  const auto fail = [state](std::string reason) {
    std::lock_guard<std::mutex> lock(state->receiptMutex);
    if (!state->failed.exchange(true))
      state->error = std::move(reason);
  };
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = rankCount;
  profile.serviceName = ndn::Name("/Inference/Spec285ThreeExperts");
  profile.validateSvsPackets = true;
  profile.useProductionSvsTransportOptions = true;
  profile.providerRoles.assign(roles.begin(), roles.end());
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  installSparseExpertPolicy(environment, profile, timeoutMs);

  std::vector<std::string> providers;
  std::map<std::string, ndn::Name> roleProviders;
  std::map<std::string, ndn::Name> keyNames;
  for (std::size_t rank = 0; rank < rankCount; ++rank) {
    auto& provider = environment.provider(rank);
    const auto name = provider.getName();
    providers.push_back(name.toUri());
    roleProviders.emplace(roles[rank], name);
    keyNames.emplace(providers.back(), provider.getSigningKeyName());
  }
  auto* const keys = &environment.keyChain();
  const auto publicKeyFor = [keys, &keyNames](const std::string& provider) {
    const auto& key = keyNames.at(provider);
    const auto publicKey = keys->getPib().getIdentity(key.getPrefix(-2)).getKey(key).getPublicKey();
    return ndn::Buffer(publicKey.begin(), publicKey.end());
  };
  ProviderGroupCoordinatorOptions sealerOptions;
  std::map<ProviderGroupBytes, ProviderGroupBytes> fixtureEnvelopes;
  sealerOptions.wrapEpochKey = [&](const std::string& provider,
                                              const ProviderGroupBytes& key) {
    const auto wrapped = wrapSelectionGatedInputKey(
      ndn::Buffer(key.begin(), key.end()), publicKeyFor(provider));
    ProviderGroupBytes envelope(wrapped.begin(), wrapped.end());
    fixtureEnvelopes.emplace(envelope, key);
    return envelope;
  };

  std::vector<std::int64_t> prompt, expected;
  auto backend = selectedExpertBackend(nullptr, prompt, expected);
  backend.environment = ndnsf::di::deepseek::tests::expertChildEnvironment("threeProviders");
  backend.blocks = 3;
  const NativeExpertStream::Plan placement(backend.launch.totalLayers, 10, 4, 2048, providers);
  const ndn::Name requestId("/spec285/three-selected-experts");
  const std::string groupId = "spec285-three-experts";
  const auto planDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"requestId", requestId.toUri()}, {"providers", providers}, {"prompt", prompt}}));
  std::vector<GroupCapabilityV1> capabilities;
  std::array<ProviderGroupBytes, 4> directionKeys;
  const bool directional = mode == NativeExpertStream::DecodeTransfer::EXACT_BOTH_DIRECTION_MAC;
  for (std::size_t rank = 1; rank < rankCount; ++rank) {
    ProviderGroupCoordinator sealer(sealerOptions);
    std::vector<GroupMemberV1> members{
      {providers.front(), 0, nativePlanningDigest(providers.front()), providers.front(), true},
      {providers[rank], rank, nativePlanningDigest(providers[rank]), providers[rank], true},
    };
    capabilities.push_back(sealer.createCapabilityFromRuns(
      requestId.toUri(), "1", planDigest, groupId + "-" + std::to_string(rank), 1,
      members, NativeExpertStream::operations(placement, backend.blocks, rank, mode),
      1U << 20, 10000, timeoutMs));
    if (directional) {
      const auto& cap = capabilities.back();
      const auto& salt = fixtureEnvelopes.at(cap.wrappedEdgeSaltByProvider.at(providers[0]));
      for (std::size_t d = 0; d < 2; ++d) {
        ndn::Name context("/ndnsf/ep/direction-mac/v2");
        context.append(cap.capabilityDigest).append(d ? "EXPERT_RETURN" : "EXPERT_DISPATCH");
        directionKeys[2 * (rank - 1) + d] =
          ServiceProvider::deriveCollaborationMacKey(salt, context);
      }
    }
  }
  BOOST_REQUIRE_NE(capabilities[0].epochKeyId, capabilities[1].epochKeyId);

  const auto aad = recipientAssignmentAssociatedData(
    profile.userIdentity, ndn::Name(providers.front()), profile.serviceName,
    requestId, groupId, planDigest);
  const auto sealedPrompt = sealExpertPrompt(prompt, publicKeyFor(providers.front()), aad);
  const auto answer = encodeInt64Values(expected);
  const ndn::Buffer oracle(answer.begin(), answer.end());
  CollaborationPlan plan;
  const int ackMs = 1500;
  plan.ackCollectionTimeMs = ackMs;
  plan.timeoutMs = timeoutMs;
  plan.participantSelector = std::make_shared<SparseExpertProjectionSelection>(
    std::move(roleProviders), std::move(capabilities), rankCount);

  std::vector<ndn::signal::ScopedConnection> observers;
  std::vector<ServiceProvider::ServiceRegistration> registrations;
  for (std::size_t rank = 0; rank < rankCount; ++rank) {
    auto& provider = environment.provider(rank);
    provider.setUseTokens(true);
    const auto producer = provider.getName();
    const auto certificate = provider.getSigningCertificateName();
    const auto prefix = makeProducerDataPrefix(producer, "NDNSF-DI", "tensor");
    observers.emplace_back(environment.providerFace(rank).onSendData.connect(
      [state, rank, prefix, directional, directionKeys](const ndn::Data& data) {
        const auto& name = data.getName();
        if (!prefix.isPrefixOf(name))
          return;
        std::lock_guard<std::mutex> lock(state->receiptMutex);
        if (name.get(-1).isSegment() && name.get(-2) == ndn::name::Component("DATA") &&
            !data.getFinalBlock())
          state->exactSegments[rank].insert(name);
        if (directional) {
          std::size_t matches = 0;
          for (std::size_t k = 0; k < directionKeys.size(); ++k) {
            if (matchesDirectionTag(data, directionKeys[k])) {
              ++matches;
              state->observedKeys.insert(k);
              if (rank != (k % 2 ? k / 2 + 1 : 0))
                state->invalidTag = true;
            }
          }
          if (matches != 1)
            state->invalidTag = true;
          if (state->firstSegment.empty() && name.get(-1).isSegment() &&
              name.get(-2) == ndn::name::Component("DATA")) {
            const auto& content = data.getContent();
            state->firstSegment.assign(content.value_begin(), content.value_end());
          }
        }
        if (name.get(-1) == ndn::name::Component("MANIFEST")) {
          state->roots[rank].insert(name);
        }
      }));
    CollaborationRoleSpec role;
    role.role = roles[rank];
    role.service = profile.serviceName;
    role.terminalResponseOwner = rank == 0;
    plan.roles.push_back(std::move(role));
    registrations.push_back(provider.addScopedCollaborationHandler(
      profile.serviceName, {roles[rank]}, [](const RequestMessage& request) {
        ServiceProvider::AckDecision decision;
        decision.status = matchesExpertProfile(request, testExpertProfile());
        decision.pendingStateTtlMs = timeoutMs;
        decision.payload = testExpertProfile();
        return decision;
      },
      [state, fail, rank, producer, certificate, keys, aad, placement, backend](
        ServiceProvider::CollaborationContext& context, const RequestMessage& request) {
        try {
          const auto local = producer.toUri();
          auto projections = NativeExpertStream::decodeSelection(
            context.assignment().assignmentPayload, rank == 0 ? rankCount - 1 : 1);
          std::vector<std::shared_ptr<ProviderGroupCoordinator>> groups;
          for (auto& projection : projections) {
            ProviderGroupCoordinatorOptions options;
            options.localProvider = local;
            options.unwrapEpochKey = [state, keys, certificate, local](
                const std::string& recipient, const ProviderGroupBytes& wrapped) {
              if (recipient != local)
                throw std::invalid_argument("epoch-key unwrap targets another Provider");
              std::lock_guard<std::mutex> lock(state->keyChainMutex);
              const auto key = unwrapSelectionGatedInputKey(
                ndn::Buffer(wrapped.begin(), wrapped.end()), certificate, *keys);
              return ProviderGroupBytes(key.begin(), key.end());
            };
            auto group = std::make_shared<ProviderGroupCoordinator>(std::move(options));
            group->installCapability(std::move(projection), ProviderGroupBytes{}, true);
            groups.push_back(std::move(group));
          }
          NativeExpertStream stream(context, std::move(groups), placement, backend.blocks);
          std::vector<std::int64_t> input;
          if (rank == 0) {
            std::lock_guard<std::mutex> lock(state->keyChainMutex);
            input = openExpertPrompt(request.getPayload(), certificate, *keys, aad);
          }
          const auto tokens = runSelectedExpertBackend(stream, backend, input);
          if (rank == 0) {
            const auto payload = encodeInt64Values(tokens);
            context.publishFinalResponse(ndn::Buffer(payload.begin(), payload.end()));
          }
          else if (!tokens.empty() || !context.completeRole()) {
            throw std::runtime_error("expert peer did not complete");
          }
          state->completed[rank].store(true);
        }
        catch (const std::exception& error) {
          fail(producer.toUri() + ": " + error.what());
        }
      }));
  }
  environment.user().setUseTokens(true);
  environment.enableProductionIngressForTest();
  // The first peer's prefill return can pass only after the second peer
  // sends its own prefill return. Serial dispatch cannot complete this batch.
  const auto firstPeer = makeProducerDataPrefix(ndn::Name(providers[1]), "NDNSF-DI", "tensor");
  ndn_service_framework::test::FaultProfile faults;
  faults.dropDataPredicate = [state, firstPeer] (const ndn::Data& data) {
    const auto& name = data.getName();
    if (!firstPeer.isPrefixOf(name) || name.get(-1) != ndn::name::Component("MANIFEST") ||
        name.toUri(ndn::name::UriFormat::CANONICAL).find(
          "/8=OP/8=EXPERT_RETURN/8=INDEX/8=1/") == std::string::npos)
      return false;
    std::lock_guard<std::mutex> lock(state->receiptMutex);
    if (state->roots[2].empty())
      return true;
    state->firstPeerReturnReleased = true;
    return false;
  };
  auto orderingScope = environment.beginRequest(requestId.toUri(), std::move(faults));
  const auto returnedRequest = environment.user().BeginCollaborationWithProviders(
    profile.serviceName, sealedPrompt, ackMs, timeoutMs,
    [&environment, plan, fail](const CollaborationAckClosure& closure) {
      try {
        if (!std::all_of(closure.candidates.begin(), closure.candidates.end(),
                         [](const auto& ack) {
                           return matchesExpertProfile(ack.ack, testExpertProfile());
                         }) ||
            !environment.user().CommitCollaborationPlan(closure.requestId, closure.digest, plan))
          fail("three-Provider Selection declined");
      }
      catch (const std::exception& error) {
        fail(error.what());
      }
    },
    [state, oracle, fail](const ResponseMessage& response) {
      if (response.getStatus() && response.getPayload() == oracle)
        state->matched.store(true);
      else
        fail("three-Provider oracle mismatch");
    },
    [fail](const ndn::Name&) { fail("three-Provider request timed out"); }, requestId,
    [](const std::vector<AckCandidate>& candidates) { return candidates.size() >= rankCount; },
    {}, std::nullopt, {}, {}, {}, {}, nullptr, testExpertProfile());
  BOOST_REQUIRE_EQUAL(returnedRequest, requestId);
  const auto finished = [state] {
    return state->failed.load() || (state->matched.load() &&
      std::all_of(state->completed.begin(), state->completed.end(),
                  [](const auto& done) { return done.load(); }));
  };
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (!finished() && std::chrono::steady_clock::now() < deadline)
    environment.pumpUntil(finished);
  std::lock_guard<std::mutex> lock(state->receiptMutex);
  BOOST_REQUIRE_MESSAGE(!state->failed.load(), state->error);
  BOOST_REQUIRE(finished());
  BOOST_CHECK(state->firstPeerReturnReleased);
  if (directional) {
    BOOST_CHECK(!state->invalidTag);
    BOOST_CHECK_EQUAL(state->observedKeys.size(), directionKeys.size());
    // A direction envelope must never enter a legacy segment decoder.
    const auto& wire = state->firstSegment;
    const std::string marker = "EP3";
    BOOST_REQUIRE_GT(wire.size(), 8 + marker.size());
    BOOST_CHECK(std::equal(marker.begin(), marker.end(), wire.begin() + 8));
    BOOST_CHECK_THROW(ProviderGroupCoordinator::decodeSegment(wire, "/legacy/segment"),
                      std::invalid_argument);
  }
  // Every exact dispatch has one input row. Rank two returns one row for
  // the first decode and two rows for the second, under a new operation key.
  const auto packets = directional ? 1U : 2U;
  BOOST_CHECK_EQUAL(state->exactSegments[0].size(), 3 * packets);
  BOOST_CHECK_EQUAL(state->exactSegments[1].size(), packets);
  BOOST_CHECK_EQUAL(state->exactSegments[2].size(), packets + (directional ? 2U : 3U));
  // Both first decode assignments keep their roots. The second decode goes
  // only to rank two, and that dispatch and both terminal dispatches use exact members.
  BOOST_CHECK_EQUAL(state->roots[0].size(), 4U);
  BOOST_CHECK_EQUAL(state->roots[1].size(), 2U);
  BOOST_CHECK_EQUAL(state->roots[2].size(), 2U);
}

BOOST_AUTO_TEST_CASE(ThreeSelectedProvidersExecuteNativeExpertStream)
{
  runThreeSelectedProviders(NativeExpertStream::DecodeTransfer::EXACT_BOTH);
}

BOOST_AUTO_TEST_CASE(ThreeSelectedProvidersUseIndependentDirectionKeys)
{
  runThreeSelectedProviders(NativeExpertStream::DecodeTransfer::EXACT_BOTH_DIRECTION_MAC);
}

namespace {

constexpr std::size_t OPTIONAL_EXPERT_WIDTH = 2048;
constexpr std::size_t OPTIONAL_EXPERT_SEGMENT_BYTES = 7000;
constexpr std::uint64_t OPTIONAL_EXPERT_GROUP_BYTES = 1U << 20;
constexpr char OPTIONAL_EXPERT_EVENT_SCOPE[] = "spec282-expert-event";
const ndn::Name OPTIONAL_EXPERT_EVENT_ROOT("/spec282/ep");
const ndn::Name OPTIONAL_EXPERT_WORK_TOPIC("/spec282/ep/work");
const ndn::Name OPTIONAL_EXPERT_END_TOPIC("/spec282/ep/end");

ndn::Buffer
optionalEventPayload(std::uint8_t value)
{
  ndn::Buffer payload;
  payload.push_back(value);
  return payload;
}

std::string
optionalExpertDigest(std::string_view hexSuffix)
{
  return std::string("sha256:") + std::string(62, '0') + std::string(hexSuffix);
}

enum class OptionalExpertMode { FIXED, VARIABLE, BOUNDED_MANIFEST };

struct OptionalExpertPlan
{
  GroupOperationV1 oneDispatch;
  GroupOperationV1 oneReturn;
  GroupOperationV1 twoDispatch;
  GroupOperationV1 twoReturn;
  std::optional<TensorSegmentManifestGeometry> oneDispatchManifest;
  std::optional<TensorSegmentManifestGeometry> oneReturnManifest;
  std::optional<TensorSegmentManifestGeometry> twoDispatchManifest;
  std::optional<TensorSegmentManifestGeometry> twoReturnManifest;
};

std::uint64_t
optionalDispatchBytes(std::size_t rows)
{
  return tensorBundleEncodedSize({
    {std::string("selected_expert_ids").size(), 2,
     static_cast<std::uint64_t>(rows) * 2U * sizeof(std::int64_t)},
    {std::string("shared_activation").size(), 2,
     static_cast<std::uint64_t>(rows) * OPTIONAL_EXPERT_WIDTH * sizeof(float)}});
}

std::uint64_t
optionalReturnBytes(std::size_t rows)
{
  return tensorBundleEncodedSize({
    {std::string("expert_output_ids").size(), 2,
     static_cast<std::uint64_t>(rows) * 2U * sizeof(std::int64_t)},
    {std::string("expert_output_rows").size(), 3,
     static_cast<std::uint64_t>(rows) * 2U * OPTIONAL_EXPERT_WIDTH *
       sizeof(float)}});
}

std::uint32_t
optionalSegmentCount(std::uint64_t bytes)
{
  return static_cast<std::uint32_t>(
    1 + (bytes - 1) / OPTIONAL_EXPERT_SEGMENT_BYTES);
}

OptionalExpertPlan
makeOptionalExpertPlan()
{
  OptionalExpertPlan plan;
  plan.oneDispatch.operationIndex = 1;
  plan.oneDispatch.kind = "EXPERT_DISPATCH_ONE";
  plan.oneDispatch.producerRanks = {"0"};
  plan.oneDispatch.consumerRanks = {"1"};
  plan.oneDispatch.tensorLayoutDigest = sparseExpertDigest('f');
  plan.oneDispatch.maxBytes = optionalDispatchBytes(1);
  plan.oneDispatch.maxSegments =
    optionalSegmentCount(plan.oneDispatch.maxBytes);

  plan.oneReturn.operationIndex = 2;
  plan.oneReturn.kind = "EXPERT_RETURN_ONE";
  plan.oneReturn.producerRanks = {"1"};
  plan.oneReturn.consumerRanks = {"0"};
  plan.oneReturn.tensorLayoutDigest = optionalExpertDigest("04");
  plan.oneReturn.maxBytes = optionalReturnBytes(1);
  plan.oneReturn.maxSegments = optionalSegmentCount(plan.oneReturn.maxBytes);

  plan.twoDispatch.operationIndex = 3;
  plan.twoDispatch.kind = "EXPERT_DISPATCH_TWO";
  plan.twoDispatch.producerRanks = {"0"};
  plan.twoDispatch.consumerRanks = {"1"};
  plan.twoDispatch.tensorLayoutDigest = optionalExpertDigest("08");
  plan.twoDispatch.maxBytes = optionalDispatchBytes(2);
  plan.twoDispatch.maxSegments =
    optionalSegmentCount(plan.twoDispatch.maxBytes);

  plan.twoReturn.operationIndex = 4;
  plan.twoReturn.kind = "EXPERT_RETURN_TWO";
  plan.twoReturn.producerRanks = {"1"};
  plan.twoReturn.consumerRanks = {"0"};
  plan.twoReturn.tensorLayoutDigest = optionalExpertDigest("0c");
  plan.twoReturn.maxBytes = optionalReturnBytes(2);
  plan.twoReturn.maxSegments = optionalSegmentCount(plan.twoReturn.maxBytes);

  BOOST_REQUIRE_GE(plan.oneDispatch.maxSegments, 2U);
  BOOST_REQUIRE_GE(plan.oneReturn.maxSegments, 2U);
  BOOST_REQUIRE_GE(plan.twoDispatch.maxSegments, 2U);
  BOOST_REQUIRE_GE(plan.twoReturn.maxSegments, 2U);
  BOOST_REQUIRE_LE(plan.oneDispatch.maxBytes + plan.oneReturn.maxBytes,
                   OPTIONAL_EXPERT_GROUP_BYTES);
  BOOST_REQUIRE_LE(plan.twoDispatch.maxBytes + plan.twoReturn.maxBytes,
                   OPTIONAL_EXPERT_GROUP_BYTES);
  BOOST_REQUIRE_LE(plan.oneDispatch.maxSegments,
                   SegmentManifestVerifier::MAX_SOURCE_PACKETS);
  BOOST_REQUIRE_LE(plan.oneReturn.maxSegments,
                   SegmentManifestVerifier::MAX_SOURCE_PACKETS);
  BOOST_REQUIRE_LE(plan.twoDispatch.maxSegments,
                   SegmentManifestVerifier::MAX_SOURCE_PACKETS);
  BOOST_REQUIRE_LE(plan.twoReturn.maxSegments,
                   SegmentManifestVerifier::MAX_SOURCE_PACKETS);

  plan.oneDispatchManifest = TensorSegmentManifestGeometry{
    static_cast<std::uint32_t>(plan.oneDispatch.maxSegments),
    static_cast<std::uint32_t>(OPTIONAL_EXPERT_SEGMENT_BYTES)};
  plan.oneReturnManifest = TensorSegmentManifestGeometry{
    static_cast<std::uint32_t>(plan.oneReturn.maxSegments),
    static_cast<std::uint32_t>(OPTIONAL_EXPERT_SEGMENT_BYTES)};
  plan.twoDispatchManifest = TensorSegmentManifestGeometry{
    static_cast<std::uint32_t>(plan.twoDispatch.maxSegments),
    static_cast<std::uint32_t>(OPTIONAL_EXPERT_SEGMENT_BYTES)};
  plan.twoReturnManifest = TensorSegmentManifestGeometry{
    static_cast<std::uint32_t>(plan.twoReturn.maxSegments),
    static_cast<std::uint32_t>(OPTIONAL_EXPERT_SEGMENT_BYTES)};
  return plan;
}

struct OptionalExpertDirections
{
  MoeTransportDirection oneDispatch;
  MoeTransportDirection oneReturn;
  MoeTransportDirection twoDispatch;
  MoeTransportDirection twoReturn;
};

OptionalExpertDirections
makeOptionalExpertDirections(const GroupCapabilityV1& capability,
                             const OptionalExpertPlan& plan,
                             const ndn::Name& mainProvider,
                             const ndn::Name& remoteProvider,
                             const ndn::Name& requester,
                             const ndn::Name& requestId,
                             const std::string& planDigest,
                             const std::string& groupId,
                             std::uint64_t epoch,
                             OptionalExpertMode mode)
{
  OptionalExpertDirections directions;
  if (mode == OptionalExpertMode::FIXED) {
    directions.oneDispatch = makeMoeTransportDirection(
      mainProvider, requester, requestId.toUri(), planDigest, groupId, epoch,
      plan.oneDispatch, "main", 0, "remote", "expert_dispatch_one",
      sparseExpertDigest('e'), sparseExpertDigest('f'), optionalExpertDigest("01"),
      optionalExpertDigest("02"), {"selected_expert_ids", "shared_activation"},
      capability, plan.oneDispatchManifest);
    directions.oneReturn = makeMoeTransportDirection(
      remoteProvider, requester, requestId.toUri(), planDigest, groupId, epoch,
      plan.oneReturn, "remote", 1, "main", "expert_return_one",
      optionalExpertDigest("03"), optionalExpertDigest("04"), optionalExpertDigest("05"),
      optionalExpertDigest("06"), {"expert_output_ids", "expert_output_rows"},
      capability, plan.oneReturnManifest);
  }
  // Variable mode keeps one geometry-free pair bounded by the two-row limits
  // and constructs no edge for the unused one-row operations. Bounded mode
  // keeps the same pair but seals the two-row count as an upper bound and the
  // chunk size, so the authenticated root supplies the actual count.
  const auto boundedManifest = [mode] (
      const std::optional<TensorSegmentManifestGeometry>& fixed)
      -> std::optional<TensorSegmentManifestGeometry> {
    if (mode == OptionalExpertMode::VARIABLE) return std::nullopt;
    if (!fixed) throw std::logic_error("fixed geometry fixture is missing");
    auto geometry = fixed;
    if (mode == OptionalExpertMode::BOUNDED_MANIFEST)
      geometry->discoverSourceSegments = true;
    return geometry;
  };
  const std::optional<TensorSegmentManifestGeometry> twoDispatchManifest =
    boundedManifest(plan.twoDispatchManifest);
  const std::optional<TensorSegmentManifestGeometry> twoReturnManifest =
    boundedManifest(plan.twoReturnManifest);
  directions.twoDispatch = makeMoeTransportDirection(
    mainProvider, requester, requestId.toUri(), planDigest, groupId, epoch,
    plan.twoDispatch, "main", 0, "remote", "expert_dispatch_two",
    optionalExpertDigest("07"), optionalExpertDigest("08"), optionalExpertDigest("09"),
    optionalExpertDigest("0a"), {"selected_expert_ids", "shared_activation"},
    capability, twoDispatchManifest);
  directions.twoReturn = makeMoeTransportDirection(
    remoteProvider, requester, requestId.toUri(), planDigest, groupId, epoch,
    plan.twoReturn, "remote", 1, "main", "expert_return_two",
    optionalExpertDigest("0b"), optionalExpertDigest("0c"), optionalExpertDigest("0d"),
    optionalExpertDigest("0e"), {"expert_output_ids", "expert_output_rows"},
    capability, twoReturnManifest);
  return directions;
}

struct OptionalExpertState
{
  std::mutex mutex;
  std::atomic<std::size_t> ackCalls[3]{};
  std::atomic<std::size_t> handlerCalls[3]{};
  std::atomic<std::size_t> dispatchPublishes{0};
  std::atomic<std::size_t> returnPublishes{0};
  // Test-only observations. Handler control flow never reads these counters.
  std::atomic<std::size_t> workPublishes{0};
  std::atomic<std::size_t> endPublishes{0};
  std::atomic<std::size_t> workDeliveries{0};
  std::atomic<std::size_t> endDeliveries{0};
  std::atomic<std::uint64_t> workSequence{0};
  std::atomic<std::uint64_t> endSequence{0};
  std::atomic<std::int64_t> observedWorkRows{-1};
  std::atomic<std::int64_t> observedEndCount{-1};
  std::atomic<std::size_t> oneDispatchInterests{0};
  std::atomic<std::size_t> twoDispatchInterests{0};
  std::atomic<std::size_t> oneReturnInterests{0};
  std::atomic<std::size_t> twoReturnInterests{0};
  std::atomic<std::size_t> variableDispatchSegments{0};
  std::atomic<std::size_t> variableReturnSegments{0};
  std::set<ndn::Name> dispatchSourceInterests;
  std::set<ndn::Name> returnSourceInterests;
  std::atomic<std::size_t> ownershipChecks{0};
  std::atomic<std::size_t> rankChecks{0};
  std::atomic<std::size_t> routerRows{0};
  std::atomic<std::size_t> ackCandidates{0};
  std::atomic<std::size_t> positiveAcks{0};
  std::atomic<bool> ackClosed{false};
  std::atomic<bool> planCommitted{false};
  std::atomic<bool> responseReceived{false};
  std::atomic<bool> responseStatus{false};
  std::atomic<bool> timedOut{false};
  std::atomic<bool> failed{false};
  std::atomic<bool> mainFinished{false};
  std::atomic<bool> remoteFinished{false};
  std::string error;
  std::vector<ndn::Name> ackProviders;
  std::set<ndn::Name> protectedWorkData;
  std::set<ndn::Name> protectedEndData;
  std::vector<std::int64_t> dispatchIdShape;
  std::vector<std::int64_t> dispatchActivationShape;
  std::vector<std::int64_t> returnIdShape;
  std::vector<std::int64_t> returnRowsShape;
  TensorElementType dispatchIdType = TensorElementType::UInt8;
  TensorElementType dispatchActivationType = TensorElementType::UInt8;
  TensorElementType returnIdType = TensorElementType::UInt8;
  TensorElementType returnRowsType = TensorElementType::UInt8;
  std::vector<std::int64_t> dispatchIds;
  std::vector<float> dispatchActivation;
  std::vector<std::int64_t> returnIds;
  std::vector<float> returnRows;
  std::vector<float> mergedRows;
  ndn::Buffer responsePayload;
  std::size_t mainProjectionEnvelopes = 0;
  std::size_t remoteProjectionEnvelopes = 0;
  std::string mainCapabilityDigest;
  std::string remoteCapabilityDigest;
};

float
optionalActivationValue(std::size_t row, std::size_t column)
{
  return static_cast<float>(row * 10 + column + 1);
}

std::vector<float>
optionalActivationRows(std::size_t rows)
{
  std::vector<float> values(rows * OPTIONAL_EXPERT_WIDTH);
  for (std::size_t row = 0; row < rows; ++row) {
    for (std::size_t column = 0; column < OPTIONAL_EXPERT_WIDTH; ++column) {
      values[row * OPTIONAL_EXPERT_WIDTH + column] =
        optionalActivationValue(row, column);
    }
  }
  return values;
}

std::vector<std::int64_t>
optionalRoutedIds(std::size_t rows)
{
  if (rows == 1)
    return {2, 1};
  if (rows == 2)
    return {2, 1, 1, 2};
  return {};
}

// Literal numeric oracle: deliberately independent of toyExpertOutput().
float
optionalReferenceValue(std::int64_t expertId, std::size_t row, std::size_t column)
{
  constexpr std::array<float, 3> slopes{1.0F, 2.0F, 3.0F};
  constexpr std::array<float, 3> offsets{0.0F, 1.0F, 2.0F};
  return slopes.at(expertId) * (1.0F + column + 10.0F * row) + offsets.at(expertId);
}

std::vector<float>
optionalLiteralExpertRows(std::int64_t expertId, std::size_t rows)
{
  std::vector<float> values(rows * OPTIONAL_EXPERT_WIDTH);
  for (std::size_t row = 0; row < rows; ++row) {
    for (std::size_t column = 0; column < OPTIONAL_EXPERT_WIDTH; ++column) {
      values[row * OPTIONAL_EXPERT_WIDTH + column] =
        optionalReferenceValue(expertId, row, column);
    }
  }
  return values;
}

std::vector<float>
optionalLiteralReturnRows(const std::vector<std::int64_t>& ids,
                          std::size_t rows)
{
  std::vector<float> values;
  values.reserve(rows * 2U * OPTIONAL_EXPERT_WIDTH);
  for (std::size_t row = 0; row < rows; ++row) {
    for (std::size_t slot = 0; slot < 2; ++slot) {
      for (std::size_t column = 0; column < OPTIONAL_EXPERT_WIDTH; ++column)
        values.push_back(optionalReferenceValue(ids[row * 2 + slot], row, column));
    }
  }
  return values;
}

std::vector<float>
optionalLiteralMergedRows(const std::vector<std::int64_t>& ids,
                          std::size_t rows)
{
  std::vector<float> merged(rows * OPTIONAL_EXPERT_WIDTH, 0.0F);
  for (std::size_t row = 0; row < rows; ++row) {
    for (std::size_t column = 0; column < OPTIONAL_EXPERT_WIDTH; ++column) {
      const auto first = optionalReferenceValue(ids[row * 2], row, column);
      const auto local = optionalReferenceValue(0, row, column);
      const auto second = optionalReferenceValue(ids[row * 2 + 1], row, column);
      merged[row * OPTIONAL_EXPERT_WIDTH + column] =
        0.5F * first + 0.25F * local + 0.25F * second;
    }
  }
  return merged;
}

// Worker-thread-safe decoders: unlike the Boost.Require helpers above, these
// throw ordinary exceptions so a handler records one explicit failure.
std::vector<std::int64_t>
decodeOptionalInt64Tensor(const NamedTensor& tensor)
{
  if (tensor.elementType != TensorElementType::Int64 ||
      tensor.payload.size() % sizeof(std::int64_t) != 0)
    throw std::runtime_error("invalid optional expert Int64 tensor");
  std::vector<std::int64_t> values(tensor.payload.size() / sizeof(std::int64_t));
  if (!values.empty())
    std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
  return values;
}

std::vector<float>
decodeOptionalFloat32Tensor(const NamedTensor& tensor)
{
  if (tensor.elementType != TensorElementType::Float32 ||
      tensor.payload.size() % sizeof(float) != 0)
    throw std::runtime_error("invalid optional expert Float32 tensor");
  std::vector<float> values(tensor.payload.size() / sizeof(float));
  if (!values.empty())
    std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
  return values;
}

// Each invocation owns one request, one GroupCapabilityV1 and one pair of
// selected Provider handlers. Positive sparse-work events travel only through
// the selected collaboration scope: main publishes WORK with the row count
// (1 or 2) only for a nonempty route, then one request-wide END with the
// dispatch count (0 or 1) before the terminal Response. Fixed mode keeps both
// sealed dispatch/return pairs with exact manifest geometry. Variable mode
// admits only one geometry-free pair, bounded by the two-row limits, and
// discovers each actual segment count from the signed manifest before the
// first segment read. Bounded mode keeps that same pair but seals the two-row
// source cap and chunk bytes, so the signed root supplies the actual count.
void
runOptionalExpertCase(std::size_t caseIndex, const std::string& label,
                      const std::string& requestText,
                      std::size_t expectedRows, OptionalExpertMode mode)
{
  auto state = std::make_shared<OptionalExpertState>();
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 3;
  profile.serviceName = ndn::Name("/Inference/Spec282OptionalExpert");
  profile.providerRoles = {"main", "remote"};
  profile.validateSvsPackets = true;
  profile.useProductionSvsTransportOptions = true;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);

  const auto serviceName = profile.serviceName;
  PolicyStatusData policy;
  const auto nowMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  policy.setServiceName(serviceName);
  policy.setControllerVersion(ControllerVersion{nowMs, 1});
  policy.setValidity(nowMs - 1000, nowMs + 120000);
  policy.setPolicyDigest(sparseExpertDigest('a'));
  const auto controller = environment.createTestIdentityCertificate(
    ndn::Name(profile.groupPrefix).append("controller"));
  policy.setControllerCertificate(controller.getName());
  policy.setAbePublicParametersName(
    environment.attributeAuthorityPublicParametersName());
  policy.setAbePublicParametersDigest(
    environment.attributeAuthorityPublicParametersDigest());
  BOOST_REQUIRE(environment.user().installControllerStatus(policy));
  for (std::size_t index = 0; index < environment.providerCount(); ++index)
    BOOST_REQUIRE(environment.provider(index).installControllerStatus(policy));

  const auto requester = profile.userIdentity;
  const auto mainProviderName = environment.provider(0).getName();
  const auto remoteProviderName = environment.provider(1).getName();
  const auto unselectedProviderName = environment.provider(2).getName();
  const ndn::Name requestId("/spec282/optional-expert/" + label);
  const std::string requestIdUri = requestId.toUri();
  const std::string groupId = "spec282-optional-expert-" + label;
  const std::string planDigest =
    sparseExpertDigest(static_cast<char>('1' + caseIndex));
  const std::uint64_t epoch = 21 + caseIndex;
  const auto plan = makeOptionalExpertPlan();

  ProviderGroupCoordinatorOptions sealerOptions;
  sealerOptions.wrapEpochKey = [&] (const std::string& provider,
                                    const ProviderGroupBytes& epochKey) {
    ndn::Name keyName;
    if (provider == mainProviderName.toUri())
      keyName = environment.provider(0).getSigningKeyName();
    else if (provider == remoteProviderName.toUri())
      keyName = environment.provider(1).getSigningKeyName();
    else
      throw std::invalid_argument("unexpected capability member Provider");
    const auto publicKey = environment.keyChain().getPib()
      .getIdentity(keyName.getPrefix(-2)).getKey(keyName).getPublicKey();
    const auto wrapped = ndn_service_framework::wrapSelectionGatedInputKey(
      ndn::Buffer(epochKey.begin(), epochKey.end()), publicKey);
    return ProviderGroupBytes(wrapped.begin(), wrapped.end());
  };
  ProviderGroupCoordinator sealer(std::move(sealerOptions));
  const std::vector<GroupOperationV1> admittedOperations =
    mode != OptionalExpertMode::FIXED
      ? std::vector<GroupOperationV1>{plan.twoDispatch, plan.twoReturn}
      : std::vector<GroupOperationV1>{
          plan.oneDispatch, plan.oneReturn, plan.twoDispatch, plan.twoReturn};
  const auto capability = sealer.createCapability(
    requestIdUri, "1", planDigest, groupId, epoch,
    {{mainProviderName.toUri(), 0, sparseExpertDigest('8'),
      mainProviderName.toUri()},
     {remoteProviderName.toUri(), 1, sparseExpertDigest('9'),
      remoteProviderName.toUri()}},
    admittedOperations, OPTIONAL_EXPERT_GROUP_BYTES, 10000, 60000);
  BOOST_REQUIRE_EQUAL(capability.operationCount(),
                      mode == OptionalExpertMode::FIXED ? 4U : 2U);
  BOOST_REQUIRE_EQUAL(capability.wrappedEpochKeyByProvider.size(), 2U);
  BOOST_CHECK_EQUAL(capability.maxInflightBytes,
                    OPTIONAL_EXPERT_GROUP_BYTES);
  BOOST_CHECK_EQUAL(capability.noProgressMs, 10000U);
  BOOST_CHECK_EQUAL(capability.hardDeadlineMs, 60000U);
  const auto mainProjection =
    capability.projectForProvider(mainProviderName.toUri());
  const auto remoteProjection =
    capability.projectForProvider(remoteProviderName.toUri());
  BOOST_CHECK_EQUAL(mainProjection.wrappedEpochKeyByProvider.size(), 1U);
  BOOST_CHECK_EQUAL(remoteProjection.wrappedEpochKeyByProvider.size(), 1U);
  BOOST_CHECK_EQUAL(mainProjection.capabilityDigest,
                    remoteProjection.capabilityDigest);

  const auto directions = makeOptionalExpertDirections(
    capability, plan, mainProviderName, remoteProviderName, requester,
    requestId, planDigest, groupId, epoch, mode);
  if (mode != OptionalExpertMode::FIXED) {
    BOOST_REQUIRE_EQUAL(capability.operationCount(), 2U);
    BOOST_REQUIRE_EQUAL(plan.twoDispatch.operationIndex, 3U);
    BOOST_REQUIRE_EQUAL(plan.twoReturn.operationIndex, 4U);
    const auto dispatchOperation = capability.operation(3);
    const auto returnOperation = capability.operation(4);
    BOOST_CHECK_EQUAL(dispatchOperation.kind, plan.twoDispatch.kind);
    BOOST_CHECK_EQUAL(returnOperation.kind, plan.twoReturn.kind);
    BOOST_CHECK_EQUAL(dispatchOperation.maxBytes, optionalDispatchBytes(2));
    BOOST_CHECK_EQUAL(returnOperation.maxBytes, optionalReturnBytes(2));
    BOOST_CHECK_EQUAL(dispatchOperation.maxSegments,
                      optionalSegmentCount(optionalDispatchBytes(2)));
    BOOST_CHECK_EQUAL(returnOperation.maxSegments,
                      optionalSegmentCount(optionalReturnBytes(2)));
    BOOST_CHECK(directions.oneDispatch.edge.plannedDataName.empty());
    BOOST_CHECK(directions.oneReturn.edge.plannedDataName.empty());
    BOOST_CHECK_EQUAL(directions.twoDispatch.edge.collectiveOperationIndex, 3U);
    BOOST_CHECK_EQUAL(directions.twoReturn.edge.collectiveOperationIndex, 4U);
    BOOST_CHECK_EQUAL(directions.twoDispatch.edge.requestId, requestIdUri);
    BOOST_CHECK_EQUAL(directions.twoReturn.edge.requestId, requestIdUri);
    BOOST_CHECK_EQUAL(directions.twoDispatch.edge.planDigest, planDigest);
    BOOST_CHECK_EQUAL(directions.twoReturn.edge.planDigest, planDigest);
    BOOST_CHECK_EQUAL(directions.twoDispatch.endpoint.tensorId,
                      "expert_dispatch_two");
    BOOST_CHECK_EQUAL(directions.twoReturn.endpoint.tensorId,
                      "expert_return_two");
    BOOST_CHECK(!directions.twoDispatch.edge.inlineFirstSegment);
    BOOST_CHECK(!directions.twoReturn.edge.inlineFirstSegment);
    if (mode == OptionalExpertMode::VARIABLE) {
      BOOST_CHECK(!directions.twoDispatch.edge.segmentManifest.has_value());
      BOOST_CHECK(!directions.twoReturn.edge.segmentManifest.has_value());
    }
    else {
      BOOST_REQUIRE(directions.twoDispatch.edge.segmentManifest.has_value());
      BOOST_REQUIRE(directions.twoReturn.edge.segmentManifest.has_value());
      BOOST_CHECK(directions.twoDispatch.edge.segmentManifest
                    ->discoverSourceSegments);
      BOOST_CHECK(directions.twoReturn.edge.segmentManifest
                    ->discoverSourceSegments);
      BOOST_CHECK_EQUAL(directions.twoDispatch.edge.segmentManifest
                          ->sourceSegments,
                        plan.twoDispatch.maxSegments);
      BOOST_CHECK_EQUAL(directions.twoReturn.edge.segmentManifest
                          ->sourceSegments,
                        plan.twoReturn.maxSegments);
    }
  }
  else {
    BOOST_CHECK(directions.oneDispatch.edge.plannedDataName !=
                directions.twoDispatch.edge.plannedDataName);
    BOOST_CHECK(directions.oneReturn.edge.plannedDataName !=
                directions.twoReturn.edge.plannedDataName);
    BOOST_CHECK_EQUAL(directions.oneDispatch.edge.collectiveOperationIndex, 1U);
    BOOST_CHECK_EQUAL(directions.oneReturn.edge.collectiveOperationIndex, 2U);
    BOOST_CHECK_EQUAL(directions.twoDispatch.edge.collectiveOperationIndex, 3U);
    BOOST_CHECK_EQUAL(directions.twoReturn.edge.collectiveOperationIndex, 4U);
    BOOST_CHECK_EQUAL(directions.oneDispatch.edge.requestId, requestIdUri);
    BOOST_CHECK_EQUAL(directions.oneReturn.edge.requestId, requestIdUri);
    BOOST_CHECK_EQUAL(directions.twoDispatch.edge.requestId, requestIdUri);
    BOOST_CHECK_EQUAL(directions.twoReturn.edge.requestId, requestIdUri);
    BOOST_CHECK_EQUAL(directions.oneDispatch.edge.planDigest, planDigest);
    BOOST_CHECK_EQUAL(directions.oneReturn.edge.planDigest, planDigest);
    BOOST_CHECK_EQUAL(directions.twoDispatch.edge.planDigest, planDigest);
    BOOST_CHECK_EQUAL(directions.twoReturn.edge.planDigest, planDigest);
    BOOST_REQUIRE(directions.oneDispatch.edge.segmentManifest.has_value());
    BOOST_REQUIRE(directions.oneReturn.edge.segmentManifest.has_value());
    BOOST_REQUIRE(directions.twoDispatch.edge.segmentManifest.has_value());
    BOOST_REQUIRE(directions.twoReturn.edge.segmentManifest.has_value());
  }

  const ndn::Name oneDispatchPrefix(
    directions.oneDispatch.edge.plannedDataName);
  const ndn::Name twoDispatchPrefix(
    directions.twoDispatch.edge.plannedDataName);
  const ndn::Name oneReturnPrefix(directions.oneReturn.edge.plannedDataName);
  const ndn::Name twoReturnPrefix(directions.twoReturn.edge.plannedDataName);
  const auto noteSegment = [state] (const ndn::Name& name, bool dispatch) {
    // Interest names may append the implicit digest; count the exact source
    // name once, without letting a trailing digest hide the segment.
    auto base = name;
    if (!base.empty() && base.at(-1).isImplicitSha256Digest())
      base = base.getPrefix(-1);
    if (base.size() < 2 ||
        base.get(-2) != ndn::name::Component("DATA") ||
        !base.get(-1).isSegment())
      return;
    const auto count =
      static_cast<std::size_t>(base.get(-1).toSegment() + 1);
    std::lock_guard<std::mutex> lock(state->mutex);
    auto& highest = dispatch ? state->variableDispatchSegments
                             : state->variableReturnSegments;
    auto& names = dispatch ? state->dispatchSourceInterests
                           : state->returnSourceInterests;
    names.insert(base);
    auto observed = highest.load();
    while (observed < count && !highest.compare_exchange_weak(observed, count)) {
    }
  };
  ndn::signal::ScopedConnection observeDispatch(
    environment.providerFace(1).onSendInterest.connect(
      [state, oneDispatchPrefix, twoDispatchPrefix, noteSegment](
        const ndn::Interest& interest) {
        const auto& name = interest.getName();
        if (!oneDispatchPrefix.empty() &&
            oneDispatchPrefix.isPrefixOf(name)) {
          state->oneDispatchInterests.fetch_add(1);
        }
        else if (twoDispatchPrefix.isPrefixOf(name)) {
          state->twoDispatchInterests.fetch_add(1);
          noteSegment(name, true);
        }
      }));
  ndn::signal::ScopedConnection observeReturn(
    environment.providerFace(0).onSendInterest.connect(
      [state, oneReturnPrefix, twoReturnPrefix, noteSegment](
        const ndn::Interest& interest) {
        const auto& name = interest.getName();
        if (!oneReturnPrefix.empty() && oneReturnPrefix.isPrefixOf(name)) {
          state->oneReturnInterests.fetch_add(1);
        }
        else if (twoReturnPrefix.isPrefixOf(name)) {
          state->twoReturnInterests.fetch_add(1);
          noteSegment(name, false);
        }
      }));
  ndn_service_framework::ServiceProviderTestAccess::setCollaborationPublicationInterceptor(
    environment.provider(0),
    [state, mainProviderName, requester, requestId] (const ndn::Name& name) {
      const auto parsed = ndn_service_framework::parseCollaborationDataName(name, mainProviderName);
      if (!parsed || parsed->requesterName != requester || parsed->requestId != requestId ||
          parsed->keyScope != OPTIONAL_EXPERT_EVENT_SCOPE)
        return true;
      std::lock_guard<std::mutex> lock(state->mutex);
      if (parsed->topic == OPTIONAL_EXPERT_WORK_TOPIC)
        state->protectedWorkData.insert(name);
      else if (parsed->topic == OPTIONAL_EXPERT_END_TOPIC)
        state->protectedEndData.insert(name);
      return true;
    });

  std::map<std::string, ndn::Name> certificateByProvider;
  certificateByProvider.emplace(mainProviderName.toUri(),
    environment.provider(0).getSigningCertificateName());
  certificateByProvider.emplace(remoteProviderName.toUri(),
    environment.provider(1).getSigningCertificateName());

  const auto recordError = [state] (std::string message) {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->error.empty())
      state->error = std::move(message);
    state->failed.store(true);
  };

  ndn::KeyChain* const keyChain = &environment.keyChain();
  const auto installProjection =
    [state, keyChain, requestIdUri, serviceName, requester, planDigest,
     groupId, epoch, certificateByProvider, mainProviderName,
     remoteProviderName] (
      ServiceProvider::CollaborationContext& context,
      const std::string& expectedRole,
      const ndn::Name& expectedProvider,
      std::uint64_t expectedRank) {
    if (context.sessionId() != requestIdUri)
      throw std::runtime_error("collaboration session differs from request");
    if (context.requesterName() != requester)
      throw std::runtime_error("collaboration requester differs from User");
    if (context.assignment().service != serviceName)
      throw std::runtime_error("collaboration service differs from plan");
    if (context.assignment().role != expectedRole)
      throw std::runtime_error("collaboration role differs from selected role");
    if (context.localProvider() != expectedProvider)
      throw std::runtime_error("collaboration handler ran on the wrong Provider");
    if (context.assignment().selectionDigest.empty())
      throw std::runtime_error("collaboration selection digest is empty");
    if (!context.hasCurrentWorkAuthority())
      throw std::runtime_error("collaboration context lost current work authority");
    const auto& assignments = context.assignment().roleProviders;
    const auto main = assignments.find("main");
    const auto remote = assignments.find("remote");
    if (assignments.size() != 2 ||
        main == assignments.end() || main->second != mainProviderName ||
        remote == assignments.end() || remote->second != remoteProviderName)
      throw std::runtime_error("selected collaboration has the wrong role mapping");

    const auto& payload = context.assignment().assignmentPayload;
    if (payload.empty())
      throw std::runtime_error("selected participant carried no capability bytes");
    const ProviderGroupBytes encoded(payload.begin(), payload.end());
    auto projection = ProviderGroupCoordinator::decodeCapability(encoded);
    if (projection.requestId != requestIdUri ||
        projection.planDigest != planDigest ||
        projection.groupId != groupId || projection.epoch != epoch)
      throw std::runtime_error("capability binding differs from the request");
    const auto localUri = context.localProvider().toUri();
    if (projection.wrappedEpochKeyByProvider.size() != 1 ||
        projection.wrappedEpochKeyByProvider.count(localUri) != 1)
      throw std::runtime_error("assignment is not this Provider's projection");

    const auto certificate = certificateByProvider.find(localUri);
    if (certificate == certificateByProvider.end())
      throw std::runtime_error("no fixture certificate for local Provider");
    ProviderGroupCoordinatorOptions options;
    options.localProvider = localUri;
    options.unwrapEpochKey = [state, keyChain, localUri,
                              certificate = certificate->second] (
      const std::string& recipient, const ProviderGroupBytes& wrapped) {
      if (recipient != localUri)
        throw std::runtime_error("epoch-key unwrap targets another Provider");
      std::lock_guard<std::mutex> lock(state->mutex);
      const auto key = ndn_service_framework::unwrapSelectionGatedInputKey(
        ndn::Buffer(wrapped.begin(), wrapped.end()), certificate, *keyChain);
      return ProviderGroupBytes(key.begin(), key.end());
    };
    auto coordinator =
      std::make_shared<ProviderGroupCoordinator>(std::move(options));
    coordinator->installCapability(std::move(projection), ProviderGroupBytes{},
                                   true);
    const auto member =
      coordinator->findMemberBindingByProviderUri(localUri);
    if (!member || std::string(member->rank) != std::to_string(expectedRank))
      throw std::runtime_error("Provider rank differs from the selected role");
    state->rankChecks.fetch_add(1);
    const auto& installed = coordinator->capability();
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (expectedRole == "main") {
        state->mainProjectionEnvelopes =
          installed.wrappedEpochKeyByProvider.size();
        state->mainCapabilityDigest = installed.capabilityDigest;
      }
      else {
        state->remoteProjectionEnvelopes =
          installed.wrappedEpochKeyByProvider.size();
        state->remoteCapabilityDigest = installed.capabilityDigest;
      }
    }
    return coordinator;
  };

  auto mainHandler =
    [state, recordError, installProjection, plan, mode,
     expectedMain = mainProviderName, expectedRemote = remoteProviderName,
     requester, requestId, requestIdUri, planDigest, groupId, epoch] (
      ServiceProvider::CollaborationContext& context,
      const RequestMessage& request) {
    state->handlerCalls[0].fetch_add(1);
    try {
      auto coordinator =
        installProjection(context, "main", expectedMain, 0);
      const auto directions = makeOptionalExpertDirections(
        coordinator->capability(), plan, expectedMain, expectedRemote,
        requester, requestId, planDigest, groupId, epoch, mode);
      NdnsfCollaborationDependencyIo io(
        context, 10000, 7000, 60000, coordinator, nullptr, 1);

      const auto payload = request.getPayload();
      std::string routerInput;
      if (!payload.empty()) {
        routerInput.assign(reinterpret_cast<const char*>(payload.data()),
                           payload.size());
      }
      std::size_t rows = 0;
      if (routerInput == "router:rows=1")
        rows = 1;
      else if (routerInput == "router:rows=2")
        rows = 2;
      else if (routerInput != "router:rows=0")
        throw std::runtime_error("toy router input is not a valid row count");
      state->routerRows.store(rows);

      if (rows != 0) {
        if (!context.hasCurrentWorkAuthority())
          throw std::runtime_error(
            "main context lost authority before WORK");
        context.publish(
          OPTIONAL_EXPERT_EVENT_SCOPE, OPTIONAL_EXPERT_WORK_TOPIC,
          optionalEventPayload(static_cast<std::uint8_t>(rows)));
        state->workPublishes.fetch_add(1);
      }

      if (rows == 0) {
        const auto localRows = toyExpertOutput(0, optionalActivationRows(1));
        {
          std::lock_guard<std::mutex> lock(state->mutex);
          state->mergedRows = localRows;
        }
        if (!context.hasCurrentWorkAuthority())
          throw std::runtime_error(
            "main context lost authority before empty event");
        context.publish(
          OPTIONAL_EXPERT_EVENT_SCOPE, OPTIONAL_EXPERT_END_TOPIC,
          optionalEventPayload(0));
        state->endPublishes.fetch_add(1);
        std::vector<std::uint8_t> responsePayload;
        appendFloat32(responsePayload, localRows);
        if (!context.hasCurrentWorkAuthority())
          throw std::runtime_error(
            "main context lost authority before empty response");
        context.publishFinalResponse(
          ndn::Buffer(responsePayload.begin(), responsePayload.end()));
      }
      else {
        const auto& dispatchDirection = mode != OptionalExpertMode::FIXED
          ? directions.twoDispatch
          : (rows == 1 ? directions.oneDispatch : directions.twoDispatch);
        const auto& returnDirection = mode != OptionalExpertMode::FIXED
          ? directions.twoReturn
          : (rows == 1 ? directions.oneReturn : directions.twoReturn);
        const auto ids = optionalRoutedIds(rows);
        const auto activation = optionalActivationRows(rows);
        const std::vector<std::int64_t> idShape{
          static_cast<std::int64_t>(rows), 2};
        const std::vector<std::int64_t> activationShape{
          static_cast<std::int64_t>(rows),
          static_cast<std::int64_t>(OPTIONAL_EXPERT_WIDTH)};

        std::vector<std::uint8_t> activationPayload;
        appendFloat32(activationPayload, activation);
        const TensorBundle dispatchBundle = makeEncodedTensorBundle(
          dispatchDirection.endpoint.tensorId,
          {NamedTensor{"selected_expert_ids", TensorElementType::Int64,
                       idShape, encodeInt64Values(ids)},
           NamedTensor{"shared_activation", TensorElementType::Float32,
                       activationShape, std::move(activationPayload)}});
        io.publishOutput(requestIdUri, dispatchDirection.edge, dispatchBundle);
        state->dispatchPublishes.fetch_add(1);

        auto returnFuture =
          io.prefetchInput(requestIdUri, returnDirection.edge);
        if (returnFuture.wait_for(std::chrono::seconds(15)) !=
            std::future_status::ready)
          throw std::runtime_error(
            "optional expert return fetch did not complete");
        const auto returnedBundle = returnFuture.get();
        const auto returnedTensors = decodeTensorBundle(returnedBundle.payload);
        if (returnedTensors.size() != 2U)
          throw std::runtime_error(
            "optional expert return tensor count mismatch");
        const auto& returnedIdsTensor =
          findTensor(returnedTensors, "expert_output_ids");
        const auto& returnedRowsTensor =
          findTensor(returnedTensors, "expert_output_rows");
        const std::vector<std::int64_t> outputRowsShape{
          static_cast<std::int64_t>(rows), 2,
          static_cast<std::int64_t>(OPTIONAL_EXPERT_WIDTH)};
        if (returnedIdsTensor.elementType != TensorElementType::Int64 ||
            returnedIdsTensor.shape != idShape ||
            returnedRowsTensor.elementType != TensorElementType::Float32 ||
            returnedRowsTensor.shape != outputRowsShape)
          throw std::runtime_error(
            "optional expert return shape or class mismatch");
        const auto returnedIds =
          decodeOptionalInt64Tensor(returnedIdsTensor);
        const auto returnedRows =
          decodeOptionalFloat32Tensor(returnedRowsTensor);
        if (returnedIds != ids)
          throw std::runtime_error(
            "optional expert return IDs differ from dispatch");
        if (returnedRows.size() !=
            rows * 2U * OPTIONAL_EXPERT_WIDTH)
          throw std::runtime_error(
            "optional expert return row width mismatch");

        std::vector<float> merged(rows * OPTIONAL_EXPERT_WIDTH, 0.0F);
        const auto localRows = toyExpertOutput(0, activation);
        for (std::size_t row = 0; row < rows; ++row) {
          for (std::size_t column = 0; column < OPTIONAL_EXPERT_WIDTH;
               ++column) {
            const auto local =
              localRows[row * OPTIONAL_EXPERT_WIDTH + column];
            const auto first =
              returnedRows[(row * 2) * OPTIONAL_EXPERT_WIDTH + column];
            const auto second =
              returnedRows[(row * 2 + 1) * OPTIONAL_EXPERT_WIDTH + column];
            merged[row * OPTIONAL_EXPERT_WIDTH + column] =
              0.5F * first + 0.25F * local + 0.25F * second;
          }
        }

        {
          std::lock_guard<std::mutex> lock(state->mutex);
          state->dispatchIdShape = idShape;
          state->dispatchActivationShape = activationShape;
          state->dispatchIdType = TensorElementType::Int64;
          state->dispatchActivationType = TensorElementType::Float32;
          state->dispatchIds = ids;
          state->dispatchActivation = activation;
          state->returnIdShape = returnedIdsTensor.shape;
          state->returnRowsShape = returnedRowsTensor.shape;
          state->returnIdType = returnedIdsTensor.elementType;
          state->returnRowsType = returnedRowsTensor.elementType;
          state->returnIds = returnedIds;
          state->returnRows = returnedRows;
          state->mergedRows = merged;
        }

        if (!context.hasCurrentWorkAuthority())
          throw std::runtime_error(
            "main context lost authority before request END");
        context.publish(
          OPTIONAL_EXPERT_EVENT_SCOPE, OPTIONAL_EXPERT_END_TOPIC,
          optionalEventPayload(1));
        state->endPublishes.fetch_add(1);
        if (!context.hasCurrentWorkAuthority())
          throw std::runtime_error(
            "main context lost authority before response");
        std::vector<std::uint8_t> responsePayload;
        appendFloat32(responsePayload, merged);
        context.publishFinalResponse(
          ndn::Buffer(responsePayload.begin(), responsePayload.end()));
      }
    }
    catch (const std::exception& error) {
      recordError(std::string("main handler failed: ") + error.what());
    }
    catch (...) {
      recordError("main handler failed");
    }
    state->mainFinished.store(true);
  };

  auto remoteHandler =
    [state, recordError, installProjection, plan, mode,
     expectedMain = mainProviderName, expectedRemote = remoteProviderName,
     requester, requestId, requestIdUri, planDigest, groupId, epoch] (
      ServiceProvider::CollaborationContext& context,
      const RequestMessage&) {
    state->handlerCalls[1].fetch_add(1);
    try {
      auto coordinator =
        installProjection(context, "remote", expectedRemote, 1);
      const auto directions = makeOptionalExpertDirections(
        coordinator->capability(), plan, expectedMain, expectedRemote,
        requester, requestId, planDigest, groupId, epoch, mode);
      NdnsfCollaborationDependencyIo io(
        context, 10000, 7000, 60000, coordinator, nullptr, 1);

      context.allowData(OPTIONAL_EXPERT_EVENT_SCOPE,
                        OPTIONAL_EXPERT_EVENT_ROOT);
      const auto validateEvent = [&context, requestIdUri, expectedMain] (
          const ServiceProvider::CollaborationData& data) {
        if (data.sessionId != context.sessionId() ||
            data.sessionId != requestIdUri)
          throw std::runtime_error(
            "optional expert event belongs to another request lifecycle");
        if (data.keyScope != OPTIONAL_EXPERT_EVENT_SCOPE)
          throw std::runtime_error(
            "optional expert event uses another key scope");
        if (data.producer != expectedMain)
          throw std::runtime_error(
            "optional expert event producer is not main");
        if (data.producerRole != "main")
          throw std::runtime_error(
            "optional expert event producer role is not main");
        if (!context.hasCurrentWorkAuthority())
          throw std::runtime_error(
            "remote context lost authority while admitting an event");
      };
      const auto eventCount = [] (
          const ServiceProvider::CollaborationData& data) {
        if (data.payload.size() != 1)
          throw std::runtime_error(
            "optional expert event payload is not one byte");
        return static_cast<std::int64_t>(data.payload.front());
      };

      const auto firstEvent = context.waitOne(
        OPTIONAL_EXPERT_EVENT_SCOPE, OPTIONAL_EXPERT_EVENT_ROOT, 15000);
      if (!firstEvent)
        throw std::runtime_error("optional expert event did not arrive");
      validateEvent(*firstEvent);
      if (firstEvent->topic != OPTIONAL_EXPERT_WORK_TOPIC &&
          firstEvent->topic != OPTIONAL_EXPERT_END_TOPIC)
        throw std::runtime_error(
          "optional expert event topic is neither WORK nor END");

      if (firstEvent->topic == OPTIONAL_EXPERT_END_TOPIC) {
        if (eventCount(*firstEvent) != 0)
          throw std::runtime_error("empty request END count is not zero");
        state->endDeliveries.fetch_add(1);
        state->endSequence.store(firstEvent->sequence);
        state->observedEndCount.store(0);
        if (!context.completeRole())
          throw std::runtime_error("remote role completion was rejected");
        state->remoteFinished.store(true);
        return;
      }

      const auto workRows = eventCount(*firstEvent);
      if (workRows != 1 && workRows != 2)
        throw std::runtime_error(
          "optional expert WORK count is not 1 or 2");
      const auto rows = static_cast<std::size_t>(workRows);
      state->workDeliveries.fetch_add(1);
      state->workSequence.store(firstEvent->sequence);
      state->observedWorkRows.store(workRows);

      const auto& dispatchDirection = mode != OptionalExpertMode::FIXED
        ? directions.twoDispatch
        : (rows == 1 ? directions.oneDispatch : directions.twoDispatch);
      const auto& returnDirection = mode != OptionalExpertMode::FIXED
        ? directions.twoReturn
        : (rows == 1 ? directions.oneReturn : directions.twoReturn);
      auto dispatchFuture =
        io.prefetchInput(requestIdUri, dispatchDirection.edge);
      if (dispatchFuture.wait_for(std::chrono::seconds(15)) !=
          std::future_status::ready)
        throw std::runtime_error(
          "optional expert dispatch fetch did not complete");
      const auto dispatchBundle = dispatchFuture.get();
      const auto dispatchTensors = decodeTensorBundle(dispatchBundle.payload);
      if (dispatchTensors.size() != 2U)
        throw std::runtime_error(
          "optional expert dispatch tensor count mismatch");
      const auto& idsTensor =
        findTensor(dispatchTensors, "selected_expert_ids");
      const auto& activationTensor =
        findTensor(dispatchTensors, "shared_activation");
      const std::vector<std::int64_t> idShape{
        static_cast<std::int64_t>(rows), 2};
      const std::vector<std::int64_t> activationShape{
        static_cast<std::int64_t>(rows),
        static_cast<std::int64_t>(OPTIONAL_EXPERT_WIDTH)};
      if (idsTensor.elementType != TensorElementType::Int64 ||
          idsTensor.shape != idShape ||
          activationTensor.elementType != TensorElementType::Float32 ||
          activationTensor.shape != activationShape)
        throw std::runtime_error(
          "optional expert dispatch shape or class mismatch");
      const auto admittedIds = decodeOptionalInt64Tensor(idsTensor);
      const auto admittedActivation =
        decodeOptionalFloat32Tensor(activationTensor);
      if (admittedIds.size() != rows * 2U ||
          admittedActivation.size() != rows * OPTIONAL_EXPERT_WIDTH)
        throw std::runtime_error(
          "optional expert dispatch payload size mismatch");

      // The admitted WORK fixed the batch size. Validate the row-associated
      // IDs and remote expert ownership before any expert evaluation.
      for (std::size_t row = 0; row < rows; ++row) {
        for (std::size_t slot = 0; slot < 2; ++slot) {
          const auto expertId = admittedIds[row * 2 + slot];
          if (expertId != 1 && expertId != 2)
            throw std::runtime_error(
              "routed expert ID is not owned by the remote Provider");
          state->ownershipChecks.fetch_add(1);
        }
      }

      std::vector<std::uint8_t> rowsPayload;
      for (std::size_t row = 0; row < rows; ++row) {
        const std::vector<float> rowActivation(
          admittedActivation.begin() + row * OPTIONAL_EXPERT_WIDTH,
          admittedActivation.begin() + (row + 1) * OPTIONAL_EXPERT_WIDTH);
        for (std::size_t slot = 0; slot < 2; ++slot) {
          appendFloat32(rowsPayload,
            toyExpertOutput(admittedIds[row * 2 + slot], rowActivation));
        }
      }
      const std::vector<std::int64_t> outputRowsShape{
        static_cast<std::int64_t>(rows), 2,
        static_cast<std::int64_t>(OPTIONAL_EXPERT_WIDTH)};
      const TensorBundle returnBundle = makeEncodedTensorBundle(
        returnDirection.endpoint.tensorId,
        {NamedTensor{"expert_output_ids", TensorElementType::Int64,
                     idShape, encodeInt64Values(admittedIds)},
         NamedTensor{"expert_output_rows", TensorElementType::Float32,
                     outputRowsShape, std::move(rowsPayload)}});
      if (!context.hasCurrentWorkAuthority())
        throw std::runtime_error("remote context lost authority before return");
      io.publishOutput(requestIdUri, returnDirection.edge, returnBundle);
      state->returnPublishes.fetch_add(1);

      const auto endEvents = context.waitFor(
        OPTIONAL_EXPERT_EVENT_SCOPE, OPTIONAL_EXPERT_END_TOPIC, 1, 15000);
      if (endEvents.empty())
        throw std::runtime_error(
          "optional expert request END did not arrive");
      const auto& endEvent = endEvents.front();
      if (endEvent.topic != OPTIONAL_EXPERT_END_TOPIC)
        throw std::runtime_error(
          "optional expert END topic differs from its exact topic");
      validateEvent(endEvent);
      if (eventCount(endEvent) != 1)
        throw std::runtime_error(
          "dispatch request END count is not one");
      if (endEvent.sequence <= firstEvent->sequence)
        throw std::runtime_error(
          "optional expert request END preceded WORK");
      for (const auto& duplicate : endEvents) {
        if (duplicate.sequence != endEvent.sequence)
          throw std::runtime_error(
            "optional expert observed more than one request END");
      }
      state->endDeliveries.fetch_add(1);
      state->endSequence.store(endEvent.sequence);
      state->observedEndCount.store(1);
      if (!context.completeRole())
        throw std::runtime_error("remote role completion was rejected");
    }
    catch (const std::exception& error) {
      recordError(std::string("remote handler failed: ") + error.what());
    }
    catch (...) {
      recordError("remote handler failed");
    }
    state->remoteFinished.store(true);
  };

  auto unselectedHandler =
    [state, recordError] (ServiceProvider::CollaborationContext&,
                          const RequestMessage&) {
    state->handlerCalls[2].fetch_add(1);
    recordError("unselected Provider collaboration handler was invoked");
  };

  std::vector<ServiceProvider::ServiceRegistration> registrations;
  registrations.reserve(3);
  for (std::size_t index = 0; index < 3; ++index) {
    auto& provider = environment.provider(index);
    provider.setUseTokens(true);
    auto ackHandler = [state, index] (const RequestMessage& request) {
      state->ackCalls[index].fetch_add(1);
      ServiceProvider::AckDecision decision;
      decision.status = matchesExpertProfile(request, testExpertProfile());
      decision.payload = testExpertProfile();
      return decision;
    };
    if (index == 0) {
      registrations.push_back(provider.addScopedCollaborationHandler(
        serviceName, {"main", "remote"}, ackHandler, mainHandler));
    }
    else if (index == 1) {
      registrations.push_back(provider.addScopedCollaborationHandler(
        serviceName, {"main", "remote"}, ackHandler, remoteHandler));
    }
    else {
      registrations.push_back(provider.addScopedCollaborationHandler(
        serviceName, {"main", "remote"}, ackHandler, unselectedHandler));
    }
  }
  environment.user().setUseTokens(true);
  environment.enableProductionIngressForTest();

  CollaborationPlan collaborationPlan;
  const int ackCollectionMs = 1500;
  const int timeoutMs = 30000;
  collaborationPlan.ackCollectionTimeMs = ackCollectionMs;
  collaborationPlan.timeoutMs = timeoutMs;
  CollaborationRoleSpec mainRole;
  mainRole.role = "main";
  mainRole.service = serviceName;
  mainRole.terminalResponseOwner = true;
  CollaborationRoleSpec remoteRole;
  remoteRole.role = "remote";
  remoteRole.service = serviceName;
  collaborationPlan.roles = {std::move(mainRole), std::move(remoteRole)};
  collaborationPlan.keyScopes.push_back(
    {OPTIONAL_EXPERT_EVENT_SCOPE, {"main", "remote"}});
  BOOST_REQUIRE_EQUAL(collaborationPlan.keyScopes.size(), 1U);
  BOOST_CHECK_EQUAL(collaborationPlan.keyScopes.front().name,
                    OPTIONAL_EXPERT_EVENT_SCOPE);
  BOOST_CHECK_EQUAL(collaborationPlan.keyScopes.front().roles.size(), 2U);
  const auto& eventRoles = collaborationPlan.keyScopes.front().roles;
  BOOST_CHECK(std::find(eventRoles.begin(), eventRoles.end(), "main") !=
              eventRoles.end());
  BOOST_CHECK(std::find(eventRoles.begin(), eventRoles.end(), "remote") !=
              eventRoles.end());
  collaborationPlan.participantSelector =
    std::make_shared<SparseExpertProjectionSelection>(
      std::map<std::string, ndn::Name>{{"main", mainProviderName},
                                       {"remote", remoteProviderName}},
      capability);

  ndn::Buffer requestPayload(
    reinterpret_cast<const std::uint8_t*>(requestText.data()),
    requestText.size());
  const auto ackCoverage = [] (const std::vector<AckCandidate>& candidates) {
    std::set<std::string> providers;
    for (const auto& candidate : candidates) {
      if (candidate.ack.getStatus())
        providers.insert(candidate.providerName.toUri());
    }
    return providers.size() >= 3;
  };
  std::atomic<bool> staleClosureRejected{false};
  const auto returnedRequestId = environment.user().BeginCollaborationWithProviders(
    serviceName, requestPayload, ackCollectionMs, timeoutMs,
    [&, state, collaborationPlan] (const CollaborationAckClosure& closure) {
      state->ackClosed.store(true);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->ackProviders.clear();
        std::size_t positive = 0;
        for (const auto& candidate : closure.candidates) {
          state->ackProviders.push_back(candidate.providerName);
          if (matchesExpertProfile(candidate.ack, testExpertProfile()))
            ++positive;
        }
        state->ackCandidates.store(closure.candidates.size());
        state->positiveAcks.store(positive);
      }
      try {
        if (closure.digest.empty())
          throw std::runtime_error("ACK closure has no digest");
        auto stale = closure.digest;
        stale.back() = stale.back() == '0' ? '1' : '0';
        try {
          (void)environment.user().CommitCollaborationPlan(
            closure.requestId, stale, collaborationPlan);
        }
        catch (const std::invalid_argument& error) {
          if (std::string(error.what()) ==
              "collaboration ACK_CLOSED digest mismatch")
            staleClosureRejected.store(true);
        }
        if (!staleClosureRejected.load() ||
            std::any_of(std::begin(state->handlerCalls),
                        std::end(state->handlerCalls),
                        [](const auto& calls) { return calls.load() != 0; }))
          throw std::runtime_error("stale ACK closure admitted Provider work");
        const bool committed = environment.user().CommitCollaborationPlan(
          closure.requestId, closure.digest, collaborationPlan);
        state->planCommitted.store(committed);
        if (!committed)
          recordError("collaboration plan commit returned false");
      }
      catch (const std::exception& error) {
        recordError(std::string("collaboration plan commit failed: ") +
                    error.what());
      }
      catch (...) {
        recordError("collaboration plan commit failed");
      }
    },
    [state] (const ResponseMessage& response) {
      const auto payload = response.getPayload();
      std::lock_guard<std::mutex> lock(state->mutex);
      state->responsePayload.assign(payload.begin(), payload.end());
      state->responseStatus.store(response.getStatus());
      if (!response.getStatus()) {
        state->error = "Provider final response failed: " +
                       response.getErrorInfo();
        state->failed.store(true);
      }
      state->responseReceived.store(true);
    },
    [state] (const ndn::Name&) { state->timedOut.store(true); },
    requestId, ackCoverage, {}, std::nullopt, {}, {}, {}, {}, nullptr, testExpertProfile());
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);

  const auto terminal = [state] {
    return state->responseReceived.load() || state->timedOut.load() ||
           state->failed.load();
  };
  const auto deadline =
    std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!terminal() && std::chrono::steady_clock::now() < deadline)
    environment.pumpUntil(terminal);
  const bool reachedTerminal = terminal();
  const auto drainDeadline =
    std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while ((!state->mainFinished.load() || !state->remoteFinished.load()) &&
         std::chrono::steady_clock::now() < drainDeadline) {
    environment.pumpUntil([state] {
      return state->mainFinished.load() && state->remoteFinished.load();
    });
  }
  BOOST_REQUIRE_MESSAGE(reachedTerminal,
    "optional expert collaboration did not reach a terminal state");
  BOOST_REQUIRE_MESSAGE(state->error.empty(), state->error);
  BOOST_REQUIRE(state->mainFinished.load());
  BOOST_REQUIRE(state->remoteFinished.load());

  BOOST_CHECK(!state->timedOut.load());
  BOOST_REQUIRE(state->ackClosed.load());
  BOOST_CHECK_EQUAL(state->ackCandidates.load(), 3U);
  BOOST_CHECK_EQUAL(state->positiveAcks.load(), 3U);
  std::set<ndn::Name> acknowledgedProviders(state->ackProviders.begin(),
                                            state->ackProviders.end());
  BOOST_CHECK_EQUAL(acknowledgedProviders.size(), 3U);
  BOOST_CHECK(acknowledgedProviders.count(mainProviderName) == 1);
  BOOST_CHECK(acknowledgedProviders.count(remoteProviderName) == 1);
  BOOST_CHECK(acknowledgedProviders.count(unselectedProviderName) == 1);
  BOOST_CHECK(state->planCommitted.load());
  BOOST_CHECK(staleClosureRejected.load());

  for (std::size_t index = 0; index < 3; ++index)
    BOOST_CHECK_GE(state->ackCalls[index].load(), 1U);
  BOOST_CHECK_EQUAL(state->handlerCalls[0].load(), 1U);
  BOOST_CHECK_EQUAL(state->handlerCalls[1].load(), 1U);
  BOOST_CHECK_EQUAL(state->handlerCalls[2].load(), 0U);
  BOOST_CHECK_EQUAL(state->rankChecks.load(), 2U);
  BOOST_CHECK_EQUAL(state->ownershipChecks.load(), expectedRows * 2U);
  const std::size_t expectedWork = expectedRows == 0 ? 0U : 1U;
  BOOST_CHECK_EQUAL(state->workPublishes.load(), expectedWork);
  BOOST_CHECK_EQUAL(state->endPublishes.load(), 1U);
  BOOST_CHECK_EQUAL(state->workDeliveries.load(), expectedWork);
  BOOST_CHECK_EQUAL(state->endDeliveries.load(), 1U);
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    BOOST_CHECK_EQUAL(state->protectedWorkData.size(), expectedWork);
    BOOST_CHECK_EQUAL(state->protectedEndData.size(), 1U);
  }
  BOOST_CHECK_EQUAL(state->observedWorkRows.load(),
                    expectedRows == 0 ? -1
                                      : static_cast<std::int64_t>(expectedRows));
  BOOST_CHECK_EQUAL(state->observedEndCount.load(),
                    expectedRows == 0 ? 0 : 1);
  if (expectedRows != 0)
    BOOST_CHECK_GT(state->endSequence.load(), state->workSequence.load());
  BOOST_CHECK_EQUAL(state->dispatchPublishes.load(), expectedWork);
  BOOST_CHECK_EQUAL(state->returnPublishes.load(), expectedWork);
  if (mode != OptionalExpertMode::FIXED) {
    BOOST_CHECK_EQUAL(state->oneDispatchInterests.load(), 0U);
    BOOST_CHECK_EQUAL(state->oneReturnInterests.load(), 0U);
    BOOST_CHECK_GT(state->twoDispatchInterests.load(), 0U);
    BOOST_CHECK_GT(state->twoReturnInterests.load(), 0U);
    const auto expectedDispatchSegments =
      optionalSegmentCount(optionalDispatchBytes(expectedRows));
    const auto expectedReturnSegments =
      optionalSegmentCount(optionalReturnBytes(expectedRows));
    BOOST_CHECK_GT(expectedDispatchSegments, 1U);
    BOOST_CHECK_GT(expectedReturnSegments, 1U);
    BOOST_CHECK_EQUAL(state->variableDispatchSegments.load(),
                      expectedDispatchSegments);
    BOOST_CHECK_EQUAL(state->variableReturnSegments.load(),
                      expectedReturnSegments);
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      BOOST_CHECK_EQUAL(state->dispatchSourceInterests.size(),
                        expectedDispatchSegments);
      BOOST_CHECK_EQUAL(state->returnSourceInterests.size(),
                        expectedReturnSegments);
    }
    if (mode == OptionalExpertMode::BOUNDED_MANIFEST) {
      BOOST_CHECK_LE(state->variableDispatchSegments.load(),
                     plan.twoDispatch.maxSegments);
      BOOST_CHECK_LE(state->variableReturnSegments.load(),
                     plan.twoReturn.maxSegments);
    }
  }
  else {
    if (expectedRows != 1) {
      BOOST_CHECK_EQUAL(state->oneDispatchInterests.load(), 0U);
      BOOST_CHECK_EQUAL(state->oneReturnInterests.load(), 0U);
    }
    else {
      BOOST_CHECK_GT(state->oneDispatchInterests.load(), 0U);
      BOOST_CHECK_GT(state->oneReturnInterests.load(), 0U);
    }
    if (expectedRows != 2) {
      BOOST_CHECK_EQUAL(state->twoDispatchInterests.load(), 0U);
      BOOST_CHECK_EQUAL(state->twoReturnInterests.load(), 0U);
    }
    else {
      BOOST_CHECK_GT(state->twoDispatchInterests.load(), 0U);
      BOOST_CHECK_GT(state->twoReturnInterests.load(), 0U);
    }
  }
  BOOST_CHECK_EQUAL(state->routerRows.load(), expectedRows);
  BOOST_CHECK_EQUAL(state->mainProjectionEnvelopes, 1U);
  BOOST_CHECK_EQUAL(state->remoteProjectionEnvelopes, 1U);
  BOOST_CHECK_EQUAL(state->mainCapabilityDigest,
                    state->remoteCapabilityDigest);
  BOOST_CHECK(!state->mainCapabilityDigest.empty());

  const auto expectedIds = expectedRows == 0
    ? std::vector<std::int64_t>{} : optionalRoutedIds(expectedRows);
  const auto expectedActivation = expectedRows == 0
    ? std::vector<float>{} : optionalActivationRows(expectedRows);
  const auto expectedReturn = expectedRows == 0
    ? std::vector<float>{}
    : optionalLiteralReturnRows(expectedIds, expectedRows);
  const auto expectedMerged = expectedRows == 0
    ? optionalLiteralExpertRows(0, 1)
    : optionalLiteralMergedRows(expectedIds, expectedRows);

  if (expectedRows != 0) {
    const std::vector<std::int64_t> idShape{
      static_cast<std::int64_t>(expectedRows), 2};
    const std::vector<std::int64_t> activationShape{
      static_cast<std::int64_t>(expectedRows),
      static_cast<std::int64_t>(OPTIONAL_EXPERT_WIDTH)};
    const std::vector<std::int64_t> outputRowsShape{
      static_cast<std::int64_t>(expectedRows), 2,
      static_cast<std::int64_t>(OPTIONAL_EXPERT_WIDTH)};
    BOOST_CHECK(state->dispatchIdType == TensorElementType::Int64);
    BOOST_CHECK(state->dispatchIdShape == idShape);
    BOOST_CHECK(state->dispatchActivationType == TensorElementType::Float32);
    BOOST_CHECK(state->dispatchActivationShape == activationShape);
    BOOST_CHECK(state->returnIdType == TensorElementType::Int64);
    BOOST_CHECK(state->returnIdShape == idShape);
    BOOST_CHECK(state->returnRowsType == TensorElementType::Float32);
    BOOST_CHECK(state->returnRowsShape == outputRowsShape);
    BOOST_CHECK(state->dispatchIds == expectedIds);
    BOOST_CHECK(state->dispatchActivation == expectedActivation);
    BOOST_CHECK(state->returnIds == expectedIds);
    BOOST_CHECK(state->returnRows == expectedReturn);
  }
  BOOST_CHECK(state->dispatchIds == expectedIds);
  BOOST_CHECK(state->returnRows == expectedReturn);
  BOOST_CHECK(state->mergedRows == expectedMerged);

  std::vector<std::uint8_t> expectedPayload;
  appendFloat32(expectedPayload, expectedMerged);
  BOOST_REQUIRE(state->responseReceived.load());
  BOOST_CHECK(state->responseStatus.load());
  BOOST_CHECK(state->responsePayload ==
              ndn::Buffer(expectedPayload.begin(), expectedPayload.end()));
  BOOST_TEST_MESSAGE(
    "T012 optional expert case=" << label << " rows=" << expectedRows
      << " work=" << state->workPublishes.load()
      << " end=" << state->endPublishes.load()
      << " deliveries=" << state->workDeliveries.load() << "/"
      << state->endDeliveries.load()
      << " dispatch=" << state->dispatchPublishes.load()
      << " return=" << state->returnPublishes.load()
      << " one-interests=" << state->oneDispatchInterests.load() << "/"
      << state->oneReturnInterests.load()
      << " two-interests=" << state->twoDispatchInterests.load() << "/"
      << state->twoReturnInterests.load());
}

} // namespace

// T012: three real Provider SVS handlers ACK; Selection authorizes main and
// remote with per-request projected GroupCapabilityV1 objects and the
// spec282-expert-event scope. The toy router in main reads only generated
// request input. For a nonempty route it publishes an authenticated WORK
// event with the row count, admits one sealed dispatch/return pair, then
// publishes one request-wide END with the dispatch count before the terminal
// Response. Zero rows publish only END count zero, so the remote finishes
// without any per-batch control, dispatch, return or result Interest. Remote
// admits WORK/END only through the protected collaboration queue and validates
// session, scope, topic, producer and producer role. Actual per-variant
// Interests prove the unused exact pair was never fetched, and the literal
// oracle checks every returned row and the merged local/remote order.
BOOST_AUTO_TEST_CASE(SelectedProvidersRouteOptionalExpertBatches)
{
  BOOST_CHECK_EQUAL(optionalLiteralExpertRows(2, 1)[0], 5.0F);
  BOOST_CHECK_EQUAL(optionalLiteralExpertRows(2, 1)[1], 8.0F);
  BOOST_CHECK_EQUAL(optionalLiteralExpertRows(1, 1)[0], 3.0F);
  BOOST_CHECK_EQUAL(optionalLiteralExpertRows(1, 1)[1], 5.0F);
  BOOST_CHECK_EQUAL(optionalLiteralExpertRows(2, 2)[OPTIONAL_EXPERT_WIDTH],
                    35.0F);
  BOOST_CHECK_EQUAL(optionalLiteralExpertRows(1, 2)[OPTIONAL_EXPERT_WIDTH],
                    23.0F);

  runOptionalExpertCase(0, "empty", "router:rows=0", 0,
                        OptionalExpertMode::FIXED);
  runOptionalExpertCase(1, "one-row", "router:rows=1", 1,
                        OptionalExpertMode::FIXED);
  runOptionalExpertCase(2, "two-rows", "router:rows=2", 2,
                        OptionalExpertMode::FIXED);
}

// T012 variable geometry: both row counts admit the same forward operation 3
// and backward operation 4 with the two-row byte/segment bounds and no sealed
// manifest geometry. The authenticated manifest before the first segment fixes
// the actual segment count, so the one-row and two-row runs request identical
// operation types and tensor IDs with different segment counts. The same
// protected WORK/END sequence and per-row literal oracle still apply.
BOOST_AUTO_TEST_CASE(SelectedProvidersRouteOptionalExpertVariableGeometry)
{
  const auto plan = makeOptionalExpertPlan();
  BOOST_CHECK_EQUAL(plan.twoDispatch.operationIndex, 3U);
  BOOST_CHECK_EQUAL(plan.twoReturn.operationIndex, 4U);
  BOOST_CHECK_EQUAL(plan.twoDispatch.kind, "EXPERT_DISPATCH_TWO");
  BOOST_CHECK_EQUAL(plan.twoReturn.kind, "EXPERT_RETURN_TWO");
  BOOST_CHECK_LT(optionalSegmentCount(optionalDispatchBytes(1)),
                 optionalSegmentCount(optionalDispatchBytes(2)));
  BOOST_CHECK_LT(optionalSegmentCount(optionalReturnBytes(1)),
                 optionalSegmentCount(optionalReturnBytes(2)));
  runOptionalExpertCase(3, "variable-one-row", "router:rows=1", 1,
                        OptionalExpertMode::VARIABLE);
  runOptionalExpertCase(4, "variable-two-rows", "router:rows=2", 2,
                        OptionalExpertMode::VARIABLE);
}

// T012 bounded signed root: one dispatch/return pair signed with the two-row
// operation IDs, byte and segment limits, and discovery mode that seals only
// the upper source bound plus the chunk bytes. The authenticated root supplies
// the actual count (two sources for one row, three for two rows); DI must never
// request a source beyond that count even though the signed cap is larger.
BOOST_AUTO_TEST_CASE(SelectedProvidersRouteOptionalExpertBoundedManifestGeometry)
{
  const auto plan = makeOptionalExpertPlan();
  BOOST_REQUIRE(plan.twoDispatchManifest.has_value());
  BOOST_REQUIRE(plan.twoReturnManifest.has_value());
  BOOST_CHECK_EQUAL(plan.twoDispatch.operationIndex, 3U);
  BOOST_CHECK_EQUAL(plan.twoReturn.operationIndex, 4U);
  BOOST_CHECK_EQUAL(plan.twoDispatch.maxSegments,
                    optionalSegmentCount(optionalDispatchBytes(2)));
  BOOST_CHECK_EQUAL(plan.twoReturn.maxSegments,
                    optionalSegmentCount(optionalReturnBytes(2)));
  BOOST_CHECK_LT(optionalSegmentCount(optionalDispatchBytes(1)),
                 plan.twoDispatch.maxSegments);
  BOOST_CHECK_LT(optionalSegmentCount(optionalReturnBytes(1)),
                 plan.twoReturn.maxSegments);
  runOptionalExpertCase(5, "bounded-one-row", "router:rows=1", 1,
                        OptionalExpertMode::BOUNDED_MANIFEST);
  runOptionalExpertCase(6, "bounded-two-rows", "router:rows=2", 2,
                        OptionalExpertMode::BOUNDED_MANIFEST);
}

// Block relay framing: one 16-byte header (expert count, row count) followed by
// the expert ids and the de-duplicated activation rows; the return repeats the
// header and carries one contribution row per expert and dispatched row. The
// backend side is driven here with raw bytes, which also pins the wire layout
// independently of the relay's own encoder.
BOOST_AUTO_TEST_SUITE(SparseExpertRelayBatching)

namespace {

using Relay = ndn_service_framework::test::SparseExpertRelay;
constexpr std::size_t kWidth = Relay::WIDTH;
constexpr std::size_t kHeaderBytes = 16;

bool
writeAllBytes(int fd, const std::vector<std::uint8_t>& bytes)
{
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const auto written = ::write(fd, bytes.data() + offset, bytes.size() - offset);
    if (written <= 0) return false;
    offset += static_cast<std::size_t>(written);
  }
  return true;
}

bool
readAllBytes(int fd, std::vector<std::uint8_t>& bytes)
{
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const auto got = ::read(fd, bytes.data() + offset, bytes.size() - offset);
    if (got <= 0) return false;
    offset += static_cast<std::size_t>(got);
  }
  return true;
}

std::vector<std::uint8_t>
blockHeader(std::size_t experts, std::size_t rows)
{
  std::vector<std::uint8_t> bytes(kHeaderBytes, 0);
  const std::uint64_t values[2] = {static_cast<std::uint64_t>(experts),
                                   static_cast<std::uint64_t>(rows)};
  for (std::size_t field = 0; field < 2; ++field)
    for (std::size_t index = 0; index < 8; ++index)
      bytes[field * 8 + index] = static_cast<std::uint8_t>(values[field] >> (8 * index));
  return bytes;
}

std::vector<std::uint8_t>
blockPayload(const std::vector<std::int64_t>& ids, const std::vector<float>& values)
{
  std::vector<std::uint8_t> bytes(ids.size() * 8 + values.size() * 4);
  std::size_t offset = 0;
  for (const auto id : ids) {
    const auto value = static_cast<std::uint64_t>(id);
    for (std::size_t index = 0; index < 8; ++index)
      bytes[offset + index] = static_cast<std::uint8_t>(value >> (8 * index));
    offset += 8;
  }
  for (const auto number : values) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &number, sizeof(bits));
    for (std::size_t index = 0; index < 4; ++index)
      bytes[offset + index] = static_cast<std::uint8_t>(bits >> (8 * index));
    offset += 4;
  }
  return bytes;
}

std::vector<float>
rowValues(std::size_t rows, float seed)
{
  std::vector<float> values(rows * kWidth);
  for (std::size_t index = 0; index < values.size(); ++index)
    values[index] = seed + static_cast<float>(index) * 0.5F;
  return values;
}

} // namespace

void
checkBlockRelay(const std::vector<std::int64_t>& ids, std::size_t expectedRows)
{
  int mainPair[2] = {-1, -1};
  int remotePair[2] = {-1, -1};
  BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, mainPair), 0);
  BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, remotePair), 0);

  const std::vector<float> activations = rowValues(3, 0.0F);
  const auto contributions = rowValues(expectedRows, 0.25F);
  const auto requestBytes = blockPayload(ids, activations);
  const auto resultBytes = blockPayload(ids, contributions);

  std::string backendError;
  std::thread backend([&] {
    try {
      BOOST_REQUIRE(writeAllBytes(mainPair[0], blockHeader(ids.size(), 3)));
      BOOST_REQUIRE(writeAllBytes(mainPair[0], requestBytes));
      std::vector<std::uint8_t> admittedHeader(kHeaderBytes);
      BOOST_REQUIRE(readAllBytes(remotePair[0], admittedHeader));
      BOOST_REQUIRE(admittedHeader == blockHeader(ids.size(), 3));
      std::vector<std::uint8_t> admitted(requestBytes.size());
      BOOST_REQUIRE(readAllBytes(remotePair[0], admitted));
      BOOST_REQUIRE(admitted == requestBytes);
      BOOST_REQUIRE(writeAllBytes(remotePair[0], blockHeader(ids.size(), 3)));
      BOOST_REQUIRE(writeAllBytes(remotePair[0], resultBytes));
      BOOST_REQUIRE(readAllBytes(mainPair[0], admittedHeader));
      BOOST_REQUIRE(admittedHeader == blockHeader(ids.size(), 3));
      std::vector<std::uint8_t> admittedResult(resultBytes.size());
      BOOST_REQUIRE(readAllBytes(mainPair[0], admittedResult));
      BOOST_REQUIRE(admittedResult == resultBytes);
      ::close(mainPair[0]);
      ::close(remotePair[0]);
    }
    catch (const std::exception& error) {
      backendError = error.what();
    }
  });

  Relay relay(mainPair[1], remotePair[1], std::chrono::seconds(5));
  std::size_t dispatchedRows = 0;
  std::size_t returnedContributions = 0;
  const auto completed = relay.runBatched(
    [&](std::size_t, const Relay::BatchRequest& request) {
      dispatchedRows += request.rowCount;
      return request;
    },
    [&](std::size_t, const Relay::BatchResult& result, const Relay::BatchRequest&) {
      returnedContributions += result.contributions.size() / kWidth;
      return result;
    });
  backend.join();

  BOOST_CHECK_EQUAL(completed, 1U);
  BOOST_CHECK_EQUAL(dispatchedRows, 3U);
  BOOST_CHECK_EQUAL(returnedContributions, expectedRows);
  BOOST_CHECK(backendError.empty());
  ::close(mainPair[1]);
  ::close(remotePair[1]);
}

BOOST_AUTO_TEST_CASE(BlockRelayExchangesEveryRowAndEndsOnCleanEof)
{
  checkBlockRelay({1, 3, 5, 7, 9, 11, 13, 15}, 24);
}

BOOST_AUTO_TEST_CASE(BlockRelayExchangesOnlySelectedPromptRoutes)
{
  const auto prefix = Relay::PROMPT | (39LL << 32) | (4064LL << 16);
  checkBlockRelay({prefix + 3, prefix + 1, prefix + 9, prefix + 11, prefix + 13,
                   prefix + 256 + 3, prefix + 512 + 5, prefix + 512 + 1, prefix + 512 + 9}, 9);
}

BOOST_AUTO_TEST_CASE(BlockRelayRejectsAGeometryMismatch)
{
  int mainPair[2] = {-1, -1};
  int remotePair[2] = {-1, -1};
  BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, mainPair), 0);
  BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, remotePair), 0);

  const std::vector<std::int64_t> ids{7, 9};
  const auto requestBytes = blockPayload(ids, rowValues(2, 0.0F));

  std::thread backend([&] {
    writeAllBytes(mainPair[0], blockHeader(2, 2));
    writeAllBytes(mainPair[0], requestBytes);
    std::vector<std::uint8_t> admittedHeader(kHeaderBytes);
    readAllBytes(remotePair[0], admittedHeader);
    std::vector<std::uint8_t> admitted(requestBytes.size());
    readAllBytes(remotePair[0], admitted);
    // The backend claims three rows for a two-row request.
    writeAllBytes(remotePair[0], blockHeader(2, 3));
    ::close(mainPair[0]);
    ::close(remotePair[0]);
  });

  Relay relay(mainPair[1], remotePair[1], std::chrono::seconds(5));
  BOOST_CHECK_THROW(relay.runBatched(
    [](std::size_t, const Relay::BatchRequest& request) { return request; },
    [](std::size_t, const Relay::BatchResult& result, const Relay::BatchRequest&) {
      return result;
    }),
    std::runtime_error);
  backend.join();
  ::close(mainPair[1]);
  ::close(remotePair[1]);
}

void
checkInvalidExpertIds(const std::vector<std::int64_t>& ids)
{
  int mainPair[2] = {-1, -1};
  int remotePair[2] = {-1, -1};
  BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, mainPair), 0);
  BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, remotePair), 0);

  std::thread backend([&] {
    writeAllBytes(mainPair[0], blockHeader(2, 1));
    writeAllBytes(mainPair[0], blockPayload(ids, rowValues(1, 0.0F)));
    ::close(mainPair[0]);
    ::close(remotePair[0]);
  });

  Relay relay(mainPair[1], remotePair[1], std::chrono::seconds(5));
  BOOST_CHECK_THROW(relay.runBatched(
    [](std::size_t, const Relay::BatchRequest& request) { return request; },
    [](std::size_t, const Relay::BatchResult& result, const Relay::BatchRequest&) {
      return result;
    }),
    std::runtime_error);
  backend.join();
  ::close(mainPair[1]);
  ::close(remotePair[1]);
}

BOOST_AUTO_TEST_CASE(BlockRelayRejectsDuplicateExpertIds)
{
  checkInvalidExpertIds({5, 5});
  checkInvalidExpertIds({Relay::PROMPT + 5, Relay::PROMPT + 5});
  checkInvalidExpertIds({Relay::PROMPT + 5, Relay::PROMPT + 256});
  checkInvalidExpertIds({Relay::PROMPT + 5, Relay::PROMPT + 65536 + 6});
}

BOOST_AUTO_TEST_CASE(BlockRelayRejectsMixedLayers)
{
  checkInvalidExpertIds({5, (1LL << 32) | 6});
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE_END()
} // namespace ndnsf::di::tests
