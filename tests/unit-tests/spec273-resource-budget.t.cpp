// Spec273 T20a (C12/C13/B8): role resource schema v2 and stage summaries.
//
// Legacy seven-key profiles keep their canonical bytes and peak; the v2 profile
// additionally declares a host-module mapping and per-rank collective buffers.
// Stage summaries must use the worst rank, never an average, so a hot rank
// cannot be hidden by a cold one.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <boost/test/unit_test.hpp>

#include <map>
#include <string>
#include <vector>

using namespace ndnsf::di;

namespace {

NativeJson
legacyProfile(std::uint64_t weight = 100, std::uint64_t workspace = 10,
              std::uint64_t kv = 5, std::uint64_t activation = 5,
              std::uint64_t transient = 5, double margin = 1.1)
{
  return NativeJson{{"backends", NativeJson::array({"onnxruntime-cpu"})},
                    {"weight_bytes", weight},
                    {"workspace_bytes", workspace},
                    {"kv_bytes", kv},
                    {"activation_bytes", activation},
                    {"transient_bytes", transient},
                    {"safety_margin", margin}};
}

NativeJson
v2Profile(std::uint64_t host = 1000, std::uint64_t collective = 20)
{
  auto profile = legacyProfile();
  profile["host_module_bytes"] = host;
  profile["collective_bytes"] = collective;
  return profile;
}

const std::vector<std::string> backends = {"onnxruntime-cpu", "onnxruntime-cuda"};

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273ResourceBudget)

BOOST_AUTO_TEST_CASE(LegacyProfileKeepsItsCanonicalBytesAndPeak)
{
  const auto profile = nativeRoleResourceRequirementFromJson(legacyProfile(), "role", backends);
  BOOST_REQUIRE(profile.estimatedPeakGpuMemoryBytes());
  BOOST_CHECK_EQUAL(*profile.estimatedPeakGpuMemoryBytes(), 137u);  // trunc(125 * 1.1)
  BOOST_CHECK(!profile.hostModuleBytes.has_value());
  BOOST_CHECK(!profile.collectiveBytes.has_value());
  const auto canonical = profile.canonicalJson();
  BOOST_CHECK(canonical.find("host_module_bytes") == std::string::npos);
  BOOST_CHECK(canonical.find("collective_bytes") == std::string::npos);
  BOOST_CHECK_EQUAL(canonical,
                    nativeRoleResourceRequirementFromJson(legacyProfile(), "role", backends)
                      .canonicalJson());
}

BOOST_AUTO_TEST_CASE(V2ProfileDeclaresHostAndCollectiveBudgets)
{
  const auto profile = nativeRoleResourceRequirementFromJson(v2Profile(), "role", backends);
  BOOST_CHECK_EQUAL(*profile.estimatedHostModuleBytes(), 1000u);
  BOOST_CHECK_EQUAL(*profile.collectiveBytes, 20u);
  // Device peak includes the collective buffers: trunc((125 + 20) * 1.1) = 159.
  BOOST_CHECK_EQUAL(*profile.estimatedPeakDeviceBytesWithCollectives(), 159u);
  BOOST_CHECK_EQUAL(*profile.estimatedPeakGpuMemoryBytes(), 137u);
  const auto canonical = profile.canonicalJson();
  BOOST_CHECK(canonical.find("\"host_module_bytes\":1000") != std::string::npos);
  BOOST_CHECK(canonical.find("\"collective_bytes\":20") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(ProfileShapeIsStrict)
{
  // A partial v2 declaration is rejected instead of silently ignored.
  auto partial = legacyProfile();
  partial["host_module_bytes"] = 1000;
  BOOST_CHECK_THROW(nativeRoleResourceRequirementFromJson(partial, "role", backends),
                    std::invalid_argument);

  // Unknown key.
  auto unknown = legacyProfile();
  unknown["extra_budget"] = 1;
  BOOST_CHECK_THROW(nativeRoleResourceRequirementFromJson(unknown, "role", backends),
                    std::invalid_argument);

  // Unknown/duplicate backend.
  auto wrongBackend = legacyProfile();
  wrongBackend["backends"] = NativeJson::array({"onnxruntime-vulkan"});
  BOOST_CHECK_THROW(nativeRoleResourceRequirementFromJson(wrongBackend, "role", backends),
                    std::invalid_argument);
  auto repeated = legacyProfile();
  repeated["backends"] = NativeJson::array({"onnxruntime-cpu", "onnxruntime-cpu"});
  BOOST_CHECK_THROW(nativeRoleResourceRequirementFromJson(repeated, "role", backends),
                    std::invalid_argument);

  // Unknown byte budget and an invalid safety margin.
  auto missing = legacyProfile();
  missing.erase("kv_bytes");
  BOOST_CHECK_THROW(nativeRoleResourceRequirementFromJson(missing, "role", backends),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativeRoleResourceRequirementFromJson(legacyProfile(1, 1, 1, 1, 1, 0.5),
                                                          "role", backends),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(StageSummaryUsesTheWorstRankNotAnAverage)
{
  const auto cold = nativeRoleResourceRequirementFromJson(legacyProfile(), "role", backends);
  auto hotJson = legacyProfile(200, 10, 5, 5, 5);
  const auto hot = nativeRoleResourceRequirementFromJson(hotJson, "role", backends);
  auto hostJson = legacyProfile();
  hostJson["host_module_bytes"] = std::uint64_t{1000};
  hostJson["collective_bytes"] = std::uint64_t{0};
  const auto hostRole = nativeRoleResourceRequirementFromJson(hostJson, "role", backends);
  const std::map<std::string, NativeRoleResourceRequirement> profiles = {
    {"cold", cold}, {"hot", hot}, {"host", hostRole}};

  const std::map<std::string, std::vector<std::string>> stages = {
    {"stage0", {"cold", "hot"}},
    {"stage1", {"host"}}};
  const auto summary = nativeSummarizeStageResources(stages, profiles);
  BOOST_REQUIRE_EQUAL(summary.size(), 2u);
  BOOST_CHECK_EQUAL(summary.at(0).stage, "stage0");
  BOOST_CHECK_EQUAL(summary.at(0).ranks, 2u);
  // Worst rank (225 * 1.1 = 247.5 -> 247), not the average of 137 and 247.
  BOOST_CHECK_EQUAL(summary.at(0).worstDeviceBytes, 247u);
  BOOST_CHECK_EQUAL(summary.at(0).hostModuleBytes, 0u);
  BOOST_CHECK_EQUAL(summary.at(1).worstDeviceBytes, 137u);
  BOOST_CHECK_EQUAL(summary.at(1).hostModuleBytes, 1000u);

  const std::map<std::string, std::vector<std::string>> unknownRole = {
    {"stage0", {"missing"}}};
  BOOST_CHECK_THROW(nativeSummarizeStageResources(unknownRole, profiles), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(PositionalAggregateInitializationKeepsItsMeaning)
{
  // Existing callers initialize the seven historical members positionally.
  const NativeRoleResourceRequirement legacy{{"onnxruntime-cpu"}, 1u, 2u, 3u, 4u, 5u, 1.2};
  BOOST_CHECK_EQUAL(legacy.safetyMargin, 1.2);
  BOOST_CHECK(!legacy.hostModuleBytes.has_value());
  BOOST_CHECK(!legacy.collectiveBytes.has_value());
  BOOST_CHECK_EQUAL(*legacy.estimatedPeakGpuMemoryBytes(), 18u);  // trunc(15 * 1.2)
  BOOST_CHECK_EQUAL(legacy.canonicalJson().find("host_module_bytes"), std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()
