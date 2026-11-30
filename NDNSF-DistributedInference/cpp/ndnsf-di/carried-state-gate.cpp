#include "NDNSF-DistributedInference/cpp/ndnsf-di/carried-state-gate.hpp"

#include <algorithm>
#include <stdexcept>

namespace ndnsf::di {
namespace {

void
fail(const std::string& code, const std::string& message)
{
  throw std::runtime_error("C14_CARRIED_STATE_" + code + ": " + message);
}

} // namespace

void
NativeCarriedStateGate::publish(std::uint64_t epoch, const std::string& key,
                                const std::string& wireDigest)
{
  if (epoch < m_lastEpoch)
    fail("LATE", "epoch " + std::to_string(epoch) + " is older than the committed epoch " +
         std::to_string(m_lastEpoch));
  if (key.empty() || wireDigest.empty())
    fail("INVALID", "key or wire digest is empty");
  auto& entries = m_epochs[epoch].entries;
  const auto found = entries.find(key);
  if (found != entries.end()) {
    if (found->second.wireDigest == wireDigest)
      return;  // idempotent re-publication of the same identity/digest
    fail("CONFLICT", "epoch " + std::to_string(epoch) + " key '" + key +
         "' was published with another digest");
  }
  entries.emplace(key, Entry{wireDigest, false});
  m_lastEpoch = std::max(m_lastEpoch, epoch);
}

bool
NativeCarriedStateGate::consume(std::uint64_t epoch, const std::string& key,
                                const std::string& wireDigest)
{
  if (epoch < m_lastEpoch)
    fail("LATE", "epoch " + std::to_string(epoch) + " is older than the committed epoch " +
         std::to_string(m_lastEpoch));
  const auto epochState = m_epochs.find(epoch);
  if (epochState == m_epochs.end())
    fail("CONSUME_BEFORE_PUBLISH", "epoch " + std::to_string(epoch) + " has no publication");
  const auto entry = epochState->second.entries.find(key);
  if (entry == epochState->second.entries.end())
    fail("CONSUME_BEFORE_PUBLISH", "epoch " + std::to_string(epoch) + " key '" + key +
         "' has no publication");
  if (entry->second.wireDigest != wireDigest)
    fail("DIGEST_MISMATCH", "consumer read a digest different from the published carried tensor");
  if (entry->second.consumed)
    fail("DUPLICATE_CONSUME", "epoch " + std::to_string(epoch) + " key '" + key +
         "' was already consumed");
  entry->second.consumed = true;
  return true;
}

void
NativeCarriedStateGate::rollback(std::uint64_t epoch)
{
  const auto epochState = m_epochs.find(epoch);
  if (epochState == m_epochs.end())
    return;
  for (const auto& [key, entry] : epochState->second.entries) {
    if (entry.consumed)
      fail("ROLLBACK_COMMITTED", "epoch " + std::to_string(epoch) + " key '" + key +
           "' was already consumed");
  }
  m_epochs.erase(epochState);
}

bool
NativeCarriedStateGate::produced(std::uint64_t epoch, const std::string& key) const
{
  const auto epochState = m_epochs.find(epoch);
  return epochState != m_epochs.end() && epochState->second.entries.count(key) != 0;
}

bool
NativeCarriedStateGate::consumed(std::uint64_t epoch, const std::string& key) const
{
  const auto epochState = m_epochs.find(epoch);
  if (epochState == m_epochs.end())
    return false;
  const auto entry = epochState->second.entries.find(key);
  return entry != epochState->second.entries.end() && entry->second.consumed;
}

} // namespace ndnsf::di
