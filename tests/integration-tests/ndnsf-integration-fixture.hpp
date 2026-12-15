#pragma once

#include "ndn-service-framework/ServiceProvider.hpp"
#include "ndn-service-framework/ServiceUser.hpp"

#include <nac-abe/attribute-authority.hpp>
#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/validator-null.hpp>
#include <ndn-cxx/util/dummy-client-face.hpp>
#include <ndn-cxx/util/signal.hpp>
#include <ndn-svs/security-options.hpp>
#include <ndn-svs/svspubsub.hpp>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ndn_service_framework::test {

enum class EnvironmentStatus
{
  New,
  Bootstrapping,
  Ready,
  RequestActive,
  Failed,
};

struct BootstrapProfile
{
  ndn::Name groupPrefix{ "/ndnsf/spec170" };
  ndn::Name syncPrefix{ "/ndnsf/spec170/sync" };
  ndn::Name userNode{ "/test/user/spec170/user" };
  ndn::Name providerNode{ "/test/provider/spec170/provider" };
  ndn::Name userIdentity{ "/test/user/spec170" };
  ndn::Name providerIdentity{ "/test/provider/spec170" };
  ndn::Name attributeAuthority{ "/test/aa/spec170" };
  ndn::Name serviceName{ "/ObjectDetection/YOLOv8" };
  // Additional independent service permissions; empty preserves existing tests.
  std::vector<ndn::Name> userAdditionalServices;
  std::vector<ndn::Name> providerAdditionalServices;
  // Additional explicitly authorized service names for integration cases that
  // register one production component across several Core service entries.
  std::vector<ndn::Name> additionalServices;
  // Empty selects fixed, per-run test identity anchors. Production integration
  // cases may supply an explicit trust schema.
  std::string trustSchemaPath;
  size_t providerCount = 1;
  // Give each additional Provider Face its own event loop when a test needs
  // to model the process boundary between MiniNDN Provider nodes.
  bool providerFacesUseIndependentIoContexts = false;
  // Queue bridge delivery for fixtures whose sanitizer path cannot tolerate
  // synchronous DummyFace receive() re-entry. The default preserves the
  // historical inline bridge used by existing experiment selectors.
  bool deferBridgeDelivery = false;
  // Opt into the actual Core cryptographic and per-inner validator for
  // invocation protocol qualification, rather than the fixture transport bypass.
  bool validateSvsPackets = false;
  // Apply the maintained Core resource-budget defaults before SVS construction.
  // Existing fixtures retain their library-default transport conditions.
  bool useProductionSvsTransportOptions = false;
  // Optional controller-authorized collaboration roles included in the
  // bootstrap ProviderPermission wave. Empty keeps legacy fixture behavior.
  std::vector<std::string> providerRoles;
  // When a native Provider owns a worker for the borrowed provider Face, the
  // embedding fixture must not call processEvents/restart on that same
  // io_context from its pump thread.
  bool providerFacesHaveDedicatedIoWorkers = false;
  // Persistent Repo operation workers run a ServiceUser under their own
  // Provider identity so that the target Provider permissions bind to the
  // server that owns recovery, not to the original submitting application.
  bool providerCanActAsUser = false;
  // Long streams can audit onSendData without retaining every packet.
  bool enablePacketLogging = true;
};

enum class SignatureDataFault
{
  OUTER_SIGNATURE,
  INNER_PROVIDER_SIGNER,
  INNER_SIGNATURE
};

