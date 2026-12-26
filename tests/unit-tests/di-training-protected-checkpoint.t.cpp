#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"
#include "tests/fixtures/spec294/training-plan-fixture.hpp"

#include <boost/test/unit_test.hpp>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

using namespace ndnsf::di;
using namespace ndnsf::di::training_fixture;

enum class SaveFault { NONE, PARTIAL_PLAIN, PARTIAL_CIPHER, DISK_FULL };

/** Isolate write faults to the child, after its decision was made durable. */
void
injectWriteFailure(SaveFault fault)
{
  if (fault == SaveFault::PARTIAL_PLAIN) {
    const rlimit size{128, 128};
    const rlimit noCore{0, 0};
    if (::setrlimit(RLIMIT_CORE, &noCore) != 0 ||
        ::setrlimit(RLIMIT_FSIZE, &size) != 0 ||
        std::signal(SIGXFSZ, SIG_DFL) == SIG_ERR)
      ::_exit(90);
  }
  if (fault == SaveFault::DISK_FULL) {
    // Make the private file writer see ENOSPC without filling the host disk.
    sock_filter instructions[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_write, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSPC),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
    };
    sock_fprog program{static_cast<unsigned short>(std::size(instructions)), instructions};
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
        ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) != 0)
      ::_exit(91);
  }
}

