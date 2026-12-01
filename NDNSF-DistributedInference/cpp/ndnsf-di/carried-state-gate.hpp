#ifndef NDNSF_DI_CARRIED_STATE_GATE_HPP
#define NDNSF_DI_CARRIED_STATE_GATE_HPP

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ndnsf::di {

/** Epoch-scoped admission gate for one cross-segment carried tensor (C14).
 *
 * The owner publishes a carried tensor once per epoch; a consumer reads it once
 * in the same epoch.  Re-publishing the same wire digest is idempotent, a
 * conflicting digest or a consumption before publication is rejected, duplicate
 * consumption in one epoch is rejected, and an unconsumed epoch may be rolled
 * back without advancing persistent state.  A committed (consumed) epoch cannot
 * be rolled back.
 */
class NativeCarriedStateGate
{
public:
  /** Record the owner's single publication of `key` in `epoch`. */
  void publish(std::uint64_t epoch, const std::string& key, const std::string& wireDigest);
  /** Record the consumer's single read; returns true only for the first read. */
  bool consume(std::uint64_t epoch, const std::string& key, const std::string& wireDigest);
  /** Declare the carried inputs the epoch must consume before it may commit. */
  void expect(std::uint64_t epoch, std::vector<std::string> keys);
  /** Commit the epoch: only a commit may be rolled back against, and after it the
   *  epoch can neither be rolled back nor advanced again. Every declared input
   *  must be produced and consumed by this epoch first. */
  void commit(std::uint64_t epoch);
  /** Discard an uncommitted epoch even when some inputs were already consumed;
   *  a committed epoch is rejected. */
  void rollback(std::uint64_t epoch);
  /** Release committed epochs up to and including `epoch` so the gate does not
   *  grow without bound over a long request; older epochs then count as late. */
  void releaseThrough(std::uint64_t epoch);

  bool produced(std::uint64_t epoch, const std::string& key) const;
  bool consumed(std::uint64_t epoch, const std::string& key) const;
  /** Highest epoch that produced or consumed any key. */
  std::uint64_t lastEpoch() const noexcept { return m_lastEpoch; }
  /** Epochs still retained in memory (bounded by releaseThrough). */
  std::size_t retainedEpochs() const noexcept { return m_epochs.size(); }

private:
  struct Entry
  {
    std::string wireDigest;
    bool consumed = false;
  };
  struct EpochState
  {
    std::map<std::string, Entry> entries;
    bool committed = false;
    std::vector<std::string> expected;
  };
  std::map<std::uint64_t, EpochState> m_epochs;
  /** Highest epoch that was committed; older publications/consumptions are late. */
  std::uint64_t m_lastEpoch = 0;
  /** Highest epoch whose committed state was released (bounded retention). */
  std::uint64_t m_releasedEpoch = 0;
  /** True once any epoch was published/expected/committed; epoch 0 is valid. */
  bool m_hasEpoch = false;
  /** True once a committed epoch was released; epoch 0 is valid before that. */
  bool m_hasReleased = false;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_CARRIED_STATE_GATE_HPP
