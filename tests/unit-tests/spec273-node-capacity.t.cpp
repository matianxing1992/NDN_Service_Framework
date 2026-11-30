// Spec273 T24 groundwork: node-level capacity admission.
//
// Charges the same per-rank peak the native admission uses, counts one host
// mapping per distinct Engram table and reports the first exceeded bound.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-capacity.hpp"

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <vector>

using namespace ndnsf::di;
using namespace ndnsf::di::deepseek;

namespace {

NativeRoleResourceRequirement
rank(std::uint64_t weights, std::uint64_t workspace = 1'000)
{
  NativeRoleResourceRequirement requirement;
  requirement.backends = {"onnxruntime-cuda"};
  requirement.weightBytes = weights;
  requirement.workspaceBytes = workspace;
  requirement.kvBytes = 0;
  requirement.activationBytes = 1'000;
  requirement.transientBytes = 1'000;
  requirement.safetyMargin = 1.0;
  requirement.collectiveBytes = 0;
  return requirement;
}

DeepSeekV41NodeCapacityRequest
request(const std::vector<NativeRoleResourceRequirement>& ranks,
        std::uint64_t deviceCount = 4, std::uint64_t deviceBytes = 80ULL << 30,
        std::uint64_t hostRamBytes = 512ULL << 30,
        std::uint64_t tables = 1, std::uint64_t tableBytes = 200ULL << 30)
{
  DeepSeekV41NodeCapacityRequest value;
  value.ranks = ranks;
  value.deviceCount = deviceCount;
  value.deviceBytes = deviceBytes;
  value.hostRamBytes = hostRamBytes;
  value.hostTableCount = tables;
  value.hostTableBytes = tableBytes;
  return value;
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273NodeCapacity)

BOOST_AUTO_TEST_CASE(FittingGeometryIsAdmittedWithWorstRankPeaks)
{
  const auto result = nativeEvaluateDeepSeekNodeCapacity(
    request({rank(8ULL << 30), rank(10ULL << 30), rank(6ULL << 30),
             rank(12ULL << 30)}));
  BOOST_CHECK(result.admitted);
  BOOST_CHECK(result.failureCode.empty());
  BOOST_CHECK_EQUAL(result.worstRankDeviceBytes, (12ULL << 30) + 3'000);
  BOOST_CHECK_EQUAL(result.totalDeviceBytes,
                    (8ULL + 10ULL + 6ULL + 12ULL) * (1ULL << 30) + 12'000);
  BOOST_CHECK_EQUAL(result.hostTableBytes, 200ULL << 30);  // one shared mapping
}

BOOST_AUTO_TEST_CASE(EachBoundFailsClosed)
{
  // One device per rank is required.
  auto insufficient = request({rank(1ULL), rank(1ULL)}, 1);
  BOOST_CHECK_EQUAL(nativeEvaluateDeepSeekNodeCapacity(insufficient).failureCode,
                    "CAPACITY_INSUFFICIENT_DEVICES");

  // A single rank above the device memory is rejected before the total.
  auto overRank = request({rank(200ULL << 30)}, 4, 80ULL << 30);
  BOOST_CHECK_EQUAL(nativeEvaluateDeepSeekNodeCapacity(overRank).failureCode,
                    "CAPACITY_DEVICE_RANK_OVER_BUDGET");

  // The node device total is reported for the budget record.
  const auto totals = nativeEvaluateDeepSeekNodeCapacity(
    request({rank(40ULL << 30), rank(40ULL << 30)}, 4, 80ULL << 30));
  BOOST_CHECK(totals.admitted);
  BOOST_CHECK_EQUAL(totals.totalDeviceBytes, (80ULL << 30) + 6'000);

  // Host tables count once per distinct table and must fit host RAM.
  auto twoTables = request({rank(1ULL)}, 4, 80ULL << 30, 300ULL << 30, 2);
  BOOST_CHECK_EQUAL(nativeEvaluateDeepSeekNodeCapacity(twoTables).failureCode,
                    "CAPACITY_HOST_RAM_OVER_BUDGET");
  auto tablesFit = request({rank(1ULL)}, 4, 80ULL << 30, 500ULL << 30, 2);
  const auto admitted = nativeEvaluateDeepSeekNodeCapacity(tablesFit);
  BOOST_CHECK(admitted.admitted);
  BOOST_CHECK_EQUAL(admitted.hostTableBytes, 400ULL << 30);

  // A host table count without bytes (or bytes without a count) is malformed.
  auto zeroTableBytes = request({rank(1ULL)});
  zeroTableBytes.hostTableBytes = 0;
  BOOST_CHECK_EQUAL(nativeEvaluateDeepSeekNodeCapacity(zeroTableBytes).failureCode,
                    "CAPACITY_HOST_TABLE_INVALID");
  auto tableBytesWithoutCount = request({rank(1ULL)});
  tableBytesWithoutCount.hostTableCount = 0;
  BOOST_CHECK_EQUAL(nativeEvaluateDeepSeekNodeCapacity(tableBytesWithoutCount).failureCode,
                    "CAPACITY_HOST_TABLE_INVALID");

  // An incomplete per-rank budget is a fail-closed admission, not an average.
  auto incomplete = request({NativeRoleResourceRequirement{}});
  BOOST_CHECK_EQUAL(nativeEvaluateDeepSeekNodeCapacity(incomplete).failureCode,
                    "CAPACITY_RANK_BUDGET_INCOMPLETE");

  BOOST_CHECK_THROW(nativeEvaluateDeepSeekNodeCapacity(request({})), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
