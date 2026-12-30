#include "NDNSF-UAV-APP/drone/UavCollaborationParticipant.hpp"
#include "NDNSF-UAV-APP/ground-station/uav-tracking-panel.hpp"
#include "NDNSF-UAV-APP/shared/uav-gtk-runtime.hpp"
#include "tests/fixtures/uav-tracking-core-flow.hpp"
#include "ndn-service-framework/utils.hpp"

#include <future>

namespace {

std::unique_ptr<Gtk::Main> trackingGtkRuntime;

/** Test-owned observation of the LocalMock User's publication boundary. */
struct SyncRequestPublication
{
  mutable std::mutex mutex;
  size_t count = 0;
  size_t selectionCount = 0;
  ndn::Name requestId;
  ndn::Name service;
  std::string payload;
  std::string userToken;

  size_t
  publicationCount() const
  {
    std::lock_guard<std::mutex> guard(mutex);
    return count;
  }

  ndn::Name
  publishedRequestId() const
  {
    std::lock_guard<std::mutex> guard(mutex);
    return requestId;
  }

  size_t
  publishedSelectionCount() const
  {
    std::lock_guard<std::mutex> guard(mutex);
    return selectionCount;
  }
};

struct TrackingGtkProcessFixture
{
  ~TrackingGtkProcessFixture()
  {
    // Fontconfig finalization is process-wide and prohibits later GTK work.
    if (trackingGtkRuntime) {
      trackingGtkRuntime.reset();
      // Boost has already left the last test case during global teardown.
      if (!ndnsf::examples::uav::finishUavGtkRuntime()) {
        std::cerr << "GTK process resources did not drain" << std::endl;
        std::abort();
      }
    }
  }
};

BOOST_GLOBAL_FIXTURE(TrackingGtkProcessFixture);

#include "NDNSF-UAV-APP/ground-station/GroundStationWindow.inc.hpp"

struct GroundStationTrackingPanelTestAccess
{
  static bool allDrawn(const GroundStationTrackingPanel& panel)
  {
    return panel.m_bundle && std::all_of(panel.m_drawn.begin(), panel.m_drawn.end(),
                                        [] (bool value) { return value; });
  }

  static void clickCancel(GroundStationTrackingPanel& panel)
  {
    gtk_button_clicked(panel.m_cancel.gobj());
  }
};

struct GroundStationWindowTestAccess
{
  static std::vector<std::string>
  startCandidates(const GroundStationWindow& window)
  {
    return window.missionStartEligibleDrones();
  }

  static bool trackingDrawn(const GroundStationWindow& window)
  {
    return window.m_tabs.get_current_page() == 1 && window.m_trackingPanel &&
      window.m_trackingPanel->get_mapped() &&
      GroundStationTrackingPanelTestAccess::allDrawn(*window.m_trackingPanel);
  }

  static size_t telemetryPollCount(const GroundStationWindow& window)
  {
    return window.m_telemetryPollIndex;
  }

  static sigc::connection telemetryPoll(const GroundStationWindow& window)
  {
    return window.m_telemetryPoll;
  }
};

void
pumpTrackingGtk()
{
  for (size_t i = 0; i < 64 && g_main_context_pending(nullptr); ++i) {
    g_main_context_iteration(nullptr, false);
  }
}

/** Test-only borrowing seam; public commands retain production admission and authority. */
struct GroundStationTrackingTestAccess
{
  static std::string
  incidentPlan(const UavIncidentCoordinator& coordinator, const ndn::Name& detector,
               const UavEvidenceReference& input, const std::string& model,
               const std::string& modelDigest)
  {
    return GroundStationServiceContainer::incidentPlanDigest(
      coordinator.job(), detector, input, model, modelDigest);
  }

  static void
  deliverIncident(UavIncidentCoordinator& coordinator, const UavIncidentRecord& incident,
                  const Fields& fields, bool success)
  {
    ndn_service_framework::ResponseMessage response;
    response.setStatus(success);
    response.setPayload(bufferFromString(encodeFields(fields)));
    GroundStationServiceContainer::handleIncidentResponse(
      coordinator, incident, incident.evidence.front(), response);
  }

  static void
  pollWithoutGrants(GroundStationServiceContainer& runtime, ndn::Face& face,
                    const std::string& droneId)
  {
    if (!runtime.m_user) {
      runtime.m_user = std::make_unique<ndn_service_framework::ServiceUser>(
        ndn_service_framework::ServiceUser::LocalMockTag{}, face,
        runtime.m_config.groupPrefix, runtime.m_gsCert,
        runtime.m_controllerCert, runtime.m_config.trustSchema);
      runtime.m_user->setHandlerThreads(0);
    }
    auto& io = runtime.m_face.getIoContext();
    io.restart();
    runtime.requestTelemetryStatusForDrone(droneId);
    BOOST_REQUIRE_EQUAL(runtime.m_telemetryInFlightDrones.count(droneId), 1U);
    runtime.requestTelemetryStatusForDrone(droneId);
    io.poll();
    BOOST_CHECK_EQUAL(runtime.m_telemetryInFlightDrones.count(droneId), 0U);
  }

  static bool
  uploaded(GroundStationServiceContainer& runtime, const Fields& fields, const MissionPart& part)
  {
    return runtime.confirmsDirectUpload(fields, MissionState::fromFields(fields),
                                        droneProvider(runtime, part.assignedDrone), "patrol",
                                        part.id, std::to_string(part.attempt), part.waypoints.size());
  }

  static Fields
  singleUpload(const SyncRequestPublication& publication, const std::string& detail)
  {
    std::lock_guard<std::mutex> guard(publication.mutex);
    const auto request = decodeFields(publication.payload);
    return {{"drone_id", "UAV1"}, {"mission_phase", "uploaded"}, {"accepted", "true"},
            {"mission_id", request.at("mission_id")}, {"part_id", "single"}, {"attempt_id", "1"},
            {"mission_transport", "mavlink-command-long-waypoints"}, {"mission_detail", detail},
            {"waypoints_forwarded", "4"}, {"waypoint_acks_accepted", "4"}};
  }

  static bool
  recovered(GroundStationServiceContainer& runtime, const Fields& fields, const MissionPart& part)
  {
    return runtime.confirmsOriginalUpload(MissionState::fromFields(fields), "patrol", part);
  }

  static bool
  preUploadRefusal(const Fields& fields, const MissionPart& part)
  {
    return GroundStationServiceContainer::isPreUploadRefusal(fields, "patrol", part);
  }

  static void
  checkPatrolCancellation(GroundStationServiceContainer& runtime)
  {
    BOOST_REQUIRE(runtime.reservePatrolTask("pending"));
    BOOST_CHECK(!runtime.reservePatrolTask("overlap"));
    BOOST_CHECK(runtime.stopPatrol().empty());
    BOOST_CHECK(runtime.m_patrolCancelRequested);
    runtime.releasePatrolTask();
    BOOST_CHECK(!runtime.activePatrolMissionId());
    BOOST_REQUIRE(runtime.reservePatrolTask("next"));
    BOOST_CHECK(!runtime.m_patrolCancelRequested);
    BOOST_CHECK(!runtime.cancelPatrolMission("pending"));
    runtime.releasePatrolTask();
  }

  static bool
  confirmPatrol(GroundStationServiceContainer& runtime, const std::string& second,
                bool cancelBeforeConfirmation = false)
  {
    BOOST_REQUIRE(runtime.reservePatrolTask("patrol"));
    auto release = ndn::make_scope_exit([&runtime] { runtime.releasePatrolTask(); });
    if (cancelBeforeConfirmation) {
      BOOST_CHECK(runtime.stopPatrol().empty());
    }
    std::map<std::string, MissionPart> parts;
    parts["p1"].completedBy = "UAV1";
    parts["p1"].attempt = 2;
    parts["p2"].completedBy = second;
    parts["p2"].attempt = 1;
    parts["p1"].done = parts["p2"].done = true;
    BOOST_CHECK(!runtime.confirmAssignments("previous", parts));
    return runtime.confirmAssignments("patrol", parts);
  }

  static void
  reportMission(GroundStationServiceContainer& runtime, const MissionState& mission)
  {
    TelemetryState telemetry;
    telemetry.droneId = mission.droneId;
    telemetry.timestampMs = nowMilliseconds();
    runtime.updateDroneState(telemetry, mission);
    ReadinessState ready;
    ready.droneId = mission.droneId;
    ready.heartbeatSeen = ready.flightControllerReady = ready.gpsReady = "true";
    ready.ekfReady = ready.batteryReady = "true";
    ready.armed = "false";
    ready.mode = "STANDBY";
    ready.landedStateName = "on-ground";
    ready.readiness = "ready";
    ready.readinessReason = "ok";
    runtime.injectReadinessStateForTest(ready);
  }

  static void
  attach(GroundStationServiceContainer& runtime, ndn_service_framework::ServiceUser& user,
         ndn::Face& face)
  {
    runtime.installTrackingOwner(user, face);
    runtime.m_containerReady = true;
  }

  static void
  failRuntime(GroundStationServiceContainer& runtime)
  {
    runtime.handleRuntimeFailure("test startup failure after owner installation");
  }

  static std::optional<MissionWaypoint>
  departurePoint(GroundStationServiceContainer& runtime, const std::string& droneId)
  {
    return runtime.cachedDeparturePointForDrone(droneId);
  }

  static std::optional<MissionWaypoint>
  resolveDeparturePoint(GroundStationServiceContainer& runtime, const std::string& droneId)
  {
    return runtime.resolveDeparturePointForDrone(droneId, std::chrono::milliseconds(900));
  }

  static void
  storeTelemetry(GroundStationServiceContainer& runtime, const std::string& droneId,
                 const TelemetryState& telemetry)
  {
    std::lock_guard<std::mutex> guard(runtime.m_telemetryMutex);
    runtime.m_telemetryByDrone[droneId] = telemetry;
  }

  static bool
  ownedFaceStopped(const GroundStationServiceContainer& runtime)
  {
    return const_cast<ndn::Face&>(runtime.m_face).getIoContext().stopped();
  }

  /** Bind an approved LocalMock requester to the runtime's own Face. */
  static void
  installLocalUser(GroundStationServiceContainer& runtime, ndn::Face& face,
                   const std::vector<std::pair<ndn::Name, ndn::Name>>& permissions,
                   const std::shared_ptr<SyncRequestPublication>& publication = nullptr,
                   const ndn::security::Certificate* authority = nullptr)
  {
    runtime.m_user = std::make_unique<ndn_service_framework::ServiceUser>(
      ndn_service_framework::ServiceUser::LocalMockTag{}, face,
      runtime.m_config.groupPrefix, runtime.m_gsCert,
      authority ? *authority : runtime.m_controllerCert,
      runtime.m_config.trustSchema);
    runtime.m_user->setHandlerThreads(0);
    runtime.m_user->setUseTokens(false);
    // Each response replaces the entire permission set, including earlier providers.
    ndn_service_framework::PermissionResponse response;
    response.setTargetIdentity(runtime.m_gsCert.getIdentity().toUri());
    response.setPermissionKind(ndn_service_framework::tlv::UserPermission);
    response.setPolicyEpoch(1);
    for (const auto& [provider, service] : permissions) {
      ndn_service_framework::PermissionEntry entry;
      entry.setProviderName(provider.toUri());
      entry.setServiceName(service.toUri());
      entry.setToken("");
      entry.setTtl(0);
      entry.setVersion(1);
      response.addEntry(entry);
    }
    if (!permissions.empty()) {
      runtime.m_user->applyPermissionResponse(response);
    }
    if (publication) {
      runtime.m_user->setRequestPublisher(
        [publication](const ndn::Name& requestId, const ndn::Name&,
                      const std::vector<ndn::Name>&, const ndn::Name& serviceName,
                      const ndn_service_framework::RequestMessage& requestMessage,
                      size_t) {
          const auto payload = requestMessage.getPayload();
          std::lock_guard<std::mutex> guard(publication->mutex);
          ++publication->count;
          publication->requestId = requestId;
          publication->service = serviceName;
          publication->payload.assign(reinterpret_cast<const char*>(payload.data()),
                                      payload.size());
          publication->userToken = requestMessage.getUserToken();
        });
      runtime.m_user->setLocalPublicationHandler(
        [publication](const ndn::Name&, const ndn::Buffer&) {
          std::lock_guard<std::mutex> guard(publication->mutex);
          ++publication->selectionCount;
        });
    }
    runtime.m_containerReady = true;
  }

