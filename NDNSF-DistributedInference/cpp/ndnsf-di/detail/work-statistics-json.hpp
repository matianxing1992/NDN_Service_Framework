#ifndef NDNSF_DI_DETAIL_WORK_STATISTICS_JSON_HPP
#define NDNSF_DI_DETAIL_WORK_STATISTICS_JSON_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

namespace ndnsf::di {
struct NativeWorkStatisticsSnapshot;

namespace detail {

NativeJson
workStatisticsJsonValue(const NativeWorkStatisticsSnapshot& statistics);

} // namespace detail
} // namespace ndnsf::di

#endif // NDNSF_DI_DETAIL_WORK_STATISTICS_JSON_HPP
