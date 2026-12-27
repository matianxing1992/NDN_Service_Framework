#ifndef NDNSF_EXAMPLES_UAV_PROTOCOL_HPP
#define NDNSF_EXAMPLES_UAV_PROTOCOL_HPP

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "UavDigest.hpp"
#include "ndn-service-framework/ServiceProvider.hpp"
#include "ndn-service-framework/Stream.hpp"

namespace ndnsf::examples::uav {

using Fields = std::map<std::string, std::string>;

// Spec 176 application-owned lifecycle records.  These types intentionally
// stay outside NDNSF Core wire messages: the application carries compact
// correlation and exact named-data references through the existing generic
// request/collaboration payloads.
enum class UavMissionSessionState
{
  Planned,
  Starting,
  Active,
  Degraded,
  Compensating,
  Cancelling,
  Recovering,
  Completed,
  Cancelled,
  Failed,
};

const char*
to_string(UavMissionSessionState state) noexcept;

std::optional<UavMissionSessionState>
parseUavMissionSessionState(const std::string& value);

enum class UavMissionPartState
{
  Pending,
  Accepted,
  Executing,
  Completed,
  Missing,
  Compensated,
};

const char*
to_string(UavMissionPartState state) noexcept;

std::optional<UavMissionPartState>
parseUavMissionPartState(const std::string& value);

enum class UavCollaborationJobState
{
  Created,
  AckCollecting,
  AckClosed,
  PlanCommitted,
  Selected,
  EvidenceReady,
  Executing,
  Reporting,
  Succeeded,
  Failed,
  TimedOut,
  Cancelled,
};

const char*
to_string(UavCollaborationJobState state) noexcept;

std::optional<UavCollaborationJobState>
parseUavCollaborationJobState(const std::string& value);

struct UavStreamBinding
{
  std::string streamId;
  ndn::Name producerIdentity;
  uint64_t sessionEpoch = 0;
  uint64_t firstCursor = 0;
  uint64_t lastCursor = 0;
  bool active = false;
};

struct UavEvidenceReference
{
  ndn::Name producerIdentity;
  std::string streamId;
  uint64_t streamSessionEpoch = 0;
  uint64_t firstSequence = 0;
  uint64_t lastSequence = 0;
  uint64_t windowStartMs = 0;
  uint64_t windowEndMs = 0;
  ndn::Name exactDataName;
  uint64_t version = 0;
  std::string contentDigest;
  std::string contentType;
  uint64_t retentionDeadlineMs = 0;
  /** Digest of request-scoped telemetry/calibration metadata, when supplied. */
  std::string motionMetadataDigest;

  bool isValid(std::string* reason = nullptr) const;
  Fields toFields(const std::string& prefix = {}) const;
};

/**
 * Build the bounded, deterministic manifest published by an EvidenceSource.
 * The manifest is application content carried in producer-owned signed Data;
 * its digest is stored in UavEvidenceReference and is intentionally not
 * repeated inside the content to avoid a self-referential hash.
 */
ndn::Buffer
makeUavIncidentEvidenceContent(const std::string& missionId,
                               const std::string& incidentId,
                               const UavEvidenceReference& evidence);

struct UavMissionPartRecord
{
  std::string partId;
  std::string sector;
  std::string waypointDigest;
  std::string attemptId;
  ndn::Name assignedProvider;
  UavMissionPartState state = UavMissionPartState::Pending;
  std::vector<uint64_t> completedWaypoints;
  std::string responseDigest;
  std::string authoritativeVehicleState;
};

struct UavIncidentRecord
{
  std::string incidentId;
  std::string missionId;
  std::string triggerKind;
  uint64_t triggerTimeMs = 0;
  std::string location;
  std::string requestedCapability;
  std::vector<UavEvidenceReference> evidence;
  std::string currentAttemptId;
  std::string acceptedTerminalReportDigest;
};

struct UavProviderCapabilitySnapshot
{
  ndn::Name providerIdentity;
  std::string modelId;
  std::string modelDigest;
  std::string qualityProfile;
  std::string deviceClass;
  bool ready = false;
  uint64_t queueDepth = 0;
  uint64_t estimatedStartMs = 0;
  bool evidenceAccess = false;
  uint64_t snapshotTimeMs = 0;
};

struct UavRoleAssignment
{
  std::string role;
  ndn::Name providerIdentity;
  bool terminalResponseOwner = false;
  std::vector<UavEvidenceReference> evidence;
};

struct UavCollaborationJobRecord
{
  ndn::Name requestId;
  std::string missionId;
  std::string incidentId;
  std::string attemptId;
  uint64_t ackDeadlineMs = 0;
  uint64_t globalDeadlineMs = 0;
  std::string planDigest;
  std::vector<UavRoleAssignment> assignments;
  ndn::Name terminalOwner;
  UavCollaborationJobState state = UavCollaborationJobState::Created;
  std::string failureStage;
  std::string failureReason;
  std::string fallbackMode = "disabled";
  std::string terminalReportDigest;
};

struct UavTerminalReport
{
  std::string missionId;
  std::string incidentId;
  std::string attemptId;
  ndn::Name requestId;
  std::string planDigest;
  ndn::Name terminalOwner;
  ndn::Name selectedProvider;
  std::string modelId;
  std::string modelDigest;
  std::vector<UavEvidenceReference> evidence;
  ndn::Name reportName;
  std::string resultDigest;
  std::string status;

  bool isValid(std::string* reason = nullptr) const;
};

struct UavMissionSessionRecord
{
  std::string missionId;
  std::string planDigest;
  ndn::Name operatorIdentity;
  UavMissionSessionState state = UavMissionSessionState::Planned;
  uint64_t createdAtMs = 0;
  uint64_t deadlineMs = 0;
  uint64_t updatedAtMs = 0;
  std::vector<UavMissionPartRecord> parts;
  std::vector<UavStreamBinding> streams;
  std::vector<UavIncidentRecord> incidents;
  std::vector<UavCollaborationJobRecord> jobs;
};

inline constexpr size_t UAV_VIDEO_MAX_NAME_RESERVATIONS = 65536;
inline constexpr uint64_t UAV_VIDEO_LIVE_RETENTION_MS = 10000;
inline constexpr size_t UAV_VIDEO_MAX_RETAINED_ITEMS = 16384;

/** Convert a live-duration target into a bounded signed-Data item budget. */
size_t
computeLiveVideoRetentionItems(uint64_t fps,
                               uint64_t dataShards,
                               uint64_t parityShards,
                               uint64_t retentionMs = UAV_VIDEO_LIVE_RETENTION_MS);

/**
 * Canonical camera-start descriptor accepted only after the surrounding
 * NDNSF Response has bound the expected Provider and service.
 *
 * Provider identity and service name are security context supplied by the
 * caller. They are deliberately not copied from the application payload.
 */
struct VideoStreamDescriptor
{
  uint64_t contractVersion = 2;
  std::string streamId;
  uint64_t sessionEpoch = 0;
  ndn::Name providerIdentity;
  ndn::Name serviceName;
  ndn::Name dataPrefix;
  ndn::Name mappingRoot;
  uint64_t mappingVersion = 0;
  uint64_t mappingBlockCapacity = 0;
  size_t maxNameReservations = UAV_VIDEO_MAX_NAME_RESERVATIONS;
  uint64_t mappingAnchorBlock = 0;
  ndn_service_framework::StreamContentDigest mappingAnchorContentDigest{};
  std::string sampleUnit;
  uint64_t samplePeriodMs = 0;
  ndn_service_framework::StreamCursorFrontiers frontiers;
  std::string prefetchEligibility;
  std::string cipher;
  uint64_t keyEpoch = 0;
  ndn::Buffer streamKey;
  ndn::Buffer nonceSalt;
  Fields extensions;
};

/** Project the protected UAV descriptor onto the app-neutral Core transport. */
ndn_service_framework::LiveStreamDescriptor
toCoreLiveStreamDescriptor(const VideoStreamDescriptor& descriptor);

/** Project a live protected UAV descriptor onto the predictive Core transport. */
ndn_service_framework::PredictiveStreamDescriptor
toCorePredictiveStreamDescriptor(const VideoStreamDescriptor& descriptor);

/** Copy Core readiness/frontier evidence into the key-bearing UAV descriptor. */
void
applyCoreLiveStreamDescriptor(VideoStreamDescriptor& descriptor,
                              const ndn_service_framework::LiveStreamDescriptor& core);

/** Copy predictive Core readiness/frontier evidence into the UAV descriptor. */
void
applyCorePredictiveStreamDescriptor(
  VideoStreamDescriptor& descriptor,
  const ndn_service_framework::PredictiveStreamDescriptor& core);

/** Refresh provisional publication frontiers after ahead Mapping reservations. */
void
applyCoreLiveStreamStatus(VideoStreamDescriptor& descriptor,
                          const ndn_service_framework::LiveStreamStatus& status,
                          ndn_service_framework::StreamCursor latestProduced);

/**
 * Provider-local readiness evidence for one H264 publication session.
 *
 * The tracker deliberately understands only Annex-B NAL boundaries needed to
 * identify a decoder reset point. It does not parse frames, choose a codec, or
 * own network I/O. One observation corresponds to one completed publication/
 * FEC group, which is also the sample unit advertised by the UAV descriptor.
 */
class UavH264ReadinessTracker
{
public:
  explicit UavH264ReadinessTracker(uint64_t minimumGroups = 3);