int
waitForChild(pid_t child)
{
  int status = 0;
  pid_t waited;
  do {
    waited = ::waitpid(child, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited != child)
    throw std::runtime_error("could not reap checkpoint child");
  return status;
}

struct CheckpointFixture
{
  CheckpointFixture()
  {
    auto pattern = (std::filesystem::temp_directory_path() / "di-checkpoint-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
      throw std::runtime_error("could not create private checkpoint fixture");
    root = pattern;
    config.checkpointDirectory = root / "store";
    config.checkpointQuotaBytes = 1U << 20;
    config.checkpointValidityMs = 60000;
    config.saverIdentity = "/test/provider/0";
    config.producerPrefix = config.saverIdentity + "/training";
    config.decisionLogDirectory = root / "decisions";
    config.decisionRequestValidityMs = 60000;
    config.decisionReplayWindowMs = 1000;
    config.decisionMaxRecords = 16;
    ndn::KeyChain keys("pib-sqlite3:" + root.string(), "tpm-file:" + root.string());
    const auto certificate = keys.createIdentity(ndn::Name(config.saverIdentity),
      ndn::RsaKeyParams(2048)).getDefaultKey().getDefaultCertificate();
    config.checkpointKeys = NativeTrainingProviderConfig::CheckpointKeys{
      certificate, keys.getPib().getPibLocator(), keys.getTpm().getTpmLocator()};
    const auto original = admission();
    config.shardPermissions.push_back({
      original.requesterIdentity, original.plan->programDigest,
      original.plan->trainingSourceDigest, original.plan->trainingGraphDigest,
      original.binding.shards, {"/test/provider/1"}});
    config.validate();
  }

  ~CheckpointFixture()
  {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }

  NativeTrainingRoleAdmission
  admission(const std::optional<TrainingRestoreReferenceV1>& restore = {}) const
  {
    auto spec = makeSyncDpSpec(2, 4, 1);
    spec.optimizer.kind = TrainingOptimizerKind::AdamW;
    spec.checkpointEvery = restore ? 0 : 2;
    spec.restore = restore;
    if (restore)
      spec.restoreReference = restore->snapshotDigest;
    NativeTrainingRoleAdmission role;
    role.requesterIdentity = "/test/requester";
    role.requestId = restore ? "/test/resumed" : "/test/original";
    role.attemptEpoch = restore ? 2 : 1;
    const auto binding = makeTrainingBinding(role.requesterIdentity, spec, geometry, sizes);
    role.plan = std::make_shared<const NativeTrainingPlanV1>(buildNativeTrainingPlanV1(
      spec, geometry, binding.programDigest, binding.layoutDigest, binding.initializerDigest,
      binding.frozenBaseDigest, binding.trainingSourceDigest, binding.trainingGraphDigest, sizes));
    role.binding = nativeTrainingRoleBindingFor(*role.plan, 0);
    role.role = role.plan->coordinatorRole();
    role.answers = true;
    return role;
  }

  TrainingRestoreReferenceV1
  save(bool complete, std::uint64_t deadlineMs = 0, SaveFault fault = SaveFault::NONE)
  {
    auto role = admission();
    role.requestDeadlineMs = deadlineMs;
    if (fault != SaveFault::NONE) {
      role.requestId = "/test/interrupted";
      role.attemptEpoch = 3;
    }
    if (fault == SaveFault::PARTIAL_CIPHER) {
      role.executionGuard = [this] {
        for (const auto& entry : std::filesystem::directory_iterator(config.checkpointDirectory)) {
          if (entry.path().filename().string().find("latest-snapshot.ndkve.tmp-") == 0 &&
              entry.file_size() > 0)
            ::_exit(81);
        }
      };
    }
    auto ports = makeNativeTrainingCheckpointing(role, config);
    TrainingCheckpointSnapshot snapshot;
    snapshot.contract = TrainingCheckpointContract::fromPlan(*role.plan);
    snapshot.completedVersion = 2;
    snapshot.parentVersion = 1;
    snapshot.parameters = {0.5f, -0.25f};
    snapshot.parameterDigest = nativeTrainingParameterDigest(
      makeFixtureTrainingLayout(geometry, sizes), snapshot.parameters);
    snapshot.adam.step = snapshot.updates = 2;
    snapshot.adam.m = {0.25f, -0.0625f};
    snapshot.adam.v = {0.125f, 0.25f};
    snapshot.nextRanges = trainingNextRanges(*role.plan, 2);
    snapshot.originalRequestId = role.requestId;
    snapshot.originalAttemptEpoch = role.attemptEpoch;
    snapshot.saverIdentity = config.saverIdentity;
    for (std::uint64_t version = 1; version <= 4; ++version) {
      const TrainingDecisionRecord decision{
        role.binding.planDigest, role.requestId, role.attemptEpoch, version, role.plan->roles(),
        version == 2 ? snapshot.parameterDigest : nativePlanningDigest(std::to_string(version))};
      ports.decisions->record(decision);
      if (version <= 2)
        snapshot.decisions.push_back(decision);
      if (version == 2) {
        injectWriteFailure(fault);
        try {
          const auto file = ports.store->saveCheckpoint(snapshot, {
            ports.publisher, ports.saverIdentity, ports.producerPrefix});
          expected = file.wire;
        }
        catch (const std::runtime_error& error) {
          if (fault == SaveFault::DISK_FULL && !ports.publisher->publishedReference() &&
              std::string(error.what()) == "native checkpoint write failed")
            ::_exit(82);
          throw;
        }
      }
    }
    if (complete)
      ports.markCompleted();
    return ports.publisher->publishedReference().value();
  }

  std::filesystem::path root;
  NativeTrainingProviderConfig config;
  NativeTrainingGeometryV1 geometry = makeTrainingGeometry(2, 64);
  std::vector<std::uint64_t> sizes = makeParameterByteSizes(2);
  std::vector<std::uint8_t> expected;
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(DiTrainingProtectedCheckpoint, CheckpointFixture)

BOOST_AUTO_TEST_CASE(SnapshotLeaseCoversContractAndEnforcesLocalQuota)
{
  const auto role = admission();
  const auto reserved = role.binding.trainingStagingBytes;
  BOOST_REQUIRE_GT(reserved, role.plan->spec.canonicalJson().size() * 3);
  auto shortQuota = config;
  shortQuota.checkpointQuotaBytes = reserved - 1;
  BOOST_CHECK_EXCEPTION(makeNativeTrainingCheckpointing(role, shortQuota),
    std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "training checkpoint exceeds the local staging quota";
    });
  config.checkpointQuotaBytes = reserved;
  BOOST_CHECK_NO_THROW(makeNativeTrainingCheckpointing(role, config));
}

BOOST_AUTO_TEST_CASE(SeparateProcessRecoversTheExactAdamWState)
{
  const auto ref = save(true);
  BOOST_CHECK(!std::filesystem::exists(config.checkpointDirectory / "latest-snapshot.json"));
  BOOST_CHECK_NE(ref.snapshotDigest, ref.protectedWireDigest);
  const auto restore = admission(TrainingRestoreReferenceV1::fromCanonicalJson(ref.canonicalJson()));
  const auto child = ::fork();
  BOOST_REQUIRE_GE(child, 0);
  if (child == 0) {
    try {
      const auto ports = makeNativeTrainingCheckpointing(restore, config);
      if (ports.store || ports.publisher || ports.originalAttemptActive())
        ::_exit(2);
      const auto wire = ports.source->recover(ref.snapshotDigest);
      ::_exit(wire == expected ? 0 : 3);
    }
    catch (...) {
      ::_exit(4);
    }
  }
  const auto status = waitForChild(child);
  BOOST_REQUIRE(WIFEXITED(status));
  BOOST_CHECK_EQUAL(WEXITSTATUS(status), 0);
  BOOST_CHECK(!std::filesystem::exists(config.checkpointDirectory / "latest-snapshot.json"));
}

BOOST_AUTO_TEST_CASE(InterruptedReplacementKeepsThePriorProtectedSnapshot)
{
  const auto ref = save(true);
  for (const auto fault : {SaveFault::PARTIAL_PLAIN, SaveFault::PARTIAL_CIPHER,
                           SaveFault::DISK_FULL}) {
    BOOST_TEST_CONTEXT("save fault " << static_cast<unsigned>(fault)) {
      const auto child = ::fork();
      BOOST_REQUIRE_GE(child, 0);
      if (child == 0) {
        ::alarm(15);
        try {
          save(false, 0, fault);
          ::_exit(92);
        }
        catch (...) {
          ::_exit(93);
        }
      }
      const auto status = waitForChild(child);
      if (fault == SaveFault::PARTIAL_PLAIN) {
        BOOST_REQUIRE(WIFSIGNALED(status));
        BOOST_REQUIRE_EQUAL(WTERMSIG(status), SIGXFSZ);
        bool partial = false;
        for (const auto& entry : std::filesystem::directory_iterator(config.checkpointDirectory)) {
          if (entry.path().filename().string().find("latest-snapshot.json.tmp-") == 0)
            partial = entry.file_size() == 128;
        }
        BOOST_REQUIRE(partial);
      }
      else {
        BOOST_REQUIRE(WIFEXITED(status));
        BOOST_REQUIRE_EQUAL(WEXITSTATUS(status), fault == SaveFault::PARTIAL_CIPHER ? 81 : 82);
      }
      BOOST_CHECK_EQUAL(std::filesystem::exists(config.checkpointDirectory / "latest-snapshot.json"),
                        fault == SaveFault::PARTIAL_CIPHER);
      const auto restore = admission(ref);
      const auto ports = makeNativeTrainingCheckpointing(restore, config);
      BOOST_CHECK(ports.source->recover(ref.snapshotDigest) == expected);
      const auto original = admission();
      BOOST_CHECK(ports.decisions->lookup({original.binding.planDigest, "/test/interrupted", 3, 2})
                  == TrainingDecisionLookup::Decided);
      for (const auto& entry : std::filesystem::directory_iterator(config.checkpointDirectory)) {
        const auto name = entry.path().filename();
        BOOST_CHECK(name == "latest-snapshot.ndkve" || name == "latest-snapshot.completed");
      }
    }
  }
}

BOOST_AUTO_TEST_CASE(ExclusiveRecoveryDoesNotRemoveUnrelatedFilesOrLinks)
{
  const auto ref = save(true);
  const auto restore = admission(ref);
  const auto unrelated = config.checkpointDirectory / "latest-snapshot.json.tmp-1-0.keep";
  std::ofstream(unrelated) << "other owner";
  const auto link = config.checkpointDirectory / "latest-snapshot.json.tmp-1-0";
  std::filesystem::create_symlink(unrelated, link);
  BOOST_CHECK_THROW(makeNativeTrainingCheckpointing(restore, config), std::runtime_error);
  BOOST_CHECK(std::filesystem::is_symlink(link));
  std::filesystem::remove(link);
  const auto ports = makeNativeTrainingCheckpointing(restore, config);
  BOOST_CHECK(ports.source->recover(ref.snapshotDigest) == expected);
  BOOST_CHECK_EQUAL(std::filesystem::file_size(unrelated), 11U);
}

BOOST_AUTO_TEST_CASE(ExpiredSnapshotAndRevokedReadPermissionAreRejected)
{
  config.checkpointValidityMs = 1000;
  const auto ref = save(true);
  const auto role = admission(ref);
  auto revoked = config;
  revoked.shardPermissions.clear();
  BOOST_CHECK_THROW(makeNativeTrainingCheckpointing(role, revoked), std::invalid_argument);
  const auto snapshot = decodeTrainingCheckpoint(
    expected, TrainingCheckpointContract::fromPlan(*role.plan));
  std::this_thread::sleep_until(std::chrono::system_clock::time_point(
    std::chrono::milliseconds(snapshot.validUntilMs + 1)));
  const auto ports = makeNativeTrainingCheckpointing(role, config);
  BOOST_CHECK_THROW(ports.source->recover(ref.snapshotDigest), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(OriginalAttemptNeedsMoreThanAFinalDecision)
{
  const auto ref = save(false);
  const auto role = admission(ref);
  const auto ports = makeNativeTrainingCheckpointing(role, config);
  BOOST_CHECK(ports.originalAttemptActive());
  BOOST_CHECK_THROW(ports.source->recover(ref.snapshotDigest), std::runtime_error);
  BOOST_CHECK_THROW(makeNativeTrainingCheckpointing(role, config), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(ExpiredSelectionAndRetainedDecisionsPermitExplicitRecovery)
{
  const auto ref = save(false, 1);
  const auto ports = makeNativeTrainingCheckpointing(admission(ref), config);
  BOOST_CHECK(!ports.originalAttemptActive());
  BOOST_CHECK(ports.source->recover(ref.snapshotDigest) == expected);
}

BOOST_AUTO_TEST_CASE(RestoringMemberBudgetsOnlyNewDecisions)
{
  auto role = admission(save(true));
  role.binding = nativeTrainingRoleBindingFor(*role.plan, 1);
  role.role = role.plan->roles().at(1);
  role.answers = false;
  role.requestDeadlineMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()) + 60000;
  // The new member has no decision records from the original coordinator.
  config.decisionLogDirectory = root / "member-decisions";
  config.decisionMaxRecords = 2;
  const auto ports = makeNativeTrainingCheckpointing(role, config);
  BOOST_REQUIRE(ports.decisions != nullptr);
  BOOST_CHECK(!ports.store);
  BOOST_CHECK(!ports.publisher);
}

BOOST_AUTO_TEST_CASE(RejectSubstitutionEvenForAnotherAuthorizedRequester)
{
  auto ref = save(true);
  auto role = admission(ref);
  auto grant = config.shardPermissions.front();
  role.requesterIdentity = grant.requesterIdentity = "/test/other";
  config.shardPermissions.push_back(grant);
  BOOST_CHECK_THROW(makeNativeTrainingCheckpointing(role, config), std::invalid_argument);
  ref.originalRequestId = "/test/other-request";
  BOOST_CHECK_THROW(makeNativeTrainingCheckpointing(admission(ref), config), std::invalid_argument);
  ref.originalRequestId = "/test/original";
  std::ofstream(config.checkpointDirectory / "latest-snapshot.ndkve", std::ios::binary)
    << "truncated checkpoint";
  const auto ports = makeNativeTrainingCheckpointing(admission(ref), config);
  BOOST_CHECK_THROW(ports.source->recover(ref.snapshotDigest), std::exception);
}

BOOST_AUTO_TEST_SUITE_END()