  /** Release the test-owned requester before the fixture tears down the face. */
  static void
  clearLocalUser(GroundStationServiceContainer& runtime)
  {
    runtime.m_user.reset();
    runtime.m_containerReady = false;
  }

  static ndn_service_framework::ServiceUser&
  installIncidentUser(GroundStationServiceContainer& runtime,
                      ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
                      const ndn::Name& scout, const ndn::Name& detector,
                      const std::shared_ptr<SyncRequestPublication>& publication)
  {
    const auto& service = runtime.m_config.serviceIncidentAnalyze;
    // The LocalMock constructor still fetches signed NAC parameters. Use the
    // fixture's Authority and the same Face that forwards Interests to it.
    const auto authority = environment.keyChain().getPib()
      .getIdentity(environment.profile().attributeAuthority).getDefaultKey().getDefaultCertificate();
    installLocalUser(runtime, environment.userFace(), {{scout, service}, {detector, service}},
                     publication, &authority);
    runtime.m_ackTimeoutMs = 100;
    runtime.m_missionSession = UavMissionSession::create(
      "mission", runtime.m_config.groundStationIdentity, 60000, 16);
    BOOST_REQUIRE(runtime.m_missionSession->start());
    return *runtime.m_user;
  }

  static std::shared_ptr<UavIncidentCoordinator>
  queueIncident(GroundStationServiceContainer& runtime, const UavIncidentRecord& incident)
  {
    BOOST_REQUIRE(runtime.m_missionSession->recordIncident(incident));
    std::string reason;
    BOOST_REQUIRE_MESSAGE(runtime.beginIncidentAnalysis(incident, &reason), reason);
    return runtime.m_incidentCoordinator;
  }

  static ndn::Name
  droneProvider(GroundStationServiceContainer& runtime, const std::string& droneId)
  {
    return droneIdentity(runtime.m_config, droneId);
  }

  /** Run only the runtime Face queue; the borrowed tracking Face stays idle. */
  static bool
  pumpOwnFace(GroundStationServiceContainer& runtime, const std::function<bool()>& done,
              std::chrono::milliseconds limit)
  {
    auto& io = runtime.m_face.getIoContext();
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!done() && std::chrono::steady_clock::now() < deadline) {
      io.restart();
      io.run_for(std::chrono::milliseconds(1));
    }
    return done();
  }

  static void
  drainOwnFace(GroundStationServiceContainer& runtime)
  {
    auto& io = runtime.m_face.getIoContext();
    io.restart();
    io.poll();
  }

  static bool
  mavlinkCommandInFlight(GroundStationServiceContainer& runtime)
  {
    return runtime.m_mavlinkCommandInFlight.load();
  }

  static bool
  deliverAck(GroundStationServiceContainer& runtime, const ndn::Name& requestId,
             const ndn::Name& provider, const ndn::Name& service,
             const Fields& fields, const std::string& userToken)
  {
    ndn_service_framework::RequestAckMessage ack;
    ack.setStatus(true);
    ack.setMessage("drone ready");
    ack.setUserToken(userToken);
    ack.setProviderToken("station-test-token");
    const auto text = encodeFields(fields);
    ndn::Buffer payload(reinterpret_cast<const uint8_t*>(text.data()),
                        reinterpret_cast<const uint8_t*>(text.data()) + text.size());
    ack.setPayload(payload, payload.size());
    const auto ackName = ndn_service_framework::makeRequestAckNameV2(
      provider, runtime.m_user->getName(), service, requestId);
    return runtime.m_user->handleRequestAckByName(ackName, ack);
  }

  static bool
  deliverResponse(GroundStationServiceContainer& runtime, const ndn::Name& requestId,
                  const ndn::Name& provider, const Fields& fields)
  {
    ndn_service_framework::ResponseMessage response;
    response.setStatus(true);
    const auto text = encodeFields(fields);
    auto payload = ndn::Buffer(reinterpret_cast<const uint8_t*>(text.data()),
                               reinterpret_cast<const uint8_t*>(text.data()) + text.size());
    response.setPayload(std::move(payload));
    return runtime.m_user->handleDecryptedResponse(requestId, provider, response);
  }
};

} // namespace

namespace ndnsf::test {
using namespace tracking_flow;

struct MainAppTrackingFixture : JobFlowFixture
{
  explicit MainAppTrackingFixture(int commandTimeoutMs = 10000)
    : JobFlowFixture(true, {UavRuntimeConfig{}.serviceTelemetryStatus})
  {
    stopAndDrainJob();
    releaseCompute->store(false);
    releaseSource->store(false);
    UavRuntimeConfig config;
    config.trustSchema = environment->profile().trustSchemaPath;
    config.groupPrefix = ndn::Name("/example/uav/group");
    config.controllerPrefix = ndn::Name("/example/uav/controller");
    config.groundStationIdentity = ndn::Name("/example/uav/gs");
    config.droneIdentityPrefix = ndn::Name("/example/uav/drone");
    runtime = std::make_unique<GroundStationServiceContainer>(
      false, 1000, commandTimeoutMs, config, "UAV1", 1000, 10, 640, 0);
    GroundStationTrackingTestAccess::attach(*runtime, environment->user(), environment->userFace());
  }

  ~MainAppTrackingFixture()
  {
    releaseCompute->store(true);
    releaseSource->store(true);
    holdTelemetry->store(false);
    shutdown();
    runtime.reset();
  }

  void
  pumpUntilTracking(const std::function<bool()>& predicate)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    const auto done = [&] { return predicate() || std::chrono::steady_clock::now() >= deadline; };
    while (!done()) environment->pumpUntilWithAttributeAuthority(done);
    BOOST_REQUIRE(predicate());
  }

  void
  install(bool rejectCompute = false, bool holdCompute = false, bool wrongFeedback = false,
          bool omitSourceDrain = false, std::string wrongDrainField = {},
          size_t firstSyntheticProvider = 0, size_t lastSyntheticProvider = 4,
          bool holdSourceDrain = false)
  {
    for (size_t i = 0; i < 4; ++i) {
      const auto droneId = i < 3 ? definition.sources[i].droneId : definition.computeDroneId;
      environment->provider(i).addService(UavRuntimeConfig{}.serviceTelemetryStatus,
        [] (const nsf::RequestMessage&) {
          nsf::ServiceProvider::AckDecision decision;
          decision.status = true;
          return decision;
        },
        [calls = telemetryCalls, wrong = wrongTelemetryPayload, hold = holdTelemetry,
         entered = telemetryEntered, droneId, i] (const ndn::Name&, const ndn::Name&, const ndn::Name&, const ndn::Name&,
                         const nsf::RequestMessage&) {
          ++*calls;
          if (i == 3 && hold->load()) {
            entered->store(true);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            while (hold->load() && std::chrono::steady_clock::now() < deadline) {
              std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
          }
          nsf::ResponseMessage response;
          response.setStatus(true);
          auto payload = asFields({{"drone_id", wrong->load() ? "wrong" : droneId},
            {"timestamp_ms", std::to_string(nowMilliseconds())}, {"flight_controller_backend", "mock"}});
          response.setPayload(payload, payload.size());
          return response;
        }, nsf::ServiceProvider::ServiceInvocationMode::NormalAndTargeted);
    }
    JobFlowFixture::install(rejectCompute, holdCompute, wrongFeedback, omitSourceDrain,
                            std::move(wrongDrainField), firstSyntheticProvider, lastSyntheticProvider,
                            holdSourceDrain);
  }

  TrackingAdmission
  startMain()
  {
    auto result = std::make_shared<std::optional<TrackingAdmission>>();
    const bool queued = runtime->startTracking(definition,
      [result] (TrackingAdmission admission, std::string) { *result = admission; });
    BOOST_REQUIRE(queued);
    environment->pumpUntilWithAttributeAuthority([result] { return result->has_value(); });
    BOOST_REQUIRE(result->has_value());
    return **result;
  }

  void
  shutdown()
  {
    if (shutDown) return;
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto ok = std::make_shared<std::atomic<bool>>(false);
    std::thread worker([this, done, ok] {
      *ok = runtime->shutdownRuntime();
      *done = true;
    });
    try {
      while (!done->load()) {
        environment->pumpUntilWithAttributeAuthority([done] { return done->load(); });
      }
    }
    catch (...) {
      releaseCompute->store(true);
      releaseSource->store(true);
      worker.join();
      throw;
    }
    worker.join();
    BOOST_CHECK(ok->load());
    if (!ok->load()) std::terminate();
    shutDown = true;
  }

  std::unique_ptr<GroundStationServiceContainer> runtime;
  bool shutDown = false;
  std::shared_ptr<std::atomic<size_t>> telemetryCalls = std::make_shared<std::atomic<size_t>>(0);
  std::shared_ptr<std::atomic<bool>> wrongTelemetryPayload =
    std::make_shared<std::atomic<bool>>(false);
  std::shared_ptr<std::atomic<bool>> holdTelemetry = std::make_shared<std::atomic<bool>>(false);
  std::shared_ptr<std::atomic<bool>> telemetryEntered = std::make_shared<std::atomic<bool>>(false);
};

struct ShortCommandTimeoutFixture : MainAppTrackingFixture
{
  ShortCommandTimeoutFixture()
    : MainAppTrackingFixture(400)
  {
  }
};

BOOST_AUTO_TEST_SUITE(UavTrackingMainGroundStation)

BOOST_FIXTURE_TEST_CASE(AbandonedIncidentReleasesPendingCallBeforeNextPlan, MainAppTrackingFixture)
{
  using namespace ndnsf::examples::uav;
  using Access = GroundStationTrackingTestAccess;
  const ndn::Name source("/example/uav/drone/A");
  const ndn::Name detector("/example/uav/drone/C");
  const auto service = UavRuntimeConfig{}.serviceIncidentAnalyze;
  UavCollaborationParticipant scout(source, "EvidenceSource");
  auto publication = std::make_shared<SyncRequestPublication>();
  auto& user = Access::installIncidentUser(*runtime, *environment, source, detector, publication);
  pumpUntilTracking([&] { return user.isNacProducerReadyForTest(); });
  const auto makeIncident = [&](const std::string& id) {
    UavIncidentRecord incident;
    incident.missionId = "mission";
    incident.incidentId = id;
    incident.currentAttemptId = "current";
    incident.triggerKind = "operator";
    incident.triggerTimeMs = nowMilliseconds();
    const auto input = scout.freezeEvidence("mission", id, "current", 1, "video", 1, 1, 1,
                                             1000, 1100, ndn::Buffer{1}, 5000);
    BOOST_REQUIRE(input);
    incident.evidence.push_back(*input);
    return incident;
  };
  const auto first = Access::queueIncident(*runtime, makeIncident("first"));
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  pumpUntilTracking([&] { return publication->publicationCount() == 1U; });
  BOOST_REQUIRE_EQUAL(publication->publicationCount(), 1U);
  BOOST_REQUIRE_EQUAL(user.getPendingCallCount(), 1U);
  BOOST_REQUIRE(Access::deliverAck(*runtime, first->job().requestId, source, service,
    {{"capability_role", "evidence-source"}}, publication->userToken));
  pumpUntilTracking([&] { return first->job().state == UavCollaborationJobState::Failed; });
  BOOST_CHECK_EQUAL(first->job().failureStage, "ack-closure");
  BOOST_CHECK_EQUAL(first->job().failureReason, "no ready evidence source and detector ACK");
  BOOST_CHECK_EQUAL(publication->publishedSelectionCount(), 0U);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);

