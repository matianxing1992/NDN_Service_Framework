#include "face-data-reference-fetcher.hpp"
#include "ndn-service-framework/TimelineTrace.hpp"
#include "ndn-service-framework/exact-data-congestion-window.hpp"

#include <ndn-cxx/security/certificate-fetcher-offline.hpp>
#include <ndn-cxx/security/validation-policy.hpp>
#include <ndn-cxx/security/validator.hpp>
#include <ndn-cxx/util/segment-fetcher.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace ndnsf_distributed_repo::detail {

ManifestSourceWindow::ManifestSourceWindow(std::size_t capacity)
  : m_capacity(capacity)
{
  if (capacity == 0 || capacity > MAX_NAMED_PACKET_COUNT)
    throw std::invalid_argument("repo-manifest-source-window-invalid");
}

bool
ManifestSourceWindow::tryAcquire(const void* owner, const std::function<void()>& wake)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_pending == m_capacity || (!m_waiters.empty() && m_waiters.front().owner != owner)) {
    if (std::none_of(m_waiters.begin(), m_waiters.end(),
                     [&](const auto& waiter) { return waiter.owner == owner; })) {
      m_waiters.push_back({owner, wake});
    }
    return false;
  }
  if (!m_waiters.empty()) m_waiters.pop_front();
  m_peak = std::max(m_peak, ++m_pending);
  wakeNext();
  return true;
}

void
ManifestSourceWindow::release(std::size_t count, const void* cancelledOwner)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_pending -= count;
  if (cancelledOwner) {
    m_waiters.erase(std::remove_if(m_waiters.begin(), m_waiters.end(),
      [&](const auto& waiter) { return waiter.owner == cancelledOwner; }), m_waiters.end());
  }
  wakeNext();
}

std::size_t
ManifestSourceWindow::peak() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_peak;
}

void
ManifestSourceWindow::wakeNext() noexcept
{
  if (m_pending < m_capacity && !m_waiters.empty() && !m_waiters.front().notified) {
    try {
      m_waiters.front().wake();
      m_waiters.front().notified = true;
    }
    catch (...) {
      // A failed post leaves the waiter eligible for another wake or deadline cancellation.
    }
  }
}

void
traceManifestRoot(const ndn::Name& name, const char* stage) noexcept
{
  try {
    if (!ndn_service_framework::controlTimingEnvEnabled() || name.empty()) return;
    static const ndn::name::Component rootComponent("MANIFEST");
    if (name[-1] == rootComponent) {
      ndn_service_framework::logControlTiming("repo-manifest-root", stage, name);
    }
  }
  catch (...) {
    // Diagnostic logging must not affect the original Interest or Data path.
  }
}

bool
traceManifestSource(const ndn::Name& name, const char* stage, std::size_t lookupSize,
                    std::size_t drainSize) noexcept
{
  try {
    static const bool enabled = [] {
      const auto* value = std::getenv("NDNSF_REPO_SOURCE_TIMING");
      return value != nullptr && std::string_view(value) == "1";
    }();
    if (!enabled || name.size() < 2) return false;
    static const ndn::name::Component sourceComponent("DATA");
    const bool full = name[-1].isImplicitSha256Digest();
    const size_t components = name.size() - full;
    constexpr size_t SAMPLE_EVERY = 128;
    if (components < 2 || name[components - 2] != sourceComponent ||
        !name[components - 1].isSegment() || name[components - 1].toSegment() % SAMPLE_EVERY != 0)
      return false;
    const auto ordinaryName = full ? name.getPrefix(-1) : name;
    if (lookupSize != 0) {
      ndn_service_framework::logControlTiming("repo-manifest-source", stage, ordinaryName,
        {{"lookup_size", std::to_string(lookupSize)}, {"drain_size", std::to_string(drainSize)}});
    }
    else {
      ndn_service_framework::logControlTiming("repo-manifest-source", stage, ordinaryName);
    }
    return true;
  }
  catch (...) {
    // Sample failures must not change the original Interest or Data path.
    return false;
  }
}

namespace {

constexpr std::size_t MAX_ORIGINAL_DATA_PACKET_COUNT = 1000000;
constexpr std::size_t INITIAL_SLOW_START_THRESHOLD = 64;
constexpr uint64_t MAX_MATERIALIZED_WIRE_BYTES = 32ULL << 20;

std::size_t
checkedPacketCount(std::size_t count, uint64_t bytes)
{
  if (count == 0 || count > MAX_ORIGINAL_DATA_PACKET_COUNT || count > bytes ||
      bytes == 0 || bytes > REPO_USER_STORAGE_OBJECT_MAX_BYTES) {
    throw std::invalid_argument("repo-original-packet-spool-budget-invalid");
  }
  return count;
}

struct FetchAdmission
{
  FetchAdmission(std::shared_ptr<std::atomic<bool>> active, std::shared_ptr<void> lifetime)
    : active(std::move(active))
    , lifetime(std::move(lifetime))
  {
    if (this->active->exchange(true)) {
      throw std::runtime_error("repo-original-packet-fetch-busy");
    }
  }

  ~FetchAdmission()
  {
    active->store(false);
  }

  std::shared_ptr<std::atomic<bool>> active;
  std::shared_ptr<void> lifetime;
};

/** Transport geometry only; authenticated digest/signature admission stays with the caller. */
class PacketGeometryPolicy final : public ndn::security::ValidationPolicy
{
public:
  explicit
  PacketGeometryPolicy(std::function<void(const ndn::Data&)> check)
    : m_check(std::move(check))
  {}

  void
  checkPolicy(const ndn::Data& data,
    const std::shared_ptr<ndn::security::ValidationState>& state,
    const ValidationContinuation& next) override
  {
    try {
      m_check(data);
    }
    catch (const std::exception& error) {
      state->fail({ndn::security::ValidationError::POLICY_ERROR, error.what()});
      return;
    }
    next(nullptr, state);
  }

  void
  checkPolicy(const ndn::Interest&,
    const std::shared_ptr<ndn::security::ValidationState>& state,
    const ValidationContinuation&) override
  {
    state->fail({ndn::security::ValidationError::POLICY_ERROR, "Data-only transport policy"});
  }

private:
  std::function<void(const ndn::Data&)> m_check;
};

struct SegmentedTransferResult
{
  std::shared_ptr<FaceDataReferencePacketSpool> spool;
  uint64_t wireBytes = 0;
  std::size_t packets = 0;
  std::size_t timeouts = 0;
  std::size_t nacks = 0;
  std::size_t marks = 0;
  std::string error;
};

/** Upstream owns AIMD/retries. Signals retain resources, never the waiting owner or fetcher. */
struct SegmentedTransfer : std::enable_shared_from_this<SegmentedTransfer>
{
  SegmentedTransfer(ndn::Face& face, ndn::Name prefix, std::size_t count, uint64_t budget)
    : face(face)
    , prefix(std::move(prefix))
    , count(count)
    , budget(budget)
  {
    result.spool = std::make_shared<FaceDataReferencePacketSpool>(count, budget);
  }

  void
  validate(const ndn::Data& data)
  {
    current();
    const auto& name = data.getName();
    if (finishing || name.size() != prefix.size() + 1 || !prefix.isPrefixOf(name) ||
        !name[-1].isSegment())
      throw std::runtime_error("repo-original-segment-name-mismatch");
    const auto index = name[-1].toSegment();
    if (index >= count || name[-1] != ndn::name::Component::fromSegment(index))
      throw std::runtime_error("repo-original-segment-index-mismatch");
    const auto& finalBlock = data.getFinalBlock();
    if ((index == 0 || finalBlock) &&
        (!finalBlock || !finalBlock->isSegment() || finalBlock->toSegment() != count - 1))
      throw std::runtime_error("repo-original-segment-final-block-mismatch");
    const auto bytes = data.wireEncode().size();
    if (bytes == 0 || bytes > ndn::MAX_NDN_PACKET_SIZE || bytes > budget - result.wireBytes ||
        (!offsets.empty() && (offsets.size() != count + 1 ||
                             bytes != offsets[index + 1] - offsets[index])))
      throw std::runtime_error("repo-original-segment-byte-budget");
  }