  void reset();
  void observePublicationGroup(uint64_t firstCursor,
                               uint64_t lastCursor,
                               uint64_t publishedMonotonicMs,
                               const std::vector<uint8_t>& annexBBytes);

  bool ready() const;
  uint64_t completedGroups() const;
  uint64_t samplePeriodMs() const;
  uint64_t latestJoinCursor() const;
  uint64_t latestProducedCursor() const;
  std::string reason() const;

private:
  uint64_t m_minimumGroups = 3;
  uint64_t m_completedGroups = 0;
  uint64_t m_previousPublishedMs = 0;
  uint64_t m_periodSumMs = 0;
  uint64_t m_periodSamples = 0;
  uint64_t m_latestProducedCursor = 0;
  uint64_t m_lastSpsCursor = 0;
  uint64_t m_lastPpsCursor = 0;
  uint64_t m_latestJoinCursor = 0;
  bool m_hasProduced = false;
  bool m_hasSps = false;
  bool m_hasPps = false;
  bool m_hasIdrJoin = false;
  std::vector<uint8_t> m_annexBTail;
};

struct UavVideoDataName
{
  ndn::Name name;
  ndn::name::Component finalBlockId;
  ndn_service_framework::StreamCursor cursor = 0;
  bool parity = false;
};

/** Translate a publication join cursor (sources plus repairs) to the first
 * source-only media sequence that may enter the decoder. */
uint64_t
sourceMediaSequenceForJoinCursor(ndn_service_framework::StreamCursor cursor,
                                 uint32_t dataShards,
                                 uint32_t parityShards);

struct VideoPacket;

// ── Predictive Stream Helpers (Spec 148) ──

/** Construct the predictive stream session prefix.
 *  /example/uav/drone/<droneId>/video/v=<epoch> */
ndn::Name
makeUavPredictiveSessionPrefix(const std::string& droneId, uint64_t epoch);

/** Construct a Mapping name for a given cursor.
 *  <sessionPrefix>/v=<version>/SequenceNum=<cursor> */
ndn::Name
makeUavPredictiveMappingName(const ndn::Name& sessionPrefix,
                              uint64_t mappingVersion,
                              uint64_t cursor);

/** Convert a VideoPacket to a signed NDN Data packet for push().
 *  The packet is named under the session prefix and signed by the drone KeyChain. */
std::shared_ptr<ndn::Data>
uavVideoPacketToSignedData(const VideoPacket& packet,
                            const ndn::Name& sessionPrefix,
                            uint64_t mappingVersion,
                            ndn::KeyChain& keyChain,
                            const ndn::security::SigningInfo& signingInfo);

namespace uav_stream_tlv {
enum : uint32_t {
  UavVideoAadType = 0xF700,
  UavVideoAadVersionType = 0xF701,
  UavVideoAadExactDataNameType = 0xF702,
  UavVideoAadProviderIdentityType = 0xF703,
  UavVideoAadServiceNameType = 0xF704,
  UavVideoAadStreamIdType = 0xF705,
  UavVideoAadSessionEpochType = 0xF706,
  UavVideoAadMappingVersionType = 0xF707,
  UavVideoAadKeyEpochType = 0xF708,
  UavVideoAadCursorType = 0xF709,
};
} // namespace uav_stream_tlv

struct UavVideoAad
{
  uint64_t version = 1;
  ndn::Name exactDataName;
  ndn::Name providerIdentity;
  ndn::Name serviceName;
  std::string streamId;
  uint64_t sessionEpoch = 0;
  uint64_t mappingVersion = 0;
  uint64_t keyEpoch = 0;
  ndn_service_framework::StreamCursor cursor = 0;

  ndn::Block wireEncode() const;
  static UavVideoAad wireDecodeStrict(const ndn::Block& block);
};

class UavVideoNonceUseGuard
{
public:
  explicit UavVideoNonceUseGuard(const VideoStreamDescriptor& descriptor);