  const auto next = makeIncident("second");
  const auto second = Access::queueIncident(*runtime, next);
  pumpUntilTracking([&] { return publication->publicationCount() == 2U; });
  BOOST_REQUIRE_EQUAL(publication->publicationCount(), 2U);
  BOOST_REQUIRE_EQUAL(user.getPendingCallCount(), 1U);
  BOOST_CHECK(!first->fail("delivery", "late timeout", true));
  BOOST_CHECK(first->job().state == UavCollaborationJobState::Failed);
  BOOST_CHECK_EQUAL(first->job().failureStage, "ack-closure");
  BOOST_CHECK_EQUAL(first->job().failureReason, "no ready evidence source and detector ACK");
  const auto request = second->job().requestId;
  BOOST_REQUIRE_EQUAL(request, publication->publishedRequestId());
  BOOST_REQUIRE(Access::deliverAck(*runtime, request, source, service,
    {{"capability_role", "evidence-source"}}, publication->userToken));
  const std::string model = "detector-hq";
  const std::string modelDigest = "sha256:uav-detector-hq";
  BOOST_REQUIRE(Access::deliverAck(*runtime, request, detector, service,
    {{"capability_role", "detector-reporter"}, {"provider", detector.toUri()},
     {"model_id", model}, {"model_digest", modelDigest}, {"quality", "high"},
     {"device", "gpu"}, {"ready", "true"}, {"evidence_access", "true"},
     {"snapshot_ms", std::to_string(nowMilliseconds())}}, publication->userToken));
  pumpUntilTracking([&] {
    return second->job().state != UavCollaborationJobState::AckCollecting;
  });
  BOOST_REQUIRE_MESSAGE(second->job().state == UavCollaborationJobState::EvidenceReady,
                        second->job().failureReason);
  BOOST_CHECK_EQUAL(second->selectedProvider(), detector);
  BOOST_CHECK_EQUAL(publication->publishedSelectionCount(), 2U);
  const auto& input = next.evidence.front();
  ndn::util::Sha256 digest;
  digest << input.exactDataName.toUri() << model << modelDigest << input.contentDigest;
  const auto report = makeUavReportName(detector, "mission", "second", "current", 1);
  BOOST_REQUIRE(Access::deliverResponse(*runtime, request, detector,
    {{"accepted", "true"}, {"attempt_id", "current"}, {"report_name", report.toUri()},
     {"model_id", model}, {"model_digest", modelDigest},
     {"result_digest", "sha256:" + digest.toString()},
     {"evidence_name", input.exactDataName.toUri()}, {"evidence_digest", input.contentDigest}}));
  BOOST_CHECK(second->job().state == UavCollaborationJobState::Succeeded);
  BOOST_CHECK(!second->fail("delivery", "late timeout", true));
  BOOST_CHECK(second->job().failureStage.empty());
  Access::clearLocalUser(*runtime);
}

BOOST_AUTO_TEST_CASE(IncidentResponseMustIdentifyAssignedEvidence)
{
  using namespace ndnsf::examples::uav;
  const ndn::Name station("/example/uav/gs");
  const ndn::Name drone("/example/uav/drone/C");
  UavCollaborationParticipant scout(ndn::Name("/example/uav/drone/A"), "EvidenceSource");
  for (const auto& owner : {drone, station}) {
    const std::string model = owner == drone ? "detector-hq" : "detector-cpu-fallback";
    const std::string modelDigest = owner == drone ? "sha256:uav-detector-hq" :
                                                     "sha256:detector-cpu-fallback";
    for (const std::string fault : {"name", "digest", "missing-name", "missing-digest",
                                    "attempt", "report", "model", "result", "substitution",
                                    "declined", "missing-accepted", "invalid-accepted",
                                    "service-failure"}) {
      BOOST_TEST_CONTEXT(owner << " " << fault) {
        auto mission = UavMissionSession::create("mission", station, 60000, 16);
        BOOST_REQUIRE(mission.start());
        // Follow a rejected reply with an independent job in the same live mission.
        for (const bool retry : {false, true}) {
          UavIncidentRecord incident;
          incident.missionId = "mission";
          incident.incidentId = retry ? "second" : "first";
          incident.currentAttemptId = "current";
          incident.triggerKind = "operator";
          incident.triggerTimeMs = 1000;
          const auto freeze = [&] (const std::string& id, uint8_t value) {
            return scout.freezeEvidence("mission", incident.incidentId, id, 1, "video", 1,
                                        1, 1, 1000, 1100, ndn::Buffer{value}, 5000);
          };
          const auto input = freeze("current", 1);
          const auto other = freeze("previous", 2);
          BOOST_REQUIRE(input && other);
          incident.evidence.push_back(*input);
          BOOST_REQUIRE(mission.recordIncident(incident));
          UavIncidentCoordinator coordinator(mission, incident, {1000, 5000, 4, 4, 1, {}});
          const auto now = nowMilliseconds();
          const auto request = ndn::Name("/job").append(incident.incidentId);
          BOOST_REQUIRE(coordinator.begin(request, now - 1000));
          BOOST_REQUIRE(coordinator.closeAcks(now));
          UavRoleAssignment source;
          source.role = "EvidenceSource";
          source.providerIdentity = scout.providerIdentity();
          source.evidence = incident.evidence;
          UavRoleAssignment detector;
          detector.role = "DetectorReporter";
          detector.providerIdentity = owner;
          detector.terminalResponseOwner = true;
          detector.evidence = incident.evidence;
          const auto plan = GroundStationTrackingTestAccess::incidentPlan(
            coordinator, owner, *input, model, modelDigest);
          BOOST_REQUIRE(coordinator.commitPlan({source, detector}, owner, plan));
          BOOST_REQUIRE(coordinator.selectProvider(owner));
          BOOST_REQUIRE(coordinator.markEvidenceReady());
          const auto reportName = [&] (const std::string& attempt) {
            return makeUavReportName(owner, "mission", incident.incidentId, attempt, 1).toUri();
          };
          ndn::util::Sha256 digest;
          const auto reportedModel = !retry && fault == "substitution" ? "other" : model;
          digest << input->exactDataName.toUri() << reportedModel << modelDigest
                 << input->contentDigest;
          const auto result = "sha256:" + digest.toString();
          Fields fields{{"accepted", "true"}, {"attempt_id", "current"},
                        {"model_id", reportedModel}, {"model_digest", modelDigest},
                        {"report_name", reportName("current")}, {"result_digest", result},
                        {"evidence_name", input->exactDataName.toUri()},
                        {"evidence_digest", input->contentDigest}};
          if (!retry) {
            if (fault == "name") fields["evidence_name"] = other->exactDataName.toUri();
            if (fault == "digest") fields["evidence_digest"] = other->contentDigest;
            if (fault == "missing-name") fields.erase("evidence_name");
            if (fault == "missing-digest") fields.erase("evidence_digest");
            if (fault == "attempt") fields["attempt_id"] = "older";
            if (fault == "report") fields["report_name"] = reportName("older");
            if (fault == "model") fields.erase("model_id");
            if (fault == "result") fields["result_digest"] = other->contentDigest;
            if (fault == "declined") fields["accepted"] = "false";
            if (fault == "missing-accepted") fields.erase("accepted");
            if (fault == "invalid-accepted") fields["accepted"] = "unknown";
          }
          GroundStationTrackingTestAccess::deliverIncident(
            coordinator, incident, fields, retry || fault != "service-failure");
          const auto& record = mission.record();
          const auto expected = retry ? UavCollaborationJobState::Succeeded :
                                        UavCollaborationJobState::Failed;
          BOOST_CHECK(coordinator.job().state == expected);
          BOOST_CHECK(record.jobs.back().state == expected);
          const auto accepted = retry ? result : "";
          BOOST_CHECK_EQUAL(record.jobs.back().terminalReportDigest, accepted);
          BOOST_CHECK_EQUAL(record.incidents.back().acceptedTerminalReportDigest, accepted);
          BOOST_CHECK(record.state == UavMissionSessionState::Active);
        }
      }
    }
  }
}

BOOST_FIXTURE_TEST_CASE(LocalRefusalReleasesTelemetryPoll, MainAppTrackingFixture)
{
  GroundStationTrackingTestAccess::pollWithoutGrants(*runtime, environment->userFace(), "A");
  GroundStationTrackingTestAccess::pollWithoutGrants(*runtime, environment->userFace(), "A");
  BOOST_CHECK(!runtime->telemetryForDrone("A").has_value());
}