struct FaultProfile
{
  bool dropPackets = false;
  bool duplicatePackets = false;
  bool reorderPackets = false;
  // Selective application Data loss keeps unrelated admission traffic intact.
  std::function<bool(const ndn::Data&)> dropDataPredicate;
  // Bounded user-to-provider outer Data signature damage, selected by exact test predicate.
  std::function<bool(const ndn::Data&)> tamperSignatureDataPredicate;
  // One bounded budget across retrieved and piggyback copies; exhausted copies are dropped.
  size_t tamperSignatureDataCount = 0;
  std::function<bool(const ndn::Data&)> tamperSignaturePiggyPredicate;
  std::function<void(const ndn::Interest&, const ndn::Interest&)> inspectSignaturePiggyMutation;
  // Reuse the exact predicate/budget for inner faults with a User-signed outer.
  SignatureDataFault signatureDataFault = SignatureDataFault::OUTER_SIGNATURE;
  // Synchronously inspect the actual mutation before delivery; owned by request scope.
  std::function<void(const ndn::Data&)> inspectSignatureDataMutation;
  // Cursor-scoped stream faults are applied only to exact NDNSF EVENT
  // Interest/Data packets in the named direction.  They coexist with the
  // legacy whole-request flags above so formal Spec175 cases can perturb one
  // event without corrupting ACK/Selection or internal activation traffic.
  uint64_t dropStreamDataCursor = 0;
  size_t dropStreamDataCount = 0;
  uint64_t duplicateStreamDataCursor = 0;
  size_t duplicateStreamDataCount = 0;
  uint64_t tamperStreamDataCursor = 0;
  size_t tamperStreamDataCount = 0;
  uint64_t reorderStreamDataCursor = 0;
  uint64_t dropStreamInterestCursor = 0;
  size_t dropStreamInterestCount = 0;
  std::function<bool(const ndn::Interest&)> dropStreamInterestPredicate;
};

struct PacketBridgeStats
{
  size_t forwardedInterests = 0;
  size_t forwardedData = 0;
  size_t droppedPackets = 0;
  size_t duplicatedPackets = 0;
  size_t reorderedPackets = 0;
  size_t droppedStreamDataPackets = 0;
  size_t duplicatedStreamDataPackets = 0;
  size_t tamperedStreamDataPackets = 0;
  size_t tamperedSignatureDataPackets = 0;
  size_t tamperedSignaturePiggyPackets = 0;
  size_t signatureFaultBudgetDrops = 0;
  size_t reorderedStreamDataPairs = 0;
  size_t droppedStreamInterests = 0;
  std::string firstDroppedName;
  std::string firstPendingName;
};

struct EnvironmentSnapshot
{
  std::string digest;
  std::string configurationDigest;
  size_t permissionEpoch = 0;
  ndn::Name syncPrefix;
  ndn::Name serviceName;
};

struct RequestResidue
{
  size_t liveLeases = 0;
  size_t heldDevices = 0;
  size_t pendingCallbacks = 0;
  size_t replayEntries = 0;
  size_t plaintextArtifacts = 0;

  bool empty() const
  {
    return liveLeases == 0 && heldDevices == 0 && pendingCallbacks == 0 &&
           replayEntries == 0 && plaintextArtifacts == 0;
  }
};

struct RequestScope
{
  std::string requestId;
  std::string snapshotDigest;
  FaultProfile faults;
  RequestResidue residue;
  bool requestPublished = false;
  bool active = true;
};

/**
 * A reusable, fully configured in-process NDNSF environment.
 *
 * Construction allocates the real faces, identities, SVS nodes, and runtime
 * objects. bootstrap() is intentionally a separate readiness gate: request
 * tests cannot accidentally include setup time or begin with missing policy.
 */
class NdnsfIntegrationEnvironment
{
public:
  explicit NdnsfIntegrationEnvironment(BootstrapProfile profile = {});
  ~NdnsfIntegrationEnvironment();

  NdnsfIntegrationEnvironment(const NdnsfIntegrationEnvironment&) = delete;
  NdnsfIntegrationEnvironment& operator=(const NdnsfIntegrationEnvironment&) = delete;

  /** Stop the User and its attached publication ingress while keeping the
   * external Faces, providers, io_contexts and trust alive for late-data tests.
   * Call only between Face pump turns, with no dedicated User I/O worker. */
  void destroyUserForTest();
  void bootstrap();
  void pumpUntil(const std::function<bool()>& done);
  void pumpUntilReady();
  /** Bounded pump that also processes the Attribute Authority face so a
   *  post-install NAC re-arm (public-parameter refetch) can complete. */
  void pumpUntilWithAttributeAuthority(const std::function<bool()>& done);
  RequestScope beginRequest(std::string requestId, FaultProfile faults = {});
  void markRequestPublished(RequestScope& scope);
  void updateRequestResidue(RequestScope& scope, RequestResidue residue);
  void resetRequest(RequestScope& scope);
  void flushReorderedPackets();
  PacketBridgeStats bridgeStats() const;
  /** Read the actual Provider transport validator's atomic rejection counter. */
  size_t providerValidationFailureCountForTest() const;