  void reserve(const VideoStreamDescriptor& descriptor,
               const UavVideoDataName& binding);
  void closeForUncertainUse();
  bool isClosed() const;

private:
  uint64_t m_contractVersion = 0;
  std::string m_streamId;
  uint64_t m_sessionEpoch = 0;
  uint64_t m_keyEpoch = 0;
  ndn::Name m_providerIdentity;
  ndn::Name m_serviceName;
  ndn::Name m_dataPrefix;
  ndn::Name m_mappingRoot;
  uint64_t m_mappingVersion = 0;
  uint64_t m_mappingBlockCapacity = 0;
  std::string m_cipher;
  ndn::Buffer m_streamKey;
  ndn::Buffer m_nonceSalt;
  std::set<ndn_service_framework::StreamCursor> m_reservedCursors;
  std::map<ndn::Name, ndn_service_framework::StreamCursor> m_reservedNames;
  size_t m_maxNameReservations = 0;
  bool m_closed = false;
  mutable std::mutex m_mutex;
};

struct VideoPacket
{
  std::string streamId;
  uint64_t streamSessionEpoch = 0;
  uint64_t second = 0;
  uint64_t packetSeq = 0;
  uint64_t mediaSequence = 0;
  uint64_t frameSeq = 0;
  uint64_t captureMs = 0;
  uint64_t frameBindingVersion = 0;
  uint64_t sourceFrameId = 0;
  uint64_t captureOriginNs = 0;
  std::string captureClockId;
  int64_t codecPts = 0;
  uint32_t codecTimeBaseNum = 0;
  uint32_t codecTimeBaseDen = 0;
  uint64_t codecConfigEpoch = 0;
  uint64_t frameFirstPacketSeq = 0;
  uint64_t frameLastPacketSeq = 0;
  uint64_t bucketPacketCount = 0;
  uint32_t frameSegmentIndex = 0;
  uint32_t frameSegmentCount = 0;
  bool keyFrame = false;
  std::string encoding;
  uint32_t fecDataShards = 0;
  uint32_t fecParityShards = 0;
  uint32_t fecSymbolIndex = 0;
  uint32_t fecSymbolCount = 0;
  std::string fecDataLengths;
  std::vector<uint8_t> payload;
};

bool
hasExactVideoFrameBinding(const VideoPacket& packet);

void
validateVideoFrameBinding(const VideoPacket& packet,
                          uint64_t expectedSessionEpoch);

struct TelemetryState
{
  std::string telemetryFreshness = "unknown";
  std::string droneId = "unknown";
  std::string lat = "unknown";
  std::string lon = "unknown";
  std::string altitudeM = "unknown";
  std::string groundspeedMps = "unknown";
  std::string batteryPercent = "unknown";
  std::string heartbeatSeen = "false";
  std::string flightControllerReady = "unknown";
  std::string gpsReady = "unknown";
  std::string ekfReady = "unknown";
  std::string batteryReady = "unknown";
  std::string armed = "unknown";
  std::string gpsFixType = "unknown";
  std::string gpsFixName = "unknown";
  std::string gpsSatellitesVisible = "unknown";
  std::string flightControllerBackend = "unknown";
  std::string flightControllerAvailable = "unknown";
  std::string flightControllerState = "unknown";
  std::string flightControllerReason = "unknown";
  std::string systemStatus = "unknown";
  std::string systemStatusName = "unknown";
  std::string landedState = "unknown";
  std::string landedStateName = "unknown";
  std::string vtolStateName = "unknown";
  std::string batteryVoltageV = "unknown";
  std::string batteryCurrentA = "unknown";
  std::string readiness = "not-ready";
  std::string readinessReason = "waiting-heartbeat";
  std::string video = "unknown";
  std::string capture = "unknown";
  std::string recording = "unknown";
  std::string cameraAvailable = "unknown";
  std::string cameraSource = "unknown";
  std::string cameraReason = "unknown";
  std::string linkState = "unknown";
  std::string manualControlState = "idle";
  std::string manualReplayActive = "false";
  std::string manualNeutralSent = "true";
  std::string manualFreshForMs = "0";
  std::string manualReplayCount = "0";
  std::string safetyDetail = "idle";
  // Time of the last global position received by the drone adapter.
  uint64_t positionReceivedMs = 0;
  uint64_t timestampMs = 0;

  static TelemetryState fromFields(const Fields& fields);
  Fields toFields() const;
  std::string telemetryFreshnessLabel() const;
  bool telemetryIsFresh() const;
  bool telemetryIsStale() const;
  bool telemetryIsMissing() const;
  std::string statusLine() const;
  std::string mapSummary(const std::string& selectedDrone) const;
};

struct ReadinessState
{
  std::string droneId = "unknown";
  std::string heartbeatSeen = "false";
  std::string flightControllerReady = "unknown";
  std::string gpsReady = "unknown";
  std::string ekfReady = "unknown";
  std::string batteryReady = "unknown";
  std::string armed = "unknown";
  std::string mode = "unknown";
  std::string landedStateName = "unknown";
  std::string readiness = "not-ready";
  std::string readinessReason = "waiting-heartbeat";
  uint64_t timestampMs = 0;

  static ReadinessState fromFields(const Fields& fields);
  static ReadinessState fromTelemetry(const TelemetryState& telemetry);
  Fields toFields() const;
  bool readyForArm() const;
  bool landedForTakeoff() const;
  bool readyForTakeoff() const;
  bool readyForLand() const;
  bool readyForManualControl() const;
  std::string statusLine() const;
};

struct FlightCommandState
{
  std::string droneId = "unknown";
  std::string command = "none";
  std::string accepted = "unknown";
  std::string ackResult = "unknown";
  std::string flightControllerState = "unknown";
  std::string altitudeM = "unknown";
  std::string groundspeedMps = "unknown";
  std::string batteryPercent = "unknown";
  std::string forwardedBytes = "0";
  std::string detail = "idle";
  uint64_t rttMs = 0;
  uint64_t updatedMs = 0;
  uint64_t timeoutMs = 0;

  static FlightCommandState makePending(const std::string& droneId,
                                        const std::string& command,
                                        uint64_t attemptMs,
                                        uint64_t timeoutMs);
  static FlightCommandState makeTimeout(const std::string& droneId,
                                        const std::string& command,
                                        uint64_t attemptMs,
                                        uint64_t terminalMs,
                                        uint64_t timeoutMs);
  static FlightCommandState fromFields(const Fields& fields);
  Fields toFields() const;
  bool isAccepted() const;
  bool isTimeout() const;
  bool isSafetyCritical() const;
  std::string statusLine() const;
};

struct SafetyState
{
  std::string droneId = "unknown";
  std::string linkState = "unknown";
  std::string manualControlState = "idle";
  std::string manualReplayActive = "false";
  std::string manualNeutralSent = "true";
  uint64_t manualFreshForMs = 0;
  uint64_t manualReplayCount = 0;
  uint64_t linkAgeMs = 0;
  std::string lostLinkAction = "notify";
  std::string detail = "idle";
  uint64_t updatedMs = 0;

  static SafetyState fromFields(const Fields& fields);
  static SafetyState fromTelemetry(const TelemetryState& telemetry);
  Fields toFields() const;
  bool manualControlFresh() const;
  bool needsOperatorAttention() const;
  std::string statusLine() const;
};

struct FlightSafetyGateState
{
  std::string droneId = "unknown";
  bool hasReadiness = false;
  bool hasSafety = false;
  bool operatorAttention = false;
  std::string readiness = "unknown";
  std::string readinessReason = "no-telemetry";
  std::string armed = "unknown";
  std::string linkState = "unknown";
  std::string manualControlState = "unknown";
  bool canArm = false;
  bool canTakeoff = false;
  // True only for an armed, ready aircraft already airborne with a connected
  // safety link for the same drone, so mission start need not recheck takeoff.
  bool canStartAirborneMission = false;
  bool canLand = false;
  bool canManualControl = false;
  bool canControlPanel = false;
  bool canEmergencyStop = false;
  std::string armReason = "no-telemetry";
  std::string takeoffReason = "no-telemetry";
  std::string landReason = "no-telemetry";
  std::string manualControlReason = "no-telemetry";
  std::string controlPanelReason = "no-telemetry";
  std::string emergencyStopReason = "ok";

  static FlightSafetyGateState fromStates(const std::string& droneId,
                                          const std::optional<ReadinessState>& readiness,
                                          const std::optional<SafetyState>& safety);
  /** An accepted arm command may need a newer sample. Waiting cannot authorize takeoff. */
  static bool canAwaitArmTelemetry(
    const std::string& droneId,
    const std::optional<ReadinessState>& readiness,
    const std::optional<SafetyState>& safety,
    const std::optional<FlightCommandState>& command);
  bool actionAllowed(const std::string& action, std::string& reason) const;
  std::string statusLine() const;
};

struct FlightActionControlState
{
  std::string selectedDrone = "unknown";
  bool hasReadiness = false;
  bool hasSafety = false;
  bool operatorAttention = false;
  bool canArm = false;
  bool canTakeoff = false;
  bool canLand = false;
  bool canManualControl = false;
  bool canControlPanel = false;
  bool canEmergencyStop = false;
  std::string armReason = "unknown";
  std::string takeoffReason = "unknown";
  std::string landReason = "unknown";
  std::string manualControlReason = "unknown";
  std::string controlPanelReason = "unknown";
  std::string emergencyStopReason = "unknown";
  std::string linkState = "unknown";
  std::string manualControlState = "unknown";