  void
  received(const ndn::Data& data)
  {
    if (finishing) return;
    try {
      current();
      const auto& block = data.wireEncode();
      result.spool->append(static_cast<std::size_t>(data.getName()[-1].toSegment()),
                           {block.data(), block.size()});
      result.wireBytes += block.size();
      ++result.packets;
      if (data.getCongestionMark() != 0) ++result.marks;
    }
    catch (const std::exception& error) {
      finish(error.what());
    }
  }

  void
  finish(const std::string& error)
  {
    if (!error.empty() && result.error.empty()) result.error = error;
    if (finishing) return;
    finishing = true;
    const auto self = shared_from_this();
    // Leave an emitting signal before stop, then drain its queued cancellations/self-release.
    boost::asio::post(face.getIoContext(), [self] {
      const auto fetcher = self->fetcher.lock();
      if (fetcher) fetcher->stop();
      boost::asio::post(self->face.getIoContext(), [self, fetcher] {
        if (self->result.error.empty()) {
          try {
            self->current();
            if (self->result.packets != self->count)
              throw std::runtime_error("repo-original-segment-count-mismatch");
          }
          catch (const std::exception& error) {
            self->result.error = error.what();
          }
        }
        self->complete(std::move(self->result));
      });
    });
  }

  std::function<void(const std::string&)>
  start(const ndn::Interest& interest, const ndn::SegmentFetcher::Options& options)
  {
    const auto self = shared_from_this();
    const std::weak_ptr<SegmentedTransfer> weak = self;
    validator = std::make_shared<ndn::security::Validator>(
      std::make_unique<PacketGeometryPolicy>([weak](const ndn::Data& data) {
        const auto state = weak.lock();
        if (!state) throw std::runtime_error("repo-original-segment-owner-closed");
        state->validate(data);
      }), std::make_unique<ndn::security::CertificateFetcherOffline>());
    const auto upstream = ndn::SegmentFetcher::start(face, interest, *validator, options);
    fetcher = upstream;
    try {
      upstream->onError.connect([self](uint32_t code, const std::string& reason) {
        self->finish("repo-original-segment-fetcher-" + std::to_string(code) + ": " + reason);
      });
      upstream->afterSegmentValidated.connect([self](const ndn::Data& data) {
        self->received(data);
      });
      upstream->afterSegmentTimedOut.connect([self] { ++self->result.timeouts; });
      upstream->afterSegmentNacked.connect([self] { ++self->result.nacks; });
      upstream->onInOrderComplete.connect([self] { self->finish({}); });
    }
    catch (...) {
      upstream->stop();
      throw;
    }
    return [weak, ownerFace = &face](const std::string& reason) {
      boost::asio::post(ownerFace->getIoContext(), [weak, reason] {
        if (const auto state = weak.lock()) state->finish(reason);
      });
    };
  }

  ndn::Face& face;
  const ndn::Name prefix;
  const std::size_t count;
  const uint64_t budget;
  std::vector<uint64_t> offsets;
  std::function<void()> current;
  std::function<void(SegmentedTransferResult)> complete;
  std::shared_ptr<FetchAdmission> admission;
  std::shared_ptr<ndn::security::Validator> validator;
  std::weak_ptr<ndn::SegmentFetcher> fetcher;
  SegmentedTransferResult result;
  bool finishing = false;
};

ndn::Name
expectedPacketName(const RepoDataReference& reference, uint64_t offset)
{
  if (reference.packetSetMetadata) {
    return ndn::Name(reference.packetSetMetadata->packetNames.at(offset));
  }
  ndn::Name name(reference.dataPrefix);
  if (reference.hasFinalSegment) {
    name.appendSegment(reference.firstSegment + offset);
  }
  return name;
}

struct FetchState : std::enable_shared_from_this<FetchState>
{
  FetchState(ndn::Face& faceArg, const RepoDataReference& referenceArg,
             std::size_t packetCountArg, std::size_t windowSizeArg,
             std::chrono::milliseconds interestLifetimeArg,
             std::chrono::steady_clock::time_point deadlineArg,
             std::shared_ptr<FetchAdmission> admissionArg,
             const std::vector<uint32_t>& plannedWireLengths, bool materializeWires,
             std::shared_ptr<void> spoolLease)
    : face(faceArg)
    , strand(boost::asio::make_strand(faceArg.getIoContext()))
    , reference(referenceArg)
    , forwardingHint(referenceArg.forwardingHint)
    , packetCount(packetCountArg)
    , authenticatedSource(!plannedWireLengths.empty())
    , windowCapacity(windowSizeArg == 0 ? packetCountArg : std::min(packetCountArg, windowSizeArg))
    , congestion(windowCapacity, ndn::time::milliseconds(
        std::min(interestLifetimeArg, std::chrono::milliseconds(1000)).count()),
        INITIAL_SLOW_START_THRESHOLD)
    , interestLifetime(interestLifetimeArg)
    , deadline(deadlineArg)
    , admission(std::move(admissionArg))
    , spool(std::make_shared<FaceDataReferencePacketSpool>(
        packetCountArg, referenceArg.expectedSize, plannedWireLengths, materializeWires,
        std::move(spoolLease)))
  {}