  EnvironmentStatus status() const { return m_status; }
  const EnvironmentSnapshot& snapshot() const { return m_snapshot; }
  const BootstrapProfile& profile() const { return m_profile; }
  const std::string& failureReason() const { return m_failureReason; }

  ndn::DummyClientFace& userFace();
  ndn::DummyClientFace& providerFace();
  ndn::DummyClientFace& providerFace(size_t index);
  ndn::KeyChain& keyChain() { return *m_keyChain; }
  /** Create and pin a self-signed identity certificate in this fixture's test trust store. */
  ndn::security::Certificate createTestIdentityCertificate(const ndn::Name& identity);
  ndn::svs::SVSPubSub& userPubSub();
  ndn::svs::SVSPubSub& providerPubSub();
  ndn::svs::SVSPubSub& providerPubSub(size_t index);
  /** Attach User and Providers to in-process SVS and register production regexes. */
  void enableProductionIngressForTest();
  /** Exact current public-parameter name served by the fixture Attribute Authority. */
  ndn::Name attributeAuthorityPublicParametersName() const;
  /** SHA-256 digest of the fixture Attribute Authority's public parameters. */
  std::string attributeAuthorityPublicParametersDigest() const;
  /** Answer one Attribute Authority Interest from the fixture's in-process
   * KpAttributeAuthority so direct-Face test providers can bootstrap NAC-ABE
   * without routing Attribute Authority traffic over NFD. */
  std::optional<ndn::Data>
  answerAttributeAuthorityInterestForTest(const ndn::Interest& interest);
  /** Backward-compatible name for callers that only need Provider ingress. */
  void enableProviderProductionIngressForTest();
  ServiceUser& user();
  ServiceProvider& provider();
  ServiceProvider& provider(size_t index);
  void destroyProviderKeepingFaceForTest(size_t index);
  /** Detach one Provider's user-facing transport for live-loss tests. */
  void disconnectProviderTransportForTest(size_t index);
  /** Detach the default Provider-to-Provider mesh before installing a fault link. */
  void disconnectProviderPeerTransportForTest();
  size_t providerCount() const { return 1 + m_extraProviderFaces.size(); }

private:
  void installPermissions();
  void computeSnapshot();
  void fail(std::string reason);
  void forwardInterest(ndn::DummyClientFace& destination,
                       const ndn::Interest& interest,
                       bool userToProvider);
  void forwardData(ndn::DummyClientFace& destination,
                   const ndn::Data& data,
                   bool userToProvider);
  void clearReorderedPackets();
  void deliverInterest(ndn::DummyClientFace& destination,
                       const ndn::Interest& interest);
  void deliverData(ndn::DummyClientFace& destination,
                   const ndn::Data& data);

private:
  BootstrapProfile m_profile;
  std::filesystem::path m_testTrustDirectory;
  std::vector<ndn::security::Certificate> m_testTrustAnchors;
  EnvironmentStatus m_status = EnvironmentStatus::New;
  EnvironmentSnapshot m_snapshot;
  std::string m_failureReason;