  static FlightActionControlState fromGate(const FlightSafetyGateState& gate);
  std::string statusLine() const;
};

struct AutoControlSequenceStep
{
  std::string command = "none";
  std::string prerequisite = "none";
  std::string phase = "idle";
  std::string reason = "pending";
  uint64_t startedMs = 0;
  uint64_t finishedMs = 0;
  uint64_t dispatchCount = 0;
  bool dispatched = false;
  bool terminal = false;

  bool beginWait(std::string commandName, std::string prerequisiteName, uint64_t nowMs);
  bool satisfy(std::string observedReason, uint64_t nowMs);
  bool expire(std::string expiryReason, uint64_t nowMs);
  bool markDispatched(uint64_t nowMs);
  bool terminate(std::string terminalReason, uint64_t nowMs);
  bool isTerminal() const;
  uint64_t elapsedMs(uint64_t nowMs) const;
};

struct VideoState
{
  std::string droneId = "unknown";
  std::string status = "unknown";
  std::string capture = "unknown";
  std::string recording = "unknown";
  std::string streamId = "unknown";
  std::string encoding = "unknown";
  std::string source = "unknown";
  std::string cameraAvailable = "unknown";
  std::string cameraReason = "unknown";
  uint64_t requestedBitrateKbps = 0;
  uint64_t acceptedBitrateKbps = 0;
  uint64_t requestedFrameWidth = 0;
  uint64_t acceptedFrameWidth = 0;
  uint64_t fps = 0;
  uint64_t streamPacketsPublished = 0;
  uint64_t framesPublished = 0;
  uint64_t fecGroupsPublished = 0;
  uint64_t recordingChunks = 0;
  uint64_t recordingBytes = 0;
  uint64_t rttMs = 0;
  uint64_t timeoutPressure = 0;
  uint64_t probePressure = 0;
  uint64_t backlogPressure = 0;
  uint64_t decodedFrames = 0;
  uint64_t updatedMs = 0;

  static VideoState fromFields(const Fields& fields);
  Fields toFields() const;
  bool isStreaming() const;
  std::string statusLine() const;
};

struct VideoControlState
{
  std::string selectedDrone = "unknown";
  bool remoteStreaming = false;
  bool displayActive = false;
  bool canStart = true;
  bool canStop = false;

  static VideoControlState fromStates(const std::string& selectedDrone,
                                      const std::optional<VideoState>& video,
                                      bool displayActive);
  std::string statusLine() const;
};

struct VideoAdaptiveState
{
  std::string droneId = "unknown";
  std::string state = "idle";
  uint64_t rttMs = 0;
  uint64_t requestedBitrateKbps = 0;
  uint64_t acceptedBitrateKbps = 0;
  uint64_t suggestedBitrateKbps = 0;
  std::string bitrateAction = "hold";
  std::string bitrateReason = "unknown";
  bool coreFetchDecisionAvailable = false;
  std::string coreFetchDecisionSource = "unavailable";
  uint64_t coreFetchDecisionGeneration = 0;
  uint64_t coreFetchDecisionObservedAtMs = 0;
  std::string coreFetchPhase = "INACTIVE";
  std::string coreFetchPolicyMode = "none";
  std::string coreFetchCapacityReason = "unavailable";
  std::string coreFetchReason = "unavailable";
  uint64_t window = 0;
  uint64_t lookahead = 0;
  uint64_t futureProbeLimit = 0;
  std::string futureProbeLimitSource = "uav-app-policy";
  uint64_t interestLifetimeMs = 0;
  uint64_t missingTimeoutMs = 0;
  uint64_t timeoutPressure = 0;
  uint64_t probePressure = 0;
  uint64_t duplicatePressure = 0;
  uint64_t lossPressure = 0;
  uint64_t backlogPressure = 0;
  std::string primaryPressure = "none";
  std::string policyReason = "stable";
  uint64_t pendingChunks = 0;
  uint64_t maxReorderDepth = 0;
  uint64_t pendingBytes = 0;
  uint64_t receivedChunks = 0;
  uint64_t fecRecoveredChunks = 0;
  uint64_t timeouts = 0;
  uint64_t nacks = 0;
  uint64_t duplicates = 0;
  uint64_t publishedFrames = 0;
  uint64_t decodedFrames = 0;
  uint64_t decodedFrameGap = 0;
  uint64_t frameGapPressure = 0;
  uint64_t updatedMs = 0;

  static VideoAdaptiveState fromFields(const Fields& fields);
  Fields toFields() const;
  bool underPressure() const;
  uint64_t maxPressure() const;
  ndn_service_framework::StreamHealth toStreamHealth(uint64_t streamSessionEpoch = 0,
                                                     const ndn::Name& streamPrefix = ndn::Name(),
                                                     uint64_t staleAfterMs = 3000,
                                                     uint64_t nowMs = 0) const;
  std::string streamHealthSummary(uint64_t streamSessionEpoch = 0,
                                  const ndn::Name& streamPrefix = ndn::Name(),
                                  uint64_t staleAfterMs = 3000,
                                  uint64_t nowMs = 0) const;
  std::string compactSummary() const;
  std::string statusLine() const;
};

/**
 * APP-side, generation-fenced copy of the last Core LiveStream fetch decision.
 *
 * This type deliberately copies only Core status callbacks. It never derives
 * transport values from the UAV bitrate/adaptation policy.
 */
struct VideoCoreFetchDecisionSnapshot
{
  uint64_t generation = 0;
  uint64_t observedAtMs = 0;
  std::optional<ndn_service_framework::StreamFetchDecision> decision;

  void reset(uint64_t newGeneration);
  bool observe(uint64_t activeGeneration,
               uint64_t callbackGeneration,
               const ndn_service_framework::LiveStreamStatus& status,
               uint64_t nowMs);
  void applyTo(VideoAdaptiveState& state) const;
};

struct VideoAdaptivePolicyInput
{
  uint64_t rttMs = 120;
  uint64_t fps = 30;
  uint64_t deltaPacketsPerSecond = 160;
  uint64_t timeoutBudgetMs = 2500;
  uint64_t dynamicWindowMax = 128;
  uint64_t dynamicLookaheadMax = 64;
  uint64_t decoderBacklogLimit = 48;
  uint64_t decoderPendingChunks = 0;
  uint64_t receivedChunks = 0;
  uint64_t timeouts = 0;
  uint64_t nacks = 0;
  uint64_t timeoutPressure = 0;
  uint64_t probePressure = 0;
  uint64_t duplicatePressure = 0;
  uint64_t publishedFrames = 0;
  uint64_t decodedFrames = 0;
  uint64_t requestedBitrateKbps = 8000;
  uint64_t acceptedBitrateKbps = 8000;
};

struct VideoAdaptivePolicyDecision
{
  uint64_t window = 0;
  uint64_t lookahead = 0;
  uint64_t futureProbeLimit = 0;
  uint64_t probeBackoffMs = 0;
  uint64_t interestLifetimeMs = 0;
  uint64_t missingTimeoutMs = 0;
  uint64_t lossPressure = 0;
  uint64_t congestionPressure = 0;
  uint64_t probePressure = 0;
  uint64_t backlogPressure = 0;
  uint64_t frameGapPressure = 0;
  std::string primaryPressure = "none";
  std::string policyReason = "stable";
  uint64_t suggestedBitrateKbps = 0;
  std::string bitrateAction = "hold";
  std::string bitrateReason = "stable";
};

VideoAdaptivePolicyDecision
computeVideoAdaptivePolicy(const VideoAdaptivePolicyInput& input);

struct RecordingDataProductState
{
  std::string droneId = "unknown";
  std::string productType = "camera-recording";
  std::string sessionId;
  std::string objectPrefix;
  uint64_t chunks = 0;
  uint64_t bytes = 0;
  uint64_t updatedMs = 0;