  ~FetchState()
  {
    if (standardCancel) {
      try { standardCancel("repo-original-packet-fetch-cancelled"); }
      catch (...) {}
    }
    if (!measureWindow || !firstSent)
      return;
    try {
      const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        finishedAt.value_or(lastObservation) - *firstSent).count();
      if (standardTransport) {
        ndn_service_framework::logControlTiming("repo-fetch", "window",
          ndn::Name(reference.dataPrefix), {
            {"transport", "segment-fetcher"},
            {"status", done && error.empty() ? "complete" : "failed"},
            {"packets", std::to_string(packetCount)},
            {"received", std::to_string(received)},
            {"wire_bytes", std::to_string(receivedWireBytes)},
            {"elapsed_ns", std::to_string(elapsed)},
            {"timeouts", std::to_string(timeoutRetries)},
            {"nacks", std::to_string(nackRetries)},
            {"marks", std::to_string(standardMarks)},
            {"window_metrics", "upstream-private"}});
        return;
      }
      ndn_service_framework::logControlTiming("repo-fetch", "window",
        ndn::Name(reference.dataPrefix), {
          {"status", done && error.empty() ? "complete" : "failed"},
          {"packets", std::to_string(packetCount)},
          {"received", std::to_string(received)},
          {"failed_packet_index", failedPacketIndex ? std::to_string(*failedPacketIndex) : "-1"},
          {"failed_attempt", std::to_string(failedAttempt)},
          {"failed_lifetime_ms", std::to_string(failedLifetime.count())},
          {"wire_bytes", std::to_string(receivedWireBytes)},
          {"elapsed_ns", std::to_string(elapsed)},
          {"initial_cwnd", std::to_string(std::min(
            ndn_service_framework::detail::ExactDataCongestionWindow::INITIAL_WINDOW,
            windowCapacity))},
          {"capacity", std::to_string(windowCapacity)},
          {"shared_capacity", std::to_string(sourceWindow ? sourceWindow->capacity() : 0)},
          {"shared_peak", std::to_string(sourceWindow ? sourceWindow->peak() : 0)},
          {"peak_cwnd", std::to_string(congestion.peakWindow())},
          {"final_cwnd", std::to_string(congestion.size())},
          {"peak_inflight", std::to_string(peakInFlight)},
          {"mean_inflight", std::to_string(elapsed > 0 ? inFlightNs / elapsed : 0)},
          {"window_full_ns", std::to_string(windowFullNs)},
          {"to_32_ns", std::to_string(windowReachedNs[0])},
          {"to_64_ns", std::to_string(windowReachedNs[1])},
          {"to_128_ns", std::to_string(windowReachedNs[2])},
          {"to_256_ns", std::to_string(windowReachedNs[3])},
          {"rtt_samples", std::to_string(congestion.rttSamples())},
          {"rtt_mean_ns", std::to_string(congestion.rttSamples() > 0
            ? rttTotalNs / congestion.rttSamples() : 0)},
          {"rtt_min_ns", std::to_string(rttMinNs)},
          {"rtt_max_ns", std::to_string(rttMaxNs)},
          {"rto_ns", std::to_string(congestion.rto().count())},
          {"losses", std::to_string(congestion.losses())},
          {"timeouts", std::to_string(timeoutRetries)},
          {"timeout_slot_ns", std::to_string(timeoutSlotNs)},
          {"timeout_lifetime_max_ms", std::to_string(maxTimedOutLifetime.count())},
          {"refill_yields", std::to_string(refillYields)},
          {"cwnd_deficit_slot_ns", std::to_string(cwndDeficitSlotNs)},
          {"cwnd_idle_slot_ns", std::to_string(cwndIdleSlotNs)},
          {"sendable_idle_slot_ns", std::to_string(sendableIdleSlotNs)},
          {"drain_idle_slot_ns", std::to_string(drainIdleSlotNs)},
          {"source_tail_ns", std::to_string(lastFirstSend && finishedAt
            ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                *finishedAt - *lastFirstSend).count() : 0)},
          {"nacks", std::to_string(nackRetries)},
          {"marks", std::to_string(congestion.marks())},
          {"decreases", std::to_string(congestion.decreases())}});
    }
    catch (...) {
      // Observation cannot change transfer results or callback cleanup.
    }
  }

  // Called under mutex after each occupancy/window change. Keep only aggregates;
  // samples include Face scheduling, not just propagation on the network.
  void
  observeWindow()
  {
    if (!measureWindow)
      return;
    const auto now = std::chrono::steady_clock::now();
    if (!firstSent) {
      firstSent = now;
    }
    else {
      const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now - lastObservation).count();
      inFlightNs += static_cast<long double>(observedInFlight) * elapsed;
      if (observedInFlight >= observedWindow)
        windowFullNs += elapsed;
      if (observedHasUnsent) {
        cwndDeficitSlotNs += (windowCapacity - observedWindow) * elapsed;
      }
      if (observedHasWork) {
        cwndIdleSlotNs += (windowCapacity - std::max(observedInFlight, observedWindow)) * elapsed;
        sendableIdleSlotNs += (observedWindow - std::min(observedWindow, observedInFlight)) *
                              elapsed;
      }
      else {
        drainIdleSlotNs += (windowCapacity - observedInFlight) * elapsed;
      }
    }
    lastObservation = now;
    observedInFlight = inFlight;
    observedWindow = congestion.size();
    observedHasUnsent = nextPacket < packetCount;
    observedHasWork = observedHasUnsent || !retryQueue.empty();
    peakInFlight = std::max(peakInFlight, inFlight);
    for (std::size_t i = 0; i < windowReachedNs.size(); ++i) {
      if (windowReachedNs[i] < 0 && congestion.size() >= (32U << i)) {
        windowReachedNs[i] = std::chrono::duration_cast<std::chrono::nanoseconds>(
          now - *firstSent).count();
      }
    }
  }

  void
  prepareSegmentedCandidate()
  {
    if (packetCount < 2 || packetCount > MAX_NAMED_PACKET_COUNT ||
        reference.expectedSize > MAX_NAMED_PACKET_WIRE_BYTES)
      return;
    const auto first = packetName(0);
    if (first.empty() || first[-1] != ndn::name::Component::fromSegment(0)) return;
    const auto prefix = first.getPrefix(-1);
    if (prefix.empty()) return;
    for (std::size_t index = 1; index < packetCount; ++index) {
      if (packetName(index) != ndn::Name(prefix).appendSegment(index)) return;
    }
    standardPrefix = prefix;
    bootstrapPending = true;
  }

  void
  startStandard(const ndn::Data& firstPacket)
  {
    try {
      const auto transfer = std::make_shared<SegmentedTransfer>(
        face, *standardPrefix, packetCount, reference.expectedSize);
      transfer->admission = admission;
      if (reference.packetSetMetadata)
        transfer->offsets = reference.packetSetMetadata->packetOffsets;
      const std::weak_ptr<FetchState> weak = shared_from_this();
      transfer->current = [weak] {
        const auto owner = weak.lock();
        if (!owner) throw std::runtime_error("repo-original-packet-fetch-cancelled");
        if (owner->requireCurrent) owner->requireCurrent();
        std::lock_guard<std::mutex> lock(owner->mutex);
        if (owner->done || owner->standardCancelling ||
            std::chrono::steady_clock::now() >= owner->deadline)
          throw std::runtime_error("repo-original-packet-fetch-cancelled");
      };
      transfer->complete = [weak](SegmentedTransferResult result) {
        const auto owner = weak.lock();
        if (!owner) return;
        std::lock_guard<std::mutex> lock(owner->mutex);
        if (owner->done) return;
        if (!owner->error.empty()) result.error = owner->error;
        if (result.error.empty() && owner->exactSize &&
            result.wireBytes != owner->reference.expectedSize)
          result.error = "repo-original-packet-size-mismatch";
        owner->spool = result.error.empty() ? std::move(result.spool) : nullptr;
        owner->received = result.packets;
        owner->receivedWireBytes = result.wireBytes;
        owner->timeoutRetries += result.timeouts;
        owner->nackRetries += result.nacks;
        owner->standardMarks += result.marks;
        owner->error = std::move(result.error);
        owner->standardCancel = {};
        owner->finishedAt = std::chrono::steady_clock::now();
        owner->done = true;
        owner->condition.notify_all();
      };
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
      if (remaining <= std::chrono::milliseconds::zero())
        throw std::runtime_error("repo-original-packet-fetch-deadline");
      ndn::SegmentFetcher::Options options;
      options.probeLatestVersion = false;
      options.inOrder = true;
      options.flowControlWindow = std::min(windowCapacity, options.flowControlWindow);
      options.initSsthresh = std::min(windowCapacity, INITIAL_SLOW_START_THRESHOLD);
      options.interestLifetime = ndn::time::milliseconds(std::min({
        interestLifetime, remaining, std::chrono::milliseconds(1000)}).count());
      // The library schedules retries independently of the Face lifetime. Do
      // not leave an expired network Interest waiting for a longer local RTO.
      options.rttOptions.maxRto = std::min(options.rttOptions.maxRto,
        ndn::time::duration_cast<ndn::time::nanoseconds>(options.interestLifetime));
      options.rttOptions.initialRto = std::min(options.rttOptions.initialRto,
        options.rttOptions.maxRto);
      options.rttOptions.minRto = std::min(options.rttOptions.minRto,
        options.rttOptions.maxRto);
      options.maxTimeout = std::min(options.maxTimeout,
        ndn::time::milliseconds(remaining.count()));
      // SegmentFetcher sets CanBePrefix on its probe. Keep that probe exact
      // with the digest of the Data already received by the named fetch.
      ndn::Interest interest(firstPacket.getFullName());
      interest.setMustBeFresh(false);
      if (!reference.forwardingHint.empty())
        interest.setForwardingHint({forwardingHint});
      auto cancel = transfer->start(interest, options);
      std::lock_guard<std::mutex> lock(mutex);
      standardCancel = std::move(cancel);
    }
    catch (const std::exception& error) {
      fail(error.what());
    }
  }

  void
  launchWindow()
  {
    if (refillDeferred || standardTransport || !checkCurrent())
      return;
    // Let the Face process pending work between source Interest bursts.
    constexpr std::size_t SOURCE_REFILL_BURST = 4;
    std::size_t expressed = 0;
    while (true) {
      std::size_t index = 0;
      unsigned attempt = 1;
      std::chrono::milliseconds minimumRto{0};
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (done || standardTransport) {
          return;
        }
        if (retryQueue.empty() && nextPacket == packetCount) {
          if (inFlight == 0 && received == packetCount) {
            if (std::chrono::steady_clock::now() >= deadline) {
              failLocked("repo-original-packet-fetch-deadline");
            }
            else if (exactSize && receivedWireBytes != reference.expectedSize) {
              failLocked("repo-original-packet-size-mismatch");
            }
            else {
              observeWindow();
              finishedAt = lastObservation;
              done = true;
              condition.notify_all();
            }
          }
          return;
        }
        if (inFlight >= congestion.size()) {
          if (waitingForCredit) sourceWindow->release(0, this);
          waitingForCredit = false;
          return;
        }
        if (bootstrapPending && retryQueue.empty() && nextPacket >= std::min(
              windowCapacity, ndn_service_framework::detail::ExactDataCongestionWindow::INITIAL_WINDOW))
          return;
        // Shared credits already bound the initial flight. Yield on subsequent refills
        // so early replies cannot prevent a ready group from filling that first window.
        const bool initialSharedFlight = sourceWindow &&
          nextPacket < ndn_service_framework::detail::ExactDataCongestionWindow::INITIAL_WINDOW;
        if (authenticatedSource && !initialSharedFlight && expressed >= SOURCE_REFILL_BURST) {
          const auto weak = weak_from_this();
          const auto executor = strand;
          try {
            boost::asio::post(face.getIoContext(), [weak, executor] {
              if (auto state = weak.lock()) {
                try {
                  boost::asio::post(executor, [state] {
                    state->refillDeferred = false;
                    state->launchWindow();
                  });
                }
                catch (const std::exception&) {
                  state->fail("repo-original-packet-refill-failed");
                }
              }
            });
          }
          catch (const std::exception&) {
            failLocked("repo-original-packet-refill-failed");
            return;
          }
          refillDeferred = true;
          if (measureWindow) ++refillYields;
          return;
        }
        if (sourceWindow) {
          waitingForCredit = !sourceWindow->tryAcquire(this, wakeForCredit);
          if (waitingForCredit) return;
        }
        if (!retryQueue.empty()) {
          index = retryQueue.front().index;
          attempt = retryQueue.front().attempt;
          minimumRto = retryQueue.front().minimumRto;
          retryQueue.pop_front();
        }
        else {
          index = nextPacket++;
        }
        congestion.noteSent(index);
        ++inFlight;
        observeWindow();
      }

      expressPacket(index, attempt, minimumRto);
      ++expressed;
    }
  }

  void
  expressPacket(std::size_t index, unsigned attempt, std::chrono::milliseconds minimumRto)
  {
    if (standardTransport || !checkCurrent())
      return;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now());
    if (remaining <= std::chrono::milliseconds::zero()) {
      fail("repo-original-packet-fetch-deadline");
      return;
    }
    ndn::Name name;
    try {
      name = packetName(index);
    }
    catch (const std::exception& error) {
      fail(error.what());
      return;
    }
    ndn::Interest interest(std::move(name));
    interest.setCanBePrefix(false);
    interest.setMustBeFresh(false);
    if (!reference.forwardingHint.empty()) {
      interest.setForwardingHint({forwardingHint});
    }

    const auto self = shared_from_this();
    try {
      std::lock_guard<std::mutex> lock(mutex);
      if (done || standardTransport) {
        return;
      }
      const auto rto = std::max({std::chrono::milliseconds(1), minimumRto,
        std::chrono::duration_cast<std::chrono::milliseconds>(congestion.rto())});
      const auto lifetime = std::min({interestLifetime, remaining, rto,
                                      std::chrono::milliseconds(1000)});
      interest.setInterestLifetime(ndn::time::milliseconds(lifetime.count()));
      auto pending = pendingInterests.emplace(
        index, PendingPacket{}).first;
      pending->second.attempt = attempt;
      pending->second.lifetime = lifetime;
      pending->second.sentAt = std::chrono::steady_clock::now();
      if (measureWindow && attempt == 1 && index == packetCount - 1) {
        lastFirstSend = pending->second.sentAt;
      }
      // expressInterest posts registration to the Face io_context. Keep the
      // state lock until its handle is installed so an early callback or a
      // sibling failure cannot remove a placeholder before registration.
      traceManifestRoot(interest.getName(), "request-express");
      if (attempt == 1) traceManifestSource(interest.getName(), "request-express");
      pending->second.handle = face.expressInterest(
        interest,
        [self, index, attempt] (const ndn::Interest& expressed, const ndn::Data& data) {
          traceManifestRoot(data.getName(), "request-face-data");
          if (attempt == 1) traceManifestSource(data.getName(), "request-face-data");
          boost::asio::post(self->strand, [self, index, attempt, name = expressed.getName(), data] {
            self->onData(index, attempt, name, data);
          });
        },
        [self, index, attempt] (const ndn::Interest&, const ndn::lp::Nack&) {
          boost::asio::post(self->strand, [self, index, attempt] {
            self->onFailure(index, attempt, "repo-original-packet-nack");
          });
        },
        [self, index, attempt] (const ndn::Interest&) {
          boost::asio::post(self->strand, [self, index, attempt] {
            self->onFailure(index, attempt, "repo-original-packet-timeout");
          });
        });
    }
    catch (const std::exception&) {
      onFailure(index, attempt, "repo-original-packet-interest-failed");
      return;
    }
  }

  void
  onData(std::size_t index, unsigned attempt, const ndn::Name& name, const ndn::Data& data)
  {
    if (standardTransport || !checkCurrent())
      return;
    traceManifestRoot(data.getName(), "request-strand-data");
    if (attempt == 1) traceManifestSource(data.getName(), "request-strand-data");
    {
      std::lock_guard<std::mutex> lock(mutex);
      const auto pending = pendingInterests.find(index);
      if (done || standardTransport || pending == pendingInterests.end() ||
          pending->second.attempt != attempt) {
        return;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        failLocked("repo-original-packet-fetch-deadline");
        return;
      }
    }
    ndn::span<const uint8_t> wire;
    try {
      // The expressed Interest is exact. Its implicit digest only participates
      // when the Interest adds one component to the ordinary Data name.
      const auto& dataName = data.getName();
      const bool matchFullName = admit && name.size() == dataName.size() + 1 &&
                                 name[-1].isImplicitSha256Digest();
      if (name != (matchFullName ? data.getFullName() : dataName)) {
        onFailure(index, attempt, "repo-original-packet-name-mismatch");
        return;
      }
      const auto& block = data.wireEncode();
      if (block.size() == 0 || block.size() > ndn::MAX_NDN_PACKET_SIZE) {
        onFailure(index, attempt, "repo-original-packet-wire-size-invalid");
        return;
      }
      if (admit) {
        try {
          admit(index, data);
        }
        catch (const std::exception&) {
          fail("repo-original-packet-proof-rejected");
          return;
        }
      }
      wire = {block.data(), block.size()};
    }
    catch (const std::exception&) {
      onFailure(index, attempt, "repo-original-packet-wire-encoding-failed");
      return;
    }

    bool promote = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (done || standardTransport) {
        return;
      }
      const auto pending = pendingInterests.find(index);
      if (pending == pendingInterests.end() || pending->second.attempt != attempt) {
        return;
      }
      if (index == 0 && bootstrapPending) {
        bootstrapPending = false;
        const auto& finalBlock = data.getFinalBlock();
        try {
          promote = finalBlock && finalBlock->isSegment() &&
                    finalBlock->toSegment() == packetCount - 1;
        }
        catch (const ndn::tlv::Error&) {
          // Opaque packet sets do not require interpreting segmentation metadata.
        }
        if (promote) {
          standardTransport = true;
          for (auto& [packet, entry] : pendingInterests) {
            (void)packet;
            entry.handle.cancel();
          }
          pendingInterests.clear();
          retryQueue.clear();
          inFlight = 0;
          received = 0;
          receivedWireBytes = 0;
          spool.reset();
        }
      }
      if (!promote) {
        const auto sample = attempt == 1
          ? std::make_optional(std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - pending->second.sentAt))
          : std::nullopt;
        congestion.acknowledge(index, data.getCongestionMark(), sample, inFlight);
        if (measureWindow && sample && sample->count() > 0) {
          const auto ns = static_cast<uint64_t>(sample->count());
          rttTotalNs += ns;
          rttMinNs = rttMinNs == 0 ? ns : std::min(rttMinNs, ns);
          rttMaxNs = std::max(rttMaxNs, ns);
        }
        pendingInterests.erase(pending);
        if (inFlight > 0) {
          --inFlight;
        }
        if (sourceWindow) sourceWindow->release(1);
        observeWindow();
        if (wire.size() > reference.expectedSize - receivedWireBytes) {
          failLocked("repo-original-packet-size-exceeds-reference");
          return;
        }
        try {
          spool->append(index, wire);
          if (attempt == 1) traceManifestSource(data.getName(), "request-spooled");
        }
        catch (const std::exception&) {
          failLocked("repo-original-packet-spool-write-failed");
          return;
        }
        receivedWireBytes += wire.size();
        ++received;
      }
    }
    if (promote) startStandard(data);
    else launchWindow();
  }

  void
  onFailure(std::size_t index, unsigned attempt, const std::string& message)
  {
    if (standardTransport || !checkCurrent())
      return;
    {
      std::lock_guard<std::mutex> lock(mutex);
      const auto pending = pendingInterests.find(index);
      if (done || standardTransport || pending == pendingInterests.end() ||
          pending->second.attempt != attempt)
        return;
      // Only source slots backed by a validated index get one more timeout
      // recovery. The express path still caps every retry by the same deadline.
      const bool timedOut = message == "repo-original-packet-timeout";
      const unsigned maxAttempts = authenticatedSource && timedOut ? 4 : 3;
      if (attempt >= maxAttempts || std::chrono::steady_clock::now() >= deadline ||
          (message != "repo-original-packet-timeout" && message != "repo-original-packet-nack")) {
        if (measureWindow) {
          failedPacketIndex = index;
          failedAttempt = attempt;
          failedLifetime = pending->second.lifetime;
        }
        failLocked(message);
        return;
      }
      pending->second.handle.cancel();
      if (timedOut) {
        ++timeoutRetries;
        if (measureWindow) {
          const auto age = std::chrono::steady_clock::now() - pending->second.sentAt;
          timeoutSlotNs += std::chrono::duration_cast<std::chrono::nanoseconds>(age).count();
          maxTimedOutLifetime = std::max(maxTimedOutLifetime, pending->second.lifetime);
        }
      }
      else {
        ++nackRetries;
      }
      congestion.loss();
      // Fresh ACKs for other packets may lower the shared estimate. Preserve
      // this packet's recovery backoff under the original lifetime/deadline caps.
      const auto minimumRto = std::min(pending->second.lifetime * 2,
                                       std::chrono::milliseconds(1000));
      pendingInterests.erase(pending);
      if (inFlight > 0)
        --inFlight;
      if (sourceWindow) sourceWindow->release(1);
      retryQueue.push_back({index, attempt + 1, minimumRto});
      observeWindow();
    }
    // Like SegmentFetcher, retries take priority but share the reduced window.
    // Queued retries retain their immutable slot and bounded attempt number.
    launchWindow();
  }

  void
  fail(const std::string& message)
  {
    std::lock_guard<std::mutex> lock(mutex);
    failLocked(message);
  }

  void
  failLocked(const std::string& message)
  {
    if (done) {
      return;
    }
    if (standardTransport && standardCancel) {
      if (!standardCancelling) {
        standardCancelling = true;
        error = message;
        standardCancel(message);
      }
      return;
    }
    observeWindow();
    finishedAt = lastObservation;
    done = true;
    error = message;
    for (auto& [index, pending] : pendingInterests) {
      (void)index;
      pending.handle.cancel();
    }
    pendingInterests.clear();
    if (sourceWindow) sourceWindow->release(std::exchange(inFlight, 0), this);
    retryQueue.clear();
    spool.reset();
    condition.notify_all();
  }

  bool
  checkCurrent()
  {
    try {
      if (requireCurrent)
        requireCurrent();
      return true;
    }
    catch (...) {
      fail(std::chrono::steady_clock::now() >= deadline
        ? "repo-original-packet-fetch-deadline"
        : "repo-original-packet-fetch-cancelled");
      return false;
    }
  }

  ndn::Name
  packetName(std::size_t index) const
  {
    return nameAt ? nameAt(index) : expectedPacketName(reference, index);
  }

  // Set once before posting launchWindow; the historic reference path retains exact-size checks.
  bool exactSize = true;
  std::function<ndn::Name(std::size_t)> nameAt;
  std::function<void()> requireCurrent;
  FaceDataReferenceFetcher::PacketAdmission admit;
  std::shared_ptr<ManifestSourceWindow> sourceWindow;
  std::function<void()> wakeForCredit;
  bool waitingForCredit = false;
  ndn::Face& face;
  boost::asio::strand<boost::asio::io_context::executor_type> strand;
  const RepoDataReference reference;
  const ndn::Name forwardingHint;
  const std::size_t packetCount;
  const bool authenticatedSource;
  const std::size_t windowCapacity;
  ndn_service_framework::detail::ExactDataCongestionWindow congestion;
  const std::chrono::milliseconds interestLifetime;
  const std::chrono::steady_clock::time_point deadline;
  std::shared_ptr<FetchAdmission> admission;
  std::optional<ndn::Name> standardPrefix;
  std::function<void(const std::string&)> standardCancel;
  bool bootstrapPending = false;
  std::atomic<bool> standardTransport{false};
  bool standardCancelling = false;
  std::size_t standardMarks = 0;
  std::mutex mutex;
  std::condition_variable condition;
  std::shared_ptr<FaceDataReferencePacketSpool> spool;
  struct PendingPacket
  {
    ndn::PendingInterestHandle handle;
    unsigned attempt = 0;
    std::chrono::milliseconds lifetime{0};
    std::chrono::steady_clock::time_point sentAt;
  };
  std::map<std::size_t, PendingPacket> pendingInterests;
  struct RetryPacket
  {
    std::size_t index;
    unsigned attempt;
    std::chrono::milliseconds minimumRto;
  };
  std::deque<RetryPacket> retryQueue;
  std::size_t nextPacket = 0;
  std::size_t inFlight = 0;
  std::size_t received = 0;
  std::optional<std::size_t> failedPacketIndex;
  unsigned failedAttempt = 0;
  std::chrono::milliseconds failedLifetime{0};
  uint64_t receivedWireBytes = 0;
  const bool measureWindow = ndn_service_framework::controlTimingEnvEnabled();
  std::optional<std::chrono::steady_clock::time_point> firstSent;
  std::optional<std::chrono::steady_clock::time_point> finishedAt;
  std::optional<std::chrono::steady_clock::time_point> lastFirstSend;
  std::chrono::steady_clock::time_point lastObservation;
  std::array<int64_t, 4> windowReachedNs{{-1, -1, -1, -1}};
  std::size_t observedInFlight = 0;
  std::size_t observedWindow = 0;
  bool observedHasUnsent = false;
  bool observedHasWork = false;
  std::size_t peakInFlight = 0;
  long double inFlightNs = 0;
  uint64_t windowFullNs = 0;
  uint64_t timeoutSlotNs = 0;
  uint64_t cwndDeficitSlotNs = 0;
  uint64_t cwndIdleSlotNs = 0;
  uint64_t sendableIdleSlotNs = 0;
  uint64_t drainIdleSlotNs = 0;
  std::chrono::milliseconds maxTimedOutLifetime{0};
  uint64_t rttTotalNs = 0;
  uint64_t rttMinNs = 0;
  uint64_t rttMaxNs = 0;
  std::size_t timeoutRetries = 0;
  std::size_t nackRetries = 0;
  bool refillDeferred = false; // Accessed on strand.
  std::size_t refillYields = 0;
  bool done = false;
  std::string error;
};

} // namespace

