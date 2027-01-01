#ifndef NDNSF_DI_RANDOM_FEASIBLE_HPP
#define NDNSF_DI_RANDOM_FEASIBLE_HPP

#include "NativeCanonicalJson.hpp"
#include "NativeJointSplitPlacementCoordinator.hpp"
#include "NativePlanning.hpp"

#include <mutex>

namespace ndnsf::di {

struct NativePreparedPlanningCandidate;

/** One explicitly configured collection attempt. Subsequent turns revalidate its action. */
class NativeFeasibleSampler
{
public:
  explicit NativeFeasibleSampler(NativeJson config);

  /** Bidirectional measurement priorities known before ACK only for fixed controls. */
  std::vector<NativePlacementProbeEdgeV1>
  fixedProbePairs() const;

  struct Draw
  {
    NativeJointCandidate candidate;
    NativeJson receipt;
  };

  Draw
  choose(NativeJointSplitPlacementRequest request, bool pipelineOnly,
         const std::function<void()>& requireActive);

  /** Admit a distinct Provider per ordered role against the current ACK closure. */
  using PreparedAdmission = std::function<std::optional<std::vector<NativeJointRolePlacement>>(
    std::size_t, const std::vector<std::string>&)>;

  Draw
  choosePrepared(const std::vector<NativePreparedPlanningCandidate>& layouts,
                 std::vector<std::string> providers, const PreparedAdmission& admit,
                 const std::function<void()>& requireActive);

private:
  NativeJson m_config;
  std::mutex m_mutex;
  std::optional<Draw> m_draw;
};

} // namespace ndnsf::di
#endif // NDNSF_DI_RANDOM_FEASIBLE_HPP
