#include "NDNSF-DistributedInference/cpp/ndnsf-di/carried-state-gate.hpp"

#include <algorithm>
#include <set>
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
  if (m_hasReleased && epoch <= m_releasedEpoch)
    fail("LATE", "epoch " + std::to_string(epoch) + " was released");
  if (m_hasEpoch && epoch < m_lastEpoch)
    fail("LATE", "epoch " + std::to_string(epoch) + " is older than the committed epoch " +
         std::to_string(m_lastEpoch));
  m_hasEpoch = true;
  if (key.empty() || wireDigest.empty())
    fail("INVALID", "key or wire digest is empty");
  auto& epochState = m_epochs[epoch];
  if (epochState.committed)
    fail("EPOCH_COMMITTED", "epoch " + std::to_string(epoch) + " is already committed");
  auto& entries = epochState.entries;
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
  if (m_hasReleased && epoch <= m_releasedEpoch)
    fail("LATE", "epoch " + std::to_string(epoch) + " was released");
  if (m_hasEpoch && epoch < m_lastEpoch)
    fail("LATE", "epoch " + std::to_string(epoch) + " is older than the committed epoch " +
         std::to_string(m_lastEpoch));
  const auto epochState = m_epochs.find(epoch);
  if (epochState == m_epochs.end())
    fail("CONSUME_BEFORE_PUBLISH", "epoch " + std::to_string(epoch) + " has no publication");
  if (epochState->second.committed)
    fail("EPOCH_COMMITTED", "epoch " + std::to_string(epoch) + " is already committed");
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
NativeCarriedStateGate::expect(std::uint64_t epoch, std::vector<std::string> keys)
{
  if (m_hasReleased && epoch <= m_releasedEpoch)
    fail("LATE", "epoch " + std::to_string(epoch) + " was released");
  if (m_hasEpoch && epoch < m_lastEpoch)
    fail("LATE", "epoch " + std::to_string(epoch) + " is older than the committed epoch " +
         std::to_string(m_lastEpoch));
  std::set<std::string> unique;
  for (const auto& key : keys) {
    if (key.empty() || !unique.insert(key).second)
      fail("INVALID", "expected input key is empty or repeated");
  }
  auto& state = m_epochs[epoch];
  if (state.committed)
    fail("EPOCH_COMMITTED", "epoch " + std::to_string(epoch) + " is already committed");
  // The declared input set is frozen once written: a later (for example empty)
  // rewrite could otherwise hide a required input from commit.
  if (!state.expected.empty())
    fail("EXPECT_DUPLICATE", "epoch " + std::to_string(epoch) +
         " already declared its expected inputs");
  state.expected = std::move(keys);
  m_hasEpoch = true;
}

void
NativeCarriedStateGate::commit(std::uint64_t epoch)
{
  if (m_hasReleased && epoch <= m_releasedEpoch)
    fail("LATE", "epoch " + std::to_string(epoch) + " was released");
  if (m_hasEpoch && epoch < m_lastEpoch)
    fail("LATE", "epoch " + std::to_string(epoch) + " is older than the committed epoch " +
         std::to_string(m_lastEpoch));
  const auto epochState = m_epochs.find(epoch);
  if (epochState == m_epochs.end())
    fail("COMMIT_WITHOUT_PUBLICATION",
         "epoch " + std::to_string(epoch) + " has no publication");
  if (epochState->second.committed)
    fail("COMMIT_DUPLICATE", "epoch " + std::to_string(epoch) + " was already committed");
  for (const auto& key : epochState->second.expected) {
    const auto found = epochState->second.entries.find(key);
    if (found == epochState->second.entries.end() || !found->second.consumed)
      fail("COMMIT_REQUIRES_CONSUMED", "epoch " + std::to_string(epoch) + " input '" +
           key + "' was not consumed");
  }
  epochState->second.committed = true;
  m_lastEpoch = std::max(m_lastEpoch, epoch);
  m_hasEpoch = true;
}

void
NativeCarriedStateGate::releaseThrough(std::uint64_t epoch)
{
  if (epoch > m_lastEpoch)
    fail("RELEASE_UNCOMMITTED", "epoch " + std::to_string(epoch) +
         " is newer than the committed epoch");
  if (m_hasEpoch && epoch < m_releasedEpoch)
    fail("RELEASE_BACKWARDS", "epoch " + std::to_string(epoch) +
         " is older than the released epoch " + std::to_string(m_releasedEpoch));
  for (auto iterator = m_epochs.begin(); iterator != m_epochs.end();) {
    if (iterator->first > epoch) {
      ++iterator;
      continue;
    }
    if (!iterator->second.committed)
      fail("RELEASE_UNCOMMITTED", "epoch " + std::to_string(iterator->first) +
           " was never committed");
    iterator = m_epochs.erase(iterator);
  }
  m_releasedEpoch = epoch;
  m_hasReleased = true;
}

void
NativeCarriedStateGate::rollback(std::uint64_t epoch)
{
  const auto epochState = m_epochs.find(epoch);
  if (epochState == m_epochs.end())
    return;
  if (epochState->second.committed)
    fail("ROLLBACK_COMMITTED",
         "epoch " + std::to_string(epoch) + " was committed");
  m_epochs.erase(epochState);
}

bool
NativeCarriedStateGate::produced(std::uint64_t epoch, const std::string& key) const
{
  if (m_hasReleased && epoch <= m_releasedEpoch)
    return false;
  const auto epochState = m_epochs.find(epoch);
  return epochState != m_epochs.end() && epochState->second.entries.count(key) != 0;
}

bool
NativeCarriedStateGate::consumed(std::uint64_t epoch, const std::string& key) const
{
  if (m_hasReleased && epoch <= m_releasedEpoch)
    return false;
  const auto epochState = m_epochs.find(epoch);
  if (epochState == m_epochs.end())
    return false;
  const auto entry = epochState->second.entries.find(key);
  return entry != epochState->second.entries.end() && entry->second.consumed;
}

} // namespace ndnsf::di
