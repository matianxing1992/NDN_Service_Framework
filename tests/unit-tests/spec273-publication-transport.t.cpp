// Spec273: model publication transport policy.
//
// Segment manifest is the default transport; the legacy packet path is the
// explicit fallback.  The effective decision and its reason are observable and
// an invalid configuration fails closed instead of silently downgrading.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-publication-transport.hpp"

#include <boost/test/unit_test.hpp>

#include <cstdlib>
#include <stdexcept>

using namespace ndnsf::di;

namespace {

constexpr char ENV_NAME[] = "NDNSF_MODEL_PUBLICATION_TRANSPORT";

class EnvGuard
{
public:
  EnvGuard()
  {
    const char* value = std::getenv(ENV_NAME);
    if (value != nullptr) {
      m_present = true;
      m_value = value;
    }
    ::unsetenv(ENV_NAME);
  }
  ~EnvGuard()
  {
    if (m_present) ::setenv(ENV_NAME, m_value.c_str(), 1);
    else ::unsetenv(ENV_NAME);
  }
  EnvGuard(const EnvGuard&) = delete;
  EnvGuard& operator=(const EnvGuard&) = delete;

private:
  bool m_present = false;
  std::string m_value;
};

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273PublicationTransport)

BOOST_AUTO_TEST_CASE(ManifestIsTheDefaultRequestedTransport)
{
  EnvGuard guard;
  BOOST_CHECK(nativeRequestedModelPublicationTransport() ==
              NativeModelPublicationTransport::SegmentManifest);
  const auto decision = nativeResolveModelPublicationTransport(
    NativeManifestTransportReadiness::RequiresWriterManifestPreparation);
  BOOST_CHECK(decision.requested == NativeModelPublicationTransport::SegmentManifest);
  // The writer cannot prepare a manifest yet: legacy is the fallback, with the
  // reason preserved.
  BOOST_CHECK(decision.effective == NativeModelPublicationTransport::Legacy);
  BOOST_CHECK(decision.fallback);
  BOOST_CHECK(decision.readiness ==
              NativeManifestTransportReadiness::RequiresWriterManifestPreparation);
  BOOST_CHECK_EQUAL(std::string(toString(decision.readiness)),
                    "requires-writer-manifest-preparation");
}

BOOST_AUTO_TEST_CASE(ReadyWriterUsesTheManifestPath)
{
  EnvGuard guard;
  const auto decision =
    nativeResolveModelPublicationTransport(NativeManifestTransportReadiness::Ready);
  BOOST_CHECK(decision.effective == NativeModelPublicationTransport::SegmentManifest);
  BOOST_CHECK(!decision.fallback);
  BOOST_CHECK_EQUAL(std::string(toString(decision.effective)), "segment-manifest");
}

BOOST_AUTO_TEST_CASE(LegacyRequestIsExplicitAndNotAFallback)
{
  EnvGuard guard;
  ::setenv(ENV_NAME, "legacy", 1);
  BOOST_CHECK(nativeRequestedModelPublicationTransport() ==
              NativeModelPublicationTransport::Legacy);
  const auto decision =
    nativeResolveModelPublicationTransport(NativeManifestTransportReadiness::Ready);
  BOOST_CHECK(decision.effective == NativeModelPublicationTransport::Legacy);
  BOOST_CHECK(!decision.fallback);
}

BOOST_AUTO_TEST_CASE(NamingMigrationIsReportedAsTheFallbackReason)
{
  EnvGuard guard;
  ::setenv(ENV_NAME, "segment-manifest", 1);
  const auto decision = nativeResolveModelPublicationTransport(
    NativeManifestTransportReadiness::RequiresStoredModelNameMigration);
  BOOST_CHECK(decision.effective == NativeModelPublicationTransport::Legacy);
  BOOST_CHECK(decision.fallback);
  BOOST_CHECK_EQUAL(std::string(toString(decision.readiness)),
                    "requires-stored-model-name-migration");
}

BOOST_AUTO_TEST_CASE(UnknownTransportFailsClosed)
{
  EnvGuard guard;
  ::setenv(ENV_NAME, "sometimes", 1);
  BOOST_CHECK_THROW(nativeRequestedModelPublicationTransport(), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
