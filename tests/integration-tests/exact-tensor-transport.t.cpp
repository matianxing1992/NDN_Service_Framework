#include "tests/boost-test.hpp"
#include "ndnsf-integration-fixture.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanProjectionBuilder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/ProtectedBlobManifest.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include <ndn-cxx/lp/tags.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/util/scheduler.hpp>
#include <boost/asio/post.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <ndn-cxx/util/signal/scoped-connection.hpp>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <thread>
#include <zlib.h>

namespace ndnsf::di {
struct PrefetchWorkerOracle
{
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
    if (provider.m_IMS.getLimit() < count + 64) {
      throw std::logic_error("publication probe exceeds the existing IMS limit");
    }
    while (provider.m_IMS.size() < count) {
      auto name = ndn::Name(provider.getName()).append("SPEC216").append("UNRELATED")
                    .appendNumber(provider.m_IMS.size());
      auto data = std::make_shared<ndn::Data>(name);
      data->setContent(ndn::Buffer{0x42});
      keys.sign(*data, ndn::security::signingWithSha256());
      provider.m_IMS.insert(*data);
    }
    return provider.m_IMS.size();
  }

  static bool publish(ServiceProvider& provider, const ndn::Name& name,
                      const ndn::Buffer& payload,
                      std::vector<std::shared_ptr<const ndn::Data>>& originals)
  {
    return provider.publishCollaborationOwnedExactData(
      ndn::Name("/spec216/publication-probe"), "publication-probe",
      {{name, payload}}, 60000, nullptr, &originals, 64U * 1024U * 1024U);
  }

  static void poison(ServiceProvider& provider, const ndn::Data& packet)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    provider.m_IMS.insert(packet);
  }

  static void poisonStale(ServiceProvider& provider, const ndn::Data& packet)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    provider.m_IMS.insert(packet, ndn::time::milliseconds(0));
  }

  static bool contains(ServiceProvider& provider, const ndn::Name& name, bool fresh = false)
  {
    std::lock_guard<std::mutex> lock(provider._cache_mutex);
    ndn::Interest interest(name);
    interest.setCanBePrefix(false);
    interest.setMustBeFresh(fresh);
    return static_cast<bool>(provider.m_IMS.find(interest));
  }

  static bool publishBatch(ServiceProvider& provider,
                           const std::vector<std::pair<ndn::Name, ndn::Buffer>>& objects,
                           std::vector<std::shared_ptr<const ndn::Data>>& originals)
  {
    return provider.publishCollaborationOwnedExactData(
      ndn::Name("/spec216/publication-probe"), "publication-probe",
      objects, 60000, nullptr, &originals, 64U * 1024U * 1024U);
  }
};
}