  static RecordingDataProductState fromFields(const Fields& fields,
                                              const std::string& fallbackDroneId = "unknown");
  Fields toFields() const;
  bool isAvailable() const;
  bool isPlayable() const;
  ndn_service_framework::ServiceProvider::DataProductReference
  toDataProductReference(const ndn::Name& serviceName = ndn::Name(),
                         const ndn::Name& producerName = ndn::Name()) const;
  std::string statusLine() const;
};

struct RetainedVideoPacketReference
{
  std::string kind;
  std::optional<uint64_t> cursor;
  ndn::Name dataName;
  ndn_service_framework::StreamContentDigest wireDigest{};
};

struct RetentionGap
{
  uint64_t firstCursor = 0;
  uint64_t lastCursor = 0;
  std::string reason;
};

/** Durable metadata only; it never contains media or plaintext key bytes. */
struct CanonicalVideoRecordingManifest
{
  uint64_t contractVersion = 1;
  uint64_t manifestVersion = 1;
  std::string recordingId;
  std::string streamId;
  uint64_t sessionEpoch = 0;
  uint64_t mappingVersion = 0;
  uint64_t keyEpoch = 0;
  ndn::Name providerIdentity;
  ndn::Name serviceName;
  uint64_t firstCommittedCursor = 0;
  uint64_t lastCommittedCursor = 0;
  uint64_t safeJoinCursor = 0;
  uint64_t startedMs = 0;
  uint64_t endedMs = 0;
  bool complete = false;
  std::string signerCertificateName;
  ndn_service_framework::StreamContentDigest signerCertificateDigest{};
  std::string trustPolicyVersion;
  Fields redactedStreamDescriptor;
  std::vector<ndn::Name> archivedCertificateObjects;
  /** Signed Repo object containing the epoch key wrapped to the Provider's
   * persistent RSA encryption certificate. It is never a plaintext key. */
  ndn::Name keyAuthorizationObject;
  ndn::Name packetCatalogPrefix;
  uint64_t packetCatalogEntries = 0;
  ndn_service_framework::StreamContentDigest packetCatalogHeadDigest{};
  std::vector<RetainedVideoPacketReference> packets;
  std::vector<RetentionGap> gaps;

  std::optional<std::string> validate() const;
  Fields toFields() const;
  static CanonicalVideoRecordingManifest fromFields(const Fields& fields);
};

/** Authorization returned only inside an already protected NDNSF response. */
struct UavVideoContentKeyGrant
{
  uint64_t contractVersion = 1;
  std::string recipientIdentity;
  ndn::Name providerIdentity;
  ndn::Name serviceName;
  std::string permission;
  std::string streamId;
  uint64_t sessionEpoch = 0;
  uint64_t keyEpoch = 0;
  std::string cipher = "aes-256-gcm";
  ndn::Buffer protectedKeyMaterial;
  ndn::Buffer protectedNonceSalt;
  uint64_t issuedMs = 0;
  uint64_t expiresMs = 0;

  std::optional<std::string> validate() const;
  Fields toProtectedFields() const;
};

struct MissionState
{
  std::string droneId = "unknown";
  std::string missionId = "none";
  std::string partId = "none";
  std::string phase = "idle";
  std::string detail = "idle";
  std::string ack = "unknown";
  std::string transport = "unknown";
  std::string waypointsForwarded = "0";
  std::string waypointAcksAccepted = "0";
  uint64_t updatedMs = 0;
  std::string attemptId;

  static MissionState fromFields(const Fields& fields);
  Fields toFields() const;
  bool isIdle() const;
  bool isUploading() const;
  bool isUploaded() const;
  bool isExecuting() const;
  bool isStopping() const;
  bool isCompleted() const;
  bool isFailed() const;
  bool isCancelled() const;
  bool isTerminal() const;
  bool isAssigned() const;
  bool isBusyForAssignment() const;
  bool isStartable() const;
  bool isStoppable() const;
  std::string statusLine() const;
};

struct MissionStartGateState
{
  std::string droneId = "unknown";
  bool hasMission = false;
  bool hasFlightGate = false;
  bool missionUploaded = false;
  bool canStart = false;
  bool canStop = false;
  std::string missionPhase = "idle";
  std::string startReason = "no-mission";
  std::string stopReason = "no-mission";

  static MissionStartGateState fromStates(const std::string& droneId,
                                          const std::optional<MissionState>& mission,
                                          const std::optional<FlightSafetyGateState>& flightGate);
  std::string statusLine() const;
};

struct MissionProgressState
{
  std::string taskId = "none";
  std::string phase = "idle";
  std::string assignment = "unknown";
  std::string completionObjective = "return-to-start";
  std::string drones = "none";
  uint64_t attempts = 0;
  uint64_t totalParts = 0;
  uint64_t completedParts = 0;
  uint64_t missingParts = 0;
  uint64_t compensatedParts = 0;
  bool returnHomePlanned = false;
  std::string completedPartIds = "none";
  std::string missingPartIds = "none";
  std::string compensatedPartIds = "none";
  std::string pendingPartIds = "none";

  bool isActive() const;
  bool needsCompensation() const;
  bool isComplete() const;
  bool isFailed() const;
  bool appliesToDrone(const std::string& droneId) const;
  std::string segmentStateForPart(const std::string& partId, const std::string& missionPhase = "idle") const;
  std::string statusLine() const;
};

struct MissionWaypoint
{
  double lat = 0.0;
  double lon = 0.0;

  std::string str() const;
};

struct MissionObject
{
  std::string missionId = "none";
  MissionState state;
  std::vector<MissionWaypoint> waypoints;
  std::vector<std::string> assignedDrones;
  MissionProgressState progress;

  static MissionObject fromFields(const Fields& fields, const std::string& fallbackMissionId = "none");
  Fields toFields() const;
  bool isKnown() const;
  bool hasAssignment(const std::string& droneId) const;
  size_t waypointCount() const;
  std::string statusLine() const;
};

struct MissionControlState
{
  bool uploadPending = false;
  bool startPending = false;
  bool stopPending = false;
  bool hasUploaded = false;
  bool hasExecuting = false;
  bool hasStopping = false;
  bool hasTerminal = false;
  bool hasProgress = false;
  bool progressActive = false;
  bool progressNeedsCompensation = false;
  bool progressComplete = false;
  bool progressFailed = false;
  bool canUpload = true;
  bool canStart = false;
  bool canStop = false;
  size_t startableCount = 0;
  size_t startEligibleCount = 0;
  size_t startBlockedCount = 0;
  std::string progressPhase = "idle";
  std::string phases = "none";
  std::string startEligible = "none";
  std::string startBlocked = "none";
  std::string uploadReason = "ok";
  std::string startReason = "no-uploaded-mission";
  std::string stopReason = "no-active-mission";

  static MissionControlState fromStates(const std::vector<MissionStartGateState>& missionGates,
                                        const std::optional<MissionProgressState>& progress,
                                        bool uploadPending,
                                        bool startPending,
                                        bool stopPending);
  std::string statusLine() const;
};

struct SelectedActionState
{
  std::string selectedDrone = "unknown";
  FlightActionControlState flight;
  MissionControlState mission;
  bool manualMode = false;
  bool manualInputActive = false;
  bool emergencyStopAvailable = false;