FaceDataReferencePacketSpool::FaceDataReferencePacketSpool(
  std::size_t packetCount, uint64_t maxWireBytes, const std::vector<uint32_t>& plannedWireLengths,
  bool materializeWires, std::shared_ptr<void> spoolLease)
  : m_spoolLease(std::move(spoolLease))
  , m_file(materializeWires ? nullptr : std::tmpfile(), &std::fclose)
  , m_packetOffsets(checkedPacketCount(packetCount, maxWireBytes), -1)
  , m_packetLengths(packetCount, 0)
  , m_packetPresent(packetCount, false)
  , m_maxWireBytes(maxWireBytes)
  , m_positioned(!plannedWireLengths.empty())
{
  if (!m_file && !materializeWires) {
    throw std::runtime_error("repo-original-packet-spool-initialization-failed");
  }
  if (m_file && std::setvbuf(m_file.get(), m_ioBuffer.data(), _IOFBF, m_ioBuffer.size()) != 0) {
    throw std::runtime_error("repo-original-packet-spool-buffer-initialization-failed");
  }
  if (materializeWires) {
    if (!m_positioned || maxWireBytes > MAX_MATERIALIZED_WIRE_BYTES)
      throw std::invalid_argument("repo-original-packet-materialization-budget-invalid");
    m_materializedWires.resize(packetCount);
  }
  if (m_positioned) {
    if (plannedWireLengths.size() != packetCount)
      throw std::invalid_argument("repo-original-packet-spool-plan-invalid");
    uint64_t offset = 0;
    for (std::size_t i = 0; i < packetCount; ++i) {
      const auto length = plannedWireLengths[i];
      if (length == 0 || length > ndn::MAX_NDN_PACKET_SIZE || length > maxWireBytes - offset)
        throw std::invalid_argument("repo-original-packet-spool-plan-invalid");
      m_packetOffsets[i] = static_cast<long>(offset);
      m_packetLengths[i] = length;
      offset += length;
    }
  }
}