BOOST_FIXTURE_TEST_CASE(QueuedSyncCommandPastCallerDeadlinePublishesNothing,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  // The Face never runs, so the dispatch is still queued when the caller's own
  // deadline wins. The caller must publish nothing and record a timeout.
  BOOST_CHECK(!runtime->sendMavlinkCommandToDroneSync(
    "UAV1", "start_mission", {}, milliseconds(80)));
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK(command->isTimeout());
  BOOST_CHECK_EQUAL(command->detail, "operator-timeout-decision");
  auto snapshot = runtime->runtimeSnapshot();
  auto* drone = snapshot.findDrone("UAV1");
  BOOST_REQUIRE(drone);
  BOOST_REQUIRE_EQUAL(drone->commandHistory.size(), 2U);

  // Draining the expired queued action cannot publish or replace that state.
  Access::drainOwnFace(*runtime);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK(command->isTimeout());
  snapshot = runtime->runtimeSnapshot();
  drone = snapshot.findDrone("UAV1");
  BOOST_REQUIRE(drone);
  BOOST_CHECK_EQUAL(drone->commandHistory.size(), 2U);
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(RevokedLeaseBlocksSyncCommandBeforeDispatch,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  // A lease revoked at entry is a lease decision, not a timeout, and nothing
  // reaches the network.
  const auto permitted = runtime->operatorAuthorityLease();
  auto revoked = permitted;
  revoked.revoked = true;
  runtime->setOperatorAuthorityLease(revoked);
  BOOST_CHECK(!runtime->sendMavlinkCommandToDroneSync(
    "UAV1", "start_mission", {}, seconds(1)));
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->ackResult, "blocked");
  BOOST_CHECK_EQUAL(command->accepted, "false");
  BOOST_CHECK(!command->isTimeout());
  BOOST_CHECK_NE(command->detail.find("lease"), std::string::npos);
  runtime->setOperatorAuthorityLease(permitted);

  // The queued upload dispatch also refuses an expired caller deadline.
  BOOST_CHECK(!runtime->runSingleDroneMissionUploadTest(seconds(1), false));
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  Access::drainOwnFace(*runtime);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(LeaseRevokedWhileSyncCommandQueuedBlocksAtDispatch,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  const auto permitted = runtime->operatorAuthorityLease();
  bool commandResult = true;
  std::thread caller([&] {
    commandResult = runtime->sendMavlinkCommandToDroneSync(
      "UAV1", "start_mission", {}, seconds(3));
  });
  // Wait until the call has registered its pending command, then revoke the
  // lease before the Face runs the queued dispatch. The dispatch recheck must
  // reject it as a lease decision, not a timeout, without publishing.
  const auto registered = [&] {
    const auto command = runtime->commandForDrone("UAV1");
    return command && command->command == "start_mission";
  };
  const auto dispatchDeadline = std::chrono::steady_clock::now() + seconds(2);
  while (!registered() && std::chrono::steady_clock::now() < dispatchDeadline) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  BOOST_REQUIRE(registered());
  auto revoked = permitted;
  revoked.revoked = true;
  runtime->setOperatorAuthorityLease(revoked);
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    const auto command = runtime->commandForDrone("UAV1");
    return command && command->ackResult != "unknown";
  }, seconds(2)));
  caller.join();

  BOOST_CHECK(!commandResult);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->ackResult, "blocked");
  BOOST_CHECK_EQUAL(command->accepted, "false");
  BOOST_CHECK(!command->isTimeout());
  BOOST_CHECK_NE(command->detail.find("lease"), std::string::npos);
  Access::drainOwnFace(*runtime);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  runtime->setOperatorAuthorityLease(permitted);
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(SyncCommandPublishesAndAcceptsMatchingResponse,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  bool commandResult = false;
  std::thread caller([&] {
    commandResult = runtime->sendMavlinkCommandToDroneSync(
      "UAV1", "start_mission", {}, seconds(3));
  });
  // The Face owns the dispatch while the caller waits. Publish the request on
  // the requester's own publication boundary, then answer that request.
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto requestId = publication->publishedRequestId();
  BOOST_REQUIRE(!requestId.empty());
  BOOST_CHECK_EQUAL(publication->service, UavRuntimeConfig{}.serviceMavlinkExecute);
  BOOST_CHECK(!publication->payload.empty());
  BOOST_CHECK(Access::deliverResponse(*runtime, requestId, provider,
    {{"drone_id", "UAV1"}, {"command", "start_mission"},
     {"ack_result", "accepted"}, {"accepted", "true"},
     {"fc_state", "mock"}, {"detail", "idle"}}));
  caller.join();

  BOOST_CHECK(commandResult);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 1U);
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->ackResult, "accepted");
  BOOST_CHECK_EQUAL(command->accepted, "true");
  BOOST_CHECK(!command->isTimeout());
  BOOST_CHECK_EQUAL(command->detail, "sync-response-accepted");
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(LateSyncResponseCannotReplaceTimeout,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  bool commandResult = true;
  std::thread caller([&] {
    commandResult = runtime->sendMavlinkCommandToDroneSync(
      "UAV1", "start_mission", {}, milliseconds(120));
  });
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto requestId = publication->publishedRequestId();
  caller.join();
  BOOST_CHECK(!commandResult);

  auto timedOut = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(timedOut);
  BOOST_CHECK(timedOut->isTimeout());
  const auto snapshotAfterTimeout = runtime->runtimeSnapshot();
  const auto* historyAfterTimeout = snapshotAfterTimeout.findDrone("UAV1");
  BOOST_REQUIRE(historyAfterTimeout);
  BOOST_REQUIRE_EQUAL(historyAfterTimeout->commandHistory.size(), 2U);

  // A response for that request that arrives after the caller's own deadline
  // cannot replace the visible timeout, and draining its timer cannot republish.
  Access::deliverResponse(*runtime, requestId, provider,
    {{"drone_id", "UAV1"}, {"command", "start_mission"},
     {"ack_result", "accepted"}, {"accepted", "true"},
     {"fc_state", "mock"}, {"detail", "idle"}});
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK(command->isTimeout());
  BOOST_CHECK_EQUAL(command->ackResult, "timeout");
  Access::drainOwnFace(*runtime);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 1U);
  auto snapshot = runtime->runtimeSnapshot();
  auto* drone = snapshot.findDrone("UAV1");
  BOOST_REQUIRE(drone);
  BOOST_CHECK_EQUAL(drone->commandHistory.size(), 2U);
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(RejectedSyncResponseIsVisibleAndDoesNotBlockNextCommand,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  const auto runOne = [&] (const std::string& ackResult, const std::string& accepted) {
    const auto before = publication->publicationCount();
    bool result = true;
    std::thread caller([&] {
      result = runtime->sendMavlinkCommandToDroneSync(
        "UAV1", "start_mission", {}, seconds(3));
    });
    BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
      return publication->publicationCount() == before + 1U;
    }, seconds(2)));
    const auto requestId = publication->publishedRequestId();
    BOOST_REQUIRE(!requestId.empty());
    BOOST_CHECK(Access::deliverResponse(*runtime, requestId, provider,
      {{"drone_id", "UAV1"}, {"command", "start_mission"},
       {"ack_result", ackResult}, {"accepted", accepted},
       {"fc_state", "mock"}, {"detail", "idle"}}));
    caller.join();
    return result;
  };

  BOOST_CHECK(!runOne("rejected", "false"));
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->ackResult, "rejected");
  BOOST_CHECK_EQUAL(command->accepted, "false");
  BOOST_CHECK_EQUAL(command->detail, "sync-response-rejected");

  // The next operation still works on the same requester and records its own
  // response rather than inheriting the rejected one.
  BOOST_CHECK(runOne("accepted", "true"));
  command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->ackResult, "accepted");
  BOOST_CHECK_EQUAL(command->accepted, "true");
  BOOST_CHECK_EQUAL(publication->publicationCount(), 2U);
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(AsyncCommandPublishesAndAcceptsMatchingResponse,
                        MainAppTrackingFixture)
{
  using namespace std::chrono;
  using Access = GroundStationTrackingTestAccess;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  // The ordinary asynchronous command owns its own budget: it publishes on
  // the Face and records the matching response without any caller waiting.
  BOOST_CHECK(runtime->sendMavlinkCommandToDrone("UAV1", "start_mission"));
  BOOST_CHECK(Access::mavlinkCommandInFlight(*runtime));
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto requestId = publication->publishedRequestId();
  BOOST_REQUIRE(!requestId.empty());
  BOOST_CHECK(Access::deliverResponse(*runtime, requestId, provider,
    {{"drone_id", "UAV1"}, {"command", "start_mission"},
     {"ack_result", "accepted"}, {"accepted", "true"},
     {"fc_state", "mock"}, {"detail", "idle"}}));
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->ackResult, "accepted");
  BOOST_CHECK_EQUAL(command->accepted, "true");
  BOOST_CHECK_EQUAL(command->detail, "response-accepted");
  BOOST_CHECK(!Access::mavlinkCommandInFlight(*runtime));

  // The command class is free again, so the next command publishes and
  // completes on its own record.
  BOOST_CHECK(runtime->sendMavlinkCommandToDrone("UAV1", "start_mission"));
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 2U;
  }, seconds(2)));
  const auto second = publication->publishedRequestId();
  BOOST_REQUIRE(!second.empty());
  BOOST_CHECK(second != requestId);
  BOOST_CHECK(Access::deliverResponse(*runtime, second, provider,
    {{"drone_id", "UAV1"}, {"command", "start_mission"},
     {"ack_result", "accepted"}, {"accepted", "true"},
     {"fc_state", "mock"}, {"detail", "idle"}}));
  command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->ackResult, "accepted");
  BOOST_CHECK(!Access::mavlinkCommandInFlight(*runtime));
  Access::drainOwnFace(*runtime);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 2U);
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(OlderReplyPreservesNewerCommandOnSameDrone, MainAppTrackingFixture)
{
  using namespace std::chrono;
  using Access = GroundStationTrackingTestAccess;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  // Ordinary and emergency commands have independent in-flight slots.
  BOOST_REQUIRE(runtime->sendMavlinkCommandToDrone("UAV1", "start_mission"));
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto first = publication->publishedRequestId();
  BOOST_REQUIRE(runtime->sendMavlinkCommandToDrone("UAV1", "emergency_stop"));
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 2U;
  }, seconds(2)));
  const auto next = publication->publishedRequestId();
  BOOST_REQUIRE(first != next);
  BOOST_REQUIRE(Access::deliverResponse(*runtime, first, provider,
    {{"drone_id", "UAV1"}, {"command", "start_mission"},
     {"ack_result", "accepted"}, {"accepted", "true"}, {"detail", "earlier"}}));
  BOOST_CHECK(!Access::mavlinkCommandInFlight(*runtime));
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->command, "emergency_stop");
  BOOST_CHECK_EQUAL(command->ackResult, "unknown");
  const auto snapshot = runtime->runtimeSnapshot();
  const auto* drone = snapshot.findDrone("UAV1");
  BOOST_REQUIRE(drone);
  BOOST_CHECK_EQUAL(drone->commandStates.count("emergency_stop"), 1U);
  BOOST_REQUIRE_EQUAL(drone->commandHistory.size(), 3U);
  BOOST_CHECK_EQUAL(drone->commandHistory.back().detail, "earlier");

  BOOST_REQUIRE(Access::deliverResponse(*runtime, next, provider,
    {{"drone_id", "UAV1"}, {"command", "emergency_stop"},
     {"ack_result", "accepted"}, {"accepted", "true"}, {"detail", "latest"}}));
  command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->command, "emergency_stop");
  BOOST_CHECK_EQUAL(command->detail, "latest");
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(RevokedLeaseWhileAsyncCommandQueuedBlocksAtDispatch,
                        MainAppTrackingFixture)
{
  using namespace std::chrono;
  using Access = GroundStationTrackingTestAccess;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  const auto permitted = runtime->operatorAuthorityLease();
  BOOST_CHECK(runtime->sendMavlinkCommandToDrone("UAV1", "start_mission"));
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  auto revoked = permitted;
  revoked.revoked = true;
  runtime->setOperatorAuthorityLease(revoked);
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    const auto command = runtime->commandForDrone("UAV1");
    return command && command->ackResult == "blocked";
  }, seconds(2)));
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->accepted, "false");
  BOOST_CHECK(!command->isTimeout());
  BOOST_CHECK_NE(command->detail.find("lease"), std::string::npos);
  BOOST_CHECK(!Access::mavlinkCommandInFlight(*runtime));

  // Restoring the lease lets a fresh command publish and complete; the
  // blocked attempt left nothing occupying the command class.
  runtime->setOperatorAuthorityLease(permitted);
  BOOST_CHECK(runtime->sendMavlinkCommandToDrone("UAV1", "start_mission"));
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto requestId = publication->publishedRequestId();
  BOOST_REQUIRE(!requestId.empty());
  BOOST_CHECK(Access::deliverResponse(*runtime, requestId, provider,
    {{"drone_id", "UAV1"}, {"command", "start_mission"},
     {"ack_result", "accepted"}, {"accepted", "true"},
     {"fc_state", "mock"}, {"detail", "idle"}}));
  command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->ackResult, "accepted");
  BOOST_CHECK_EQUAL(command->accepted, "true");
  BOOST_CHECK_EQUAL(command->detail, "response-accepted");
  BOOST_CHECK(!Access::mavlinkCommandInFlight(*runtime));
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(ExpiredQueuedAsyncCommandPublishesNothing,
                        ShortCommandTimeoutFixture)
{
  using namespace std::chrono;
  using Access = GroundStationTrackingTestAccess;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  // Nothing runs the station Face while the command waits, so its own timeout
  // elapses before the queued dispatch. The dispatch must not publish.
  BOOST_CHECK(runtime->sendMavlinkCommandToDrone("UAV1", "start_mission"));
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    const auto command = runtime->commandForDrone("UAV1");
    return command && command->isTimeout();
  }, seconds(2)));
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->ackResult, "timeout");
  BOOST_CHECK_EQUAL(command->detail, "operator-timeout-decision");
  BOOST_CHECK(!Access::mavlinkCommandInFlight(*runtime));
  auto snapshot = runtime->runtimeSnapshot();
  const auto* drone = snapshot.findDrone("UAV1");
  BOOST_REQUIRE(drone);
  BOOST_REQUIRE_EQUAL(drone->commandHistory.size(), 2U);

  // The expired attempt released the command class; a new command publishes.
  BOOST_CHECK(runtime->sendMavlinkCommandToDrone("UAV1", "start_mission"));
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto requestId = publication->publishedRequestId();
  BOOST_REQUIRE(!requestId.empty());
  BOOST_CHECK(Access::deliverResponse(*runtime, requestId, provider,
    {{"drone_id", "UAV1"}, {"command", "start_mission"},
     {"ack_result", "accepted"}, {"accepted", "true"},
     {"fc_state", "mock"}, {"detail", "idle"}}));
  command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->ackResult, "accepted");
  BOOST_CHECK_EQUAL(command->accepted, "true");
  BOOST_CHECK(!Access::mavlinkCommandInFlight(*runtime));
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(LateReplyForTimedOutCommandArrivesDuringNextCommand,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  // First command publishes, then times out at the caller's own 120 ms wait.
  bool firstResult = true;
  std::thread first([&] {
    firstResult = runtime->sendMavlinkCommandToDroneSync(
      "UAV1", "start_mission", {}, milliseconds(120));
  });
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto firstRequest = publication->publishedRequestId();
  BOOST_REQUIRE(!firstRequest.empty());
  first.join();
  BOOST_CHECK(!firstResult);

  // While the second command is in flight, the old command's reply arrives.
  // It must be dropped rather than accepted into the newer command's state.
  bool secondResult = false;
  std::thread second([&] {
    secondResult = runtime->sendMavlinkCommandToDroneSync(
      "UAV1", "start_mission", {}, seconds(3));
  });
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 2U;
  }, seconds(2)));
  const auto secondRequest = publication->publishedRequestId();
  BOOST_REQUIRE(!secondRequest.empty());
  BOOST_CHECK(secondRequest != firstRequest);
  // The user's Face has not drained the older timer. Exercise the callback.
  BOOST_CHECK(Access::deliverResponse(*runtime, firstRequest, provider,
    {{"drone_id", "UAV1"}, {"command", "start_mission"},
     {"ack_result", "rejected"}, {"accepted", "false"},
     {"fc_state", "mock"}, {"detail", "idle"}}));
  auto command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->command, "start_mission");
  BOOST_CHECK_EQUAL(command->ackResult, "unknown");
  BOOST_CHECK(!command->isTimeout());
  BOOST_CHECK_EQUAL(command->detail, "sync-targeted-request-sent");
  // History holds the first pending, its timeout and the second pending; the
  // old reply added no state of its own.
  const auto snapshot = runtime->runtimeSnapshot();
  const auto* drone = snapshot.findDrone("UAV1");
  BOOST_REQUIRE(drone);
  BOOST_CHECK_EQUAL(drone->commandHistory.size(), 3U);

  BOOST_CHECK(Access::deliverResponse(*runtime, secondRequest, provider,
    {{"drone_id", "UAV1"}, {"command", "start_mission"},
     {"ack_result", "accepted"}, {"accepted", "true"},
     {"fc_state", "mock"}, {"detail", "idle"}}));
  second.join();
  BOOST_CHECK(secondResult);
  command = runtime->commandForDrone("UAV1");
  BOOST_REQUIRE(command);
  BOOST_CHECK_EQUAL(command->command, "start_mission");
  BOOST_CHECK_EQUAL(command->ackResult, "accepted");
  BOOST_CHECK_EQUAL(command->accepted, "true");
  BOOST_CHECK_EQUAL(command->detail, "sync-response-accepted");
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(SingleMissionUploadSelectsIdleDroneAndAppliesMatchingResponse,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  const auto service = UavRuntimeConfig{}.serviceMissionAssign;
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, service}}, publication);

  bool uploadResult = false;
  std::thread caller([&] {
    uploadResult = runtime->runSingleDroneMissionUploadTest(seconds(4), false);
  });
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto requestId = publication->publishedRequestId();
  BOOST_REQUIRE(!requestId.empty());
  BOOST_CHECK_EQUAL(publication->service, service);
  BOOST_CHECK_NE(publication->payload.find("type=patrol-task"),
                 std::string::npos);
  BOOST_CHECK_NE(publication->payload.find("waypoints="),
                 std::string::npos);
  const auto token = [&] {
    std::lock_guard<std::mutex> guard(publication->mutex);
    return publication->userToken;
  }();

  BOOST_REQUIRE(Access::deliverAck(*runtime, requestId, provider, service,
    {{"drone_id", "UAV1"}, {"mission_busy", "false"},
     {"mission_phase", "idle"}, {"mission_detail", "mission-slot-available"}},
    token));
  // The ACK window timer and Selection publication run on the user's Face,
  // which the environment pump advances while the upload caller waits.
  environment->pumpUntilWithAttributeAuthority([&] {
    return publication->publishedSelectionCount() >= 1U;
  });
  BOOST_REQUIRE_GE(publication->publishedSelectionCount(), 1U);

  BOOST_CHECK(Access::deliverResponse(*runtime, requestId, provider,
    Access::singleUpload(*publication, "single-drone-upload")));
  caller.join();

  BOOST_CHECK(uploadResult);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 1U);
  auto mission = runtime->missionForDrone("UAV1");
  BOOST_REQUIRE(mission);
  BOOST_CHECK_EQUAL(mission->phase, "uploaded");
  BOOST_CHECK_EQUAL(mission->detail, "single-drone-upload");
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(QueuedUploadRechecksLeaseAndDeadlineAtDispatch,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  const auto service = UavRuntimeConfig{}.serviceMissionAssign;
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, service}}, publication);

  // Lease revoked after acceptance but before the queued upload dispatch runs.
  const auto permitted = runtime->operatorAuthorityLease();
  auto revoked = permitted;
  revoked.revoked = true;
  bool result = true;
  auto done = std::make_shared<std::atomic<bool>>(false);
  std::thread caller([&] {
    result = runtime->runSingleDroneMissionUploadTest(seconds(10), false);
    done->store(true);
  });
  // The caller posts its dispatch on the runtime Face and waits; pump that
  // Face only after the lease is revoked, so the dispatch sees the revocation.
  std::this_thread::sleep_for(milliseconds(150));
  runtime->setOperatorAuthorityLease(revoked);
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] { return done->load(); },
                                    seconds(3)));
  caller.join();
  BOOST_CHECK(!result);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  BOOST_CHECK(!runtime->missionForDrone("UAV1"));
  runtime->setOperatorAuthorityLease(permitted);

  // A caller budget already exhausted when the queued dispatch runs.
  bool expiredResult = true;
  done->store(false);
  std::thread expired([&] {
    expiredResult = runtime->runSingleDroneMissionUploadTest(seconds(0), false);
    done->store(true);
  });
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] { return done->load(); },
                                    seconds(3)));
  expired.join();
  Access::drainOwnFace(*runtime);
  BOOST_CHECK(!expiredResult);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(BusyCandidateIsNotSelectedForSingleMissionUpload,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  const auto service = UavRuntimeConfig{}.serviceMissionAssign;
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, service}}, publication);

  bool uploadResult = true;
  std::thread caller([&] {
    uploadResult = runtime->runSingleDroneMissionUploadTest(seconds(2), false);
  });
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto requestId = publication->publishedRequestId();
  BOOST_REQUIRE(!requestId.empty());
  const auto token = [&] {
    std::lock_guard<std::mutex> guard(publication->mutex);
    return publication->userToken;
  }();
  BOOST_REQUIRE(Access::deliverAck(*runtime, requestId, provider, service,
    {{"drone_id", "UAV1"}, {"mission_busy", "true"},
     {"mission_phase", "uploaded"}, {"mission_detail", "mission-slot-busy"}},
    token));
  // The selector runs when the ACK window closes; a busy candidate is skipped,
  // so no Selection may be published.
  environment->pumpUntilWithAttributeAuthority([&] {
    return publication->publishedSelectionCount() >= 1U;
  });
  caller.join();
  BOOST_CHECK(!uploadResult);
  BOOST_CHECK_EQUAL(publication->publishedSelectionCount(), 0U);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 1U);
  BOOST_CHECK(!runtime->missionForDrone("UAV1"));
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(LateUploadResponseCannotApplyDuringNextUpload,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  const auto service = UavRuntimeConfig{}.serviceMissionAssign;
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, service}}, publication);

  auto select = [&] (const ndn::Name& request, size_t count) {
    const auto token = [&] {
      std::lock_guard<std::mutex> guard(publication->mutex);
      return publication->userToken;
    }();
    BOOST_REQUIRE(Access::deliverAck(*runtime, request, provider, service,
      {{"drone_id", "UAV1"}, {"mission_busy", "false"},
       {"mission_phase", "idle"}, {"mission_detail", "mission-slot-available"}},
      token));
    environment->pumpUntilWithAttributeAuthority([&] {
      return publication->publishedSelectionCount() >= count;
    });
    BOOST_REQUIRE_EQUAL(publication->publishedSelectionCount(), count);
  };

  // Let the first upload reach Selection before its caller times out.
  auto first = std::async(std::launch::async, [&] {
    return runtime->runSingleDroneMissionUploadTest(seconds(3), false);
  });
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto firstRequest = publication->publishedRequestId();
  BOOST_REQUIRE(!firstRequest.empty());
  select(firstRequest, 1);
  BOOST_REQUIRE(first.wait_for(milliseconds(0)) == std::future_status::timeout);
  BOOST_CHECK(!first.get());

  // The user Face stays idle until the first response arrives.
  auto second = std::async(std::launch::async, [&] {
    return runtime->runSingleDroneMissionUploadTest(seconds(4), false);
  });
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 2U;
  }, seconds(2)));
  const auto secondRequest = publication->publishedRequestId();
  BOOST_REQUIRE(!secondRequest.empty());
  BOOST_REQUIRE(secondRequest != firstRequest);
  BOOST_CHECK(Access::deliverResponse(*runtime, firstRequest, provider,
    {{"drone_id", "UAV1"}, {"mission_phase", "stale"},
     {"mission_detail", "stale-upload"}, {"accepted", "false"}}));
  BOOST_CHECK(!runtime->missionForDrone("UAV1"));

  select(secondRequest, 2);
  BOOST_CHECK(Access::deliverResponse(*runtime, secondRequest, provider,
    Access::singleUpload(*publication, "second-upload")));
  BOOST_CHECK(second.get());
  auto mission = runtime->missionForDrone("UAV1");
  BOOST_REQUIRE(mission);
  BOOST_CHECK_EQUAL(mission->phase, "uploaded");
  BOOST_CHECK_EQUAL(mission->detail, "second-upload");
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(RejectedUploadResponseReturnsFalseAndRecordsReason,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  const auto service = UavRuntimeConfig{}.serviceMissionAssign;
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, service}}, publication);

  bool uploadResult = true;
  std::thread caller([&] {
    uploadResult = runtime->runSingleDroneMissionUploadTest(seconds(2), false);
  });
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] {
    return publication->publicationCount() == 1U;
  }, seconds(2)));
  const auto requestId = publication->publishedRequestId();
  BOOST_REQUIRE(!requestId.empty());
  const auto token = [&] {
    std::lock_guard<std::mutex> guard(publication->mutex);
    return publication->userToken;
  }();
  BOOST_REQUIRE(Access::deliverAck(*runtime, requestId, provider, service,
    {{"drone_id", "UAV1"}, {"mission_busy", "false"},
     {"mission_phase", "idle"}, {"mission_detail", "mission-slot-available"}},
    token));
  environment->pumpUntilWithAttributeAuthority([&] {
    return publication->publishedSelectionCount() >= 1U;
  });
  // The provider accepts the request but rejects the upload itself.
  BOOST_CHECK(Access::deliverResponse(*runtime, requestId, provider,
    {{"drone_id", "UAV1"}, {"mission_phase", "rejected"},
     {"mission_detail", "route-too-long"}, {"accepted", "false"}}));
  caller.join();
  BOOST_CHECK(!uploadResult);
  auto mission = runtime->missionForDrone("UAV1");
  BOOST_REQUIRE(mission);
  BOOST_CHECK_EQUAL(mission->phase, "rejected");
  BOOST_CHECK_EQUAL(mission->detail, "route-too-long");
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(UploadWithoutMissionAssignPermissionPublishesNothing,
                        MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  using namespace std::chrono;
  auto publication = std::make_shared<SyncRequestPublication>();
  const auto provider = Access::droneProvider(*runtime, "UAV1");
  // The requester holds only the command permission, not mission assignment.
  Access::installLocalUser(*runtime, environment->userFace(),
    {{provider, UavRuntimeConfig{}.serviceMavlinkExecute}}, publication);

  bool uploadResult = true;
  auto done = std::make_shared<std::atomic<bool>>(false);
  std::thread caller([&] {
    uploadResult = runtime->runSingleDroneMissionUploadTest(seconds(2), false);
    done->store(true);
  });
  BOOST_REQUIRE(Access::pumpOwnFace(*runtime, [&] { return done->load(); },
                                    seconds(3)));
  caller.join();
  BOOST_CHECK(!uploadResult);
  BOOST_CHECK_EQUAL(publication->publicationCount(), 0U);
  BOOST_CHECK_EQUAL(publication->publishedSelectionCount(), 0U);
  BOOST_CHECK(!runtime->missionForDrone("UAV1"));
  Access::clearLocalUser(*runtime);
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(DeparturePointRequiresFreshMatchingFiniteTelemetry, MainAppTrackingFixture)
{
  const std::string drone = "UAV1";
  const auto makeTelemetry = [] (const std::string& id, const std::string& lat,
                                 const std::string& lon, uint64_t timestamp) {
    TelemetryState telemetry;
    telemetry.droneId = id;
    telemetry.lat = lat;
    telemetry.lon = lon;
    telemetry.timestampMs = timestamp;
    telemetry.positionReceivedMs = timestamp;
    return telemetry;
  };
  const auto invalid = [&] (const TelemetryState& telemetry) {
    GroundStationTrackingTestAccess::storeTelemetry(*runtime, drone, telemetry);
    return !GroundStationTrackingTestAccess::departurePoint(*runtime, drone);
  };

  BOOST_CHECK(!GroundStationTrackingTestAccess::departurePoint(*runtime, drone));
  BOOST_CHECK(!GroundStationTrackingTestAccess::resolveDeparturePoint(*runtime, drone));
  BOOST_CHECK(invalid(makeTelemetry(drone, "35.1", "-89.9", 0)));
  BOOST_CHECK(invalid(makeTelemetry(drone, "35.1", "-89.9",
                                    nowMilliseconds() + 5000)));
  BOOST_CHECK(invalid(makeTelemetry(drone, "35.1", "-89.9",
                                    nowMilliseconds() - 4000)));
  BOOST_CHECK(invalid(makeTelemetry("UAV2", "35.1", "-89.9", nowMilliseconds())));
  for (const auto& position : {std::pair<std::string, std::string>{"nan", "-89.9"},
                               {"35.1x", "-89.9"}, {"91", "-89.9"},
                               {"35.1", "-181"}, {"unknown", "unknown"}}) {
    BOOST_CHECK(invalid(makeTelemetry(drone, position.first, position.second,
                                      nowMilliseconds())));
  }

  const auto valid = makeTelemetry(drone, "35.1186", "-89.9375", nowMilliseconds());
  auto delayed = valid;
  delayed.positionReceivedMs -= 4000;
  BOOST_CHECK(invalid(delayed));
  delayed.positionReceivedMs = 0;
  BOOST_CHECK(invalid(delayed));
  GroundStationTrackingTestAccess::storeTelemetry(*runtime, drone, valid);
  const auto cached = GroundStationTrackingTestAccess::departurePoint(*runtime, drone);
  BOOST_REQUIRE(cached);
  BOOST_CHECK_SMALL(cached->lat - 35.1186, 1e-9);
  BOOST_CHECK_SMALL(cached->lon + 89.9375, 1e-9);
  // Recovery reuses the validated cached sample without another request.
  const auto recovered = GroundStationTrackingTestAccess::resolveDeparturePoint(*runtime, drone);
  BOOST_REQUIRE(recovered);
  BOOST_CHECK_SMALL(recovered->lat - 35.1186, 1e-9);
  BOOST_CHECK_SMALL(recovered->lon + 89.9375, 1e-9);
}

BOOST_FIXTURE_TEST_CASE(MonitorWrongDroneExpiredAndRevokedCannotPublishRequests,
                        MainAppTrackingFixture)
{
  install();
  auto lease = runtime->operatorAuthorityLease();
  const auto permitted = lease;
  lease.scope = "monitor";
  runtime->setOperatorAuthorityLease(lease);
  BOOST_CHECK(startMain() == TrackingAdmission::UNAUTHORIZED);
  lease = permitted;
  lease.droneId = definition.sources[0].droneId;
  runtime->setOperatorAuthorityLease(lease);
  BOOST_CHECK(startMain() == TrackingAdmission::UNAUTHORIZED);
  lease = permitted;
  lease.expiresMs = nowMilliseconds() - 1;
  runtime->setOperatorAuthorityLease(lease);
  BOOST_CHECK(startMain() == TrackingAdmission::UNAUTHORIZED);
  lease = permitted;
  lease.revoked = true;
  runtime->setOperatorAuthorityLease(lease);
  BOOST_CHECK(startMain() == TrackingAdmission::UNAUTHORIZED);
  BOOST_CHECK_EQUAL(executions.load(), 0);
  BOOST_CHECK(runtime->trackingSnapshot().state == TrackingJobState::IDLE);
  runtime->setOperatorAuthorityLease(permitted);
  BOOST_CHECK(startMain() == TrackingAdmission::ACCEPTED);
  environment->pumpUntilWithAttributeAuthority([this] {
    return runtime->trackingSnapshot().cleanupState == "CLEAN";
  });
  BOOST_CHECK(runtime->trackingSnapshot().state == TrackingJobState::COMPLETED);
}

BOOST_FIXTURE_TEST_CASE(PublicQueueIsBoundedAndIncidentViewRemainsIndependent,
                        MainAppTrackingFixture)
{
  install();
  const auto before = runtime->runtimeSnapshot().collaboration;
  auto calls = std::make_shared<size_t>(0);
  BOOST_REQUIRE(runtime->startTracking(definition,
    [calls] (TrackingAdmission admission, std::string) {
      BOOST_CHECK(admission == TrackingAdmission::ACCEPTED);
      ++*calls;
    }));
  BOOST_CHECK(!runtime->startTracking(definition, {}));
  BOOST_CHECK(!runtime->cancelTracking(definition.jobId, {}));
  environment->pumpUntilWithAttributeAuthority([this] {
    return runtime->trackingSnapshot().cleanupState == "CLEAN";
  });
  BOOST_CHECK_EQUAL(*calls, 1);
  auto snapshot = runtime->runtimeSnapshot();
  BOOST_CHECK(snapshot.tracking.state == TrackingJobState::COMPLETED);
  BOOST_CHECK_EQUAL(snapshot.tracking.completedWindows, 1);
  BOOST_CHECK_EQUAL(snapshot.collaboration.stage, before.stage);
  BOOST_CHECK_EQUAL(snapshot.collaboration.requestId, before.requestId);
  BOOST_CHECK_EQUAL(snapshot.collaboration.missionId, before.missionId);
  BOOST_CHECK(startMain() == TrackingAdmission::INVALID);
  config["runId"] = "unused-run";
  config["jobId"] = "unused-job";
  definition = load();
  BOOST_CHECK(startMain() == TrackingAdmission::INVALID); // Same Producer/epoch cannot be republished.
}

BOOST_FIXTURE_TEST_CASE(RevocationDuringWorkStopsNewWindowsAndRejectsPublicCancel,
                        MainAppTrackingFixture)
{
  configureWindows(2);
  install(false, true);
  BOOST_REQUIRE(startMain() == TrackingAdmission::ACCEPTED);
  environment->pumpUntilWithAttributeAuthority([this] { return computeEntered->load(); });
  BOOST_REQUIRE(computeEntered->load());
  BOOST_CHECK(startMain() == TrackingAdmission::BUSY);
  auto lease = runtime->operatorAuthorityLease();
  lease.revoked = true;
  runtime->setOperatorAuthorityLease(lease);
  auto cancellation = std::make_shared<std::optional<TrackingCancelResult>>();
  BOOST_REQUIRE(runtime->cancelTracking(definition.jobId,
    [cancellation] (TrackingCancelResult result, std::string) { *cancellation = result; }));
  environment->pumpUntilWithAttributeAuthority([cancellation] { return cancellation->has_value(); });
  BOOST_CHECK(**cancellation == TrackingCancelResult::UNAUTHORIZED);
  environment->pumpUntilWithAttributeAuthority([this] {
    return runtime->trackingSnapshot().cancelState == "REMOTE_CONFIRMED";
  });
  releaseCompute->store(true);
  environment->pumpUntilWithAttributeAuthority([this] {
    return runtime->trackingSnapshot().cleanupState == "CLEAN";
  });
  const auto snapshot = runtime->trackingSnapshot();
  BOOST_CHECK_EQUAL(snapshot.completedWindows, 0);
  BOOST_CHECK(snapshot.latestResult == nullptr);
  BOOST_CHECK_EQUAL(executions.load(), 4);
}

BOOST_FIXTURE_TEST_CASE(ReceivedResultCannotAdvanceAfterLiveLeaseRevocation,
                        MainAppTrackingFixture)
{
  configureWindows(2);
  install(false, false, false, false, {}, 0, 4, true);
  BOOST_REQUIRE(startMain() == TrackingAdmission::ACCEPTED);
  environment->pumpUntilWithAttributeAuthority([this] {
    return runtime->trackingSnapshot().waitingForWorkDrain;
  });
  BOOST_REQUIRE(runtime->trackingSnapshot().waitingForWorkDrain);
  BOOST_REQUIRE(computeResponseReady->load());
  auto lease = runtime->operatorAuthorityLease();
  lease.revoked = true;
  runtime->setOperatorAuthorityLease(lease);
  releaseSource->store(true);
  environment->pumpUntilWithAttributeAuthority([this] {
    return runtime->trackingSnapshot().cleanupState == "CLEAN";
  });
  BOOST_CHECK_EQUAL(runtime->trackingSnapshot().completedWindows, 0);
  BOOST_CHECK(runtime->trackingSnapshot().latestResult == nullptr);
  BOOST_CHECK_EQUAL(executions.load(), 4);
}

BOOST_FIXTURE_TEST_CASE(FailedRuntimeWithInstalledOwnerDrainsBeforeFaceShutdown,
                        MainAppTrackingFixture)
{
  auto entered = std::make_shared<bool>(false);
  boost::asio::post(environment->userFace().getIoContext(), [this, entered] {
    GroundStationTrackingTestAccess::failRuntime(*runtime);
    *entered = true;
  });
  environment->pumpUntilWithAttributeAuthority([entered] { return *entered; });
  BOOST_CHECK(!runtime->waitUntilReady(std::chrono::seconds(1)));
  BOOST_CHECK(!runtime->startTracking(definition, {}));
  BOOST_CHECK(!GroundStationTrackingTestAccess::ownedFaceStopped(*runtime));
  shutdown();
  BOOST_CHECK(GroundStationTrackingTestAccess::ownedFaceStopped(*runtime));
}

BOOST_FIXTURE_TEST_CASE(ShutdownKeepsFaceAliveThroughAuthorityAckAndNativeWorkDrain,
                        MainAppTrackingFixture)
{
  install(false, true);
  BOOST_REQUIRE(startMain() == TrackingAdmission::ACCEPTED);
  environment->pumpUntilWithAttributeAuthority([this] { return computeEntered->load(); });
  BOOST_REQUIRE(computeEntered->load());
  auto done = std::make_shared<std::atomic<bool>>(false);
  auto ok = std::make_shared<std::atomic<bool>>(false);
  std::thread worker([this, done, ok] {
    *ok = runtime->shutdownRuntime();
    *done = true;
  });
  try {
    environment->pumpUntilWithAttributeAuthority([this] {
      return runtime->trackingSnapshot().cancelState == "REMOTE_CONFIRMED";
    });
    BOOST_CHECK(!done->load());
    BOOST_CHECK(!GroundStationTrackingTestAccess::ownedFaceStopped(*runtime));
    BOOST_CHECK(!runtime->startTracking(definition, {}));
    releaseCompute->store(true);
    while (!done->load()) {
      environment->pumpUntilWithAttributeAuthority([done] { return done->load(); });
    }
  }
  catch (...) {
    releaseCompute->store(true);
    worker.join();
    throw;
  }
  worker.join();
  BOOST_CHECK(ok->load());
  if (!ok->load()) std::terminate();
  shutDown = true;
  BOOST_CHECK_EQUAL(runtime->trackingSnapshot().cleanupState, "CLEAN");
  auto unrelated = std::make_shared<bool>(false);
  boost::asio::post(environment->userFace().getIoContext(), [unrelated] { *unrelated = true; });
  environment->pumpUntilWithAttributeAuthority([unrelated] { return *unrelated; });
  BOOST_CHECK(*unrelated);
}

BOOST_FIXTURE_TEST_CASE(ExplicitProducerTelemetryIsBoundedAndCancelRemainsAvailable,
                        MainAppTrackingFixture)
{
  install(false, true);
  BOOST_REQUIRE(startMain() == TrackingAdmission::ACCEPTED);
  pumpUntilTracking([&] { return computeEntered->load(); });
  auto replies = std::make_shared<std::vector<bool>>();
  auto completion = [replies] (bool verified, std::string, uint64_t start, uint64_t end) {
    BOOST_CHECK_GE(end, start);
    BOOST_CHECK_LE(end - start, 2000);
    replies->push_back(verified);
  };
  for (const auto& source : definition.sources) {
    BOOST_REQUIRE(runtime->requestTrackingTelemetry(definition.jobId,
      source.producerIdentity, source.droneId, completion));
  }
  BOOST_REQUIRE(runtime->requestTrackingTelemetry(definition.jobId,
    definition.computeIdentity, definition.computeDroneId, completion));
  BOOST_CHECK(!runtime->requestTrackingTelemetry(definition.jobId,
    definition.computeIdentity, definition.computeDroneId, completion));
  auto cancellation = std::make_shared<std::optional<TrackingCancelResult>>();
  BOOST_REQUIRE(runtime->cancelTracking(definition.jobId,
    [cancellation] (TrackingCancelResult result, std::string) { *cancellation = result; }));
  pumpUntilTracking([&] {
    return replies->size() == 4 && cancellation->has_value();
  });
  BOOST_CHECK(std::all_of(replies->begin(), replies->end(), [] (bool value) { return value; }));
  BOOST_CHECK(**cancellation == TrackingCancelResult::REQUESTED);
  BOOST_CHECK_EQUAL(telemetryCalls->load(), 4);
  BOOST_REQUIRE(runtime->requestTrackingTelemetry(definition.jobId,
    ndn::Name("/wrong/provider"), definition.computeDroneId, completion));
  pumpUntilTracking([&] { return replies->size() == 5; });
  BOOST_CHECK(!replies->back());
  BOOST_CHECK_EQUAL(telemetryCalls->load(), 4);
  releaseCompute->store(true);
  pumpUntilTracking([&] {
    return runtime->trackingSnapshot().cleanupState == "CLEAN";
  });
  shutdown();
}

BOOST_FIXTURE_TEST_CASE(WrongOrdinaryPayloadCannotQualifyACompletedMainJob, MainAppTrackingFixture)
{
  install();
  wrongTelemetryPayload->store(true);
  GroundStationTrackingControls controls(*runtime, {definition}, true);
  pumpUntilTracking([&] {
    controls.tick();
    return controls.finished();
  });
  BOOST_CHECK(controls.failed());
  BOOST_CHECK(controls.view().state == TrackingJobState::COMPLETED);
  shutdown();
  BOOST_CHECK(!controls.finalize(true));
  std::ifstream input(definition.outputDirectory / "tracking-telemetry.json");
  const auto report = Json::parse(input);
  BOOST_CHECK(report.at("failed").get<bool>());
  BOOST_CHECK_EQUAL(report.at("reports").size(), 8);
}

BOOST_FIXTURE_TEST_CASE(TelemetryTimeoutAndThrowingCompletionDrainThroughTheFaceBarrier,
                        MainAppTrackingFixture)
{
  install();
  holdTelemetry->store(true);
  BOOST_REQUIRE(startMain() == TrackingAdmission::ACCEPTED);
  auto calls = std::make_shared<std::atomic<size_t>>(0);
  BOOST_REQUIRE(runtime->requestTrackingTelemetry(definition.jobId,
    definition.computeIdentity, definition.computeDroneId,
    [calls] (bool verified, std::string, uint64_t, uint64_t) {
      BOOST_CHECK(!verified);
      ++*calls;
      throw std::runtime_error("controlled completion failure");
    }));
  pumpUntilTracking([&] { return telemetryEntered->load(); });
  BOOST_REQUIRE(telemetryEntered->load());
  auto done = std::make_shared<std::atomic<bool>>(false);
  auto drained = std::make_shared<std::atomic<bool>>(false);
  std::thread worker([this, done, drained] { *drained = runtime->shutdownRuntime(); *done = true; });
  try {
    const auto early = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    pumpUntilTracking([&] { return std::chrono::steady_clock::now() >= early; });
    BOOST_CHECK(!done->load());
    pumpUntilTracking([&] { return done->load(); });
    holdTelemetry->store(false);
    worker.join();
  }
  catch (...) {
    holdTelemetry->store(false);
    worker.join();
    throw;
  }
  BOOST_CHECK(drained->load());
  if (!drained->load()) std::terminate();
  BOOST_CHECK_EQUAL(calls->load(), 1);
  shutDown = true;
  bool live = false;
  boost::asio::post(environment->userFace().getIoContext(), [&] { live = true; });
  pumpUntilTracking([&] { return live; });
  BOOST_CHECK(live);
}

BOOST_FIXTURE_TEST_CASE(ThreeWindowControlsRecordActualStartDuringAndEndTelemetry,
                        MainAppTrackingFixture)
{
  configureWindows(3);
  install();
  GroundStationTrackingControls controls(*runtime, {definition}, true);
  pumpUntilTracking([&] { controls.tick(); return controls.finished(); });
  BOOST_CHECK(!controls.failed());
  BOOST_CHECK_EQUAL(controls.view().completedWindows, 3);
  std::ifstream input(definition.outputDirectory / "tracking-telemetry.json");
  const auto report = Json::parse(input);
  BOOST_REQUIRE_EQUAL(report.at("reports").size(), 12);
  std::array<size_t, 3> phases{};
  for (const auto& reply : report.at("reports")) {
    const auto phase = reply.at("phase").get<size_t>();
    BOOST_REQUIRE_LT(phase, phases.size());
    ++phases[phase];
    BOOST_CHECK(reply.at("verified").get<bool>());
    if (phase == 1) {
      BOOST_CHECK_EQUAL(reply.at("nativeStateAtRequest").get<std::string>(), "RUNNING");
      BOOST_CHECK_GT(reply.at("verifiedWindowsAtRequest").get<uint64_t>(), 0);
      BOOST_CHECK_LT(reply.at("verifiedWindowsAtRequest").get<uint64_t>(), 3);
    }
  }
  for (const auto count : phases) BOOST_CHECK_EQUAL(count, 4);
}

BOOST_FIXTURE_TEST_CASE(MissedDuringPhaseIsFailureAndCannotBeRelabelledAfterTerminal,
                        MainAppTrackingFixture)
{
  configureWindows(3);
  install();
  GroundStationTrackingControls controls(*runtime, {definition}, true);
  controls.tick();
  pumpUntilTracking([&] {
    return runtime->trackingSnapshot().state == TrackingJobState::COMPLETED;
  });
  pumpUntilTracking([&] { controls.tick(); return controls.finished(); });
  BOOST_CHECK(controls.failed());
  BOOST_CHECK(controls.view().state == TrackingJobState::COMPLETED);
  std::ifstream input(definition.outputDirectory / "tracking-telemetry.json");
  const auto report = Json::parse(input);
  BOOST_CHECK(report.at("failed").get<bool>());
  BOOST_REQUIRE_EQUAL(report.at("reports").size(), 4);
  for (const auto& reply : report.at("reports")) {
    BOOST_CHECK_EQUAL(reply.at("phase").get<size_t>(), 2);
    BOOST_CHECK_EQUAL(reply.at("nativeStateAtRequest").get<std::string>(), "COMPLETED");
  }
}

BOOST_FIXTURE_TEST_CASE(CancelAndFailedTelemetryAllowAFreshManualRunAfterActualDrain,
                        MainAppTrackingFixture)
{
  install(false, true);
  auto second = definition;
  second.jobId = "job-2";
  second.runId = "run-2";
  second.outputDirectory = root / "output-run-2";
  std::ifstream original(root / "asset");
  auto schedule = Json::parse(original);
  schedule["generations"][0]["sourceEpoch"] = 2;
  for (auto& source : second.sources) {
    source.sourceEpoch = 2;
    source.sourceId += "-second";
    schedule["generations"][0]["sourceIds"][source.cameraId] = source.sourceId;
  }
  const auto bytes = schedule.dump();
  const auto path = root / "second-source-generations.json";
  std::ofstream(path) << bytes;
  for (auto& source : second.sources) source.sourceManifest = {path, digestOf(bytes)};
  GroundStationTrackingControls controls(*runtime, {definition, second}, false);
  wrongTelemetryPayload->store(true);
  BOOST_REQUIRE(controls.start(0));
  pumpUntilTracking([&] {
    controls.tick();
    return computeEntered->load() && telemetryCalls->load() == 4;
  });
  BOOST_REQUIRE(controls.cancel());
  releaseCompute->store(true);
  pumpUntilTracking([&] { controls.tick(); return controls.canStart(1); });
  BOOST_CHECK(controls.view().state == TrackingJobState::CANCELLED);
  BOOST_CHECK_EQUAL(controls.view().cleanupState, "CLEAN");
  wrongTelemetryPayload->store(false);
  definition = second;
  BOOST_REQUIRE(controls.start(1));
  pumpUntilTracking([&] {
    controls.tick();
    const auto status = second.outputDirectory / "tracking-status.json";
    if (controls.view().state != TrackingJobState::COMPLETED || !std::filesystem::exists(status)) return false;
    std::ifstream input(status);
    return Json::parse(input).at("ordinaryTelemetryComplete").get<bool>();
  });
  BOOST_CHECK(!controls.failed());
  BOOST_CHECK_EQUAL(controls.view().generation, 2);
  BOOST_CHECK_EQUAL(controls.view().runId, second.runId);
  shutdown();
  BOOST_CHECK(controls.finalize(true));
}

BOOST_FIXTURE_TEST_CASE(ControlsUseActualFacadeAndPersistNativeTerminalStatus, MainAppTrackingFixture)
{
  install();
  GroundStationTrackingControls controls(*runtime, {definition}, true);
  controls.tick();
  environment->pumpUntilWithAttributeAuthority([&] {
    controls.tick();
    return controls.finished();
  });
  BOOST_REQUIRE(controls.finished());
  BOOST_CHECK(!controls.failed());
  BOOST_CHECK(controls.view().state == TrackingJobState::COMPLETED);
  BOOST_CHECK(controls.view().presentation);
  BOOST_CHECK(!controls.canStart(0));
  shutdown();
  BOOST_REQUIRE(controls.finalize(true));
  std::ifstream input(definition.outputDirectory / "tracking-status.json");
  const auto status = Json::parse(input);
  BOOST_CHECK_EQUAL(status.at("state").get<std::string>(), "COMPLETED");
  BOOST_CHECK_EQUAL(status.at("hostShutdown").get<std::string>(), "CLEAN");
  BOOST_CHECK(status.at("ordinaryTelemetryComplete").get<bool>());
  BOOST_CHECK(!status.at("ordinaryTelemetryFailed").get<bool>());
  BOOST_CHECK_EQUAL(telemetryCalls->load(), 8);
}

BOOST_FIXTURE_TEST_CASE(ControlsCloseWeakCompletionSlotBeforeLateFaceAdmission, MainAppTrackingFixture)
{
  {
    GroundStationTrackingControls controls(*runtime, {definition}, false);
    BOOST_REQUIRE(controls.start(0));
    BOOST_CHECK(!controls.start(0));
  }
  environment->pumpUntilWithAttributeAuthority([this] {
    return runtime->trackingSnapshot().state != TrackingJobState::IDLE;
  });
  // A released UI slot cannot retain the owner or receive a late callback.
  BOOST_CHECK(runtime->trackingSnapshot().state != TrackingJobState::IDLE);
}

BOOST_FIXTURE_TEST_CASE(ActualGtkPanelDrawsThreeVerifiedFramesAndReleasesItsSources,
                        MainAppTrackingFixture)
{
  int argc = 1;
  char name[] = "spec228-gtk-fixture";
  char* arguments[] = {name, nullptr};
  char** argv = arguments;
  {
    if (!trackingGtkRuntime) {
      trackingGtkRuntime = std::make_unique<Gtk::Main>(argc, argv);
    }
    install();
    GroundStationTrackingControls controls(*runtime, {definition}, true);
    {
      GroundStationTrackingPanel panel(controls, [] { return false; });
      Gtk::Window window;
      window.set_default_size(1200, 700);
      window.add(panel);
      window.show_all();
      environment->pumpUntilWithAttributeAuthority([&] {
        pumpTrackingGtk();
        return controls.finished() && GroundStationTrackingPanelTestAccess::allDrawn(panel);
      });
      BOOST_CHECK(controls.finished());
      BOOST_CHECK(GroundStationTrackingPanelTestAccess::allDrawn(panel));
      BOOST_CHECK(controls.view().state == TrackingJobState::COMPLETED);
      window.hide();
      window.remove();
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    while (std::chrono::steady_clock::now() < until) {
      pumpTrackingGtk();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    BOOST_CHECK(controls.view().state == TrackingJobState::COMPLETED);
  }
}

BOOST_FIXTURE_TEST_CASE(ActualGtkCancelButtonUsesFacadeAndWaitsForNativeDrain,
                        MainAppTrackingFixture)
{
  int argc = 1;
  char name[] = "spec228-gtk-cancel-fixture";
  char* arguments[] = {name, nullptr};
  char** argv = arguments;
  {
    if (!trackingGtkRuntime) {
      trackingGtkRuntime = std::make_unique<Gtk::Main>(argc, argv);
    }
    install(false, true);
    GroundStationTrackingControls controls(*runtime, {definition}, true);
    {
      GroundStationTrackingPanel panel(controls, [] { return false; });
      Gtk::Window window;
      window.add(panel);
      window.show_all();
      environment->pumpUntilWithAttributeAuthority([&] {
        pumpTrackingGtk();
        return computeEntered->load() && controls.canCancel();
      });
      BOOST_REQUIRE(computeEntered->load());
      BOOST_REQUIRE(controls.canCancel());
      GroundStationTrackingPanelTestAccess::clickCancel(panel);
      environment->pumpUntilWithAttributeAuthority([&] {
        pumpTrackingGtk();
        return runtime->trackingSnapshot().cancelState == "REMOTE_CONFIRMED";
      });
      BOOST_CHECK_EQUAL(runtime->trackingSnapshot().cleanupState, "DRAINING");
      releaseCompute->store(true);
      environment->pumpUntilWithAttributeAuthority([&] {
        pumpTrackingGtk();
        return controls.finished();
      });
      BOOST_CHECK(controls.view().state == TrackingJobState::CANCELLED);
      BOOST_CHECK_EQUAL(controls.view().cleanupState, "CLEAN");
      window.hide();
      window.remove();
    }
    pumpTrackingGtk();
  }
}

BOOST_FIXTURE_TEST_CASE(ReconcileOnlyTheOriginalUpload, MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  MissionPart part;
  part.id = "p1";
  part.assignedDrone = "UAV1";
  part.attempt = 1;
  part.waypoints.resize(2);
  MissionState mission;
  mission.droneId = part.assignedDrone;
  mission.partId = part.id;
  mission.missionId = "patrol";
  mission.attemptId = "1";
  mission.phase = "uploaded";
  mission.transport = "mavlink-mission-upload";
  mission.ack = "accepted";
  mission.waypointsForwarded = "2";
  mission.waypointAcksAccepted = "2";
  const auto valid = mission.toFields();
  auto direct = valid;
  direct.emplace("accepted", "true");
  direct.emplace("attempt_id", "1");
  BOOST_REQUIRE(Access::uploaded(*runtime, direct, part));
  BOOST_CHECK(!Access::uploaded(*runtime, valid, part));
  for (const auto& [key, value] : Fields{
         {"accepted", "false"}, {"mission_ack", "denied"}, {"mission_transport", "unknown"},
         {"waypoints_forwarded", "1"}, {"waypoint_acks_accepted", "1"},
         {"mission_id", "other"}, {"drone_id", "UAV2"}, {"part_id", "p2"},
         {"mission_phase", "uploading"}, {"attempt_id", "2"}, {"mission_attempt_id", "2"}}) {
    auto fields = direct;
    fields[key] = value;
    BOOST_CHECK_MESSAGE(!Access::uploaded(*runtime, fields, part), key);
    if (key != "mission_attempt_id" && key != "attempt_id") {
      fields.erase(key);
      BOOST_CHECK_MESSAGE(!Access::uploaded(*runtime, fields, part), key);
    }
  }
  auto commands = direct;
  commands["mission_transport"] = "mavlink-command-long-waypoints";
  commands.erase("mission_ack");
  BOOST_CHECK(Access::uploaded(*runtime, commands, part));
  BOOST_CHECK(!Access::recovered(*runtime, commands, part));
  commands["waypoint_acks_accepted"] = "1";
  BOOST_CHECK(!Access::uploaded(*runtime, commands, part));
  auto second = part;
  second.attempt = 2;
  BOOST_CHECK(!Access::uploaded(*runtime, direct, second));
  direct["attempt_id"] = direct["mission_attempt_id"] = "2";
  BOOST_CHECK(Access::uploaded(*runtime, direct, second));
  BOOST_CHECK(!Access::recovered(*runtime, direct, second));
  BOOST_REQUIRE(Access::recovered(*runtime, valid, part));
  BOOST_CHECK(!Access::preUploadRefusal(valid, part));
  for (const auto& [key, value] : Fields{
         {"mission_id", "old"}, {"part_id", "p2"}, {"mission_attempt_id", "2"},
         {"drone_id", "UAV2"}, {"mission_phase", "uploading"}, {"mission_ack", "unknown"},
         {"mission_transport", "mock"}, {"waypoints_forwarded", "1"},
         {"waypoint_acks_accepted", "0"}}) {
    auto fields = valid;
    fields[key] = value;
    BOOST_CHECK_MESSAGE(!Access::recovered(*runtime, fields, part), key);
    fields.erase(key);
    BOOST_CHECK_MESSAGE(!Access::recovered(*runtime, fields, part), key);
  }
  Fields refused{{"drone_id", "UAV1"}, {"mission_id", "patrol"}, {"part_id", "p1"},
                 {"accepted", "false"}, {"reason", "mission-slot-busy"}};
  for (int attempt : {1, 2}) {
    part.attempt = attempt;
    refused["attempt_id"] = std::to_string(attempt);
    BOOST_REQUIRE(Access::preUploadRefusal(refused, part));
    BOOST_CHECK(!Access::recovered(*runtime, refused, part));
    for (const auto& [key, value] : refused) {
      auto fields = refused;
      fields.erase(key);
      BOOST_CHECK_MESSAGE(!Access::preUploadRefusal(fields, part), key);
      fields[key] = value + "x";
      BOOST_CHECK_MESSAGE(!Access::preUploadRefusal(fields, part), key);
    }
    refused["attempt_id"] = attempt == 1 ? "2" : "1";
    BOOST_CHECK(!Access::preUploadRefusal(refused, part));
  }
  BOOST_CHECK(!Access::recovered(*runtime, valid, part));
  for (int attempt : {0, 3}) {
    part.attempt = attempt;
    refused["attempt_id"] = std::to_string(attempt);
    BOOST_CHECK(!Access::preUploadRefusal(refused, part));
  }
  part.attempt = 1;
  BOOST_CHECK(Access::recovered(*runtime, valid, part));
}

BOOST_FIXTURE_TEST_CASE(PatrolCancellationIsBoundToCurrentOwners, MainAppTrackingFixture)
{
  using Access = GroundStationTrackingTestAccess;
  Access::checkPatrolCancellation(*runtime);
  BOOST_CHECK(!Access::confirmPatrol(*runtime, "UAV3", true));
  BOOST_CHECK(runtime->missionReadyDrones().empty());
  for (const auto* state : {"executing", "completed", "cancelled", "failed", "unrelated"}) {
    BOOST_REQUIRE(Access::confirmPatrol(*runtime, "UAV3"));
    for (const auto& id : {"UAV1", "UAV2", "UAV3"}) {
      MissionState mission;
      mission.droneId = id;
      mission.missionId = "patrol";
      mission.partId = mission.droneId == "UAV3" ? "p2" : "p1";
      mission.attemptId = mission.droneId == "UAV1" ? "2" : "1";
      mission.phase = state;
      if (mission.phase == "unrelated") {
        mission.missionId = "other";
        mission.phase = "executing";
      }
      Access::reportMission(*runtime, mission);
    }
    const auto stop = runtime->stopPatrol();
    if (std::string(state) == "executing") {
      BOOST_REQUIRE_EQUAL(stop.size(), 2U);
      BOOST_CHECK_EQUAL(stop[0].droneId, "UAV1");
      BOOST_CHECK_EQUAL(stop[0].attemptId, "2");
      BOOST_CHECK_EQUAL(stop[1].droneId, "UAV3");
    }
    else {
      BOOST_CHECK(stop.empty());
    }
    BOOST_CHECK(runtime->stopPatrol().empty());
    BOOST_CHECK(runtime->missionStartableDrones().empty());
    BOOST_REQUIRE(runtime->missionForDrone("UAV2"));
    BOOST_CHECK_NE(runtime->missionForDrone("UAV2")->partId, "cancel");
  }
}

BOOST_FIXTURE_TEST_CASE(OnlyConfirmedPatrolHoldersCanStart, MainAppTrackingFixture)
{
  int argc = 1;
  char name[] = "patrol-confirmation-fixture";
  char* arguments[] = {name, nullptr};
  char** argv = arguments;
  if (!trackingGtkRuntime) {
    trackingGtkRuntime = std::make_unique<Gtk::Main>(argc, argv);
  }
  GroundStationWindow window(*runtime, false, 10, 0,
    false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false,
    {"UAV1", "UAV2", "UAV3"}, 0.0, 0.0, 1000, nullptr);
  BOOST_REQUIRE(GroundStationTrackingTestAccess::confirmPatrol(*runtime, "UAV3"));
  // The original holder reports a late upload after the spare and
  // another assignee have confirmed their respective patrol parts.
  for (const auto& id : {"UAV1", "UAV2", "UAV3"}) {
    MissionState mission;
    mission.droneId = id;
    mission.missionId = "patrol";
    mission.attemptId = mission.droneId == "UAV1" ? "2" : "1";
    mission.phase = "uploaded";
    mission.partId = mission.droneId == "UAV3" ? "p2" : "p1";
    GroundStationTrackingTestAccess::reportMission(*runtime, mission);
  }
  const std::vector<std::string> holders{"UAV1", "UAV3"};
  const auto candidates = GroundStationWindowTestAccess::startCandidates(window);
  BOOST_CHECK_EQUAL_COLLECTIONS(candidates.begin(), candidates.end(),
                                holders.begin(), holders.end());
  const auto expected = runtime->missionForDrone("UAV1");
  BOOST_REQUIRE(expected);
  for (const auto& field : {"mission_id", "part_id", "mission_attempt_id"}) {
    auto fields = expected->toFields();
    fields[field] = "old";
    GroundStationTrackingTestAccess::reportMission(*runtime, MissionState::fromFields(fields));
    BOOST_CHECK(GroundStationWindowTestAccess::startCandidates(window).empty());
    GroundStationTrackingTestAccess::reportMission(*runtime, *expected);
    BOOST_CHECK(GroundStationWindowTestAccess::startCandidates(window) == holders);
  }
  MissionPlan replacement;
  replacement.taskId = "replacement";
  replacement.parts.resize(1);
  BOOST_CHECK(!runtime->uploadMissionPlan(replacement, std::chrono::seconds(0)));
  BOOST_CHECK(GroundStationWindowTestAccess::startCandidates(window) == holders);
  BOOST_CHECK_EQUAL(runtime->stopPatrol().size(), 2U);
  BOOST_CHECK(!GroundStationTrackingTestAccess::confirmPatrol(*runtime, "UAV1"));
  BOOST_CHECK(GroundStationWindowTestAccess::startCandidates(window).empty());
}

BOOST_FIXTURE_TEST_CASE(ActualGtkWholeWindowDrawsAndDisconnectsTelemetryBeforeDestruction,
                        MainAppTrackingFixture)
{
  int argc = 1;
  char name[] = "spec228-whole-window-fixture";
  char* arguments[] = {name, nullptr};
  char** argv = arguments;
  {
    if (!trackingGtkRuntime) {
      trackingGtkRuntime = std::make_unique<Gtk::Main>(argc, argv);
    }
    install();
    struct RestoreWorkingDirectory
    {
      std::filesystem::path original = std::filesystem::current_path();
      ~RestoreWorkingDirectory() { std::filesystem::current_path(original); }
    } restoreWorkingDirectory;
    // Real production map loading uses fixture-owned local tiles, never the network.
    auto tile = Gdk::Pixbuf::create(Gdk::COLORSPACE_RGB, false, 8, 256, 256);
    tile->fill(0xe0e0e0ff);
    for (int x = 16383; x <= 16384; ++x) {
      const auto directory = root / "NDNSF-UAV-APP/maps/osm/15" / std::to_string(x);
      std::filesystem::create_directories(directory);
      for (int y = 16383; y <= 16384; ++y) {
        tile->save((directory / (std::to_string(y) + ".png")).string(), "png");
      }
    }
    tile.reset();
    std::filesystem::current_path(root);
    GroundStationTrackingControls controls(*runtime, {definition}, true);
    sigc::connection telemetryPoll;
    {
      GroundStationWindow window(*runtime, false, 10, 0,
        false, false, false, false, false, false, false, false,
        false, false, false, false, false, false, false,
        {"UAV1", "UAV2", "UAV3"}, 0.0, 0.0, 1000, &controls);
      telemetryPoll = GroundStationWindowTestAccess::telemetryPoll(window);
      BOOST_REQUIRE(telemetryPoll.connected());
      window.show_all();
      environment->pumpUntilWithAttributeAuthority([&] {
        pumpTrackingGtk();
        return controls.finished() && GroundStationWindowTestAccess::trackingDrawn(window);
      });
      BOOST_CHECK(controls.finished());
      BOOST_CHECK(GroundStationWindowTestAccess::trackingDrawn(window));
      BOOST_CHECK(controls.view().state == TrackingJobState::COMPLETED);
      const auto pollDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (GroundStationWindowTestAccess::telemetryPollCount(window) == 0 &&
             std::chrono::steady_clock::now() < pollDeadline) {
        pumpTrackingGtk();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      BOOST_CHECK_GT(GroundStationWindowTestAccess::telemetryPollCount(window), 0);
      shutdown();
      window.hide();
    }
    BOOST_CHECK(!telemetryPoll.connected());
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
    while (std::chrono::steady_clock::now() < until) {
      pumpTrackingGtk();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
}

BOOST_AUTO_TEST_CASE(ActualGtkRefusesShutdownWhileFontMapIsRetained)
{
  if (!trackingGtkRuntime) {
    trackingGtkRuntime = std::make_unique<Gtk::Main>();
  }
  auto* map = pango_cairo_font_map_get_default();
  BOOST_REQUIRE(map != nullptr);
  std::unique_ptr<PangoFontMap, decltype(&g_object_unref)> held(g_object_ref(map),
                                                               g_object_unref);
  for (int attempt = 0; attempt < 2; ++attempt) {
    BOOST_REQUIRE(!ndnsf::examples::uav::finishUavGtkRuntime());
    BOOST_REQUIRE(pango_cairo_font_map_get_default() == held.get());
  }
  // The process fixture retries after this owner has released the map.
}

BOOST_AUTO_TEST_SUITE_END()
} // namespace ndnsf::test