namespace ndnsf::di::tests {
using namespace ndn_service_framework;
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
            bool checkpointFinalize = false, ReadyExecutor readyExecutor = ReadyExecutor::DEFAULT)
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
  const bool manifestAuthenticated = mode == "manifest-authenticated" || cancelManifestMembers;
  const bool cancelInlineOverflow = mode == "inline-oversize-cancel";
  const bool inlineOversize = mode == "inline-oversize" || cancelInlineOverflow;
  const bool cancelRollingMembers = mode == "inline-multi-window-cancel";
  const bool rollingMembers = mode == "inline-multi-window" || cancelRollingMembers;
  const bool inlineWithMembers = mode == "inline-members" || rollingMembers;
  bool holdManifestMember = (manifestAuthenticated || inlineOversize || inlineWithMembers) &&
    prefetchWorkerCount != 0;
  std::optional<ndn::Data> heldManifestMember;
  constexpr uint32_t manifestSourceSegments = 129;
  const bool largerDiskSegments = mode == "large-disk-publication-7600";
  const bool largeDiskPublication = mode == "large-disk-publication" || largerDiskSegments;
  const bool sharedCancellation = mode == "shared-tp-cancel";
  const bool sharedFanout = mode == "shared-tp-partial" || sharedCancellation;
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
          if (manifestAuthenticated) {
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
  operation.kind = feedback ? "TOKEN_FEEDBACK" :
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
    {producer.getName().toUri(), 0, "offer-producer", producer.getName().toUri()},
    {consumer.getName().toUri(), 1, "offer-consumer", consumer.getName().toUri()}};
  if (sharedFanout) {
    const auto name = environment.provider(2).getName().toUri();
    members.push_back({name, 2, "offer-second-consumer", name});
  }
  const auto capability = producerCoordinator->createCapability(
      requestId.toUri(), "attempt-1", planDigest, groupId, 3, std::move(members),
      permittedOperations, inflightBudget,
      shortDeadline ? 700 : 5000, shortDeadline ? 1800 : 30000);
  auto consumerCoordinator =
      std::make_shared<ProviderGroupCoordinator>(options);
  consumerCoordinator->installCapability(
      capability,
      producerCoordinator->epochKeyForProvider(producer.getName().toUri()),
      true);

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
  if (observedSizing) endpoint.namingOperationStride = 8;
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
    endpoint.segmentManifest = TensorSegmentManifestGeometry{manifestSourceSegments, 7000};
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
    rollingMembers ? 6 * chunkSize + 17 :
    (mode == "inline-single" || deferredInlineRoot || deferredBarrier) ? 5994 :
    manifestAuthenticated ? (manifestSourceSegments - 1) * chunkSize + 17 :
    adaptiveWindow ? 64 * 7000 + 17 :
    (windowCancellation || windowRefill || mode == "inline-window") ? 20 * 7000 + 17 :
    (prefetch || boundedWindow) ? 12 * 7000 + 17 :
    mode.empty() ? 200 * 7000 + 17 : legacy ? 19 : 7017);
  for (std::size_t index = 0; index < original.payload.size(); ++index) {
    original.payload[index] = static_cast<std::uint8_t>(index * 31 + 7);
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
  const auto producerWork = (mode == "prefetch" || sharedFanout || largeDiskPublication)
    ? makeNativeWorkStatistics() : nullptr;
  const auto consumerWork = (mode == "prefetch" || mode == "prefetch-renewals" || adaptiveWindow ||
                             manifestAuthenticated || shareApplicationWorker ||
                             holdManifestMember)
    ? makeNativeWorkStatistics() : nullptr;
  NdnsfCollaborationDependencyIo producerIo(
      producerContext, 5000, chunkSize, 60000, producerCoordinator, nullptr, 0, producerWork,
      largeDiskPublication ? 64U << 20 : mode == "disk" ? 1U << 20 : 0U,
      nullptr, {}, collectTransferObservations);
  std::shared_ptr<BoundedWorkerPool> sharedReadyWorkers;
  if (mode == "inline-pool-multi") {
    sharedReadyWorkers = std::make_shared<BoundedWorkerPool>("fixture shared DI readiness", 2);
    sharedReadyWorkers->setThreadCount(1);
    BOOST_CHECK_EQUAL(sharedReadyWorkers->getThreadCount(), 1U);
    BOOST_CHECK_EQUAL(sharedReadyWorkers->getStartedThreadCount(), 0U);
  }
  auto applicationWorker = shareApplicationWorker ? std::make_unique<ProviderRoleWorker>(1)
                                                 : nullptr;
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
  else if (mode != "prefetch-renewals") {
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
    auto otherCoordinator = std::make_shared<ProviderGroupCoordinator>(options);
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
    holdManifestInterests = sharedCancellation;
    auto first = consumerIo.prefetchInput("session-v3", edge);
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
    BOOST_CHECK(otherWires == uniquePackets);
    BOOST_CHECK_EQUAL(otherWires.size(), expectedSegments + 1);
    BOOST_CHECK_EQUAL(producerWork->snapshot().counts.at("tensor.objectManifestCalls"), 1U);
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
    fetchOperation.notifyWhenReady([completions] { ++*completions; });
    BOOST_REQUIRE(fetchOperation.notifyWhenFirstReadSettles);
    fetchOperation.notifyWhenFirstReadSettles([firstReads] { ++*firstReads; });
    if (manifestAuthenticated) {
      BOOST_REQUIRE(fetchOperation.neededByStep);
      fetchOperation.neededByStep->store(true, std::memory_order_relaxed);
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
    environment.pumpUntil([&] { return completions->load() != 0; });
    BOOST_CHECK_EQUAL(completions->load(), 1U);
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
  if (mode == "disk") {
    const auto firstWires = uniquePackets;
    BOOST_REQUIRE_GT(firstWires.size(), 1U);
    for (const auto& item : firstWires)
      BOOST_CHECK_EQUAL(producer.evictImsPrefixForTest(item.first), 0U);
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
      auto reads = std::async(std::launch::async, [&] {
        for (const auto& item : firstWires) {
          const auto content = consumerContext.fetchSignedExactData(
            groupId, item.first, producer.getName(), 5000);
          if (!content) throw std::runtime_error("exact tensor retry original is absent");
        }
      });
      environment.pumpUntil([&] { return reads.wait_for(0ms) == std::future_status::ready; });
      BOOST_REQUIRE_NO_THROW(reads.get());
    };
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", edge, original));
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
    BOOST_CHECK_EQUAL(segmentNamesBeforeManifest, 0U);
    BOOST_CHECK_EQUAL(requestedSegments.size(), manifestSourceSegments);
    for (const auto& [name, wire] : uniquePackets) {
      const ndn::Data packet(ndn::Block(std::make_shared<const ndn::Buffer>(wire)));
      if (name == ndn::Name(edge.manifestDataName)) {
        BOOST_CHECK(packet.getSignatureInfo().hasKeyLocator());
      }
      else {
        BOOST_CHECK_EQUAL(packet.getSignatureType(), ndn::tlv::DigestSha256);
        BOOST_CHECK(issuedSourceInterests.count(packet.getFullName()) != 0);
      }
    }
    const auto originals = uniquePackets;
    const auto before = packets;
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
BOOST_AUTO_TEST_CASE(ManifestTensorUsesProvenDigestNamesAndReplaysOriginals)
{
  runTransfer("manifest-authenticated", true, 0, 1);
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
} // namespace ndnsf::di::tests