uint64_t
FaceDataReferencePacketSpool::totalWireBytes() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_totalWireBytes;
}

void
FaceDataReferencePacketSpool::finalize()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_finalized) {
    return;
  }
  m_logicalOffsets.assign(m_packetLengths.size() + 1, 0);
  for (std::size_t i = 0; i < m_packetLengths.size(); ++i) {
    if (!m_packetPresent[i] ||
        m_logicalOffsets[i] > std::numeric_limits<uint64_t>::max() - m_packetLengths[i]) {
      throw std::runtime_error("repo-original-packet-spool-incomplete");
    }
    m_logicalOffsets[i + 1] = m_logicalOffsets[i] + m_packetLengths[i];
  }
  if (m_logicalOffsets.back() != m_totalWireBytes) {
    throw std::runtime_error("repo-original-packet-spool-length-mismatch");
  }
  if (m_file && std::fflush(m_file.get()) != 0) {
    throw std::runtime_error("repo-original-packet-spool-flush-failed");
  }
  m_finalized = true;
}

void
FaceDataReferencePacketSpool::append(std::size_t packetIndex,
                                    ndn::span<const uint8_t> wire)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (packetIndex >= m_packetLengths.size() || m_packetPresent[packetIndex] ||
      wire.empty() || wire.size() > ndn::MAX_NDN_PACKET_SIZE ||
      m_totalWireBytes > m_maxWireBytes ||
      wire.size() > m_maxWireBytes - m_totalWireBytes ||
      wire.size() > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error("repo-original-packet-spool-packet-invalid");
  }
  if (m_positioned) {
    if (m_packetLengths[packetIndex] != wire.size())
      throw std::runtime_error("repo-original-packet-spool-packet-invalid");
    if (!m_file) {
      m_materializedWires[packetIndex].assign(wire.begin(), wire.end());
      m_packetPresent[packetIndex] = true;
      m_totalWireBytes += wire.size();
      return;
    }
    // Position-independent writes leave stdio's sequential read offset intact.
    // Positioned spools are readable only after finalization has rejected holes.
    const auto offset = m_packetOffsets[packetIndex];
    const auto fd = ::fileno(m_file.get());
    size_t written = 0;
    while (written < wire.size()) {
      const auto count = ::pwrite(fd, wire.data() + written,
                                  wire.size() - written, offset + static_cast<long>(written));
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        throw std::runtime_error("repo-original-packet-spool-write-failed");
      written += static_cast<size_t>(count);
    }
    m_packetPresent[packetIndex] = true;
    m_totalWireBytes += wire.size();
    return;
  }
  // Sequential writes retain stdio batching. An update stream must position
  // between reading and writing, even when that read ended at physical EOF.
  if (m_readSinceAppend && std::fseek(m_file.get(), 0, SEEK_END) != 0) {
    throw std::runtime_error("repo-original-packet-spool-seek-failed");
  }
  m_nextReadOffset = -1;
  if (std::fwrite(wire.data(), 1, wire.size(), m_file.get()) != wire.size()) {
    throw std::runtime_error("repo-original-packet-spool-write-failed");
  }
  m_readSinceAppend = false;
  // Appends are at EOF, and the spool budget fits in a long file offset.
  static_assert(REPO_USER_STORAGE_OBJECT_MAX_BYTES <= std::numeric_limits<long>::max());
  m_packetOffsets[packetIndex] = static_cast<long>(m_totalWireBytes);
  m_packetLengths[packetIndex] = static_cast<uint32_t>(wire.size());
  m_packetPresent[packetIndex] = true;
  m_totalWireBytes += wire.size();
}