  boost::asio::io_context m_userIo;
  boost::asio::io_context m_providerIo;
  boost::asio::io_context m_attributeAuthorityIo;
  std::unique_ptr<ndn::KeyChain> m_keyChain;
  std::unique_ptr<ndn::DummyClientFace> m_userFace;
  std::unique_ptr<ndn::DummyClientFace> m_providerFace;
  std::unique_ptr<ndn::DummyClientFace> m_attributeAuthorityFace;
  std::unique_ptr<ndn::security::ValidatorNull> m_attributeAuthorityValidator;
  std::unique_ptr<ndn::nacabe::KpAttributeAuthority> m_attributeAuthority;
  std::unique_ptr<ndn::svs::SecurityOptions> m_userSecurityOptions;
  std::unique_ptr<ndn::svs::SecurityOptions> m_providerSecurityOptions;
  std::vector<std::unique_ptr<ndn::svs::SecurityOptions>>
      m_extraProviderSecurityOptions;
  ndn::svs::SVSPubSubOptions m_svsOptions;
  std::unique_ptr<ndn::svs::SVSPubSub> m_userPubSub;
  std::unique_ptr<ndn::svs::SVSPubSub> m_providerPubSub;
  std::vector<std::unique_ptr<boost::asio::io_context>> m_extraProviderIoContexts;
  std::vector<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>
      m_faceWorkGuards;
  std::vector<std::unique_ptr<ndn::DummyClientFace>> m_extraProviderFaces;
  std::vector<std::unique_ptr<ndn::svs::SVSPubSub>> m_extraProviderPubSubs;
  std::vector<std::unique_ptr<ServiceProvider>> m_extraProviders;
  std::unique_ptr<ServiceUser> m_user;
  std::unique_ptr<ServiceProvider> m_provider;
  mutable std::mutex m_bridgeMutex;
  ndn::signal::ScopedConnection m_userInterestBridge;
  ndn::signal::ScopedConnection m_providerInterestBridge;
  ndn::signal::ScopedConnection m_userDataBridge;
  ndn::signal::ScopedConnection m_providerDataBridge;
  ndn::signal::ScopedConnection m_userAttributeAuthorityInterestBridge;
  ndn::signal::ScopedConnection m_providerAttributeAuthorityInterestBridge;
  ndn::signal::ScopedConnection m_attributeAuthorityDataBridge;
  std::vector<ndn::signal::ScopedConnection> m_extraProviderInterestBridges;
  std::vector<ndn::signal::ScopedConnection> m_extraProviderDataBridges;
  std::vector<ndn::signal::ScopedConnection> m_extraUserInterestBridges;
  std::vector<ndn::signal::ScopedConnection> m_extraUserDataBridges;
  std::vector<ndn::signal::ScopedConnection> m_extraProviderAttributeAuthorityInterestBridges;
  std::vector<ndn::signal::ScopedConnection> m_providerPeerInterestBridges;
  std::vector<ndn::signal::ScopedConnection> m_providerPeerDataBridges;
  std::atomic<size_t> m_attributeAuthorityPublicParameterInterests{0};
  std::atomic<size_t> m_attributeAuthorityPublicParameterData{0};
  FaultProfile m_activeFaults;
  PacketBridgeStats m_bridgeStats;
  std::optional<ndn::Interest> m_pendingUserInterest;
  std::optional<ndn::Interest> m_pendingProviderInterest;
  std::optional<ndn::Data> m_pendingUserData;
  std::optional<ndn::Data> m_pendingProviderData;
  std::optional<ndn::Data> m_pendingStreamProviderData;
  std::optional<std::string> m_activeRequestId;
};

// Fault instrumentation only: this does not authenticate a StreamBinding.
// The actor is supplied by the existing fixture, never inferred from markers.
inline std::optional<uint64_t>
inspectEventCursorForTest(const ndn::Name& name, const ndn::Name& producer)
{
  try {
    const auto boundary = producer.size();
    if (producer.empty() || !producer.isPrefixOf(name) || name.size() != boundary + 10 ||
        name[boundary] != ndn::name::Component("NDNSF") ||
        name[boundary + 1] != ndn::name::Component("event") ||
        name[boundary + 2] != ndn::name::Component("REQUEST") ||
        name[boundary + 4] != ndn::name::Component("ATTEMPT") ||
        name[boundary + 6] != ndn::name::Component("SERVICE") ||
        name[-1].type() != ndn::tlv::SequenceNumNameComponent) return std::nullopt;
    const auto cursor = name[-1].toSequenceNumber();
    if (cursor == 0) return std::nullopt;
    return cursor;
  }
  catch (const std::exception&) { return std::nullopt; }
}

inline std::optional<uint64_t>
inspectEventCursorForTest(const ndn::Name& name, NdnsfIntegrationEnvironment& environment)
{
  std::optional<uint64_t> cursor;
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    const auto found = inspectEventCursorForTest(name, environment.provider(index).getName());
    if (found) {
      if (cursor) return std::nullopt;
      cursor = found;
    }
  }
  return cursor;
}

} // namespace ndn_service_framework::test
