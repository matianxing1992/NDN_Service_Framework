// Spec273 T40a: portable quantized-kernel ABI table and coverage audit.
//
// The ABI is a portable contract: one record per kernel family, custom ONNX
// domain op types, no fallback policy other than "none", and a coverage check
// that lists observed op types without a declared kernel instead of assuming
// they are covered.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernel-admission.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernel-coverage.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernels.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <boost/test/unit_test.hpp>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>

using namespace ndnsf::di;
using namespace ndnsf::di::deepseek;

namespace {

std::string
digest(char filler)
{
  return "sha256:" + std::string(64, filler);
}


DeepSeekV41KernelAbi
makeAbi(DeepSeekV41KernelKind kind, const std::string& idSuffix = "")
{
  DeepSeekV41KernelAbi value;
  value.kind = kind;
  value.kernelId = std::string("deepseek.") + toString(kind) + ".v1" + idSuffix;
  value.opType = std::string("ndnsf.deepseek::") + toString(kind);
  value.version = 1;
  value.weightQuant = "fp8-e4m3x32-ue8m0";
  value.actQuant = "bf16";
  value.blockScale = "ue8m0";
  value.layout = "row-major/tile-128";
  value.sourceRevision = "1bae0e10";
  return value;
}

std::vector<DeepSeekV41KernelAbi>
table()
{
  return {makeAbi(DeepSeekV41KernelKind::FP8_GEMM), makeAbi(DeepSeekV41KernelKind::FP4_GEMM),
          makeAbi(DeepSeekV41KernelKind::MOE_EXPERTS), makeAbi(DeepSeekV41KernelKind::MOE_ROUTING),
          makeAbi(DeepSeekV41KernelKind::SINKHORN), makeAbi(DeepSeekV41KernelKind::SWA_SINK),
          makeAbi(DeepSeekV41KernelKind::ENGRAM_GATHER), makeAbi(DeepSeekV41KernelKind::ACT_QUANT)};
}

void
expectTableFailure(const std::vector<DeepSeekV41KernelAbi>& value, const std::string& message)
{
  try {
    nativeValidateKernelAbiTable(value);
    BOOST_FAIL("expected ABI table rejection");
  }
  catch (const std::exception& error) {
    BOOST_CHECK_MESSAGE(std::string(error.what()).find(message) != std::string::npos,
                        "expected '" << message << "' in: " << error.what());
  }
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273KernelAbi)

BOOST_AUTO_TEST_CASE(CompleteTableRoundTrips)
{
  const auto abis = table();
  nativeValidateKernelAbiTable(abis);
  for (const auto& entry : abis) {
    const auto wire = nativeKernelAbiJson(entry);
    const auto decoded = nativeKernelAbiFromJson(wire);
    BOOST_CHECK_EQUAL(decoded.kernelId, entry.kernelId);
    BOOST_CHECK_EQUAL(decoded.opType, entry.opType);
    BOOST_CHECK_EQUAL(decoded.version, entry.version);
    BOOST_CHECK_EQUAL(nativeKernelAbiJson(decoded), wire);
  }
}

BOOST_AUTO_TEST_CASE(TableShapeIsStrict)
{
  auto duplicateKind = table();
  duplicateKind.push_back(makeAbi(DeepSeekV41KernelKind::FP8_GEMM, ".extra"));
  expectTableFailure(duplicateKind, "declared twice");

  auto duplicateId = table();
  duplicateId.at(1).kernelId = duplicateId.at(0).kernelId;
  expectTableFailure(duplicateId, "kernel id is declared twice");

  auto duplicateOp = table();
  duplicateOp.at(2).opType = duplicateOp.at(1).opType;
  expectTableFailure(duplicateOp, "op type is declared twice");

  auto missing = table();
  missing.pop_back();
  expectTableFailure(missing, "has no declared ABI");

  auto fallback = table();
  fallback.at(0).fallbackPolicy = "cpu";
  expectTableFailure(fallback, "fallback policy");

  auto emptyLayout = table();
  emptyLayout.at(0).layout.clear();
  expectTableFailure(emptyLayout, "layout is empty");
}

BOOST_AUTO_TEST_CASE(AbiJsonIsStrict)
{
  const auto wire = nativeKernelAbiJson(makeAbi(DeepSeekV41KernelKind::FP8_GEMM));
  BOOST_CHECK_EXCEPTION(
    nativeKernelAbiFromJson(wire.substr(0, wire.size() - 1) + ",\"unknown\":1}"),
    std::invalid_argument, [](const std::exception&) { return true; });
  auto tampered = wire;
  const auto schema = tampered.find("ndnsf-di-quant-kernel-abi-v1");
  BOOST_REQUIRE(schema != std::string::npos);
  tampered.replace(schema, std::string("ndnsf-di-quant-kernel-abi-v1").size(), "other-schema");
  BOOST_CHECK_THROW(nativeKernelAbiFromJson(tampered), std::invalid_argument);

  auto badDomain = wire;
  const auto domain = badDomain.find("ndnsf.deepseek");
  BOOST_REQUIRE(domain != std::string::npos);
  badDomain.replace(domain, std::string("ndnsf.deepseek").size(), "ndnsf.other");
  BOOST_CHECK_THROW(nativeKernelAbiFromJson(badDomain), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(CoverageListsEveryObservedOpWithoutAKernel)
{
  const auto abis = table();
  const std::map<std::string, DeepSeekV41KernelKind> mapping = {
    {"ndnsf.deepseek::fp8_gemm", DeepSeekV41KernelKind::FP8_GEMM},
    {"ndnsf.deepseek::moe_routing", DeepSeekV41KernelKind::MOE_ROUTING},
  };
  const auto covered =
    nativeKernelCoverage(abis, mapping,
                         {"ndnsf.deepseek::fp8_gemm", "ndnsf.deepseek::moe_routing"});
  BOOST_CHECK(covered.uncoveredOpTypes.empty());
  BOOST_CHECK_EQUAL(covered.coveredKinds.size(), 2u);

  // An observed op without a mapping is reported uncovered, never assumed.
  const auto missing = nativeKernelCoverage(
    abis, mapping, {"ndnsf.deepseek::fp8_gemm", "ndnsf.deepseek::unknown_kernel"});
  BOOST_REQUIRE_EQUAL(missing.uncoveredOpTypes.size(), 1u);
  BOOST_CHECK_EQUAL(missing.uncoveredOpTypes.front(), "ndnsf.deepseek::unknown_kernel");
}


BOOST_AUTO_TEST_CASE(TableJsonRoundTripsAndRejectsUnknownKinds)
{
  const auto abis = table();
  const auto wire = nativeKernelAbiTableJson(abis);
  const auto decoded = nativeParseKernelAbiTable(ndnsf::di::nativeParseJson(wire));
  BOOST_REQUIRE_EQUAL(decoded.size(), 8u);
  for (std::size_t index = 0; index < decoded.size(); ++index) {
    BOOST_CHECK_EQUAL(decoded.at(index).kernelId, abis.at(index).kernelId);
    BOOST_CHECK_EQUAL(toString(decoded.at(index).kind), toString(abis.at(index).kind));
  }
  BOOST_CHECK_EQUAL(nativeKernelAbiTableJson(decoded), wire);

  // An unknown kernel kind in the table is rejected by the strict parser.
  auto tampered = ndnsf::di::nativeParseJson(wire, 4);
  tampered["kernels"][0]["kernelKind"] = "unknown_kernel";
  BOOST_CHECK_THROW(nativeParseKernelAbiTable(tampered), std::invalid_argument);

  // A missing kernelKind is rejected as well.
  auto missingKind = ndnsf::di::nativeParseJson(wire, 4);
  missingKind["kernels"][1].erase("kernelKind");
  BOOST_CHECK_THROW(nativeParseKernelAbiTable(missingKind), std::invalid_argument);

  // A duplicate kind in the table violates one-ABI-per-family.
  auto duplicate = ndnsf::di::nativeParseJson(wire, 4);
  duplicate["kernels"][1]["kernelKind"] = "fp8_gemm";
  BOOST_CHECK_THROW(nativeParseKernelAbiTable(duplicate), std::invalid_argument);

  // Unknown table schema.
  auto wrongSchema = ndnsf::di::nativeParseJson(wire, 4);
  wrongSchema["schema"] = "other";
  BOOST_CHECK_THROW(nativeParseKernelAbiTable(wrongSchema), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(ProviderKernelAdmissionIsFailClosed)
{
  const auto abis = table();
  const std::map<std::string, DeepSeekV41KernelKind> mapping = {
    {"ndnsf.deepseek::fp8_gemm", DeepSeekV41KernelKind::FP8_GEMM},
    {"ndnsf.deepseek::moe_routing", DeepSeekV41KernelKind::MOE_ROUTING},
  };
  const std::vector<std::string> observed = {"ndnsf.deepseek::fp8_gemm",
                                             "ndnsf.deepseek::moe_routing"};
  const std::string digest = "sha256:" + std::string(64, 'a');
  DeepSeekV41ProviderKernelIdentity provider;
  provider.cudaArchs = {"sm_90"};
  provider.libraryDigest = digest;
  provider.buildId = "build-1";
  provider.cudaDriverVersion = "12.4";
  provider.deviceSm = "sm_90";
  DeepSeekV41ExpectedKernelIdentity expected;
  expected.cudaArchs = {"sm_90"};
  expected.libraryDigest = digest;

  const auto admitted = nativeAdmitProviderKernelAbi(abis, mapping, observed, provider, expected);
  BOOST_CHECK(admitted.admitted);
  BOOST_CHECK(admitted.failureCode.empty());
  BOOST_CHECK(admitted.uncoveredOpTypes.empty());

  const auto unknownOp = nativeAdmitProviderKernelAbi(
    abis, mapping, {"ndnsf.deepseek::unknown"}, provider, expected);
  BOOST_CHECK(!unknownOp.admitted);
  BOOST_CHECK_EQUAL(unknownOp.failureCode, "KERNEL_ABI_UNCOVERED_OP");
  BOOST_REQUIRE_EQUAL(unknownOp.uncoveredOpTypes.size(), 1u);

  auto wrongDigest = provider;
  wrongDigest.libraryDigest = "sha256:" + std::string(64, 'b');
  BOOST_CHECK_EQUAL(nativeAdmitProviderKernelAbi(abis, mapping, observed, wrongDigest, expected)
                      .failureCode,
                    "KERNEL_ABI_LIBRARY_DIGEST_MISMATCH");

  auto badDigest = provider;
  badDigest.libraryDigest = "sha256:short";
  BOOST_CHECK_EQUAL(nativeAdmitProviderKernelAbi(abis, mapping, observed, badDigest, expected)
                      .failureCode,
                    "KERNEL_ABI_LIBRARY_DIGEST_INVALID");

  auto noArch = provider;
  noArch.cudaArchs.clear();
  BOOST_CHECK_EQUAL(nativeAdmitProviderKernelAbi(abis, mapping, observed, noArch, expected)
                      .failureCode,
                    "KERNEL_ABI_CUDA_ARCH_MISSING");

  auto wrongArch = provider;
  wrongArch.cudaArchs = {"sm_80"};
  BOOST_CHECK_EQUAL(nativeAdmitProviderKernelAbi(abis, mapping, observed, wrongArch, expected)
                      .failureCode,
                    "KERNEL_ABI_CUDA_ARCH_INCOMPATIBLE");

  auto noBuild = provider;
  noBuild.buildId.clear();
  BOOST_CHECK_EQUAL(nativeAdmitProviderKernelAbi(abis, mapping, observed, noBuild, expected)
                      .failureCode,
                    "KERNEL_ABI_BUILD_ID_MISSING");

  auto noDriver = provider;
  noDriver.cudaDriverVersion.clear();
  BOOST_CHECK_EQUAL(nativeAdmitProviderKernelAbi(abis, mapping, observed, noDriver, expected)
                      .failureCode,
                    "KERNEL_ABI_DRIVER_VERSION_MISSING");

  BOOST_CHECK_EQUAL(nativeAdmitProviderKernelAbi(abis, mapping, {}, provider, expected)
                      .failureCode,
                    "KERNEL_ABI_EMPTY_OBSERVED_GRAPH");

  // An observed op whose declared ABI names another op type is rejected even
  // when the caller's kind mapping points at a declared kind.
  auto mismatchedAbi = abis;
  mismatchedAbi.at(0).opType = "ndnsf.deepseek::other_gemm";
  BOOST_CHECK_EQUAL(nativeAdmitProviderKernelAbi(mismatchedAbi, mapping, observed, provider,
                                                 expected).failureCode,
                    "KERNEL_ABI_OPTYPE_MISMATCH");

  // The selected device SM must be one of the expected and installed targets.
  auto noSm = provider;
  noSm.deviceSm.clear();
  BOOST_CHECK_EQUAL(nativeAdmitProviderKernelAbi(abis, mapping, observed, noSm, expected)
                      .failureCode,
                    "KERNEL_ABI_DEVICE_SM_MISSING");
  auto wrongSm = provider;
  wrongSm.deviceSm = "sm_80";
  BOOST_CHECK_EQUAL(nativeAdmitProviderKernelAbi(abis, mapping, observed, wrongSm, expected)
                      .failureCode,
                    "KERNEL_ABI_DEVICE_SM_MISMATCH");
}


BOOST_AUTO_TEST_CASE(CustomOpLibraryIsRequiredForACustomDomain)
{
  NativeModelRunnerSpec plain;
  plain.role = "role";
  ::unsetenv("NDNSF_DI_CUSTOM_OPS_LIBRARY");
  BOOST_CHECK(nativeRunnerCustomOpsLibrary(plain).empty());

  auto required = plain;
  required.requiredCustomOpDomains = {"ndnsf.deepseek"};
  BOOST_CHECK_THROW(nativeRunnerCustomOpsLibrary(required), std::invalid_argument);

  auto missing = plain;
  missing.customOpsLibraryPath = "/nonexistent/libndnsf-custom-ops.so";
  BOOST_CHECK_THROW(nativeRunnerCustomOpsLibrary(missing), std::invalid_argument);

  char templ[] = "/tmp/spec273-custom-ops-XXXXXX";
  const int descriptor = ::mkstemp(templ);
  BOOST_REQUIRE(descriptor >= 0);
  ::close(descriptor);
  auto explicitPath = plain;
  explicitPath.customOpsLibraryPath = templ;
  BOOST_CHECK_EQUAL(nativeRunnerCustomOpsLibrary(explicitPath), templ);

  auto fromEnvironment = required;
  BOOST_REQUIRE_EQUAL(::setenv("NDNSF_DI_CUSTOM_OPS_LIBRARY", templ, 1), 0);
  BOOST_CHECK_EQUAL(nativeRunnerCustomOpsLibrary(fromEnvironment), templ);
  ::unsetenv("NDNSF_DI_CUSTOM_OPS_LIBRARY");
  std::remove(templ);
}


BOOST_AUTO_TEST_CASE(KernelAbiNamesTheCustomOpDomainsToRegister)
{
  const std::vector<DeepSeekV41KernelAbi> abis = {
    makeAbi(DeepSeekV41KernelKind::FP8_GEMM),
    makeAbi(DeepSeekV41KernelKind::FP4_GEMM),
    makeAbi(DeepSeekV41KernelKind::ENGRAM_GATHER)};
  const auto domains = nativeRequiredCustomOpDomains(abis);
  BOOST_REQUIRE_EQUAL(domains.size(), 1u);
  BOOST_CHECK_EQUAL(domains.front(), "ndnsf.deepseek");
  BOOST_CHECK(nativeRequiredCustomOpDomains({}).empty());

  auto malformed = abis;
  malformed.at(0).opType = "plain_op";
  BOOST_CHECK_THROW(nativeRequiredCustomOpDomains(malformed), std::invalid_argument);
  malformed.at(0).opType = "::missing_domain";
  BOOST_CHECK_THROW(nativeRequiredCustomOpDomains(malformed), std::invalid_argument);
  malformed.at(0).opType = "domain::";
  BOOST_CHECK_THROW(nativeRequiredCustomOpDomains(malformed), std::invalid_argument);
  auto foreignTable = table();
  foreignTable.at(1).opType = "other.domain::FP4";
  BOOST_CHECK_THROW(nativeValidateKernelAbiTable(foreignTable), std::exception);

  // The C15 ABI domain is fixed: a foreign domain is not a portable record.
  auto other = abis;
  other.at(1).opType = "other.domain::FP4";
  BOOST_CHECK_THROW(nativeRequiredCustomOpDomains(other), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(KernelAbiIsAttachedToTheRunnerSpec)
{
  const std::vector<DeepSeekV41KernelAbi> abis = {
    makeAbi(DeepSeekV41KernelKind::FP8_GEMM),
    makeAbi(DeepSeekV41KernelKind::ENGRAM_GATHER)};
  NativeModelRunnerSpec spec;
  spec.role = "stage#0";
  nativeAttachKernelAbiCustomOps(spec, abis);
  BOOST_REQUIRE_EQUAL(spec.requiredCustomOpDomains.size(), 1u);
  BOOST_CHECK_EQUAL(spec.requiredCustomOpDomains.front(), "ndnsf.deepseek");
  BOOST_CHECK(spec.customOpsLibraryPath.empty());
  BOOST_CHECK_EQUAL(spec.requiredCustomOpTypes.size(), 2u);
  BOOST_CHECK_EQUAL(spec.requiredCustomOpTypes.front(),
                    std::string("ndnsf.deepseek::") + toString(DeepSeekV41KernelKind::ENGRAM_GATHER));
  BOOST_CHECK_EQUAL(spec.requiredCustomOpTypes.back(),
                    std::string("ndnsf.deepseek::") + toString(DeepSeekV41KernelKind::FP8_GEMM));

  NativeModelRunnerSpec plain;
  nativeAttachKernelAbiCustomOps(plain, {});
  BOOST_CHECK(plain.requiredCustomOpDomains.empty());

  auto malformed = abis;
  malformed.at(0).opType = "plain_op";
  NativeModelRunnerSpec broken;
  BOOST_CHECK_THROW(nativeAttachKernelAbiCustomOps(broken, malformed),
                    std::invalid_argument);
  BOOST_CHECK(broken.requiredCustomOpDomains.empty());
}


BOOST_AUTO_TEST_CASE(SelectionRoleWireCarriesTheCustomOpDomains)
{
  NativeSelectionRoleV3 role;
  role.role = "/deepseek/pipeline/stage/0";
  role.selectedRole = "/deepseek/pipeline/stage/0#0";
  role.backend = "cuda";
  role.roleKind = "HYBRID_RANK";
  role.customOpDomains = {"ndnsf.deepseek"};
  const auto wire = nativeSelectionRoleV3ToJson(role);
  BOOST_CHECK(wire.find("\"custom_op_domains\":[\"ndnsf.deepseek\"]") != std::string::npos);

  // A legacy role without custom domains keeps its exact wire (no field).
  auto legacy = role;
  legacy.customOpDomains.clear();
  const auto legacyWire = nativeSelectionRoleV3ToJson(legacy);
  BOOST_CHECK(legacyWire.find("custom_op_domains") == std::string::npos);

  auto duplicate = role;
  duplicate.customOpDomains = {"ndnsf.deepseek", "ndnsf.deepseek"};
  BOOST_CHECK_THROW(nativeSelectionRoleV3ToJson(duplicate), std::invalid_argument);
  auto empty = role;
  empty.customOpDomains = {""};
  BOOST_CHECK_THROW(nativeSelectionRoleV3ToJson(empty), std::invalid_argument);

  // Decoding enforces the complete V3 local-role contract: a prepared role
  // fragment without the assignment/projection context is rejected, and
  // malformed wire fails at parse time.
  BOOST_CHECK_THROW(nativeSelectionRoleV3FromJson(wire, role.selectedRole),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativeSelectionRoleV3FromJson("not-json", role.selectedRole),
                    std::exception);
}


BOOST_AUTO_TEST_CASE(RunnerLibraryDigestBindsTheSealedAbi)
{
  char path[] = "/tmp/spec273-custom-ops-XXXXXX";
  const int fd = ::mkstemp(path);
  BOOST_REQUIRE(fd >= 0);
  const std::vector<std::uint8_t> bytes{0x7f, 'E', 'L', 'F', 1, 2, 3, 4};
  BOOST_REQUIRE_EQUAL(::write(fd, bytes.data(), bytes.size()),
                      static_cast<ssize_t>(bytes.size()));
  ::close(fd);
  const auto expected = nativePlanningDigest(bytes.data(), bytes.size());

  NativeModelRunnerSpec spec;
  spec.customOpsLibraryPath = path;
  spec.requiredCustomOpDomains = {"ndnsf.deepseek"};
  spec.customOpsLibraryDigest = expected;
  BOOST_CHECK_EQUAL(nativeRunnerCustomOpsLibrary(spec), std::string(path));

  NativeModelRunnerSpec opOnly;
  opOnly.requiredCustomOpTypes = {"ndnsf.deepseek::FP8Gemm"};
  try {
    (void)nativeRunnerCustomOpsLibrary(opOnly);
    BOOST_FAIL("expected a required library for ABI op types");
  }
  catch (const std::invalid_argument& error) {
    BOOST_CHECK(std::string(error.what()).find("DI_RUNNER_CUSTOM_OP_LIBRARY_REQUIRED") !=
                std::string::npos);
  }

  spec.customOpsLibraryDigest = digest('0');
  try {
    (void)nativeRunnerCustomOpsLibrary(spec);
    BOOST_FAIL("expected a digest mismatch");
  }
  catch (const std::invalid_argument& error) {
    BOOST_CHECK(std::string(error.what()).find("DI_RUNNER_CUSTOM_OP_LIBRARY_DIGEST") !=
                std::string::npos);
  }
  ::unlink(path);
}


BOOST_AUTO_TEST_CASE(KernelCoverageAuditClassifiesEveryNode)
{
  NativeKernelCoverageRequest request;
  const auto completeAbi = table();
  const auto customOp = completeAbi.front().opType;
  const auto plainCustomOp = customOp.substr(customOp.rfind("::") + 2);
  request.nodeOpTypes = {"MatMul", "Softmax", plainCustomOp, "MatMul", "CustomScale"};
  request.kernelAbi = completeAbi;
  request.builtinOps = {"MatMul", "Softmax"};
  request.integerExceptions = {"CustomScale"};
  const auto coverage = nativeAuditKernelCoverage(request);
  BOOST_CHECK_EQUAL(coverage.nodeCount, 5u);
  BOOST_CHECK_EQUAL(coverage.cudaBuiltinCounts.at("MatMul"), 2u);
  BOOST_CHECK_EQUAL(coverage.customOpCounts.at(customOp), 1u);
  BOOST_CHECK_EQUAL(coverage.integerExceptionCounts.at("CustomScale"), 1u);
  BOOST_CHECK_EQUAL(coverage.exceptionNodeCount, 1u);
  BOOST_CHECK(coverage.uncoveredOps.empty());

  auto uncovered = request;
  uncovered.integerExceptions.clear();
  try {
    (void)nativeAuditKernelCoverage(uncovered);
    BOOST_FAIL("expected an uncovered node");
  }
  catch (const std::runtime_error& error) {
    const std::string message(error.what());
    BOOST_CHECK(message.find("DI_QUANT_KERNEL_UNCOVERED_NODE") != std::string::npos);
    BOOST_CHECK(message.find("CustomScale") != std::string::npos);
  }

  auto duplicate = request;
  duplicate.integerExceptions.push_back("CustomScale");
  BOOST_CHECK_THROW(nativeAuditKernelCoverage(duplicate), std::invalid_argument);

  auto empty = request;
  empty.nodeOpTypes.clear();
  BOOST_CHECK_THROW(nativeAuditKernelCoverage(empty), std::invalid_argument);

  auto badAbi = request;
  badAbi.kernelAbi.at(0).fallbackPolicy = "cpu-fallback";
  BOOST_CHECK_THROW(nativeAuditKernelCoverage(badAbi), std::exception);
}

BOOST_AUTO_TEST_SUITE_END()