std::vector<uint8_t>
FaceDataReferencePacketSpool::readPacket(std::size_t packetIndex) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (packetIndex >= m_packetLengths.size() || !m_packetPresent[packetIndex] ||
      (m_positioned && !m_finalized)) {
    throw std::out_of_range("repo-original-packet-spool-packet-unavailable");
  }
  const auto length = m_packetLengths[packetIndex];
  if (!m_file) {
    const auto& wire = m_materializedWires[packetIndex];
    if (wire.size() != length)
      throw std::out_of_range("repo-original-packet-spool-packet-unavailable");
    return wire;
  }
  std::vector<uint8_t> wire(length);
  readAt(m_packetOffsets[packetIndex], wire.data(), wire.size());
  return wire;
}

std::vector<uint8_t>
FaceDataReferencePacketSpool::takePacket(std::size_t packetIndex)
{
  if (m_file)
    return readPacket(packetIndex);
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!m_finalized || packetIndex >= m_materializedWires.size() ||
      m_materializedWires[packetIndex].empty())
    throw std::out_of_range("repo-original-packet-spool-packet-unavailable");
  return std::exchange(m_materializedWires[packetIndex], {});
}

void
FaceDataReferencePacketSpool::readAt(long offset, uint8_t* output, std::size_t length) const
{
  // Preserve the stdio read buffer across adjacent packets. A seek is still
  // required after appending or when logical order jumps in the spool file.
  const auto previousOffset = std::exchange(m_nextReadOffset, -1L);
  m_readSinceAppend = true;
  if ((previousOffset != offset && std::fseek(m_file.get(), offset, SEEK_SET) != 0) ||
      std::fread(output, 1, length, m_file.get()) != length) {
    throw std::runtime_error("repo-original-packet-spool-read-failed");
  }
  m_nextReadOffset = offset + static_cast<long>(length);
}

std::vector<uint8_t>
FaceDataReferencePacketSpool::readRange(uint64_t offset, std::size_t length) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!m_finalized || offset > m_totalWireBytes ||
      length > m_totalWireBytes - offset) {
    throw std::out_of_range("repo-original-packet-spool-range-invalid");
  }
  std::vector<uint8_t> result(length);
  if (length == 0) {
    return result;
  }

  auto packet = std::upper_bound(m_logicalOffsets.begin(),
                                 m_logicalOffsets.end(), offset);
  std::size_t index = static_cast<std::size_t>(
    std::distance(m_logicalOffsets.begin(), packet) - 1);
  uint64_t cursor = offset;
  std::size_t copied = 0;
  while (copied < length) {
    if (index >= m_packetLengths.size()) {
      throw std::runtime_error("repo-original-packet-spool-index-invalid");
    }
    const auto packetBegin = m_logicalOffsets[index];
    const auto withinPacket = cursor - packetBegin;
    const auto available = static_cast<uint64_t>(m_packetLengths[index]) - withinPacket;
    const auto remaining = length - copied;
    auto chunk = static_cast<std::size_t>(std::min<uint64_t>(available, remaining));
    if (!m_file) {
      const auto& wire = m_materializedWires[index++];
      if (wire.empty())
        throw std::out_of_range("repo-original-packet-spool-packet-unavailable");
      std::copy_n(wire.data() + withinPacket, chunk, result.data() + copied);
      copied += chunk;
      cursor += chunk;
      continue;
    }
    const auto physicalOffset = m_packetOffsets[index] + static_cast<long>(withinPacket);
    ++index;
    // A run is contiguous only if logical neighbors are also adjacent in the
    // receive-order file. A recovered or reordered packet can break the run.
    while (chunk < remaining && index < m_packetLengths.size() &&
           m_packetOffsets[index] == physicalOffset + static_cast<long>(chunk)) {
      chunk += std::min<std::size_t>(m_packetLengths[index], remaining - chunk);
      ++index;
    }
    readAt(physicalOffset, result.data() + copied, chunk);
    copied += chunk;
    cursor += chunk;
  }
  return result;
}

FaceDataReferenceFetcher::FaceDataReferenceFetcher(
  ndn::Face& face, std::chrono::milliseconds interestLifetime,
  std::chrono::milliseconds totalTimeout, std::size_t windowSize,
  std::shared_ptr<void> lifetime)
  : m_face(face)
  , m_interestLifetime(interestLifetime)
  , m_totalTimeout(totalTimeout)
  , m_windowSize(windowSize)
  , m_lifetime(std::move(lifetime))
{
  if (m_interestLifetime <= std::chrono::milliseconds::zero() ||
      m_totalTimeout <= std::chrono::milliseconds::zero() ||
      m_windowSize > MAX_ORIGINAL_DATA_PACKET_COUNT) {
    throw std::invalid_argument("repo-original-packet-fetch-options-invalid");
  }
}