  static SelectedActionState fromStates(const std::string& selectedDrone,
                                        const FlightActionControlState& flight,
                                        const MissionControlState& mission,
                                        bool manualMode,
                                        bool manualInputActive);
  std::string statusLine() const;
};

struct MissionPart;

struct DroneListRowState
{
  std::string droneId;
  bool selected = false;
  bool hasTelemetry = false;
  bool hasReadiness = false;
  bool hasMission = false;
  bool hasVideo = false;
  bool hasCommand = false;
  bool hasSafety = false;
  bool hasMissionProgress = false;
  bool hasVideoAdaptive = false;
  std::string readiness = "unknown";
  std::string armed = "unknown";
  std::string gps = "unknown";
  std::string battery = "unknown";
  std::string mission = "idle";
  std::string missionProgress = "idle";
  std::string missionPartId = "none";
  std::string missionSegmentState = "unknown";
  std::string video = "unknown";
  std::string videoAdaptive = "unknown";
  std::string command = "none";
  std::string safety = "unknown";
  std::string serviceCamera = "unknown";
  std::string serviceMavlink = "unknown";
  std::string serviceMission = "unknown";
  std::string serviceRecording = "unknown";
  std::string serviceRepo = "unknown";
  std::string rowText;

  static DroneListRowState fromStates(const std::string& droneId,
                                      bool selected,
                                      const std::optional<TelemetryState>& telemetry,
                                      const std::optional<ReadinessState>& readiness,
                                      const std::optional<MissionState>& mission,
                                      const std::optional<VideoState>& video,
                                      const std::optional<VideoAdaptiveState>& videoAdaptive,
                                      const std::optional<FlightCommandState>& command,
                                      const std::optional<SafetyState>& safety,
                                      const std::optional<MissionProgressState>& progress,
                                      const std::optional<MissionPart>& missionPart,
                                      const std::string& cameraService = "unknown",
                                      const std::string& mavlinkService = "unknown",
                                      const std::string& missionService = "unknown",
                                      const std::string& recordingService = "unknown",
                                      const std::string& repoService = "unknown");

  static DroneListRowState fromStates(const std::string& droneId,
                                      bool selected,
                                      const std::optional<TelemetryState>& telemetry,
                                      const std::optional<ReadinessState>& readiness,
                                      const std::optional<MissionState>& mission,
                                      const std::optional<VideoState>& video,
                                      const std::optional<VideoAdaptiveState>& videoAdaptive,
                                      const std::optional<FlightCommandState>& command,
                                      const std::optional<SafetyState>& safety,
                                      const std::optional<MissionProgressState>& progress,
                                      const std::string& cameraService = "unknown",
                                      const std::string& mavlinkService = "unknown",
                                      const std::string& missionService = "unknown",
                                      const std::string& recordingService = "unknown",
                                      const std::string& repoService = "unknown");
};

struct MissionPart
{
  std::string id;
  std::string role;
  std::string assignedDrone;
  std::string completedBy;
  std::vector<MissionWaypoint> waypoints;
  int attempt = 0;
  bool done = false;
  bool returnHomePlanned = false;

  MissionWaypoint firstWaypointOr(MissionWaypoint fallback) const;
  std::vector<std::string> waypointStrings() const;
  std::string waypointText() const;
  std::string statusLine() const;
};

struct MissionPlan
{
  std::string taskId;
  std::string assignment = "clustered-waypoints-return-to-start";
  std::string completionObjective = "return-to-start";
  std::vector<MissionPart> parts;
  bool returnHomePlanned = false;

  std::string droneList() const;
  std::string statusLine() const;
};

struct SelectedDroneSummaryState
{
  std::string selectedDrone = "unknown";
  bool hasTelemetry = false;
  std::string readiness = "unknown";
  std::string missionPhase = "unknown";
  std::string missionProgressPhase = "unknown";
  std::string missionSegmentState = "unknown";
  std::string missionPlanTask = "none";
  std::string missionPartId = "none";
  uint64_t missionPartWaypoints = 0;
  std::string videoStatus = "unknown";
  std::string videoAdaptive = "unknown";
  std::string linkState = "unknown";
  bool safetyAttention = false;
  bool canArm = false;
  bool canTakeoff = false;
  bool canLand = false;
  bool canManualControl = false;
  bool canControlPanel = false;
  std::string armReason = "unknown";
  std::string takeoffReason = "unknown";
  std::string landReason = "unknown";
  std::string manualControlReason = "unknown";
  std::string controlPanelReason = "unknown";

  static SelectedDroneSummaryState fromStates(const std::string& selectedDrone,
                                              const std::optional<TelemetryState>& telemetry,
                                              const std::optional<ReadinessState>& readiness,
                                              const std::optional<MissionState>& mission,
                                              const std::optional<MissionPlan>& missionPlan,
                                              const std::optional<MissionPart>& missionPart,
                                              const std::optional<MissionProgressState>& missionProgress,
                                              const std::optional<VideoState>& video,
                                              const std::optional<VideoAdaptiveState>& videoAdaptive,
                                              const std::optional<SafetyState>& safety);
  std::string statusLine() const;
};

struct UavFunctionalityState
{
  std::string missionEditor = "missing";
  std::string perDroneMissionReview = "missing";
  std::string persistentMissionFiles = "missing";
  std::string recordingLogBrowsing = "missing";
  std::string parameterStatusInspection = "missing";
  std::string objectDetectionDisplay = "missing";
  std::string multiDroneServiceSelection = "missing";

  static UavFunctionalityState fromFields(const Fields& fields);
  static UavFunctionalityState fromStates(const std::optional<MissionPlan>& missionPlan,
                                          const std::optional<MissionPart>& selectedMissionPart,
                                          const std::optional<RecordingDataProductState>& recording,
                                          const std::optional<TelemetryState>& telemetry,
                                          bool objectDetectionServiceAvailable,
                                          size_t droneCount);
  Fields toFields() const;
  size_t implementedCapabilityCount() const;
  std::string missingOrLimitedCapabilities() const;
  std::string statusLine() const;
};

struct UavPracticalityState
{
  std::string preflightSummary = "missing";
  std::string hardwareCompatibilityNotes = "missing";
  std::string cameraDiagnostics = "missing";
  std::string flightControllerDiagnostics = "missing";
  std::string configValidation = "missing";
  std::string identityCertificateGuidance = "missing";
  std::string operatorWorkflowGuidance = "missing";

  static UavPracticalityState fromFields(const Fields& fields);
  static UavPracticalityState fromStates(const std::optional<TelemetryState>& telemetry,
                                         const std::optional<ReadinessState>& readiness,
                                         bool hasPreflightTool,
                                         bool hasRuntimeConfig,
                                         bool hasReleaseManual);
  Fields toFields() const;
  size_t practicalCapabilityCount() const;
  std::string missingOrLimitedCapabilities() const;
  std::string statusLine() const;
};

struct UavStabilityState
{
  std::string commandTimeoutHandling = "missing";
  std::string stopVideoIdempotence = "missing";
  std::string streamSessionGuard = "missing";
  std::string frameSequenceGuard = "missing";
  std::string adaptiveVideoPressure = "missing";
  std::string telemetryFreshness = "missing";
  std::string manualNeutralFallback = "missing";
  std::string longDurationProfiles = "missing";

