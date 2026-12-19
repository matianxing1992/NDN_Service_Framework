#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_EXPERT_PARALLEL_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_EXPERT_PARALLEL_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** Strata local frame. Sparse IDs bind layer, block start, compact row and expert.
 * Dense IDs bind layer and expert and apply to every activation row.
 */
struct ExpertBatch
{
  static constexpr std::int64_t PROMPT = 1LL << 62;
  static constexpr std::size_t MAX_ROWS = 32;
  static constexpr std::size_t MAX_TOP_K = 8;

  std::vector<std::int64_t> expertIds;
  std::vector<float> activations;
  std::size_t rowCount = 0;

  bool
  isPrompt() const
  {
    return !expertIds.empty() && (expertIds.front() & PROMPT) != 0;
  }

  std::size_t
  contributionRows() const
  {
    return expertIds.size() * (isPrompt() ? 1 : rowCount);
  }
};

struct ExpertContributions
{
  std::vector<std::int64_t> expertIds;
  std::vector<float> contributions;
  std::size_t rowCount = 0;
};

/** One immutable striped placement. Rank zero owns routing and the shared expert.
 * Provider names are the ordered, authenticated placement of the selected roles.
 * No residency observation can transfer ownership to another rank.
 */
class ExpertParallelPlan
{
public:
  ExpertParallelPlan(std::size_t layers, std::size_t experts, std::size_t topK,
                     std::size_t width, std::vector<std::string> providers);

  std::size_t degree() const noexcept { return m_providers.size(); }
  std::size_t width() const noexcept { return m_width; }
  std::size_t experts() const noexcept { return m_experts; }
  std::size_t topK() const noexcept { return m_topK; }
  std::size_t layers() const noexcept { return m_layers; }

  bool
  operator==(const ExpertParallelPlan& other) const;

  std::size_t
  owner(std::size_t expert) const;

  const std::string&
  provider(std::size_t rank) const;

  void
  validate(const ExpertBatch& batch) const;

  /** Validate the complete row-major routing decision and count this owner's slots. */
  std::size_t
  gatherRows(std::size_t rank, const std::vector<std::int64_t>& ids, std::size_t rows) const;

  void
  validateAssignment(std::size_t rank, const ExpertBatch& batch) const;

  void
  validateReturn(const ExpertBatch& batch, const ExpertContributions& result) const;

  using Receive = std::function<ExpertContributions(const ExpertBatch&)>;
  using Dispatch = std::function<Receive(std::size_t, const ExpertBatch&)>;

  /** Start every nonempty peer's exchange before receiving any contributions.
   * Each receiver is called once with the batch used to start it. Restore the
   * original route order without changing the backend's reduction order.
   */
  ExpertContributions
  dispatch(const ExpertBatch& batch, const Dispatch& start,
           const std::function<void()>& checkActive = {}) const;

private:
  std::size_t m_layers;
  std::size_t m_experts;
  std::size_t m_topK;
  std::size_t m_width;
  std::vector<std::string> m_providers;
};

} // namespace ndnsf::di::deepseek

#endif