std::shared_ptr<FaceDataReferencePacketSpool>
FaceDataReferenceFetcher::operator()(const RepoDataReference& reference,
  std::function<void()> requireCurrent) const
{
  reference.validateExactPacketSet();
  if (m_face.getIoContext().get_executor().running_in_this_thread()) {
    throw std::logic_error("repo-original-packet-fetch-on-face-thread");
  }
  if (reference.dataPrefix.empty() || reference.expectedSize == 0 ||
      reference.expectedSize > REPO_USER_STORAGE_OBJECT_MAX_BYTES) {
    throw std::invalid_argument("repo-original-packet-reference-invalid");
  }
  const ndn::Name prefix(reference.dataPrefix);
  if (prefix.empty()) {
    throw std::invalid_argument("repo-original-packet-prefix-invalid");
  }
  if (!reference.forwardingHint.empty() && ndn::Name(reference.forwardingHint).empty()) {
    throw std::invalid_argument("repo-original-packet-forwarding-hint-invalid");
  }

  uint64_t packetCount = 1;
  if (reference.packetSetMetadata) {
    packetCount = reference.packetSetMetadata->packetNames.size();
  }
  else if (reference.hasFinalSegment) {
    if (reference.finalSegment < reference.firstSegment) {
      throw std::invalid_argument("repo-original-packet-range-invalid");
    }
    const auto lastOffset = reference.finalSegment - reference.firstSegment;
    if (lastOffset == std::numeric_limits<uint64_t>::max()) {
      throw std::invalid_argument("repo-original-packet-range-overflow");
    }
    packetCount = lastOffset + 1;
  }
  if (packetCount > reference.expectedSize ||
      packetCount > MAX_ORIGINAL_DATA_PACKET_COUNT ||
      packetCount > std::numeric_limits<std::size_t>::max()) {
    throw std::length_error("repo-original-packet-count-unbounded");
  }

  return fetch(reference, static_cast<std::size_t>(packetCount), {}, true,
               std::move(requireCurrent));
}

namespace {

class OrderedPacketSpools final : public DataReferencePacketSource
{
public:
  void add(std::shared_ptr<FaceDataReferencePacketSpool> spool)
  {
    m_spools.push_back(std::move(spool));
  }

  std::size_t packetCount() const noexcept override
  {
    std::size_t count = 0;
    for (const auto& spool : m_spools) {
      count += spool->packetCount();
    }
    return count;
  }

  uint64_t totalWireBytes() const override
  {
    uint64_t size = 0;
    for (const auto& spool : m_spools) {
      size += spool->totalWireBytes();
    }
    return size;
  }

  std::vector<uint8_t> readPacket(std::size_t index) const override
  {
    for (const auto& spool : m_spools) {
      if (index < spool->packetCount()) {
        return spool->readPacket(index);
      }
      index -= spool->packetCount();
    }
    throw std::out_of_range("repo-manifest-packet-index");
  }

  std::vector<uint8_t> takePacket(std::size_t index)
  {
    for (const auto& spool : m_spools) {
      if (index < spool->packetCount())
        return spool->takePacket(index);
      index -= spool->packetCount();
    }
    throw std::out_of_range("repo-manifest-packet-index");
  }

  std::vector<uint8_t> readRange(uint64_t offset, std::size_t length) const override
  {
    const auto total = totalWireBytes();
    if (offset > total || length > total - offset) {
      throw std::out_of_range("repo-manifest-packet-range");
    }
    std::vector<uint8_t> result;
    for (const auto& spool : m_spools) {
      if (length == 0) break;
      const auto size = spool->totalWireBytes();
      if (offset >= size) {
        offset -= size;
        continue;
      }
      const auto count = std::min<uint64_t>(length, size - offset);
      auto part = spool->readRange(offset, count);
      if (result.empty() && part.size() == length) {
        return part;
      }
      result.insert(result.end(), part.begin(), part.end());
      length -= part.size();
      offset = 0;
    }
    return result;
  }

private:
  std::vector<std::shared_ptr<FaceDataReferencePacketSpool>> m_spools;
};

} // namespace

std::vector<uint8_t>
takeFetchedPacket(DataReferencePacketSource& source, std::size_t index)
{
  if (auto* manifest = dynamic_cast<OrderedPacketSpools*>(&source))
    return manifest->takePacket(index);
  return source.readPacket(index);
}

AuthenticatedManifestPackets
FaceDataReferenceFetcher::fetchManifest(const RepoDataReference& reference,
  const ndn_service_framework::SegmentManifestScope& scope,
  std::chrono::steady_clock::time_point deadline,
  const ManifestRootValidator& validateRoot, std::function<void()> requireCurrent,
  std::size_t maxPacketCount, std::shared_ptr<ManifestSourceWindow> sourceWindow,
  bool materializeWires, std::shared_ptr<void> spoolLease) const
{
  using ndn_service_framework::SegmentManifestLimits;
  using ndn_service_framework::SegmentManifestVerifier;
  if (!validateRoot || maxPacketCount == 0 || reference.expectedSize == 0 ||
      ndn::Name(reference.objectName) != scope.rootName() ||
      ndn::Name(reference.dataPrefix) != scope.objectPrefix ||
      reference.expectedSize > MAX_NAMED_PACKET_WIRE_BYTES) {
    throw std::invalid_argument("repo-manifest-fetch-contract-invalid");
  }
  reference.validateExactPacketSet();
  const auto* names = reference.packetSetMetadata
    ? &reference.packetSetMetadata->packetNames : nullptr;
  const auto matchesIndexedName = [](const std::string& wireName, const ndn::Name& expected) {
    return wireName == expected.toUri(ndn::name::UriFormat::CANONICAL) ||
           ndn::Name(wireName) == expected;
  };
  auto spools = std::make_shared<OrderedPacketSpools>();
  const ndn::Name hint(reference.forwardingHint);
  const auto rootSpool = fetchNamed({scope.rootName()},
    std::min<uint64_t>(reference.expectedSize, ndn::MAX_NDN_PACKET_SIZE),
    hint, requireCurrent, deadline, [](std::size_t, const ndn::Data&) {});
  traceManifestRoot(scope.rootName(), "validate-start");
  auto root = validateRoot(rootSpool->readPacket(0), scope, deadline);
  traceManifestRoot(scope.rootName(), "validate-finish");
  if (!root) {
    throw std::runtime_error("repo-manifest-root-validation-rejected");
  }
  auto proof = std::make_shared<SegmentManifestVerifier>(std::move(*root), scope,
    SegmentManifestLimits{SegmentManifestVerifier::MAX_SOURCE_PACKETS,
      reference.expectedSize, std::nullopt});
  const auto count = 1U + proof->pageCount() + proof->sourceCount();
  if (count > std::min(maxPacketCount, MAX_NAMED_PACKET_COUNT) ||
      (names && names->size() != count)) {
    throw std::invalid_argument("repo-manifest-packet-count-mismatch");
  }
  const auto current = [requireCurrent, proof] {
    if (requireCurrent) requireCurrent();
    if (!proof->isCurrent()) {
      throw std::runtime_error("repo-manifest-root-trust-expired");
    }
  };
  current();
  spools->add(rootSpool);
  if (proof->pageCount() != 0) {
    std::vector<ndn::Name> pages;
    for (uint32_t i = 0; i < proof->pageCount(); ++i) {
      if (names && !matchesIndexedName((*names)[1 + i], scope.pageName(i))) {
        throw std::invalid_argument("repo-manifest-index-name-mismatch");
      }
      pages.push_back(proof->pageFullName(i));
    }
    spools->add(fetchNamed(pages, reference.expectedSize - spools->totalWireBytes(),
      hint, current, deadline, [proof](std::size_t i, const ndn::Data& data) {
        proof->acceptPage(static_cast<uint32_t>(i), data);
      }));
  }
  if (names) {
    for (uint32_t i = 0; i < proof->sourceCount(); ++i) {
      // A preserved manifest names the Producer's packet, so the index must match the
      // name the root recorded; a generated manifest uses the synthesised segment name.
      const auto expected = proof->preservesOriginalPackets()
        ? proof->sourceFullName(i) : scope.sourceName(i);
      const auto candidate = ndn::Name((*names)[1 + proof->pageCount() + i]);
      const auto matched = proof->preservesOriginalPackets()
        ? candidate == expected.getPrefix(-1) || candidate == expected
        : matchesIndexedName((*names)[1 + proof->pageCount() + i], expected);
      if (!matched)
        throw std::invalid_argument("repo-manifest-source-name-mismatch");
    }
  }
  // A verified index determines unique source names. Only the active Interest
  // window needs full names, so there is no caller-supplied name list to charge.
  // Canonical /DATA, 64-bit Segment and 32-byte digest components fit within
  // 134 URI bytes even with every binary byte percent-escaped.
  constexpr std::size_t MAX_SOURCE_NAME_SUFFIX_URI_BYTES = 134;
  constexpr std::size_t MAX_NAME_URI_BYTES = 4096;
  const bool checkNameLength = scope.objectPrefix.toUri(ndn::name::UriFormat::CANONICAL).size() >
                               MAX_NAME_URI_BYTES - MAX_SOURCE_NAME_SUFFIX_URI_BYTES;
  const auto sourceNameAt = [proof, checkNameLength](std::size_t i) {
    auto name = proof->sourceFullName(static_cast<uint32_t>(i));
    if (checkNameLength && name.toUri(ndn::name::UriFormat::CANONICAL).size() > MAX_NAME_URI_BYTES) {
      throw std::invalid_argument("repo-original-named-packet-name-invalid");
    }
    return name;
  };
  RepoDataReference routing;
  // The spool routing prefix is the common prefix shared by the sources, not a full
  // source name: a preserved source carries its own name plus the wire digest.
  routing.dataPrefix = proof->preservesOriginalPackets()
    ? proof->sourceFullName(0).getPrefix(-1).toUri() : sourceNameAt(0).toUri();
  routing.forwardingHint = reference.forwardingHint;
  routing.expectedSize = reference.expectedSize - spools->totalWireBytes();
  if (routing.expectedSize < proof->sourceCount()) {
    throw std::invalid_argument("repo-original-named-packet-budget-invalid");
  }
  std::vector<uint32_t> plannedWireLengths;
  plannedWireLengths.reserve(proof->sourceCount());
  for (uint32_t i = 0; i < proof->sourceCount(); ++i)
    plannedWireLengths.push_back(proof->sourceWireSize(i));
  spools->add(fetch(routing, proof->sourceCount(), sourceNameAt, false,
    current, deadline, [proof](std::size_t i, const ndn::Data& data) {
      if (!proof->matchesSource(static_cast<uint32_t>(i), data)) {
        throw std::runtime_error("repo-manifest-source-proof-rejected");
      }
    }, std::move(sourceWindow), plannedWireLengths,
    materializeWires && reference.expectedSize <= MAX_MATERIALIZED_WIRE_BYTES,
    std::move(spoolLease)));
  current();
  if (spools->totalWireBytes() != reference.expectedSize) {
    throw std::runtime_error("repo-manifest-wire-size-mismatch");
  }
  return {std::move(spools), std::move(proof)};
}