  static UavStabilityState fromFields(const Fields& fields);
  static UavStabilityState fromStates(const std::optional<FlightCommandState>& command,
                                      const std::optional<VideoState>& video,
                                      const std::optional<VideoAdaptiveState>& videoAdaptive,
                                      const std::optional<TelemetryState>& telemetry,
                                      const std::optional<SafetyState>& safety,
                                      bool stopVideoGuardEnabled,
                                      bool longDurationProfilesDocumented);
  Fields toFields() const;
  size_t stableCapabilityCount() const;
  std::string missingOrLimitedCapabilities() const;
  std::string statusLine() const;
};

struct MissionPlanDocument
{
  std::string schema = "ndnsf-uav-mission-plan-v2";
  std::string planId = "none";
  std::string displayName = "untitled";
  std::string operatorId = "unknown";
  uint64_t createdMs = 0;
  uint64_t updatedMs = 0;
  MissionPlan plan;
  std::vector<MissionWaypoint> geofence;
  std::vector<MissionWaypoint> rallyPoints;
  Fields metadata;

  static MissionPlanDocument fromPlan(const MissionPlan& plan,
                                      const std::string& planId,
                                      const std::string& displayName,
                                      const std::string& operatorId,
                                      uint64_t nowMs = 0);
  static MissionPlanDocument fromFields(const Fields& fields);
  Fields toFields() const;
  bool isSaveable() const;
  bool hasFenceOrRally() const;
  std::string statusLine() const;
};

void
saveMissionPlanDocument(const MissionPlanDocument& document, const std::string& path);

MissionPlanDocument
loadMissionPlanDocument(const std::string& path);

struct UavDataProductCatalogState
{
  uint64_t repoObjects = 0;
  uint64_t recordingProducts = 0;
  uint64_t telemetryLogProducts = 0;
  uint64_t detectionProducts = 0;
  uint64_t missionLogProducts = 0;
  uint64_t totalBytes = 0;
  std::string sourceRepo = "unknown";
  std::string latestProductType = "none";
  std::string latestObjectPrefix = "none";
  std::string latestMissionId = "none";
  uint64_t updatedMs = 0;

  static UavDataProductCatalogState fromFields(const Fields& fields);
  static UavDataProductCatalogState fromRecording(const RecordingDataProductState& recording);
  static UavDataProductCatalogState fromCatalogProductFields(const std::vector<Fields>& entries,
                                                            const std::string& sourceRepo = "unknown",
                                                            uint64_t updatedMs = 0);
  Fields toFields() const;
  uint64_t totalProducts() const;
  bool hasQueryableProducts() const;
  std::string statusLine() const;
};

struct VehicleParameterSnapshot
{
  std::string droneId = "unknown";
  std::string source = "unknown";
  std::string firmware = "unknown";
  std::string vehicleType = "unknown";
  std::string flightModes = "unknown";
  uint64_t parameterCount = 0;
  uint64_t completePercent = 0;
  uint64_t updatedMs = 0;
  Fields parameters;

  static VehicleParameterSnapshot fromFields(const Fields& fields);
  Fields toFields(bool includeParameters = true) const;
  bool isUsable() const;
  std::string statusLine() const;
};

struct VehicleParameterEditRequest
{
  std::string requestId = "parameter-edit-request";
  std::string operatorId = "unknown";
  std::string droneId = "unknown";
  std::string parameterName;
  std::string expectedValue;
  std::string requestedValue;
  std::string valueType = "unknown";
  uint64_t targetSystem = 1;
  uint64_t targetComponent = 1;
  bool dryRun = false;
  uint64_t requestedMs = 0;

  static VehicleParameterEditRequest fromFields(const Fields& fields);
  Fields toFields() const;
  bool isValid(std::string& reason) const;
  std::string statusLine() const;
};

struct VehicleParameterEditResult
{
  std::string requestId = "parameter-edit-request";
  std::string droneId = "unknown";
  std::string parameterName;
  std::string valueType = "unknown";
  bool accepted = false;
  bool applied = false;
  bool verified = false;
  std::string reason = "unknown";
  std::string previousValue;
  std::string requestedValue;
  std::string verifiedValue;
  uint64_t updatedMs = 0;

  static VehicleParameterEditResult fromFields(const Fields& fields);
  Fields toFields() const;
  bool successful() const;
  std::string statusLine() const;
};

struct PreflightCheckItem
{
  std::string checkId = "unknown";
  std::string droneId = "unknown";
  std::string label = "unknown";
  std::string category = "general";
  std::string status = "pending";
  std::string reason = "not-evaluated";
  bool blocking = true;
  uint64_t order = 0;
  uint64_t updatedMs = 0;

  static PreflightCheckItem fromFields(const Fields& fields);
  Fields toFields() const;
  bool isPass() const;
  bool isBlockingFailure() const;
  std::string statusLine() const;
};

struct MavlinkMessageSummary
{
  std::string messageName = "UNKNOWN";
  uint64_t messageId = 0;
  uint64_t systemId = 0;
  uint64_t componentId = 0;
  uint64_t count = 0;
  std::string rateHz = "0";
  uint64_t lastSeenMs = 0;

  static MavlinkMessageSummary fromFields(const Fields& fields, const std::string& prefix = "");
  Fields toFields(const std::string& prefix = "") const;
  bool isActive(uint64_t nowMs = 0, uint64_t staleAfterMs = 3000) const;
  std::string statusLine() const;
};

struct UavAnalyzeSnapshot
{
  std::string droneId = "unknown";
  std::string linkState = "unknown";
  std::string flightMode = "unknown";
  std::string missionPhase = "unknown";
  std::string videoState = "unknown";
  std::string parameterCacheStatus = "unknown";
  uint64_t updatedMs = 0;
  std::vector<MavlinkMessageSummary> messages;

  static UavAnalyzeSnapshot fromFields(const Fields& fields);
  Fields toFields() const;
  uint64_t activeMessageCount(uint64_t nowMs = 0, uint64_t staleAfterMs = 3000) const;
  std::string statusLine() const;
};

struct UavOperatorDashboardSnapshot
{
  std::string droneId = "unknown";
  std::string telemetryFreshness = "unknown";
  std::string readiness = "unknown";
  std::string readinessReason = "unknown";
  std::string linkState = "unknown";
  std::string flightMode = "unknown";
  std::string missionPhase = "unknown";
  std::string videoState = "unknown";
  std::string parameterCacheStatus = "unknown";
  uint64_t parameterCount = 0;
  uint64_t preflightTotal = 0;
  uint64_t preflightBlockingFailures = 0;
  uint64_t mavlinkMessageCount = 0;
  uint64_t activeMavlinkMessageCount = 0;
  bool canArm = false;
  bool canTakeoff = false;
  bool canLand = false;
  bool canManualControl = false;
  bool canEmergencyStop = false;
  uint64_t updatedMs = 0;

  static UavOperatorDashboardSnapshot fromFields(const Fields& fields);
  Fields toFields() const;
  bool operatorReady() const;
  std::string statusLine() const;
};

struct OperatorAuthorityLease
{
  std::string leaseId = "none";
  std::string operatorId = "unknown";
  std::string droneId = "unknown";
  std::string scope = "monitor";
  uint64_t issuedMs = 0;
  uint64_t expiresMs = 0;
  bool revoked = false;

