#ifndef NDNSF_DI_DETAIL_CONFLICT_ADMISSION_ORDER_HPP
#define NDNSF_DI_DETAIL_CONFLICT_ADMISSION_ORDER_HPP

#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace ndnsf::di::detail {

// The resource identifier is the canonical declaration identity. Each
// request supplies a quantity and its exclusivity requirement per resource.
using ConflictAdmissionClaim = std::tuple<std::string, std::uint64_t, bool>;
using ConflictAdmissionRequest = std::vector<ConflictAdmissionClaim>;
using ConflictAdmissionLimits = std::map<std::string, std::pair<std::uint64_t, bool>>;

/** Select whole requests in submission order. Blocked requests hold no claims. */
std::vector<std::size_t>
selectConflictAdmissions(const std::vector<ConflictAdmissionRequest>& queued,
                         const std::vector<ConflictAdmissionRequest>& granted,
                         const ConflictAdmissionLimits& limits);

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_CONFLICT_ADMISSION_ORDER_HPP