std::shared_ptr<FaceDataReferencePacketSpool>
FaceDataReferenceFetcher::fetchNamed(const std::vector<ndn::Name>& names,
  uint64_t maxWireBytes, const ndn::Name& forwardingHint,
  std::function<void()> requireCurrent, std::chrono::steady_clock::time_point deadline,
  PacketAdmission admit) const
{
  if (names.empty() || names.size() > MAX_NAMED_PACKET_COUNT || maxWireBytes < names.size() ||
      maxWireBytes > MAX_NAMED_PACKET_WIRE_BYTES || forwardingHint.empty() ||
      forwardingHint.wireEncode().size() > 4096)
    throw std::invalid_argument("repo-original-named-packet-budget-invalid");
  std::size_t nameBytes = 0;
  std::set<ndn::Name> unique;
  for (const auto& name : names) {
    const auto text = name.toUri(ndn::name::UriFormat::CANONICAL);
    if (name.empty() || text.size() > 4096 || !unique.insert(name).second ||
        text.size() > MAX_NAMED_PACKET_NAME_BYTES - nameBytes)
      throw std::invalid_argument("repo-original-named-packet-name-invalid");
    nameBytes += text.size();
  }
  RepoDataReference routing;
  routing.dataPrefix = names.front().toUri();
  routing.forwardingHint = forwardingHint.toUri();
  routing.expectedSize = maxWireBytes;
  return fetch(routing, names.size(), [names](std::size_t i) { return names.at(i); },
               false, std::move(requireCurrent),
               deadline, std::move(admit));
}

std::shared_ptr<FaceDataReferencePacketSpool>
FaceDataReferenceFetcher::fetch(const RepoDataReference& reference, std::size_t packetCount,
  PacketName nameAt, bool exactSize, std::function<void()> requireCurrent,
  std::chrono::steady_clock::time_point deadline, PacketAdmission admit,
  std::shared_ptr<ManifestSourceWindow> sourceWindow,
  const std::vector<uint32_t>& plannedWireLengths, bool materializeWires,
  std::shared_ptr<void> spoolLease) const
{
  if (m_face.getIoContext().get_executor().running_in_this_thread())
    throw std::logic_error("repo-original-packet-fetch-on-face-thread");
  if (requireCurrent)
    requireCurrent();

  const auto now = std::chrono::steady_clock::now();
  deadline = std::min(deadline, now + m_totalTimeout);
  if (deadline <= now) {
    throw std::runtime_error("repo-original-packet-fetch-deadline");
  }
  auto admission = std::make_shared<FetchAdmission>(m_fetchActive, m_lifetime);
  auto state = std::make_shared<FetchState>(m_face, reference,
    static_cast<std::size_t>(packetCount), m_windowSize, m_interestLifetime, deadline, admission,
    plannedWireLengths, materializeWires, std::move(spoolLease));
  state->exactSize = exactSize;
  state->nameAt = std::move(nameAt);
  state->requireCurrent = std::move(requireCurrent);
  state->admit = std::move(admit);
  state->sourceWindow = std::move(sourceWindow);
  if (state->sourceWindow) {
    state->wakeForCredit = [weak = std::weak_ptr<FetchState>(state), executor = state->strand] {
      boost::asio::post(executor, [weak] {
        if (auto waiting = weak.lock()) waiting->launchWindow();
      });
    };
  }
  if (!state->admit) {
    state->prepareSegmentedCandidate();
  }
  boost::asio::post(state->strand, [state] { state->launchWindow(); });

  std::unique_lock<std::mutex> lock(state->mutex);
  while (!state->done) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      lock.unlock();
      boost::asio::post(state->strand, [state] {
        state->fail("repo-original-packet-fetch-deadline");
      });
      throw std::runtime_error("repo-original-packet-fetch-deadline");
    }
    const auto wakeAt = std::min(deadline, now + std::chrono::milliseconds(25));
    if (state->condition.wait_until(lock, wakeAt, [&] { return state->done; }))
      break;

    // Runtime close/cancellation must wake a quiet Face wait without waiting for
    // the network deadline. Keep the admission lease in FetchState until the
    // posted cancellation drains the outstanding Face callbacks.
    lock.unlock();
    bool current = true;
    try {
      if (state->requireCurrent)
        state->requireCurrent();
    }
    catch (...) {
      current = false;
    }
    if (!current) {
      const auto error = std::chrono::steady_clock::now() >= deadline
        ? "repo-original-packet-fetch-deadline" : "repo-original-packet-fetch-cancelled";
      boost::asio::post(state->strand, [state, error] { state->fail(error); });
      throw std::runtime_error(error);
    }
    lock.lock();
  }
  if (!state->error.empty()) {
    const auto error = state->error;
    state->spool.reset();
    lock.unlock();
    throw std::runtime_error(error);
  }
  auto spool = std::move(state->spool);
  lock.unlock();
  spool->finalize();
  if (state->requireCurrent)
    state->requireCurrent();
  if (std::chrono::steady_clock::now() >= deadline) {
    throw std::runtime_error("repo-original-packet-fetch-deadline");
  }
  // Named reads can retain an Actor owner in the lease. Keep it until any queued callbacks drain.
  if (state->exactSize || state->admit)
    state->admission.reset();
  return spool;
}

} // namespace ndnsf_distributed_repo::detail