  static OperatorAuthorityLease fromFields(const Fields& fields);
  Fields toFields() const;
  bool isFresh(uint64_t nowMs = 0) const;
  bool allowsCommand(const std::string& targetDrone,
                     const std::string& commandName,
                     uint64_t nowMs,
                     std::string& reason) const;
  std::string statusLine() const;
};

struct OperatorAuthorityLeaseRequest
{
  std::string requestId = "lease-request";
  std::string operatorId = "unknown";
  std::string droneId = "all";
  std::string scope = "monitor";
  uint64_t ttlMs = 0;
  uint64_t requestedMs = 0;

  static OperatorAuthorityLeaseRequest fromFields(const Fields& fields);
  Fields toFields() const;
  bool isValid(std::string& reason) const;
  std::string statusLine() const;
};

MissionPlan
buildPatrolMissionPlan(const std::string& taskId,
                       double centerLat,
                       double centerLon,
                       double sideMeters,
                       const std::vector<std::string>& droneIds,
                       const std::vector<MissionWaypoint>& routeWaypoints = {},
                       const std::map<std::string, MissionWaypoint>& departurePoints = {});

ndn_service_framework::ServiceProvider::ServiceOperationStatus
toServiceOperationStatus(const FlightCommandState& command,
                         const ndn::Name& serviceName = ndn::Name(),
                         const ndn::Name& providerName = ndn::Name(),
                         const ndn::Name& requestId = ndn::Name());

ndn_service_framework::ServiceProvider::ServiceOperationStatus
toServiceOperationStatus(const RecordingDataProductState& recording,
                         const ndn::Name& serviceName = ndn::Name(),
                         const ndn::Name& providerName = ndn::Name(),
                         const ndn::Name& requestId = ndn::Name());

ndn_service_framework::ServiceProvider::ServiceOperationStatus
toServiceOperationStatus(const MissionState& mission,
                         const ndn::Name& serviceName = ndn::Name(),
                         const ndn::Name& providerName = ndn::Name(),
                         const ndn::Name& requestId = ndn::Name());

ndn_service_framework::ServiceProvider::ServiceOperationStatus
toServiceOperationStatus(const MissionProgressState& progress,
                         const ndn::Name& serviceName = ndn::Name(),
                         const ndn::Name& providerName = ndn::Name(),
                         const ndn::Name& requestId = ndn::Name());

uint64_t
nowMilliseconds();

std::string
encodeFields(const Fields& fields);

Fields
decodeFields(const std::string& payload);

std::string
encodeVideoStreamDescriptor(const VideoStreamDescriptor& descriptor);

VideoStreamDescriptor
decodeVideoStreamDescriptorStrict(const std::string& payload,
                                  const ndn::Name& expectedProvider,
                                  const ndn::Name& verifiedProvider,
                                  const ndn::Name& expectedService,
                                  const ndn::Name& responseService);

UavVideoDataName
makeUavVideoDataName(const VideoStreamDescriptor& descriptor,
                     const VideoPacket& packet);

ndn_service_framework::StreamNameMapResolverConfig
makeUavStreamNameMapResolverConfig(const VideoStreamDescriptor& descriptor);

ndn_service_framework::StreamNameMapCheckpoint
makeUavStreamNameMapCheckpoint(const VideoStreamDescriptor& descriptor);

ndn::Buffer
deriveUavVideoNonce(const ndn::Buffer& nonceSalt,
                    ndn_service_framework::StreamCursor cursor);

UavVideoAad
makeUavVideoAad(const VideoStreamDescriptor& descriptor,
                const UavVideoDataName& binding);

ndn_service_framework::HybridMessageEnvelope
decodeUavVideoEnvelopeStrict(const ndn::Buffer& wire,
                             const VideoStreamDescriptor& descriptor,
                             const UavVideoDataName& binding);

ndn::Buffer
protectUavVideoPacket(const VideoStreamDescriptor& descriptor,
                      const UavVideoDataName& binding,
                      const VideoPacket& packet,
                      UavVideoNonceUseGuard& nonceGuard);

VideoPacket
unprotectUavVideoPacket(const VideoStreamDescriptor& descriptor,
                        const UavVideoDataName& binding,
                        const ndn::Name& verifiedProvider,
                        const ndn::Buffer& wire);

Fields
loadKeyValueConfig(const std::string& path);

std::vector<uint8_t>
encodeVideoPacket(const VideoPacket& packet);

VideoPacket
decodeVideoPacket(const std::vector<uint8_t>& payload);

ndn_service_framework::StreamChunk
videoPacketToStreamChunk(const VideoPacket& packet);

VideoPacket
streamChunkToVideoPacket(const ndn_service_framework::StreamChunk& chunk);

/**
 * Legacy target-system mapping used by ground-station operator commands.
 *
 * Single letters map as A=1..Z=26 (and a=1..z=26), numeric identifiers are
 * passed through, and an unknown identifier keeps the historical fallback "1".
 */
std::string
mavlinkTargetSystemForDrone(const std::string& droneId);

/**
 * Resolve the MAVLink target system for a mission assignment.
 *
 * A missing explicit address is resolved from the local drone identifier using
 * the same letter/numeric mapping, restricted to numeric 1..255.  An explicit
 * address must be a numeric value in that range and equal the local mapping.
 * Returns no value for an unknown local identifier, an invalid or
 * out-of-range explicit address, or a mismatch, and sets reason accordingly.
 */
std::optional<uint8_t>
resolveMavlinkMissionTargetSystem(const std::string& droneId,
                                  const std::string& explicitTargetSystem,
                                  std::string* reason = nullptr);

std::vector<uint8_t>
buildMockMavlinkFrame(const std::string& commandName, const Fields& params);

std::vector<uint8_t>
buildMavlinkHeartbeatFrame(const Fields& params = {});

std::vector<uint8_t>
buildMavlinkParamSetFrame(const std::string& paramName, float value,
                          uint8_t paramType, const Fields& params = {});

/** Validate a MAVLink 1 or 2 frame checksum. This does not authenticate signatures. */
bool
hasValidMavlinkCrc(const uint8_t* frame, size_t length, uint8_t extra);

std::vector<uint8_t>
buildMavlinkMissionRequestListFrame(const Fields& params = {});

std::vector<uint8_t>
buildMavlinkMissionAckFrame(const Fields& params = {});

std::vector<uint8_t>
buildMavlinkMissionCountFrame(uint16_t count, const Fields& params = {});

std::vector<uint8_t>
buildMavlinkMissionClearAllFrame(const Fields& params = {});

std::vector<uint8_t>
buildMavlinkMissionItemIntFrame(uint16_t seq, double latitude, double longitude,
                                float altitudeM, bool current,
                                const Fields& params = {});

std::vector<uint8_t>
buildMockJpeg(const std::string& droneId, const std::string& frameId);

std::string
hexEncode(const std::vector<uint8_t>& value);

std::vector<uint8_t>
hexDecode(const std::string& value);

std::string
makeMavlinkCommandPayload(const std::string& commandName,
                          const std::string& missionId,
                          const Fields& params);

std::string
makeMissionPayload(const std::string& missionId,
                   const std::string& role,
                   const std::string& area,
                   const std::vector<std::string>& waypoints,
                   bool captureRequired,
                   const std::string& objectDetectionService = "/UAV/GS/ObjectDetection");

Fields
makeVideoStartFields(uint64_t fps, uint64_t requestedBitrateKbps,
                     uint64_t requestedFrameWidth, uint64_t fecParityShards);

uint64_t
parseVideoFecParityShards(const Fields& fields, uint64_t fallback = 1);

std::string
fieldOr(const Fields& fields, const std::string& key, const std::string& fallback);

} // namespace ndnsf::examples::uav

#endif // NDNSF_EXAMPLES_UAV_PROTOCOL_HPP
